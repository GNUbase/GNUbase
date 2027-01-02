// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/macwindows.h"

#include <unistd.h>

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

	bool macApplicationActive()
	{
		return NSApp.active;
	}

	bool macFramesShow()
	{
		@autoreleasepool
		{
			NSRunningApplication* const active = NSWorkspace.sharedWorkspace.frontmostApplication;
			if (active != nil && active.processIdentifier != getpid() &&
				![active.executableURL.lastPathComponent hasPrefix:@"gnubase-pluginhost"])
				return false;
			bool any = false;
			for (NSWindow* const window in NSApp.windows)
			{
				if (!window.visible || window.level != NSNormalWindowLevel)
					continue;
				if (window.onActiveSpace)
					return true;
				any = true;
			}
			return !any; // in doubt, as before the first one shows
		}
	}

	std::shared_ptr<void> watchMacFramesShow(std::function<void()> changed) // by value, as the block copies no reference
	{
		NSNotificationCenter* const center = NSWorkspace.sharedWorkspace.notificationCenter;
		NSMutableArray* const observers = [NSMutableArray array];
		for (NSString* const name in
			@[ NSWorkspaceDidActivateApplicationNotification, NSWorkspaceActiveSpaceDidChangeNotification ])
			[observers addObject:[center addObserverForName:name
													 object:nil
													  queue:nil
												 usingBlock:^(NSNotification*) {
												   changed();
												 }]];
		return {const_cast<void*>(CFBridgingRetain(observers)),
			[](void* held)
			{
				NSArray* const list = CFBridgingRelease(held);
				for (id observer in list)
					[NSWorkspace.sharedWorkspace.notificationCenter removeObserver:observer];
			}};
	}

	void macJoinFrameLayer(void* window)
	{
		NSWindow* const own = (__bridge NSWindow*)window;
		own.level = NSFloatingWindowLevel;
		own.collectionBehavior =
			NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
	}
}
