// SPDX-License-Identifier: GPL-3.0-or-later
// AppKit's own event loops while the user has a menu open or holds a window (#3099, WindowSystem::onWaiting), which
// tests/windowloops_tests.cpp only imitates: a menu of the menu bar that AppKit tracks, and a window whose corner and
// title bar the mouse button holds, with events that only this process gets. The project plays meanwhile, and its
// cursor and a track's meter go on moving on the screen.
#include "engine/time/tempomap.h"
#include "platform/minimizednotice.h"
#include "ui/sdlwindowsystem.h"
#include "ui/widgetutils.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <catch2/catch_test_macros.hpp>

#import <Cocoa/Cocoa.h>
#include <SDL3/SDL.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <unistd.h>

using namespace gnubase;
using engine::Json;

namespace
{
	// The project window, playing on the dummy device, with a track whose synth plays a note on every beat.
	struct Playing
	{
		Playing()
		{
			app.appUi().showProject();
			app.shell().step(std::chrono::milliseconds(0)); // the track list has its size before it gets a track
			const Json track = app.call("track.add", {{"type", "instrument"}});
			app.call("channel.set", {{"channel", track.at("channel").at("id")}, {"instrument", "testSynth"}});
			constexpr int beats = 480; // four minutes: no test here takes as long
			const Json part = app.call("midiPart.add",
				{{"track", track.at("track").at("id")}, {"position", 0}, {"length", beats * time::g_ticksPerQuarter}});
			Json notes = Json::array();
			for (int beat = 0; beat < beats; ++beat)
				notes.push_back({{"position", beat * time::g_ticksPerQuarter}, {"length", time::g_ticksPerQuarter / 2},
					{"pitch", 60}, {"velocity", 0.8}});
			app.call("note.add", {{"part", part.at("part").at("id")}, {"notes", notes}});
			app.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
			app.call("audio.start");
			app.call("transport.play");
			REQUIRE(app.waitUntil([this] { return cursor() > 0.0F && level() > -60.0F; }));
		}

		Rml::Element* element(const char* selector)
		{
			return app.main().context().GetDocument(0)->QuerySelector(selector);
		}

		float cursor()
		{
			Rml::Element* const line = element(".project-cursor");
			return line != nullptr ? line->GetOffsetLeft() : 0.0F;
		}

		float level()
		{
			Rml::Element* const bar = element(".track-list .track-meter meter");
			return bar != nullptr
				? ui::widgets::parse(bar->GetAttribute<Rml::String>("value", std::string())).value_or(-200.0F)
				: -200.0F;
		}

		NSWindow* window()
		{
			return (__bridge NSWindow*)SDL_GetPointerProperty(
				SDL_GetWindowProperties(ui::SdlWindowSystem::sdlWindow(app.main().id())),
				SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
		}

		test::UiApp app{{1000, 640}};
	};

	// What the window shows while one of AppKit's loops asks: done once its cursor and its meter moved and posted work
	// ran, as MCP's UI tools post theirs.
	struct Watch
	{
		explicit Watch(Playing& playing) : playing(playing) { start(); }

		// A loop begins.
		void start()
		{
			frames = playing.app.main().frames();
			positions.clear();
			levels.clear();
			posted = false;
			playing.app.shell().post([this] { posted = true; });
		}

		bool late() const { return std::chrono::steady_clock::now() > deadline; }

		bool done()
		{
			positions.insert(playing.cursor());
			levels.insert(playing.level());
			moved = positions.size() >= 5 && levels.size() >= 5 && playing.app.main().frames() >= frames + 5;
			return (moved && posted) || late();
		}

		Playing& playing;
		uint64_t frames = 0;
		std::set<float> positions;
		std::set<float> levels;
		bool moved = false;
		bool posted = false;
		std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
	};

	// Calls the function 100 times a second while AppKit runs a loop for a menu or the mouse, as long as it exists.
	struct WhileTracking
	{
		explicit WhileTracking(std::function<void()> call) // by value: the block copies it
			: timer([NSTimer timerWithTimeInterval:0.01
										   repeats:YES
											 block:^(NSTimer*) {
											   call();
											 }])
		{
			[NSRunLoop.mainRunLoop addTimer:timer forMode:NSEventTrackingRunLoopMode];
		}
		~WhileTracking() { [timer invalidate]; }
		WhileTracking(const WhileTracking&) = delete;
		WhileTracking& operator=(const WhileTracking&) = delete;
		WhileTracking(WhileTracking&&) = delete;
		WhileTracking& operator=(WhileTracking&&) = delete;

		NSTimer* timer;
	};

	// The left button on a window, for this process only.
	void mouse(NSWindow* window, NSEventType type, NSPoint at)
	{
		[NSApp postEvent:[NSEvent mouseEventWithType:type
											location:at
									   modifierFlags:0
										   timestamp:NSProcessInfo.processInfo.systemUptime
										windowNumber:window.windowNumber
											 context:nil
										 eventNumber:1
										  clickCount:1
											pressure:type == NSEventTypeLeftMouseUp ? 0.0F : 1.0F]
				 atStart:NO];
	}
}

TEST_CASE("the cursor and the meters move while a menu of the macOS menu bar is open (#3099)", "[ui]")
{
	Playing playing;
	if (!playing.app.shell().windowSystem().hasSystemMenuBar())
		SKIP("SDL doesn't use its Cocoa driver");
	NSMenuItem* const title = [NSApp.mainMenu itemAtIndex:1];
	NSMenu* const menu = title.submenu;
	REQUIRE(menu != nil);
	[menu.delegate menuNeedsUpdate:menu];
	CHECK(menu.numberOfItems > 0);
	title.submenu = nil; // AppKit doesn't let code close a menu that hangs in the menu bar
	Watch watch(playing);
	const WhileTracking check(
		[&]
		{
			if (watch.done())
				[menu cancelTracking];
		});
	// Opened by an event while the shell waits for one, as a click on the menu bar opens it. Again if it closes too
	// soon, as it does when another application comes to the front.
	__block bool closed = false;
	Watch& open = watch; // a block copies what isn't a reference
	while (!(watch.moved && watch.posted) && !watch.late())
	{
		closed = false;
		CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopDefaultMode, ^{
		  open.start();
		  [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(200, 400) inView:nil];
		  closed = true;
		});
		while (!closed)
			playing.app.shell().step(std::chrono::milliseconds(100));
	}
	CAPTURE(watch.positions, watch.levels);
	CHECK(watch.moved);
	CHECK(watch.posted);
	title.submenu = menu;
}

TEST_CASE("the cursor and the meters move while the user resizes or holds a window on macOS (#3099)", "[ui]")
{
	Playing playing;
	if (!playing.app.shell().windowSystem().hasSystemMenuBar())
		SKIP("SDL doesn't use its Cocoa driver");
	NSWindow* const window = playing.window();
	REQUIRE(window != nil);
	REQUIRE(SDL_ShowWindow(ui::SdlWindowSystem::sdlWindow(playing.app.main().id())));
	playing.app.shell().step(std::chrono::milliseconds(0));
	const NSSize size = window.frame.size;
	const NSPoint corner = NSMakePoint(size.width - 1, 1);

	SECTION("resizing it at its corner")
	{
		Watch watch(playing);
		bool inside = false;
		bool released = false;
		CGFloat moved = 0;
		const auto narrower = [&] { return window.frame.size.width < size.width; };
		const WhileTracking check(
			[&]
			{
				inside = true;
				if (released)
					return;
				// To and fro, and far: AppKit holds an edge that touches another window's until the mouse is 100
				// points away.
				moved = moved < 240 ? moved + 8 : 8;
				mouse(window, NSEventTypeLeftMouseDragged, NSMakePoint(corner.x - moved, corner.y));
				if (watch.done() && (narrower() || watch.late()))
				{
					mouse(window, NSEventTypeLeftMouseUp, NSMakePoint(corner.x - moved, corner.y));
					released = true;
				}
			});
		mouse(window, NSEventTypeLeftMouseDown, corner);
		while (!released && !watch.late())
			playing.app.shell().step(std::chrono::milliseconds(100));
		CAPTURE(watch.positions, watch.levels);
		CHECK(inside); // AppKit ran its loop, in the mode of the window system's timer
		CHECK(watch.moved);
		CHECK(watch.posted);
		CHECK(narrower());
	}
	SECTION("holding its title bar")
	{
		// The window server moves a window, and SDL's loop goes on: the shell draws in its steps. Were it AppKit's loop,
		// the window system's timer would draw as above.
		Watch watch(playing);
		const NSPoint title = NSMakePoint(size.width / 2, size.height - 10);
		bool released = false;
		const auto release = [&]
		{
			if (!released && watch.done())
			{
				mouse(window, NSEventTypeLeftMouseUp, title);
				released = true;
			}
		};
		const WhileTracking check(release);
		mouse(window, NSEventTypeLeftMouseDown, title);
		mouse(window, NSEventTypeLeftMouseDragged, NSMakePoint(title.x + 5, title.y));
		while (!released)
		{
			playing.app.shell().step(std::chrono::milliseconds(20));
			release();
		}
		CAPTURE(watch.positions, watch.levels);
		CHECK(watch.moved);
		CHECK(watch.posted);
	}
	playing.app.shell().step(std::chrono::milliseconds(0));
}

TEST_CASE("the plugin hosts hear when every window of GNUbase's is minimized on macOS (#69)", "[ui]")
{
	ui::SdlWindowSystem windows;
	if (!windows.hasSystemMenuBar())
		SKIP("SDL doesn't use its Cocoa driver");
	int token = NOTIFY_TOKEN_INVALID;
	REQUIRE(notify_register_check(platform::minimizedNotification(static_cast<uint32_t>(getpid())).c_str(), &token) ==
		NOTIFY_STATUS_OK);
	const auto hears = [&](bool minimized)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		uint64_t state = 0;
		do
		{
			static_cast<void>(windows.nextEvent(std::chrono::milliseconds(10)));
			notify_get_state(token, &state);
		} while ((state != 0) != minimized && std::chrono::steady_clock::now() < deadline);
		return (state != 0) == minimized;
	};
	const auto minimized = [](ui::WindowId window)
	{ return (SDL_GetWindowFlags(ui::SdlWindowSystem::sdlWindow(window)) & SDL_WINDOW_MINIMIZED) != 0; };
	const auto minimize = [&](ui::WindowId window)
	{
		windows.minimize(window);
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (!minimized(window) && std::chrono::steady_clock::now() < deadline)
			static_cast<void>(windows.nextEvent(std::chrono::milliseconds(10)));
		return minimized(window);
	};
	ui::WindowSpec spec;
	spec.size = {300, 200};
	const ui::WindowId first = windows.createWindow(spec);
	const ui::WindowId second = windows.createWindow(spec);
	REQUIRE(minimize(first));
	CHECK(hears(false)); // the other one is still there
	REQUIRE(minimize(second));
	CHECK(hears(true));
	windows.restore(first);
	CHECK(hears(false));
	// The last one that isn't minimized closes.
	windows.destroyWindow(first);
	CHECK(hears(true));
	windows.destroyWindow(second);
	CHECK(hears(false));
	// They hear of a window that shows, too, which may be the first one on its space.
	const auto posted = [token]
	{
		int posts = 0;
		return notify_check(token, &posts) == NOTIFY_STATUS_OK && posts != 0;
	};
	const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
	while (windows.nextEvent(std::chrono::milliseconds(10)) && std::chrono::steady_clock::now() < deadline)
		; // what the last ones left
	static_cast<void>(posted());
	const ui::WindowId third = windows.createWindow(spec);
	bool heard = false;
	while (!(heard = posted()) && std::chrono::steady_clock::now() < deadline)
		static_cast<void>(windows.nextEvent(std::chrono::milliseconds(10)));
	CHECK(heard);
	CHECK(hears(false));
	windows.destroyWindow(third);
	notify_cancel(token);
}
