// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"
#include "ui/accessibility.h"
#include "ui/renderer.h"
#include "ui/shell.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// UI automation (#58): reads the UI back and drives it as a user would, for MCP clients (app/uitools.h), the C++ test
// harness (#59) and Lua (#208). docs/features/ui-automation.md describes it.
namespace gnubase::ui
{
	// Where the mouse goes: the centre of the element that a selector matches (the index-th match), or a point in the
	// window's pixels. A hidden centre is scrolled into view first, or rejected if it stays hidden. Neither means where
	// the mouse is.
	struct Target
	{
		std::string selector;
		int index = 0;
		std::optional<Point> point;

		bool empty() const { return selector.empty() && !point; }
	};

	enum class MouseButton : uint8_t
	{
		Left,
		Right,
		Middle,
	};

	// What key does with a key: press and release it, or only press it (down) or release it (up), e.g. to hold
	// Forward, which winds while its key is down; repeat is one of the OS's key repeats of a key held down (#2109).
	enum class KeyAction : uint8_t
	{
		Press,
		Down,
		Up,
		Repeat,
	};

	// Reads windows, documents and elements as JSON and injects input into a window's RmlUi context, the way the
	// window system delivers the user's. Coordinates and boxes are in the window's pixels, as in its screenshots. A
	// window that isn't given is the main window. After each input, the shell's input handler runs
	// (Shell::onInputHandled). Call every function on the UI thread (onUiThread runs them from
	// others); they throw std::invalid_argument or std::runtime_error, saying why, for what they can't do. There is one
	// mouse: a button that press holds in one window can't be pressed, released, clicked or dragged in another, which
	// throws before any input.
	class Automation
	{
	public:
		explicit Automation(Shell& shell) : m_shell(shell) {}

		// {"windows": [...]}: each window's id, whether it's the main window, its pixel size, its dp ratio and its
		// documents (title, source, visible, modal) and heldButtons, the names of the buttons that press holds there
		// ("left", "right", "middle"); and "cursor", the mouse pointer the style sheets name for the element under the
		// mouse (ui/cursors.h), empty for the OS's arrow.
		engine::Json windows();

		// How long the shell's last frames took (Shell::frameTimes, #3177): count, the frames since the start or since
		// clear, and of the last FrameTimes::g_kept ones the median, the 95th percentile and the maximum, in
		// milliseconds, of the period from frame to frame, the whole frame and its parts input, tasks, update and
		// draw. clear forgets them after reading.
		engine::Json frames(bool clear);

		// {"elements": [...]}: the window's documents, or the elements the CSS selector matches in them, as trees of
		// elements with tag, id, classes, the other attributes, a form control's value, a drop-down list's options
		// (each its value, text, whether it's selected and userData when it's marked data-i18n-user), pseudo-classes
		// such as hover or checked, whether they're visible, their border box and their children, depth levels deep
		// (all if it's negative). Text is a child
		// {"text": ...}; an element whose children are left out has its text instead.
		engine::Json dom(std::optional<WindowId> window, const std::string& selector, int depth);

		// {"window": {...}}: what a screen reader gets of the window (ui/accessibility.h): its controls and texts as a
		// tree of nodes with id, role, name, value, states, box and children (#1921).
		engine::Json accessibility(std::optional<WindowId> window);

		// Does to a node of that tree, by its id, what a screen reader can: "press", "focus", "increment" or
		// "decrement". Returns an empty object; throws std::invalid_argument for a node that is gone, disabled or can't
		// do that.
		engine::Json act(std::optional<WindowId> window, uint64_t node, const std::string& action);

		// The window as it looks, or the element's border box in it. The element must be visible.
		Image screenshot(std::optional<WindowId> window, const Target& element);

		// Moves the mouse, holding the modifiers. Returns {"element": ...}, the element now under it, or null.
		engine::Json move(
			std::optional<WindowId> window, const Target& to, const std::vector<std::string>& modifiers = {});

		// Moves the mouse to the target and clicks count times, holding the modifiers ("ctrl", "shift", "alt",
		// "meta"). For a count above 1, RmlUi's clock (ui/rmlui.h) stands still from the first press to the last, so
		// that they are within the double click time however long the frames between them take; a clock that stands
		// still already stays so. Returns the element under the mouse, as move does.
		engine::Json click(std::optional<WindowId> window, const Target& target, MouseButton button, int count,
			const std::vector<std::string>& modifiers);

		// Presses the left button at from, moves to to in steps and releases it there, holding the modifiers. RmlUi's
		// clock (ui/rmlui.h) moves on by a second between the press and the first step, as if the button were held
		// that long, so that presses that become drags only after a delay do; the clock stays there, so it never goes
		// back and a click or drag right after is no double click. Returns the element under the mouse at the end.
		engine::Json drag(std::optional<WindowId> window, const Target& from, const Target& to,
			const std::vector<std::string>& modifiers = {});

		// Presses the button at the target, or where the mouse is, holding the modifiers, and keeps it down until
		// release lets it go: moves in between move the mouse with the button held, each holding modifiers of its own,
		// and other calls, such as a settings change, run while it is, e.g. halfway through a drag. Time passes as it
		// does between the calls. The window remembers the button as held (Window::heldButtons) until it goes up there,
		// also by a click, a drag or the user's own mouse. Returns the element under the mouse, as move does.
		engine::Json press(std::optional<WindowId> window, const Target& at, MouseButton button,
			const std::vector<std::string>& modifiers = {});

		// Lets go of the button that press held in the window, at the target or where the mouse is, holding the
		// modifiers. Returns the element under the mouse, as move does.
		engine::Json release(std::optional<WindowId> window, const Target& at, MouseButton button,
			const std::vector<std::string>& modifiers = {});

		// Turns the mouse wheel by dx and dy lines (positive is right and down) at the target, or where the mouse is,
		// holding the modifiers.
		engine::Json wheel(std::optional<WindowId> window, const Target& at, float dx, float dy,
			const std::vector<std::string>& modifiers = {});

		// Drops files from elsewhere, such as the OS's file manager, on the target, as the window system delivers the
		// user's drops (ui::dropFiles). Returns the element they were dropped on, as move does.
		engine::Json drop(
			std::optional<WindowId> window, const Target& target, const std::vector<std::filesystem::path>& files);

		// Presses and releases a key with modifiers, written like "Enter", "Ctrl+S", "Mod+Z" or "Shift+Alt+F5" (keys
		// and modifiers as ui::parseKeys reads them), or only presses or releases it. A key that no element uses runs
		// its key command (ui/keycommands.h); a command that runs while its key is held stops when the key goes up,
		// whatever the modifiers then. Returns {"focus": ...}, the element with the keyboard focus, or null.
		engine::Json key(std::optional<WindowId> window, const std::string& keys, KeyAction action = KeyAction::Press);

		// Types the UTF-8 text into the element with the focus. Returns the focus, as key does. Throws while the
		// window's text input is off (WindowSystem::textInputActive), as the user's typing never arrives then.
		engine::Json text(std::optional<WindowId> window, const std::string& text);

		// Asks to close the window as its close button does (Shell::requestClose): the main window asks to quit, a
		// panel's own window docks its panel again. With quit, asks GNUbase to quit as the OS does
		// (Shell::requestQuit), which names no window. The request is posted and runs in the shell's next step, as the
		// window system's do, so that it doesn't close a window under the event handler that asked. Returns an empty
		// object.
		engine::Json close(std::optional<WindowId> window, bool quit);

		// What the Windows dialog does to a window (#163): action "activate" brings it to the front with the focus,
		// restored (Shell::raise), "minimize" minimizes it, "restore" restores it. "deactivate" makes it lose the
		// keyboard focus as the window system reports it (KeyPress::focusLost), which ends the keys and buttons held
		// there, e.g. winding (#2143). Returns an empty object; throws std::invalid_argument for another action.
		engine::Json arrange(std::optional<WindowId> window, const std::string& action);

		// The menus in the OS's menu bar (Shell::systemMenuBar): {"menus": [...]}, each menu and item with its text,
		// and an item with its key, whether it is enabled and checked, and its submenu's items; a separator is empty.
		// With a path, the texts from a menu to an item, chooses that item, as the user would; it runs in the shell's
		// next step, so the menus returned are those before. Throws std::invalid_argument if the menus are in the
		// windows only, or for an item that isn't there, is disabled or has a submenu.
		engine::Json menuBar(const std::vector<std::string>& path);

	private:
		// The window, or the main window.
		Window& resolve(std::optional<WindowId> window);

		Shell& m_shell;
		Accessibility m_accessibility;
	};

	// Runs task on the UI thread through Shell::postQuietly and returns what it returned, or throws what it threw: it
	// draws only the windows it changes, so reads draw none and input only the window it goes to (#745). Throws
	// std::runtime_error if the UI thread doesn't run it within the timeout, or if the shell quits first. The task may
	// still run after a timeout, so it must not refer to the caller's variables: capture them by value.
	template <typename Task> auto onUiThread(Shell& shell, Task task, std::chrono::milliseconds timeout)
	{
		using Result = decltype(task());
		auto job = std::make_shared<std::packaged_task<Result()>>(std::move(task));
		std::future<Result> result = job->get_future();
		// Dropped unrun, the job breaks the promise. Once run, the UI thread lets go of it at once rather than at the
		// end of its step: what the task threw is shared with the caller through the exception's own reference count,
		// which ThreadSanitizer doesn't see, so the caller is left the last one to hold it.
		shell.postQuietly(
			[job = std::move(job)]() mutable
			{
				(*job)();
				job = nullptr;
			});
		if (result.wait_for(timeout) != std::future_status::ready)
			throw std::runtime_error("the UI didn't answer within " + std::to_string(timeout.count()) + " ms");
		try
		{
			return result.get();
		}
		catch (const std::future_error&)
		{
			throw std::runtime_error("the UI closed before it could answer");
		}
	}
}
