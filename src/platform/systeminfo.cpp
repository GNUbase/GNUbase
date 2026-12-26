// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/systeminfo.h"

#include <string>
#include <thread>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <array>
#else
#include <sys/utsname.h>
#endif

namespace gnubase
{
	namespace
	{
		constexpr const char* architecture()
		{
#if defined(_M_ARM64) || defined(__aarch64__)
			return "arm64";
#else
			return "x64";
#endif
		}

		std::string operatingSystem()
		{
#ifdef _WIN32
			// GetVersionEx only tells programs with a manifest the truth; the registry always does.
			constexpr const wchar_t* key = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
			DWORD major = 0;
			DWORD minor = 0;
			std::array<wchar_t, 32> build{};
			DWORD size = sizeof(major);
			RegGetValueW(
				HKEY_LOCAL_MACHINE, key, L"CurrentMajorVersionNumber", RRF_RT_REG_DWORD, nullptr, &major, &size);
			size = sizeof(minor);
			RegGetValueW(
				HKEY_LOCAL_MACHINE, key, L"CurrentMinorVersionNumber", RRF_RT_REG_DWORD, nullptr, &minor, &size);
			size = sizeof(build);
			RegGetValueW(HKEY_LOCAL_MACHINE, key, L"CurrentBuildNumber", RRF_RT_REG_SZ, nullptr, build.data(), &size);
			std::string text = "Windows " + std::to_string(major) + "." + std::to_string(minor) + ".";
			for (const wchar_t digit : build)
				if (digit != L'\0')
					text += static_cast<char>(digit);
			return text;
#else
			utsname name{};
			if (uname(&name) != 0)
				return "unknown system";
			return std::string(static_cast<const char*>(name.sysname)) + " " + static_cast<const char*>(name.release);
#endif
		}
	}

	std::string describeSystem()
	{
		return operatingSystem() + ", " + architecture() + ", " + std::to_string(std::thread::hardware_concurrency()) +
			" logical processors";
	}
}
