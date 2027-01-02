// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/frametimes.h"
#include "ui/renderer.h"
#include "ui/windowsystem.h"

#include <RmlUi/Core/Types.h>

#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

// The application shell (#48): GNUbase's top-level windows, each with its own RmlUi context, and the event loop that
// draws them only when something changed. docs/architecture.md, "UI shell", has the reasoning.
namespace gnubase::ui
{
	class Shell;

	// About a frame at 60 Hz: how often the shell steps while a step task follows values that change without events.
	inline constexpr std::chrono::milliseconds g_framePeriod{16};

	class Window
	{
	public:
		WindowId id() const { return m_id; }
		bool main() const { return m_main; }
		// A tool window of GNUbase's own, such as the plugin editor's header, which Window > Windows leaves out
		// (WindowSpec::utility).
		bool utility() const { return m_utility; }
		// What its title bar and the task bar show (Shell::setTitles).
		const std::string& title() const { return m_title; }
		Rml::Context& context() const { return *m_context; }

		// RmlUi's dp ratio for the window: its monitor's scale times the user's UI scale.
		float dpRatio() const { return m_dpRatio; }
		Size pixelSize() const { return m_pixelSize; }

		// Makes the shell update and draw the window in its next step, e.g. after a document changed. Elements and
		// data models can ask the same through RmlUi: Rml::Context::RequestNextUpdate(0).
		void requestRender() { m_renderRequested = true; }
		bool renderRequested() const { return m_renderRequested; }

		// The mouse buttons that ui::Automation holds down in the window, by RmlUi's index (0 left, 1 right, 2 middle).
		// Each is held until it goes up in the window, whether the automation or the user's mouse
		// (WindowEvent::buttonUp) lets it go. Kept here so that every automation of the shell (MCP's, Lua's) knows them
		// (#827).
		const std::set<int>& heldButtons() const { return m_heldButtons; }
		void holdButton(int button) { m_heldButtons.insert(button); }
		void releaseButton(int button) { m_heldButtons.erase(button); }

		// How many frames the window has shown.
		uint64_t frames() const { return m_frames; }

	private:
		friend class Shell;

		WindowId m_id = 0;
		bool m_main = false;
		bool m_utility = false;
		std::string m_ownTitle; // what it was opened with
		std::string m_title;    // what it shows (Shell::setTitles)
		std::string m_contextName;
		Rml::Context* m_context = nullptr;
		float m_dpRatio = 1.0F;
		Size m_pixelSize;
		std::set<int> m_heldButtons;
		bool m_renderRequested = true;
		std::chrono::steady_clock::time_point m_nextUpdate = std::chrono::steady_clock::time_point::max();
		uint64_t m_frames = 0;
	};

	// What a file dialog returned: the files the user chose, none if they cancelled, or why it failed.
	struct FileDialogResult
	{
		std::vector<std::filesystem::path> files;
		std::string error;

		bool cancelled() const { return files.empty() && error.empty(); }
	};

	// Tells the element under the point, in the window's pixels, that the files were dropped on it: a g_fileDropEvent
	// (ui/rmlui.h) with the files as UTF-8 lines in "files", their "count", and "mouse_x" and "mouse_y". The shell
	// calls it for the window system's drops, and ui::Automation for the files it drops.
	void dropFiles(Window& window, Point at, const std::vector<std::filesystem::path>& files);

	class Shell
	{
	public:
		// RmlUi must be initialised (RmlUi in ui/rmlui.h) for as long as the shell has windows.
		Shell(WindowSystem& windows, Renderer& renderer);
		~Shell();
		Shell(const Shell&) = delete;
		Shell& operator=(const Shell&) = delete;
		Shell(Shell&&) = delete;
		Shell& operator=(Shell&&) = delete;

		// Opens a window with an empty RmlUi context. The first window is the main window: closing it quits.
		// Without bounds it opens in the middle of the primary monitor at its size in dp, shrunk to the monitor's
		// usable area; without a size it takes 80 % of that area. Bounds are kept as they are, except that those on a
		// monitor that isn't connected are moved onto one. Throws std::runtime_error if the window can't be opened.
		Window& open(const WindowSpec& spec);
		void close(WindowId id);
		Window* find(WindowId id);
		std::vector<Window*> windows();
		// The window with the keyboard focus: the one the window system has, or the one that had it last when it knows
		// none, as for hidden windows. Null when no window is open.
		Window* activeWindow();
		// The window that the window system reports the keyboard focus in, without that fallback: null when one of
		// another program's windows has it, as a plug-in's own editor does, or when none has it.
		Window* focusedWindow();
		// The window that a command which closes the active window closes: the one with the keyboard focus. Null while
		// another program's window, such as a plug-in's own editor, has the focus, which is none of ours to close.
		// With hidden, as a run whose windows never have the focus, the one that had it last (activeWindow).
		Window* closableWindow(bool hidden);

		// Has the windows, those open and those opened later, show the titles that compose makes of the title each was
		// opened with (WindowSpec::title) and whether it is the main window, e.g. with the project's name (#2932).
		void setTitles(std::function<std::string(const std::string& own, bool main)> compose);

		// Where the window is on the desktop, and moving it there (onto a connected monitor if it isn't on one).
		Rect bounds(WindowId id) const { return m_windows.bounds(id); }
		// reachable false moves the window to the bounds as they are, also where no monitor shows them, e.g. a header
		// glued to a plugin editor's frame.
		void setBounds(WindowId id, const Rect& bounds, bool reachable = true);
		// Whether an area of the desktop over the window can't be seen (WindowSystem::covered).
		bool covered(WindowId id, const Rect& area) const { return m_windows.covered(id, area); }
		// The connected monitors, the primary one first.
		std::vector<Display> displays() const { return m_windows.displays(); }
		// The window system the shell uses.
		WindowSystem& windowSystem() { return m_windows; }
		// A point in one window's pixels (also outside it, as captured mouse input is) in another window's pixels.
		// Null when the window system doesn't know where its windows are on the desktop (native Wayland), or for a
		// window that isn't open or has no size. There, while a drag that onDragOut handed to the window system is
		// dropped, the point is where it was dropped on the other window, whatever x and y; null for other windows.
		std::optional<Rml::Vector2f> windowPoint(WindowId from, WindowId to, float x, float y) const;
		// Where a drag from the source window released at x, y in its pixels lands: the window it was dropped on and
		// the point there, in that window's pixels. On a window system that doesn't know where its windows are (native
		// Wayland), the window the window system handed the drop to, or the source window; elsewhere the topmost open
		// window that contains the release, mapped with windowPoint, leaving out a window whose point is covered
		// (WindowSystem::covered). Null if no such window contains it.
		std::optional<std::pair<WindowId, Point>> dropTarget(WindowId source, float x, float y) const;

		// Where the window system doesn't know window positions, asks handler whether the drag that just left the
		// window with the mouse may end in another window. If so, the window system's drag-and-drop goes on with it
		// (WindowSystem::beginDrag). The window's context sees the drag move while the mouse is over the window, and
		// end where it is dropped: outside the window for another one, whose windowPoint then says where.
		void onDragOut(std::function<bool(Window&)> handler) { m_dragOut = std::move(handler); }

		// Brings the window in front of the others with the keyboard focus, restoring it if it is minimized
		// (WindowSystem::raise). Runs onRaise's handler first, for UI tests of hidden windows to see raise requests.
		void raise(WindowId id);
		void onRaise(std::function<void(WindowId)> handler) { m_raise = std::move(handler); }
		// Minimizes the window, and restores it if it is minimized (WindowSystem::minimize, restore).
		void minimize(WindowId id);
		void restore(WindowId id);
		// Whether the window is maximized, and maximizing it or giving it its normal bounds (WindowSystem::maximized,
		// setMaximized).
		bool maximized(WindowId id) const { return m_windows.maximized(id); }
		void setMaximized(WindowId id, bool maximized) { m_windows.setMaximized(id, maximized); }

		// Runs handler when the user asks to close a window other than the main window, before the shell closes it,
		// e.g. to dock the panel it shows again (ui/docking.h). The handler may close the window itself.
		void onCloseRequest(std::function<void(Window&)> handler) { m_closeRequest = std::move(handler); }

		// Runs handler, with the main window, instead of quitting when the user closes the main window or asks to quit
		// through the OS (Cmd+Q in the macOS app menu), e.g. to ask about unsaved changes first
		// (ui/projectfiles.h). The handler calls quit() once GNUbase may quit. Without a handler they quit at once.
		void onQuitRequest(std::function<void(Window& main)> handler) { m_quitRequest = std::move(handler); }

		// Runs handler, with the main window, when SIGINT or SIGTERM asks GNUbase to end (WindowEventKind::SignalQuit)
		// or the display server is gone (DisplayLost), e.g. to auto save and quit without asking (ui/projectfiles.h).
		// Without a handler it quits at once.
		void onSignalQuit(std::function<void(Window& main)> handler) { m_signalQuit = std::move(handler); }

		// The user's UI scale (the user setting ui.scale, #53), on top of each monitor's scale.
		void setUiScale(float scale);
		// Runs handler after the UI scale changed, with the scale before and after, e.g. to size windows that have a
		// size in dp (#566).
		void onUiScale(std::function<void(float before, float after)> handler)
		{
			m_uiScaleChanged = std::move(handler);
		}
		float uiScale() const { return m_uiScale; }

		// The theme (ui/themes.h): its rules, inside "@media (theme: <name>)", apply in every window, also in windows
		// opened later. Documents restyle without loading again. Empty for none.
		void setTheme(const std::string& name);
		const std::string& theme() const { return m_theme; }

		// Runs task on the UI thread in the shell's next step, waking the shell if it waits for events. Safe to call
		// from any thread, e.g. from an engine listener (ui/uisettings.h).
		void post(std::function<void()> task);
		// The same for work that draws only the windows it asks for (Window::requestRender,
		// Rml::Context::RequestNextUpdate) rather than every window: automation's (ui/automation.h), whose reads change
		// nothing and whose input asks for the window it goes to, as the window system's does.
		void postQuietly(std::function<void()> task);

		// Handles the events that arrive within timeout (all that are waiting, without timeout), then updates and
		// draws every window that needs it. Throws std::logic_error inside a step, e.g. from an event handler. While
		// the OS has the events, e.g. with a menu of the macOS menu bar open, the step doesn't return, but goes on with
		// the posted work, the tasks and the drawing (WindowSystem::onWaiting).
		void step(std::optional<std::chrono::milliseconds> timeout);

		// Steps until the shell quits, sleeping while no window needs drawing. Returns the exit code, 0.
		int run();

		// Closes every window, unless the display server is gone and took them along (DisplayLost), and ends run().
		// Work posted but not run yet is dropped.
		void quit();
		bool running() const { return m_running; }

		// What the window system's requests do, for automation (ui_close) as for the OS: requestClose like a window's
		// close button, which runs onCloseRequest's handler and closes a window other than the main window, and asks
		// to quit for the main window; requestQuit like the OS's quit request, which runs onQuitRequest's handler, or
		// quits. requestClose does nothing for a window that isn't open. Don't call them inside a window's own event
		// handlers, which closing it would pull the window from under: post them.
		void requestClose(WindowId id);
		void requestQuit();

		// The window's content as it is now, drawn offscreen at its pixel size.
		std::optional<Image> screenshot(WindowId id);

		// Shows the OS's file dialog. done runs later on the UI thread, in a step, with what the user chose. Dialogs
		// still open when the shell is destroyed never call done.
		void showFileDialog(const FileDialog& dialog, std::function<void(const FileDialogResult&)> done);

		// The file dialogs shown and not answered yet, by id, and answering one as the user would, for UI tests and
		// MCP's ui_file_dialog: done runs at once with the files, none for a cancel, and with error as a dialog that
		// failed. The OS's dialog, if it shows one, stays open until the user closes it, and its answer is ignored.
		// Returns false for a dialog that isn't open.
		std::map<uint64_t, FileDialog> fileDialogs() const;
		bool answerFileDialog(uint64_t id, std::vector<std::filesystem::path> files, std::string error = {});

		// Whether showFileDialog shows the OS's dialog; when off, as in UI tests, dialogs wait for answerFileDialog.
		void showOsFileDialogs(bool shown) { m_osFileDialogs = shown; }

		// Runs task in the steps after each interval has passed, e.g. to look for changed files.
		void every(std::chrono::milliseconds interval, std::function<void()> task);

		// Runs task in every step, after the periodic tasks and before drawing, e.g. to take what the engine sent
		// (ui/enginebinding.h). While it returns true, because it follows values that change without events such as
		// the playback position, the shell steps at least once a frame (g_framePeriod).
		void eachStep(std::function<bool()> task);

		// Runs task whenever a window's context updated to draw the window or take a screenshot of it, e.g. to fit a
		// layout to the room the update gave it. If a task returns true, because it changed the document, the context
		// updates again before the window is drawn. Windows that don't draw in a step don't run it.
		void afterUpdate(std::function<bool(Window&)> task) { m_afterUpdate.push_back(std::move(task)); }

		// A window the shell moved onto a connected monitor: the bounds it had before and the ones the shell asked for,
		// which a window system that sizes windows later, such as X11's, gives it only after the tasks ran.
		struct Moved
		{
			Rect before;
			Rect placed;
		};
		// Runs task when a monitor was connected, disconnected, moved or changed, after the shell moved the windows
		// that were out of reach onto a connected one, e.g. to fit a window to its monitor's new usable area.
		void onDisplaysChanged(std::function<void(const std::map<WindowId, Moved>& moved)> task)
		{
			m_displaysChanged.push_back(std::move(task));
		}

		// Runs handler for every key pressed in a window that none of its elements used, e.g. for key commands
		// (ui/keycommands.h). Elements that use a key stop its propagation.
		void onUnusedKey(std::function<void(Window&, const KeyPress&)> handler) { m_unusedKey = std::move(handler); }

		// Runs handler with the window that a mouse button went down in: the window system's presses, and the ones
		// ui::Automation presses. Not a move, a key or the wheel, which a menu that is open elsewhere stays open
		// through, as menus do. For what a click into another window closes elsewhere, such as an open menu of a
		// window that never has the keyboard focus (#69).
		void onInput(std::function<void(Window&)> handler) { m_input = std::move(handler); }
		void input(Window& window);

		// Hands a key that no element of the window used to that handler. The shell calls it for the window system's
		// input, and ui::Automation for the keys it presses.
		void unusedKey(Window& window, const KeyPress& keys);

		// Runs handler for every key released in a window, e.g. for key commands that run while their key is held;
		// a key with focusLost is every key, as when the window lost the keyboard focus.
		void onKeyReleased(std::function<void(Window&, const KeyPress&)> handler)
		{
			m_keyReleased = std::move(handler);
		}
		// Hands a released key to that handler; the shell calls it for the window system's input, and ui::Automation
		// for the keys it releases.
		void keyReleased(Window& window, const KeyPress& keys);

		// Runs handler after each input that ui::Automation hands to a window's context, once its listeners and default
		// actions have run, e.g. so that the main menu's items show what the input changed before a script reads the
		// DOM (ui/mainmenu.h). The window system's input arrives in a step, whose eachStep tasks run after it.
		void onInputHandled(std::function<void()> handler) { m_inputHandled = std::move(handler); }

		// Show Menu Bar in a window's title bar context menu: the handler runs when the user picks it, and
		// setMenuBarShown shows it, checked or not (WindowSystem::setMenuBarShown).
		void onMenuBarToggled(std::function<void(Window&)> handler) { m_menuBarToggled = std::move(handler); }
		void setMenuBarShown(WindowId id, bool shown) { m_windows.setMenuBarShown(id, shown); }

		// The menus in the OS's menu bar (WindowSystem::setSystemMenuBar), null while they are only in the windows.
		// They are kept here also where the OS has no menu bar, for automation (ui_menu_bar) and tests.
		void setSystemMenuBar(SystemMenuBar menuBar);
		const SystemMenuBar* systemMenuBar() const { return m_systemMenuBar ? &*m_systemMenuBar : nullptr; }

		// What the keyboard layout has at a physical key's place (WindowSystem::keyLabel), and a handler that runs
		// when the layout changed, and with it what keyLabel gives.
		std::string keyLabel(Rml::Input::KeyIdentifier position) const { return m_windows.keyLabel(position); }
		void onKeymapChanged(std::function<void()> handler) { m_keymapChanged = std::move(handler); }
		// Runs that handler; ui::Automation calls it after each input.
		void inputHandled();

		// From any thread: makes the shell step soon, e.g. when the engine sent the UI something.
		void wake() { m_windows.wake(); }

		// Makes the shell update and draw every window in its next step, or in this one if it hasn't drawn yet: for
		// changes that may show in any window, such as what the engine's events and results changed
		// (ui/enginebinding.h). The shell does so itself after it ran posted work (unless posted quietly) or a file
		// dialog answered.
		void requestRender();

		// How long run() may wait for events before a window needs drawing or a task is due; empty to wait for the
		// next event.
		std::optional<std::chrono::milliseconds> idleTimeout() const;

		// How long the last steps that drew a window took, for ui::Automation (#3177).
		FrameTimes& frameTimes() { return m_frameTimes; }

	private:
		using Clock = std::chrono::steady_clock;

		struct Task
		{
			std::chrono::milliseconds interval;
			std::function<void()> run;
			Clock::time_point next;
		};

		void handle(const WindowEvent& event);
		// The next event from the window system, with what failed in frame while it waited thrown here.
		std::optional<WindowEvent> nextEvent(std::optional<std::chrono::milliseconds> timeout);
		// What a step does after the events: runs posted work and the tasks that are due, then updates and draws every
		// window that needs it. begin is when the frame began, for its times.
		void work(Clock::time_point begin);
		// A step's work while its window system waits in an event loop of the OS's own (WindowSystem::onWaiting).
		void frame();
		// Puts the window last in m_focusOrder, the most recently focused.
		void focus(WindowId id);
		// Hands a drag that left the window to the window system, if onDragOut's handler wants that.
		void dragOut(Window& window, Point at);
		// Ends the drag in the context it started in, dropped where event says, or nowhere.
		void endDrag(const WindowEvent& event);
		void refresh(Window& window);
		void draw(Window& window);
		void update(Window& window); // its context, with the afterUpdate tasks
		// When the window needs updating next, also for updates its context requested since it was drawn, e.g. by an
		// element that changed (Rml::Context::RequestNextUpdate).
		static Clock::time_point nextUpdate(const Window& window, Clock::time_point now);

		WindowSystem& m_windows;
		Renderer& m_renderer;
		std::map<WindowId, std::unique_ptr<Window>> m_open;
		// The open windows in the order they last had the keyboard focus, the most recent last: the order dropTarget
		// takes for the topmost window.
		std::vector<WindowId> m_focusOrder;
		float m_uiScale = 1.0F;
		std::string m_theme;
		std::function<std::string(const std::string& own, bool main)> m_composeTitle;
		bool m_running = true;
		bool m_displayLost = false; // drawing or closing a window could wait forever for the server that is gone
		bool m_stepping = false;
		std::exception_ptr m_frameFailed; // what frame threw, for the step around it
		struct OpenFileDialog
		{
			FileDialog dialog;
			std::function<void(const FileDialogResult&)> done;
		};
		std::map<uint64_t, OpenFileDialog> m_dialogs; // open file dialogs by id
		bool m_osFileDialogs = true;
		uint64_t m_nextDialog = 1;
		std::vector<Task> m_tasks;
		struct Posted
		{
			std::function<void()> run;
			bool drawsAll; // every window, as posted work does unless it was posted quietly
		};
		std::mutex m_postedMutex; // guards m_posted, which other threads add to
		std::vector<Posted> m_posted;
		std::vector<std::function<bool()>> m_stepTasks;
		std::vector<std::function<bool(Window&)>> m_afterUpdate;
		std::vector<std::function<void(const std::map<WindowId, Moved>&)>> m_displaysChanged;
		Clock::time_point m_nextFrame = Clock::time_point::max(); // when a step task that follows values runs again
		std::function<void(Window&, const KeyPress&)> m_unusedKey;
		std::function<void(Window&)> m_input;
		std::function<void(Window&, const KeyPress&)> m_keyReleased;
		std::function<void()> m_inputHandled;
		std::function<void(Window&)> m_closeRequest;
		std::function<void(float, float)> m_uiScaleChanged;
		std::function<void(Window&)> m_quitRequest;
		std::function<void(Window&)> m_signalQuit;
		std::function<void(Window&)> m_menuBarToggled;
		std::function<void()> m_keymapChanged;
		std::optional<SystemMenuBar> m_systemMenuBar;
		std::function<bool(Window&)> m_dragOut;
		// A drag that the window system carries between the windows.
		struct Drag
		{
			WindowId source = 0;
			Point out;           // where it left the window, in its pixels: outside
			WindowId target = 0; // the window it is being dropped on
			Point dropped;       // where, in that window's pixels
		};
		std::optional<Drag> m_drag;
		FrameTimes m_frameTimes;
		double m_updating = 0.0; // milliseconds that update() took in this step
		std::function<void(WindowId)> m_raise;
	};
}
