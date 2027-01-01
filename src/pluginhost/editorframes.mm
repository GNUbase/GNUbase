// SPDX-License-Identifier: GPL-3.0-or-later
// The frames on macOS (docs/features/plugin-editor-windows.md): panels that float in front of GNUbase's windows while
// GNUbase is the active application, and that take keys without making the host process the active one. A key that the
// editor's views don't use travels up the responder chain to the panel, which gives it to GNUbase. A docked one has no
// title bar and lies right above the window of GNUbase's that shows the area.
#include "pluginhost/editorframes.h"

#include "platform/minimizednotice.h"
#include "pluginhost/keyusages.h"

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>

using gnubase::plugin::WindowApi;
using gnubase::plugin::WindowHandle;
using gnubase::plugin::remote::EditorFrame;
using gnubase::plugin::remote::EditorFrameListener;

namespace
{
	class MacFrame;
}

@interface GNUbaseEditorPanel : NSPanel
@property(nonatomic) BOOL placed; // it stays where it is put, also where no monitor shows it: AppKit doesn't move it
@property(nonatomic, copy) void (^onKey)(NSEvent* event); // a key that no view uses
@end

@implementation GNUbaseEditorPanel
- (NSRect)constrainFrameRect:(NSRect)frame toScreen:(NSScreen*)screen
{
	return self.placed ? frame : [super constrainFrameRect:frame toScreen:screen];
}

// AppKit gives a window without a title bar no keys otherwise.
- (BOOL)canBecomeKeyWindow
{
	return YES;
}

- (void)keyDown:(NSEvent*)event
{
	self.onKey(event);
}

- (void)keyUp:(NSEvent*)event
{
	self.onKey(event);
}

// AppKit gives the click that gives a window the keys only to a view that accepts it, which few plugins' views do. A
// panel that has the keys already gives its view every click.
- (void)sendEvent:(NSEvent*)event
{
	if (event.type == NSEventTypeLeftMouseDown && !self.keyWindow &&
		NSPointInRect(event.locationInWindow, self.contentView.frame))
		[self makeKeyWindow];
	[super sendEvent:event];
}
@end

// The parent of the editor's view, with its origin at the top: a docked frame can be lower than an editor of a fixed
// size, whose top shows then.
@interface GNUbaseEditorContent : NSView
@end

@implementation GNUbaseEditorContent
- (BOOL)isFlipped
{
	return YES;
}
@end

@interface GNUbaseEditorPanelDelegate : NSObject <NSWindowDelegate>
@property(nonatomic) MacFrame* frame;
@end

namespace
{
	constexpr CGFloat g_nowhere = -32000.0; // left of and below every monitor
	constexpr int g_maxEvents = 1000;       // per pump, so that a flood can't keep the host from serving
	constexpr NSTimeInterval g_servePeriod = 0.02;

	bool g_visible = false;
	pid_t g_engine = 0;
	bool g_minimized = false; // every window GNUbase shows is minimized, and the frames are hidden with them
	int g_minimizedToken = NOTIFY_TOKEN_INVALID;
	std::vector<MacFrame*> g_frames;

	// Whether GNUbase or one of its plugin hosts, a bridge too, is the active application.
	bool gnubaseActive()
	{
		NSRunningApplication* const active = NSWorkspace.sharedWorkspace.frontmostApplication;
		if (active == nil || active.processIdentifier == g_engine || active.processIdentifier == getpid())
			return true;
		NSURL* const own = NSRunningApplication.currentApplication.executableURL;
		NSURL* const other = active.executableURL;
		return [other.lastPathComponent hasPrefix:@"gnubase-pluginhost"] &&
			[other.URLByDeletingLastPathComponent isEqual:own.URLByDeletingLastPathComponent];
	}

	// The window of GNUbase's that is in front at the area of the desktop, whose origin is the primary monitor's upper
	// left corner; 0 if none shows there.
	NSInteger engineWindowAt(CGRect area)
	{
		NSArray* const windows = CFBridgingRelease(CGWindowListCopyWindowInfo(
			kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
		for (NSDictionary* const window in windows) // from the front to the back
		{
			CGRect bounds{};
			if ([window[(__bridge NSString*)kCGWindowOwnerPID] intValue] == g_engine &&
				[window[(__bridge NSString*)kCGWindowLayer] integerValue] == NSNormalWindowLevel &&
				CGRectMakeWithDictionaryRepresentation(
					(__bridge CFDictionaryRef)window[(__bridge NSString*)kCGWindowBounds], &bounds) &&
				CGRectIntersectsRect(bounds, area))
				return [window[(__bridge NSString*)kCGWindowNumber] integerValue];
		}
		return 0;
	}

	class MacFrame final : public EditorFrame
	{
	public:
		MacFrame(const std::string& title, EditorFrameListener& listener)
			: m_listener(listener), m_delegate([[GNUbaseEditorPanelDelegate alloc] init]),
			  m_panel([[GNUbaseEditorPanel alloc] initWithContentRect:NSMakeRect(0, 0, 400, 300)
															styleMask:g_style
															  backing:NSBackingStoreBuffered
																defer:NO])
		{
			m_panel.releasedWhenClosed = NO;
			m_panel.hidesOnDeactivate = NO; // the host process is never the active application
			m_panel.floatingPanel = YES;
			m_panel.placed = !g_visible;
			m_panel.contentView = [[GNUbaseEditorContent alloc] initWithFrame:m_panel.contentView.frame];
			if (NSString* const text = [NSString stringWithUTF8String:title.c_str()]; text != nil)
				m_panel.title = text;
			m_delegate.frame = this;
			m_panel.onKey = ^(NSEvent* event) {
			  key(event);
			};
			m_panel.delegate = m_delegate;
			if (g_visible)
				[m_panel center];
			else
				[m_panel setFrameOrigin:NSMakePoint(g_nowhere, g_nowhere)];
			g_frames.push_back(this);
		}

		~MacFrame() override
		{
			g_frames.erase(std::remove(g_frames.begin(), g_frames.end(), this), g_frames.end());
			m_delegate.frame = nullptr;
			m_panel.onKey = ^(NSEvent*) {
			};
			m_panel.delegate = nil;
			[m_panel orderOut:nil];
			[m_panel close];
		}

		MacFrame(const MacFrame&) = delete;
		MacFrame& operator=(const MacFrame&) = delete;
		MacFrame(MacFrame&&) = delete;
		MacFrame& operator=(MacFrame&&) = delete;

		WindowHandle window() const override
		{
			return {WindowApi::Cocoa,
				static_cast<uint64_t>(reinterpret_cast<uintptr_t>((__bridge void*)m_panel.contentView)), {}};
		}

		void setSize(uint32_t width, uint32_t height) override
		{
			// The title bar stays where it is: AppKit's origin is the lower left corner.
			const NSRect old = m_panel.frame;
			NSRect frame = [m_panel frameRectForContentRect:NSMakeRect(0, 0, width, height)];
			frame.origin = NSMakePoint(NSMinX(old), NSMaxY(old) - NSHeight(frame));
			const bool before = std::exchange(m_setting, true);
			[m_panel setFrame:frame display:YES];
			m_setting = before;
		}

		void setResizable(bool resizable) override
		{
			const NSSize content = m_panel.contentView.frame.size;
			const bool before = std::exchange(m_setting, true);
			m_panel.styleMask = resizable ? g_style | NSWindowStyleMaskResizable : g_style;
			[m_panel setContentSize:content];
			m_setting = before;
		}

		void show() override
		{
			m_shown = true;
			order(!g_visible || gnubaseActive());
		}

		void hide() override
		{
			m_shown = false;
			[m_panel orderOut:nil];
		}

		// Also while another application is active and the frame is hidden for that. One pixel per point.
		bool capture(gnubase::plugin::EditorImage& image) override
		{
			NSView* const content = m_panel.contentView;
			const auto width = static_cast<NSInteger>(NSWidth(content.bounds));
			const auto height = static_cast<NSInteger>(NSHeight(content.bounds));
			if (!m_shown || width <= 0 || height <= 0)
				return false;
			NSBitmapImageRep* const bitmap = [[[NSBitmapImageRep alloc]
				initWithBitmapDataPlanes:nullptr
							  pixelsWide:width
							  pixelsHigh:height
						   bitsPerSample:8
						 samplesPerPixel:4
								hasAlpha:YES
								isPlanar:NO
						  colorSpaceName:NSCalibratedRGBColorSpace
							 bytesPerRow:width * 4
							bitsPerPixel:32] bitmapImageRepByRetaggingWithColorSpace:NSColorSpace.sRGBColorSpace];
			if (bitmap == nil)
				return false;
			// The window's background, for views that don't fill their area.
			[NSGraphicsContext saveGraphicsState];
			NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:bitmap];
			[m_panel.backgroundColor setFill];
			NSRectFill(NSMakeRect(0, 0, width, height));
			[NSGraphicsContext restoreGraphicsState];
			[content cacheDisplayInRect:content.bounds toBitmapImageRep:bitmap];

			image.width = static_cast<uint32_t>(width);
			image.height = static_cast<uint32_t>(height);
			image.pixels.clear();
			for (NSInteger y = 0; y < height; ++y)
			{
				const unsigned char* const row = bitmap.bitmapData + (y * bitmap.bytesPerRow);
				image.pixels.insert(image.pixels.end(), row, row + (width * 4));
			}
			for (size_t i = 3; i < image.pixels.size(); i += 4)
				image.pixels[i] = 255;
			return true;
		}

		bool dock(const gnubase::plugin::EditorArea* area, uint32_t& width, uint32_t& height) override
		{
			const bool before = std::exchange(m_setting, true);
			if (m_docked != (area != nullptr))
			{
				m_docked = area != nullptr;
				m_panel.placed = m_docked || !g_visible;
				NSResponder* const focused = m_panel.firstResponder; // which AppKit forgets with the title bar
				m_panel.styleMask = m_docked ? g_dockedStyle : g_style;
				[m_panel makeFirstResponder:focused];
				m_panel.hasShadow = !m_docked;
			}
			if (area != nullptr)
			{
				m_area = CGRectMake(area->x, area->y, area->width, area->height);
				// AppKit's origin is the primary monitor's lower left corner.
				const CGFloat top = NSMaxY(NSScreen.screens.firstObject.frame);
				[m_panel setFrame:g_visible ? NSMakeRect(NSMinX(m_area), top - NSMaxY(m_area), NSWidth(m_area),
												  NSHeight(m_area))
											: NSMakeRect(g_nowhere, g_nowhere, NSWidth(m_area), NSHeight(m_area))
						  display:YES];
			}
			m_setting = before;
			order(!g_visible || gnubaseActive());
			const NSSize content = m_panel.contentView.frame.size;
			width = static_cast<uint32_t>(content.width);
			height = static_cast<uint32_t>(content.height);
			return true;
		}

		// Shows it while GNUbase is active, without taking the keyboard focus from it, and hides it otherwise. A docked
		// one is part of GNUbase's window: it is behind the other frames, and stays right above that window while
		// another application is active. While GNUbase is minimized, none shows.
		void order(bool active)
		{
			if (!m_shown)
				return;
			if (active && !g_minimized)
			{
				m_panel.level = m_docked ? NSNormalWindowLevel + 1 : NSFloatingWindowLevel;
				[m_panel orderFrontRegardless];
				return;
			}
			const NSInteger under = m_docked && !g_minimized ? engineWindowAt(m_area) : 0;
			if (under == 0)
			{
				[m_panel orderOut:nil];
				return;
			}
			m_panel.level = NSNormalWindowLevel;
			[m_panel orderWindow:NSWindowAbove relativeTo:under];
		}

		void closedByUser() { m_listener.frameClosed(); }

		// A key that the editor has no use for.
		void key(NSEvent* event)
		{
			gnubase::plugin::KeyEvent key;
			const bool iso = KBGetLayoutType(LMGetKbdType()) == kKeyboardISO;
			key.scancode = gnubase::pluginhost::usageOfMacKeyCode(event.keyCode, iso);
			if (key.scancode == 0)
				return;
			key.down = event.type == NSEventTypeKeyDown;
			if (!key.down && m_held.erase(key.scancode) == 0)
				return; // GNUbase didn't get the press
			// The character on the key, whatever the modifiers make of it: key commands are bound to that. Keys such as
			// the arrows and F1 have control characters or ones of AppKit's own, which are none.
			NSString* const characters = [event charactersByApplyingModifiers:0];
			const unichar character = characters.length == 1 ? [characters characterAtIndex:0] : 0;
			if (character >= 0x20 && character != 0x7F && character < 0xD800)
				key.character = character;
			const auto held = [event, &key](NSEventModifierFlags flag, uint32_t modifier)
			{
				if ((event.modifierFlags & flag) != 0)
					key.modifiers |= modifier;
			};
			held(NSEventModifierFlagShift, gnubase::plugin::KeyEvent::Shift);
			held(NSEventModifierFlagControl, gnubase::plugin::KeyEvent::Control);
			held(NSEventModifierFlagOption, gnubase::plugin::KeyEvent::Alt);
			held(NSEventModifierFlagCommand, gnubase::plugin::KeyEvent::Command);
			key.repeat = key.down && event.ARepeat;
			if (key.down)
				m_held[key.scancode] = key.character;
			m_listener.frameKey(key);
		}

		// Another window gets the keys from now on, their releases too.
		void releaseKeys()
		{
			while (!m_held.empty())
				release(m_held.begin()->first);
		}

		void resizedByUser()
		{
			const NSSize content = m_panel.contentView.frame.size;
			if (!m_setting)
				m_listener.frameResized(static_cast<uint32_t>(content.width), static_cast<uint32_t>(content.height));
		}

		// A size that the editor takes, for the one the user drags the window to.
		NSSize adjust(NSSize outer) const
		{
			const NSRect content = [m_panel contentRectForFrameRect:NSMakeRect(0, 0, outer.width, outer.height)];
			auto width = static_cast<uint32_t>(std::max(NSWidth(content), 1.0));
			auto height = static_cast<uint32_t>(std::max(NSHeight(content), 1.0));
			m_listener.frameAdjustSize(width, height);
			return [m_panel frameRectForContentRect:NSMakeRect(0, 0, width, height)].size;
		}

	private:
		void release(uint32_t scancode)
		{
			gnubase::plugin::KeyEvent key;
			key.scancode = scancode;
			key.character = m_held[scancode];
			key.down = false;
			m_held.erase(scancode);
			m_listener.frameKey(key);
		}

		static constexpr NSWindowStyleMask g_style =
			NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskNonactivatingPanel;
		static constexpr NSWindowStyleMask g_dockedStyle =
			NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel;

		EditorFrameListener& m_listener;
		GNUbaseEditorPanelDelegate* m_delegate;
		GNUbaseEditorPanel* m_panel;
		std::map<uint32_t, uint32_t> m_held; // the keys GNUbase got, which are down: characters by scancode
		CGRect m_area{}; // the area of the desktop it was docked over last
		bool m_docked = false;
		bool m_shown = false;
		bool m_setting = false; // the size changes by a call, not by the user
	};

	void orderFrames()
	{
		const bool active = !g_visible || gnubaseActive();
		for (MacFrame* const frame : g_frames)
			frame->order(active);
	}

	bool minimizedState(int token)
	{
		uint64_t state = 0;
		return notify_get_state(token, &state) == NOTIFY_STATUS_OK && state != 0;
	}

	// What the process needs for windows, once the first editor opens: a scan or a host without editors goes without.
	void prepare(const std::function<void()>& serve)
	{
		static bool prepared = false;
		if (std::exchange(prepared, true))
			return;
		[NSApplication sharedApplication];
		[NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory]; // no icon in the Dock, no menu bar
		[NSApp finishLaunching];
		// While the user drags a control, a border or has a menu or a dialog open, AppKit runs a loop of its own, often
		// for seconds: the engine's requests are answered from a timer in it.
		NSTimer* const timer = [NSTimer timerWithTimeInterval:g_servePeriod
													  repeats:YES
														block:^(NSTimer*) {
														  serve();
														}];
		[NSRunLoop.mainRunLoop addTimer:timer forMode:NSEventTrackingRunLoopMode];
		[NSRunLoop.mainRunLoop addTimer:timer forMode:NSModalPanelRunLoopMode];
		if (g_visible)
			[NSWorkspace.sharedWorkspace.notificationCenter
				addObserverForName:NSWorkspaceDidActivateApplicationNotification
							object:nil
							 queue:nil
						usingBlock:^(NSNotification*) {
						  orderFrames();
						}];
	}
}

@implementation GNUbaseEditorPanelDelegate
- (void)windowDidResignKey:(NSNotification*)__unused notification
{
	if (self.frame != nullptr)
		self.frame->releaseKeys();
}
- (BOOL)windowShouldClose:(NSWindow*)__unused sender
{
	if (self.frame != nullptr)
		self.frame->closedByUser();
	return NO; // its owner destroys it
}
- (NSSize)windowWillResize:(NSWindow*)__unused sender toSize:(NSSize)size
{
	return self.frame != nullptr ? self.frame->adjust(size) : size;
}
- (void)windowDidResize:(NSNotification*)__unused notification
{
	if (self.frame != nullptr)
		self.frame->resizedByUser();
}
@end

namespace gnubase::pluginhost
{
	EditorFrames::EditorFrames(bool visible, uint32_t engine, const std::function<void()>& serve)
	{
		g_visible = visible;
		g_engine = static_cast<pid_t>(engine);
		// GNUbase's state also counts if it was minimized before this process started. The main loop runs the queue.
		if (notify_register_dispatch(gnubase::platform::minimizedNotification(engine).c_str(), &g_minimizedToken,
				dispatch_get_main_queue(), ^(int token) {
				  g_minimized = minimizedState(token);
				  orderFrames();
				}) == NOTIFY_STATUS_OK)
			g_minimized = minimizedState(g_minimizedToken);
		else
			g_minimizedToken = NOTIFY_TOKEN_INVALID;
		m_factory = [serve](WindowApi api, const std::string& title,
						EditorFrameListener& listener) -> std::unique_ptr<EditorFrame>
		{
			if (api != WindowApi::Cocoa)
				return nullptr;
			@autoreleasepool
			{
				prepare(serve);
				return std::make_unique<MacFrame>(title, listener);
			}
		};
	}

	EditorFrames::~EditorFrames()
	{
		if (g_minimizedToken != NOTIFY_TOKEN_INVALID)
			notify_cancel(std::exchange(g_minimizedToken, NOTIFY_TOKEN_INVALID));
		g_minimized = false;
	}

	void EditorFrames::pump(const std::function<void()>& serve)
	{
		@autoreleasepool
		{
			// The main run loop, which also runs the main dispatch queue. Without waiting, and not for good if a plugin
			// always has more, so that the host goes on serving.
			constexpr int maxPasses = 100;
			for (int i = 0; i < maxPasses; ++i)
				if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true) != kCFRunLoopRunHandledSource)
					break;
			for (int i = 0; NSApp != nil && i < g_maxEvents; ++i)
			{
				NSEvent* const event = [NSApp nextEventMatchingMask:NSEventMaskAny
														  untilDate:nil
															 inMode:NSDefaultRunLoopMode
															dequeue:YES];
				if (event == nil)
					break;
				// The application tells no window of a key's release while Command is down.
				if (event.type == NSEventTypeKeyUp && (event.modifierFlags & NSEventModifierFlagCommand) != 0)
					[event.window sendEvent:event];
				else
					[NSApp sendEvent:event];
			}
			[NSApp updateWindows];
			serve();
		}
	}
}
