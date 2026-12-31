// SPDX-License-Identifier: GPL-3.0-or-later
// The plugin manager window's engine side (#117, reference manual pp. 999-1006): the plugins.* commands, which list
// the known plugins per format, hide them, reactivate blocklisted ones, and manage the plug-in collections. The
// window itself is the UI's; everything it shows comes from these commands. Collections are per kind of plugin
// (effect, instrument, note effect), each kind with its own active collection and its own Default (pp. 1000-1004).
#include "engine/plugins/pluginmanager.h"

#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginbinary.h"
#include "engine/plugins/pluginscanner.h"
#include "engine/processors/builtin.h"
#include "engine/settings/store.h"
#include "platform/files.h"
#include "platform/log.h"
#include "platform/systeminfo.h"
#include "platform/text.h"
#include "plugin/extensions.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine::plugins
{
	namespace
	{
		constexpr const char* g_hiddenKey = "plugins.hidden";
		constexpr const char* g_blocklistKey = "plugins.blocklist";
		constexpr const char* g_scanCacheKey = "plugins.scanCache";
		// What a scan finds out about a file. Raise it when that becomes more: entries of the scan cache with another
		// version, or none, are scanned again. 1: VST3 plugins say whether they have ARA (#185).
		constexpr int g_scanVersion = 1;
		constexpr const char* g_scanFailuresKey = "plugins.scanFailures";
		constexpr const char* g_collectionsKey = "plugins.collections";
		constexpr const char* g_foldersKey = "plugins.folders";
		constexpr const char* g_fstFoldersKey = "plugins.fstFolders";
		constexpr const char* g_defaultCollection = "Default";
		constexpr std::array g_kinds = {"effect", "instrument", "note-effect", "other"};
		constexpr auto g_defaultScanTimeout = std::chrono::milliseconds(30000);
		// Reactivating a plugin rescans its file with this timeout, the scan command's default.
		constexpr auto g_reactivateTimeout = g_defaultScanTimeout;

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
						{"category", {{"type", "string"}}}, {"hidden", {{"type", "boolean"}}},
						{"blocklisted", {{"type", "boolean"}}}, {"doublePrecision", {{"type", "boolean"}}},
						{"inProject", {{"type", "boolean"}}},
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

		// What one scan found: its files and the entries it put on the blocklist, and what it couldn't save.
		Json scanResultSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"plugins", {{"type", "array"}, {"items", scanFileSchema()}}},
						{"blocklisted", {{"type", "array"}, {"items", scanBlockedSchema()}}},
						{"warnings", {{"type", "array"}, {"items", {{"type", "string"}}}}}}},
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

		// The feature that says what a built-in processor does, for Sort By Category; none for the test processors.
		std::string builtinCategory(const std::string& id)
		{
			static const std::map<std::string, std::string> categories = {{"compressor", "compressor"},
				{"delay", "delay"}, {"dither", "mastering"}, {"drumMachine", "drum-machine"}, {"eq", "equalizer"},
				{"gainPan", "utility"}, {"gate", "gate"}, {"limiter", "limiter"}, {"reverb", "reverb"},
				{"sampler", "sampler"}, {"testSynth", "synthesizer"}};
			const auto found = categories.find(id);
			return found != categories.end() ? found->second : std::string();
		}

		// A plugin's category, as Sort By Category names its folder: the first of its features that says more than its
		// kind and its channels, "pitch-shifter" as "Pitch Shifter"; "Other" for a plugin without one.
		std::string categoryOf(const plugin::Descriptor& descriptor)
		{
			static const std::set<std::string> general = {
				"instrument", "audio-effect", "note-effect", "mono", "stereo", "surround", "ambisonic"};
			const auto found = std::find_if(descriptor.features.begin(), descriptor.features.end(),
				[](const std::string& feature) { return !feature.empty() && general.count(feature) == 0; });
			if (found == descriptor.features.end())
				return "Other";
			std::string category = *found;
			bool first = true; // the next character starts a word
			for (char& c : category)
			{
				if (c == '-')
					c = ' ';
				else if (first)
					c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
				first = c == ' ';
			}
			return category;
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
				{"features", descriptor.features}, {"doublePrecision", descriptor.doublePrecision}};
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
			if (const auto precise = value.find("doublePrecision"); precise != value.end())
			{
				if (!precise->is_boolean())
					return std::nullopt;
				descriptor.doublePrecision = precise->get<bool>();
			}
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

		// Whether an entry of the scan cache or the scan failures is for this file with that stamp.
		bool isEntryFor(const Json& entry, const std::string& path, const FileStamp& stamp)
		{
			if (!entry.is_object())
				return false;
			const auto entryPath = entry.find("path");
			const auto modified = entry.find("modified");
			const auto size = entry.find("size");
			return entryPath != entry.end() && entryPath->is_string() && entryPath->get<std::string>() == path &&
				modified != entry.end() && modified->is_number_integer() &&
				modified->get<int64_t>() == stamp.modified && size != entry.end() && size->is_number_integer() &&
				size->get<uint64_t>() == stamp.size;
		}

		// Whether an entry of the scan cache is for a file that needs a plugin bridge.
		bool isBridged(const Json& entry)
		{
			const auto bridged = entry.find("bridged");
			return bridged != entry.end() && bridged->is_boolean() && bridged->get<bool>();
		}

		// What an entry of the scan cache says its file has, or nothing if the entry is broken.
		std::optional<plugin::remote::ScanResult> scanResultFromJson(const Json& entry)
		{
			const auto entryFormat = entry.find("format");
			const auto entryPlugins = entry.find("plugins");
			if (entryFormat == entry.end() || !entryFormat->is_string() || entryPlugins == entry.end() ||
				!entryPlugins->is_array())
				return std::nullopt;
			const bool bridged = isBridged(entry);
			plugin::remote::ScanResult result;
			result.format = entryFormat->get<std::string>();
			for (const Json& item : *entryPlugins)
			{
				std::optional<plugin::Descriptor> descriptor = descriptorFromJson(item);
				if (!descriptor)
					return std::nullopt;
				if (bridged)
				{
					auto& features = descriptor->features;
					features.erase(
						std::remove(features.begin(), features.end(), plugin::g_randomAccessFeature), features.end());
				}
				result.plugins.push_back(std::move(*descriptor));
			}
			return result;
		}

		// Whether an entry of the scan cache is from before the scan asked for 64-bit float processing (#117).
		bool lacksPrecision(const Json& entry)
		{
			const auto plugins = entry.find("plugins");
			return plugins != entry.end() && plugins->is_array() &&
				std::any_of(plugins->begin(), plugins->end(),
					[](const Json& plugin) { return plugin.is_object() && !plugin.contains("doublePrecision"); });
		}

		// What the cache found in this file and whether the file needs a bridge. Entries from older scans or
		// without the result of the sample precision check are scanned again.
		std::optional<std::pair<plugin::remote::ScanResult, bool>> cachedScan(
			const Json& cache, const std::string& path, const FileStamp& stamp)
		{
			if (!cache.is_array())
				return std::nullopt;
			for (const Json& entry : cache)
				if (isEntryFor(entry, path, stamp) && entry.value("version", Json()) == g_scanVersion &&
					!lacksPrecision(entry))
					if (std::optional<plugin::remote::ScanResult> result = scanResultFromJson(entry))
						return std::pair(std::move(*result), isBridged(entry));
			return std::nullopt;
		}

		// Whether a file is in one of the folders or below it.
		bool isInFolders(const std::filesystem::path& file, const std::vector<std::filesystem::path>& folders)
		{
			return std::any_of(folders.begin(), folders.end(),
				[&file](const std::filesystem::path& folder)
				{
					const std::filesystem::path relative = file.lexically_relative(folder);
					return !relative.empty() && *relative.begin() != "..";
				});
		}

		Json withScanCache(Json cache, const std::string& path, const FileStamp& stamp,
			const plugin::remote::ScanResult& result, bool bridged)
		{
			if (!cache.is_array())
				cache = Json::array();
			Json plugins = Json::array();
			for (const plugin::Descriptor& descriptor : result.plugins)
				plugins.push_back(descriptorJson(descriptor));
			Json entry = {{"path", path}, {"modified", stamp.modified}, {"size", stamp.size},
				{"version", g_scanVersion}, {"format", result.format}, {"plugins", std::move(plugins)}};
			if (bridged)
				entry["bridged"] = true;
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

		// The scan cache or the scan failures without this file's entries.
		Json withoutFile(Json cache, const std::string& path)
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

		// A path as the settings and the scan's reports hold it, or none if it can't be written in UTF-8: Linux allows
		// any bytes in names, Windows invalid UTF-16. Such a file is left out of a scan of folders (#3311).
		std::optional<std::string> utf8Path(const std::filesystem::path& path)
		{
			try
			{
				if (std::string text = path.u8string(); text::isUtf8(text))
					return text;
			}
			catch (const std::system_error&) // invalid UTF-16
			{
				return std::nullopt;
			}
			return std::nullopt;
		}

		// Adds the plugin files with these extensions in the folders, recursively. A bundle is one plugin file, so its
		// contents aren't searched, also when it is another format's.
		void collectPluginFiles(const std::vector<std::filesystem::path>& folders,
			const std::vector<std::string>& extensions, std::set<std::string>& files)
		{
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
					const bool wanted = std::find(extensions.begin(), extensions.end(), extension) != extensions.end();
					// LV2 plugins and Audio Units are always bundles.
					const bool bundleOnly = extension == ".lv2" || extension == ".component";
					if (!wanted && extension != ".clap" && extension != ".vst3" && !bundleOnly)
						continue;
					std::error_code typeError;
					const bool bundle = it->is_directory(typeError);
					if (bundle)
						it.disable_recursion_pending();
					if (!wanted || (!bundle && (bundleOnly || !it->is_regular_file(typeError))))
						continue;
					const std::optional<std::string> text = utf8Path(path);
					if (!text)
					{
						// The scan's cache, its failures and the blocklist hold paths as JSON has them: one file that
						// can't be named that way keeps them all from being saved, so it stays out.
						logging::warning(
							"A plugin file in {} isn't scanned: its name can't be written in UTF-8", folder.u8string());
						continue;
					}
					files.insert(*text);
				}
			}
		}

		// The plugin files of a scan without paths, sorted: .clap and .vst3 files and bundles, on Linux .lv2 bundles,
		// and in the FST folders the files that may be FST plugins.
		std::vector<std::string> collectPluginFiles(const ScanFolders& folders)
		{
			const files::Os os = files::currentOs();
			const char* fst = ".so";
			if (os == files::Os::Windows)
				fst = ".dll";
			else if (os == files::Os::MacOs)
				fst = ".vst";
			std::vector<std::string> extensions{".clap", ".vst3"};
			if (os == files::Os::Linux)
				extensions.emplace_back(".lv2");
			else if (os == files::Os::MacOs)
				extensions.emplace_back(".component"); // Audio Units
			std::set<std::string> files;
			collectPluginFiles(folders.folders, extensions, files);
			collectPluginFiles(folders.fst, {fst}, files);
			return {files.begin(), files.end()};
		}

		// An environment variable's value; an empty one counts as unset.
		std::optional<std::filesystem::path> nonEmpty(const files::Environment& environment, const char* name)
		{
			std::optional<std::filesystem::path> value = environment(name);
			if (value && value->empty())
				return std::nullopt;
			return value;
		}

		// The folders of a list in an environment variable.
		void addListed(const std::optional<std::filesystem::path>& variable, files::Os os,
			std::vector<std::filesystem::path>& folders)
		{
			if (!variable)
				return;
			const std::string list = variable->u8string();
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

		// The folders of a user setting.
		void addConfigured(const Json& configured, std::vector<std::filesystem::path>& folders)
		{
			if (!configured.is_array())
				return;
			for (const Json& entry : configured)
				if (entry.is_string() && !entry.get<std::string>().empty())
					folders.push_back(std::filesystem::u8path(entry.get<std::string>()));
		}
	}

	// The folders that plugins.scan without paths scans (docs/features/plugin-manager.md).
	std::vector<std::filesystem::path> pluginFolders(
		files::Os os, const files::Environment& environment, const Json& configured)
	{
		std::vector<std::filesystem::path> folders;
		const auto variable = [&environment](const char* name) { return nonEmpty(environment, name); };
		const bool isolated = variable(g_noStandardPluginFoldersVariable).has_value();
		if (!isolated)
		{
			if (os == files::Os::Windows)
			{
				std::optional<std::filesystem::path> common = variable("COMMONPROGRAMFILES");
				if (!common)
					if (const std::optional<std::filesystem::path> programs = variable("PROGRAMFILES"))
						common = *programs / "Common Files";
				// 32-bit plugins have theirs in the 32-bit programs' folder.
				for (const std::optional<std::filesystem::path>& files : {common, variable("COMMONPROGRAMFILES(X86)")})
					if (files)
					{
						folders.push_back(*files / "CLAP");
						folders.push_back(*files / "VST3");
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
				folders.emplace_back("/Library/Audio/Plug-Ins/Components");
				folders.emplace_back("/System/Library/Components"); // the system's own Audio Units
				if (const std::optional<std::filesystem::path> home = variable("HOME"))
				{
					folders.push_back(*home / "Library/Audio/Plug-Ins/CLAP");
					folders.push_back(*home / "Library/Audio/Plug-Ins/VST3");
					folders.push_back(*home / "Library/Audio/Plug-Ins/Components");
				}
			}
			else
			{
				folders.emplace_back("/usr/lib/clap");
				folders.emplace_back("/usr/local/lib/clap");
				folders.emplace_back("/usr/lib/vst3");
				folders.emplace_back("/usr/lib32/clap");
				folders.emplace_back("/usr/lib32/vst3");
				for (const char* const libraries : {"/usr/lib", "/usr/lib64", "/usr/lib32", "/usr/local/lib"})
					folders.push_back(std::filesystem::path(libraries) / "lv2");
				folders.emplace_back("/usr/local/lib/vst3");
				if (const std::optional<std::filesystem::path> home = variable("HOME"))
				{
					folders.push_back(*home / ".clap");
					folders.push_back(*home / ".vst3");
					folders.push_back(*home / ".lv2");
				}
			}
			addListed(variable("CLAP_PATH"), os, folders);
			if (os == files::Os::Linux)
				addListed(variable("LV2_PATH"), os, folders);
		}
		addConfigured(configured, folders);
		// Two paths may be one folder: Arch Linux's /usr/lib64 is a link to /usr/lib.
		std::vector<std::filesystem::path> different;
		for (std::filesystem::path& folder : folders)
			if (std::none_of(different.begin(), different.end(),
					[&folder](const std::filesystem::path& other)
					{
						std::error_code error;
						return std::filesystem::equivalent(folder, other, error);
					}))
				different.push_back(std::move(folder));
		return different;
	}

	std::vector<std::filesystem::path> fstPluginFolders(
		files::Os os, const files::Environment& environment, const Json& configured)
	{
		std::vector<std::filesystem::path> folders;
		const auto variable = [&environment](const char* name) { return nonEmpty(environment, name); };
		if (!variable(g_noStandardPluginFoldersVariable))
		{
			const std::optional<std::filesystem::path> home = variable("HOME");
			if (os == files::Os::Windows)
			{
				if (const std::optional<std::filesystem::path> programs = variable("PROGRAMFILES"))
				{
					folders.push_back(*programs / "VSTPlugins");
					folders.push_back(*programs / "Common Files" / "VST2");
				}
			}
			else if (os == files::Os::MacOs)
			{
				folders.emplace_back("/Library/Audio/Plug-Ins/VST");
				if (home)
					folders.push_back(*home / "Library/Audio/Plug-Ins/VST");
			}
			else
			{
				folders.emplace_back("/usr/lib/vst");
				folders.emplace_back("/usr/local/lib/vst");
				if (home)
					folders.push_back(*home / ".vst");
			}
			addListed(variable("VST_PATH"), os, folders);
		}
		addConfigured(configured, folders);
		return folders;
	}

	struct PluginManager::PendingScans
	{
		// One file a scan job looked at: what it has or why it failed, and the stamp the cache uses for it.
		struct File
		{
			std::string path;
			bool found = false; // result holds what the file has
			plugin::remote::ScanResult result;
			std::string error;     // why it failed, when not found
			bool retry = false;    // the failure says too little about the file to leave it out at the next start
			bool hasStamp = false; // stamp holds the file's modification time and size
			FileStamp stamp;
			bool cached = false;
			bool bridged = false; // it needs a plugin bridge
		};

		// A file that a scan is done with, or that the scan itself is done (no file), waiting for the command thread.
		struct Item
		{
			uint64_t scan = 0;
			std::optional<File> file;
			bool quiet = false; // a startup scan that is done and had no file to look at isn't reported
		};

		// Scans every file and hands each to done. It touches neither the settings, the known plugins nor a command
		// context: the command thread applies what it finds. It leaves out the files that failed before (failures)
		// and did not change since. With stop, it ends early while *stop is true.
		static void scan(const PluginScanner& scanner, const std::vector<std::string>& paths,
			const ScanFolders& folders, std::chrono::milliseconds timeout, bool useCache, const Json& cache,
			const Json& failures, const std::atomic<bool>* stop, const std::function<void(File)>& done)
		{
			const std::vector<std::string> files = paths.empty() ? collectPluginFiles(folders) : paths;
			for (const std::string& path : files)
			{
				if (stop != nullptr && stop->load(std::memory_order_acquire))
					break;
				File file;
				file.path = path;
				const std::optional<FileStamp> stamp = fileStamp(std::filesystem::u8path(path));
				if (stamp)
				{
					if (std::any_of(failures.begin(), failures.end(),
							[&path, &stamp](const Json& failure) { return isEntryFor(failure, path, *stamp); }))
						continue;
					file.stamp = *stamp;
					file.hasStamp = true;
				}
				if (useCache && stamp)
				{
					if (auto hit = cachedScan(cache, path, *stamp))
					{
						std::tie(file.result, file.bridged) = std::move(*hit);
						file.found = true;
						file.cached = true;
					}
				}
				if (!file.found)
				{
					const PluginScanner::Result scanned = scanner.scan(path, timeout, stop);
					if (stop != nullptr && stop->load(std::memory_order_acquire))
						break;
					if (scanned.found)
					{
						file.result = *scanned.found;
						file.found = true;
						file.bridged = scanned.bridged;
					}
					else
					{
						file.error = scanned.error;
						// No host process started, or it hung within less than a plugin gets by default.
						file.retry = scanned.hostFailed || (scanned.error == "hung" && timeout < g_defaultScanTimeout);
					}
				}
				done(std::move(file));
			}
		}

		// [scan thread] Queues an item and has the command thread apply it, together with those that come meanwhile.
		void add(Engine& engine, Item item)
		{
			{
				const std::scoped_lock lock(mutex);
				items.push_back(std::move(item));
				if (std::exchange(posted, true))
					return;
			}
			engine.post("plugins.check");
		}

		std::mutex mutex; // guards the following
		std::vector<Item> items;
		bool posted = false; // a plugins.check that takes the items is on its way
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
			if (std::string category = builtinCategory(info.id); !category.empty())
				descriptor.features.push_back(std::move(category));
			m_known.emplace(descriptor.id, Known{descriptor, {}, {}, false});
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
		return noteLoaded(ref, descriptor, !bridgeFor(std::filesystem::u8path(ref.path)).empty());
	}

	bool PluginManager::noteLoaded(const PluginRef& ref, const plugin::Descriptor& descriptor, bool bridged)
	{
		const Known loaded{descriptor, ref.path, {}, false, bridged};
		const std::scoped_lock lock(m_mutex);
		const auto [it, inserted] = m_known.try_emplace(ref.id, loaded);
		Known& known = it->second;
		// The scan's entry had no file yet; or it is of the plugin's file for another architecture, which needs a
		// bridge, and this one doesn't. The two may be different versions.
		if (!inserted && !ref.path.empty() && known.path != ref.path &&
			(known.path.empty() || (known.bridged && !bridged)))
			known = loaded;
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
		bool written = false;
		m_engine.modifySetting(context, g_blocklistKey,
			[&](const Json& current)
			{
				Json list = current.is_array() ? current : Json::array();
				const auto found =
					std::find_if(list.begin(), list.end(), [&id](const Json& entry) { return entry.at("id") == id; });
				if (found == list.end())
					list.push_back({{"id", id}, {"path", path}, {"reason", reason}});
				// The scan's entry, whose id is the file's path, says why the file failed last. The entry of a plugin
				// that failed while it ran stays as it was written.
				else if (id == path && found->at("reason") != reason)
					(*found)["reason"] = reason;
				else
					return list;
				written = true;
				return list;
			});
		if (!written)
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
			{"category", categoryOf(known.descriptor)}, {"hidden", contains(hidden, id)},
			{"blocklisted", contains(Json(blocklisted(blocklist)), id)},
			{"doublePrecision", known.descriptor.doublePrecision},
			{"inProject", contains(settingsValue.at("inProject"), id)}, {"collections", std::move(names)}};
	}

	Json PluginManager::entryState() const
	{
		return {{"hidden", m_store.value(g_hiddenKey)}, {"blocklist", m_store.value(g_blocklistKey)},
			{"collections", m_store.value(g_collectionsKey)},
			{"inProject", m_inProject ? Json(m_inProject()) : Json::array()}};
	}

	Json PluginManager::entry(const std::string& id) const
	{
		const auto known = lookup(id);
		if (!known)
			return nullptr;
		return entryJson(id, *known, entryState());
	}

	std::optional<PluginRef> PluginManager::ref(const std::string& id) const
	{
		const auto known = lookup(id);
		if (!known)
			return std::nullopt;
		return PluginRef{id, known->path, known->descriptor.vendor};
	}

	std::optional<FileStamp> PluginManager::stamp(const std::string& id) const
	{
		const auto known = lookup(id);
		return known ? known->stamp : std::nullopt;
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
		const Json settingsValue = entryState();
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
		const ScanFolders folders = scanFolders();
		loadCache(folders);
		startScan({}, folders, g_defaultScanTimeout, true, true);
	}

	ScanFolders PluginManager::scanFolders() const
	{
		return {pluginFolders(files::currentOs(), files::processEnvironment, m_store.value(g_foldersKey)),
			fstPluginFolders(files::currentOs(), files::processEnvironment, m_store.value(g_fstFoldersKey))};
	}

	void PluginManager::loadCache(const ScanFolders& folders)
	{
		const Json cache = m_store.value(g_scanCacheKey);
		if (!cache.is_array())
			return;
		for (const Json& entry : cache)
		{
			if (!entry.is_object())
				continue;
			const auto path = entry.find("path");
			const auto modified = entry.find("modified");
			const auto size = entry.find("size");
			if (path == entry.end() || !path->is_string() || modified == entry.end() ||
				!modified->is_number_integer() || size == entry.end() || !size->is_number_integer())
				continue;
			const std::filesystem::path file = std::filesystem::u8path(path->get<std::string>());
			std::error_code error;
			if ((!isInFolders(file, folders.folders) && !isInFolders(file, folders.fst)) ||
				!std::filesystem::exists(file, error))
				continue;
			// Whether the file changed since is the scan's to find out: for a bundle, that means reading its folders.
			const FileStamp stamp{modified->get<int64_t>(), size->get<uint64_t>()};
			if (const std::optional<plugin::remote::ScanResult> result = scanResultFromJson(entry))
			{
				const std::scoped_lock lock(m_mutex);
				for (const plugin::Descriptor& descriptor : result->plugins)
					m_known.try_emplace(
						descriptor.id, Known{descriptor, path->get<std::string>(), stamp, true, isBridged(entry)});
			}
		}
	}

	std::vector<std::string> PluginManager::confirmCached(
		const std::string& path, const std::vector<plugin::Descriptor>& found)
	{
		std::vector<std::string> gone;
		const std::scoped_lock lock(m_mutex);
		for (auto known = m_known.begin(); known != m_known.end();)
		{
			if (!known->second.cached || known->second.path != path)
			{
				++known;
				continue;
			}
			const auto current = std::find_if(found.begin(), found.end(),
				[&known](const plugin::Descriptor& descriptor) { return descriptor.id == known->first; });
			if (current == found.end())
			{
				gone.push_back(known->first);
			}
			else if (descriptorJson(*current) == descriptorJson(known->second.descriptor))
			{
				known->second.cached = false;
				++known;
				continue;
			}
			known = m_known.erase(known);
		}
		return gone;
	}

	void PluginManager::startScan(std::vector<std::string> paths, ScanFolders folders,
		std::chrono::milliseconds timeout, bool useCache, bool startup)
	{
		PluginScanner scanner(m_hosts.executable(), m_hosts.launchTimeout());
		Json cache = m_store.value(g_scanCacheKey);
		// Only a file that is still on the blocklist is left out: without its entry nothing would say why.
		Json failures = Json::array();
		if (startup)
		{
			const std::vector<std::string> blocked = blocklisted(m_store.value(g_blocklistKey));
			for (const Json& failure : m_store.value(g_scanFailuresKey))
				if (std::find(blocked.begin(), blocked.end(), failure.at("path").get<std::string>()) != blocked.end())
					failures.push_back(failure);
		}
		const std::shared_ptr<PendingScans> pending = m_pendingScans;
		Engine* engine = &m_engine;
		const std::atomic<bool>* stop = &m_scanStopping;
		std::function<void()> job = [stop, pending, engine, scanner = std::move(scanner), paths = std::move(paths),
										timeout, useCache, cache = std::move(cache), failures = std::move(failures),
										startup, folders = std::move(folders), scan = ++m_scans]
		{
			bool any = false;
			try
			{
				PendingScans::scan(scanner, paths, folders, timeout, useCache, cache, failures, stop,
					[&any, &pending, engine, scan](PendingScans::File file)
					{
						any = true;
						pending->add(*engine, {scan, std::move(file), false});
					});
			}
			catch (const std::exception& error)
			{
				logging::error("A plugin scan failed: {}", std::string_view(error.what())); // it is done all the same
			}
			if (!stop->load(std::memory_order_acquire))
				pending->add(*engine, {scan, std::nullopt, startup && !any});
		};
		if (m_scanStopping.load(std::memory_order_acquire))
			return;
		// Before the job is queued: the command thread may apply its result right after, also while a startup scan's
		// caller is still in here.
		++m_unfinishedScans;
		if (m_onFound)
			m_onFound();
		{
			const std::scoped_lock lock(m_scanMutex);
			m_scanJobs.push_back(std::move(job));
		}
		m_scanWake.notify_one();
	}

	Json PluginManager::applyScans(CommandContext& context)
	{
		std::vector<PendingScans::Item> items;
		{
			const std::scoped_lock lock(m_pendingScans->mutex);
			items = std::exchange(m_pendingScans->items, {});
			m_pendingScans->posted = false;
		}
		Json scans = Json::array();
		Json cache = m_store.value(g_scanCacheKey);
		bool cacheChanged = false;
		Json failures = m_store.value(g_scanFailuresKey);
		Json added = Json::array();
		Json removed = Json::array();
		bool found = false; // plugins that were not known: keep empties added at the end of each scan
		bool done = false;  // a scan is
		// A write of the settings that fails, as on a full disk or while another GNUbase holds their lock, doesn't end
		// the scan: what it found is applied and works in this session, and the scan's report says what wasn't saved
		// (#3311).
		Json warnings = Json::array();
		// The scans that a file of this call belongs to: a write covers them all, so what it couldn't save goes to
		// each of their reports and stays there until the scan is done.
		std::vector<uint64_t> touched;
		const auto warn = [&warnings](const std::string& what, const settings::SettingsError& error)
		{
			std::string text = what + " couldn't be saved: " + error.what();
			if (std::find(warnings.begin(), warnings.end(), text) != warnings.end())
				return; // the next try fails the same way
			logging::warning("The plugin scan: {}", text);
			warnings.push_back(std::move(text));
		};
		// Keeps and announces what the files so far brought: what a write couldn't save is kept with the reports of
		// the scans that had a file in this call, once per text, until each of them is done, as a scan's end may come
		// in a call of its own after the ones that applied its files.
		const auto keep = [&]
		{
			if (std::exchange(cacheChanged, false))
			{
				try
				{
					m_store.set(g_scanCacheKey, cache);
				}
				catch (const settings::SettingsError& error)
				{
					warn("the scan cache", error);
				}
			}
			if (failures != m_store.value(g_scanFailuresKey))
			{
				try
				{
					m_store.set(g_scanFailuresKey, failures);
				}
				catch (const settings::SettingsError& error)
				{
					warn("the scan failures", error);
				}
			}
			if (!warnings.empty())
			{
				for (const uint64_t scan : touched)
				{
					const auto report = m_scanReports.find(scan);
					if (report == m_scanReports.end())
						continue; // its end was applied in this call already
					Json& kept = report->second["warnings"];
					for (const Json& warning : warnings)
						if (std::find(kept.begin(), kept.end(), warning) == kept.end())
							kept.push_back(warning);
				}
			}
			Json changed = Json::object();
			if (!added.empty())
				changed["added"] = std::exchange(added, Json::array());
			if (!removed.empty())
				changed["removed"] = std::exchange(removed, Json::array());
			if (!changed.empty())
				context.emit("plugins.changed", std::move(changed));
		};
		for (const PendingScans::Item& item : items)
		{
			if (item.quiet)
			{
				--m_unfinishedScans;
				done = true;
				continue;
			}
			Json& report =
				m_scanReports.try_emplace(item.scan, Json{{"plugins", Json::array()}, {"blocklisted", Json::array()}})
					.first->second;
			if (std::find(touched.begin(), touched.end(), item.scan) == touched.end())
				touched.push_back(item.scan);
			if (!item.file)
			{
				--m_unfinishedScans;
				done = true;
				keep();
				context.emit("plugins.scanned", report);
				scans.push_back(std::move(report));
				m_scanReports.erase(item.scan);
				continue;
			}
			const PendingScans::File& file = *item.file;
			// A scan queued while the file was failing still had it in its copy of the cache: that answer is older
			// than the failure, so it counts for nothing.
			if (file.cached &&
				std::any_of(failures.begin(), failures.end(),
					[&file](const Json& failure) { return isEntryFor(failure, file.path, file.stamp); }))
				continue;
			failures = withoutFile(std::move(failures), file.path);
			for (std::string& id : confirmCached(file.path, file.result.plugins))
				removed.push_back(std::move(id));
			if (file.found)
			{
				Json ids = Json::array();
				for (const plugin::Descriptor& descriptor : file.result.plugins)
				{
					if (noteLoaded(PluginRef{descriptor.id, file.path, descriptor.vendor}, descriptor, file.bridged))
					{
						added.push_back(descriptor.id);
						found = true;
					}
					if (file.hasStamp)
					{
						const std::scoped_lock lock(m_mutex);
						if (const auto known = m_known.find(descriptor.id);
							known != m_known.end() && known->second.path == file.path)
							known->second.stamp = file.stamp;
					}
					ids.push_back(descriptor.id);
				}
				report.at("plugins").push_back({{"path", file.path}, {"format", file.result.format},
					{"plugins", std::move(ids)}, {"cached", file.cached}});
				// A file that loads again comes off the blocklist, as the scan of new and blocked plug-ins does.
				try
				{
					unblocklistFile(context, file.path);
				}
				catch (const settings::SettingsError& error)
				{
					warn("the blocklist", error);
				}
				if (!file.cached && file.hasStamp)
				{
					cache = withScanCache(std::move(cache), file.path, file.stamp, file.result, file.bridged);
					cacheChanged = true;
				}
			}
			else
			{
				// The file's plugins never reported their ids, so the file itself is the entry, by its path.
				try
				{
					blocklist(context, file.path, file.path, file.error);
				}
				catch (const settings::SettingsError& error)
				{
					warn("the blocklist", error);
				}
				report.at("blocklisted").push_back({{"id", file.path}, {"path", file.path}, {"reason", file.error}});
				// The startup scan does not try this file again until it changes.
				if (file.hasStamp && !file.retry)
					failures.push_back(
						{{"path", file.path}, {"modified", file.stamp.modified}, {"size", file.stamp.size}});
				if (file.hasStamp)
				{
					Json cleared = withoutFile(cache, file.path);
					cacheChanged = cacheChanged || cleared != cache;
					cache = std::move(cleared);
				}
			}
		}
		keep();
		if ((found || done) && m_onFound)
			m_onFound();
		return {{"scans", std::move(scans)}};
	}

	void PluginManager::unblocklistFile(CommandContext& context, const std::string& path)
	{
		// The scan's entry has the file's path for its id; a plugin that failed while it ran has its own.
		const auto isFile = [&path](const Json& entry) { return entry.at("id") == path; };
		const Json current = m_store.value(g_blocklistKey);
		if (std::none_of(current.begin(), current.end(), isFile))
			return;
		m_engine.modifySetting(context, g_blocklistKey,
			[&isFile](const Json& list)
			{
				Json kept = list;
				kept.erase(std::remove_if(kept.begin(), kept.end(), isFile), kept.end());
				return kept;
			});
		context.emit("plugins.changed", {{"plugins", Json::array({{{"id", path}, {"blocklisted", false}}})}});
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

	Json PluginManager::sortedEntries(const std::string& kind, bool byVendor) const
	{
		// By folder, then by name, both without regard to case; the id keeps plugins of the same name apart.
		std::set<std::tuple<std::string, std::string, std::string, std::string>> plugins;
		const std::vector<std::string> blocked = blocklisted(m_store.value(g_blocklistKey));
		{
			const std::scoped_lock lock(m_mutex);
			for (const auto& [id, known] : m_known)
			{
				if (kindOf(known.descriptor) != kind || std::find(blocked.begin(), blocked.end(), id) != blocked.end())
					continue;
				std::string folder = byVendor ? known.descriptor.vendor : categoryOf(known.descriptor);
				if (folder.empty())
					folder = "Other";
				std::string sortKey = text::asciiLower(folder);
				plugins.emplace(std::move(sortKey), std::move(folder), text::asciiLower(known.descriptor.name), id);
			}
		}
		Json entries = Json::array();
		for (const auto& [folderKey, folder, nameKey, id] : plugins)
		{
			if (entries.empty() || entries.back().at("name") != folder)
				entries.push_back({{"type", "folder"}, {"name", folder}, {"plugins", Json::array()}});
			entries.back().at("plugins").push_back(id);
		}
		return entries;
	}

	Json PluginManager::removeUnavailable(CommandContext& context)
	{
		// Both would take plugins out of the collections that are only missing for now.
		require(!m_hosts.deactivated(), "third-party plugins are deactivated, so they are all unavailable");
		require(!scanning(), "a plugin scan runs, which may still find plugins");
		const std::vector<std::string> blocked = blocklisted(m_store.value(g_blocklistKey));
		const auto unavailable = [this, &blocked](const std::string& id)
		{ return !lookup(id) || std::find(blocked.begin(), blocked.end(), id) != blocked.end(); };
		std::set<std::string> removed;
		const Json value = m_engine.modifySetting(context, g_collectionsKey,
			[&removed, &unavailable](const Json& current)
			{
				Json value = current;
				removed.clear();
				const auto gone = [&removed, &unavailable](const Json& id)
				{
					if (!unavailable(id.get<std::string>()))
						return false;
					removed.insert(id.get<std::string>());
					return true;
				};
				for (Json& state : value)
					for (const auto& collection : state.at("collections").items())
					{
						if (collection.key() == g_defaultCollection)
							continue;
						Json& entries = collection.value();
						entries.erase(std::remove_if(entries.begin(), entries.end(), [&gone](const Json& entry)
										  { return entry.at("type") == "plugin" && gone(entry.at("id")); }),
							entries.end());
						for (Json& entry : entries)
							if (entry.at("type") == "folder")
							{
								Json& ids = entry.at("plugins");
								ids.erase(std::remove_if(ids.begin(), ids.end(), gone), ids.end());
							}
					}
				return value;
			});
		if (!removed.empty())
		{
			Json collections = Json::object();
			for (const char* kind : g_kinds)
				collections[kind] = kindState(kindValue(value, kind), kind);
			context.emit("plugins.changed", {{"collections", std::move(collections)}});
		}
		return {{"removed", Json(removed)}};
	}

	std::string PluginManager::report() const
	{
		const Json state = get();
		std::string text =
			"GNUbase plug-in report\n\nGNUbase " + std::string(version()) + "\n" + describeSystem() + "\n";
		if (m_hosts.deactivated())
			text += "Third-party plug-ins are deactivated.\n";
		const auto line = [&text](const char* label, const std::string& value)
		{
			if (!value.empty())
				text += std::string("  ") + label + ": " + value + "\n";
		};
		text += "\nPlug-ins: " + std::to_string(state.at("plugins").size()) + "\n";
		for (const Json& plugin : state.at("plugins"))
		{
			text += "\n" + plugin.at("name").get<std::string>() + "\n";
			line("Id", plugin.at("id").get<std::string>());
			line("Vendor", plugin.at("vendor").get<std::string>());
			line("Version", plugin.at("version").get<std::string>());
			line("Format", plugin.at("format").get<std::string>());
			line("Kind", plugin.at("kind").get<std::string>());
			line("File", plugin.at("path").get<std::string>());
			std::string features;
			for (const Json& feature : plugin.at("features"))
				features += (features.empty() ? "" : ", ") + feature.get<std::string>();
			line("Features", features);
			for (const auto& [key, label] :
				{std::pair{"doublePrecision", "64-bit float processing"}, std::pair{"hidden", "Hidden"},
					std::pair{"blocklisted", "On the blocklist"}, std::pair{"inProject", "Used in the project"}})
				if (plugin.at(key).get<bool>())
					line(label, "yes");
		}
		text += "\nBlocklist: " + std::to_string(state.at("blocklist").size()) + "\n";
		for (const Json& blocked : state.at("blocklist"))
		{
			text += "\n" + blocked.at("id").get<std::string>() + "\n";
			line("File", blocked.value("path", std::string()));
			line("Reason", blocked.value("reason", std::string()));
		}
		return text;
	}

	void PluginManager::registerCommands(Engine& engine)
	{
		registerListCommands(engine);
		registerCollectionCommands(engine);
	}

	void PluginManager::registerListCommands(Engine& engine)
	{
		engine.registerCommand(
			{"plugins.get", 1,
				"The plugin manager window's data (reference manual pp. 999-1006): formats, the plugins the engine "
				"knows per format with their hidden and blocklisted flags and the collections of their kind they are "
				"in, the blocklist, and the collections with the active one, per kind (effect, instrument, "
				"note-effect, other). category is what Sort By Category goes by (plugins.collectionSort). "
				"doublePrecision says whether a plugin supports 64-bit float processing, and "
				"inProject whether the project uses it, in a slot or as an instrument. The built-in plugins are always "
				"known; third-party ones are the plugin scan's (#66) and, until then, the ones a host process created.",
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
				"paths, scans the standard CLAP, VST3 and, on Linux, LV2 and, on macOS, Audio Unit folders of the OS, "
				"the folders in the CLAP_PATH and LV2_PATH environment variables and those in the plugins.folders user "
				"setting, recursively for .clap and .vst3 files and bundles, .lv2 bundles on Linux and .component "
				"bundles on macOS, and the standard folders of VST2-compatible (FST) plugins, those in the VST_PATH "
				"environment variable and those in the plugins.fstFolders user setting for .dll (Windows) or .so "
				"(Linux) "
				"files or .vst bundles (macOS), of which a library that is no plugin is reported without plugins; a "
				"scan "
				"of them also runs when GNUbase starts, unless third-party plugins are deactivated, "
				"and leaves out the files that failed a scan and did not change since (one that hung with a timeout "
				"below the default is tried again). "
				"The scan runs on the plugin scan thread, so the command returns at once with started: true and "
				"plugin loads don't wait for it. What it finds counts file by file: the plugins of a file become known "
				"(plugins.changed) and are cached as soon as it was scanned, also if GNUbase quits before the scan is "
				"done, and a slot whose plugin wasn't known until then gets it. plugins.scanned reports all of it when "
				"the scan is done. A file whose plugins crash or hang while they load goes on the blocklist, by its "
				"path, with why, and the scan goes on. What a scan finds is cached by the file's path, modification "
				"time and size, and a scan of an unchanged file skips its host process and reports cached: true. A "
				"new or changed file is scanned. A file that loads again comes off the blocklist; its plugins that "
				"are on it because they failed while they ran stay until plugins.reactivate. The plugins a scan finds "
				"become known. A file whose path can't be written in UTF-8, as one with a Latin-1 name on Linux, is "
				"left out of a scan of folders, with a warning in the log. What it found counts even when the settings "
				"can't be written, such as on a full disk, for this run; the report then has warnings about what "
				"wasn't "
				"saved.",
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
				ScanFolders folders;
				if (const auto found = parameters.find("paths"); found != parameters.end())
					paths = found->get<std::vector<std::string>>();
				else
					folders = scanFolders();
				const auto timeout = std::chrono::milliseconds(
					parameters.value("timeout", static_cast<int64_t>(g_defaultScanTimeout.count())));
				startScan(std::move(paths), std::move(folders), timeout, true, false);
				return Json{{"started", true}};
			});

		engine.registerCommand(
			{"plugins.check", 1,
				"Applies the files that plugin scans are done with since the last check: their plugins become known "
				"and are cached, and those that failed go on the blocklist. Reports the scans that finished in scans: "
				"for each, "
				"plugins, one entry per file with its path, format, the ids of its plugins and whether the cache "
				"answered it, blocklisted, the entries it put on the list with their id, path and reason, and "
				"warnings, "
				"what it couldn't save in the settings, such as the cache, the failures or the blocklist, which the "
				"log "
				"has too: the scan goes on regardless, and its plugins work in this run. Emits "
				"plugins.scanned for each of these, and plugins.changed for the plugins that became known (added) "
				"or that a changed file no longer has (removed) and for the entries it wrote or removed. The engine "
				"runs this on its own as soon as a scan is done with a file.",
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
				"off it. Failures counted before no longer matter: a reactivated plugin goes back on the blocklist "
				"after "
				"failing twice again. Emits plugins.changed.",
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
				// The plugins start again with no failures: those that came off the list, and with a file's entry,
				// which stands for its plugins, those of the file that aren't on the list themselves.
				const std::vector<std::string> left = blocklisted(m_store.value(g_blocklistKey));
				m_hosts.resetFailures(
					[&ids, &left](const std::string& id, const std::string& path)
					{
						const auto contains = [](const std::vector<std::string>& list, const std::string& value)
						{ return std::find(list.begin(), list.end(), value) != list.end(); };
						return contains(ids, id) || (contains(ids, path) && !contains(left, id));
					});
				// What the scan kept of a file that failed goes with its entry, whose id is the file's path.
				Json failures = m_store.value(g_scanFailuresKey);
				for (const std::string& id : ids)
					failures = withoutFile(std::move(failures), id);
				if (failures != m_store.value(g_scanFailuresKey))
					m_store.set(g_scanFailuresKey, std::move(failures));
				Json changed = Json::array();
				for (const std::string& id : ids)
					changed.push_back({{"id", id}, {"blocklisted", false}});
				context.emit("plugins.changed", {{"plugins", std::move(changed)}});
				if (!paths.empty())
					startScan(paths, {}, g_reactivateTimeout, false, false);
				return Json{{"reactivated", Json(ids)}};
			});

		engine.registerCommand(
			{"plugins.report", 1,
				"The plug-in report (reference manual p. 1002), for troubleshooting: a text with the GNUbase version, "
				"the "
				"operating system and processor, every known plugin with its id, vendor, version, format, file and "
				"flags, and the blocklist with why each entry is on it. With path, it also writes the text into that "
				"file, replacing it.",
				Json{{"type", "object"}, {"additionalProperties", false},
					{"properties", {{"path", {{"type", "string"}, {"minLength", 1}}}}}},
				Json{{"type", "object"}, {"properties", {{"text", {{"type", "string"}}}}},
					{"required", Json::array({"text"})}, {"additionalProperties", false}},
				true, false, true},
			[this](CommandContext& context)
			{
				std::string text = report();
				if (const auto path = context.parameters().find("path"); path != context.parameters().end())
				{
					try
					{
						files::writeAtomically(std::filesystem::u8path(path->get<std::string>()), text);
					}
					catch (const std::exception& error)
					{
						throw CommandError(error.what());
					}
				}
				return Json{{"text", std::move(text)}};
			});
	}

	void PluginManager::registerCollectionCommands(Engine& engine)
	{
		engine.registerCommand(
			{"plugins.collectionSort", 1,
				"Sort By Category and Sort By Vendor (reference manual p. 1003), for the Default collection of a kind "
				"only: its plugins go into a folder per category or vendor, folders and plugins by name in any case. A "
				"plugin's "
				"category is the first of its features that says more than its kind, \"Other\" without one. Plugins "
				"found later follow at the end until it is sorted again. Emits plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"kind", "by"})},
					{"properties",
						{{"kind", kindSchema()},
							{"by", {{"type", "string"}, {"enum", Json::array({"category", "vendor"})}}}}}},
				collectionsResultSchema(), false},
			[this](CommandContext& context)
			{
				const std::string& kind = context.parameters().at("kind").get<std::string>();
				const bool byVendor = context.parameters().at("by") == "vendor";
				return setCollections(context, kind,
					[this, &kind, byVendor](Json& value)
					{
						value.at("collections")[g_defaultCollection] = sortedEntries(kind, byVendor);
						return value;
					});
			});

		engine.registerCommand(
			{"plugins.removeUnavailable", 1,
				"Remove Unavailable Plug-ins from All Collections (reference manual p. 1003): takes the plugins that "
				"aren't known or are blocklisted out of every collection of every kind except the Default ones, also "
				"out of their folders, and returns their ids (removed). Refused while a plugin scan runs or "
				"third-party plugins are deactivated, as the plugins may only be missing for now. Emits "
				"plugins.changed if it removed any.",
				CommandInfo{}.parameters,
				Json{{"type", "object"},
					{"properties", {{"removed", {{"type", "array"}, {"items", {{"type", "string"}}}}}}},
					{"required", Json::array({"removed"})}, {"additionalProperties", false}},
				false},
			[this](CommandContext& context) { return removeUnavailable(context); });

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
