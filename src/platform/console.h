// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace gnubase::platform
{
	// Windows: gives the program the console it should have (docs/features/program-start.md). GNUbase is a console
	// program, so that a terminal waits for it and shows what it prints, but a console window that Windows opens for
	// GNUbase alone, as for a double click, is of use only if the run prints something the user needs, `prints`, and
	// prints it there rather than into a file or a pipe. So the window opens in that case, if whoever started the
	// program doesn't mind windows, and otherwise closes; from Windows 11 24H2 on it never opened, as the program's
	// manifest says. A console shared with a terminal or another program always stays. Call it first in main: what was
	// printed into the window goes with it. Does nothing elsewhere.
	void settleConsole(bool prints) noexcept;

	// Windows: whether this process has a console, a window or one without. Always false elsewhere.
	bool hasConsole() noexcept;
}
