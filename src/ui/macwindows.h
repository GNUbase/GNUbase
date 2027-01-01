// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/windowsystem.h"

namespace gnubase::ui
{
	// Whether an area of the desktop, in SDL's coordinates, can't be seen on a window of this application, an NSWindow:
	// another one of its windows is in front of it there, it is on a space that doesn't show, or the user has hidden
	// the application. Menus and tooltips don't count, nor does anything for a window that isn't open on any space. For
	// WindowSystem::covered on macOS, on the main thread.
	bool macWindowCovered(void* window, const Rect& area);
}
