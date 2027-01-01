// SPDX-License-Identifier: GPL-3.0-or-later
// Which of Kuhbeat's windows is in front on macOS (WindowSystem::covered, ui/macwindows.h), for the docked plugin
// editors: with windows that show, left of every monitor.
#include "ui/sdlwindowsystem.h"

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
