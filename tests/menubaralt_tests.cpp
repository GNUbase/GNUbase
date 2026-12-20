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

#ifdef _WIN32
#include <algorithm>
#include <vector>

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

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

	// Right Alt opens the menu bar where it is Alt and not AltGr; Left Alt opens it on every layout.
	void checkRightAndLeftAlt(test::UiApp& app, bool rightOpens)
	{
		pressAlt(app, SDLK_RALT);
		releaseAlt(app, Rml::Input::KI_RMENU);
		CHECK(visible(app, "#file") == rightOpens);
		app.ui().key(std::nullopt, "Escape");

		pressAlt(app);
		releaseAlt(app);
		CHECK(visible(app, "#file"));
		app.ui().key(std::nullopt, "Escape");
	}

#ifdef _WIN32
	// Makes a keyboard layout the thread's, as when the user switches to it, and gives the thread its layout back
	// after. Loads the layout for the test if the user hasn't, and unloads it then.
	class ThreadLayout
	{
	public:
		explicit ThreadLayout(const wchar_t* id) : m_previous(GetKeyboardLayout(0))
		{
			std::vector<HKL> loaded(static_cast<size_t>(GetKeyboardLayoutList(0, nullptr)));
			loaded.resize(static_cast<size_t>(GetKeyboardLayoutList(static_cast<int>(loaded.size()), loaded.data())));
			m_layout = LoadKeyboardLayoutW(id, KLF_NOTELLSHELL);
			if (m_layout == nullptr)
				return;
			m_unload = std::find(loaded.begin(), loaded.end(), m_layout) == loaded.end();
			ActivateKeyboardLayout(m_layout, 0);
		}
		ThreadLayout(const ThreadLayout&) = delete;
		ThreadLayout& operator=(const ThreadLayout&) = delete;
		ThreadLayout(ThreadLayout&&) = delete;
		ThreadLayout& operator=(ThreadLayout&&) = delete;
		~ThreadLayout()
		{
			ActivateKeyboardLayout(m_previous, 0);
			if (m_unload)
				UnloadKeyboardLayout(m_layout);
		}

		bool active() const { return m_layout != nullptr && GetKeyboardLayout(0) == m_layout; }

	private:
		HKL m_previous;
		HKL m_layout = nullptr;
		bool m_unload = false;
	};
#endif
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
	REQUIRE(!visible(app, "#file"));

	// Alt and a mouse drag that the window manager takes moves the window: GNUbase sees only Alt, and the move.
	for (const SDL_EventType change : {SDL_EVENT_WINDOW_MOVED, SDL_EVENT_WINDOW_RESIZED,
			 SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, SDL_EVENT_WINDOW_ENTER_FULLSCREEN, SDL_EVENT_WINDOW_LEAVE_FULLSCREEN,
			 SDL_EVENT_WINDOW_MAXIMIZED, SDL_EVENT_WINDOW_MINIMIZED, SDL_EVENT_WINDOW_RESTORED})
	{
		CAPTURE(static_cast<int>(change));
		pressAlt(app);
		push(app, change);
		releaseAlt(app);
		CHECK(!visible(app, "#file"));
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

#ifdef _WIN32
	// US has no AltGr, German has it. Windows runners have a US layout: the test gives its thread each of them.
	for (const bool german : {false, true})
	{
		CAPTURE(german);
		const ThreadLayout layout(german ? L"00000407" : L"00000409");
		REQUIRE(layout.active());
		CHECK(ui::SdlWindowSystem::hasAltGr() == german);
		checkRightAndLeftAlt(app, !german);
	}
#else
	// Right Alt is Alt where the layout has no AltGr; one that has it makes that key the level 3 shift (below).
	CHECK(!ui::SdlWindowSystem::hasAltGr());
	checkRightAndLeftAlt(app, true);
#endif
}

TEST_CASE("AltGr that the keymap makes the level 3 shift key isn't Alt", "[ui]")
{
	test::UiApp app;
	app.show("popups.rml");

	// On X11 and Wayland, SDL turns the keysym ISO_Level3_Shift, which a layout with AltGr puts on the right Alt key,
	// into SDLK_MODE for that key (SDL_GetKeyCodeFromKeySym), not SDLK_RALT: the key is no Alt there (#568).
	pressAlt(app, SDLK_MODE);
	push(app, SDL_EVENT_KEY_UP, SDLK_MODE, SDL_SCANCODE_RALT); // the window system drops only Alt's key-ups
	CHECK(!visible(app, "#file"));

	pressAlt(app);
	releaseAlt(app);
	CHECK(visible(app, "#file"));
	app.ui().key(std::nullopt, "Escape");
}

#endif
