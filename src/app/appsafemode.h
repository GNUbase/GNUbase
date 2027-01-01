// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <string>

namespace gnubase::ui
{
	class StringTable;
}

namespace gnubase::app
{
	// What the safe start mode asks (#163, reference manual pp. 1584-1586): its title, its two questions and their
	// buttons, in the order the buttons are shown. The values are the English ones, which stay where the resources,
	// and with them the string table, aren't there; safeModeTexts fills them in where they are.
	struct SafeModeTexts
	{
		std::string title = "Kuhbeat Safe Start Mode";
		std::string plugins = "Deactivate all third-party plug-ins for this run? Only Kuhbeat's own processors are "
							  "available then.";
		std::array<std::string, 2> pluginButtons = {"Keep Plug-ins", "Deactivate Plug-ins"};
		std::string preferences = "Preferences: use the current preferences, disable them for this run and start with "
								  "the factory settings, or delete them and start with the factory settings. Deleting "
								  "can't be undone.";
		std::array<std::string, 3> preferenceButtons = {"Use Current", "Disable", "Delete"};
	};

	// The questions from a string table's safeMode.* messages. The mode comes before the language preference is
	// read, so it asks in the language the table is in when windowed.cpp builds it, English at startup.
	SafeModeTexts safeModeTexts(const ui::StringTable& strings);
}
