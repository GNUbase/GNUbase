// SPDX-License-Identifier: GPL-3.0-or-later
// The OS's own event loops inside SDL's, in which the UI works on (#3099, WindowSystem::onWaiting): Windows runs one
// while the user moves or resizes a window or has its title bar's menu open, macOS while a menu of the menu bar is open
// too, which windowloops_macos_tests.mm opens. The tests here run such a loop from a timer that fires while the shell
// waits for an event. tests/shell_tests.cpp checks on every platform what the shell does meanwhile. Other systems have
// no such loops.
#if defined(_WIN32) || defined(__APPLE__)
#include "ui/sdlwindowsystem.h"
#include "ui/shell.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <CoreFoundation/CoreFoundation.h>
#endif
#include <SDL3/SDL.h>

using namespace gnubase;

namespace
{
	// An event loop of the OS's own: run by a timer that fires while the shell waits for an event, until the shell ran
	// what was posted in it and the window drew some frames. The deadline only ends a test that fails.
	struct Loop
	{
		ui::Shell& shell;
		ui::Window& window;
		bool entered = false;
		bool posted = false;
		bool worked = false;
		uint64_t frames = 0;
		// When the loop last asked whether it is done.
		std::chrono::steady_clock::time_point left = std::chrono::steady_clock::now();
		std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);

		void enter()
		{
			entered = true;
			frames = window.frames();
			shell.post([this] { posted = true; }); // as MCP's UI tools do from their thread
		}

		bool done()
		{
			left = std::chrono::steady_clock::now();
			worked = posted && window.frames() >= frames + 3;
			return worked || left >= deadline;
		}
	};
	Loop* g_loop = nullptr;

#ifdef _WIN32
	// As DefWindowProc does while the user moves a window.
	void CALLBACK moveWindow(HWND /*window*/, UINT /*message*/, UINT_PTR timer, DWORD /*time*/)
	{
		KillTimer(nullptr, timer);
		if (g_loop == nullptr || g_loop->entered)
			return;
		g_loop->enter();
		auto* const window = static_cast<HWND>(
			SDL_GetPointerProperty(SDL_GetWindowProperties(ui::SdlWindowSystem::sdlWindow(g_loop->window.id())),
				SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
		SendMessageW(window, WM_ENTERSIZEMOVE, 0, 0);
		const UINT_PTR deadline = SetTimer(nullptr, 0, 1000, nullptr); // so that GetMessage returns
		MSG message;
		while (!g_loop->done() && GetMessageW(&message, nullptr, 0, 0) > 0)
			DispatchMessageW(&message);
		KillTimer(nullptr, deadline);
		SendMessageW(window, WM_EXITSIZEMOVE, 0, 0);
	}

	void startLoop()
	{
		REQUIRE(SetTimer(nullptr, 0, USER_TIMER_MINIMUM, moveWindow) != 0);
	}
#else
	// As AppKit does while a menu is open: the main run loop in the mode for tracking events.
	void openMenu(CFRunLoopTimerRef /*timer*/, void* /*info*/)
	{
		if (g_loop == nullptr || g_loop->entered)
			return;
		g_loop->enter();
		while (!g_loop->done())
			CFRunLoopRunInMode(CFSTR("NSEventTrackingRunLoopMode"), 0.1, true);
	}

	void startLoop()
	{
		CFRunLoopTimerRef timer =
			CFRunLoopTimerCreate(nullptr, CFAbsoluteTimeGetCurrent(), 0.0, 0, 0, openMenu, nullptr); // fires once
		CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopDefaultMode);
		CFRelease(timer);
	}
#endif
}

TEST_CASE("the windows draw and posted work runs in an event loop of the OS's own (#3099)", "[ui]")
{
	test::UiApp app({900, 640});
#ifdef __APPLE__
	if (!app.shell().windowSystem().hasSystemMenuBar())
		SKIP("SDL doesn't use its Cocoa driver");
#endif
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	Loop loop{app.shell(), app.main()};
	app.shell().eachStep(
		[&]
		{
			app.main().requestRender(); // as the cursor and the meters do during playback
			return false;
		});
	g_loop = &loop;
	startLoop();
	while (!loop.entered)
		app.shell().step(std::chrono::seconds(60));
	g_loop = nullptr;
	// The step returns soon after the loop, not only at its timeout.
	CHECK(std::chrono::steady_clock::now() - loop.left < std::chrono::seconds(20));
	CHECK(loop.posted);
	CHECK(loop.worked);
	app.shell().step(std::chrono::milliseconds(0)); // as before
}
#endif
