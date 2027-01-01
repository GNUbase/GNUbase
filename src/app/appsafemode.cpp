// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/appsafemode.h"

#include "ui/stringtable.h"

namespace gnubase::app
{
	SafeModeTexts safeModeTexts(const ui::StringTable& strings)
	{
		return {strings.text("safeMode.title"), strings.text("safeMode.plugins"),
			{strings.text("safeMode.keepPlugins"), strings.text("safeMode.deactivatePlugins")},
			strings.text("safeMode.preferences"),
			{strings.text("safeMode.useCurrent"), strings.text("safeMode.disable"), strings.text("safeMode.delete")}};
	}
}
