// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/devicebitmaps.h"

#include "platform/files.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

namespace gnubase::engine::midi
{
	namespace
	{
		using Bytes = std::vector<uint8_t>;

		// Whether bytes[from] on start like signature.
		bool startsWith(const Bytes& bytes, size_t from, std::initializer_list<uint8_t> signature)
		{
			if (bytes.size() < from + signature.size())
				return false;
			return std::equal(signature.begin(), signature.end(), bytes.begin() + static_cast<ptrdiff_t>(from));
		}

		// A whole number of size bytes at from, most significant byte first (bigEndian) or last.
		uint32_t number(const Bytes& bytes, size_t from, size_t size, bool bigEndian)
		{
			uint32_t value = 0;
			for (size_t i = 0; i < size; ++i)
				value = bigEndian ? (value << 8) | bytes[from + i]
								  : value | (static_cast<uint32_t>(bytes[from + i]) << (8 * i));
			return value;
		}

		// A PNG's chunks, from its signature to IEND: IHDR first, then at least one IDAT, every chunk within the
		// bytes, so that a picture that a download cut off isn't taken.
		std::optional<Picture> readPng(const Bytes& bytes)
		{
			if (!startsWith(bytes, 0, {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A}))
				return std::nullopt;
			Picture picture{"png", 0, 0};
			size_t from = 8;
			bool header = false;
			bool data = false;
			for (;;)
			{
				if (bytes.size() < from + 12)
					return std::nullopt; // no room for a chunk's length, type and checksum
				const size_t length = number(bytes, from, 4, true);
				if (bytes.size() < from + 12 + length)
					return std::nullopt; // the chunk runs past the end
				const std::string type(reinterpret_cast<const char*>(bytes.data()) + from + 4, 4);
				const size_t body = from + 8;
				if (!header)
				{
					if (type != "IHDR" || length != 13)
						return std::nullopt;
					picture.width = static_cast<int>(number(bytes, body, 4, true));
					picture.height = static_cast<int>(number(bytes, body, 4, true));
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
			if (!header || !data || picture.width < 1 || picture.height < 1 || picture.width > g_maxBitmapSide ||
				picture.height > g_maxBitmapSide)
				return std::nullopt;
			return picture;
		}

		// A BMP: its file header and its information header, the pixel data inside the file, and a compression that
		// the UI's decoder reads (none, or bit fields). Windows writes a negative height for a picture that is
		// stored bottom up from the top.
		std::optional<Picture> readBmp(const Bytes& bytes)
		{
			if (!startsWith(bytes, 0, {0x42, 0x4D}) || bytes.size() < 26)
				return std::nullopt;
			const size_t offset = number(bytes, 10, 4, false);
			const size_t header = number(bytes, 14, 4, false);
			// A 12 byte header, of Windows 2, has 16 bit sides at 18 and 20, which this code reads as one 32 bit
			// number: refuse it.
			if (header != 40 && header != 52 && header != 56 && header != 108 && header != 124)
				return std::nullopt;
			const uint32_t width = number(bytes, 18, 4, false);
			const uint32_t stored = number(bytes, 22, 4, false);
			// A height of 0x80000000 is -2147483648 top down, whose magnitude no int holds: the magnitude is taken in
			// 64 bits, and a setup file can bring such a height.
			const int64_t height = (stored & 0x80000000U) != 0 ? static_cast<int64_t>(0x100000000ULL - stored)
															   : static_cast<int64_t>(stored);
			if (header >= 40)
			{
				const size_t compression = number(bytes, 30, 4, false);
				if (compression != 0 && compression != 3)
					return std::nullopt;
			}
			if (offset == 0 || offset >= bytes.size() || width < 1 || width > g_maxBitmapSide || height < 1 ||
				height > g_maxBitmapSide)
				return std::nullopt;
			return Picture{"bmp", static_cast<int>(width), static_cast<int>(height)};
		}

		// FNV-1a, 64 bits, as peaks and the project's own stamps use it.
		uint64_t fnv1a(const Bytes& bytes)
		{
			uint64_t hash = 14695981039346656037ULL;
			for (const uint8_t byte : bytes)
			{
				hash ^= byte;
				hash *= 1099511628211ULL;
			}
			return hash;
		}
	}

	std::filesystem::path bitmapsDirectory(const std::filesystem::path& settingsDirectory)
	{
		return settingsDirectory / "MIDI Device Bitmaps";
	}

	std::optional<Picture> readPicture(const Bytes& bytes)
	{
		if (bytes.size() > g_maxBitmapBytes)
			return std::nullopt;
		if (std::optional<Picture> png = readPng(bytes); png.has_value())
			return png;
		return readBmp(bytes);
	}

	bool isBitmapFileName(std::string_view name)
	{
		if (name.empty() || name.size() > 255)
			return false;
		if (name == "." || name == "..")
			return false;
		return std::none_of(name.begin(), name.end(), [](char c)
			{ return c == '/' || c == '\\' || c == ':' || static_cast<unsigned char>(c) < 0x20 || c == 0x7F; });
	}

	std::string pictureFileName(const Bytes& bytes, const Picture& picture)
	{
		static const char* digits = "0123456789abcdef";
		const uint64_t hash = fnv1a(bytes);
		std::string name;
		name.reserve(16 + 4);
		for (int shift = 60; shift >= 0; shift -= 4)
			name.push_back(digits[(hash >> shift) & 0xF]);
		name.push_back('.');
		name.append(picture.format);
		return name;
	}

	bool isPictureFileName(std::string_view name)
	{
		if (name.size() != 16 + 4)
			return false;
		const auto hex = [](char digit) { return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f'); };
		return std::all_of(name.begin(), name.begin() + 16, hex) &&
			(name.substr(16) == ".png" || name.substr(16) == ".bmp");
	}

	std::optional<Bytes> readBitmap(const std::filesystem::path& folder, std::string_view name)
	{
		if (!isBitmapFileName(name))
			return std::nullopt;
		const std::filesystem::path file = folder / std::filesystem::u8path(std::string(name));
		std::ifstream in(file, std::ios::binary);
		if (!in)
			return std::nullopt;
		Bytes bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
		if (bytes.empty() || bytes.size() > g_maxBitmapBytes)
			return std::nullopt;
		return bytes;
	}

	void storeBitmap(const std::filesystem::path& folder, std::string_view name, const Bytes& bytes)
	{
		const std::filesystem::path file = folder / std::filesystem::u8path(std::string(name));
		std::error_code error;
		if (std::filesystem::exists(file, error))
			return; // the same picture is in the folder already, from its name
		std::filesystem::create_directories(folder, error);
		if (error)
			throw std::system_error(error, "cannot make the folder of the device panels' pictures");
		// A temporary file next to it, so that a full disk or a process that dies leaves nothing half written under
		// the picture's name.
		gnubase::files::writeAtomically(file, std::string(bytes.begin(), bytes.end()));
	}
}
