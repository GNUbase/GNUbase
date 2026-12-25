// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// Which plugin host a plugin file needs: its library may be for another processor architecture than GNUbase's, as
// 32-bit plugins and the x64 plugins of Windows ARM64 and Apple Silicon are (docs/features/plugin-bridges.md).
namespace gnubase::engine::plugins
{
	// The architectures of a plugin file's libraries, sorted: "x86", "x64" or "arm64". Read from the headers of a
	// Windows, Linux or macOS library, or of all of them in a bundle folder; on macOS only of the bundle's own library
	// for macOS, if it has one. Empty for a file that is none of these or can't be read.
	std::vector<std::string> pluginArchitectures(const std::filesystem::path& plugin);

	// The architecture whose bridge, a plugin host for that architecture, runs the plugin file. Empty if GNUbase's own
	// plugin host does: the file has a library for it, or none that a bridge on this system could run, so that the host
	// says what is wrong with the file.
	std::string bridgeFor(const std::filesystem::path& plugin);

	// The plugin host program for a bridge ("x86", "x64"; empty: none): the one next to `executable`, GNUbase's own
	// plugin host, with the architecture in its name. Throws plugin::remote::LaunchError if it isn't installed.
	std::filesystem::path hostExecutable(const std::filesystem::path& executable, std::string_view bridge);
}
