// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>
#include <string>
#include <string_view>

// Loading the shared library of a plugin file, for the formats whose plugins are one: CLAP and FST.
namespace gnubase::pluginhost
{
	// [main] Loads the plugin file: the shared library itself, or on macOS the executable that the bundle's Info.plist
	// names, else the one named as the bundle. The library is unloaded when the last copy of the pointer goes. Throws
	// std::runtime_error, with the format's name in the message, if it can't be loaded.
	std::shared_ptr<void> loadLibrary(const std::string& path, std::string_view format);

	// The address of an exported symbol, or nullptr.
	void* librarySymbol(void* library, const char* name) noexcept;

	// Whether a path ends with the file name extension, ASCII letters in any case.
	bool hasExtension(std::string_view path, std::string_view extension) noexcept;
}
