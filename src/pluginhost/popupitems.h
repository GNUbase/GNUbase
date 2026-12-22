// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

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

	// The length of the UTF-8 character at the start of a text that isn't empty, 0 if it isn't valid.
	inline size_t utf8Length(std::string_view text) noexcept
	{
		const auto byte = [text](size_t i) { return static_cast<unsigned char>(text[i]); };
		const unsigned char first = byte(0);
		if (first < 0x80)
			return 1;
		if (first < 0xc2 || first > 0xf4)
			return 0;
		size_t length = 2;
		if (first >= 0xf0)
			length = 4;
		else if (first >= 0xe0)
			length = 3;
		if (text.size() < length)
			return 0;
		for (size_t i = 1; i < length; ++i)
		{
			if ((byte(i) & 0xc0) != 0x80)
				return 0;
		}
		// Overlong forms, surrogates and what is beyond Unicode.
		const unsigned char second = byte(1);
		if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second > 0x9f) || (first == 0xf0 && second < 0x90) ||
			(first == 0xf4 && second > 0x8f))
			return 0;
		return length;
	}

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
