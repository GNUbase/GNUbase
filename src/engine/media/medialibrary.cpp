// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/media/medialibrary.h"

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/rexfile.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/midifile/smf.h"
#include "engine/settings/store.h"
#include "platform/files.h"
#include "platform/text.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <locale>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace fs = std::filesystem;

	namespace
	{
		constexpr const char* g_folders = "library.folders";
		constexpr const char* g_favorites = "library.favorites";
		constexpr const char* g_files = "library.files";
		constexpr const char* g_changed = "mediaLibrary.changed";
		constexpr int g_defaultLimit = 1000;

		// How long a scan that waits for the transport to stop looks again whether it does.
		constexpr std::chrono::milliseconds g_waitForTransport{50};

		// The attributes the user gives files (reference manual pp. 793-800), by the names that sound presets have
		// them under (instrument.savePreset).
		constexpr std::array<const char*, 8> g_textAttributes = {
			"category", "subCategory", "style", "subStyle", "character", "key", "author", "comment"};

		// An attribute a search can use (reference manual pp. 791-800), by the group the Attribute Inspector shows it
		// in: what a file is and what the scan read of it, the musical attributes the user gives it, those of the
		// file itself, and the user's own (library.userAttributes, p. 800).
		struct Attribute
		{
			const char* name;
			const char* type;  // text, number or boolean
			const char* group; // media, musical, file or user
		};

		constexpr std::array<Attribute, 16> g_attributes = {{
			{"name", "text", "media"},
			{"type", "text", "media"},
			{"length", "number", "media"},
			{"size", "number", "media"},
			{"sampleRate", "number", "media"},
			{"channels", "number", "media"},
			{"category", "text", "musical"},
			{"subCategory", "text", "musical"},
			{"style", "text", "musical"},
			{"subStyle", "text", "musical"},
			{"character", "text", "musical"},
			{"key", "text", "musical"},
			{"rating", "number", "musical"},
			{"tempo", "number", "musical"},
			{"author", "text", "file"},
			{"comment", "text", "file"},
		}};

		// The logical filter's operators, in the order of reference manual pp. 791-793: those that compare text,
		// those that compare numbers, and the two that need none.
		constexpr std::array<const char*, 9> g_logicalOperators = {
			"contains", "matchesWords", "omits", "equals", "atLeast", "atMost", "inRange", "isEmpty", "matches"};
		constexpr size_t g_maxConditions = 7; // filter lines
		constexpr size_t g_maxNameLength = 100;
		constexpr const char* g_userAttributes = "library.userAttributes";

		constexpr std::array<const char*, 17> g_audioExtensions = {".wav", ".w64", ".rf64", ".bwf", ".aif", ".aiff",
			".aifc", ".flac", ".ogg", ".mp3", ".m4a", ".aac", ".mp4", ".wave", ".rx2", ".rex", ".rcy"};
		constexpr std::array<const char*, 3> g_midiExtensions = {".mid", ".midi", ".smf"};
		constexpr std::array<const char*, 1> g_midiLoopExtensions = {".midiloop"};
		constexpr std::array<const char*, 1> g_patternExtensions = {".patternbank"};
		constexpr std::array<const char*, 1> g_trackPresetExtensions = {".trackpreset"};
		constexpr std::array<const char*, 4> g_pluginPresetExtensions = {
			".vstpreset", ".fxp", ".aupreset", ".eqpreset"}; // the equalizer's count as those (p. 781)
		constexpr std::array<const char*, 1> g_stripPresetExtensions = {".strippreset"};
		constexpr std::array<const char*, 1> g_fxChainPresetExtensions = {".fxchainpreset"};
		constexpr std::array<const char*, 9> g_videoExtensions = {
			".mov", ".avi", ".m4v", ".webm", ".mkv", ".mpg", ".mpeg", ".wmv", ".dv"};
		constexpr std::array<const char*, 1> g_projectExtensions = {".dawproject"};

		// The media types of the Show Media Types selector (reference manual p. 781), in their order there.
		constexpr std::array<const char*, 10> g_mediaTypes = {"audio", "midi", "midiloop", "pattern", "trackpreset",
			"pluginpreset", "strippreset", "fxchainpreset", "video", "project"};

		template <size_t N>
		bool hasExtension(const std::string& extension, const std::array<const char*, N>& extensions)
		{
			return std::find(extensions.begin(), extensions.end(), extension) != extensions.end();
		}

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		Json object(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"additionalProperties", false}, {"properties", std::move(properties)},
				{"required", required}};
		}

		Json listOf(Json items)
		{
			return {{"type", "array"}, {"items", std::move(items)}};
		}

		// The user's attributes. To change them, null (or an empty text) takes one away. change is what a command
		// takes, which names the library's attributes only; what a file is described with, and what the library keeps
		// of it, has the values of the user's own attributes too (reference manual p. 800).
		Json attributesSchema(bool change)
		{
			const auto type = [change](const char* name) { return change ? Json::array({name, "null"}) : Json(name); };
			Json properties;
			for (const char* name : g_textAttributes)
				properties[name] = {{"type", type("string")}, {"maxLength", 1000}};
			properties["rating"] = {{"type", type("integer")}, {"minimum", 1}, {"maximum", 5}};
			properties["tempo"] = {{"type", type("number")}, {"minimum", 1}, {"maximum", 1000}};
			Json schema = object(std::move(properties));
			if (!change)
				schema["additionalProperties"] = {{"type", Json::array({"string", "number", "boolean"})}};
			return schema;
		}

		// The values of the user's own attributes that a command changes, by name (reference manual p. 800).
		Json userValuesSchema(bool change)
		{
			Json types = Json::array({"string", "number", "boolean"});
			if (change)
				types.push_back("null");
			return {{"type", "object"}, {"additionalProperties", {{"type", std::move(types)}}}};
		}

		// A text without spaces around it, for a name the user typed.
		std::string trimmed(const std::string& given)
		{
			const auto first = given.find_first_not_of(" \t");
			if (first == std::string::npos)
				return {};
			return given.substr(first, given.find_last_not_of(" \t") - first + 1);
		}

		// A path as the library and JSON have it, or none if it can't be written in UTF-8: Linux allows any bytes in
		// names, Windows invalid UTF-16.
		std::optional<std::string> utf8(const fs::path& path)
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

		// The media types as a JSON schema enum (reference manual p. 781).
		Json mediaTypesSchema()
		{
			Json types = Json::array();
			for (const char* type : g_mediaTypes)
				types.push_back(type);
			return {{"type", "string"}, {"enum", std::move(types)}};
		}

		// A media type by a file's extension (reference manual p. 781): one of g_mediaTypes, or null for other files.
		const char* typeOf(const fs::path& file)
		{
			const std::string extension = text::asciiLower(utf8(file.extension()).value_or(std::string()));
			if (hasExtension(extension, g_audioExtensions))
				return "audio";
			if (hasExtension(extension, g_midiExtensions))
				return "midi";
			if (hasExtension(extension, g_midiLoopExtensions))
				return "midiloop";
			if (hasExtension(extension, g_patternExtensions))
				return "pattern";
			if (hasExtension(extension, g_trackPresetExtensions))
				return "trackpreset";
			if (hasExtension(extension, g_pluginPresetExtensions))
				return "pluginpreset";
			if (hasExtension(extension, g_stripPresetExtensions))
				return "strippreset";
			if (hasExtension(extension, g_fxChainPresetExtensions))
				return "fxchainpreset";
			if (hasExtension(extension, g_videoExtensions))
				return "video";
			if (hasExtension(extension, g_projectExtensions))
				return "project";
			return nullptr;
		}

		// Hidden files, among them the ones macOS keeps beside others on foreign drives ("._Kick.wav").
		bool hidden(const fs::path& path)
		{
			const fs::path name = path.filename();
			return !name.empty() && name.native().front() == '.';
		}

		// A folder as the library names it: absolute, with the system's separators and none at the end.
		std::string folderPath(const std::string& given)
		{
			fs::path path = fs::u8path(given);
			require(path.is_absolute(), "the folder must be an absolute path: " + given);
			path = path.lexically_normal();
			if (!path.has_filename() && path.has_relative_path())
				path = path.parent_path();
			return path.u8string();
		}

		std::string existingFolder(const std::string& given)
		{
			std::string folder = folderPath(given);
			std::error_code error;
			require(fs::is_directory(fs::u8path(folder), error), "there is no folder " + folder);
			return folder;
		}

		// Paths for comparing: Windows doesn't tell the case of letters apart.
		std::string comparable(const std::string& path)
		{
#ifdef _WIN32
			return text::asciiLower(path);
#else
			return path;
#endif
		}

		// The library's files by their comparable paths. A file has one path there, the one it was first found under,
		// however the folder is spelled that a scan or a client names.
		class Paths
		{
		public:
			explicit Paths(const Json& files)
			{
				for (const auto& item : files.items())
					m_paths.emplace(comparable(item.key()), item.key());
			}

			// The library's path of the file, or the one given if the library doesn't have it.
			std::string find(const std::string& path) const
			{
				const auto found = m_paths.find(comparable(path));
				return found == m_paths.end() ? path : found->second;
			}

		private:
			std::unordered_map<std::string, std::string> m_paths;
		};

		// Tells which paths are in a folder, or in one of its folders.
		class Inside
		{
		public:
			explicit Inside(const std::string& folder) : m_start(comparable(folder))
			{
				const std::string separator = fs::path(std::string(1, '/')).make_preferred().u8string();
				if (m_start.empty() || m_start.back() != separator.front())
					m_start += separator;
			}

			bool operator()(const std::string& path) const
			{
				return comparable(path.substr(0, m_start.size())) == m_start;
			}

		private:
			std::string m_start;
		};

		bool insideAny(const Json& folders, const std::string& path)
		{
			return std::any_of(folders.begin(), folders.end(),
				[&path](const Json& folder) { return Inside(folder.get<std::string>())(path); });
		}

		bool same(const std::string& a, const std::string& b)
		{
			return comparable(a) == comparable(b);
		}

		// Whether a folder is one of the folders or in one of them.
		bool covers(const Json& folders, const std::string& folder)
		{
			return insideAny(folders, folder) ||
				std::any_of(folders.begin(), folders.end(),
					[&folder](const Json& each) { return same(each.get<std::string>(), folder); });
		}

		// How long a MIDI file plays, in seconds, and its first tempo.
		void describeMidi(const std::string& path, Json& entry)
		{
			const midifile::File file = midifile::load(path);
			std::map<int64_t, double> tempos; // seconds per quarter note, by tick
			int64_t end = 0;
			for (const midifile::Track& track : file.tracks)
			{
				end = std::max(end, track.end);
				for (const midifile::Event& event : track.events)
					if (event.status == midifile::g_statusMeta && event.meta == midifile::g_metaTempo &&
						event.data.size() == 3)
						tempos[event.tick] =
							((event.data[0] * 65536.0) + (event.data[1] * 256.0) + event.data[2]) / 1000000.0;
			}
			if (!tempos.empty() && tempos.begin()->second > 0.0)
				entry["tempo"] = 60.0 / tempos.begin()->second;
			double seconds = 0.0;
			double quarter = 0.5;
			int64_t from = 0;
			const auto until = [&](int64_t tick)
			{
				seconds += static_cast<double>(tick - from) / file.ticksPerQuarter * quarter;
				from = tick;
			};
			for (const auto& [tick, length] : tempos)
			{
				until(std::min(tick, end));
				quarter = length;
			}
			until(std::max(from, end));
			entry["length"] = seconds;
		}

		// What the library keeps of a file, or none if it can't be read as what its extension says. Audio and MIDI
		// files that can't be read are left out; video files are listed even without a length, as the Show Media
		// Types selector shows all video files (reference manual p. 781); the preset, pattern and project files are
		// listed without their content being read.
		std::optional<Json> describe(const fs::path& file, const char* type, int64_t size, int64_t modified)
		{
			Json entry = {{"type", type}, {"size", size}, {"modified", modified}};
			const std::string kind = type;
			try
			{
				if (kind == "audio" || kind == "video")
				{
					if (kind == "audio" && isRexFile(file.u8string()))
					{
						const RexLoop loop = readRexFile(file.u8string());
						const auto frames =
							static_cast<double>(loop.samples.size()) / static_cast<double>(loop.channels);
						entry["length"] = frames / loop.sampleRate;
						entry["sampleRate"] = loop.sampleRate;
						entry["channels"] = loop.channels;
					}
					else
					{
						const AudioFileInfo info = AudioFileReader::open(file.u8string())->info();
						if (info.sampleRate <= 0.0)
							return kind == "audio" ? std::optional<Json>(std::nullopt) : std::optional<Json>(entry);
						entry["length"] = static_cast<double>(info.frames) / info.sampleRate;
						entry["sampleRate"] = info.sampleRate;
						entry["channels"] = info.channels;
						if (kind == "video")
							entry["movie"] = info.movie;
					}
				}
				else if (kind == "midi" || kind == "midiloop")
				{
					describeMidi(file.u8string(), entry);
				}
			}
			catch (const std::exception&)
			{
				return kind == "video" ? std::optional<Json>(entry) : std::optional<Json>(std::nullopt);
			}
			return entry;
		}

		// A file's size and modification time, which tell a scan whether it changed; none if it is gone.
		std::optional<std::pair<int64_t, int64_t>> stamp(const fs::path& file)
		{
			std::error_code error;
			const auto size = fs::file_size(file, error);
			if (error)
				return std::nullopt;
			const auto time = fs::last_write_time(file, error);
			if (error)
				return std::nullopt;
			return std::pair{static_cast<int64_t>(size), static_cast<int64_t>(time.time_since_epoch().count())};
		}

		// The media type of a file whose extension names none, with Scan Unknown File Types on (reference manual p.
		// 807): what the file can be read as, audio first and then MIDI, or null for one that can't be recognized.
		// Whether the file can be read as an audio file.
		bool readsAsAudio(const fs::path& file)
		{
			try
			{
				return AudioFileReader::open(file.u8string())->info().sampleRate > 0.0;
			}
			catch (const std::exception&)
			{
				return false;
			}
		}

		// Whether a file starts like a MIDI file, as midifile::read takes one: "MThd", or "RIFF" with the form type
		// RMID. midifile::load reads the whole file, which for a disk image, a video or a SoundFont of a gigabyte or
		// more is more than a scan can hold, so a scan looks at the first twelve bytes first (reference manual p. 807).
		bool startsLikeMidi(const fs::path& file)
		{
			std::ifstream in(file, std::ios::binary);
			char head[12] = {};
			in.read(head, sizeof head);
			const auto got = static_cast<size_t>(in.gcount());
			if (got < 4) // not even a tag
				return false;
			const std::string_view start(head, 4);
			if (start == "MThd")
				return true;
			return start == "RIFF" && got >= 12 && std::string_view(head + 8, 4) == "RMID";
		}

		// The same as a MIDI file.
		bool readsAsMidi(const fs::path& file)
		{
			if (!startsLikeMidi(file))
				return false;
			try
			{
				return !midifile::load(file.u8string()).tracks.empty();
			}
			catch (const std::exception&)
			{
				return false;
			}
		}

		const char* probedType(const fs::path& file)
		{
			if (readsAsAudio(file))
				return "audio";
			return readsAsMidi(file) ? "midi" : nullptr;
		}

		// Looks through the folders for media files, on a job's thread: "files" has those that are new or changed
		// since known was made, "removed" those of known that are gone. unreadable counts those that can't be read or
		// whose paths aren't valid text. With unknownTypes, a file whose extension names no media type is tried as
		// audio and then as MIDI, and one that can't be recognized is left out without counting as unreadable. The
		// scan never reads the disk while the transport plays, counts in or records (reference manual p. 807): it asks
		// before each file, while it walks the folders and while it reads them, and says with waiting that it waits
		// until the transport stops.
		Json scan(const std::vector<std::string>& folders, const Json& known, JobContext& job, const Engine& engine,
			int& unreadable, bool unknownTypes)
		{
			Json files = Json::object();
			Json removed = Json::array();
			const Paths paths(known);
			// A scan stops before the file it would read while the transport runs, and goes on once it stopped.
			const auto waitForTransport = [&engine, &job]
			{
				if (!engine.transportRunning())
					return;
				job.waiting(true, "playback or recording");
				while (engine.transportRunning())
				{
					job.checkCancelled();
					std::this_thread::sleep_for(g_waitForTransport);
				}
				job.waiting(false, std::string());
			};
			size_t done = 0;
			for (const std::string& folder : folders)
			{
				const fs::path root = fs::u8path(folder);
				std::error_code error;
				// With the library's paths, and the media type that the file's extension names or, with
				// unknownTypes, none until the file is read.
				std::vector<std::tuple<fs::path, std::string, const char*>> found;
				auto entry =
					fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, error);
				for (; !error && entry != fs::recursive_directory_iterator(); entry.increment(error))
				{
					job.checkCancelled();
					waitForTransport();
					std::error_code ignored;
					if (hidden(entry->path()))
					{
						// A hidden folder's files stay out too, as do the `._` files that macOS writes beside them.
						entry.disable_recursion_pending();
						continue;
					}
					const char* type = typeOf(entry->path());
					if ((type == nullptr && !unknownTypes) || !entry->is_regular_file(ignored))
						continue;
					if (const std::optional<std::string> path = utf8(entry->path()))
						found.emplace_back(entry->path(), paths.find(*path), type);
					else
						++unreadable;
				}
				for (size_t i = 0; i < found.size(); ++i)
				{
					const auto& [file, path, extensionType] = found[i];
					job.checkCancelled();
					waitForTransport();
					job.progress(
						(static_cast<double>(done) + (static_cast<double>(i) / static_cast<double>(found.size()))) /
							static_cast<double>(folders.size()),
						file.filename().u8string());
					const auto now = stamp(file);
					if (!now)
						continue;
					if (const auto before = known.find(path); before != known.end() &&
						before->at("size") == now->first && before->at("modified") == now->second)
						continue;
					const char* type = extensionType != nullptr ? extensionType : probedType(file);
					if (type == nullptr)
						continue; // a file that can't be recognized, which Scan Unknown File Types leaves out
					if (std::optional<Json> described = describe(file, type, now->first, now->second))
						files[path] = std::move(*described);
					else
						++unreadable;
				}
				// A file goes from the library only when it is known to be gone, so that a drive that isn't there now,
				// or a folder that couldn't be read, doesn't cost the attributes of its files.
				const Inside inside(folder);
				std::set<std::string> there;
				for (const auto& each : found)
					there.insert(std::get<1>(each));
				std::vector<std::string> gone;
				for (const auto& item : known.items())
					if (inside(item.key()) && there.count(item.key()) == 0 &&
						!fs::exists(fs::u8path(item.key()), error) && !error)
						gone.push_back(item.key());
				if (fs::is_directory(root, error))
					for (std::string& file : gone)
						removed.push_back(std::move(file));
				++done;
			}
			return {{"files", std::move(files)}, {"removed", std::move(removed)}};
		}

		// A file's value of an attribute, or null: of the name it has, the media type the library found, the details
		// the scan read of it, or an attribute it was given (reference manual pp. 793-800).
		Json attributeOf(const Json& media, const std::string& name)
		{
			if (name == "name" || name == "type")
				return media.at(name);
			if (name == "length" || name == "size" || name == "sampleRate" || name == "channels")
			{
				const auto detail = media.find(name);
				return detail == media.end() ? Json(nullptr) : *detail;
			}
			const Json& attributes = media.at("attributes");
			const auto found = attributes.find(name);
			return found == attributes.end() ? Json(nullptr) : *found;
		}

		// A media file's category or sub category tags it as drums or effects (reference manual pp. 421, 782).
		bool drumsOrEffects(const Json& attributes)
		{
			constexpr std::array<const char*, 2> names = {"category", "subCategory"};
			return std::any_of(names.begin(), names.end(),
				[&attributes](const char* name)
				{
					const auto found = attributes.find(name);
					return found != attributes.end() && found->is_string() &&
						drumsOrEffectsTag(found->get<std::string>());
				});
		}

		// A file as the commands return it. entry is what the library keeps of it, or null.
		Json media(const std::string& path, const char* type, const Json* entry)
		{
			const fs::path file = fs::u8path(path);
			Json result = {{"path", path}, {"name", file.filename().u8string()}, {"type", type},
				{"inLibrary", entry != nullptr}, {"attributes", Json::object()}};
			if (entry == nullptr)
				return result;
			for (const char* detail : {"size", "length", "sampleRate", "channels", "movie"})
				if (const auto found = entry->find(detail); found != entry->end())
					result[detail] = *found;
			if (const auto attributes = entry->find("attributes"); attributes != entry->end())
				result["attributes"] = *attributes;
			// The user's tempo goes before the file's own.
			if (entry->contains("tempo") && !result["attributes"].contains("tempo"))
				result["attributes"]["tempo"] = entry->at("tempo");
			return result;
		}

		// What a text search looks at: the name and every attribute.
		std::string searchable(const Json& found)
		{
			std::string all = found.at("name").get<std::string>();
			for (const Json& attribute : found.at("attributes"))
				all += "\n" + (attribute.is_string() ? attribute.get<std::string>() : attribute.dump());
			return text::asciiLower(std::move(all));
		}

		bool byName(const Json& a, const Json& b)
		{
			const std::string x = text::asciiLower(a.at("name").get<std::string>());
			const std::string y = text::asciiLower(b.at("name").get<std::string>());
			return x != y ? x < y : a.at("path") < b.at("path");
		}

		// The folders to start browsing from: the user's own one, and the drives or the root folder.
		std::vector<fs::path> rootFolders()
		{
			std::vector<fs::path> roots;
			std::error_code error;
#ifdef _WIN32
			if (const auto home = files::processEnvironment("USERPROFILE"); home && fs::is_directory(*home, error))
				roots.push_back(*home);
			for (char drive = 'A'; drive <= 'Z'; ++drive)
				if (const fs::path root(std::string(1, drive) + ":\\"); fs::is_directory(root, error))
					roots.push_back(root);
#else
			if (const auto home = files::processEnvironment("HOME"); home && fs::is_directory(*home, error))
				roots.push_back(*home);
			for (const char* root : {"/", "/Volumes", "/media", "/mnt"})
				if (fs::is_directory(root, error))
					roots.emplace_back(root);
#endif
			return roots;
		}

		Json folderSchema()
		{
			return object(
				{{"name", {{"type", "string"}}}, {"path", {{"type", "string"}}}, {"scanned", {{"type", "boolean"}}},
					{"within", {{"type", "boolean"}}}, {"containsScanned", {{"type", "boolean"}}}},
				{"name", "path", "scanned", "within", "containsScanned"});
		}

		Json attributeTypeSchema()
		{
			return {{"type", "string"}, {"enum", Json::array({"text", "number", "boolean"})}};
		}

		// The logical filter's operators, as its schema lists them (reference manual pp. 791-793).
		Json operatorsSchema()
		{
			Json operators = Json::array();
			for (const char* op : g_logicalOperators)
				operators.push_back(op);
			return operators;
		}

		// An attribute as mediaLibrary.get lists them, with the group the Attribute Inspector shows it in.
		Json attributeSchema()
		{
			return object(
				{{"name", {{"type", "string"}}}, {"type", attributeTypeSchema()}, {"group", {{"type", "string"}}}},
				{"name", "type", "group"});
		}

		Json mediaSchema()
		{
			const Json number = {{"type", "number"}};
			const Json integer = {{"type", "integer"}};
			return object(
				{{"path", {{"type", "string"}}}, {"name", {{"type", "string"}}}, {"type", mediaTypesSchema()},
					{"inLibrary", {{"type", "boolean"}}}, {"size", integer}, {"length", number}, {"sampleRate", number},
					{"channels", integer}, {"movie", {{"type", "boolean"}}}, {"attributes", attributesSchema(false)}},
				{"path", "name", "type", "inLibrary", "attributes"});
		}

		// The library's file, medialibrary.json in the settings folder. Belongs to the command thread.
		// ponytail: one JSON file, written whole after each change and searched from start to end, which is quick
		// enough for some ten thousand files; a real database (SQLite) if libraries get much larger.
		class Library
		{
		public:
			explicit Library(const fs::path& directory)
				: m_store(
					  settings::Format{"medialibrary", 1,
						  {{g_folders, "The folders that are scanned.", listOf({{"type", "string"}}), Json::array()},
							  {g_favorites, "The favorite folders.",
								  listOf(object({{"name", {{"type", "string"}}}, {"folder", {{"type", "string"}}}},
									  {"name", "folder"})),
								  Json::array()},
							  {g_files, "The media files found, by path.",
								  {{"type", "object"},
									  {"additionalProperties",
										  {{"type", "object"},
											  {"properties",
												  {{"type", mediaTypesSchema()}, {"size", {{"type", "integer"}}},
													  {"modified", {{"type", "integer"}}},
													  {"length", {{"type", "number"}}},
													  {"sampleRate", {{"type", "number"}}},
													  {"channels", {{"type", "integer"}}},
													  {"movie", {{"type", "boolean"}}}, {"tempo", {{"type", "number"}}},
													  {"attributes", attributesSchema(false)}}},
											  {"required", {"type", "size", "modified"}}}}},
								  Json::object()},
							  {g_userAttributes, "The attributes the user defined, with what their values are.",
								  listOf(object({{"name", {{"type", "string"}}}, {"type", attributeTypeSchema()}},
									  {"name", "type"})),
								  Json::array()}},
						  {}},
					  directory)
			{
			}

			const Json& folders() const { return m_store.value(g_folders); }
			const Json& favorites() const { return m_store.value(g_favorites); }
			const Json& files() const { return m_store.value(g_files); }
			// The attributes the user defined, with their names and types (reference manual p. 800).
			const Json& userAttributes() const { return m_store.value(g_userAttributes); }

			// Whether a folder is scanned: it is one of the library's or in one.
			bool scans(const std::string& folder) const { return covers(folders(), folder); }

			void modify(const char* key, const std::function<Json(const Json&)>& change)
			{
				m_store.modify(key, change);
			}

			Json status() const
			{
				return {{"folders", folders()}, {"favorites", favorites()}, {"files", files().size()},
					{"file", m_store.file().empty() ? Json(nullptr) : Json(m_store.file().u8string())},
					{"readOnly", m_store.loadReport().readOnly}, {"problems", m_store.loadReport().problems}};
			}

			// Whether a folder is in one of the library's, and so scanned with it.
			bool within(const std::string& folder) const { return insideAny(folders(), folder); }

			// Whether one of the library's folders is this one or in it: a folder around a scanned one leads to it in
			// the File Browser, and a scan of the folder would cover the scanned one.
			bool containsScanned(const std::string& folder) const
			{
				const Inside inside(folder);
				return std::any_of(folders().begin(), folders().end(),
					[&folder, &inside](const Json& each)
					{
						const auto scanned = each.get<std::string>();
						return same(scanned, folder) || inside(scanned);
					});
			}

			// Adds a folder to those scanned, unless it is in one of them; it takes the place of those inside it.
			void addFolder(const std::string& folder)
			{
				modify(g_folders,
					[&folder](const Json& before)
					{
						if (covers(before, folder))
							return before;
						Json after = Json::array();
						const Inside inside(folder);
						std::copy_if(before.begin(), before.end(), std::back_inserter(after),
							[&inside](const Json& each) { return !inside(each.get<std::string>()); });
						after.push_back(folder);
						return after;
					});
			}

			// Starts a scan of the folders, or returns the job that already runs one of the same folders with the
			// same Scan Unknown File Types setting. A scan waits before each file while the transport plays or
			// records, as the reference never scans then (reference manual p. 807): it says so with job.get's waiting
			// and detail until it goes on.
			static Json startScan(const Library& library, Jobs& jobs, const Engine& engine,
				const std::vector<std::string>& folders, bool unknownTypes)
			{
				// What the scan works on: the folders, and whether it tries the files whose extension names no
				// media type, so that a scan of the same folders with the other setting is a job of its own.
				const Json subject = {{"folders", folders}, {"unknownTypes", unknownTypes}};
				if (const std::optional<Json> running = jobs.running("mediaLibrary.scan", subject))
					return *running;
				return jobs.start(
					"mediaLibrary.scan",
					[folders, known = library.files(), unknownTypes, &engine](JobContext& job)
					{
						int unreadable = 0;
						Json result = job.command(
							"mediaLibrary.finishScan", scan(folders, known, job, engine, unreadable, unknownTypes));
						result["unreadable"] = unreadable;
						return result;
					},
					{}, subject);
			}

		private:
			settings::Store m_store;
		};

		// The user's own attributes, by the type of their values (reference manual p. 800), or none if the user
		// didn't define one.
		std::optional<std::string> userAttributeType(const Library& library, const std::string& name)
		{
			for (const Json& attribute : library.userAttributes())
				if (attribute.at("name") == name)
					return attribute.at("type").get<std::string>();
			return std::nullopt;
		}

		// The attributes a search can use: the library's own and those the user defined.
		Json attributeList(const Library& library)
		{
			Json list = Json::array();
			for (const Attribute& attribute : g_attributes)
				list.push_back({{"name", attribute.name}, {"type", attribute.type}, {"group", attribute.group}});
			for (const Json& attribute : library.userAttributes())
				list.push_back({{"name", attribute.at("name")}, {"type", attribute.at("type")}, {"group", "user"}});
			return list;
		}

		// Whether a search can name the attribute: one of the library's, or one the user defined.
		bool knownAttribute(const Library& library, const std::string& name)
		{
			if (std::any_of(g_attributes.begin(), g_attributes.end(),
					[&name](const Attribute& attribute) { return name == attribute.name; }))
				return true;
			return userAttributeType(library, name).has_value();
		}

		// A value as text, in lower case, for the logical filter's text comparisons (reference manual pp. 791-793).
		std::string comparableText(const Json& value)
		{
			if (value.is_string())
				return text::asciiLower(value.get<std::string>());
			if (value.is_boolean())
				return value.get<bool>() ? "true" : "false";
			// As searchable() has a number's text: with all its digits, whatever the locale.
			if (value.is_number())
				return value.dump();
			return {};
		}

		// A value as a number, whether it is one or a text that is one.
		std::optional<double> numberOf(const Json& value)
		{
			if (value.is_number())
				return value.get<double>();
			if (value.is_boolean())
				return value.get<bool>() ? 1.0 : 0.0;
			if (!value.is_string())
				return std::nullopt;
			// A stream with the classic locale, since std::stod takes the one the program runs under, where a
			// comma is the decimal separator and "120.5" is no number.
			std::istringstream given(value.get<std::string>());
			given.imbue(std::locale::classic());
			double number = 0.0;
			given >> number;
			if (given.fail() || given.peek() != std::char_traits<char>::eof())
				return std::nullopt;
			return number;
		}

		// The words of a text in lower case, for matches words: the ASCII letters and digits, and every byte from
		// 0x80 on, which is a letter of another script, such as Cyrillic or Japanese, that asciiLower leaves alone.
		std::vector<std::string> wordsOf(const std::string& given)
		{
			std::vector<std::string> words;
			std::string word;
			for (const char c : given)
			{
				if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || static_cast<unsigned char>(c) >= 0x80U)
				{
					word += c;
				}
				else if (!word.empty())
				{
					words.push_back(word);
					word.clear();
				}
			}
			if (!word.empty())
				words.push_back(std::move(word));
			return words;
		}

		// Whether an attribute has no value: a file without it, or one the user cleared.
		bool emptyValue(const Json& value)
		{
			return value.is_null() || (value.is_string() && value.get<std::string>().empty());
		}

		// The logical filter (reference manual pp. 791-793): filter lines, each with the attributes it looks at, or
		// the file's name and its attributes for Any Attribute, an operator and a value. A file is in the result when
		// it fits every line; a line with nothing typed in it yet, as while the user types, doesn't count.
		class LogicalFilter
		{
		public:
			LogicalFilter(const Library& library, const Json& given)
			{
				require(given.is_array(), "logical is a list of filter lines");
				require(given.size() <= g_maxConditions, "the logical filter takes at most 7 conditions");
				for (const Json& line : given)
					if (auto condition = read(library, line))
						m_conditions.push_back(std::move(*condition));
			}

			bool matches(const Json& found) const
			{
				return std::all_of(m_conditions.begin(), m_conditions.end(),
					[&found](const Condition& condition) { return fits(condition, found); });
			}

		private:
			struct Condition
			{
				std::vector<std::string> attributes; // empty for Any Attribute
				std::string op;
				Json value; // a text or a number
				Json to;    // the upper limit of inRange
				// What the value's comparisons need, which fits works out for every file otherwise.
				std::string text;                 // the value as text, in lower case
				std::vector<std::string> words;   // its words, for matchesWords
				std::optional<TextSearch> search; // for matches
				std::optional<double> number;     // its number, for equals and the limits
				std::optional<double> upper;      // to's number
			};

			static std::optional<Condition> read(const Library& library, const Json& given)
			{
				require(given.is_object(), "a condition is an object");
				Condition condition;
				condition.op = given.value("operator", std::string());
				require(std::find(g_logicalOperators.begin(), g_logicalOperators.end(), condition.op) !=
						g_logicalOperators.end(),
					"there is no operator " + condition.op);
				for (const Json& name : given.value("attributes", Json::array()))
				{
					const auto attribute = name.get<std::string>();
					require(knownAttribute(library, attribute), "there is no attribute " + attribute);
					condition.attributes.push_back(attribute);
				}
				condition.value = given.value("value", Json());
				condition.to = given.value("to", Json());
				if (condition.op != "isEmpty" && emptyValue(condition.value))
					return std::nullopt;
				require(condition.op != "inRange" || !emptyValue(condition.to), "inRange takes a value and a to");
				condition.text = comparableText(condition.value);
				if (condition.op == "matchesWords")
				{
					condition.words = wordsOf(condition.text);
					// A value without a word, such as "-", has nothing to match, so it doesn't count either.
					if (condition.words.empty())
						return std::nullopt;
				}
				if (condition.op == "equals" || condition.op == "atLeast" || condition.op == "atMost" ||
					condition.op == "inRange")
					condition.number = numberOf(condition.value);
				if (condition.op == "inRange")
					condition.upper = numberOf(condition.to);
				if (condition.op == "matches")
					condition.search.emplace(condition.text);
				return condition;
			}

			// The values of the file that a condition looks at: those of the attributes it names, or for Any
			// Attribute the name and the attributes that the text search looks at (searchable). The numbers of the
			// row, which the user never sees, are only there when the line names them.
			static std::vector<Json> valuesOf(const Json& found, const Condition& condition)
			{
				std::vector<Json> values;
				if (!condition.attributes.empty())
				{
					for (const std::string& attribute : condition.attributes)
						values.push_back(attributeOf(found, attribute));
					return values;
				}
				values.push_back(found.at("name"));
				for (const Json& attribute : found.at("attributes"))
					values.push_back(attribute);
				return values;
			}

			// Whether one of the values of the file fits the condition: several attributes match either one.
			static bool fits(const Condition& condition, const Json& found)
			{
				const std::vector<Json> values = valuesOf(found, condition);
				const auto any = [&values](const std::function<bool(const Json&)>& test)
				{ return std::any_of(values.begin(), values.end(), test); };
				const auto contains = [&condition](const Json& value)
				{ return comparableText(value).find(condition.text) != std::string::npos; };
				if (condition.op == "contains")
					return any(contains);
				if (condition.op == "omits")
					return !any(contains);
				if (condition.op == "equals")
				{
					return any(
						[&condition](const Json& value)
						{
							if (condition.number)
								if (const std::optional<double> other = numberOf(value);
									other && *other == *condition.number)
									return true;
							return comparableText(value) == condition.text;
						});
				}
				if (condition.op == "matchesWords")
				{
					const std::vector<std::string>& wanted = condition.words;
					return any(
						[&wanted](const Json& value)
						{
							const std::vector<std::string> words = wordsOf(comparableText(value));
							return std::all_of(wanted.begin(), wanted.end(), [&words](const std::string& word)
								{ return std::find(words.begin(), words.end(), word) != words.end(); });
						});
				}
				if (condition.op == "matches")
				{
					if (!condition.search.has_value())
						return false;
					const TextSearch& search = condition.search.value();
					return any([&search](const Json& value) { return search.matches(comparableText(value)); });
				}
				if (condition.op == "isEmpty")
					return any([](const Json& value) { return emptyValue(value); });
				// atLeast, atMost and inRange compare numbers.
				if (!condition.number || (condition.op == "inRange" && !condition.upper))
					return false;
				return any(
					[&condition](const Json& value)
					{
						const std::optional<double> number = numberOf(value);
						if (!number)
							return false;
						if (condition.op == "atLeast")
							return *number >= *condition.number;
						if (condition.op == "atMost")
							return *number <= *condition.number;
						return *number >= *condition.number && *number <= *condition.upper;
					});
			}

			std::vector<Condition> m_conditions;
		};

		// The filters of mediaLibrary.search: each an attribute with the values that fit.
		bool passes(const Json& found, const Json& filters, const std::string& but = {})
		{
			return std::all_of(filters.begin(), filters.end(),
				[&found, &but](const Json& filter)
				{
					const auto name = filter.at("attribute").get<std::string>();
					const Json& values = filter.at("values");
					return name == but ||
						std::find(values.begin(), values.end(), attributeOf(found, name)) != values.end();
				});
		}

		// Sorts files by name and cuts them at the limit.
		Json limited(Json files, const Json& parameters)
		{
			std::sort(files.begin(), files.end(), byName);
			const auto limit = static_cast<size_t>(parameters.value("limit", g_defaultLimit));
			if (files.size() > limit)
				files.erase(files.begin() + static_cast<Json::difference_type>(limit), files.end());
			return files;
		}

		Json search(const Library& library, const Json& parameters)
		{
			const TextSearch text(parameters.value("text", std::string()));
			Json allTypes = Json::array();
			for (const char* type : g_mediaTypes)
				allTypes.push_back(type);
			const Json types = parameters.value("types", std::move(allTypes));
			const Json filters = parameters.value("filters", Json::array());
			for (const Json& filter : filters)
				require(knownAttribute(library, filter.at("attribute").get<std::string>()),
					"there is no attribute " + filter.at("attribute").get<std::string>());
			const LogicalFilter logical(library, parameters.value("logical", Json::array()));
			// The Rating Filter (reference manual p. 781): the fewest stars a file has, 0 for any.
			const int rating = parameters.value("rating", 0);
			std::optional<Inside> inside;
			if (const auto folder = parameters.find("folder"); folder != parameters.end())
				inside.emplace(folderPath(folder->get<std::string>()));
			std::map<std::string, std::map<Json, int>> counted;
			for (const Json& name : parameters.value("count", Json::array()))
			{
				require(knownAttribute(library, name.get<std::string>()),
					"there is no attribute " + name.get<std::string>());
				counted[name.get<std::string>()];
			}
			Json files = Json::array();
			for (const auto& item : library.files().items())
			{
				if (inside && !(*inside)(item.key()))
					continue;
				const auto type = item.value().at("type").get<std::string>();
				if (std::find(types.begin(), types.end(), type) == types.end())
					continue;
				Json found = media(item.key(), type.c_str(), &item.value());
				if (!text.matches(searchable(found)) || !logical.matches(found))
					continue;
				if (rating > 0)
				{
					const Json stars = attributeOf(found, "rating");
					if (!stars.is_number() || stars.get<double>() < static_cast<double>(rating))
						continue;
				}
				// An attribute's column shows what the other columns leave (p. 794), so that further values of its
				// own can be chosen.
				for (auto& [name, values] : counted)
					if (const Json value = attributeOf(found, name); !value.is_null() && passes(found, filters, name))
						++values[value];
				if (passes(found, filters))
					files.push_back(std::move(found));
			}
			Json counts = Json::object();
			for (const auto& [name, values] : counted)
			{
				Json list = Json::array();
				for (const auto& [value, count] : values)
					list.push_back({{"value", value}, {"count", count}});
				counts[name] = std::move(list);
			}
			const size_t total = files.size();
			return {{"files", limited(std::move(files), parameters)}, {"total", total}, {"counts", std::move(counts)}};
		}

		Json browse(const Library& library, const Json& parameters)
		{
			const TextSearch text(parameters.value("text", std::string()));
			Json folders = Json::array();
			Json files = Json::array();
			// Adds a folder, by its own name unless another is given, if it fits the text.
			const auto addFolder = [&](const fs::path& folder, const std::string& given = {})
			{
				const std::optional<std::string> path = utf8(folder);
				if (!path)
					return;
				std::string name = given;
				if (name.empty())
					name = folder.has_filename() ? folder.filename().u8string() : *path;
				if (text.matches(text::asciiLower(name)))
					folders.push_back({{"name", std::move(name)}, {"path", *path}, {"scanned", library.scans(*path)},
						{"within", library.within(*path)}, {"containsScanned", library.containsScanned(*path)}});
			};
			const auto given = parameters.find("folder");
			if (given == parameters.end())
			{
				for (const Json& favorite : library.favorites())
					addFolder(
						fs::u8path(favorite.at("folder").get<std::string>()), favorite.at("name").get<std::string>());
				for (const fs::path& root : rootFolders())
					addFolder(root);
				return {{"folder", nullptr}, {"parent", nullptr}, {"scanned", false}, {"within", false},
					{"folders", std::move(folders)}, {"files", std::move(files)}, {"total", 0}};
			}
			const std::string folder = existingFolder(given->get<std::string>());
			const fs::path path = fs::u8path(folder);
			const Paths paths(library.files());
			std::error_code error;
			auto entry = fs::directory_iterator(path, fs::directory_options::skip_permission_denied, error);
			require(!error, "can't read the folder " + folder + ": " + error.message());
			for (; !error && entry != fs::directory_iterator(); entry.increment(error))
			{
				std::error_code ignored;
				if (hidden(entry->path()))
					continue;
				if (entry->is_directory(ignored))
				{
					addFolder(entry->path());
					continue;
				}
				const char* type = typeOf(entry->path());
				const std::optional<std::string> name = utf8(entry->path());
				if (type == nullptr || !name)
					continue;
				const std::string file = paths.find(*name);
				const auto known = library.files().find(file);
				Json found = media(file, type, known == library.files().end() ? nullptr : &*known);
				if (text.matches(searchable(found)))
					files.push_back(std::move(found));
			}
			std::sort(folders.begin(), folders.end(), byName);
			const size_t total = files.size();
			return {{"folder", folder},
				{"parent", path.has_relative_path() ? Json(path.parent_path().u8string()) : Json()},
				{"scanned", library.scans(folder)}, {"within", library.within(folder)}, {"folders", std::move(folders)},
				{"files", limited(std::move(files), parameters)}, {"total", total}};
		}

		// Puts a scan's result into the library: the user's attributes stay.
		Json finishScan(Library& library, const Json& parameters)
		{
			int added = 0;
			int changed = 0;
			int removed = 0;
			const Json folders = library.folders(); // a copy: modify reads the file again
			library.modify(g_files,
				[&](const Json& before)
				{
					added = changed = removed = 0;
					Json after = before;
					// Again, not only in the scan: another one may have found the files meanwhile.
					const Paths paths(before);
					for (const auto& item : parameters.at("files").items())
					{
						if (!insideAny(folders, item.key()))
							continue; // the folder was taken out while the scan ran
						Json entry = item.value();
						const std::string path = paths.find(item.key());
						if (const auto old = before.find(path); old == before.end())
						{
							++added;
						}
						else
						{
							++changed;
							if (old->contains("attributes"))
								entry["attributes"] = old->at("attributes");
						}
						after[path] = std::move(entry);
					}
					for (const Json& path : parameters.at("removed"))
						removed += static_cast<int>(after.erase(path.get<std::string>()));
					return after;
				});
			return {{"added", added}, {"changed", changed}, {"removed", removed}};
		}

		void setAttributes(Library& library, const Json& parameters)
		{
			require(parameters.contains("attributes") || parameters.contains("user"),
				"mediaLibrary.setAttributes takes attributes or user");
			const Json given = parameters.value("attributes", Json::object());
			const Json user = parameters.value("user", Json::object());
			// What the user's own attributes are, and whether the values fit them (reference manual p. 800).
			for (const auto& item : user.items())
			{
				// The values go by the type of the attribute the user defined.
				const std::string kind = userAttributeType(library, item.key()).value_or(std::string());
				require(!kind.empty(), "there is no user attribute " + item.key());
				if (emptyValue(item.value()))
					continue;
				bool fits = item.value().is_boolean();
				if (kind == "text")
					fits = item.value().is_string();
				else if (kind == "number")
					fits = item.value().is_number();
				require(fits, item.key() + " is a " + kind + " attribute");
			}
			library.modify(g_files,
				[&parameters, &given, &user](const Json& before)
				{
					Json after = before;
					const Paths paths(before);
					// The values of both go into the file's attributes; null or an empty text takes one away.
					const auto set = [](Json& attributes, const Json& values)
					{
						for (const auto& item : values.items())
							if (emptyValue(item.value()))
								attributes.erase(item.key());
							else
								attributes[item.key()] = item.value();
					};
					for (const Json& path : parameters.at("files"))
					{
						const std::string name = paths.find(path.get<std::string>());
						const auto entry = after.find(name);
						require(entry != after.end(), name + " isn't in the media library: scan its folder first");
						Json attributes = entry->value("attributes", Json::object());
						set(attributes, given);
						set(attributes, user);
						if (attributes.empty())
							entry->erase("attributes");
						else
							(*entry)["attributes"] = std::move(attributes);
					}
					return after;
				});
		}

		// Whether the loaded library tags the file as drums or effects, by its path as the library has it.
		bool taggedDrumsOrEffects(const Library& library, const std::string& file)
		{
			std::string name = file;
			std::error_code error;
			if (const fs::path path = fs::absolute(fs::u8path(file), error); !error)
				name = path.lexically_normal().u8string();
			const std::string key = comparable(name);
			for (const auto& item : library.files().items())
				if (comparable(item.key()) == key)
				{
					const auto attributes = item.value().find("attributes");
					return attributes != item.value().end() && drumsOrEffects(*attributes);
				}
			return false;
		}
	}

	bool drumsOrEffectsTag(const std::string& tag)
	{
		std::vector<std::string> words;
		std::string word;
		for (const char c : text::asciiLower(tag))
		{
			if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
			{
				word += c;
			}
			else if (!word.empty())
			{
				words.push_back(word);
				word.clear();
			}
		}
		if (!word.empty())
			words.push_back(std::move(word));
		const bool chromatic = std::find(words.begin(), words.end(), "chromatic") != words.end();
		return std::any_of(words.begin(), words.end(),
			[chromatic](const std::string& each)
			{
				const auto startsWith = [&each](const char* prefix) { return each.rfind(prefix, 0) == 0; };
				return startsWith("drum") || startsWith("effect") || each == "fx" || each == "sfx" ||
					(!chromatic && startsWith("percussion"));
			});
	}

	TextSearch::TextSearch(const std::string& search)
	{
		const std::string text = text::asciiLower(search);
		for (size_t i = 0; i < text.size();)
		{
			constexpr const char* operators = "+,-()";
			const char c = text[i];
			if (c == ' ' || c == '\t')
			{
				++i;
			}
			else if (c == '"')
			{
				const size_t end = std::min(text.find('"', i + 1), text.size());
				if (end > i + 1)
					m_parts.push_back({Token::Text, text.substr(i + 1, end - i - 1)});
				i = end + 1;
			}
			else if (const size_t found = std::string(operators).find(c); found != std::string::npos)
			{
				constexpr std::array<Token, 5> tokens = {Token::And, Token::Or, Token::Not, Token::Open, Token::Close};
				m_parts.push_back({tokens.at(found), {}});
				++i;
			}
			else
			{
				const size_t end = std::min(text.find_first_of(" \t\"+,-()", i), text.size());
				std::string word = text.substr(i, end - i);
				i = end;
				if (word == "and")
					m_parts.push_back({Token::And, {}});
				else if (word == "or")
					m_parts.push_back({Token::Or, {}});
				else if (word == "not")
					m_parts.push_back({Token::Not, {}});
				else
					m_parts.push_back({Token::Text, std::move(word)});
			}
		}
	}

	namespace
	{
		// Reads the parts as an expression while it looks for them in the text. Each function returns whether its
		// part fits, or none if there is nothing to look for.
		class Evaluation
		{
		public:
			Evaluation(const std::vector<TextSearch::Part>& parts, const std::string& text)
				: m_parts(parts), m_text(text)
			{
			}

			bool run()
			{
				bool result = true;
				while (m_at < m_parts.size())
				{
					result = either().value_or(true) && result;
					if (next(TextSearch::Token::Close)) // one that nothing opened
						++m_at;
				}
				return result;
			}

		private:
			bool next(TextSearch::Token token) const { return m_at < m_parts.size() && m_parts[m_at].token == token; }

			std::optional<bool> either()
			{
				std::optional<bool> result = all();
				while (next(TextSearch::Token::Or))
				{
					++m_at;
					if (const std::optional<bool> other = all())
						result = *other || result.value_or(false);
				}
				return result;
			}

			std::optional<bool> all()
			{
				std::optional<bool> result;
				while (m_at < m_parts.size() && !next(TextSearch::Token::Or) && !next(TextSearch::Token::Close))
				{
					if (next(TextSearch::Token::And))
						++m_at;
					else if (const std::optional<bool> other = one())
						result = *other && result.value_or(true);
				}
				return result;
			}

			std::optional<bool> one()
			{
				const TextSearch::Part& part = m_parts[m_at];
				if (part.token == TextSearch::Token::Text)
				{
					++m_at;
					return m_text.find(part.text) != std::string::npos;
				}
				if (part.token == TextSearch::Token::Open)
				{
					++m_at;
					const std::optional<bool> result = either();
					if (next(TextSearch::Token::Close))
						++m_at;
					return result;
				}
				++m_at; // Not
				if (m_at == m_parts.size() || next(TextSearch::Token::And) || next(TextSearch::Token::Or) ||
					next(TextSearch::Token::Close))
					return std::nullopt;
				const std::optional<bool> other = one();
				return other ? std::optional<bool>(!*other) : std::nullopt;
			}

			const std::vector<TextSearch::Part>& m_parts;
			const std::string& m_text;
			size_t m_at = 0;
		};
	}

	bool TextSearch::matches(const std::string& text) const
	{
		return Evaluation(m_parts, text).run();
	}

	void registerMediaLibraryCommands(Engine& engine, Jobs& jobs, ProjectModel& project)
	{
		const auto library = std::make_shared<Library>(engine.settingsDirectory());
		project.setMediaTagCheck([library](const std::string& file) { return taggedDrumsOrEffects(*library, file); });
		const Json text = {{"type", "string"}};
		const Json path = {{"type", "string"}, {"minLength", 1}};
		const Json integer = {{"type", "integer"}};
		const Json limit = {{"type", "integer"}, {"minimum", 1}, {"maximum", 100000}};
		// An attribute's name, which a search can name and a filter column counts by: one of the library's or one the
		// user defined (reference manual pp. 793-800), which mediaLibrary.get lists.
		const Json attributeName = {{"type", "string"}, {"minLength", 1}, {"maxLength", 100}};
		// The Rating Filter's stars (reference manual p. 781).
		const Json ratingSchema = {{"type", "integer"}, {"minimum", 1}, {"maximum", 5}};
		const Json favorite = object({{"name", text}, {"folder", text}}, {"name", "folder"});
		const Json jobResult = object({{"job", Jobs::schema()}}, {"job"});

		engine.registerCommand(
			{"mediaLibrary.get", 1,
				"The media library (reference manual pp. 761-807): folders, the folders that are scanned; favorites, "
				"the favorite folders with their names; files, how many media files it has; attributes, the "
				"attributes a search can use with what their values are, by the group the Attribute Inspector shows "
				"them in. file is where it is kept, null without a settings folder; readOnly and problems say what "
				"was wrong with that file.",
				CommandInfo{}.parameters,
				object({{"folders", listOf(text)}, {"favorites", listOf(favorite)}, {"files", integer},
						   {"attributes", listOf(attributeSchema())}, {"file", {{"type", {"string", "null"}}}},
						   {"readOnly", {{"type", "boolean"}}}, {"problems", listOf(text)}},
					{"folders", "favorites", "files", "attributes", "file", "readOnly", "problems"}),
				true},
			[library](CommandContext&)
			{
				Json status = library->status();
				status["attributes"] = attributeList(*library);
				return status;
			});

		engine.registerCommand(
			{"mediaLibrary.scan", 1,
				"Scans a folder with its subfolders for media files (audio and MIDI files) and keeps it among the "
				"library's folders, or without folder scans all of them again: new and changed files are read, files "
				"that are gone are taken out, and the attributes the user gave stay. The files of a folder or drive "
				"that isn't there now stay too. Hidden files, files that can't be read and those whose names aren't "
				"valid text are left out. A file whose extension names no media type is left out unless unknownTypes "
				"is set (Scan Unknown File Types, p. 807), which tries it as audio and then as MIDI and keeps it only "
				"if it can be read. The scan waits before each file while the transport plays, counts in or records, "
				"and while it reads the folders as while it walks them, as the reference never scans then (p. 807): "
				"the "
				"job says so with waiting and detail each time until the transport stops. Returns "
				"the job, whose result counts the files added, changed, removed and unreadable; the library changes, "
				"with mediaLibrary.changed, once it is done.",
				object({{"folder", path}, {"unknownTypes", {{"type", "boolean"}}}}, {}), jobResult, false},
			[library, &jobs, &engine](CommandContext& context)
			{
				std::vector<std::string> folders;
				if (const auto given = context.parameters().find("folder"); given != context.parameters().end())
				{
					folders.push_back(existingFolder(given->get<std::string>()));
					library->addFolder(folders.front());
					context.emit(g_changed);
				}
				else
				{
					folders = library->folders().get<std::vector<std::string>>();
				}
				const bool unknownTypes = context.parameters().value("unknownTypes", false);
				return Json{{"job", Library::startScan(*library, jobs, engine, folders, unknownTypes)}};
			});

		engine.registerCommand(
			{"mediaLibrary.finishScan", 1,
				"Internal: puts what a mediaLibrary.scan job found into the library. Engine-posted work only; clients "
				"use mediaLibrary.scan.",
				object({{"files", {{"type", "object"}}}, {"removed", listOf(text)}}, {"files", "removed"}),
				object(
					{{"added", integer}, {"changed", integer}, {"removed", integer}}, {"added", "changed", "removed"}),
				false},
			[library](CommandContext& context)
			{
				require(context.internal(), "only a scan can apply its result");
				context.leaveOutOfLog(); // a whole library's files
				Json result = finishScan(*library, context.parameters());
				context.emit(g_changed);
				return result;
			});

		engine.registerCommand(
			{"mediaLibrary.removeFolder", 1,
				"Takes a scanned folder out of the media library with its files and the attributes they were given. "
				"The files on the disk stay. Emits mediaLibrary.changed.",
				object({{"folder", path}}, {"folder"}), object(Json::object()), false},
			[library](CommandContext& context)
			{
				const std::string folder = folderPath(context.parameters().at("folder").get<std::string>());
				library->modify(g_folders,
					[&folder](const Json& before)
					{
						Json after = Json::array();
						std::copy_if(before.begin(), before.end(), std::back_inserter(after),
							[&folder](const Json& each) { return !same(each.get<std::string>(), folder); });
						require(after.size() < before.size(), folder + " isn't one of the library's folders");
						return after;
					});
				library->modify(g_files,
					[&folder](const Json& before)
					{
						const Inside inside(folder);
						Json after = Json::object();
						for (const auto& item : before.items())
							if (!inside(item.key()))
								after[item.key()] = item.value();
						return after;
					});
				context.emit(g_changed);
				return Json::object();
			});

		engine.registerCommand(
			{"mediaLibrary.deleteFiles", 1,
				"Deletes media files from the disk for good, as Delete in the results list does (reference manual p. "
				"779), and takes them out of the library with the attributes they were given. A file that the library "
				"doesn't know goes too, and one that isn't there any more counts as deleted. Only the regular files of "
				"the types that the library lists go: a folder stays, as does a file that the open project uses, which "
				"would lose the project its audio. Emits mediaLibrary.changed whenever a file was deleted. Returns "
				"deleted, the files that are gone, failed, those that couldn't be removed, and used, those among them "
				"that the open project uses; both keep what the library has of them.",
				object({{"files", {{"type", "array"}, {"items", path}, {"minItems", 1}}}}, {"files"}),
				object({{"deleted", listOf(text)}, {"failed", listOf(text)}, {"used", listOf(text)}},
					{"deleted", "failed", "used"}),
				false},
			[library, &project](CommandContext& context)
			{
				Json deleted = Json::array();
				Json failed = Json::array();
				Json used = Json::array();
				const Paths paths(library->files());
				// The files that the open project uses stay: the engine opens audio files so that they can be deleted
				// while they play, so removing one takes the project's audio away for good. media.emptyTrash keeps
				// them as well.
				std::set<files::FileIdentity> inUse;
				for (const std::string& path : project.usedFilePaths())
					if (const auto identity = files::fileIdentity(fs::u8path(path)))
						inUse.insert(*identity);
				for (const Json& given : context.parameters().at("files"))
				{
					const std::string file = given.get<std::string>();
					const fs::path path = fs::u8path(file);
					std::error_code error;
					if (!fs::exists(path, error))
					{
						if (error)
						{
							failed.push_back(file); // can't be looked at, e.g. in a folder without access
							continue;
						}
						deleted.push_back(file); // gone already, as another program deleted it
						continue;
					}
					const auto identity = files::fileIdentity(path);
					if (!identity)
					{
						failed.push_back(file); // a folder, or one that can't be opened to see what it is
						continue;
					}
					if (inUse.count(*identity) != 0)
					{
						failed.push_back(file);
						used.push_back(file);
						continue;
					}
					if (typeOf(path) == nullptr || !fs::is_regular_file(path, error))
					{
						failed.push_back(file); // not a media file of the types that the library lists
						continue;
					}
					if (!fs::remove(path, error))
					{
						failed.push_back(file);
						continue;
					}
					deleted.push_back(file);
				}
				std::set<std::string> gone;
				for (const Json& file : deleted)
				{
					const std::string name = file.get<std::string>();
					// The library's spelling of the path, which may differ in case (Windows).
					for (const std::string& spelled : {paths.find(name), name})
						if (library->files().contains(spelled))
							gone.insert(spelled);
				}
				if (!gone.empty())
				{
					library->modify(g_files,
						[&gone](const Json& before)
						{
							Json after = Json::object();
							for (const auto& item : before.items())
								if (gone.count(item.key()) == 0)
									after[item.key()] = item.value();
							return after;
						});
				}
				// A file that the library didn't know leaves the results of a folder that it doesn't scan too, as the
				// File Browser shows those files.
				if (!deleted.empty())
					context.emit(g_changed);
				return Json{{"deleted", std::move(deleted)}, {"failed", std::move(failed)}, {"used", std::move(used)}};
			});

		engine.registerCommand(
			{"mediaLibrary.addFavorite", 1,
				"Adds a favorite folder (Add Favorite, reference manual pp. 770-771), named name or else as the "
				"folder, "
				"and scans it as mediaLibrary.scan does, unknownTypes too. A folder that is a favorite already gets "
				"the name. Returns the favorite and the scan's job. Emits mediaLibrary.changed.",
				object({{"folder", path}, {"name", {{"type", "string"}, {"maxLength", 200}}},
						   {"unknownTypes", {{"type", "boolean"}}}},
					{"folder"}),
				object({{"favorite", favorite}, {"job", Jobs::schema()}}, {"favorite", "job"}), false},
			[library, &jobs, &engine](CommandContext& context)
			{
				const std::string folder = existingFolder(context.parameters().at("folder").get<std::string>());
				std::string name = context.parameters().value("name", std::string());
				if (name.empty())
				{
					const fs::path last = fs::u8path(folder).filename();
					name = last.empty() ? folder : last.u8string();
				}
				const Json added = {{"name", name}, {"folder", folder}};
				library->modify(g_favorites,
					[&](const Json& before)
					{
						Json after = before;
						const auto old = std::find_if(after.begin(), after.end(),
							[&folder](const Json& each) { return same(each.at("folder").get<std::string>(), folder); });
						if (old != after.end())
							*old = added;
						else
							after.push_back(added);
						return after;
					});
				library->addFolder(folder);
				context.emit(g_changed);
				const bool unknownTypes = context.parameters().value("unknownTypes", false);
				return Json{
					{"favorite", added}, {"job", Library::startScan(*library, jobs, engine, {folder}, unknownTypes)}};
			});

		engine.registerCommand(
			{"mediaLibrary.removeFavorite", 1,
				"Takes a folder out of the favorites. It stays among the library's folders with its files; "
				"mediaLibrary.removeFolder takes it out there. Emits mediaLibrary.changed.",
				object({{"folder", path}}, {"folder"}), object(Json::object()), false},
			[library](CommandContext& context)
			{
				const std::string folder = folderPath(context.parameters().at("folder").get<std::string>());
				library->modify(g_favorites,
					[&folder](const Json& before)
					{
						Json after = Json::array();
						std::copy_if(before.begin(), before.end(), std::back_inserter(after),
							[&folder](const Json& each)
							{ return !same(each.at("folder").get<std::string>(), folder); });
						require(after.size() < before.size(), folder + " isn't a favorite");
						return after;
					});
				context.emit(g_changed);
				return Json::object();
			});

		engine.registerCommand(
			{"mediaLibrary.browse", 1,
				"What a folder on the disk holds (File Browser, reference manual p. 764): its folders and its media "
				"files, at most limit (default 1000) of total, sorted by name, with what the library knows of them if "
				"they are inLibrary. text leaves only the folders whose names, and the files whose names or "
				"attributes, have it, as in mediaLibrary.search. scanned says of the folder and those in it whether "
				"the library scans them, within whether it does so because one around them is scanned, and "
				"containsScanned whether a folder that the library scans is this one or in it, which is the way to a "
				"scanned folder that isn't a favorite. Without folder, the folders to start from: the favorites, the "
				"user's own one and the drives, or the root folder. Hidden ones and those whose names aren't valid "
				"text are left out.",
				object({{"folder", path}, {"text", {{"type", "string"}, {"maxLength", 1000}}}, {"limit", limit}}),
				object({{"folder", {{"type", {"string", "null"}}}}, {"parent", {{"type", {"string", "null"}}}},
						   {"scanned", {{"type", "boolean"}}}, {"within", {{"type", "boolean"}}},
						   {"folders", listOf(folderSchema())}, {"files", listOf(mediaSchema())}, {"total", integer}},
					{"folder", "parent", "scanned", "within", "folders", "files", "total"}),
				true},
			[library](CommandContext& context) { return browse(*library, context.parameters()); });

		// A filter line of the logical filter (reference manual pp. 791-793): the attributes it looks at, or every
		// attribute of the file for Any Attribute, an operator and a value, and a to for inRange.
		const Json condition = object(
			{{"attributes", listOf(attributeName)}, {"operator", {{"type", "string"}, {"enum", operatorsSchema()}}},
				{"value", {{"type", {"string", "number", "null"}}}}, {"to", {{"type", {"string", "number", "null"}}}}},
			{"operator"});
		const Json filter = object({{"attribute", attributeName}, {"values", listOf({{"type", {"string", "number"}}})}},
			{"attribute", "values"});
		const Json countSchema =
			object({{"value", {{"type", {"string", "number"}}}}, {"count", integer}}, {"value", "count"});
		engine.registerCommand(
			{"mediaLibrary.search", 1,
				"The media library's files that fit, sorted by name, at most limit (default 1000) of total: in folder "
				"and its subfolders if given, of one of types if given (all of them by default), whose name or "
				"attributes have text (reference manual pp. 782-783) in any case: words, which must all be there, "
				"with and (+), or (,), not (-), parentheses, and quotation marks around several words or a word with "
				"a hyphen; which fit every line of logical, the logical filter (pp. 791-793); and which have, for "
				"each of filters, one of the values of the attribute, which is one that mediaLibrary.get lists. "
				"count names such attributes to count the values of (the Attribute Filter, pp. 793-794): counts has, "
				"for each, the values found and how many files have them, regardless of a filter by the same "
				"attribute. rating is the Rating Filter (p. 781): files with at least as many stars, and files without "
				"one fit none. length is in seconds. A filter line of logical names the attributes it looks at, or the "
				"file's name and attributes without any, and an operator: contains and omits a text or a number, in "
				"any case; matchesWords the words of it; equals the whole value, with the file's extension for its "
				"name; "
				"atLeast and atMost a number, and inRange one between value and to; isEmpty a value it has none of; "
				"and matches takes the text search's operators and quotation marks. A line with nothing typed in it "
				"yet doesn't count.",
				object({{"text", {{"type", "string"}, {"maxLength", 1000}}}, {"folder", path},
					{"types", listOf(mediaTypesSchema())}, {"filters", listOf(filter)},
					{"logical", {{"type", "array"}, {"items", condition}, {"maxItems", 7}}},
					{"count", listOf(attributeName)}, {"rating", ratingSchema}, {"limit", limit}}),
				object({{"files", listOf(mediaSchema())}, {"total", integer},
						   {"counts", {{"type", "object"}, {"additionalProperties", listOf(countSchema)}}}},
					{"files", "total", "counts"}),
				true},
			[library](CommandContext& context) { return search(*library, context.parameters()); });

		engine.registerCommand(
			{"mediaLibrary.setAttributes", 1,
				"Gives media files in the library attributes (reference manual pp. 796-798): category, subCategory, "
				"style, subStyle, character, key, author and comment as text, rating from 1 to 5 and tempo in BPM. "
				"Those left out stay; null or an empty text takes one away. user sets the values of the attributes "
				"the user defined (p. 800), by name and of their types. They are kept in the library, not in the "
				"files. Emits mediaLibrary.changed.",
				object({{"files", {{"type", "array"}, {"items", path}, {"minItems", 1}}},
						   {"attributes", attributesSchema(true)}, {"user", userValuesSchema(true)}},
					{"files"}),
				object(Json::object()), false},
			[library](CommandContext& context)
			{
				setAttributes(*library, context.parameters());
				context.emit(g_changed);
				return Json::object();
			});

		engine.registerCommand(
			{"mediaLibrary.addUserAttribute", 1,
				"Defines an attribute of the user's own (reference manual p. 800), which files get values of, which "
				"searches and attribute filters find them by, and which mediaLibrary.get lists with the library's "
				"own: a name that no attribute has yet, and whether its values are text, numbers or yes and no. Emits "
				"mediaLibrary.changed.",
				object({{"name", {{"type", "string"}, {"minLength", 1}, {"maxLength", 100}}},
						   {"type", attributeTypeSchema()}},
					{"name"}),
				object({{"attribute", object({{"name", text}, {"type", attributeTypeSchema()}}, {"name", "type"})}},
					{"attribute"}),
				false},
			[library](CommandContext& context)
			{
				const std::string name = trimmed(context.parameters().at("name").get<std::string>());
				require(!name.empty(), "a user attribute needs a name");
				// In characters, not in bytes: a name of another script is one of them per letter.
				size_t characters = 0;
				for (size_t at = 0; at < name.size(); ++characters)
				{
					const size_t length = text::utf8Length(name, at);
					at += length == 0 ? 1 : length;
				}
				require(characters <= g_maxNameLength, "a user attribute's name is at most 100 characters");
				// The dialog shows the names that differ as a list, one per line.
				require(name.find_first_of("\r\n") == std::string::npos, "a user attribute's name is one line");
				require(!knownAttribute(*library, name), "the library has an attribute called " + name);
				const Json added = {{"name", name}, {"type", context.parameters().value("type", std::string("text"))}};
				library->modify(g_userAttributes,
					[&added](const Json& before)
					{
						Json after = before;
						after.push_back(added);
						return after;
					});
				context.emit(g_changed);
				return Json{{"attribute", added}};
			});

		engine.registerCommand(
			{"mediaLibrary.removeUserAttribute", 1,
				"Takes an attribute of the user's own away, with the values the library's files have of it (reference "
				"manual p. 800). The files on the disk stay as they are. Emits mediaLibrary.changed.",
				object({{"name", text}}, {"name"}), object(Json::object()), false},
			[library](CommandContext& context)
			{
				const std::string name = context.parameters().at("name").get<std::string>();
				require(userAttributeType(*library, name).has_value(), "there is no user attribute " + name);
				library->modify(g_userAttributes,
					[&name](const Json& before)
					{
						Json after = Json::array();
						std::copy_if(before.begin(), before.end(), std::back_inserter(after),
							[&name](const Json& each) { return each.at("name") != name; });
						return after;
					});
				library->modify(g_files,
					[&name](const Json& before)
					{
						Json after = before;
						for (const auto& item : after.items())
							if (const auto attributes = item.value().find("attributes");
								attributes != item.value().end())
								attributes->erase(name);
						return after;
					});
				context.emit(g_changed);
				return Json::object();
			});
	}
}
