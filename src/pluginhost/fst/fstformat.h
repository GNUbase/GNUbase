// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/plugin.h"
#include "pluginhost/formats.h"
#include "pluginhost/fst/fstapi.h"

#include <memory>
#include <string>

// The FST adapter (#150): loads VST2-compatible plugins and adapts them to the GNUbase plugin API, with the format
// mapping of docs/plugin-api.md (docs/features/fst-adapter.md). The only code that talks to them is in
// src/pluginhost/fst.
//
// A plugin's id is "fst:" and its unique id, a signed decimal number. The path is the plugin file: a .dll on Windows,
// a .so on Linux, a .vst bundle folder on macOS. Other libraries have these extensions too, so a library without the
// plugins' entry point is a file without plugins, not an error.
namespace gnubase::pluginhost
{
	// The format "fst".
	std::unique_ptr<Format> makeFstFormat();

	// The plugins of an entry point that is already in memory, e.g. one a test defines. The path only names its folder
	// and, for a plugin without a name, the plugin.
	std::unique_ptr<plugin::Factory> makeFstFactory(fst::EntryPoint entry, const std::string& path);
}
