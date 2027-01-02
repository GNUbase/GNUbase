// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>

// Track pictures (#3379, reference manual pp. 194-196, 467, docs/features/mixer-window.md): the factory and user
// picture libraries (track.pictures), importing pictures into the user library (track.importPicture) and removing them
// from it (track.removePicture).
namespace gnubase::engine
{
	class Engine;

	// The user's track picture library, beside the user settings: <settingsDirectory>/Track Pictures.
	std::filesystem::path trackPicturesDirectory(const std::filesystem::path& settingsDirectory);

	void registerTrackPictureCommands(Engine& engine);
}
