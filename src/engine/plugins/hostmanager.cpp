// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/plugins/hostmanager.h"

#include "engine/engine.h"
#include "engine/plugins/pluginbinary.h"
#include "platform/log.h"
#include "platform/process.h"
#include "platform/rt/realtime.h"

#include <algorithm>
#include <exception>
#include <fstream>
#include <set>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace gnubase::engine::plugins
{
	namespace
	{
		using plugin::remote::Failure;
		using plugin::remote::HostConnection;
		using plugin::remote::RemotePlugin;

		constexpr HostingMode g_modes[] = {
			HostingMode::Shared, HostingMode::PerVendor, HostingMode::PerPlugin, HostingMode::PerInstance};
		// A plugin that fails this often is put on the blocklist (#65).
		constexpr uint32_t g_blockAfterFailures = 2;

		std::filesystem::path defaultExecutable()
		{
#ifdef _WIN32
			const char* name = "gnubase-pluginhost.exe";
#else
			const char* name = "gnubase-pluginhost";
#endif
			return platform::currentExecutablePath().parent_path() / name;
		}

		std::string logName(int number)
		{
			return "gnubase-pluginhost-" + std::to_string(number) + ".log";
		}

		const char* stateOf(const HostConnection& host)
		{
			if (host.exited())
				return "exited";
			return host.hung() ? "hung" : "running";
		}

		Json modeSchema(bool nullable)
		{
			Json names = Json::array();
			for (const HostingMode mode : g_modes)
				names.push_back(toString(mode));
			if (nullable)
				names.push_back(nullptr);
			return {{"type", nullable ? Json{"string", "null"} : Json("string")}, {"enum", names}};
		}

		Json statusSchema()
		{
			return Json::parse(R"({"type": "object", "required": ["mode", "defaultMode", "overrides", "hosts"],
				"properties": {"mode": {"type": "string"}, "defaultMode": {"type": "string"},
					"overrides": {"type": "object"}, "hosts": {"type": "array", "items": {"type": "object",
						"required": ["process", "group", "state", "log", "instances"], "properties": {
							"process": {"type": "integer"}, "group": {"type": "string"}, "state": {"type": "string"},
							"log": {"type": "string"}, "instances": {"type": "array"}}}},
					"errors": {"type": "array", "items": {"type": "string"}}, "deactivated": {"type": "boolean"}}})");
		}
	}

	const char* toString(HostingMode mode)
	{
		switch (mode)
		{
		case HostingMode::Shared:
			return "shared";
		case HostingMode::PerVendor:
			return "perVendor";
		case HostingMode::PerPlugin:
			return "perPlugin";
		case HostingMode::PerInstance:
			return "perInstance";
		}
		return "shared";
	}

	std::optional<HostingMode> parseHostingMode(std::string_view name)
	{
		for (const HostingMode mode : g_modes)
		{
			if (name == toString(mode))
				return mode;
		}
		return std::nullopt;
	}

	HostManager::HostManager() : HostManager(Options())
	{
	}

	HostManager::HostManager(Options options) : m_options(std::move(options)), m_shared(std::make_shared<Shared>())
	{
		m_shared->executable = m_options.executable;
		m_jobThread = std::thread([this] { jobs(); });
		m_jobThreadId = m_jobThread.get_id();
		m_monitor = std::thread([this] { monitor(); });
	}

	// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when constructed; only out of memory throws
	HostManager::~HostManager()
	{
		std::deque<std::function<void()>> dropped;
		{
			const std::scoped_lock lock(m_shared->jobMutex);
			m_shared->stopping = true;
			dropped.swap(m_shared->jobs);
		}
		m_shared->jobWake.notify_all();
		m_jobThread.join();
		dropped.clear(); // their futures report broken promises
		{
			const std::scoped_lock lock(m_monitorMutex);
			m_stopping = true;
		}
		m_monitorWake.notify_all();
		m_monitor.join();

		// Remote plugins that outlive the manager fail: on Linux their processes ended with the job thread. The rest of
		// the processes end now, without the lock.
		decltype(m_shared->hosts) hosts;
		{
			const std::scoped_lock lock(m_shared->mutex);
			m_shared->closed = true;
			for (auto& [id, instance] : m_shared->instances)
				instance.plugin->fail(Failure::HostGone);
			hosts.swap(m_shared->hosts);
		}
	}

	void HostManager::setExecutable(std::filesystem::path executable)
	{
		const std::scoped_lock lock(m_shared->mutex);
		m_shared->executable = std::move(executable);
	}

	std::filesystem::path HostManager::executable() const
	{
		const std::scoped_lock lock(m_shared->mutex);
		return m_shared->executable.empty() ? defaultExecutable() : m_shared->executable;
	}

	void HostManager::post(Shared& shared, std::function<void()> job)
	{
		{
			const std::scoped_lock lock(shared.jobMutex);
			if (shared.stopping)
				return; // dropped: its promise breaks
			shared.jobs.push_back(std::move(job));
		}
		shared.jobWake.notify_one();
	}

	void HostManager::jobs()
	{
		for (;;)
		{
			std::function<void()> job;
			{
				std::unique_lock lock(m_shared->jobMutex);
				m_shared->jobWake.wait(lock, [this] { return m_shared->stopping || !m_shared->jobs.empty(); });
				if (m_shared->stopping)
					return;
				job = std::move(m_shared->jobs.front());
				m_shared->jobs.pop_front();
			}
			try
			{
				job();
			}
			catch (const std::exception& error)
			{
				logging::error("A plugin job failed: {}", std::string_view(error.what()));
			}
		}
	}

	bool HostManager::onJobThread() const
	{
		return std::this_thread::get_id() == m_jobThreadId;
	}

	std::future<void> HostManager::run(std::function<void()> job)
	{
		auto promise = std::make_shared<std::promise<void>>();
		std::future<void> result = promise->get_future();
		post(*m_shared,
			[promise, job = std::move(job)]
			{
				try
				{
					job();
					promise->set_value();
				}
				catch (...)
				{
					promise->set_exception(std::current_exception());
				}
			});
		return result;
	}

	std::string HostManager::groupOf(
		const Shared& shared, uint64_t instance, const PluginRef& plugin, const std::string& bridge)
	{
		// A process has one architecture, so the plugins of a bridge never share one with the others.
		const std::string suffix = bridge.empty() ? std::string() : " (" + bridge + ")";
		const auto found = shared.overrides.find(plugin.id);
		switch (found != shared.overrides.end() ? found->second : shared.mode)
		{
		case HostingMode::Shared:
			break;
		case HostingMode::PerVendor:
			return "vendor:" + (plugin.vendor.empty() ? std::string("unknown") : plugin.vendor) + suffix;
		case HostingMode::PerPlugin:
			return "plugin:" + plugin.id + suffix;
		case HostingMode::PerInstance:
			return "instance:" + std::to_string(instance) + suffix;
		}
		return "shared" + suffix;
	}

	bool HostManager::answers(const HostConnection& host) const
	{
		// Silence longer than any call may take is a stuck main thread, not a slow call.
		return !host.exited() && !host.hung() && host.silence() <= m_options.silenceLimit;
	}

	bool HostManager::awayFromGroup(const Instance& instance) const
	{
		// In a process its group started while the group's own was silent, which answers again.
		const auto found = m_shared->hosts.find(instance.group);
		if (found == m_shared->hosts.end())
			return false;
		for (const std::shared_ptr<HostConnection>& connection : found->second)
		{
			if (connection == instance.host)
				return false;
			if (answers(*connection))
				return true;
		}
		return false;
	}

	std::shared_ptr<HostConnection> HostManager::hostFor(
		const std::string& group, const std::string& bridge, HostConnection* exclude)
	{
		// [job thread] Only this thread starts processes, so none of a group starts meanwhile.
		int log = 1;
		plugin::remote::LaunchOptions options;
		std::vector<std::shared_ptr<HostConnection>> replaced; // hung or exited: their failed plugins keep them
		{
			const std::scoped_lock lock(m_shared->mutex);
			options.executable = m_shared->executable.empty() ? defaultExecutable() : m_shared->executable;
			// The group's first process that answers. A silent one stays in the group, so its plugins go there again
			// once it answers.
			std::vector<std::shared_ptr<HostConnection>>& connections = m_shared->hosts[group];
			for (auto it = connections.begin(); it != connections.end();)
			{
				// A reloaded plugin never goes back to the process it failed in, even if that one still answers.
				if ((*it)->exited() || (*it)->hung() || it->get() == exclude)
				{
					replaced.push_back(std::move(*it));
					it = connections.erase(it);
				}
				else if (answers(**it))
				{
					return *it;
				}
				else
				{
					++it;
				}
			}
			// A new process, with the lowest log file number no process of this manager uses, of a group or of a
			// plugin: a silent, hung or crashed one still runs or has its messages there.
			std::set<std::string> used;
			for (const auto& [name, others] : m_shared->hosts)
			{
				for (const std::shared_ptr<HostConnection>& other : others)
					used.insert(other->logFile());
			}
			for (const auto& [id, instance] : m_shared->instances)
				used.insert(instance.host->logFile());
			while (used.count(logName(log)) != 0)
				++log;
		}
		options.executable = hostExecutable(options.executable, bridge);
		options.logFile = logName(log);
		// What a plugin writes to standard error, e.g. a crash message, goes next to the log, from this launch on.
		std::error_code error;
		const std::filesystem::path directory = logging::defaultDirectory();
		std::filesystem::create_directories(directory, error);
		options.errorOutput = directory / ("gnubase-pluginhost-" + std::to_string(log) + "-stderr.log");
		std::ofstream(options.errorOutput, std::ios::trunc).close();
		options.timeout = m_options.launchTimeout;
		options.visibleEditors = m_visibleEditors;
		std::shared_ptr<HostConnection> connection = HostConnection::launch(options);
		{
			const std::scoped_lock lock(m_shared->mutex);
			m_shared->hosts[group].push_back(connection);
		}
		logging::info("Plugin host {} runs the group {}", connection->processId(), group);
		return connection;
	}

	std::vector<std::shared_ptr<HostConnection>> HostManager::dropUnused(Shared& shared)
	{
		std::vector<std::shared_ptr<HostConnection>> dropped;
		for (auto group = shared.hosts.begin(); group != shared.hosts.end();)
		{
			std::vector<std::shared_ptr<HostConnection>>& connections = group->second;
			for (auto it = connections.begin(); it != connections.end();)
			{
				const bool used = std::any_of(shared.instances.begin(), shared.instances.end(),
					[&](const auto& entry) { return entry.second.host == *it; });
				if (used)
				{
					++it;
				}
				else
				{
					dropped.push_back(std::move(*it));
					it = connections.erase(it);
				}
			}
			group = connections.empty() ? shared.hosts.erase(group) : std::next(group);
		}
		return dropped; // the caller destroys them without the lock: closing waits for the process
	}

	std::unique_ptr<RemotePlugin> HostManager::make(
		const PluginRef& plugin, plugin::Host* engineHost, BlockDeadlines blocks)
	{
		// [job thread]
		uint64_t id = 0;
		std::string group;
		const std::string bridge = bridgeFor(std::filesystem::u8path(plugin.path));
		{
			const std::scoped_lock lock(m_shared->mutex);
			id = m_shared->nextInstance++;
			group = groupOf(*m_shared, id, plugin, bridge);
		}
		const std::shared_ptr<HostConnection> host = hostFor(group, bridge);
		plugin::remote::Deadlines deadlines = m_options.deadlines;
		if (blocks == BlockDeadlines::Patient)
			deadlines = deadlines.patient();
		else if (blocks == BlockDeadlines::Lenient)
			deadlines = deadlines.lenient();
		auto remote = std::make_unique<RemotePlugin>(plugin.id, plugin.path, host, deadlines, engineHost);
		{
			const std::scoped_lock lock(m_shared->mutex);
			m_shared->instances[id] = Instance{remote.get(), plugin, group, bridge, host, false, false};
		}
		const std::weak_ptr<Shared> weak = m_shared;
		remote->onDestroy(
			[weak, id]
			{
				const std::shared_ptr<Shared> shared = weak.lock();
				if (!shared)
					return;
				std::vector<std::shared_ptr<HostConnection>> dropped;
				{
					// A job that uses the plugin finishes first.
					std::unique_lock lock(shared->mutex);
					shared->idle.wait(lock,
						[&]
						{
							const auto found = shared->instances.find(id);
							return found == shared->instances.end() || !found->second.busy;
						});
					shared->instances.erase(id);
					if (!shared->closed)
						dropped = dropUnused(*shared);
				}
			});
		// What the plugin's notifications say changed is fetched on the job thread.
		remote->onNotification(
			[weak, id]
			{
				if (const std::shared_ptr<Shared> shared = weak.lock())
				{
					post(*shared,
						[weak, id]
						{
							if (const std::shared_ptr<Shared> current = weak.lock())
								use(*current, id, [](RemotePlugin& remote) { remote.refresh(); });
						});
				}
			});
		return remote;
	}

	void HostManager::setEditorOwner(std::string window)
	{
		{
			const std::scoped_lock lock(m_shared->mutex);
			m_shared->editorOwner = std::move(window);
		}
		post(*m_shared,
			[shared = m_shared]
			{
				std::vector<uint64_t> open;
				std::string owner;
				{
					const std::scoped_lock lock(shared->mutex);
					owner = shared->editorOwner;
					for (const auto& [id, instance] : shared->instances)
						if (instance.plugin != nullptr && instance.plugin->waylandEditorOpen())
							open.push_back(id);
				}
				for (const uint64_t id : open)
					use(*shared, id, [&owner](RemotePlugin& plugin)
						{ static_cast<void>(plugin.guiSetTransient({plugin::WindowApi::Wayland, 0, owner})); });
			});
	}

	std::string HostManager::editorOwner() const
	{
		const std::scoped_lock lock(m_shared->mutex);
		return m_shared->editorOwner;
	}

	void HostManager::use(Shared& shared, uint64_t id, const std::function<void(RemotePlugin&)>& work)
	{
		RemotePlugin* plugin = nullptr;
		{
			const std::scoped_lock lock(shared.mutex);
			const auto found = shared.instances.find(id);
			if (found == shared.instances.end())
				return;
			found->second.busy = true;
			plugin = found->second.plugin;
		}
		try
		{
			work(*plugin);
		}
		catch (const std::exception& error)
		{
			logging::error("A job of plugin instance {} failed: {}", id, std::string_view(error.what()));
		}
		{
			const std::scoped_lock lock(shared.mutex);
			shared.instances.at(id).busy = false;
		}
		shared.idle.notify_all();
	}

	std::future<std::unique_ptr<RemotePlugin>> HostManager::load(const PluginRef& plugin, plugin::Host* engineHost)
	{
		auto promise = std::make_shared<std::promise<std::unique_ptr<RemotePlugin>>>();
		std::future<std::unique_ptr<RemotePlugin>> result = promise->get_future();
		auto ref = std::make_shared<const PluginRef>(plugin); // so copying the job never throws
		post(*m_shared,
			[this, promise, ref, engineHost]
			{
				try
				{
					promise->set_value(loadHere(*ref, engineHost));
				}
				catch (...)
				{
					promise->set_exception(std::current_exception());
				}
			});
		return result;
	}

	std::unique_ptr<RemotePlugin> HostManager::loadHere(
		const PluginRef& plugin, plugin::Host* engineHost, BlockDeadlines blocks)
	{
		if (std::this_thread::get_id() != m_jobThreadId)
			throw std::logic_error("HostManager::loadHere runs on the job thread only");
		if (m_deactivated)
			throw std::runtime_error("third-party plugins are deactivated: GNUbase started in safe mode");
		std::unique_ptr<RemotePlugin> remote = make(plugin, engineHost, blocks);
		if (!remote->init())
			throw std::runtime_error("cannot create the plugin " + plugin.id);
		const plugin::Descriptor descriptor = remote->descriptor();
		std::function<void(const PluginRef&, const plugin::Descriptor&)> notify;
		{
			const std::scoped_lock lock(m_monitorMutex);
			notify = m_onPluginLoaded;
		}
		if (notify)
			notify(plugin, descriptor);
		return remote;
	}

	std::unique_ptr<RemotePlugin> HostManager::create(const PluginRef& plugin, plugin::Host* engineHost)
	{
		rt::assertNotRealtime("HostManager::create");
		if (std::this_thread::get_id() == m_jobThreadId)
			throw std::logic_error("HostManager::create waits for the job thread: use make there");
		auto promise = std::make_shared<std::promise<std::unique_ptr<RemotePlugin>>>();
		std::future<std::unique_ptr<RemotePlugin>> result = promise->get_future();
		auto ref = std::make_shared<const PluginRef>(plugin); // so copying the job never throws
		post(*m_shared,
			[this, promise, ref, engineHost]
			{
				try
				{
					promise->set_value(make(*ref, engineHost));
				}
				catch (...)
				{
					promise->set_exception(std::current_exception());
				}
			});
		return result.get();
	}

	HostingMode HostManager::mode() const
	{
		const std::scoped_lock lock(m_shared->mutex);
		return m_shared->mode;
	}

	std::map<std::string, HostingMode> HostManager::overrides() const
	{
		const std::scoped_lock lock(m_shared->mutex);
		return m_shared->overrides;
	}

	void HostManager::restoreHosting(HostingMode mode, std::map<std::string, HostingMode> overrides)
	{
		const std::scoped_lock lock(m_shared->mutex);
		m_shared->mode = mode;
		m_shared->overrides = std::move(overrides);
	}

	std::future<std::vector<std::string>> HostManager::setHosting(
		HostingMode mode, std::map<std::string, HostingMode> overrides)
	{
		{
			const std::scoped_lock lock(m_shared->mutex);
			m_shared->mode = mode;
			m_shared->overrides = std::move(overrides);
		}
		return reload();
	}

	std::future<std::vector<std::string>> HostManager::setMode(HostingMode mode)
	{
		{
			const std::scoped_lock lock(m_shared->mutex);
			m_shared->mode = mode;
		}
		return reload();
	}

	std::future<std::vector<std::string>> HostManager::setOverride(
		const std::string& plugin, std::optional<HostingMode> mode)
	{
		{
			const std::scoped_lock lock(m_shared->mutex);
			if (mode)
				m_shared->overrides[plugin] = *mode;
			else
				m_shared->overrides.erase(plugin);
		}
		return reload();
	}

	std::future<std::vector<std::string>> HostManager::reload()
	{
		auto promise = std::make_shared<std::promise<std::vector<std::string>>>();
		std::future<std::vector<std::string>> result = promise->get_future();
		post(*m_shared,
			[this, promise]
			{
				try
				{
					std::vector<std::string> errors = moveAll();
					{
						const std::scoped_lock lock(m_shared->mutex);
						m_shared->moves.push_back(errors);
					}
					report();
					promise->set_value(std::move(errors));
				}
				catch (...)
				{
					promise->set_exception(std::current_exception());
				}
			});
		return result;
	}

	std::vector<std::string> HostManager::moveAll()
	{
		// [job thread]
		std::vector<std::string> errors;
		std::vector<uint64_t> ids;
		{
			const std::scoped_lock lock(m_shared->mutex);
			for (const auto& [id, instance] : m_shared->instances)
				ids.push_back(id);
		}
		for (const uint64_t id : ids)
		{
			RemotePlugin* plugin = nullptr;
			std::string group;
			std::string bridge;
			{
				const std::scoped_lock lock(m_shared->mutex);
				const auto found = m_shared->instances.find(id);
				if (found == m_shared->instances.end() || found->second.plugin->failure() != Failure::None)
					continue;
				bridge = found->second.bridge;
				group = groupOf(*m_shared, id, found->second.ref, bridge);
				if (group == found->second.group && !awayFromGroup(found->second))
					continue;
				// The plugin stays while it moves: its destruction waits.
				found->second.busy = true;
				plugin = found->second.plugin;
			}
			std::shared_ptr<HostConnection> host;
			std::string error;
			bool moved = false;
			try
			{
				host = hostFor(group, bridge);
				moved = plugin->moveTo(host, error);
			}
			catch (const std::exception& exception)
			{
				error = exception.what();
			}
			if (!moved)
			{
				errors.push_back(std::to_string(id) + ": " + error);
				logging::warning("Cannot move plugin instance {} to the group {}: {}", id, group, error);
			}
			{
				const std::scoped_lock lock(m_shared->mutex);
				Instance& instance = m_shared->instances.at(id);
				if (moved)
				{
					instance.group = group;
					instance.host = std::move(host);
				}
				instance.busy = false;
			}
			m_shared->idle.notify_all();
		}
		std::vector<std::shared_ptr<HostConnection>> dropped;
		{
			const std::scoped_lock lock(m_shared->mutex);
			dropped = dropUnused(*m_shared);
		}
		return errors;
	}

	std::vector<HostManager::HostStatus> HostManager::hosts() const
	{
		const std::scoped_lock lock(m_shared->mutex);
		std::map<HostConnection*, HostStatus> hosts;
		for (const auto& [group, connections] : m_shared->hosts)
		{
			for (const std::shared_ptr<HostConnection>& connection : connections)
			{
				HostStatus& status = hosts[connection.get()];
				status.process = connection->processId();
				status.group = group;
				status.state = stateOf(*connection);
				status.log = connection->logFile();
			}
		}
		for (const auto& [id, instance] : m_shared->instances)
		{
			HostStatus& status = hosts[instance.host.get()];
			status.process = instance.host->processId();
			status.group = instance.group;
			status.state = stateOf(*instance.host);
			status.log = instance.host->logFile();
			status.instances.push_back({id, instance.ref.id, instance.plugin->failure() != Failure::None});
		}
		std::vector<HostStatus> list;
		list.reserve(hosts.size());
		for (auto& [connection, status] : hosts)
			list.push_back(std::move(status));
		std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.process < b.process; });
		return list;
	}

	uint64_t HostManager::instanceOf(const RemotePlugin& plugin) const
	{
		const std::scoped_lock lock(m_shared->mutex);
		for (const auto& [id, instance] : m_shared->instances)
		{
			if (instance.plugin == &plugin)
				return id;
		}
		return 0;
	}

	void HostManager::resetFailures(const std::function<bool(const std::string&, const std::string&)>& matches)
	{
		const std::scoped_lock lock(m_shared->mutex);
		for (auto counted = m_shared->failureCounts.begin(); counted != m_shared->failureCounts.end();)
		{
			if (matches(counted->first, counted->second.path))
				counted = m_shared->failureCounts.erase(counted);
			else
				++counted;
		}
		for (PluginFailure& failure : m_shared->failures)
		{
			if (matches(failure.plugin, failure.path))
				failure.blocklisted = false;
		}
	}

	std::vector<PluginFailure> HostManager::takeFailures()
	{
		const std::scoped_lock lock(m_shared->mutex);
		return std::exchange(m_shared->failures, {});
	}

	std::vector<PluginRecovery> HostManager::takeRecoveries()
	{
		const std::scoped_lock lock(m_shared->mutex);
		return std::exchange(m_shared->recoveries, {});
	}

	std::vector<std::vector<std::string>> HostManager::takeMoves()
	{
		const std::scoped_lock lock(m_shared->mutex);
		return std::exchange(m_shared->moves, {});
	}

	std::string HostManager::reloadInstance(uint64_t instance)
	{
		rt::assertNotRealtime("HostManager::reloadInstance");
		{
			const std::scoped_lock lock(m_shared->mutex);
			const auto found = m_shared->instances.find(instance);
			if (found == m_shared->instances.end())
				return "no plugin instance " + std::to_string(instance);
			if (found->second.plugin->failure() == Failure::None)
				return "the plugin instance " + std::to_string(instance) + " didn't fail";
		}
		post(*m_shared,
			[this, instance]
			{
				RemotePlugin* plugin = nullptr;
				PluginRef ref;
				std::string group;
				std::string bridge;
				std::shared_ptr<HostConnection> old;
				{
					const std::scoped_lock lock(m_shared->mutex);
					const auto found = m_shared->instances.find(instance);
					// A reload queued before this one may have brought it back already.
					if (found == m_shared->instances.end() || found->second.plugin->failure() == Failure::None)
						return;
					// A job uses the plugin: destroying it waits.
					found->second.busy = true;
					plugin = found->second.plugin;
					ref = found->second.ref;
					bridge = found->second.bridge;
					group = groupOf(*m_shared, instance, ref, bridge);
					old = found->second.host;
				}
				std::shared_ptr<HostConnection> host;
				std::string error;
				bool recovered = false;
				try
				{
					host = hostFor(group, bridge, old.get());
					recovered = plugin->reload(host, error);
				}
				catch (const std::exception& exception)
				{
					error = exception.what();
				}
				std::vector<std::shared_ptr<HostConnection>> dropped;
				{
					const std::scoped_lock lock(m_shared->mutex);
					Instance& record = m_shared->instances.at(instance);
					if (recovered)
					{
						record.group = std::move(group);
						record.host = std::move(host);
						record.reported = false;
						// Under the lock: the monitor never sees a live plugin with a failed host.
						plugin->recover();
					}
					record.busy = false;
					m_shared->recoveries.push_back({instance, ref.id, recovered, error});
					if (!recovered)
						dropped = dropUnused(*m_shared);
				}
				if (recovered)
					logging::info("Plugin instance {} ({}) reloaded in a new host process", instance, ref.id);
				else
					logging::warning("Cannot reload plugin instance {} ({}): {}", instance, ref.id, error);
				m_shared->idle.notify_all();
				report();
			});
		return {};
	}

	void HostManager::onReport(std::function<void()> callback)
	{
		const std::scoped_lock lock(m_monitorMutex);
		m_onReport = std::move(callback);
	}

	void HostManager::onRepeatedFailure(std::function<void(CommandContext&, const PluginFailure&)> callback)
	{
		const std::scoped_lock lock(m_monitorMutex);
		m_onRepeatedFailure = std::move(callback);
	}

	void HostManager::onPluginLoaded(std::function<void(const PluginRef&, const plugin::Descriptor&)> callback)
	{
		const std::scoped_lock lock(m_monitorMutex);
		m_onPluginLoaded = std::move(callback);
	}

	void HostManager::report()
	{
		std::function<void()> callback;
		{
			const std::scoped_lock lock(m_monitorMutex);
			callback = m_onReport;
		}
		if (callback)
			callback();
	}

	bool HostManager::kill(uint32_t process)
	{
		std::shared_ptr<HostConnection> host;
		{
			const std::scoped_lock lock(m_shared->mutex);
			for (const auto& [id, instance] : m_shared->instances)
			{
				if (instance.host->processId() == process)
					host = instance.host;
			}
			for (const auto& [group, connections] : m_shared->hosts)
			{
				for (const std::shared_ptr<HostConnection>& candidate : connections)
				{
					if (candidate->processId() == process)
						host = candidate;
				}
			}
		}
		if (!host)
			return false;
		host->kill(); // without a lock: the monitor and the plugin control thread go on meanwhile
		return true;
	}

	void HostManager::monitor()
	{
		std::unique_lock monitorLock(m_monitorMutex);
		while (!m_stopping)
		{
			m_monitorWake.wait_for(monitorLock, m_options.monitorInterval);
			if (m_stopping)
				break;
			bool found = false;
			{
				const std::scoped_lock lock(m_shared->mutex);
				// A crash counts against a plugin only if its process ran no other plugin's instances: a process that
				// runs several plugins can't say which one crashed it.
				std::map<uint32_t, std::set<std::string>> pluginsOfProcess;
				for (const auto& [id, instance] : m_shared->instances)
					pluginsOfProcess[instance.host->processId()].insert(instance.ref.id);
				// One crash of a host with several instances of the plugin counts once for the blocklist.
				std::set<std::string> counted;
				for (auto& [id, instance] : m_shared->instances)
				{
					const Failure failure = instance.plugin->failure();
					if (instance.reported || (failure == Failure::None && !instance.host->exited()))
						continue;
					// A plugin whose host is gone fails at once, without waiting for its next deadline.
					instance.plugin->fail(Failure::HostGone);
					PluginFailure report;
					report.instance = id;
					report.plugin = instance.ref.id;
					report.name = instance.plugin->descriptor().name;
					report.path = instance.ref.path;
					report.process = instance.host->processId();
					report.reason = "crashed";
					// A hang counts for the instance whose own block missed the deadline, a protocol break for the
					// instance that saw it; the other plugins of a hung host fail without being counted.
					bool attributable = pluginsOfProcess[report.process].size() == 1;
					if (failure == Failure::Deadline)
					{
						report.reason = "hung";
						instance.host->markHung();
						attributable = instance.plugin->causedFailure();
					}
					else if (failure == Failure::Protocol)
					{
						report.reason = "protocol";
						attributable = true;
					}
					FailureCount& failures = m_shared->failureCounts[report.plugin];
					failures.path = report.path;
					if (attributable && counted.insert(report.plugin).second)
						++failures.count;
					report.repeat = failures.count;
					report.blocklisted = report.repeat >= g_blockAfterFailures;
					logging::error("Plugin instance {} ({}) failed: its host process {} {}", id, report.plugin,
						report.process, report.reason);
					instance.reported = true;
					m_shared->failures.push_back(std::move(report));
					found = true;
				}
			}
			if (found && m_onReport)
			{
				const std::function<void()> callback = m_onReport;
				monitorLock.unlock();
				callback();
				monitorLock.lock();
			}
		}
	}

	void HostManager::registerCommands(Engine& engine)
	{
		const auto status = [this](const std::vector<std::string>& errors)
		{
			Json overrides = Json::object();
			for (const auto& [plugin, mode] : this->overrides())
				overrides[plugin] = toString(mode);
			Json hostList = Json::array();
			for (const HostStatus& host : hosts())
			{
				Json instances = Json::array();
				for (const InstanceStatus& instance : host.instances)
					instances.push_back(
						{{"instance", instance.instance}, {"plugin", instance.plugin}, {"failed", instance.failed}});
				hostList.push_back({{"process", host.process}, {"group", host.group}, {"state", host.state},
					{"log", host.log}, {"instances", std::move(instances)}});
			}
			Json result = {{"mode", toString(mode())}, {"defaultMode", toString(g_defaultHostingMode)},
				{"overrides", std::move(overrides)}, {"hosts", std::move(hostList)}, {"deactivated", deactivated()}};
			if (!errors.empty())
				result["errors"] = errors;
			return result;
		};

		engine.registerCommand(
			{"pluginhost.get", 1,
				"How plugins are grouped into plugin host processes, and the processes. mode: the hosting mode, "
				"\"shared\" (one process for every plugin), \"perVendor\", \"perPlugin\" or \"perInstance\", from the "
				"user setting plugins.hostingMode; defaultMode: the built-in default; overrides: plugin ids with a "
				"mode of their own, from plugins.hostingOverrides. hosts: each process with its id (process), its "
				"group (\"shared\", \"vendor:<vendor>\", \"plugin:<id>\" or \"instance:<instance>\", followed by "
				"\" (x86)\" or \" (x64)\" for a process that runs plugins of that other architecture), its state "
				"(\"running\", \"hung\" or \"exited\"), its log file's name in the log folder (log) and its plugin "
				"instances, whether they failed. deactivated: whether third-party plugins are deactivated, as GNUbase "
				"started in safe mode (--no-third-party-plugins): none loads.",
				Json{{"type", "object"}, {"additionalProperties", false}}, statusSchema(), true},
			[status](CommandContext&) { return status({}); });
		engine.registerCommand(
			{"pluginhost.setMode", 1,
				"Sets the hosting mode (see pluginhost.get), saves it in the plugins.hostingMode user setting and "
				"returns at once. Plugins whose process changes then move to their new process in the background, with "
				"their state, between two blocks, so they keep sounding the same. When they did, pluginhost.changed is "
				"emitted with the new status, and with the plugins that could not move and stay where they are in "
				"errors. The mode is restored when GNUbase starts.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"mode"})},
					{"properties", {{"mode", modeSchema(false)}}}},
				statusSchema(), false},
			[&engine, status](CommandContext& context)
			{
				const HostingMode mode = *parseHostingMode(context.parameters().at("mode").get<std::string>());
				engine.modifySetting(
					context, g_hostingModeSetting, [mode](const Json&) { return Json(toString(mode)); });
				return status({});
			});
		engine.registerCommand(
			{"pluginhost.setOverride", 1,
				"Gives a plugin (its id, e.g. \"clap:com.example.synth\") a hosting mode of its own, e.g. "
				"\"perInstance\" to isolate an unstable plugin, or removes its override with null, in the "
				"plugins.hostingOverrides user setting. Moves the plugin's instances like pluginhost.setMode, which "
				"emits pluginhost.changed when they moved. The overrides are restored when GNUbase starts.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"plugin", "mode"})},
					{"properties", {{"plugin", {{"type", "string"}}}, {"mode", modeSchema(true)}}}},
				statusSchema(), false},
			[&engine, status](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string& plugin = parameters.at("plugin").get<std::string>();
				const Json& mode = parameters.at("mode");
				engine.modifySetting(context, g_hostingOverridesSetting,
					[&plugin, &mode](const Json& current)
					{
						Json overrides = current.is_object() ? current : Json::object();
						if (mode.is_null())
							overrides.erase(plugin);
						else
							overrides[plugin] = toString(*parseHostingMode(mode.get<std::string>()));
						return overrides;
					});
				return status({});
			});
		engine.registerCommand(
			{"pluginhost.reload", 1,
				"Reloads a failed plugin instance (instance, as plugin.failed reports it) in a new host process, with "
				"the state the engine last saved of it or, without one, with the parameter values it last knew. "
				"Returns "
				"at once; plugin.recovered follows with the instance and plugin id when it runs again, or "
				"plugin.reloadFailed with the error. The engine keeps running while the plugin is reloaded.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"instance"})},
					{"properties", {{"instance", {{"type", "integer"}, {"minimum", 1}}}}}},
				Json{{"type", "object"}, {"properties", {{"instance", {{"type", "integer"}}}}},
					{"required", Json::array({"instance"})}, {"additionalProperties", false}},
				false},
			[this](CommandContext& context)
			{
				const uint64_t instance = context.parameters().at("instance").get<uint64_t>();
				const std::string error = reloadInstance(instance);
				if (!error.empty())
					throw CommandError(error);
				return Json{{"instance", instance}};
			});
		engine.registerCommand(
			{"pluginhost.check", 1,
				"Reports the plugins that failed since the last check because their host process crashed, missed a "
				"processing deadline (reason \"hung\") or broke the protocol, and emits plugin.failed for each with "
				"its instance, plugin id, name, file, process, reason, how often the plugin itself failed and was "
				"counted since GNUbase started or plugins.reactivate took it off the blocklist (repeat, from 1; 0 when "
				"only its host failed) and whether that put it on the blocklist (blocklisted). A failed plugin is "
				"bypassed and outputs silence. Also emits plugin.recovered or plugin.reloadFailed for each reload that "
				"was done, and "
				"pluginhost.changed for each hosting mode change whose moves are done. The engine runs this on its own "
				"as soon as a failure, a reload or the moves are done.",
				Json{{"type", "object"}, {"additionalProperties", false}},
				Json::parse(R"({"type": "object", "required": ["failures"], "properties": {
					"failures": {"type": "array", "items": {"type": "object"}},
					"recoveries": {"type": "array", "items": {"type": "object"}}}})"),
				false},
			[this, status](CommandContext& context)
			{
				std::function<void(CommandContext&, const PluginFailure&)> blocklist;
				{
					const std::scoped_lock lock(m_monitorMutex);
					blocklist = m_onRepeatedFailure;
				}
				Json failures = Json::array();
				for (const PluginFailure& failure : takeFailures())
				{
					Json entry = {{"instance", failure.instance}, {"plugin", failure.plugin}, {"name", failure.name},
						{"path", failure.path}, {"process", failure.process}, {"reason", failure.reason},
						{"repeat", failure.repeat}, {"blocklisted", failure.blocklisted}};
					context.emit("plugin.failed", entry);
					failures.push_back(std::move(entry));
					if (failure.blocklisted && blocklist)
					{
						try
						{
							blocklist(context, failure);
						}
						catch (const std::exception& error)
						{
							logging::error("Cannot blocklist the plugin {}: {}", failure.plugin, error.what());
						}
					}
				}
				Json recoveries = Json::array();
				for (const PluginRecovery& recovery : takeRecoveries())
				{
					Json entry = {{"instance", recovery.instance}, {"plugin", recovery.plugin}};
					if (recovery.recovered)
					{
						context.emit("plugin.recovered", entry);
					}
					else
					{
						entry["error"] = recovery.error;
						context.emit("plugin.reloadFailed", entry);
					}
					recoveries.push_back(std::move(entry));
				}
				for (const std::vector<std::string>& errors : takeMoves())
					context.emit("pluginhost.changed", status(errors));
				return Json{{"failures", std::move(failures)}, {"recoveries", std::move(recoveries)}};
			});
	}
}
