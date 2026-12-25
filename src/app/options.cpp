// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/options.h"

#include "engine/settings/profiles.h"
#include "platform/audio/device.h"
#include "platform/files.h"
#include "platform/log.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <system_error>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
// shellapi.h needs windows.h first.
#include <shellapi.h>
#endif

namespace gnubase::app
{
	namespace
	{
		double parseNumber(const std::string& option, const std::string& text)
		{
			char* end = nullptr;
			const double value = std::strtod(text.c_str(), &end);
			if (text.empty() || end != text.c_str() + text.size() || !std::isfinite(value))
				throw UsageError(option + " needs a number, not \"" + text + "\"");
			return value;
		}

		int64_t parseInteger(const std::string& option, const std::string& text)
		{
			char* end = nullptr;
			const long long value = std::strtoll(text.c_str(), &end, 10);
			if (text.empty() || end != text.c_str() + text.size())
				throw UsageError(option + " needs a whole number, not \"" + text + "\"");
			return value;
		}

		// The audio backends of this build, e.g. "wasapi, dummy".
		std::string backendNames()
		{
			std::string names;
			for (const std::unique_ptr<audio::Backend>& backend : audio::makeBackends())
				names.append(names.empty() ? "" : ", ").append(backend->name());
			return names;
		}
	}

	std::vector<std::string> commandLineArguments(int argc, char** argv)
	{
#ifdef _WIN32
		struct LocalFreer
		{
			void operator()(LPWSTR* arguments) const { LocalFree(static_cast<void*>(arguments)); }
		};
		int count = 0;
		const std::unique_ptr<LPWSTR, LocalFreer> wide(CommandLineToArgvW(GetCommandLineW(), &count));
		if (wide && count == argc)
		{
			std::vector<std::string> args;
			args.reserve(static_cast<size_t>(count));
			for (int i = 1; i < count; ++i)
				args.push_back(std::filesystem::path(wide.get()[i]).u8string());
			return args;
		}
#endif
		return {argv + std::min(argc, 1), argv + argc};
	}

	Options parseOptions(const std::vector<std::string>& args)
	{
		Options options;
		bool mcp = false;
		for (size_t i = 0; i < args.size(); ++i)
		{
			const std::string& arg = args[i];
			const auto value = [&args, &i, &arg]() -> const std::string&
			{
				if (i + 1 >= args.size())
					throw UsageError(arg + " needs a value");
				return args[++i];
			};
			const auto openProject = [&options](const std::string& file)
			{
				if (!options.project.empty())
					throw UsageError("GNUbase opens one project: " + options.project + " or " + file + ", not both");
				options.project = file;
			};
			if (arg == "--help" || arg == "-h")
			{
				options.help = true;
			}
			else if (arg == "--version")
			{
				options.version = true;
			}
			else if (arg == "--headless")
			{
				options.headless = true;
			}
			else if (arg == "--pseudo-localize")
			{
				options.pseudoLocalized = true;
			}
			else if (arg == "--mcp-stdio")
			{
				options.transport = Transport::Stdio;
				mcp = true;
			}
			else if (arg == "--mcp-http" || arg.rfind("--mcp-http=", 0) == 0)
			{
				options.transport = Transport::Http;
				options.port = 0;
				if (arg != "--mcp-http")
				{
					const int64_t port = parseInteger("--mcp-http", arg.substr(11));
					if (port < 1 || port > 65535)
					{
						throw UsageError("--mcp-http needs a port from 1 to 65535");
					}
					options.port = static_cast<int>(port);
				}
				mcp = true;
			}
			else if (arg == "--project")
			{
				openProject(value());
			}
			else if (arg == "--script")
			{
				options.script = value();
			}
			else if (arg == "--audio")
			{
				options.audio = value();
				const auto backends = audio::makeBackends();
				if (std::none_of(backends.begin(), backends.end(),
						[&options](const std::unique_ptr<audio::Backend>& backend)
						{ return backend->name() == options.audio; }))
					throw UsageError(
						"there is no audio backend " + options.audio + "; this build has " + backendNames());
			}
			else if (arg == "--sample-rate")
			{
				options.sampleRate = parseNumber(arg, value());
			}
			else if (arg == "--block-size")
			{
				options.blockSize = parseInteger(arg, value());
			}
			else if (arg == "--settings")
			{
				options.settings = value();
			}
			else if (arg == "--safe-mode")
			{
				options.safeMode = true;
			}
			else if (arg == "--no-third-party-plugins")
			{
				options.noThirdPartyPlugins = true;
			}
			else if (arg == "--factory-settings" || arg == "--delete-settings")
			{
				const SafeSettings mode = arg == "--factory-settings" ? SafeSettings::Disable : SafeSettings::Delete;
				if (options.settingsMode != SafeSettings::Use && options.settingsMode != mode)
					throw UsageError("--factory-settings and --delete-settings are one or the other");
				options.settingsMode = mode;
			}
			else if (!arg.empty() && arg.front() != '-')
			{
				openProject(arg); // as a file manager opens a project file
			}
			else
			{
				throw UsageError("unknown option " + arg);
			}
		}
		if (((mcp && options.transport == Transport::Stdio) || !options.script.empty()) && !options.headless &&
			!options.help && !options.version)
			throw UsageError("--mcp-stdio and --script need --headless");
		if (mcp && !options.script.empty())
			throw UsageError("--script runs a script and exits; it doesn't serve MCP");
		return options;
	}

	std::filesystem::path settingsDirectory(const Options& options)
	{
		if (!options.settings.empty())
			return std::filesystem::u8path(options.settings);
		return files::settingsDirectory();
	}

	std::filesystem::path safeSettingsDirectory(const Options& options)
	{
		std::filesystem::path folder = std::filesystem::u8path(options.settings);
		if (options.settingsMode != SafeSettings::Delete || folder.empty())
			return folder;
		for (const char* file : engine::settings::g_profileFiles)
		{
			std::error_code error;
			if (std::filesystem::remove(folder / file, error))
				logging::info("Safe start mode: deleted {}", (folder / file).u8string());
		}
		try
		{
			engine::settings::cancelProfileSwitch(folder);
		}
		catch (const std::system_error& error)
		{
			logging::error("Safe start mode: the profile switch stays: {}", error.what());
		}
		return folder;
	}

	bool safeModeKeysHeld()
	{
#ifdef _WIN32
		const auto held = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
		return held(VK_CONTROL) && held(VK_SHIFT) && held(VK_MENU);
#else
		return false;
#endif
	}

	std::string usage()
	{
		return R"(Usage: gnubase [options] [FILE]

Opens GNUbase's main window, with the project FILE if given, or with --headless runs without UI.

  --headless            run without UI: the engine and its MCP server
  --pseudo-localize     show string-table messages in the UI with accents and extra length for localization checks
  --mcp-stdio           MCP over stdin and stdout (the default with --headless)
  --mcp-http[=PORT]     MCP over HTTP on 127.0.0.1, on PORT or a free port; prints the URL and the access token.
                        Headless it serves until Ctrl+C; with the UI, until GNUbase quits, with the UI tools too
  --project FILE        load a DAWproject file, as FILE alone does, also one whose name starts with -
  --script FILE         run a Lua script, then exit (trusted: all standard libraries but os.exit)
  --audio BACKEND       the audio backend's default device: )" +
			backendNames() + R"(. With the UI, by default the device
                        chosen last in Studio Setup, else )" +
			audio::defaultBackend() + R"('s default device, and the dummy device, which has no
                        hardware, if that can't be opened; the device starts with the app. Headless, by default the
                        dummy device, which stays stopped until audio.start, so audio.render can render offline
  --sample-rate HZ      the audio device's sample rate (default: the project's, if the device supports it)
  --block-size FRAMES   frames per audio block (default: the driver's choice; the dummy device's is 256)
  --settings DIR        keep the user settings in DIR, e.g. for a portable install; by default the folder in
                        GNUBASE_SETTINGS_DIR or the user's settings folder
  --safe-mode           ask for the safe start options below before the main window opens (holding Ctrl+Shift+Alt
                        while GNUbase starts does too, on Windows)
  --no-third-party-plugins  deactivate the plugins that run in plugin host processes, for this run
  --factory-settings    start with the factory settings, kept in memory: the user settings stay as they are
  --delete-settings     delete the user settings (and the quantize presets), then start with the factory settings
  --version             print the version
  -h, --help            print this help

Exit codes: 0 done, 1 unexpected error, 2 invalid command line, 3 audio device or project could not be set up,
4 the script failed.
)";
	}
}
