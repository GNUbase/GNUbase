// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/trackpictures.h"

#include "engine/engine.h"
#include "engine/media/backup.h"
#include "platform/files.h"
#include "platform/process.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		using Bytes = std::vector<uint8_t>;
		namespace fs = std::filesystem;

		inline constexpr uintmax_t g_maxPictureBytes = uintmax_t{8} * 1024 * 1024;
		inline constexpr int g_maxPictureSide = 8192;
		constexpr std::string_view g_pictureFolder = "Track Pictures";

		bool startsWith(const Bytes& bytes, size_t from, std::initializer_list<uint8_t> signature)
		{
			if (bytes.size() < from + signature.size())
				return false;
			return std::equal(signature.begin(), signature.end(), bytes.begin() + static_cast<ptrdiff_t>(from));
		}

		uint32_t number(const Bytes& bytes, size_t from, size_t size, bool bigEndian)
		{
			uint32_t value = 0;
			for (size_t i = 0; i < size; ++i)
				value = bigEndian ? (value << 8) | bytes[from + i]
								  : value | (static_cast<uint32_t>(bytes[from + i]) << (8 * i));
			return value;
		}

		std::optional<std::string> pngFormat(const Bytes& bytes)
		{
			if (!startsWith(bytes, 0, {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A}))
				return std::nullopt;
			size_t from = 8;
			bool header = false;
			bool data = false;
			for (;;)
			{
				if (bytes.size() < from + 12)
					return std::nullopt;
				const size_t length = number(bytes, from, 4, true);
				if (bytes.size() < from + 12 + length)
					return std::nullopt;
				const std::string type(reinterpret_cast<const char*>(bytes.data()) + from + 4, 4);
				const size_t body = from + 8;
				if (!header)
				{
					if (type != "IHDR" || length != 13)
						return std::nullopt;
					const uint32_t width = number(bytes, body, 4, true);
					const uint32_t height = number(bytes, body + 4, 4, true);
					if (width < 1 || height < 1 || width > static_cast<uint32_t>(g_maxPictureSide) ||
						height > static_cast<uint32_t>(g_maxPictureSide))
						return std::nullopt;
					header = true;
				}
				else if (type == "IDAT")
				{
					data = true;
				}
				else if (type == "IEND")
				{
					break;
				}
				from = body + length + 4;
			}
			if (!header || !data)
				return std::nullopt;
			return std::string("png");
		}

		std::optional<std::string> bmpFormat(const Bytes& bytes)
		{
			if (!startsWith(bytes, 0, {0x42, 0x4D}) || bytes.size() < 26)
				return std::nullopt;
			const size_t offset = number(bytes, 10, 4, false);
			const size_t header = number(bytes, 14, 4, false);
			if (header != 40 && header != 52 && header != 56 && header != 108 && header != 124)
				return std::nullopt;
			const uint32_t width = number(bytes, 18, 4, false);
			const uint32_t stored = number(bytes, 22, 4, false);
			const int64_t height = (stored & 0x80000000U) != 0 ? static_cast<int64_t>(0x100000000ULL - stored)
															   : static_cast<int64_t>(stored);
			if (header >= 40)
			{
				const size_t compression = number(bytes, 30, 4, false);
				if (compression != 0 && compression != 3)
					return std::nullopt;
			}
			if (offset == 0 || offset >= bytes.size() || width < 1 || width > static_cast<uint32_t>(g_maxPictureSide) ||
				height < 1 || height > g_maxPictureSide)
				return std::nullopt;
			return std::string("bmp");
		}

		std::optional<std::string> jpegFormat(const Bytes& bytes)
		{
			if (bytes.size() < 4 || bytes[0] != 0xFF || bytes[1] != 0xD8)
				return std::nullopt;
			for (size_t i = 2; i + 1 < bytes.size(); ++i)
				if (bytes[i] == 0xFF && bytes[i + 1] == 0xD9)
					return std::string("jpg");
			return std::nullopt;
		}

		std::optional<std::string> svgFormat(const Bytes& bytes)
		{
			const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
			if (text.find('\0') != std::string_view::npos)
				return std::nullopt;
			size_t at = 0;
			if (text.substr(0, 3) == "\xEF\xBB\xBF")
				at = 3;
			while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at])) != 0)
				++at;
			if (text.compare(at, 2, "<?") == 0)
				if (const size_t close = text.find("?>", at); close != std::string_view::npos)
					at = close + 2;
			const size_t limit = std::min(text.size(), at + size_t{4096});
			std::string head(text.substr(at, limit - at));
			std::transform(head.begin(), head.end(), head.begin(),
				[](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
			if (head.find("<svg") == std::string::npos)
				return std::nullopt;
			return std::string("svg");
		}

		std::optional<std::string> pictureFormat(const Bytes& bytes)
		{
			if (bytes.empty() || bytes.size() > g_maxPictureBytes)
				return std::nullopt;
			if (std::optional<std::string> format = pngFormat(bytes); format.has_value())
				return format;
			if (std::optional<std::string> format = bmpFormat(bytes); format.has_value())
				return format;
			if (std::optional<std::string> format = jpegFormat(bytes); format.has_value())
				return format;
			return svgFormat(bytes);
		}

		bool pictureExtension(std::string_view extension)
		{
			std::string lower(extension);
			std::transform(lower.begin(), lower.end(), lower.begin(),
				[](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
			return lower == ".png" || lower == ".jpg" || lower == ".jpeg" || lower == ".bmp" || lower == ".svg";
		}

		// The factory pictures that ship with Kuhbeat, beside the other resources.
		fs::path factoryDirectory()
		{
			const fs::path relative = fs::path("track-pictures");
			const fs::path shipped = fs::u8path(GNUBASE_SOURCE_RESOURCES_DIR);
			const fs::path executable = platform::currentExecutablePath();
			std::error_code error;
			for (const fs::path& candidate :
				{executable.empty() ? fs::path() : executable.parent_path() / "resources" / relative,
					shipped / relative})
				if (!candidate.empty() && fs::is_directory(candidate, error))
					return candidate;
			return shipped / relative;
		}

		Json libraryEntry(const fs::path& file)
		{
			std::error_code error;
			const fs::path absolute = fs::absolute(file, error);
			const fs::path stored = error ? file : absolute;
			return {{"name", file.stem().u8string()}, {"file", stored.lexically_normal().u8string()}};
		}

		std::vector<Json> listPictures(const fs::path& folder)
		{
			std::vector<Json> found;
			std::error_code error;
			for (fs::directory_iterator each(folder, error), end; !error && each != end; each.increment(error))
			{
				if (!each->is_regular_file(error) || !pictureExtension(each->path().extension().u8string()))
					continue;
				found.push_back(libraryEntry(each->path()));
			}
			std::sort(found.begin(), found.end(),
				[](const Json& first, const Json& second)
				{
					const std::string a = first.at("name").get<std::string>();
					const std::string b = second.at("name").get<std::string>();
					if (a != b)
						return a < b;
					return first.at("file").get<std::string>() < second.at("file").get<std::string>();
				});
			return found;
		}

		Json picturesJson(const Engine& engine)
		{
			Json factory = Json::array();
			for (const Json& entry : listPictures(factoryDirectory()))
				factory.push_back(entry);
			Json user = Json::array();
			std::string folder;
			if (!engine.settingsDirectory().empty())
			{
				const fs::path directory = trackPicturesDirectory(engine.settingsDirectory());
				folder = directory.generic_u8string();
				for (const Json& entry : listPictures(directory))
					user.push_back(entry);
			}
			return {{"folder", folder}, {"factory", std::move(factory)}, {"user", std::move(user)}};
		}

		Bytes readBytes(const fs::path& file, bool& ok)
		{
			std::ifstream in(file, std::ios::binary);
			ok = static_cast<bool>(in);
			if (!ok)
				return {};
			return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
		}

		std::string freePictureName(const fs::path& folder, const std::string& stem, const std::string& extension,
			const Bytes& bytes, std::set<std::string>& taken)
		{
			const fs::path wanted =
				fs::u8path(safeFileName(stem.empty() ? std::string("Picture") : stem) + "." + extension);
			std::error_code error;
			const fs::path existing = folder / wanted;
			if (fs::is_regular_file(existing, error))
			{
				bool ok = false;
				if (const Bytes same = readBytes(existing, ok); ok && same == bytes)
					return existing.filename().u8string();
			}
			return createFreeFile(folder, wanted, taken).filename().u8string();
		}

		const Json pictureEntrySchema()
		{
			return {{"type", "object"},
				{"properties", {{"name", {{"type", "string"}}}, {"file", {{"type", "string"}}}}},
				{"required", {"name", "file"}}};
		}
	}

	fs::path trackPicturesDirectory(const fs::path& settingsDirectory)
	{
		return settingsDirectory / fs::u8path(std::string(g_pictureFolder));
	}

	void registerTrackPictureCommands(Engine& engine)
	{
		const Json librarySchema = {{"type", "object"},
			{"properties",
				{{"folder", {{"type", "string"}}}, {"factory", {{"type", "array"}, {"items", pictureEntrySchema()}}},
					{"user", {{"type", "array"}, {"items", pictureEntrySchema()}}}}},
			{"required", {"folder", "factory", "user"}}};
		engine.registerCommand(
			{"track.pictures", 1,
				"The track pictures that the Track Pictures Browser offers (reference manual pp. 194-196): folder, the "
				"user library, and the pictures in it (user), each with name, the file's own name without extension, "
				"and file, its path; and factory, the pictures that ship with Kuhbeat. Sorted by name.",
				CommandInfo{}.parameters, librarySchema, true},
			[&engine](CommandContext&) { return picturesJson(engine); });
		engine.registerCommand(
			{"track.importPicture", 1,
				"Imports pictures into the user track picture library (Track Pictures Browser's Import, reference "
				"manual pp. 195-196): copies each PNG, JPEG, BMP or SVG file in paths into the folder Track Pictures "
				"beside the user settings, under its own file name or a free one, and returns the pictures imported "
				"with name and file. A file that isn't such a picture, is larger than 8 MiB or can't be read is "
				"refused, and then nothing is copied; the same picture already in the folder under that name is kept "
				"once. Announces track.picturesChanged with the library.",
				{{"type", "object"},
					{"properties", {{"paths", {{"type", "array"}, {"items", {{"type", "string"}}}, {"minItems", 1}}}}},
					{"required", {"paths"}}, {"additionalProperties", false}},
				{{"type", "object"},
					{"properties", {{"pictures", {{"type", "array"}, {"items", pictureEntrySchema()}}}}},
					{"required", {"pictures"}}},
				false},
			[&engine](CommandContext& context)
			{
				if (engine.settingsDirectory().empty())
					throw CommandError("there is no settings folder to keep track pictures in");
				const Json& paths = context.parameters().at("paths");
				struct Validated
				{
					Bytes bytes;
					std::string stem;
					std::string extension;
				};
				std::vector<Validated> validated;
				for (const Json& pathValue : paths)
				{
					const std::string path = pathValue.get<std::string>();
					const fs::path file = fs::u8path(path);
					bool ok = false;
					Bytes bytes = readBytes(file, ok);
					if (!ok)
						throw CommandError("can't read " + path);
					if (bytes.size() > g_maxPictureBytes)
						throw CommandError(path + " is larger than a track picture may be, 8 MiB");
					const std::optional<std::string> format = pictureFormat(bytes);
					if (!format.has_value())
						throw CommandError(path + " isn't a PNG, JPEG, BMP or SVG picture that Kuhbeat reads");
					validated.push_back({std::move(bytes), file.stem().u8string(), *format});
				}
				const fs::path folder = trackPicturesDirectory(engine.settingsDirectory());
				std::error_code error;
				fs::create_directories(folder, error);
				if (error)
					throw CommandError("can't make the folder of the track pictures: " + error.message());
				std::set<std::string> taken = takenNames(folder);
				Json pictures = Json::array();
				for (const Validated& picture : validated)
				{
					const std::string name =
						freePictureName(folder, picture.stem, picture.extension, picture.bytes, taken);
					const fs::path file = folder / fs::u8path(name);
					if (!fs::is_regular_file(file, error) || fs::file_size(file, error) == 0)
					{
						std::ofstream out(file, std::ios::binary | std::ios::trunc);
						out.write(reinterpret_cast<const char*>(picture.bytes.data()),
							static_cast<std::streamsize>(picture.bytes.size()));
						out.close();
						if (!out)
						{
							fs::remove(file, error);
							throw CommandError("can't write " + file.u8string());
						}
					}
					pictures.push_back(libraryEntry(file));
				}
				context.emit("track.picturesChanged", picturesJson(engine));
				return Json{{"pictures", std::move(pictures)}};
			});
		engine.registerCommand(
			{"track.removePicture", 1,
				"Removes a picture from the user track picture library (Track Pictures Browser's Remove Selected "
				"Pictures from User Library, reference manual p. 196): deletes the file given by file, which must be "
				"one that track.pictures lists in user. The factory pictures and files outside the user library are "
				"refused. Announces track.picturesChanged with the library.",
				{{"type", "object"}, {"properties", {{"file", {{"type", "string"}}}}}, {"required", {"file"}},
					{"additionalProperties", false}},
				Json::object(), false},
			[&engine](CommandContext& context)
			{
				if (engine.settingsDirectory().empty())
					throw CommandError("there is no settings folder to keep track pictures in");
				const fs::path folder =
					fs::absolute(trackPicturesDirectory(engine.settingsDirectory())).lexically_normal();
				std::error_code error;
				const fs::path target =
					fs::absolute(fs::u8path(context.parameters().at("file").get<std::string>()), error)
						.lexically_normal();
				if (error || fileKey(target.parent_path()) != fileKey(folder))
					throw CommandError(
						context.parameters().at("file").get<std::string>() + " isn't in the track picture library");
				if (!fs::is_regular_file(target, error))
					throw CommandError("there is no track picture " + target.filename().u8string());
				fs::remove(target, error);
				if (error)
					throw CommandError("can't remove the track picture: " + error.message());
				context.emit("track.picturesChanged", picturesJson(engine));
				return Json::object();
			});
	}
}
