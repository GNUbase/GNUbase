// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/plugin.h"
#include "pluginhost/formats.h"

#include <clap/entry.h>

#include <memory>
#include <string>

// The CLAP adapter (#67): loads .clap files and adapts their plugins to the GNUbase plugin API, with the format mapping
// of docs/plugin-api.md. The only code that talks to CLAP is in src/pluginhost/clap.
//
// A plugin's id is "clap:" and its CLAP id. The path is the plugin file: a shared library on Windows and Linux, a
// bundle folder on macOS.
namespace gnubase::pluginhost
{
	// The format "clap".
	std::unique_ptr<Format> makeClapFormat();

	// The plugins of a CLAP entry that is already in memory, e.g. one a test defines: the factory calls the entry's
	// init with the path when it is made and its deinit once the factory and all of its plugins are gone. Throws
	// std::runtime_error if the entry refuses to initialize or has no plugin factory.
	std::unique_ptr<plugin::Factory> makeClapFactory(const clap_plugin_entry_t& entry, const std::string& path);
}
