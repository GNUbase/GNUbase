// SPDX-License-Identifier: GPL-3.0-or-later
// Alt pressed and released alone opens the menu bar (#445), but not when the Alt isn't the user's: AltGr on a layout
// that has it, or an Alt that a window manager's shortcut used, such as Alt and a mouse drag that moves the window
// (#568, #574). The other Alt tests are in widgets_tests.cpp.
#include "uiapp.h"

#include "engine/schema.h"
#include "ui/automation.h"
#include "ui/sdlwindowsystem.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Input.h>
#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace gnubase;

#ifndef __APPLE__ // the system menu bar has the keys there

namespace
{
	bool visible(test::UiApp& app, const std::string& selector)
	{
		const engine::Json found = app.ui().dom(std::nullopt, selector, 0).at("elements");
		REQUIRE(found.size() == 1);
		return found[0].at("visible").get<bool>();
	}

	// Pushes SDL events for the main window as the OS sends them, and waits until the window system took them.
	void push(test::UiApp& app, SDL_EventType type, SDL_Keycode key = SDLK_UNKNOWN,
		SDL_Scancode scancode = SDL_SCANCODE_UNKNOWN)
	{
		SDL_Event event{};
		event.type = type;
		event.key.timestamp = SDL_GetTicksNS();
		event.key.windowID = app.main().id();
		event.key.key = key;
		event.key.scancode = scancode;
		event.key.down = type == SDL_EVENT_KEY_DOWN;
		REQUIRE(SDL_PushEvent(&event));
		REQUIRE(app.waitUntil(
			[] { return SDL_PeepEvents(nullptr, 0, SDL_PEEKEVENT, SDL_EVENT_WINDOW_FIRST, SDL_EVENT_KEY_UP) == 0; }));
	}

	void pressAlt(test::UiApp& app, SDL_Keycode key = SDLK_LALT)
	{
		push(app, SDL_EVENT_KEY_DOWN, key, key == SDLK_LALT ? SDL_SCANCODE_LALT : SDL_SCANCODE_RALT);
	}

	// Alt's release goes to the context, as the tests' hidden windows never have the keyboard that SDL's key-up needs.
	void releaseAlt(test::UiApp& app, Rml::Input::KeyIdentifier key = Rml::Input::KI_LMENU)
	{
		app.main().context().ProcessKeyUp(key, 0);
	}
}

TEST_CASE("Alt that a window manager's shortcut moved or resized the window with doesn't open the menu bar", "[ui]")
{
	test::UiApp app;
	app.show("popups.rml");

	// Alt alone, with no window event, opens it.
	pressAlt(app);
	releaseAlt(app);
	REQUIRE(visible(app, "#file"));
	app.ui().key(std::nullopt, "Escape");
	REQUIRE_FALSE(visible(app, "#file"));

	// Alt and a mouse drag that the window manager takes moves the window: GNUbase sees only Alt, and the move.
	for (const SDL_EventType change : {SDL_EVENT_WINDOW_MOVED, SDL_EVENT_WINDOW_RESIZED,
			 SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, SDL_EVENT_WINDOW_ENTER_FULLSCREEN, SDL_EVENT_WINDOW_MAXIMIZED})
	{
		CAPTURE(static_cast<int>(change));
		pressAlt(app);
		push(app, change);
		releaseAlt(app);
		CHECK_FALSE(visible(app, "#file"));
	}

	// The next Alt alone counts again.
	pressAlt(app);
	releaseAlt(app);
	CHECK(visible(app, "#file"));
	app.ui().key(std::nullopt, "Escape");
}

TEST_CASE("AltGr doesn't open the menu bar on a layout that has it", "[ui]")
{
	test::UiApp app;
	app.show("popups.rml");

	pressAlt(app, SDLK_RALT);
	releaseAlt(app, Rml::Input::KI_RMENU);
	// Right Alt on a layout without AltGr is Alt.
	CHECK(visible(app, "#file") == !ui::SdlWindowSystem::hasAltGr());
	app.ui().key(std::nullopt, "Escape");

	// Left Alt is Alt on every layout.
	pressAlt(app);
	releaseAlt(app);
	CHECK(visible(app, "#file"));
	app.ui().key(std::nullopt, "Escape");
}

#endif
