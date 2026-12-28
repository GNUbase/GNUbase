// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>

#include "engine/omf/exchangeexport.h"

// Writes AAF files for aafFile.export (#201, docs/features/aaf.md); aaf.h reads them.
namespace gnubase::engine::aaf
{
	// Throws cfb::Error (cfb.h) when a file can't be read or written; the partly written AAF file is removed.
	void write(const std::filesystem::path& path, const omf::Export& contents);
}
