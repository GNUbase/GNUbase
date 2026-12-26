// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/windowsystem.h"

#include <memory>

namespace gnubase::ui
{
	// Shows the menus in the macOS menu bar, for SdlWindowSystem, until the object returned goes: SDL's menu bar comes
	// back then. SDL's video must have started, and both happen on the main thread, as the menus do. Their items are
	// read as a menu opens. The application menu is SDL's (About, Services, Hide, ...), with GNUbase's Preferences and
	// Quit.
	//
	// The menus show the items' keys. A key pressed while the application has a key window (NSApp.keyWindow) is that
	// window's, except for the application menu's own keys (Hide, Hide Others): one of GNUbase's windows gets it
	// through SDL, which runs its key command. In a window of the OS's, such as a file dialog or the About panel, SDL
	// sends no key, so the menu bar runs the application menu's (Quit, Preferences) and closes the window with Cmd+W,
	// and no other key reaches the project behind. Without a key window, e.g. with all of them minimized, the menu bar
	// runs every item's key.
	std::shared_ptr<void> showMacMenuBar(const SystemMenuBar& menuBar);
}
