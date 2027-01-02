// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/minimizednotice.h"
#include "ui/windowsystem.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

struct SDL_Cursor;
struct SDL_Surface; // NOLINT(readability-identifier-naming): SDL's name
struct SDL_Window;
union SDL_Event;

namespace gnubase::ui
{
	class DisplayWatch;
	class SdlTextInput;

	// The WindowSystem of the app: SDL3's video subsystem, started while the object lives. Like SDL's video, only
	// for the main thread. Throws std::runtime_error if SDL's video can't start.
	class SdlWindowSystem final : public WindowSystem
	{
	public:
		SdlWindowSystem();
		~SdlWindowSystem() override;
		SdlWindowSystem(const SdlWindowSystem&) = delete;
		SdlWindowSystem& operator=(const SdlWindowSystem&) = delete;
		SdlWindowSystem(SdlWindowSystem&&) = delete;
		SdlWindowSystem& operator=(SdlWindowSystem&&) = delete;

		std::vector<Display> displays() const override;
		WindowId createWindow(const WindowSpec& spec) override;
		// Every window created from now on shows the PNG file as its icon. Not for Windows, where SDL gives every
		// window the executable's icon, in the sizes Windows asks for. False, with a warning in the log, if it can't be
		// read.
		bool loadIcon(const std::filesystem::path& file);
		void destroyWindow(WindowId window) override;
		void setTitle(WindowId window, const std::string& title) override;
		Rect bounds(WindowId window) const override;
		void setBounds(WindowId window, const Rect& bounds) override;
		bool windowPositionsKnown() const override;
		// Overrides what windowPositionsKnown reports, for tests to check native Wayland's fallback on a driver that
		// has window positions.
		void setWindowPositionsKnown(bool known) { m_windowPositionsKnown = known; }
		bool beginDrag(WindowId window, const std::string& payload) override;
		// Starts drags instead of SDL (SDL_StartTextDrag), for tests on a driver that has none; empty for SDL again.
		// They send the drag's SDL events themselves, with g_dragType as a drop's source.
		void setDragStarter(std::function<bool(WindowId, const std::string&)> start) { m_startDrag = std::move(start); }
		static constexpr const char* g_dragType = "application/x-gnubase-drag"; // the payload's MIME type
		void raise(WindowId window) override;
		void minimize(WindowId window) override;
		void restore(WindowId window) override;
		bool maximized(WindowId window) const override;
		void setMaximized(WindowId window, bool maximized) override;
		bool covered(WindowId window, const Rect& area) const override;
		FrameLayerState frameLayer(WindowId window) const override;
		Size pixelSize(WindowId window) const override;
		float scale(WindowId window) const override;
		void setInputTarget(WindowId window, Rml::Context* context) override;
		Rml::TextInputHandler* textInputHandler(WindowId window) override;
		bool textInputActive(WindowId window) const override;
		std::string clipboardText() const override;
		void setClipboardText(const std::string& text) override;
		void setCursor(const Cursor& cursor) override;
		void showFileDialog(uint64_t id, const FileDialog& dialog) override;
		void setMenuBarShown(WindowId window, bool shown) override;
		bool hasSystemMenuBar() const override;
		void setSystemMenuBar(const SystemMenuBar& menuBar) override;
		WindowId focusedWindow() const override;
		std::string exportedHandle(WindowId window) const override;
		uint64_t x11Window(WindowId window) const override;
		std::string keyLabel(Rml::Input::KeyIdentifier position) const override;
		void onWaiting(std::function<void()> handler) override { m_onWaiting = std::move(handler); }
		std::optional<WindowEvent> nextEvent(std::optional<std::chrono::milliseconds> timeout) override;
		void wake() override;
		// The display server is gone: the next event is DisplayLost, once, and no others but Wake follow, as nothing
		// asks SDL for events any more. From any thread; on Linux the watch of the server's connection
		// (ui/displaywatch.h) calls it.
		void displayLost();
		bool isDisplayLost() const { return m_displayLost; }
		// On Linux, runs rescue on a thread of its own if the windows still exist this long after the display server
		// went away: the UI thread may wait for the server forever in the graphics driver, and with X11 it stops at its
		// next call of Xlib, which would end the process instead. rescue must end the process. Call it once a window is
		// open. Elsewhere it does nothing.
		void rescueFromLostDisplay(std::chrono::milliseconds grace, std::function<void()> rescue);
		// For the timers that run in the OS's own event loops: runs onWaiting's handler if nextEvent waits.
		void waitInside();

		// The SDL window, for the renderer; null if there is none.
		static SDL_Window* sdlWindow(WindowId window);

		// SDL's video driver, e.g. "x11", "wayland", "windows", "cocoa" or "offscreen".
		static const char* driver();

		// Shows one of the OS's message boxes with the buttons, the first the default for Return and Escape, and waits
		// for the user; works before any window opens, e.g. for the safe start mode (#163). The index of the button
		// chosen, or -1 if it couldn't be shown. A warning shows the OS's warning icon.
		enum class Severity : uint8_t
		{
			Information,
			Warning,
		};
		// Whether the keyboard layout in use has an AltGr key, the right Alt that types a third level of characters:
		// on Windows, a layout where some character comes with Ctrl and Alt (AltGr sends both). Always false elsewhere.
		static bool hasAltGr();

		// Whether GNUbase is the active application, or becomes that with a click into a plugin's editor that its host
		// process docked over one of its windows: on macOS only the former.
		static bool activeWithDockedEditor();

		static int ask(const std::string& title, const std::string& message, const std::vector<std::string>& buttons,
			Severity severity = Severity::Information);

	private:
		// Files being dropped on a window: SDL reports one event per file, then the drop's end.
		struct Drop
		{
			std::vector<std::filesystem::path> files;
			Point position; // in the window's pixels
		};

		std::optional<WindowEvent> translate(SDL_Event& event);
#ifdef __linux__
		// Watches the connection to the display server that SDL's windows use, from the first window on.
		void watchDisplay(SDL_Window* window);
#endif
		std::atomic<bool> m_displayLost = false;
		bool m_displayLostTold = false; // nextEvent has returned DisplayLost
#ifdef __linux__
		std::unique_ptr<DisplayWatch> m_displayWatch; // or null, as with the offscreen driver; it calls displayLost
		std::atomic<bool> m_watchingDisplay = false;  // m_displayWatch is there, for other threads
#endif

		// A window of the layer of the plugin editors' frames, which follows the active application and GNUbase being
		// minimized (#69), and what the layer did with it.
		struct LayerWindow
		{
			bool topmost = false;
			bool putAway = false;   // put away because every window GNUbase shows is minimized
			bool hidItself = false; // and it was showing then, so it shows again once one is restored
		};
		// Puts a window into the layer, and installs what Windows tells it, once.
		void addLayerWindow(WindowId window);
		// What the active application and GNUbase's minimized state make of the layer windows, as the plugin host
		// processes keep their frames (pluginhost/editorframes.cpp). Runs when Windows tells of a change.
		void followLayerWindows();
		// Whether every window of GNUbase's that it shows is minimized, the layer's left out and the one an event named
		// as it said.
		bool windowsMinimized() const;
		std::map<WindowId, LayerWindow> m_layerWindows;
		uint32_t m_layerEvent = 0; // the SDL event type that Windows' and macOS' notifications push
#ifdef _WIN32
		void* m_foregroundHook = nullptr; // the WinEvent hooks while a layer window is open
		void* m_minimizeHook = nullptr;
#endif

		struct DestroyCursor
		{
			void operator()(SDL_Cursor* cursor) const;
		};

		struct DestroySurface
		{
			void operator()(SDL_Surface* surface) const;
		};

		std::unique_ptr<SDL_Surface, DestroySurface> m_icon; // or null: the windows show the OS's
		std::map<WindowId, Rml::Context*> m_inputTargets;
		std::map<WindowId, std::unique_ptr<SdlTextInput>> m_textInputs;
		std::map<WindowId, Drop> m_drops;
		std::map<std::string, std::unique_ptr<SDL_Cursor, DestroyCursor>> m_cursors; // made once per name; null: arrow
		uint32_t m_dialogEvent = 0;      // the SDL event type that brings file dialog results to the main thread
		uint32_t m_wakeEvent = 0;        // the SDL event type that wake pushes
		uint32_t m_menuBarEvent = 0;     // the SDL event type for Show Menu Bar picked in a window's system menu
		WindowId m_keyboardGained = 0;   // the window that just got the keyboard, until an event other than a key-down
		uint64_t m_keyboardGainedAt = 0; // when, in SDL's nanoseconds
		WindowId m_altHeldOnGaining = 0; // the window whose Alt was held as it got the keyboard, until Alt is released
		std::set<WindowId> m_leftHeld;   // the windows whose left mouse button went down and not up yet
		bool m_windowPositionsKnown = true;
		std::function<bool(WindowId, const std::string&)> m_startDrag;
		std::shared_ptr<void> m_systemMenuBar; // the OS's menu bar with GNUbase's menus while it is held (macOS)
		WindowId m_dragSource = 0;             // the window beginDrag's drag started in, until it ends
		std::function<void()> m_onWaiting;
		bool m_waitingForEvent = false;        // SDL waits for an event now, for nextEvent
		bool m_waitedInside = false;           // m_onWaiting ran since nextEvent last returned
		std::shared_ptr<void> m_trackingTimer; // calls waitInside while AppKit tracks a menu or a window (macOS)
#ifdef __linux__
		// The window of GNUbase's that the layer windows stay in front of: the one the user was in last.
		SDL_Window* layerOwner() const;
#endif
#ifdef __APPLE__
		std::shared_ptr<void>
			m_framesShow; // tells of the active application and the space while a layer window is open
		platform::MinimizedNotice m_minimizedNotice; // for the plugin hosts, which hide their frames with the windows
#endif
	};
}
