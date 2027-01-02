// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"

#include <string>

// The user settings for the editors of one plugin, by its id, which plugin.setAllowWindowResize and
// plugin.setEditorScale keep (docs/features/plugin-editor-windows.md).
namespace gnubase::engine
{
	inline constexpr const char* g_allowWindowResizeKey = "plugins.allowWindowResize";
	inline constexpr const char* g_editorScaleKey = "plugins.editorScale";

	inline bool allowsWindowResize(const Engine& engine, const std::string& plugin)
	{
		const Json& plugins = engine.setting(g_allowWindowResizeKey);
		return plugins.is_object() && plugins.value(plugin, false);
	}

	// The plugin's factor on top of the UI scale.
	inline double editorScaleFactor(const Engine& engine, const std::string& plugin)
	{
		const Json& scales = engine.setting(g_editorScaleKey);
		return scales.is_object() ? scales.value(plugin, 1.0) : 1.0;
	}
}
