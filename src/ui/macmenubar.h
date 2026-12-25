// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/windowsystem.h"

#include <functional>
#include <memory>

namespace gnubase::ui
{
	// Shows the menus in the macOS menu bar, for SdlWindowSystem, until the object returned goes: SDL's menu bar comes
	// back then. SDL's video must have started, and both happen on the main thread, as the menus do. Their items are
	// read as a menu opens. The application menu is SDL's (About, Services, Hide, ...), with GNUbase's Preferences and
	// Quit.
	//
	// The menus show the items' keys. A key pressed while one of GNUbase's windows has the keyboard focus goes to that
	// window through SDL, which runs its key command, so the menu bar leaves it alone, except for the application
	// menu's own keys (Hide, Hide Others). Without such a window, e.g. with all of them minimized, the menu bar runs
	// it. windowFocused says whether there is one.
	std::shared_ptr<void> showMacMenuBar(const SystemMenuBar& menuBar, std::function<bool()> windowFocused);
}
