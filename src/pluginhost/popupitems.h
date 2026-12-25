// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/text.h"
#include "plugin/extensions.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// A plugin's own entries on their way into GNUbase's popup, for every format adapter: whatever the plugin gave, the
// host gets what HostMenuPopup::popUpHostMenu asks for.
namespace gnubase::pluginhost
{
	// The most entries of a plugin in a popup, and the longest label in bytes.
	inline constexpr size_t g_maxPopupItems = 1024;
	inline constexpr size_t g_maxPopupLabel = 1024;

	using text::utf8Length;

	// The label with a question mark for each invalid byte, cut after a whole character.
	inline std::string popupLabel(std::string_view text)
	{
		std::string label;
		while (!text.empty())
		{
			const size_t length = utf8Length(text);
			const size_t taken = std::max<size_t>(length, 1);
			if (label.size() + taken > g_maxPopupLabel)
				break;
			if (length == 0)
				label += '?';
			else
				label.append(text.substr(0, length));
			text.remove_prefix(taken);
		}
		return label;
	}

	// The items with balanced submenus, within the limits and with clean labels: the end of a submenu that didn't begin
	// is left out, a submenu left open is closed, and the menu ends where the next item has no room.
	inline std::vector<plugin::MenuItem> popupItems(std::vector<plugin::MenuItem> items)
	{
		using Kind = plugin::MenuItem::Kind;
		std::vector<plugin::MenuItem> result;
		result.reserve(std::min(items.size(), g_maxPopupItems));
		size_t open = 0; // each has room for its end
		for (plugin::MenuItem& item : items)
		{
			if (item.kind == Kind::EndSubmenu)
			{
				if (open == 0)
					continue;
				--open;
			}
			else
			{
				const size_t needed = item.kind == Kind::BeginSubmenu ? 2 : 1;
				if (result.size() + open + needed > g_maxPopupItems)
					break;
				if (item.kind == Kind::BeginSubmenu)
					++open;
				item.label = popupLabel(item.label);
			}
			result.push_back(std::move(item));
		}
		plugin::MenuItem end;
		end.kind = Kind::EndSubmenu;
		result.insert(result.end(), open, end);
		return result;
	}
}
