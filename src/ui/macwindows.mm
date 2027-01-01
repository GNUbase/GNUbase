// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/macwindows.h"

#import <Cocoa/Cocoa.h>

namespace gnubase::ui
{
	bool macWindowCovered(void* window, const Rect& area)
	{
		@autoreleasepool
		{
			if (NSApp.hidden)
				return true;
			NSWindow* const own = (__bridge NSWindow*)window;
			if (own == nil || !own.visible)
				return false;
			// AppKit's origin is the primary monitor's lower left corner, SDL's the upper left one.
			const CGFloat top = NSMaxY(NSScreen.screens.firstObject.frame);
			const NSRect wanted = NSMakeRect(area.x, top - area.y - area.height, area.width, area.height);
			for (NSNumber* const number in [NSWindow windowNumbersWithOptions:0]) // from the front to the back
			{
				NSWindow* const each = [NSApp windowWithWindowNumber:number.integerValue];
				if (each == own)
					return false;
				if (each != nil && each.level <= NSModalPanelWindowLevel && NSIntersectsRect(each.frame, wanted))
					return true;
			}
			// AppKit lists only the windows on the spaces that show: this one is on another space, such as when the
			// user switched to the one with the mixer. Ask the window too, so that it counts as shown if in doubt.
			return !own.onActiveSpace;
		}
	}
}
