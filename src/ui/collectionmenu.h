// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <functional>
#include <string>

namespace Rml // NOLINT(readability-identifier-naming): RmlUi's namespace
{
	class Element;
}

// The active plug-in collection in a plugin selector: its plugins in their order, its folders as headers and its
// separators. The instrument selector (docs/features/instrument-rack.md) and the insert effect selector
// (docs/features/plugin-slots.md) share it. kind is the collections' kind, "effect" or "instrument"; a header has the
// class <kind>-group and a collection's separator <kind>-separator.
namespace gnubase::ui
{
	class StringTable;

	// The active collection of the kind in plugins.get's result, or null if that has none (e.g. before it arrived).
	const engine::Json* activeCollection(const engine::Json& plugins, const std::string& kind);

	// A header with the name of a folder, or of another group of plugins: user data, which isn't translated.
	std::string collectionHeaderRml(const std::string& kind, const std::string& name);

	// The menu RML of the collection's entries. item makes a plugin's menu item from its id, or an empty string for a
	// plugin the selector doesn't offer; a folder without an item is left out. A folder's end shows as a separator
	// before a plugin that follows it. Separators are only between items, one at a time: none at the start or the end.
	std::string collectionRml(const engine::Json& collection, const std::string& kind,
		const std::function<std::string(const std::string& id)>& item);

	// Shows the menu's items whose match attribute, in lower case, contains the search in any case, and the headers
	// with such an item under them; the collection's separators show only without a search. Other items stay.
	void filterCollectionMenu(const Rml::Element& menu, const std::string& kind, const std::string& search);

	// What a plugin selector calls a format of plugins.get (#3165): "CLAP", "VST3", or "Built-in" in the UI's language.
	std::string pluginFormatName(const StringTable& strings, const std::string& format);
}
