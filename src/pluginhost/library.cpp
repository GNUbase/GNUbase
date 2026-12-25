// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/library.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <stdexcept>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

namespace gnubase::pluginhost
{
	namespace
	{
#ifdef __APPLE__
		// The name of a bundle's executable in its Info.plist, empty if that has none.
		std::string executableName(const std::filesystem::path& bundle)
		{
			const std::string& path = bundle.native();
			const CFURLRef url = CFURLCreateFromFileSystemRepresentation(
				nullptr, reinterpret_cast<const UInt8*>(path.data()), static_cast<CFIndex>(path.size()), true);
			if (url == nullptr)
				return {};
			const CFDictionaryRef info = CFBundleCopyInfoDictionaryInDirectory(url);
			CFRelease(url);
			if (info == nullptr)
				return {};
			std::array<char, 1024> name{};
			const void* value = CFDictionaryGetValue(info, kCFBundleExecutableKey);
			if (value == nullptr || CFGetTypeID(value) != CFStringGetTypeID() ||
				!CFStringGetFileSystemRepresentation(
					static_cast<CFStringRef>(value), name.data(), static_cast<CFIndex>(name.size())))
				name[0] = 0;
			CFRelease(info);
			return name.data();
		}
#endif

		std::filesystem::path binaryOf(const std::string& path)
		{
			std::filesystem::path file = std::filesystem::u8path(path);
#ifdef __APPLE__
			std::error_code error;
			if (std::filesystem::is_directory(file, error))
			{
				const std::string name = executableName(file);
				return file / "Contents" / "MacOS" / (name.empty() ? file.stem() : std::filesystem::path(name));
			}
#endif
			return file;
		}
	}

	std::shared_ptr<void> loadLibrary(const std::string& path, std::string_view format)
	{
		const std::filesystem::path binary = binaryOf(path);
		const std::string failure = "cannot load the " + std::string(format) + " plugin " + path + ": ";
#ifdef _WIN32
		// The altered search finds the libraries a plugin brings along in its folder. It needs an absolute path.
		HMODULE handle = LoadLibraryExW(
			std::filesystem::absolute(binary).make_preferred().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (handle == nullptr)
			throw std::runtime_error(failure + "error " + std::to_string(GetLastError()));
		return {handle, [](void* h) { FreeLibrary(static_cast<HMODULE>(h)); }};
#else
		void* handle = dlopen(binary.c_str(), RTLD_NOW | RTLD_LOCAL);
		if (handle == nullptr)
		{
			const char* error = dlerror();
			throw std::runtime_error(failure + (error != nullptr ? error : "unknown error"));
		}
		return {handle, [](void* h) { dlclose(h); }};
#endif
	}

	void* librarySymbol(void* library, const char* name) noexcept
	{
#ifdef _WIN32
		return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library), name));
#else
		return dlsym(library, name);
#endif
	}

	bool hasExtension(std::string_view path, std::string_view extension) noexcept
	{
		return path.size() >= extension.size() &&
			std::equal(extension.rbegin(), extension.rend(), path.rbegin(), [](char a, char b)
				{ return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
	}
}
