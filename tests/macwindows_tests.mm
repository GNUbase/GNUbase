// SPDX-License-Identifier: GPL-3.0-or-later
// Which of Kuhbeat's windows is in front on macOS (WindowSystem::covered, ui/macwindows.h), for the docked plugin
// editors: with windows that show, left of every monitor.
#include "testutils/testutils.h"
#include "ui/sdlwindowsystem.h"

#include <chrono>

#include <catch2/catch_test_macros.hpp>

#import <Cocoa/Cocoa.h>
#include <SDL3/SDL.h>
#include <objc/runtime.h>

using namespace gnubase;

namespace
{
	// Puts a block in the place of an NSWindow method until it goes out of scope.
	class Replaced
	{
	public:
		Replaced(Method method, id block)
			: m_method(method), m_original(method_setImplementation(method, imp_implementationWithBlock(block)))
		{
		}
		~Replaced() { imp_removeBlock(method_setImplementation(m_method, m_original)); }
		Replaced(const Replaced&) = delete;
		Replaced& operator=(const Replaced&) = delete;

	private:
		Method m_method;
		IMP m_original;
	};
}

TEST_CASE("macOS tells which window covers an area of another one", "[ui]")
{
	ui::SdlWindowSystem windows;
	const auto open = [&windows](const ui::Rect& bounds)
	{
		ui::WindowSpec spec;
		spec.bounds = bounds;
		spec.borderless = true; // AppKit would move one with a title bar onto a monitor
		spec.focusable = false;
		const ui::WindowId id = windows.createWindow(spec);
		[(__bridge NSWindow*)SDL_GetPointerProperty(SDL_GetWindowProperties(ui::SdlWindowSystem::sdlWindow(id)),
			SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr) orderFrontRegardless];
		return id;
	};
	const ui::Rect area{-20000, 300, 400, 100}; // the lower part of the first window
	const ui::WindowId first = open({-20000, 100, 400, 300});
	REQUIRE(windows.bounds(first).x == -20000);
	CHECK(!windows.covered(first, area));

	const ui::WindowId second = open({-20000, 100, 400, 200}); // over the upper part
	CHECK(!windows.covered(first, area));
	CHECK(windows.covered(first, {-20000, 100, 400, 100}));
	windows.setBounds(second, {-19700, 350, 400, 200});
	CHECK(windows.covered(first, area));
	CHECK(!windows.covered(second, area)); // it is the one in front

	windows.setBounds(second, {-19600, 300, 400, 200}); // right beside it
	CHECK(!windows.covered(first, area));
	windows.setBounds(second, {-20000, 100, 400, 300});
	CHECK(windows.covered(first, area));
	windows.destroyWindow(second);
	CHECK(!windows.covered(first, area));

	// On another space, which no public function puts a window on: AppKit's list leaves the window out then.
	{
		const Replaced list(class_getClassMethod([NSWindow class], @selector(windowNumbersWithOptions:)),
			^NSArray<NSNumber*>*(id, NSWindowNumberListOptions) { return @[]; });
		CHECK(!windows.covered(first, area)); // the window itself says that it shows
		const Replaced active(
			class_getInstanceMethod([NSWindow class], @selector(isOnActiveSpace)), ^BOOL(id) { return NO; });
		CHECK(windows.covered(first, area));
	}
	CHECK(!windows.covered(first, area));
	windows.destroyWindow(first);
}

TEST_CASE("a plugin editor's header is with the editors' frames on macOS, on every space", "[ui]")
{
	// Which application is the active one, as the system tells it: none counts as GNUbase, the Dock as another.
	static NSRunningApplication* active = nil;
	active = nil;
	const Replaced front(class_getInstanceMethod([NSWorkspace class], @selector(frontmostApplication)),
		^NSRunningApplication*(id) { return active; });
	const auto activate = [](NSRunningApplication* application)
	{
		active = application;
		[NSWorkspace.sharedWorkspace.notificationCenter
			postNotificationName:NSWorkspaceDidActivateApplicationNotification
						  object:nil];
	};
	ui::SdlWindowSystem windows;
	if (!windows.hasSystemMenuBar())
		SKIP("SDL doesn't use its Cocoa driver");
	const auto native = [](ui::WindowId id)
	{
		return (__bridge NSWindow*)SDL_GetPointerProperty(
			SDL_GetWindowProperties(ui::SdlWindowSystem::sdlWindow(id)), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
	};
	const auto open = [&windows](const ui::Rect& bounds, bool header)
	{
		ui::WindowSpec spec;
		spec.bounds = bounds;
		spec.borderless = true;
		spec.utility = header;
		spec.focusable = false;
		spec.frameLayer = header;
		return windows.createWindow(spec);
	};
	const ui::WindowId project = open({-20000, 100, 400, 300}, false);
	[native(project) orderFrontRegardless];
	const ui::WindowId header = open({-19900, 100, 200, 32}, true);
	NSWindow* const window = native(header);
	CHECK(window.level == NSFloatingWindowLevel);
	CHECK((window.collectionBehavior & NSWindowCollectionBehaviorFullScreenAuxiliary) != 0);
	CHECK((window.collectionBehavior & NSWindowCollectionBehaviorCanJoinAllSpaces) != 0);
	CHECK(!window.canBecomeKeyWindow);
	const auto shows = [&](bool visible)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (window.visible != visible && std::chrono::steady_clock::now() < deadline)
			static_cast<void>(windows.nextEvent(std::chrono::milliseconds(10)));
		return window.visible == visible;
	};
	CHECK(shows(true));
	CHECK(windows.frameLayer(header).topmost);

	NSRunningApplication* const other =
		[NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.dock"].firstObject;
	REQUIRE(other != nil);
	activate(other);
	CHECK(shows(false));
	CHECK(windows.frameLayer(header).putAway);
	CHECK(native(project).visible);
	activate(nil);
	CHECK(shows(true));

	// A menu needs more room, over the frame: the header comes in front of it, without the keys.
	windows.setBounds(header, {-19900, 100, 200, 300});
	CHECK(window.visible);
	CHECK(windows.bounds(header).height == 300);
	windows.destroyWindow(header);
	windows.destroyWindow(project);
}
