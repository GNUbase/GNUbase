// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace gnubase::app
{
	// How MCP clients connect to headless GNUbase.
	enum class Transport : uint8_t
	{
		Stdio,
		Http,
	};

	// What the safe start mode does with the user settings (#163, reference manual pp. 1584-1586).
	enum class SafeSettings : uint8_t
	{
		Use,     // the user's settings, as usual
		Disable, // the factory settings, kept in memory only: the user's settings stay as they are
		Delete,  // the user's settings files are deleted, so GNUbase starts with the factory settings
	};

	struct Options
	{
		bool help = false;
		bool version = false;
		bool headless = false;
		bool pseudoLocalized = false; // expand and accent string-table messages in the UI for localization checks
		Transport transport = Transport::Stdio;
		int port = 0; // HTTP: 0 picks a free port
		std::string
			project; // a DAWproject file to load (UTF-8), or none: --project's, or the argument without an option
		std::string script; // a Lua file to run instead of serving MCP (UTF-8), or none
		// The audio backend --audio names, or empty: headless then opens the dummy device, the windowed app the
		// device the user chose last (setUpWindowedEngine).
		std::string audio;
		std::optional<double> sampleRate; // by default the project's (audio.setDevice)
		std::optional<int64_t> blockSize; // by default the driver's
		// The user settings folder (UTF-8). parseOptions leaves it empty unless --settings gives one; main then
		// fills in settingsDirectory(options). runHeadless keeps the settings in memory if it is still empty.
		std::string settings;
		// The safe start mode (#163): --safe-mode asks for these options before the app starts (with the UI; holding
		// Ctrl+Shift+Alt while it starts on Windows does too); --no-third-party-plugins deactivates the plugins that
		// run in plugin host processes; --factory-settings and --delete-settings set settingsMode.
		bool safeMode = false;
		bool noThirdPartyPlugins = false;
		SafeSettings settingsMode = SafeSettings::Use;
	};

	// Exit codes, for scripts and CI.
	inline constexpr int g_exitOk = 0;
	inline constexpr int g_exitError = 1;  // something unexpected went wrong
	inline constexpr int g_exitUsage = 2;  // the command line is invalid
	inline constexpr int g_exitSetup = 3;  // the audio device or the project couldn't be set up
	inline constexpr int g_exitScript = 4; // the Lua script raised an error

	class UsageError : public std::runtime_error
	{
	public:
		using std::runtime_error::runtime_error;
	};

	// main's arguments after the program name, as UTF-8 like every path in GNUbase. On Windows main's argv has them
	// in the legacy code page, which can't hold every file name, so they are read again from the UTF-16 command line.
	std::vector<std::string> commandLineArguments(int argc, char** argv);

	// The command-line arguments after the program name. Throws UsageError for invalid ones.
	Options parseOptions(const std::vector<std::string>& args);

	// The settings folder: --settings if given, otherwise the user's (GNUBASE_SETTINGS_DIR or the OS's folder).
	std::filesystem::path settingsDirectory(const Options& options);

	// The settings folder the engine uses as the safe start mode says (#163): options.settings. For
	// SafeSettings::Delete, the active profile's files in it are deleted first and a profile switch that
	// profile.activate chose is dropped, so that GNUbase starts with the factory settings. SafeSettings::Disable is
	// the engine's factorySettings (factorySettings(options)), which keeps the profile's files as they are.
	std::filesystem::path safeSettingsDirectory(const Options& options);
	inline bool factorySettings(const Options& options)
	{
		return options.settingsMode == SafeSettings::Disable;
	}

	// Whether the keys that open the safe start mode's dialog are held while GNUbase starts: Ctrl+Shift+Alt, which
	// only Windows can tell before a window opens; false elsewhere.
	bool safeModeKeysHeld();

	// The text for --help.
	std::string usage();
}
