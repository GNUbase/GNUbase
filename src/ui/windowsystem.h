// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/displays.h"

#include <RmlUi/Core/Header.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/Types.h>

#include <RmlUi/Core/TextInputHandler.h> // needs Header.h and Types.h above

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// What the shell needs from the operating system's windowing: monitors, top-level windows and their events. SDL3
// provides it in the app (SdlWindowSystem); tests use a fake one with any monitors they like.
namespace gnubase::ui
{
	using WindowId = uint32_t;

	struct WindowSpec
	{
		std::string title = "Kuhbeat";
		Size size{1280, 800};       // in dp, on the primary monitor at the UI scale; used if bounds is empty
		std::optional<Rect> bounds; // where to open it, e.g. from a workspace (#163); centred on the primary otherwise
		bool hidden = false;        // tests and offscreen screenshots
		bool place = true;          // false keeps bounds as they are, also where no monitor is reachable
		bool borderless = false;    // no title bar or borders, e.g. the plugin editor's header
		bool utility = false;       // a tool window, not listed in the task bar
		bool focusable = true;      // false: clicks don't take the keyboard focus, e.g. the plugin editor's header
		// In the layer of the plugin editors' frames, which the plugin hosts keep in front (#69): topmost while GNUbase
		// or one of its plugin hosts is the active application, otherwise right behind the active one's window, and put
		// away while every window GNUbase shows is minimized. On macOS it is put away while another application is the
		// active one, and on Linux it belongs to the window the user was in last. For a header glued to a frame.
		bool frameLayer = false;
	};

	// What became of a window in the layer of the plugin editors' frames (WindowSpec::frameLayer): whether it is among
	// the topmost windows now, and whether it is put away because every window GNUbase shows is minimized.
	struct FrameLayerState
	{
		bool topmost = false;
		bool putAway = false;
	};

	// A key pressed with the modifiers held, as RmlUi has them: Rml::Input::KeyModifier flags. Two compare by key and
	// modifiers.
	struct KeyPress
	{
		Rml::Input::KeyIdentifier key = Rml::Input::KI_UNKNOWN;
		int modifiers = 0;
		// The physical key, by its place: the key a US keyboard has there, whatever the layout; KI_UNKNOWN where the
		// window system doesn't say, as for ui::Automation's keys, which count as typed on a US keyboard. Key commands
		// follow the layout, the key; the on-screen keyboard plays by place (#691).
		Rml::Input::KeyIdentifier position = Rml::Input::KI_UNKNOWN;
		// Not a key: the window lost the keyboard focus, which ends every key held. A key that RmlUi can't map, such as
		// a letter of another layout or a media key, is KI_UNKNOWN too (#569).
		bool focusLost = false;
		// One of the OS's key repeats of a key held down, after its press: only the key commands that ask for them run
		// again (UiCommand::repeats, #2109).
		bool repeat = false;

		bool operator==(const KeyPress& other) const { return key == other.key && modifiers == other.modifiers; }
		bool operator<(const KeyPress& other) const
		{
			return std::make_pair(key, modifiers) < std::make_pair(other.key, other.modifiers);
		}
	};

	// A key of a plugin editor's key event as a key press for the key commands: scancode is the USB HID keyboard
	// usage SDL uses, character the Unicode character the key produced (0 for none), modifiers RmlUi's KeyModifier
	// flags and repeat one of the OS's key repeats. The key follows a character that has a key of its own, except for
	// keypad keys, which keep their keypad key; otherwise it is the physical key. position is always the physical key.
	KeyPress editorKeyPress(uint32_t scancode, uint32_t character, int modifiers, bool repeat);

	enum class WindowEventKind : uint8_t
	{
		CloseRequested,   // the user wants to close the window
		Moved,            // its position changed
		Resized,          // its size in pixels changed
		ScaleChanged,     // its display scale changed, e.g. it moved to a monitor with another scale
		Exposed,          // it needs to be drawn again
		Input,            // mouse, keyboard or touch input went to its RmlUi context
		DisplaysChanged,  // a monitor was connected, disconnected, moved or changed its scale
		Quit,             // the application should quit, e.g. Cmd+Q or the last window closed by the OS
		SignalQuit,       // SIGINT or SIGTERM: quit after an auto save, without asking
		DisplayLost,      // the display server is gone, and every window with it: the same, and draw no more
		FilesDropped,     // files were dragged from elsewhere and dropped on the window
		FileDialogClosed, // a file dialog was answered, cancelled or failed
		Wake,             // another thread asked the UI thread to wake up (wake), e.g. for work it posted
		MenuBarToggled,   // the user picked Show Menu Bar in its title bar's context menu (setMenuBarShown)
		KeymapChanged,    // the keyboard layout changed, and with it what keyLabel gives
		DragMoved,        // the drag that beginDrag started is over the window
		DragDropped,      // it was dropped on the window
		DragEnded,        // it is over, dropped or not: sent to the window it started in, after DragDropped
	};

	struct WindowEvent
	{
		WindowEvent(WindowEventKind kind, WindowId window = 0) : kind(kind), window(window) {}

		WindowEventKind kind = WindowEventKind::Exposed;
		WindowId window = 0;                      // zero for DisplaysChanged, Quit, FileDialogClosed and KeymapChanged
		Point position;                           // FilesDropped, DragMoved, DragDropped: where, in the window's pixels
		std::vector<std::filesystem::path> files; // FilesDropped: the files; FileDialogClosed: what the user chose
		uint64_t dialog = 0;                      // FileDialogClosed: the id showFileDialog was given
		std::string error;                        // FileDialogClosed: why the dialog failed; empty if it didn't
		std::optional<KeyPress> key;              // Input: a key pressed that no element used, for key commands
		std::optional<KeyPress> keyUp;            // Input: a key released, or focusLost
		std::optional<int> buttonDown;            // Input: a mouse button that went down, by RmlUi's index
		std::optional<int> buttonUp;              // Input: a mouse button that went up, by RmlUi's index
		std::optional<Point> draggedOut; // Input: where the mouse is outside the window with the left button held
		std::string payload;             // DragDropped: what beginDrag was given
		int modifiers = 0;               // DragMoved, DragDropped: those held, Rml::Input::KeyModifier flags
	};

	enum class FileDialogKind : uint8_t
	{
		Open,   // choose existing files
		Save,   // choose a file name to save to
		Folder, // choose a folder
	};

	struct FileFilter
	{
		std::string name;       // e.g. "Audio files"
		std::string extensions; // e.g. "wav;aif;aiff;flac", or "*" for all files
	};

	struct FileDialog
	{
		FileDialogKind kind = FileDialogKind::Open;
		std::string title;               // empty for the OS's own
		std::vector<FileFilter> filters; // Open and Save; the first is selected
		std::filesystem::path location;  // the folder to start in, or for Save the file name to suggest
		bool many = false;               // Open: the user may choose several files
		WindowId parent = 0;             // the window the dialog belongs to, if the OS supports that
	};

	// An item of a menu in the OS's menu bar.
	struct SystemMenuItem
	{
		std::string text; // empty for a separator
		std::optional<KeyPress> key;
		bool enabled = true;
		bool checked = false;
		std::vector<SystemMenuItem> items; // its submenu's
		std::function<void()> choose;      // what choosing it does; empty for a separator and a submenu's item
	};

	// The menus for the OS's menu bar (macOS, reference manual p. 55). Both it and choose run on the UI thread, while
	// the window system handles the OS's events, so choose leaves the work to the shell's next step (Shell::post).
	struct SystemMenuBar
	{
		struct Menu
		{
			std::string id;
			std::string title;
		};
		// From left to right. The first is the application menu, which the OS names: its items are Preferences and
		// Quit, and the window system adds the OS's own, such as Hide.
		std::vector<Menu> menus;
		// A menu's items as they are now, asked for each time it opens.
		std::function<std::vector<SystemMenuItem>(const std::string& menu)> items;
	};

	// A mouse pointer's picture at a display scale: 8-bit RGBA, not premultiplied, top row first, with the point it
	// points with in its pixels.
	struct CursorImage
	{
		float scale = 1.0F;
		int width = 0;
		int height = 0;
		std::vector<uint8_t> pixels; // width * height * 4 bytes
		Point hotspot;
	};

	// The CSS names of the OS's own pointers that the window systems show.
	inline constexpr std::array<const char*, 11> g_systemCursors = {"crosshair", "ew-resize", "move", "nesw-resize",
		"not-allowed", "ns-resize", "nwse-resize", "pointer", "progress", "text", "wait"};

	// A mouse pointer as the style sheets name it with RmlUi's cursor property (ui/cursors.h): the OS's arrow for no
	// name, one of the OS's own by its CSS name (g_systemCursors), or GNUbase's own with its pictures.
	struct Cursor
	{
		std::string name;
		std::vector<CursorImage> images; // by scale, the first at 1; empty for the OS's pointers
	};

	class WindowSystem
	{
	public:
		virtual ~WindowSystem() = default;

		// The connected monitors, the primary one first.
		virtual std::vector<Display> displays() const = 0;

		// Opens a window where spec says. Throws std::runtime_error if it can't.
		virtual WindowId createWindow(const WindowSpec& spec) = 0;
		virtual void destroyWindow(WindowId window) = 0;

		// The window's title, in its title bar and the task bar, in place of the one it was opened with.
		virtual void setTitle(WindowId window, const std::string& title) = 0;

		virtual Rect bounds(WindowId window) const = 0;
		virtual void setBounds(WindowId window, const Rect& bounds) = 0;
		// Whether bounds() gives each window's position on the desktop, comparable between windows. False on native
		// Wayland, where the compositor doesn't tell an application where its windows are, so pointer positions can't
		// be mapped from one window to another through it.
		virtual bool windowPositionsKnown() const = 0;
		// Hands a drag with the left button held in the window over to the window system's drag-and-drop, which tells
		// the window under the mouse where the mouse is in it, so drags between GNUbase's windows need no window
		// positions. Until DragEnded, the window's context gets neither the mouse nor the button going up; DragMoved
		// and DragDropped say where the drag is. Other applications can't take the payload. False if it can't, as
		// everywhere but on native Wayland.
		virtual bool beginDrag(WindowId window, const std::string& payload) = 0;

		// Brings the window in front of the others with the keyboard focus, restoring it first if it is minimized. The
		// OS may refuse the focus, e.g. to an application that isn't active. A hidden window stays hidden.
		virtual void raise(WindowId window) = 0;
		// Minimizes the window, and restores it if it is minimized, for the Windows dialog (#163). A hidden window
		// stays hidden.
		virtual void minimize(WindowId window) = 0;
		virtual void restore(WindowId window) = 0;
		// Whether the window is maximized, and maximizing it or giving it its normal bounds again, for the workspaces
		// (#163). bounds are the maximized ones while it is.
		virtual bool maximized(WindowId window) const = 0;
		virtual void setMaximized(WindowId window, bool maximized) = 0;

		// Whether an area of the desktop that lies over the window can't be seen: the window is minimized, another of
		// GNUbase's windows is in front of it there, or on macOS the window is on a space that doesn't show. For what
		// other processes show over a window, such as a docked plugin editor. Only Windows and macOS tell which window
		// is in front; elsewhere only a minimized one counts. On X11 such an editor is inside the window, so it is
		// covered along with it.
		virtual bool covered(WindowId window, const Rect& area) const = 0;

		// What the layer of the plugin editors' frames did with the window (WindowSpec::frameLayer): Windows and macOS
		// tell when another application is the active one and when GNUbase's windows are minimized, as the plugin hosts
		// hear it for their frames (docs/features/plugin-editor-windows.md). Nothing on Linux, where the window manager
		// does that for the windows of a parent.
		virtual FrameLayerState frameLayer(WindowId window) const = 0;

		// The size of what the window shows, in pixels.
		virtual Size pixelSize(WindowId window) const = 0;

		// How much bigger the window's content should be than at 96 dpi: its monitor's scale, in pixels, so 2 on a
		// Retina display whether the OS counts the window's size in points or pixels.
		virtual float scale(WindowId window) const = 0;

		// The RmlUi context that the window's mouse, keyboard and touch input goes to; null for none.
		virtual void setInputTarget(WindowId window, Rml::Context* context) = 0;

		// The handler that the window's RmlUi context tells when a text field gets or loses focus: it turns the OS's
		// text input, and its input method editor (IME) for languages such as Japanese, on and off for the window.
		// Valid until the window is destroyed.
		virtual Rml::TextInputHandler* textInputHandler(WindowId window) = 0;
		// Whether the window's text input is on, i.e. whether typing reaches GNUbase while the window has the keyboard
		// focus: the OS sends no text otherwise.
		virtual bool textInputActive(WindowId window) const = 0;

		// The system clipboard, as text.
		virtual std::string clipboardText() const = 0;
		virtual void setClipboardText(const std::string& text) = 0;

		// The mouse pointer over GNUbase's windows. A name the OS doesn't have shows its arrow.
		virtual void setCursor(const Cursor& cursor) = 0;

		// Shows the OS's file dialog without waiting for it. What the user chooses, or why the dialog failed, comes
		// later as a FileDialogClosed event with the given id.
		virtual void showFileDialog(uint64_t id, const FileDialog& dialog) = 0;

		// Shows Show Menu Bar, checked while the window's menu bar shows, in the context menu of the window's title
		// bar where the OS draws it with a menu of its own: Windows' system menu (reference manual p. 55). Picking it
		// sends MenuBarToggled. Nothing elsewhere.
		virtual void setMenuBarShown(WindowId window, bool shown) = 0;

		// Whether the OS has a menu bar for GNUbase's menus outside its windows (macOS), and showing them there. The
		// keys that the items show run through the key commands, so the menu bar takes one only while none of GNUbase's
		// windows has the keyboard, and only the application menu's while one of the OS's has it, such as a file
		// dialog. setSystemMenuBar does nothing without such a menu bar.
		virtual bool hasSystemMenuBar() const = 0;
		virtual void setSystemMenuBar(const SystemMenuBar& menuBar) = 0;
		// The window with the keyboard focus, or 0.
		virtual WindowId focusedWindow() const = 0;
		// The handle by which windows of other processes can name this one, to stay in front of it: only on native
		// Wayland (xdg-foreign), and empty until the compositor has given it. Elsewhere they find it themselves.
		virtual std::string exportedHandle(WindowId /*window*/) const { return {}; }
		// The window's X11 id, for windows of other processes to go into, such as a docked plugin editor: 0 on other
		// window systems.
		virtual uint64_t x11Window(WindowId /*window*/) const { return 0; }

		// What the keyboard layout has at a physical key's place (KeyPress::position), as its label: "Z" on a US
		// layout, "Y" on a German one. Empty if the window system doesn't know.
		virtual std::string keyLabel(Rml::Input::KeyIdentifier position) const = 0;

		// The next event, waiting up to timeout for one; without timeout, until one arrives. Input events are
		// delivered to the window's input target before they are reported.
		virtual std::optional<WindowEvent> nextEvent(std::optional<std::chrono::milliseconds> timeout) = 0;

		// Runs handler about once a frame while nextEvent waits in an event loop of the OS's own, which returns only
		// when the user is done: on macOS while a menu of the menu bar is open or a window is moved or resized, on
		// Windows while a window is moved or resized or its title bar's menu is open. The handler runs on the UI
		// thread, never inside itself or while nextEvent hands input to a context, and must not throw, as the OS calls
		// it. nextEvent returns soon after the loop ends, with a Wake event if there is no other.
		virtual void onWaiting(std::function<void()> handler) = 0;

		// Makes nextEvent return a Wake event soon, also while it waits. Safe to call from any thread.
		virtual void wake() = 0;
	};
}
