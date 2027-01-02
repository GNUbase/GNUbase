// SPDX-License-Identifier: GPL-3.0-or-later
// The frames on macOS (docs/features/plugin-editor-windows.md): panels that float in front of GNUbase's windows while
// GNUbase is the active application, and that take keys without making the host process the active one. A key that the
// editor's views don't use travels up the responder chain to the panel, which gives it to GNUbase. A docked one has no
// title bar and lies right above the window of GNUbase's that shows the area.
#include "pluginhost/editorframes.h"

#include "platform/minimizednotice.h"
#include "pluginhost/keyusages.h"

#include <algorithm>
#include <cmath>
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
using gnubase::plugin::remote::FloatingEditor;

namespace
{
	class MacFrame;
	class MacFloating;
}

@interface GNUbaseEditorPanel : NSPanel
@property(nonatomic) BOOL placed; // it stays where it is put, also where no monitor shows it: AppKit doesn't move it
@property(nonatomic, copy) void (^onKey)(NSEvent* event); // a key that no view uses
@property(nonatomic, copy) void (^onPress)(); // a mouse button went down in it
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
	if (event.type == NSEventTypeLeftMouseDown || event.type == NSEventTypeRightMouseDown ||
		event.type == NSEventTypeOtherMouseDown)
		self.onPress();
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

// The last one that a key goes to which the views of a floating editor's window, and the window, don't use.
@interface GNUbaseKeyReceiver : NSResponder
@property(nonatomic, copy) void (^onKey)(NSEvent* event);
@end

@implementation GNUbaseKeyReceiver
- (void)keyDown:(NSEvent*)event
{
	self.onKey(event);
}

- (void)keyUp:(NSEvent*)event
{
	self.onKey(event);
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
	std::vector<MacFloating*> g_floating;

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
	// left corner; 0 if none shows there. Only windows on a space that shows count.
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

	// GNUbase can be the active application while the user is on a space without a window of its. The frames, which come
	// along to every space for the one of a window in full screen, would be alone there.
	bool framesShow()
	{
		return !g_visible || (gnubaseActive() && engineWindowAt(CGRectInfinite) != 0);
	}

	// The keys that an editor has no use for, on their way to GNUbase.
	class KeysToEngine
	{
	public:
		explicit KeysToEngine(EditorFrameListener& listener) : m_listener(listener) {}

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
		void release()
		{
			while (!m_held.empty())
				release(m_held.begin()->first);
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

		EditorFrameListener& m_listener;
		std::map<uint32_t, uint32_t> m_held; // the keys GNUbase got, which are down: characters by scancode
	};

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
			// Also over GNUbase's window in full screen, which has a space of its own, and back: a window of another
			// process only comes to that space if it can come to all of them.
			m_panel.collectionBehavior =
				NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
			m_panel.contentView = [[GNUbaseEditorContent alloc] initWithFrame:m_panel.contentView.frame];
			if (NSString* const text = [NSString stringWithUTF8String:title.c_str()]; text != nil)
				m_panel.title = text;
			m_delegate.frame = this;
			m_panel.onKey = ^(NSEvent* event) {
			  key(event);
			};
			m_panel.onPress = ^{
			  pressed();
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
			m_panel.onPress = ^{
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

		// In points, from the upper left corner of the primary monitor, as SDL has GNUbase's windows.
		bool bounds(gnubase::plugin::EditorArea& bounds) const override
		{
			const NSRect frame = m_panel.frame;
			bounds.x = static_cast<int32_t>(std::lround(NSMinX(frame)));
			bounds.y =
				static_cast<int32_t>(std::lround(NSMaxY(NSScreen.screens.firstObject.frame) - NSMaxY(frame)));
			bounds.width = static_cast<uint32_t>(std::lround(NSWidth(frame)));
			bounds.height = static_cast<uint32_t>(std::lround(NSHeight(frame)));
			return true;
		}

		// To the editor's header, which follows it.
		void moved()
		{
			gnubase::plugin::EditorArea now;
			if (m_shown && bounds(now))
				m_listener.frameMoved(now.x, now.y, now.width, now.height);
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
			order(framesShow());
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
			order(framesShow());
			const NSSize content = m_panel.contentView.frame.size;
			width = static_cast<uint32_t>(content.width);
			height = static_cast<uint32_t>(content.height);
			return true;
		}

		// Shows it while GNUbase is active, without taking the keyboard focus from it, and hides it otherwise. A docked
		// one is part of GNUbase's window: it is behind the other frames, and stays right above that window while
		// another application is active. While GNUbase is minimized, none shows. One that shows already keeps its place
		// among the others.
		void order(bool active)
		{
			if (!m_shown)
				return;
			if (active && !g_minimized)
			{
				const NSWindowLevel level = m_docked ? NSNormalWindowLevel + 1 : NSFloatingWindowLevel;
				if (m_panel.visible && m_panel.level == level)
					return;
				m_panel.level = level;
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

		// GNUbase closes its menus, and comes to the front if it isn't the active application but a docked editor that
		// looks like a part of its window gets the click: then its window would take the keys, which the editor gets
		// back (activated).
		void pressed()
		{
			m_keepKeys = m_docked && !gnubaseActive();
			m_listener.framePressed();
		}

		void activated()
		{
			if (gnubaseActive() && std::exchange(m_keepKeys, false) && m_panel.visible)
				[m_panel makeKeyWindow];
		}

		// A key that the editor has no use for, and another window getting the keys from now on.
		void key(NSEvent* event) { m_keys.key(event); }
		void releaseKeys() { m_keys.release(); }

		void resizedByUser()
		{
			moved();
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
		static constexpr NSWindowStyleMask g_style =
			NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskNonactivatingPanel;
		static constexpr NSWindowStyleMask g_dockedStyle =
			NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel;

		EditorFrameListener& m_listener;
		GNUbaseEditorPanelDelegate* m_delegate;
		GNUbaseEditorPanel* m_panel;
		KeysToEngine m_keys{m_listener};
		CGRect m_area{}; // the area of the desktop it was docked over last
		bool m_docked = false;
		bool m_shown = false;
		bool m_keepKeys = false; // a click in it activates GNUbase
		bool m_setting = false; // the size changes by a call, not by the user
	};

	// The windows that a plugin makes for a floating editor, which stay in front of GNUbase's and hide with them as the
	// frames do. Every window that appears while the plugin creates or shows the editor counts as one.
	class MacFloating final : public FloatingEditor
	{
	public:
		explicit MacFloating(EditorFrameListener& listener)
			: m_keys(listener), m_receiver([[GNUbaseKeyReceiver alloc] init]), m_before([NSHashTable weakObjectsHashTable])
		{
			m_receiver.onKey = ^(NSEvent* event) {
			  m_keys.key(event);
			};
			beforeShow();
			g_floating.push_back(this);
		}

		~MacFloating() override
		{
			g_floating.erase(std::remove(g_floating.begin(), g_floating.end(), this), g_floating.end());
			m_receiver.onKey = ^(NSEvent*) {
			};
			for (const Own& own : m_windows)
			{
				[NSNotificationCenter.defaultCenter removeObserver:own.resigned];
				// The plugin may keep its window, whose chain doesn't keep the receiver.
				NSResponder* const last = own.last;
				if (last.nextResponder == m_receiver)
					last.nextResponder = nil;
			}
		}

		MacFloating(const MacFloating&) = delete;
		MacFloating& operator=(const MacFloating&) = delete;
		MacFloating(MacFloating&&) = delete;
		MacFloating& operator=(MacFloating&&) = delete;

		void created() override { discover(); }
		void beforeShow() override
		{
			[m_before removeAllObjects];
			for (NSWindow* const window in NSApp.windows)
				[m_before addObject:window];
		}
		void shown() override
		{
			discover();
			m_shown = true;
			order(framesShow());
		}
		void hidden() override
		{
			m_shown = false;
			for (Own& own : m_windows)
				own.putAway = false;
		}

		// Hides the windows that show while another application is active or GNUbase is minimized, and shows those again.
		void order(bool active)
		{
			if (!m_shown)
				return;
			for (Own& own : m_windows)
			{
				NSWindow* const window = own.window; // null: the plugin destroyed it
				if (active && !g_minimized)
				{
					if (std::exchange(own.putAway, false))
						[window orderFrontRegardless];
				}
				else if (window.visible)
				{
					own.putAway = true;
					[window orderOut:nil];
				}
			}
		}

	private:
		struct Own
		{
			__weak NSWindow* window = nil;
			__weak NSResponder* last = nil; // the one in its chain that has the receiver as the next
			id resigned = nil;    // the observer of its losing the keys
			bool putAway = false; // hidden here, not by the plugin
		};

		void discover()
		{
			for (NSWindow* const window in NSApp.windows)
			{
				if ([m_before containsObject:window])
					continue;
				[m_before addObject:window];
				if (window.level == NSNormalWindowLevel)
					window.level = NSFloatingWindowLevel;
				// A window has only one behavior for spaces, and one for full screen.
				window.collectionBehavior =
					(window.collectionBehavior &
						~(NSWindowCollectionBehaviorMoveToActiveSpace | NSWindowCollectionBehaviorFullScreenPrimary |
							NSWindowCollectionBehaviorFullScreenNone)) |
					NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
				Own own;
				own.window = window;
				NSResponder* last = window;
				while (last.nextResponder != nil)
					last = last.nextResponder;
				if (last != m_receiver)
				{
					last.nextResponder = m_receiver;
					own.last = last;
				}
				own.resigned = [NSNotificationCenter.defaultCenter addObserverForName:NSWindowDidResignKeyNotification
																			   object:window
																				queue:nil
																		   usingBlock:^(NSNotification*) {
																			 m_keys.release();
																		   }];
				m_windows.push_back(own);
			}
		}

		KeysToEngine m_keys;
		GNUbaseKeyReceiver* m_receiver;
		NSHashTable<NSWindow*>* m_before; // the windows of other plugins, and those that are known already
		std::vector<Own> m_windows;
		bool m_shown = false;
	};

	void orderFrames()
	{
		const bool active = framesShow();
		for (MacFrame* const frame : g_frames)
			frame->order(active);
		for (MacFloating* const editor : g_floating)
			editor->order(active);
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
		if (!g_visible)
			return;
		[NSWorkspace.sharedWorkspace.notificationCenter
				addObserverForName:NSWorkspaceDidActivateApplicationNotification
							object:nil
							 queue:nil
						usingBlock:^(NSNotification*) {
						  orderFrames();
						  for (MacFrame* const frame : g_frames)
							  frame->activated();
						}];
		[NSWorkspace.sharedWorkspace.notificationCenter
				addObserverForName:NSWorkspaceActiveSpaceDidChangeNotification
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
- (void)windowDidMove:(NSNotification*)__unused notification
{
	if (self.frame != nullptr)
		self.frame->moved();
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
		// GNUbase's state also counts if it was minimized before this process started. It also tells of windows that
		// show or go, which may leave it with one or none on the space that shows. The main loop runs the queue.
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
		m_floatingFactory = [serve](WindowApi api, EditorFrameListener& listener) -> std::unique_ptr<FloatingEditor>
		{
			if (api != WindowApi::Cocoa)
				return nullptr;
			@autoreleasepool
			{
				prepare(serve);
				return std::make_unique<MacFloating>(listener);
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
