// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/plugins/pluginbinary.h"

#include "plugin/remote/hostconnection.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <set>
#include <system_error>

namespace gnubase::engine::plugins
{
	namespace
	{
		// The architecture of GNUbase and its own plugin host, and those whose programs this system runs as well, the
		// one to prefer first.
#ifdef _M_ARM64
		constexpr std::string_view g_native = "arm64";
		constexpr std::array<std::string_view, 2> g_bridges{"x64", "x86"};
#elif defined(_M_X64) || (defined(__linux__) && defined(__x86_64__))
		constexpr std::string_view g_native = "x64";
		constexpr std::array<std::string_view, 1> g_bridges{"x86"};
#else
		constexpr std::string_view g_native;
		constexpr std::array<std::string_view, 0> g_bridges{};
#endif

		uint32_t littleEndian(const unsigned char* bytes, size_t count)
		{
			uint32_t value = 0;
			for (size_t i = 0; i < count; ++i)
				value |= static_cast<uint32_t>(bytes[i]) << (8 * i);
			return value;
		}

		// A library's architecture from its header, or empty.
		std::string_view architectureOf(const std::filesystem::path& library)
		{
			std::ifstream file(library, std::ios::binary);
			const auto read = [&file](uint32_t offset, auto& bytes)
			{
				file.seekg(offset);
				file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
				return file.good();
			};
			std::array<unsigned char, 64> header{};
			if (!read(0, header))
				return {};
			uint32_t machine = 0;
			if (header[0] == 'M' && header[1] == 'Z')
			{
				// The DOS header's last field says where the PE signature and the machine are.
				std::array<unsigned char, 6> pe{};
				if (!read(littleEndian(&header[60], 4), pe) || littleEndian(pe.data(), 4) != 0x00004550)
					return {};
				machine = littleEndian(&pe[4], 2);
			}
			else if (header[0] == 0x7F && header[1] == 'E' && header[2] == 'L' && header[3] == 'F')
			{
				machine = littleEndian(&header[18], 2);
			}
			switch (machine)
			{
			case 0x014C: // Windows
			case 3:      // Linux
				return "x86";
			case 0x8664: // also ARM64EC libraries, which emulated x64 programs load
			case 62:
				return "x64";
			case 0xAA64:
			case 183:
				return "arm64";
			default:
				return {};
			}
		}

		// Adds the architectures of the files right in a folder.
		void addFolder(const std::filesystem::path& folder, std::set<std::string>& architectures)
		{
			std::error_code error;
			for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
			{
				std::error_code typeError;
				if (it->is_regular_file(typeError))
					architectures.emplace(architectureOf(it->path()));
			}
		}
	}

	std::vector<std::string> pluginArchitectures(const std::filesystem::path& plugin)
	{
		std::set<std::string> architectures;
		std::error_code error;
		if (std::filesystem::is_directory(plugin, error))
		{
			// An LV2 bundle has its libraries in the folder itself, a VST3 bundle in Contents/<architecture>-<system>.
			addFolder(plugin, architectures);
			for (std::filesystem::directory_iterator it(plugin / "Contents", error), end; !error && it != end;
				it.increment(error))
			{
				std::error_code typeError;
				if (it->is_directory(typeError) && it->path().filename() != "Resources")
					addFolder(it->path(), architectures);
			}
		}
		else
		{
			architectures.emplace(architectureOf(plugin));
		}
		architectures.erase(std::string());
		return {architectures.begin(), architectures.end()};
	}

	std::string bridgeFor(const std::filesystem::path& plugin)
	{
		if (plugin.empty() || g_bridges.empty())
			return {};
		const std::vector<std::string> architectures = pluginArchitectures(plugin);
		const auto has = [&architectures](std::string_view architecture)
		{ return std::find(architectures.begin(), architectures.end(), architecture) != architectures.end(); };
		if (has(g_native))
			return {};
		for (const std::string_view bridge : g_bridges)
			if (has(bridge))
				return std::string(bridge);
		return {};
	}

	std::filesystem::path hostExecutable(const std::filesystem::path& executable, std::string_view bridge)
	{
		if (bridge.empty())
			return executable;
		std::filesystem::path program = executable.parent_path() / executable.stem();
		program += "-";
		program += bridge;
		program += executable.extension();
		std::error_code error;
		if (!std::filesystem::is_regular_file(program, error))
			throw plugin::remote::LaunchError("The plugin is for " + std::string(bridge) +
				" processors and needs the plugin host " + program.filename().u8string() + ", which is not installed");
		return program;
	}
}
