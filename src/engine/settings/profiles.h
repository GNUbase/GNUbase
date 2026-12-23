// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <filesystem>
#include <functional>

// Profiles (#163, docs/features/profiles.md, reference manual pp. 1579-1583): named sets of the user settings that
// belong to a user's way of working, which the user switches between, with a restart, and takes to other computers.
namespace gnubase::engine
{
	class Engine;

	namespace settings
	{
		// The files of the settings folder that a profile holds: the user settings (preferences, key commands, global
		// workspaces, toolbars and the like), the quantize presets, the mixdown format presets and the mixdown naming
		// schemes. Not the recent projects, templates and recordings.
		inline constexpr std::array<const char*, 4> g_profileFiles = {
			"settings.json", "quantize-presets.json", "mixdown-format-presets.json", "mixdown-naming-schemes.json"};

		// Before the settings are read at startup: if profile.activate chose another profile, the active profile's
		// files go into its folder (profiles/<name>) and the chosen one's come into the settings folder. Does nothing
		// without a folder; logs what fails and then leaves the files and the active profile as they were. A switch
		// that GNUbase didn't finish, such as in a crash, is undone first. Before all that, it deletes what earlier
		// switches and profile.remove couldn't delete of the folders they put aside (profile-removed-<16 hex digits>
		// in the folder), and logs what still stays. For tests, replacing is called before each profile file that the
		// switch replaces in a folder, with its path: one that throws makes that step fail.
		void switchProfile(const std::filesystem::path& directory,
			const std::function<void(const std::filesystem::path& file)>& replacing = {});

		// Drops the profile that profile.activate chose for the next start, so that the active one stays, and what a
		// switch that GNUbase didn't finish left: for the safe start mode's Delete program preferences, which deletes
		// the active profile's files. Throws
		// std::system_error if profiles.json can't be written.
		void cancelProfileSwitch(const std::filesystem::path& directory);

		// profile.list, profile.add, profile.duplicate, profile.rename, profile.remove, profile.activate,
		// profile.export and profile.import, on the profiles in the folder. They fail without one.
		void registerProfileCommands(Engine& engine, const std::filesystem::path& directory);
	}
}
