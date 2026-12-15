// SPDX-License-Identifier: GPL-3.0-or-later
// The plugin manager window's engine side (#117, reference manual pp. 999-1006): the plugins.* commands, which list
// the known plugins per format, hide them, reactivate blocklisted ones, and manage the plug-in collections. The
// window itself is the UI's; everything it shows comes from these commands. Collections are per kind of plugin
// (effect, instrument, note effect), each kind with its own active collection and its own Default (pp. 1000-1004).
#include "engine/plugins/pluginmanager.h"

#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginscanner.h"
#include "engine/processors/builtin.h"
#include "engine/settings/store.h"
#include "platform/files.h"
#include "platform/log.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::plugins
{
	namespace
	{
		constexpr const char* g_hiddenKey = "plugins.hidden";
		constexpr const char* g_blocklistKey = "plugins.blocklist";
		constexpr const char* g_scanCacheKey = "plugins.scanCache";
		constexpr const char* g_collectionsKey = "plugins.collections";
		constexpr const char* g_foldersKey = "plugins.folders";
		constexpr const char* g_defaultCollection = "Default";
		constexpr std::array g_kinds = {"effect", "instrument", "note-effect", "other"};
		constexpr auto g_defaultScanTimeout = std::chrono::milliseconds(30000);
		// Reactivating a plugin rescans its file with this timeout, the scan command's default.
		constexpr auto g_reactivateTimeout = g_defaultScanTimeout;
		// FNV-1a, for the scan cache's hash of a plugin file's contents.
		constexpr uint64_t g_fnvOffset = 14695981039346656037ull;
		constexpr uint64_t g_fnvPrime = 1099511628211ull;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		Json kindSchema()
		{
			return {{"type", "string"}, {"enum", Json::array({"effect", "instrument", "note-effect", "other"})}};
		}

		Json pluginSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"id", {{"type", "string"}}}, {"format", {{"type", "string"}}}, {"formatId", {{"type", "string"}}},
						{"name", {{"type", "string"}}}, {"vendor", {{"type", "string"}}},
						{"version", {{"type", "string"}}}, {"path", {{"type", "string"}}}, {"kind", kindSchema()},
						{"features", {{"type", "array"}, {"items", {{"type", "string"}}}}},
						{"hidden", {{"type", "boolean"}}}, {"blocklisted", {{"type", "boolean"}}},
						{"collections", {{"type", "array"}, {"items", {{"type", "string"}}}}},
						{"instances", {{"type", "integer"}, {"minimum", 0}}}}},
				{"required", Json::array({"id", "format", "name", "kind", "hidden", "blocklisted", "collections"})},
				{"additionalProperties", false}};
		}

		Json entrySchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"type", {{"type", "string"}, {"enum", Json::array({"plugin", "folder", "separator"})}}},
						{"id", {{"type", "string"}, {"minLength", 1}}},
						{"name", {{"type", "string"}, {"minLength", 1}}},
						{"plugins", {{"type", "array"}, {"items", {{"type", "string"}}}}}}},
				{"required", Json::array({"type"})}, {"additionalProperties", false}};
		}

		Json collectionSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"name", {{"type", "string"}}}, {"default", {{"type", "boolean"}}},
						{"entries", {{"type", "array"}, {"items", entrySchema()}}}}},
				{"required", Json::array({"name", "default", "entries"})}, {"additionalProperties", false}};
		}

		// One kind's collections: the active one's name, and the collections by name.
		Json kindStateSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"collections", {{"type", "array"}, {"items", collectionSchema()}}},
						{"activeCollection", {{"type", "string"}}}}},
				{"required", Json::array({"collections", "activeCollection"})}, {"additionalProperties", false}};
		}

		Json collectionsResultSchema()
		{
			return {{"type", "object"},
				{"properties", {{"collections", {{"type", "object"}, {"additionalProperties", kindStateSchema()}}}}},
				{"required", Json::array({"collections"})}, {"additionalProperties", false}};
		}

		Json pluginIdSchema()
		{
			return {{"type", "string"}, {"minLength", 1}};
		}

		// One file in a scan's result: what it has, and whether the cache answered instead of a host process.
		Json scanFileSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"path", {{"type", "string"}, {"minLength", 1}}}, {"format", {{"type", "string"}}},
						{"plugins", {{"type", "array"}, {"items", pluginIdSchema()}}},
						{"cached", {{"type", "boolean"}}}}},
				{"required", Json::array({"path", "format", "plugins", "cached"})}, {"additionalProperties", false}};
		}

		// One entry a scan put on the blocklist.
		Json scanBlockedSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"id", {{"type", "string"}, {"minLength", 1}}}, {"path", {{"type", "string"}, {"minLength", 1}}},
						{"reason", {{"type", "string"}}}}},
				{"required", Json::array({"id", "path", "reason"})}, {"additionalProperties", false}};
		}

		// What one scan found: its files and the entries it put on the blocklist.
		Json scanResultSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"plugins", {{"type", "array"}, {"items", scanFileSchema()}}},
						{"blocklisted", {{"type", "array"}, {"items", scanBlockedSchema()}}}}},
				{"required", Json::array({"plugins", "blocklisted"})}, {"additionalProperties", false}};
		}

		Json nameSchema()
		{
			return {{"type", "string"}, {"minLength", 1}};
		}

		// The ids a blocklist holds.
		std::vector<std::string> blocklisted(const Json& blocklist)
		{
			std::vector<std::string> ids;
			for (const Json& entry : blocklist)
				ids.push_back(entry.at("id").get<std::string>());
			return ids;
		}

		bool contains(const Json& ids, const std::string& id)
		{
			return std::find(ids.begin(), ids.end(), id) != ids.end();
		}

		// Whether a collection's entries hold a plugin, directly or in a folder.
		bool holdsPlugin(const Json& entries, const std::string& id)
		{
			return std::any_of(entries.begin(), entries.end(),
				[&id](const Json& entry)
				{
					return (entry.at("type") == "plugin" && entry.at("id") == id) ||
						(entry.at("type") == "folder" && contains(entry.at("plugins"), id));
				});
		}

		Json descriptorJson(const plugin::Descriptor& descriptor)
		{
			return {{"id", descriptor.id}, {"format", descriptor.format}, {"formatId", descriptor.formatId},
				{"name", descriptor.name}, {"vendor", descriptor.vendor}, {"version", descriptor.version},
				{"features", descriptor.features}};
		}

		std::optional<plugin::Descriptor> descriptorFromJson(const Json& value)
		{
			if (!value.is_object())
				return std::nullopt;
			plugin::Descriptor descriptor;
			const auto read = [&value](const char* key, std::string& out)
			{
				const auto found = value.find(key);
				if (found == value.end() || !found->is_string())
					return false;
				out = found->get<std::string>();
				return true;
			};
			if (!read("id", descriptor.id) || !read("format", descriptor.format) ||
				!read("formatId", descriptor.formatId) || !read("name", descriptor.name) ||
				!read("vendor", descriptor.vendor) || !read("version", descriptor.version))
				return std::nullopt;
			if (const auto features = value.find("features"); features != value.end())
			{
				if (!features->is_array())
					return std::nullopt;
				for (const Json& feature : *features)
				{
					if (!feature.is_string())
						return std::nullopt;
					descriptor.features.push_back(feature.get<std::string>());
				}
			}
			return descriptor;
		}

		// What the scan cache keeps of a file: when it changed and what it holds.
		struct FileKey
		{
			int64_t modified = 0;
			uint64_t size = 0;
			std::string hash;
		};

		// What a file's modification time and size say about it, without reading its contents.
		struct FileStamp
		{
			int64_t modified = 0;
			uint64_t size = 0;
		};

		void mix(uint64_t& hash, const void* data, size_t size)
		{
			const auto* bytes = static_cast<const unsigned char*>(data);
			for (size_t i = 0; i < size; ++i)
			{
				hash ^= bytes[i];
				hash *= g_fnvPrime;
			}
		}

		std::optional<uint64_t> mixFile(uint64_t hash, const std::filesystem::path& file)
		{
			std::ifstream stream(file, std::ios::binary);
			if (!stream)
				return std::nullopt;
			std::array<char, 1 << 16> buffer{};
			while (stream)
			{
				stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
				mix(hash, buffer.data(), static_cast<size_t>(stream.gcount()));
			}
			if (stream.bad())
				return std::nullopt;
			return hash;
		}

		// A file's contents, or for a bundle, its files' names and contents, as one hash. A path that can't be read has
		// none, so a scan of it is never taken from the cache.
		std::optional<std::string> hashPath(const std::filesystem::path& path)
		{
			std::error_code error;
			const std::filesystem::file_status status = std::filesystem::status(path, error);
			if (error)
				return std::nullopt;
			uint64_t hash = g_fnvOffset;
			if (std::filesystem::is_regular_file(status))
			{
				const std::optional<uint64_t> mixed = mixFile(hash, path);
				if (!mixed)
					return std::nullopt;
				hash = *mixed;
			}
			else if (std::filesystem::is_directory(status))
			{
				std::vector<std::filesystem::path> files;
				std::filesystem::recursive_directory_iterator it(
					path, std::filesystem::directory_options::skip_permission_denied, error);
				const std::filesystem::recursive_directory_iterator end;
				for (; !error && it != end; it.increment(error))
				{
					std::error_code typeError;
					if (it->is_regular_file(typeError))
						files.push_back(it->path());
				}
				if (error)
					return std::nullopt;
				std::sort(files.begin(), files.end());
				for (const std::filesystem::path& file : files)
				{
					const std::string relative = std::filesystem::relative(file, path, error).generic_string();
					if (error)
						return std::nullopt;
					mix(hash, relative.data(), relative.size());
					const std::optional<uint64_t> mixed = mixFile(hash, file);
					if (!mixed)
						return std::nullopt;
					hash = *mixed;
				}
			}
			else
			{
				return std::nullopt;
			}
			std::array<char, 17> text{};
			std::snprintf(text.data(), text.size(), "%016llx", static_cast<unsigned long long>(hash));
			return std::string(text.data());
		}

		// A file's size and modification time, or for a bundle the total size of its files and the newest time of the
		// bundle and its entries. Cheap enough to check without reading any file's contents.
		std::optional<FileStamp> fileStamp(const std::filesystem::path& path)
		{
			std::error_code error;
			const std::filesystem::file_status status = std::filesystem::status(path, error);
			if (error)
				return std::nullopt;
			if (std::filesystem::is_regular_file(status))
			{
				const std::filesystem::file_time_type modified = std::filesystem::last_write_time(path, error);
				if (error)
					return std::nullopt;
				const uintmax_t size = std::filesystem::file_size(path, error);
				if (error)
					return std::nullopt;
				return FileStamp{
					static_cast<int64_t>(modified.time_since_epoch().count()), static_cast<uint64_t>(size)};
			}
			if (!std::filesystem::is_directory(status))
				return std::nullopt;
			const std::filesystem::file_time_type rootModified = std::filesystem::last_write_time(path, error);
			if (error)
				return std::nullopt;
			std::filesystem::file_time_type newest = rootModified;
			uint64_t total = 0;
			std::filesystem::recursive_directory_iterator it(
				path, std::filesystem::directory_options::skip_permission_denied, error);
			const std::filesystem::recursive_directory_iterator end;
			for (; !error && it != end; it.increment(error))
			{
				std::error_code entryError;
				const std::filesystem::file_time_type modified =
					std::filesystem::last_write_time(it->path(), entryError);
				if (!entryError && modified > newest)
					newest = modified;
				entryError.clear();
				if (!it->is_regular_file(entryError) || entryError)
					continue;
				const uintmax_t size = std::filesystem::file_size(it->path(), entryError);
				if (!entryError)
					total += static_cast<uint64_t>(size);
			}
			if (error)
				return std::nullopt;
			return FileStamp{static_cast<int64_t>(newest.time_since_epoch().count()), total};
		}

		std::optional<FileKey> fileKey(const std::string& path, const FileStamp& stamp)
		{
			const std::optional<std::string> hash = hashPath(std::filesystem::u8path(path));
			if (!hash)
				return std::nullopt;
			return FileKey{stamp.modified, stamp.size, *hash};
		}

		// What the cache found in this file with that stamp, or nothing.
		std::optional<plugin::remote::ScanResult> cachedScan(
			const Json& cache, const std::string& path, const FileStamp& stamp)
		{
			if (!cache.is_array())
				return std::nullopt;
			for (const Json& entry : cache)
			{
				if (!entry.is_object())
					continue;
				const auto entryPath = entry.find("path");
				const auto entryModified = entry.find("modified");
				const auto entrySize = entry.find("size");
				const auto entryFormat = entry.find("format");
				const auto entryPlugins = entry.find("plugins");
				if (entryPath == entry.end() || !entryPath->is_string() || entryPath->get<std::string>() != path)
					continue;
				if (entryModified == entry.end() || !entryModified->is_number_integer() ||
					entryModified->get<int64_t>() != stamp.modified)
					continue;
				if (entrySize == entry.end() || !entrySize->is_number_integer() ||
					entrySize->get<uint64_t>() != stamp.size)
					continue;
				if (entryFormat == entry.end() || !entryFormat->is_string() || entryPlugins == entry.end() ||
					!entryPlugins->is_array())
					continue;
				plugin::remote::ScanResult result;
				result.format = entryFormat->get<std::string>();
				bool valid = true;
				for (const Json& plugin : *entryPlugins)
				{
					std::optional<plugin::Descriptor> descriptor = descriptorFromJson(plugin);
					if (!descriptor)
					{
						valid = false;
						break;
					}
					result.plugins.push_back(std::move(*descriptor));
				}
				if (valid)
					return result;
			}
			return std::nullopt;
		}

		Json withScanCache(
			Json cache, const std::string& path, const FileKey& key, const plugin::remote::ScanResult& result)
		{
			if (!cache.is_array())
				cache = Json::array();
			Json plugins = Json::array();
			for (const plugin::Descriptor& descriptor : result.plugins)
				plugins.push_back(descriptorJson(descriptor));
			Json entry = {{"path", path}, {"modified", key.modified}, {"size", key.size}, {"hash", key.hash},
				{"format", result.format}, {"plugins", std::move(plugins)}};
			for (Json& cached : cache)
			{
				if (!cached.is_object())
					continue;
				const auto cachedPath = cached.find("path");
				if (cachedPath != cached.end() && cachedPath->is_string() && cachedPath->get<std::string>() == path)
				{
					cached = std::move(entry);
					return cache;
				}
			}
			cache.push_back(std::move(entry));
			return cache;
		}

		Json withoutScanCache(Json cache, const std::string& path)
		{
			if (!cache.is_array())
				return Json::array();
			cache.erase(std::remove_if(cache.begin(), cache.end(),
							[&path](const Json& cached)
							{
								if (!cached.is_object())
									return false;
								const auto cachedPath = cached.find("path");
								return cachedPath != cached.end() && cachedPath->is_string() &&
									cachedPath->get<std::string>() == path;
							}),
				cache.end());
			return cache;
		}

		// The plugin files in the folders: .clap files or bundles and .vst3 modules or bundles, recursively, sorted.
		// A bundle is one plugin file, so its contents aren't searched.
		std::vector<std::string> collectPluginFiles(const std::vector<std::filesystem::path>& folders)
		{
			std::set<std::string> files;
			for (const std::filesystem::path& folder : folders)
			{
				std::error_code error;
				if (!std::filesystem::is_directory(folder, error) || error)
					continue;
				std::filesystem::recursive_directory_iterator it(
					folder, std::filesystem::directory_options::skip_permission_denied, error);
				const std::filesystem::recursive_directory_iterator end;
				for (; !error && it != end; it.increment(error))
				{
					const std::filesystem::path path = it->path();
					std::string extension = path.extension().u8string();
					std::transform(extension.begin(), extension.end(), extension.begin(),
						[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
					if (extension != ".clap" && extension != ".vst3")
						continue;
					std::error_code typeError;
					const bool bundle = it->is_directory(typeError);
					if (bundle)
						it.disable_recursion_pending();
					if (bundle || it->is_regular_file(typeError))
						files.insert(path.u8string());
				}
			}
			return {files.begin(), files.end()};
		}
	}

	// The folders that plugins.scan without paths scans (docs/features/plugin-manager.md).
	std::vector<std::filesystem::path> pluginFolders(
		files::Os os, const files::Environment& environment, const Json& configured)
	{
		std::vector<std::filesystem::path> folders;
		const auto variable = [&environment](const char* name) -> std::optional<std::filesystem::path>
		{
			std::optional<std::filesystem::path> value = environment(name);
			if (value && value->empty())
				return std::nullopt;
			return value;
		};
		const bool isolated = variable(g_noStandardPluginFoldersVariable).has_value();
		if (!isolated)
		{
			if (os == files::Os::Windows)
			{
				std::optional<std::filesystem::path> common = variable("COMMONPROGRAMFILES");
				if (!common)
					if (const std::optional<std::filesystem::path> programs = variable("PROGRAMFILES"))
						common = *programs / "Common Files";
				if (common)
				{
					folders.push_back(*common / "CLAP");
					folders.push_back(*common / "VST3");
				}
				if (const std::optional<std::filesystem::path> local = variable("LOCALAPPDATA"))
				{
					folders.push_back(*local / "Programs" / "Common" / "CLAP");
					folders.push_back(*local / "Programs" / "Common" / "VST3");
				}
			}
			else if (os == files::Os::MacOs)
			{
				folders.emplace_back("/Library/Audio/Plug-Ins/CLAP");
				folders.emplace_back("/Library/Audio/Plug-Ins/VST3");
				if (const std::optional<std::filesystem::path> home = variable("HOME"))
				{
					folders.push_back(*home / "Library/Audio/Plug-Ins/CLAP");
					folders.push_back(*home / "Library/Audio/Plug-Ins/VST3");
				}
			}
			else
			{
				folders.emplace_back("/usr/lib/clap");
				folders.emplace_back("/usr/local/lib/clap");
				folders.emplace_back("/usr/lib/vst3");
				folders.emplace_back("/usr/local/lib/vst3");
				if (const std::optional<std::filesystem::path> home = variable("HOME"))
				{
					folders.push_back(*home / ".clap");
					folders.push_back(*home / ".vst3");
				}
			}
			if (const std::optional<std::filesystem::path> clapPath = variable("CLAP_PATH"))
			{
				const std::string list = clapPath->u8string();
				const char separator = os == files::Os::Windows ? ';' : ':';
				size_t start = 0;
				while (start <= list.size())
				{
					const size_t end = list.find(separator, start);
					const std::string item = list.substr(start, end == std::string::npos ? end : end - start);
					if (!item.empty())
						folders.push_back(std::filesystem::u8path(item));
					if (end == std::string::npos)
						break;
					start = end + 1;
				}
			}
		}
		if (configured.is_array())
			for (const Json& entry : configured)
				if (entry.is_string() && !entry.get<std::string>().empty())
					folders.push_back(std::filesystem::u8path(entry.get<std::string>()));
		return folders;
	}

	struct PluginManager::PendingScans
	{
		// One file a scan job looked at: what it has or why it failed, and the key the cache uses for it.
		struct File
		{
			std::string path;
			bool found = false; // result holds what the file has
			plugin::remote::ScanResult result;
			std::string error;   // why it failed, when not found
			bool hasKey = false; // key holds the file's modification time and hash
			FileKey key;
			bool cached = false;
		};

		// What one scan job found, waiting for the command thread to apply it.
		struct Outcome
		{
			std::vector<File> files;
		};

		// Hashes and scans every file. It touches neither the settings, the known plugins nor a command context: the
		// command thread applies the outcome. With stop, it ends early while *stop is true.
		static Outcome scan(const std::string& executable, const std::vector<std::string>& paths,
			const std::vector<std::filesystem::path>& folders, std::chrono::milliseconds timeout, bool useCache,
			const Json& cache, const std::atomic<bool>* stop)
		{
			const PluginScanner scanner(std::filesystem::u8path(executable));
			Outcome outcome;
			const std::vector<std::string> files = paths.empty() ? collectPluginFiles(folders) : paths;
			for (const std::string& path : files)
			{
				if (stop != nullptr && stop->load(std::memory_order_acquire))
					break;
				File file;
				file.path = path;
				const std::optional<FileStamp> stamp = fileStamp(std::filesystem::u8path(path));
				if (useCache && stamp)
				{
					if (const auto hit = cachedScan(cache, path, *stamp))
					{
						file.result = *hit;
						file.found = true;
						file.cached = true;
					}
				}
				if (!file.found)
				{
					if (stamp)
					{
						if (const std::optional<FileKey> key = fileKey(path, *stamp))
						{
							file.key = *key;
							file.hasKey = true;
						}
					}
					const PluginScanner::Result scanned = scanner.scan(path, timeout, stop);
					if (stop != nullptr && stop->load(std::memory_order_acquire))
						break;
					if (scanned.found)
					{
						file.result = *scanned.found;
						file.found = true;
					}
					else
					{
						file.error = scanned.error;
					}
				}
				outcome.files.push_back(std::move(file));
			}
			return outcome;
		}

		std::mutex mutex;
		std::vector<Outcome> outcomes;
	};

	PluginManager::PluginManager(Engine& engine, settings::Store& store, HostManager& hosts)
		: m_engine(engine), m_store(store), m_hosts(hosts), m_pendingScans(std::make_shared<PendingScans>())
	{
		for (const processors::BuiltinInfo& info : processors::builtins())
		{
			plugin::Descriptor descriptor;
			descriptor.id = "builtin:" + info.id;
			descriptor.format = "builtin";
			descriptor.formatId = info.id;
			descriptor.name = info.name;
			descriptor.vendor = "GNUbase";
			descriptor.features = {info.instrument ? "instrument" : "audio-effect"};
			m_known.emplace(descriptor.id, Known{descriptor, {}, {}});
		}
		m_scanThread = std::thread([this] { scanJobs(); });
	}

	PluginManager::~PluginManager()
	{
		{
			const std::scoped_lock lock(m_scanMutex);
			m_scanStopping = true;
		}
		m_scanWake.notify_all();
		if (m_scanThread.joinable())
			m_scanThread.join();
	}

	void PluginManager::scanJobs()
	{
		for (;;)
		{
			std::function<void()> job;
			{
				std::unique_lock lock(m_scanMutex);
				m_scanWake.wait(
					lock, [this] { return m_scanStopping.load(std::memory_order_acquire) || !m_scanJobs.empty(); });
				if (m_scanStopping.load(std::memory_order_acquire))
					return;
				job = std::move(m_scanJobs.front());
				m_scanJobs.pop_front();
			}
			try
			{
				job();
			}
			catch (const std::exception& error)
			{
				logging::error("A plugin scan failed: {}", std::string_view(error.what()));
			}
		}
	}

	bool PluginManager::noteLoaded(const PluginRef& ref, const plugin::Descriptor& descriptor)
	{
		const std::scoped_lock lock(m_mutex);
		const auto [it, inserted] = m_known.try_emplace(ref.id, Known{descriptor, ref.path, {}});
		if (!inserted && it->second.path.empty() && !ref.path.empty())
			it->second.path = ref.path; // the scan's entry had no file yet
		return inserted;
	}

	std::string PluginManager::kindOf(const plugin::Descriptor& descriptor)
	{
		for (const std::string& feature : descriptor.features)
		{
			if (feature == "instrument")
				return "instrument";
			if (feature == "audio-effect" || feature == "analyzer")
				return "effect";
			if (feature == "note-effect")
				return "note-effect";
		}
		return "other";
	}

	bool PluginManager::blocklist(
		CommandContext& context, const std::string& id, const std::string& path, const std::string& reason)
	{
		bool added = false;
		m_engine.modifySetting(context, g_blocklistKey,
			[&](const Json& current)
			{
				Json list = current.is_array() ? current : Json::array();
				if (std::any_of(list.begin(), list.end(), [&id](const Json& entry) { return entry.at("id") == id; }))
					return list;
				list.push_back({{"id", id}, {"path", path}, {"reason", reason}});
				added = true;
				return list;
			});
		if (!added)
			return false;
		Json plugin = entry(id);
		if (plugin.is_null())
			plugin = {{"id", id}, {"blocklisted", true}};
		else
			plugin["blocklisted"] = true;
		context.emit("plugins.changed", {{"plugins", Json::array({std::move(plugin)})}});
		return true;
	}

	std::optional<PluginManager::Known> PluginManager::lookup(const std::string& id) const
	{
		const std::scoped_lock lock(m_mutex);
		const auto found = m_known.find(id);
		return found != m_known.end() ? std::optional<Known>(found->second) : std::nullopt;
	}

	// One kind's part of the plugins.collections setting, or its default when the file has none.
	Json PluginManager::kindValue(const Json& setting, const std::string& kind)
	{
		if (setting.is_object() && setting.contains(kind) && setting.at(kind).is_object())
			return setting.at(kind);
		return Json{{"active", g_defaultCollection}, {"collections", Json::object()}};
	}

	// The Default collection of a kind: its stored entries, then every known plugin of the kind that is not
	// blocklisted and not in them yet — every plugin found joins the Default (reference manual p. 999).
	Json PluginManager::defaultEntries(const std::string& kind, const Json& stored) const
	{
		Json entries = stored.is_array() ? stored : Json::array();
		std::vector<std::pair<std::string, std::string>> byName; // name, id
		{
			const std::scoped_lock lock(m_mutex);
			for (const auto& [id, known] : m_known)
				if (kindOf(known.descriptor) == kind)
					byName.emplace_back(known.descriptor.name, id);
		}
		std::sort(byName.begin(), byName.end());
		const std::vector<std::string> blocked = blocklisted(m_store.value(g_blocklistKey));
		for (const auto& [name, id] : byName)
			if (std::find(blocked.begin(), blocked.end(), id) == blocked.end() && !holdsPlugin(entries, id))
				entries.push_back({{"type", "plugin"}, {"id", id}});
		return entries;
	}

	// A kind's collections as a list: the Default one first, then the others by name.
	std::vector<std::pair<std::string, Json>> PluginManager::collectionList(
		const Json& kindSetting, const std::string& kind) const
	{
		std::vector<std::pair<std::string, Json>> list;
		const Json& collections = kindSetting.at("collections");
		if (collections.contains(g_defaultCollection))
			list.emplace_back(g_defaultCollection, defaultEntries(kind, collections.at(g_defaultCollection)));
		else
			list.emplace_back(g_defaultCollection, defaultEntries(kind, Json::array()));
		for (const auto& item : collections.items())
			if (item.key() != g_defaultCollection)
				list.emplace_back(item.key(), item.value());
		return list;
	}

	Json PluginManager::kindState(const Json& kindSetting, const std::string& kind) const
	{
		Json list = Json::array();
		for (const auto& [name, entries] : collectionList(kindSetting, kind))
			list.push_back({{"name", name}, {"default", name == g_defaultCollection}, {"entries", entries}});
		return {{"activeCollection", kindSetting.at("active")}, {"collections", std::move(list)}};
	}

	Json PluginManager::entryJson(const std::string& id, const Known& known, const Json& settingsValue) const
	{
		const Json& hidden = settingsValue.at("hidden");
		const Json& blocklist = settingsValue.at("blocklist");
		const Json& collections = settingsValue.at("collections");
		const std::string kind = kindOf(known.descriptor);
		Json names = Json::array();
		for (const auto& [name, entries] : collectionList(kindValue(collections, kind), kind))
			if (holdsPlugin(entries, id))
				names.push_back(name);
		return {{"id", id}, {"format", known.descriptor.format}, {"formatId", known.descriptor.formatId},
			{"name", known.descriptor.name}, {"vendor", known.descriptor.vendor}, {"version", known.descriptor.version},
			{"path", known.path}, {"kind", kind}, {"features", known.descriptor.features},
			{"hidden", contains(hidden, id)}, {"blocklisted", contains(Json(blocklisted(blocklist)), id)},
			{"collections", std::move(names)}};
	}

	Json PluginManager::entry(const std::string& id) const
	{
		const auto known = lookup(id);
		if (!known)
			return nullptr;
		const Json settingsValue = Json{{"hidden", m_store.value(g_hiddenKey)},
			{"blocklist", m_store.value(g_blocklistKey)}, {"collections", m_store.value(g_collectionsKey)}};
		return entryJson(id, *known, settingsValue);
	}

	std::optional<PluginRef> PluginManager::ref(const std::string& id) const
	{
		const auto known = lookup(id);
		if (!known)
			return std::nullopt;
		return PluginRef{id, known->path, known->descriptor.vendor};
	}

	std::string PluginManager::fileHash(const std::string& id) const
	{
		const auto known = lookup(id);
		return known ? known->hash : std::string();
	}

	bool PluginManager::isInstrument(const std::string& id) const
	{
		const auto known = lookup(id);
		return known.has_value() && kindOf(known->descriptor) == "instrument";
	}

	bool PluginManager::hidden(const std::string& id) const
	{
		return contains(m_store.value(g_hiddenKey), id);
	}

	bool PluginManager::inActiveCollection(const std::string& id) const
	{
		const auto known = lookup(id);
		if (!known)
			return false;
		const std::string kind = kindOf(known->descriptor);
		const Json kindSetting = kindValue(m_store.value(g_collectionsKey), kind);
		const std::string& active = kindSetting.at("active").get<std::string>();
		for (const auto& [name, entries] : collectionList(kindSetting, kind))
			if (name == active)
				return holdsPlugin(entries, id);
		return false;
	}

	Json PluginManager::get() const
	{
		const Json settingsValue = Json{{"hidden", m_store.value(g_hiddenKey)},
			{"blocklist", m_store.value(g_blocklistKey)}, {"collections", m_store.value(g_collectionsKey)}};
		std::map<std::string, Known> known;
		{
			const std::scoped_lock lock(m_mutex);
			known = m_known;
		}
		std::vector<Json> plugins;
		std::vector<std::string> formats;
		for (const auto& [id, entry] : known)
		{
			plugins.push_back(entryJson(id, entry, settingsValue));
			if (std::find(formats.begin(), formats.end(), entry.descriptor.format) == formats.end())
				formats.push_back(entry.descriptor.format);
		}
		std::sort(plugins.begin(), plugins.end(),
			[](const Json& a, const Json& b)
			{
				if (a.at("format") != b.at("format"))
					return a.at("format") < b.at("format");
				if (a.at("name") != b.at("name"))
					return a.at("name") < b.at("name");
				return a.at("id") < b.at("id");
			});
		std::sort(formats.begin(), formats.end());
		Json collections = Json::object();
		for (const char* kind : g_kinds)
			collections[kind] = kindState(kindValue(settingsValue.at("collections"), kind), kind);
		return {{"formats", std::move(formats)}, {"plugins", std::move(plugins)},
			{"blocklist", settingsValue.at("blocklist")}, {"collections", std::move(collections)}};
	}

	void PluginManager::startStartupScan()
	{
		if (m_hosts.deactivated())
			return;
		const std::vector<std::filesystem::path> folders =
			pluginFolders(files::currentOs(), files::processEnvironment, m_store.value(g_foldersKey));
		startScan({}, folders, g_defaultScanTimeout, true, false);
	}

	void PluginManager::startScan(std::vector<std::string> paths, std::vector<std::filesystem::path> folders,
		std::chrono::milliseconds timeout, bool useCache, bool reportEmpty)
	{
		const std::string executable = m_hosts.executable().string();
		const Json cache = m_store.value(g_scanCacheKey);
		const std::shared_ptr<PendingScans> pending = m_pendingScans;
		Engine* engine = &m_engine;
		const std::atomic<bool>* stop = &m_scanStopping;
		std::function<void()> job = [stop, pending, engine, executable, paths = std::move(paths), timeout, useCache,
										cache, reportEmpty, folders = std::move(folders)]
		{
			PendingScans::Outcome outcome =
				PendingScans::scan(executable, paths, folders, timeout, useCache, cache, stop);
			if (stop->load(std::memory_order_acquire))
				return;
			if (outcome.files.empty() && !reportEmpty)
				return;
			{
				const std::scoped_lock lock(pending->mutex);
				pending->outcomes.push_back(std::move(outcome));
			}
			engine->post("plugins.check");
		};
		{
			const std::scoped_lock lock(m_scanMutex);
			if (m_scanStopping.load(std::memory_order_acquire))
				return;
			m_scanJobs.push_back(std::move(job));
		}
		m_scanWake.notify_one();
	}

	Json PluginManager::applyScans(CommandContext& context)
	{
		std::vector<PendingScans::Outcome> outcomes;
		{
			const std::scoped_lock lock(m_pendingScans->mutex);
			outcomes = std::exchange(m_pendingScans->outcomes, {});
		}
		Json scans = Json::array();
		for (const PendingScans::Outcome& outcome : outcomes)
		{
			Json files = Json::array();
			Json blocked = Json::array();
			Json added = Json::array();
			Json cache = m_store.value(g_scanCacheKey);
			bool cacheChanged = false;
			for (const PendingScans::File& file : outcome.files)
			{
				if (file.found)
				{
					Json ids = Json::array();
					for (const plugin::Descriptor& descriptor : file.result.plugins)
					{
						if (noteLoaded(PluginRef{descriptor.id, file.path, descriptor.vendor}, descriptor))
							added.push_back(descriptor.id);
						if (file.hasKey)
						{
							const std::scoped_lock lock(m_mutex);
							if (const auto known = m_known.find(descriptor.id); known != m_known.end())
								known->second.hash = file.key.hash;
						}
						ids.push_back(descriptor.id);
					}
					files.push_back({{"path", file.path}, {"format", file.result.format}, {"plugins", std::move(ids)},
						{"cached", file.cached}});
					// A file that loads again comes off the blocklist, as the scan of new and blocked plug-ins does.
					unblocklist(context, file.path);
					if (!file.cached && file.hasKey)
					{
						cache = withScanCache(std::move(cache), file.path, file.key, file.result);
						cacheChanged = true;
					}
				}
				else
				{
					// The file's plugins never reported their ids, so the file itself is the entry, by its path.
					blocklist(context, file.path, file.path, file.error);
					blocked.push_back({{"id", file.path}, {"path", file.path}, {"reason", file.error}});
					if (file.hasKey)
					{
						Json cleared = withoutScanCache(cache, file.path);
						if (cleared != cache)
							cacheChanged = true;
						cache = std::move(cleared);
					}
				}
			}
			if (cacheChanged)
				m_store.set(g_scanCacheKey, std::move(cache));
			if (!added.empty())
				context.emit("plugins.changed", {{"added", std::move(added)}});
			Json result = {{"plugins", std::move(files)}, {"blocklisted", std::move(blocked)}};
			context.emit("plugins.scanned", result);
			scans.push_back(std::move(result));
		}
		return {{"scans", std::move(scans)}};
	}

	bool PluginManager::unblocklist(CommandContext& context, const std::string& path)
	{
		const Json current = m_store.value(g_blocklistKey);
		const bool blocked = current.is_array() &&
			std::any_of(current.begin(), current.end(),
				[&path](const Json& entry)
				{
					const auto entryPath = entry.is_object() ? entry.find("path") : entry.end();
					return entryPath != entry.end() && entryPath->is_string() && entryPath->get<std::string>() == path;
				});
		if (!blocked)
			return false;
		Json removed = Json::array();
		m_engine.modifySetting(context, g_blocklistKey,
			[&path, &removed](const Json& list)
			{
				Json kept = Json::array();
				for (const Json& entry : list.is_array() ? list : Json::array())
				{
					const auto entryPath = entry.is_object() ? entry.find("path") : entry.end();
					if (entryPath != entry.end() && entryPath->is_string() && entryPath->get<std::string>() == path)
					{
						const auto id = entry.find("id");
						if (id != entry.end() && id->is_string())
							removed.push_back(id->get<std::string>());
						continue;
					}
					kept.push_back(entry);
				}
				return kept;
			});
		if (removed.empty())
			return false;
		Json changed = Json::array();
		for (const Json& id : removed)
			changed.push_back({{"id", id}, {"blocklisted", false}});
		context.emit("plugins.changed", {{"plugins", std::move(changed)}});
		return true;
	}

	void PluginManager::checkEntry(const Json& entry)
	{
		const std::string& type = entry.at("type").get<std::string>();
		if (type == "plugin")
			require(entry.size() == 2 && entry.contains("id"), R"(a plugin entry is {"type": "plugin", "id": ...})");
		else if (type == "folder")
			require(entry.size() == 3 && entry.contains("name") && entry.contains("plugins"),
				R"(a folder entry is {"type": "folder", "name": ..., "plugins": [...]})");
		else
			require(entry.size() == 1, R"(a separator entry is {"type": "separator"})");
	}

	Json PluginManager::setCollections(
		CommandContext& context, const std::string& kind, const std::function<Json(Json&)>& change)
	{
		const Json value = m_engine.modifySetting(context, g_collectionsKey,
			[&change, &kind](const Json& current)
			{
				Json value = current.is_object() ? current : Json::object();
				Json& kindValue = value[kind];
				if (!kindValue.is_object())
					kindValue = Json{{"active", g_defaultCollection}, {"collections", Json::object()}};
				change(kindValue);
				return value;
			});
		const Json state = kindState(value.at(kind), kind);
		const Json result = {{"collections", Json::object({{kind, state}})}};
		context.emit("plugins.changed", result);
		return result;
	}

	void PluginManager::registerCommands(Engine& engine)
	{
		engine.registerCommand(
			{"plugins.get", 1,
				"The plugin manager window's data (reference manual pp. 999-1006): formats, the plugins the engine "
				"knows per format with their hidden and blocklisted flags and the collections of their kind they are "
				"in, the blocklist, and the collections with the active one, per kind (effect, instrument, "
				"note-effect, other). The built-in plugins are always known; third-party ones are the plugin scan's "
				"(#66) and, until then, the ones a host process created.",
				CommandInfo{}.parameters,
				Json{{"type", "object"},
					{"properties",
						{{"formats", {{"type", "array"}, {"items", {{"type", "string"}}}}},
							{"plugins", {{"type", "array"}, {"items", pluginSchema()}}},
							{"blocklist", {{"type", "array"}, {"items", {{"type", "object"}}}}},
							{"collections", {{"type", "object"}, {"additionalProperties", kindStateSchema()}}}}},
					{"required", Json::array({"formats", "plugins", "blocklist", "collections"})},
					{"additionalProperties", false}},
				true},
			[this](CommandContext&) { return get(); });

		engine.registerCommand(
			{"plugins.scan", 3,
				"Scans plugin files for their plugins (reference manual pp. 999, 1002): each file in a plugin host "
				"process of its own, with timeout milliseconds to wait for it. With paths, scans those files; without "
				"paths, scans the standard CLAP and VST3 folders of the OS, the folders in the CLAP_PATH environment "
				"variable and those in the plugins.folders user setting, recursively for .clap and .vst3 files and "
				"bundles; a scan of them also runs when GNUbase starts, unless third-party plugins are deactivated. "
				"The scan runs on the plugin scan thread, so the command returns at once with started: true and "
				"plugin loads don't wait for it, and plugins.scanned reports what it found when it is done, followed "
				"by plugins.changed. A file whose plugins crash or hang while they load goes on the blocklist, by its "
				"path, with why, and the scan goes on. What a scan finds is cached by the file's path, modification "
				"time and size, and a scan of an unchanged file skips hashing it and its host process and reports "
				"cached: true. A new or changed file is hashed and scanned. A file that loads again comes off the "
				"blocklist. The plugins a scan finds become known.",
				Json{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"paths",
							 {{"type", "array"}, {"minItems", 1}, {"items", {{"type", "string"}, {"minLength", 1}}}}},
							{"timeout", {{"type", "integer"}, {"minimum", 1}, {"maximum", 600000}}}}}},
				Json{{"type", "object"}, {"properties", {{"started", {{"type", "boolean"}}}}},
					{"required", Json::array({"started"})}, {"additionalProperties", false}},
				false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				std::vector<std::string> paths;
				std::vector<std::filesystem::path> folders;
				if (const auto found = parameters.find("paths"); found != parameters.end())
					paths = found->get<std::vector<std::string>>();
				else
					folders = pluginFolders(files::currentOs(), files::processEnvironment, m_store.value(g_foldersKey));
				const auto timeout = std::chrono::milliseconds(
					parameters.value("timeout", static_cast<int64_t>(g_defaultScanTimeout.count())));
				startScan(std::move(paths), std::move(folders), timeout, true, true);
				return Json{{"started", true}};
			});

		engine.registerCommand(
			{"plugins.check", 1,
				"Applies the plugin scans that finished since the last check and reports them in scans: for each, "
				"plugins, one entry per file with its path, format, the ids of its plugins and whether the cache "
				"answered it, and blocklisted, the entries it put on the list with their id, path and reason. Emits "
				"plugins.scanned for each scan, and plugins.changed for the plugins that became known and for the "
				"entries it wrote or removed. The engine runs this on its own as soon as a scan finishes.",
				CommandInfo{}.parameters,
				Json{{"type", "object"},
					{"properties", {{"scans", {{"type", "array"}, {"items", scanResultSchema()}}}}},
					{"required", Json::array({"scans"})}, {"additionalProperties", false}},
				false},
			[this](CommandContext& context) { return applyScans(context); });

		engine.registerCommand(
			{"plugins.info", 1,
				"One known plugin's information, as the plugin manager window's information pane shows it (reference "
				"manual pp. 1000-1001): everything plugins.get lists for it, plus the instances of it that run in "
				"plugin host processes.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"plugin"})},
					{"properties", {{"plugin", pluginIdSchema()}}}},
				pluginSchema(), true},
			[this](CommandContext& context)
			{
				const std::string& id = context.parameters().at("plugin").get<std::string>();
				Json result = entry(id);
				require(!result.is_null(), "no plugin " + id);
				uint32_t instances = 0;
				for (const HostManager::HostStatus& host : m_hosts.hosts())
					for (const HostManager::InstanceStatus& instance : host.instances)
						if (instance.plugin == id)
							++instances;
				result["instances"] = instances;
				return result;
			});

		engine.registerCommand(
			{"plugins.setHidden", 1,
				"Hides a plugin from all collections, or shows it again (reference manual p. 1005): a hidden plugin "
				"stays out of the plugin selectors, grayed out in the collections. Emits plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false},
					{"required", Json::array({"plugin", "hidden"})},
					{"properties", {{"plugin", pluginIdSchema()}, {"hidden", {{"type", "boolean"}}}}}},
				Json{{"type", "object"}, {"properties", {{"plugin", pluginSchema()}}},
					{"required", Json::array({"plugin"})}, {"additionalProperties", false}},
				false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string& id = parameters.at("plugin").get<std::string>();
				const bool hidden = parameters.at("hidden").get<bool>();
				require(!entry(id).is_null(), "no plugin " + id);
				m_engine.modifySetting(context, g_hiddenKey,
					[&id, hidden](const Json& current)
					{
						Json list = current.is_array() ? current : Json::array();
						list.erase(std::remove(list.begin(), list.end(), id), list.end());
						if (hidden)
							list.push_back(id);
						return list;
					});
				Json plugin = entry(id);
				context.emit("plugins.changed", {{"plugins", Json::array({plugin})}});
				return Json{{"plugin", std::move(plugin)}};
			});

		engine.registerCommand(
			{"plugins.reactivate", 1,
				"Takes plugins off the blocklist (reference manual pp. 1005-1006): each must be on it. It starts a "
				"rescan of their files at once on the plugin scan thread, as the scan for new and blocked plug-ins "
				"does, so the command returns at once and plugins.scanned reports the outcome: a file that still "
				"crashes, hangs or cannot be loaded goes back on the blocklist by its path, and one that loads comes "
				"off "
				"it. Emits plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"plugins"})},
					{"properties", {{"plugins", {{"type", "array"}, {"minItems", 1}, {"items", pluginIdSchema()}}}}}},
				Json{{"type", "object"},
					{"properties", {{"reactivated", {{"type", "array"}, {"items", {{"type", "string"}}}}}}},
					{"required", Json::array({"reactivated"})}, {"additionalProperties", false}},
				false},
			[this](CommandContext& context)
			{
				const std::vector<std::string> ids = context.parameters().at("plugins").get<std::vector<std::string>>();
				const std::vector<std::string> blocked = blocklisted(m_store.value(g_blocklistKey));
				for (const std::string& id : ids)
					require(std::find(blocked.begin(), blocked.end(), id) != blocked.end(),
						"plugin " + id + " is not on the blocklist");
				// The files to rescan, from the entries before they come off the list. A file that is gone has nothing
				// to scan.
				std::vector<std::string> paths;
				const Json current = m_store.value(g_blocklistKey);
				if (current.is_array())
					for (const Json& entry : current)
					{
						const auto id = entry.find("id");
						if (id == entry.end() || !id->is_string() ||
							std::find(ids.begin(), ids.end(), id->get<std::string>()) == ids.end())
							continue;
						const auto path = entry.find("path");
						if (path == entry.end() || !path->is_string() || path->get<std::string>().empty())
							continue;
						const std::string file = path->get<std::string>();
						std::error_code error;
						if (!std::filesystem::exists(std::filesystem::u8path(file), error) || error)
							continue;
						if (std::find(paths.begin(), paths.end(), file) == paths.end())
							paths.push_back(file);
					}
				m_engine.modifySetting(context, g_blocklistKey,
					[&ids](const Json& current)
					{
						Json list = current.is_array() ? current : Json::array();
						list.erase(std::remove_if(list.begin(), list.end(),
									   [&ids](const Json& entry)
									   {
										   return std::find(ids.begin(), ids.end(),
													  entry.at("id").get<std::string>()) != ids.end();
									   }),
							list.end());
						return list;
					});
				Json changed = Json::array();
				for (const std::string& id : ids)
					changed.push_back({{"id", id}, {"blocklisted", false}});
				context.emit("plugins.changed", {{"plugins", std::move(changed)}});
				if (!paths.empty())
					startScan(paths, {}, g_reactivateTimeout, false, true);
				return Json{{"reactivated", Json(ids)}};
			});

		engine.registerCommand(
			{"plugins.collectionAdd", 1,
				"Creates a plug-in collection of one kind (reference manual pp. 1002-1004): empty, with every known "
				"plugin of the kind (all: true), or with another collection of the kind's entries (copy: its name, "
				"\"Default\" for the default one). Emits plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"kind", "name"})},
					{"properties",
						{{"kind", kindSchema()}, {"name", nameSchema()}, {"copy", nameSchema()},
							{"all", {{"type", "boolean"}}}}}},
				collectionsResultSchema(), false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string& kind = parameters.at("kind").get<std::string>();
				const std::string& name = parameters.at("name").get<std::string>();
				const bool hasCopy = parameters.contains("copy");
				const bool hasAll = parameters.contains("all");
				require(!hasCopy || !hasAll, "copy and all exclude each other");
				return setCollections(context, kind,
					[this, &name, &parameters, hasCopy, hasAll, &kind](Json& value)
					{
						Json& collections = value.at("collections");
						require(name != g_defaultCollection && !collections.contains(name),
							"collection " + name + " exists already");
						Json entries = Json::array();
						if (hasAll)
						{
							entries = defaultEntries(kind, Json::array());
						}
						else if (hasCopy)
						{
							const std::string& source = parameters.at("copy").get<std::string>();
							if (source == g_defaultCollection && !collections.contains(source))
							{
								entries = defaultEntries(kind, Json::array());
							}
							else
							{
								require(collections.contains(source), "no collection " + source);
								entries = collections.at(source);
							}
						}
						collections[name] = std::move(entries);
						return value;
					});
			});

		engine.registerCommand(
			{"plugins.collectionRemove", 1,
				"Deletes a plug-in collection of one kind, except the Default one (reference manual p. 1002). If it "
				"was the kind's active one, the Default becomes active. Emits plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"kind", "name"})},
					{"properties", {{"kind", kindSchema()}, {"name", nameSchema()}}}},
				collectionsResultSchema(), false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string& kind = parameters.at("kind").get<std::string>();
				const std::string& name = parameters.at("name").get<std::string>();
				return setCollections(context, kind,
					[&name](Json& value)
					{
						Json& collections = value.at("collections");
						require(name != g_defaultCollection, "the Default collection stays");
						require(collections.contains(name), "no collection " + name);
						collections.erase(name);
						if (value.at("active") == name)
							value["active"] = g_defaultCollection;
						return value;
					});
			});

		engine.registerCommand(
			{"plugins.collectionRename", 1,
				"Renames a plug-in collection of one kind, except the Default one (reference manual p. 1003). Emits "
				"plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false},
					{"required", Json::array({"kind", "name", "newName"})},
					{"properties", {{"kind", kindSchema()}, {"name", nameSchema()}, {"newName", nameSchema()}}}},
				collectionsResultSchema(), false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string& kind = parameters.at("kind").get<std::string>();
				const std::string& name = parameters.at("name").get<std::string>();
				const std::string& newName = parameters.at("newName").get<std::string>();
				return setCollections(context, kind,
					[&](Json& value)
					{
						Json& collections = value.at("collections");
						require(name != g_defaultCollection, "the Default collection keeps its name");
						require(collections.contains(name), "no collection " + name);
						require(newName != g_defaultCollection && !collections.contains(newName),
							"collection " + newName + " exists already");
						Json entries = std::move(collections.at(name));
						collections.erase(name);
						collections[newName] = std::move(entries);
						if (value.at("active") == name)
							value["active"] = newName;
						return value;
					});
			});

		engine.registerCommand(
			{"plugins.collectionActivate", 1,
				"Activates a plug-in collection of one kind (reference manual pp. 999, 1002): only that kind's active "
				"collection's plugins are shown in the plugin selectors. Emits plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"kind", "name"})},
					{"properties", {{"kind", kindSchema()}, {"name", nameSchema()}}}},
				collectionsResultSchema(), false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string& kind = parameters.at("kind").get<std::string>();
				const std::string& name = parameters.at("name").get<std::string>();
				return setCollections(context, kind,
					[&name](Json& value)
					{
						const Json& collections = value.at("collections");
						require(name == g_defaultCollection || collections.contains(name), "no collection " + name);
						value["active"] = name;
						return value;
					});
			});

		engine.registerCommand(
			{"plugins.collectionSetEntries", 1,
				"Sets a plug-in collection's entries (reference manual pp. 1002-1004): its whole ordered list, of "
				"plug-ins, folders of plug-ins and separators, as the window's drag and drop leaves them. Plugin ids "
				"the engine doesn't know stay, grayed out. The Default collection also takes every plugin found later "
				"(p. 999). Emits plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false},
					{"required", Json::array({"kind", "name", "entries"})},
					{"properties",
						{{"kind", kindSchema()}, {"name", nameSchema()},
							{"entries", {{"type", "array"}, {"items", entrySchema()}}}}}},
				collectionsResultSchema(), false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string& kind = parameters.at("kind").get<std::string>();
				const std::string& name = parameters.at("name").get<std::string>();
				const Json& entries = parameters.at("entries");
				for (const Json& entry : entries)
					checkEntry(entry);
				return setCollections(context, kind,
					[&](Json& value)
					{
						Json& collections = value.at("collections");
						require(name == g_defaultCollection || collections.contains(name), "no collection " + name);
						collections[name] = entries;
						return value;
					});
			});
	}
}
