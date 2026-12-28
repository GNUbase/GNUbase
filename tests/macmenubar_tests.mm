// SPDX-License-Identifier: GPL-3.0-or-later
// The macOS menu bar with the project window's menus (#443, ui/macmenubar.h), as AppKit has it. mainmenu_tests.cpp
// checks on every platform what the menus have.
#include "uiapp.h"

#include "engine/schema.h"
#include "ui/automation.h"
#include "ui/keycommands.h"
#include "ui/macmenubar.h"
#include "ui/sdlwindowsystem.h"

#include <catch2/catch_test_macros.hpp>

#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>

#include <memory>
#include <string>
#include <vector>

using namespace gnubase;

namespace
{
	std::string textOf(NSString* string)
	{
		return string != nil ? string.UTF8String : "";
	}

	// The menu with the title in the menu bar, filled as it is when it opens.
	NSMenu* menuOf(const std::string& title)
	{
		for (NSMenuItem* item in NSApp.mainMenu.itemArray)
			if (textOf(item.submenu.title) == title)
			{
				[item.submenu.delegate menuNeedsUpdate:item.submenu];
				return item.submenu;
			}
		return nil;
	}

	NSMenuItem* itemOf(NSMenu* menu, const std::string& title)
	{
		for (NSMenuItem* item in menu.itemArray)
			if (textOf(item.title) == title)
				return item;
		return nil;
	}

	void choose(NSMenu* menu, const std::string& title)
	{
		NSMenuItem* item = itemOf(menu, title);
		INFO(title);
		REQUIRE(item != nil);
		REQUIRE(item.enabled);
		[menu performActionForItemAtIndex:[menu indexOfItem:item]];
	}

	NSMenuItem* quitItem()
	{
		NSMenu* application = [NSApp.mainMenu itemAtIndex:0].submenu;
		[application.delegate menuNeedsUpdate:application];
		for (NSMenuItem* item in application.itemArray)
			if ([item.title hasPrefix:@"Quit"])
				return item;
		return nil;
	}

	NSEvent* keyDown(NSString* key, NSEventModifierFlags modifiers)
	{
		return [NSEvent keyEventWithType:NSEventTypeKeyDown
								location:NSZeroPoint
						   modifierFlags:modifiers
							   timestamp:NSProcessInfo.processInfo.systemUptime
							windowNumber:0
								 context:nil
							  characters:key
			 charactersIgnoringModifiers:key
							   isARepeat:NO
								 keyCode:0];
	}
}

TEST_CASE("the macOS menu bar has the project window's menus and runs their items", "[ui]")
{
	NSMenu* before = nil;
	{
		test::UiApp app({900, 640});
		if (!app.shell().windowSystem().hasSystemMenuBar())
			SKIP("SDL doesn't use its Cocoa driver");
		app.appUi().showProject();
		before = NSApp.mainMenu;
		app.appUi().useSystemMenuBar();
		REQUIRE(NSApp.mainMenu != before);

		std::vector<std::string> titles;
		for (NSMenuItem* item in NSApp.mainMenu.itemArray)
			titles.push_back(textOf(item.submenu.title));
		REQUIRE(!titles.empty());
		titles.erase(titles.begin()); // the application menu
		CHECK(titles ==
			std::vector<std::string>{"File", "Edit", "Media", "Project", "Audio", "MIDI", "Transport", "Studio",
				"Workspaces", "Window", "Help"});

		// Items show their key and whether they can run, and submenus are filled too.
		NSMenuItem* undo = itemOf(menuOf("Edit"), "Undo");
		REQUIRE(undo != nil);
		CHECK(!undo.enabled);
		CHECK(textOf(undo.keyEquivalent) == "z");
		CHECK(undo.keyEquivalentModifierMask == NSEventModifierFlagCommand);
		app.call("track.add", {{"type", "audio"}});
		REQUIRE(app.waitUntil([] { return itemOf(menuOf("Edit"), "Undo").enabled == YES; }));
		choose(menuOf("Edit"), "Undo");
		REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").empty(); }));
		CHECK(itemOf(itemOf(menuOf("File"), "Import").submenu, "Audio File...") != nil);
		CHECK(itemOf(menuOf("File"), "Quit") == nil);

		choose(menuOf("Studio"), "Studio Setup...");
		REQUIRE(app.waitUntil(
			[&app]
			{
				const ui::WindowId settings = app.appUi().settingsWindow();
				return app.shell().find(settings) != nullptr &&
					!app.ui().dom(settings, "#studio-setup", 0).at("elements").empty();
			}));
		app.ui().close(app.appUi().settingsWindow(), false);
		REQUIRE(app.waitUntil([&app] { return app.shell().windows().size() == 1; }));

		// The keys run through the menu bar as no window has the keyboard focus (the test's are hidden).
		REQUIRE(app.shell().windowSystem().focusedWindow() == 0);
		app.call("track.add", {{"type", "audio"}});
		REQUIRE(app.waitUntil([&app] { return app.keys().canRun("history.undo", app.main(), nullptr); }));
		CHECK([NSApp.mainMenu performKeyEquivalent:keyDown(@"z", NSEventModifierFlagCommand)] == YES);
		REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").empty(); }));

		// Quit in the application menu, with Cmd+Q, runs file.quit; SDL's other items stay.
		NSMenu* application = [NSApp.mainMenu itemAtIndex:0].submenu;
		CHECK([application indexOfItemWithTarget:nil andAction:@selector(hide:)] >= 0);
		CHECK([application indexOfItemWithTarget:nil andAction:@selector(terminate:)] < 0);
		NSMenuItem* quit = quitItem();
		REQUIRE(quit != nil);
		CHECK(textOf(quit.keyEquivalent) == "q");
		CHECK(quit.keyEquivalentModifierMask == NSEventModifierFlagCommand);
		CHECK([NSApp.mainMenu performKeyEquivalent:keyDown(@"q", NSEventModifierFlagCommand)] == YES);
		// The project changed, so it asks first.
		REQUIRE(app.waitUntil(
			[&app] { return !app.ui().dom(std::nullopt, "#discard-changes-dialog", 0).at("elements").empty(); }));
	}
	CHECK(NSApp.mainMenu == before); // SDL's again
}

TEST_CASE("with a key window that isn't SDL's, the macOS menu bar runs only Quit, Preferences and Cmd+W", "[ui]")
{
	const ui::SdlWindowSystem windows; // starts AppKit
	if (!windows.hasSystemMenuBar())
		SKIP("SDL doesn't use its Cocoa driver");
	std::vector<std::string> chosen;
	const auto item = [&chosen](const char* text, const char* keys)
	{ return ui::SystemMenuItem{text, ui::parseKeys(keys), true, false, {}, [&chosen, text] { chosen.push_back(text); }}; };
	const std::shared_ptr<void> shown = ui::showMacMenuBar(
		{{{"application", "Kuhbeat"}, {"edit", "Edit"}},
			[&item](const std::string& menu)
			{
				return menu == "edit" ? std::vector<ui::SystemMenuItem>{item("Undo", "Mod+Shift+F5")}
									  : std::vector<ui::SystemMenuItem>{item("Preferences", "Mod+,"), item("Quit", "Mod+Q")};
			}});
	const unichar f5 = NSF5FunctionKey;
	NSEvent* undo = keyDown([NSString stringWithCharacters:&f5 length:1],
		NSEventModifierFlagCommand | NSEventModifierFlagShift | NSEventModifierFlagFunction);
	NSEvent* quit = keyDown(@"q", NSEventModifierFlagCommand);
	NSEvent* close = keyDown(@"w", NSEventModifierFlagCommand);
	REQUIRE(NSApp.keyWindow == nil);
	CHECK([NSApp.mainMenu performKeyEquivalent:undo] == YES);
	CHECK([NSApp.mainMenu performKeyEquivalent:quit] == YES);
	CHECK([NSApp.mainMenu performKeyEquivalent:close] == NO);
	CHECK(chosen == std::vector<std::string>{"Undo", "Quit"});
	chosen.clear();

	// As a file dialog or the About panel. A panel that doesn't activate the application can be its key window while
	// another application is active, as during a test run.
	NSPanel* panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 200, 100)
												styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
												NSWindowStyleMaskNonactivatingPanel
												  backing:NSBackingStoreBuffered
													defer:NO];
	panel.releasedWhenClosed = NO;
	[panel makeKeyAndOrderFront:nil];
	// No window becomes key while the screen is locked, so NSApp.keyWindow is made to return the panel there.
	const Method keyWindow = class_getInstanceMethod([NSApplication class], @selector(keyWindow));
	const IMP before = method_getImplementation(keyWindow);
	if (NSApp.keyWindow != panel)
		method_setImplementation(keyWindow, imp_implementationWithBlock(^NSWindow*(NSApplication*) { return panel; }));
	const bool panelIsKey = NSApp.keyWindow == panel;
	const bool sdlHasNone = windows.focusedWindow() == 0;
	const bool undoUsed = [NSApp.mainMenu performKeyEquivalent:undo] == YES;
	const std::vector<std::string> chosenWithUndo = chosen;
	const bool quitUsed = [NSApp.mainMenu performKeyEquivalent:quit] == YES;
	const bool shownBefore = panel.visible == YES;
	const bool closeUsed = [NSApp.mainMenu performKeyEquivalent:close] == YES;
	const bool shownAfter = panel.visible == YES;
	method_setImplementation(keyWindow, before);
	CHECK(panelIsKey);
	CHECK(sdlHasNone);
	CHECK(!undoUsed);
	CHECK(chosenWithUndo.empty());
	CHECK(quitUsed);
	CHECK(chosen == std::vector<std::string>{"Quit"});
	CHECK(shownBefore);
	CHECK(closeUsed);
	CHECK(!shownAfter);
	chosen.clear();
	choose(menuOf("Edit"), "Undo"); // with the mouse
	CHECK(chosen == std::vector<std::string>{"Undo"});
	[panel close];
}
