// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/extensions.h"

#include <filesystem>

namespace gnubase::engine
{
	// Writes the picture as a PNG file, replacing one that is there. Throws std::runtime_error if it can't.
	void writePng(const plugin::EditorImage& image, const std::filesystem::path& file);
}
