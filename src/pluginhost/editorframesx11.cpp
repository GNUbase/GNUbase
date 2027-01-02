// SPDX-License-Identifier: GPL-3.0-or-later
// The frames on Linux (docs/features/plugin-editor-windows.md): X11 windows that are transient for a window of
// GNUbase's, so that the window manager keeps them in front of it, or children of one while they are docked there.
// Those on Wayland are in waylandframes.cpp.
#include "pluginhost/editorframes.h"

#include "platform/log.h"
#include "pluginhost/keyusages.h"
#include "pluginhost/waylandframes.h"

#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XInput2.h>
#include <X11/keysym.h>
#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace gnubase::pluginhost
{
	namespace
	{
		using plugin::WindowApi;
		using plugin::WindowHandle;
		using plugin::remote::EditorFrame;
		using plugin::remote::EditorFrameListener;
		using plugin::remote::FloatingEditor;

		constexpr int g_nowhere = -32000; // left of and above every monitor
		constexpr int g_maxEvents = 1000; // per pump, so that a flood can't keep the host from serving
		constexpr uint32_t g_maxSize = 32767;
		constexpr long g_frameEvents = StructureNotifyMask | SubstructureNotifyMask | FocusChangeMask |
			PropertyChangeMask | KeyPressMask | KeyReleaseMask;
		// The XEmbed protocol's messages to an embedded view, and the one from it.
		constexpr long g_embeddedNotify = 0;
		constexpr long g_windowActivate = 1;
		constexpr long g_windowDeactivate = 2;
		constexpr long g_requestFocus = 3;
		constexpr long g_focusIn = 4;
		constexpr long g_focusOut = 5;

		// libX11, libXcomposite and libXi. They are loaded when the first editor opens, so that a host process starts
		// and GNUbase builds a 32-bit one where they are missing.
		struct X11Library
		{
			decltype(&XChangeProperty) changeProperty = nullptr;
			decltype(&XCloseDisplay) closeDisplay = nullptr;
			decltype(&XCreateWindow) createWindow = nullptr;
			decltype(&XDeleteProperty) deleteProperty = nullptr;
			decltype(&XDestroyWindow) destroyWindow = nullptr;
			decltype(&XFlush) flush = nullptr;
			decltype(&XFree) free = nullptr;
			decltype(&XFreeEventData) freeEventData = nullptr;
			decltype(&XFreePixmap) freePixmap = nullptr;
			decltype(&XGetDefault) getDefault = nullptr;
			decltype(&XGetEventData) getEventData = nullptr;
			decltype(&XGetImage) getImage = nullptr;
			decltype(&XGetWindowAttributes) getWindowAttributes = nullptr;
			decltype(&XGetWindowProperty) getWindowProperty = nullptr;
			decltype(&XInitThreads) initThreads = nullptr;
			decltype(&XInternAtom) internAtom = nullptr;
			decltype(&XkbKeycodeToKeysym) keycodeToKeysym = nullptr;
			decltype(&XMapRaised) mapRaised = nullptr;
			decltype(&XMapWindow) mapWindow = nullptr;
			decltype(&XNextEvent) nextEvent = nullptr;
			decltype(&XOpenDisplay) openDisplay = nullptr;
			decltype(&XPending) pending = nullptr;
			decltype(&XMoveResizeWindow) moveResizeWindow = nullptr;
			decltype(&XQueryExtension) queryExtension = nullptr;
			decltype(&XQueryPointer) queryPointer = nullptr;
			decltype(&XQueryTree) queryTree = nullptr;
			decltype(&XReparentWindow) reparentWindow = nullptr;
			decltype(&XResizeWindow) resizeWindow = nullptr;
			decltype(&XSelectInput) selectInput = nullptr;
			decltype(&XSendEvent) sendEvent = nullptr;
			decltype(&XSetClassHint) setClassHint = nullptr;
			decltype(&XkbSetDetectableAutoRepeat) setDetectableAutoRepeat = nullptr;
			decltype(&XSetErrorHandler) setErrorHandler = nullptr;
			decltype(&XSetInputFocus) setInputFocus = nullptr;
			decltype(&XSetTransientForHint) setTransientForHint = nullptr;
			decltype(&XSetWMHints) setWmHints = nullptr;
			decltype(&XSetWMNormalHints) setWmNormalHints = nullptr;
			decltype(&XSetWMProtocols) setWmProtocols = nullptr;
			decltype(&XStoreName) storeName = nullptr;
			decltype(&XSync) sync = nullptr;
			decltype(&XTranslateCoordinates) translateCoordinates = nullptr;
			decltype(&XUnmapWindow) unmapWindow = nullptr;
			decltype(&XWithdrawWindow) withdrawWindow = nullptr;

			// libXcomposite, which only pictures need; null without it. Declared here, as its header isn't needed
			// otherwise.
			Bool (*queryComposite)(Display*, int*, int*) = nullptr;
			void (*redirectWindow)(Display*, Window, int) = nullptr;
			Pixmap (*nameWindowPixmap)(Display*, Window) = nullptr;

			// libXi, which tells of presses in the plugins' views; null without it.
			decltype(&XIQueryVersion) queryInput = nullptr;
			decltype(&XISelectEvents) selectInputEvents = nullptr;

			bool load()
			{
				void* const x11 = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
				if (x11 == nullptr)
					return false;
				const bool loaded = symbol(x11, changeProperty, "XChangeProperty") &&
					symbol(x11, closeDisplay, "XCloseDisplay") && symbol(x11, createWindow, "XCreateWindow") &&
					symbol(x11, deleteProperty, "XDeleteProperty") && symbol(x11, destroyWindow, "XDestroyWindow") &&
					symbol(x11, flush, "XFlush") && symbol(x11, free, "XFree") &&
					symbol(x11, freeEventData, "XFreeEventData") && symbol(x11, getEventData, "XGetEventData") &&
					symbol(x11, queryExtension, "XQueryExtension") && symbol(x11, queryPointer, "XQueryPointer") &&
					symbol(x11, freePixmap, "XFreePixmap") && symbol(x11, getDefault, "XGetDefault") &&
					symbol(x11, getImage, "XGetImage") && symbol(x11, getWindowAttributes, "XGetWindowAttributes") &&
					symbol(x11, getWindowProperty, "XGetWindowProperty") && symbol(x11, initThreads, "XInitThreads") &&
					symbol(x11, internAtom, "XInternAtom") && symbol(x11, keycodeToKeysym, "XkbKeycodeToKeysym") &&
					symbol(x11, mapRaised, "XMapRaised") && symbol(x11, mapWindow, "XMapWindow") &&
					symbol(x11, nextEvent, "XNextEvent") && symbol(x11, openDisplay, "XOpenDisplay") &&
					symbol(x11, pending, "XPending") && symbol(x11, moveResizeWindow, "XMoveResizeWindow") &&
					symbol(x11, queryTree, "XQueryTree") && symbol(x11, reparentWindow, "XReparentWindow") &&
					symbol(x11, translateCoordinates, "XTranslateCoordinates") &&
					symbol(x11, resizeWindow, "XResizeWindow") && symbol(x11, selectInput, "XSelectInput") &&
					symbol(x11, sendEvent, "XSendEvent") && symbol(x11, setClassHint, "XSetClassHint") &&
					symbol(x11, setDetectableAutoRepeat, "XkbSetDetectableAutoRepeat") &&
					symbol(x11, setErrorHandler, "XSetErrorHandler") && symbol(x11, setInputFocus, "XSetInputFocus") &&
					symbol(x11, setTransientForHint, "XSetTransientForHint") &&
					symbol(x11, setWmHints, "XSetWMHints") && symbol(x11, setWmNormalHints, "XSetWMNormalHints") &&
					symbol(x11, setWmProtocols, "XSetWMProtocols") && symbol(x11, storeName, "XStoreName") &&
					symbol(x11, sync, "XSync") && symbol(x11, unmapWindow, "XUnmapWindow") &&
					symbol(x11, withdrawWindow, "XWithdrawWindow");
				if (!loaded)
					return false;
				void* const composite = dlopen("libXcomposite.so.1", RTLD_NOW | RTLD_LOCAL);
				if (composite != nullptr &&
					(!symbol(composite, redirectWindow, "XCompositeRedirectWindow") ||
						!symbol(composite, nameWindowPixmap, "XCompositeNameWindowPixmap") ||
						!symbol(composite, queryComposite, "XCompositeQueryExtension")))
					queryComposite = nullptr;
				void* const input = dlopen("libXi.so.6", RTLD_NOW | RTLD_LOCAL);
				if (input != nullptr &&
					(!symbol(input, queryInput, "XIQueryVersion") ||
						!symbol(input, selectInputEvents, "XISelectEvents")))
					queryInput = nullptr;
				return true;
			}

		private:
			template <typename Function> static bool symbol(void* library, Function& function, const char* name)
			{
				function = reinterpret_cast<Function>(dlsym(library, name));
				return function != nullptr;
			}
		};

		struct Atoms
		{
			Atom activeWindow = None;
			Atom clientList = None;
			Atom deleteWindow = None;
			Atom embed = None;
			Atom embedInfo = None;
			Atom frameExtents = None;
			Atom name = None;
			Atom process = None;
			Atom protocols = None;
			Atom skipTaskbar = None;
			Atom state = None;
			Atom userTime = None;
			Atom utf8 = None;
		};

		class X11Frame;

		// What the frames share. The connection to the X server opens with the first editor.
		X11Library g_x;
		Atoms g_atoms;
		Display* g_display = nullptr;
		Window g_root = None;
		bool g_visible = false;
		uint32_t g_engine = 0;
		bool g_composite = false;    // the frames' content is kept for pictures
		int g_input = 0;             // the X Input Extension's number, or 0 without the presses it tells of
		Window g_owner = None;       // the window of GNUbase's that the frames stay in front of
		bool g_ownerChanged = false; // another window became the active one, or windows came or went
		std::map<Window, X11Frame*> g_frames;

		// A window's property of 32-bit values, which Xlib gives as longs; empty if it has none or is gone.
		std::vector<unsigned long> valuesOf(Window window, Atom property)
		{
			constexpr long most = 65536;
			Atom type = None;
			int format = 0;
			unsigned long count = 0;
			unsigned long left = 0;
			unsigned char* data = nullptr;
			std::vector<unsigned long> values;
			if (g_x.getWindowProperty(g_display, window, property, 0, most, False, AnyPropertyType, &type, &format,
					&count, &left, &data) == Success &&
				data != nullptr && format == 32 && count != 0)
			{
				values.resize(count);
				std::memcpy(values.data(), data, count * sizeof(unsigned long));
			}
			if (data != nullptr)
				g_x.free(data);
			return values;
		}

		// Whether a window that still exists is one of GNUbase's: SDL names the process on each.
		bool isEngines(Window window)
		{
			if (window == None)
				return false;
			const std::vector<unsigned long> process = valuesOf(window, g_atoms.process);
			return !process.empty() && process.front() == g_engine;
		}

		// The windows at the mouse pointer, from the root window to the innermost one.
		std::vector<Window> windowsAtPointer()
		{
			std::vector<Window> windows;
			for (Window next = g_root; next != None;)
			{
				windows.push_back(next);
				Window root = None;
				Window child = None;
				int x = 0;
				int y = 0;
				unsigned int buttons = 0;
				if (g_x.queryPointer(g_display, next, &root, &child, &x, &y, &x, &y, &buttons) == 0)
					break; // on another screen
				next = child;
			}
			return windows;
		}

		// GNUbase's window that is the active one or was it last; else its first one, or none, e.g. while GNUbase runs
		// natively on Wayland.
		Window findOwner()
		{
			if (const std::vector<unsigned long> active = valuesOf(g_root, g_atoms.activeWindow);
				!active.empty() && isEngines(active.front()))
				return active.front();
			if (isEngines(g_owner))
				return g_owner;
			for (const Window window : valuesOf(g_root, g_atoms.clientList))
				if (isEngines(window))
					return window;
			return None;
		}

		class X11Frame final : public EditorFrame
		{
		public:
			X11Frame(const std::string& title, EditorFrameListener& listener) : m_listener(listener)
			{
				// Without a window manager's hands on it, it stays where no monitor shows it.
				XSetWindowAttributes attributes = {};
				attributes.override_redirect = g_visible ? False : True;
				attributes.event_mask = g_frameEvents;
				attributes.background_pixel = 0; // black
				const int position = g_visible ? 0 : g_nowhere;
				m_window = g_x.createWindow(g_display, g_root, position, position, m_size.first, m_size.second, 0,
					CopyFromParent, InputOutput, nullptr, CWOverrideRedirect | CWEventMask | CWBackPixel, &attributes);
				g_frames[m_window] = this;
				// The server keeps its content, also what other windows or the edges of the screen cover.
				if (g_composite)
					g_x.redirectWindow(g_display, m_window, 0); // CompositeRedirectAutomatic
				describe(title);
				setHints();
				followOwner();
				// The plugin makes its view in it over a connection of its own, whose requests can overtake this one's.
				g_x.sync(g_display, False);
			}

			~X11Frame() override
			{
				g_frames.erase(m_window);
				g_x.destroyWindow(g_display, m_window);
				g_x.sync(g_display, False);
			}

			X11Frame(const X11Frame&) = delete;
			X11Frame& operator=(const X11Frame&) = delete;
			X11Frame(X11Frame&&) = delete;
			X11Frame& operator=(X11Frame&&) = delete;

			WindowHandle window() const override { return {WindowApi::X11, m_window, {}}; }

			// With the window manager's borders, once that has placed it; a docked frame has none to tell of.
			bool bounds(plugin::EditorArea& bounds) const override
			{
				XWindowAttributes attributes = {};
				Window child = None;
				if (!m_shown || m_parent != None || g_x.getWindowAttributes(g_display, m_window, &attributes) == 0 ||
					attributes.map_state != IsViewable ||
					g_x.translateCoordinates(g_display, m_window, g_root, 0, 0, &bounds.x, &bounds.y, &child) == 0)
					return false;
				bounds.width = static_cast<uint32_t>(attributes.width);
				bounds.height = static_cast<uint32_t>(attributes.height);
				// left, right, top, bottom
				if (const std::vector<unsigned long> extents = valuesOf(m_window, g_atoms.frameExtents);
					extents.size() >= 4)
				{
					bounds.x -= static_cast<int32_t>(extents[0]);
					bounds.y -= static_cast<int32_t>(extents[2]);
					bounds.width += static_cast<uint32_t>(extents[0] + extents[1]);
					bounds.height += static_cast<uint32_t>(extents[2] + extents[3]);
				}
				return bounds.width != 0 && bounds.height != 0;
			}

			// A mouse button went down somewhere, in the windows `pressed` from the outermost one.
			void pressed(const std::vector<Window>& pressed)
			{
				if (std::find(pressed.begin(), pressed.end(), m_window) != pressed.end())
					m_listener.framePressed();
			}

			void setSize(uint32_t width, uint32_t height) override
			{
				const Size size(std::clamp(width, 1U, g_maxSize), std::clamp(height, 1U, g_maxSize));
				if (size == wanted())
					return;
				m_asked.push_back(size);
				setHints();
				g_x.resizeWindow(g_display, m_window, size.first, size.second);
				g_x.flush(g_display);
			}

			void setResizable(bool resizable) override
			{
				m_resizable = resizable;
				setHints();
				g_x.flush(g_display);
			}

			void show() override
			{
				m_shown = true;
				if (m_parent != None)
				{
					g_x.mapRaised(g_display, m_window);
					g_x.sync(g_display, False);
					return;
				}
				followOwners();
				// Without taking the keyboard focus from GNUbase.
				const unsigned long never = 0;
				setProperty(g_atoms.userTime, XA_CARDINAL, 32, &never, 1);
				// It comes and goes with GNUbase's window; without one the user may need the taskbar to find it. The
				// window manager takes the state away when the window hides.
				if (g_owner != None)
					setProperty(g_atoms.state, XA_ATOM, 32, &g_atoms.skipTaskbar, 1);
				g_x.mapRaised(g_display, m_window);
				g_x.sync(g_display, False);
			}

			void hide() override
			{
				m_shown = false;
				unmap();
				g_x.sync(g_display, False);
			}

			// The frame becomes a child of GNUbase's window there. X11 ties nothing between the two processes by that,
			// and the server moves and clips the frame with the window and keeps it out of the window manager's hands.
			bool dock(const plugin::EditorArea* area, uint32_t& width, uint32_t& height) override
			{
				const Window parent = area != nullptr ? static_cast<Window>(area->window) : None;
				int x = 0;
				int y = 0;
				Window child = None;
				if (area != nullptr &&
					(parent == None ||
						g_x.translateCoordinates(g_display, g_root, parent, area->x, area->y, &x, &y, &child) == 0))
					return false;
				const Size size = area != nullptr
					? Size(std::clamp(area->width, 1U, g_maxSize), std::clamp(area->height, 1U, g_maxSize))
					: wanted();
				if (parent != m_parent)
				{
					if (area == nullptr && g_visible) // where it shows
						g_x.translateCoordinates(g_display, m_window, g_root, 0, 0, &x, &y, &child);
					else if (area == nullptr)
						x = y = g_nowhere;
					unmap();
					g_x.reparentWindow(g_display, m_window, parent != None ? parent : g_root, x, y);
					m_parent = parent;
				}
				if (size != wanted())
					m_asked.push_back(size);
				if (area != nullptr)
					g_x.moveResizeWindow(g_display, m_window, x, y, size.first, size.second);
				setHints();
				if (m_shown)
					show();
				g_x.sync(g_display, False);
				width = size.first;
				height = size.second;
				return true;
			}

			bool capture(plugin::EditorImage& image) override;

			bool appears() const override
			{
				XWindowAttributes attributes = {};
				return m_shown && g_x.getWindowAttributes(g_display, m_window, &attributes) != 0 &&
					attributes.map_state != IsViewable;
			}

			// The scale SDL gives GNUbase's windows: the one of the desktop's fonts, as X11 has none.
			double scale() const override
			{
				const char* const dpi = g_x.getDefault(g_display, "Xft", "dpi");
				const double value = dpi != nullptr ? std::strtod(dpi, nullptr) : 0.0;
				return value > 0.0 && std::isfinite(value) ? value / 96.0 : 1.0;
			}

			// Has the window manager keep it in front of the window g_owner.
			void followOwner() const
			{
				if (g_owner != None)
					g_x.setTransientForHint(g_display, m_window, g_owner);
				else
					g_x.deleteProperty(g_display, m_window, XA_WM_TRANSIENT_FOR);
			}

			// Finds the window of GNUbase's the frames stay in front of, and tells the window manager if it is another.
			static void followOwners()
			{
				g_ownerChanged = false;
				const Window owner = findOwner();
				if (owner == std::exchange(g_owner, owner))
					return;
				for (const auto& [window, frame] : g_frames)
					frame->followOwner();
				g_x.flush(g_display);
			}

			bool holds(Window view) const { return view != None && view == m_view; }

			void handle(XEvent& event)
			{
				switch (event.type)
				{
				case CreateNotify:
					embed(event.xcreatewindow.window);
					break;
				case ReparentNotify: // the view comes into the frame, or the frame into the window manager's
					if (event.xreparent.parent == m_window)
						embed(event.xreparent.window);
					else if (event.xreparent.window == m_window && m_parent != None && parentOf(m_window) == g_root)
						m_parent = None; // GNUbase put it out of a window that goes (ui/x11windows.h)
					m_moved = true;
					break;
				case DestroyNotify:
					if (event.xdestroywindow.window == m_view)
						m_view = None;
					else if (event.xdestroywindow.window == m_window)
						m_listener.frameClosed(); // with the window it was docked in
					break;
				case MapNotify:
					m_moved = true;
					break;
				case PropertyNotify:
					if (event.xproperty.window == m_view && event.xproperty.atom == g_atoms.embedInfo)
						readEmbedInfo();
					else if (event.xproperty.window == m_window && event.xproperty.atom == g_atoms.frameExtents)
						m_moved = true;
					break;
				case ConfigureNotify:
					if (event.xconfigure.window == m_window)
					{
						m_moved = true;
						sized({static_cast<uint32_t>(event.xconfigure.width),
							static_cast<uint32_t>(event.xconfigure.height)});
					}
					break;
				case FocusIn:
				case FocusOut:
					focused(event.xfocus);
					break;
				case KeyPress:
				case KeyRelease:
					key(event.xkey);
					break;
				case ClientMessage:
					message(event.xclient);
					break;
				default:
					break;
				}
			}

			// After every event that waited, so that of the sizes of a drag only the last one counts.
			void reportSize()
			{
				if (std::exchange(m_resized, false) && m_resizable)
					m_listener.frameResized(m_size.first, m_size.second);
				if (plugin::EditorArea now; std::exchange(m_moved, false) && bounds(now))
					m_listener.frameMoved(now.x, now.y, now.width, now.height);
			}

		private:
			using Size = std::pair<uint32_t, uint32_t>;

			static Window parentOf(Window window)
			{
				Window root = None;
				Window parent = None;
				Window* children = nullptr;
				unsigned int count = 0;
				if (g_x.queryTree(g_display, window, &root, &parent, &children, &count) == 0)
					return None;
				if (children != nullptr)
					g_x.free(children);
				return parent;
			}

			// Hides the window. A window manager that put it into a window of its own first puts it back on the
			// desktop, and would take it out of the one it is docked in next.
			void unmap() const
			{
				if (m_parent != None)
				{
					g_x.unmapWindow(g_display, m_window);
					return;
				}
				g_x.withdrawWindow(g_display, m_window, DefaultScreen(g_display));
				const auto patience = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
				for (Window parent = parentOf(m_window);
					parent != None && parent != g_root && std::chrono::steady_clock::now() < patience;
					parent = parentOf(m_window))
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}

			void setProperty(Atom property, Atom type, int format, const void* data, size_t count) const
			{
				g_x.changeProperty(g_display, m_window, property, type, format, PropModeReplace,
					static_cast<const unsigned char*>(data), static_cast<int>(count));
			}

			// What it says about itself to the window manager.
			void describe(const std::string& title) const
			{
				g_x.storeName(g_display, m_window, title.c_str());
				setProperty(g_atoms.name, g_atoms.utf8, 8, title.data(), title.size());
				std::string instance = "gnubase-plugin-editor";
				std::string kind = "GNUbasePluginEditor";
				XClassHint names = {};
				names.res_name = instance.data();
				names.res_class = kind.data();
				g_x.setClassHint(g_display, m_window, &names);
				const auto process = static_cast<unsigned long>(getpid());
				setProperty(g_atoms.process, XA_CARDINAL, 32, &process, 1);
				std::array<char, 256> machine{}; // which the process id is of
				if (gethostname(machine.data(), machine.size() - 1) == 0)
					setProperty(XA_WM_CLIENT_MACHINE, XA_STRING, 8, machine.data(), std::strlen(machine.data()));
				Atom closes = g_atoms.deleteWindow;
				g_x.setWmProtocols(g_display, m_window, &closes, 1);
				XWMHints hints = {};
				hints.flags = InputHint;
				hints.input = True; // it takes the focus, for its view
				g_x.setWmHints(g_display, m_window, &hints);
			}

			Size wanted() const { return m_asked.empty() ? m_size : m_asked.back(); }

			// The sizes the user can drag it to.
			void setHints() const
			{
				const Size size = wanted();
				XSizeHints hints = {};
				hints.flags = PMinSize | (m_resizable ? 0 : PMaxSize);
				hints.min_width = m_resizable ? 1 : static_cast<int>(size.first);
				hints.min_height = m_resizable ? 1 : static_cast<int>(size.second);
				hints.max_width = static_cast<int>(size.first);
				hints.max_height = static_cast<int>(size.second);
				g_x.setWmNormalHints(g_display, m_window, &hints);
			}

			// The server or the window manager gave it a size, maybe one that was asked for some requests ago.
			void sized(const Size& size)
			{
				if (size == m_size)
					return; // it moved, or the window manager refused another size
				m_size = size;
				const auto asked = std::find(m_asked.begin(), m_asked.end(), size);
				m_resized = asked == m_asked.end();
				m_asked.erase(m_asked.begin(), m_resized ? m_asked.end() : asked + 1);
			}

			// ---- The view in it, and the XEmbed protocol for one that uses it ----

			void embed(Window view)
			{
				m_view = view;
				m_embeds = false;
				g_x.selectInput(g_display, view, PropertyChangeMask);
				readEmbedInfo();
			}

			// The view of a toolkit with XEmbed says whether it wants to be shown, and waits to be told that it is
			// embedded. Others know their parent and show themselves.
			void readEmbedInfo()
			{
				constexpr unsigned long mapped = 1;
				const std::vector<unsigned long> info = valuesOf(m_view, g_atoms.embedInfo); // version, flags
				if (info.size() < 2)
					return;
				if (!std::exchange(m_embeds, true))
					tellView(g_embeddedNotify, 0, static_cast<long>(m_window));
				if ((info[1] & mapped) != 0)
					g_x.mapWindow(g_display, m_view);
				else
					g_x.unmapWindow(g_display, m_view);
				if (m_active)
					tellActive();
				g_x.flush(g_display);
			}

			void tellView(long what, long detail = 0, long data = 0) const
			{
				if (!m_embeds || m_view == None)
					return;
				XEvent event = {};
				event.xclient.type = ClientMessage;
				event.xclient.window = m_view;
				event.xclient.message_type = g_atoms.embed;
				event.xclient.format = 32;
				event.xclient.data.l[0] = CurrentTime;
				event.xclient.data.l[1] = what;
				event.xclient.data.l[2] = detail;
				event.xclient.data.l[3] = data;
				g_x.sendEvent(g_display, m_view, False, NoEventMask, &event);
			}

			void tellActive() const
			{
				tellView(m_active ? g_windowActivate : g_windowDeactivate);
				tellView(m_active ? g_focusIn : g_focusOut);
			}

			// Gives the view the focus if any program selects keys of it. Otherwise the frame keeps it: the X server
			// never passes a key on from the window with the focus to its parent.
			void focusView() const
			{
				XWindowAttributes attributes = {};
				if (m_view != None && g_x.getWindowAttributes(g_display, m_view, &attributes) != 0 &&
					(attributes.all_event_masks & (KeyPressMask | KeyReleaseMask)) != 0)
					g_x.setInputFocus(g_display, m_view, RevertToParent, CurrentTime);
				g_x.flush(g_display);
			}

			// The focus came to the frame or the view in it, or left both.
			void focused(const XFocusChangeEvent& event)
			{
				// A grab, such as a menu's, takes it only for a while. The others are about the pointer, or the focus
				// moved between the frame and the view: a view may give it back.
				if (event.mode == NotifyGrab || event.mode == NotifyUngrab || event.detail == NotifyInferior ||
					event.detail >= NotifyPointer)
					return;
				m_active = event.type == FocusIn;
				tellActive();
				if (!m_active)
					releaseKeys();
				else if (event.detail == NotifyAncestor || event.detail == NotifyNonlinear)
					focusView(); // the window manager gave it to the frame itself
				g_x.flush(g_display);
			}

			// ---- Keys: the frame has the focus while its view selects none ----

			void key(const XKeyEvent& event)
			{
				const uint32_t scancode = usageOfKeycode(event.keycode);
				if (scancode == 0)
					return;
				plugin::KeyEvent key;
				key.scancode = scancode;
				key.character = characterOf(event);
				const auto held = [&event, &key](unsigned int mask, uint32_t modifier)
				{
					if ((event.state & mask) != 0)
						key.modifiers |= modifier;
				};
				held(ShiftMask, plugin::KeyEvent::Shift);
				held(ControlMask, plugin::KeyEvent::Control);
				held(Mod1Mask, plugin::KeyEvent::Alt);
				held(Mod4Mask, plugin::KeyEvent::Command);
				key.down = event.type == KeyPress;
				if (key.down)
					key.repeat = !m_held.insert({scancode, key.character}).second;
				else if (m_held.erase(scancode) == 0)
					return; // GNUbase didn't get the press
				m_listener.frameKey(key);
			}

			// Another window gets the keys from now on, their releases too.
			void releaseKeys()
			{
				for (const auto& [scancode, character] : std::exchange(m_held, {}))
				{
					plugin::KeyEvent key;
					key.scancode = scancode;
					key.character = character;
					key.down = false;
					m_listener.frameKey(key);
				}
			}

			// The X server's codes are evdev's plus 8.
			static uint32_t usageOfKeycode(unsigned int keycode)
			{
				if (keycode < 8)
					return 0;
				const unsigned int code = keycode - 8;
				if (code >= 183 && code <= 194) // F13 to F24
					return code - 183 + 104;
				switch (code)
				{
				case 69: // Num Lock
					return 83;
				case 96: // keypad Enter
					return 88;
				case 98: // keypad /
					return 84;
				case 99: // Print Screen
					return 70;
				case 102: // Home
					return 74;
				case 103: // Up
					return 82;
				case 104: // Page Up
					return 75;
				case 105: // Left
					return 80;
				case 106: // Right
					return 79;
				case 107: // End
					return 77;
				case 108: // Down
					return 81;
				case 109: // Page Down
					return 78;
				case 110: // Insert
					return 73;
				case 111: // Delete
					return 76;
				case 119: // Pause
					return 72;
				case 127: // the menu key
					return 101;
				default: // the codes between are the modifiers on the right and keys that set 1 has no code for
					return code <= 88 ? usageOfScanCode(code) : 0;
				}
			}

			// The character on the key in its layout, whatever the modifiers make of it. Only of Latin-1 and of keysyms
			// that name a Unicode character: with the older ones for other scripts, GNUbase goes by the key's place.
			static uint32_t characterOf(const XKeyEvent& event)
			{
				const KeySym symbol = g_x.keycodeToKeysym(
					g_display, static_cast<KeyCode>(event.keycode), XkbGroupForCoreState(event.state), 0);
				if ((symbol >= 0x20 && symbol <= 0x7E) || (symbol >= 0xA0 && symbol <= 0xFF))
					return static_cast<uint32_t>(symbol);
				return symbol >= 0x01000100 && symbol <= 0x0110FFFF ? static_cast<uint32_t>(symbol - 0x01000000) : 0;
			}

			void message(const XClientMessageEvent& event)
			{
				if (event.message_type == g_atoms.protocols &&
					static_cast<Atom>(event.data.l[0]) == g_atoms.deleteWindow)
					m_listener.frameClosed();
				else if (event.message_type == g_atoms.embed && event.data.l[1] == g_requestFocus)
					focusView();
			}

			EditorFrameListener& m_listener;
			Window m_window = None;
			Window m_view = None;                // the plugin's, in the frame
			Window m_parent = None;              // GNUbase's window that it is docked in
			bool m_embeds = false;               // the view uses XEmbed
			bool m_active = false;               // the frame or its view has the keyboard focus
			bool m_shown = false;                // asked to show, which the window manager may do later
			bool m_resizable = false;            // by the user
			bool m_resized = false;              // by the user, which the listener doesn't know yet
			bool m_moved = false;                // or shown, or its borders changed: the same
			Size m_size{400, 300};               // as the server has it
			std::vector<Size> m_asked;           // for the server and the window manager, which haven't answered yet
			std::map<uint32_t, uint32_t> m_held; // the keys GNUbase got, which are down: characters by scancode
		};

		// Whether an event of the X Input Extension is a mouse button going down, not the wheel.
		bool isPress(XGenericEventCookie& event)
		{
			if (event.extension != g_input || event.evtype != XI_RawButtonPress ||
				g_x.getEventData(g_display, &event) == 0)
				return false;
			const int button = static_cast<const XIRawEvent*>(event.data)->detail;
			g_x.freeEventData(g_display, &event);
			return button < 4 || button > 7;
		}

		// Asks for the presses of every window: a view selects its own, which no one else can, and the raw events of
		// the device come besides.
		void watchPresses()
		{
			int opcode = 0;
			int event = 0;
			int error = 0;
			int major = 2;
			int minor = 1; // from which on they also come while another program has the pointer
			if (g_x.queryInput == nullptr ||
				g_x.queryExtension(g_display, "XInputExtension", &opcode, &event, &error) == 0 ||
				g_x.queryInput(g_display, &major, &minor) != Success)
				return;
			std::array<unsigned char, XIMaskLen(XI_LASTEVENT)> bits{};
			XISetMask(bits.data(), XI_RawButtonPress);
			XIEventMask mask = {};
			mask.deviceid = XIAllMasterDevices;
			mask.mask_len = static_cast<int>(bits.size());
			mask.mask = bits.data();
			if (g_x.selectInputEvents(g_display, g_root, &mask, 1) == Success)
				g_input = opcode;
		}

		// Handles the events that wait. It never destroys a frame.
		void handleEvents()
		{
			for (int i = 0; i < g_maxEvents && g_x.pending(g_display) > 0; ++i)
			{
				XEvent event = {};
				g_x.nextEvent(g_display, &event);
				if (event.type == GenericEvent)
				{
					if (isPress(event.xcookie))
					{
						const std::vector<Window> windows = windowsAtPointer();
						for (const auto& [window, frame] : g_frames)
							frame->pressed(windows);
					}
					continue;
				}
				if (event.xany.window == g_root)
				{
					if (event.type == PropertyNotify &&
						(event.xproperty.atom == g_atoms.activeWindow || event.xproperty.atom == g_atoms.clientList))
						g_ownerChanged = true;
					continue;
				}
				for (const auto& [window, frame] : g_frames)
				{
					if (window == event.xany.window || frame->holds(event.xany.window))
					{
						frame->handle(event);
						break;
					}
				}
			}
			for (const auto& [window, frame] : g_frames)
				frame->reportSize();
			if (g_ownerChanged)
				X11Frame::followOwners();
		}

		bool X11Frame::capture(plugin::EditorImage& image)
		{
			handleEvents(); // a view that uses XEmbed may wait for the frame to show it
			g_x.sync(g_display, False);
			XWindowAttributes attributes = {};
			if (!g_composite || g_x.getWindowAttributes(g_display, m_window, &attributes) == 0 ||
				attributes.map_state != IsViewable)
				return false;
			// Only screens with 8 bits per color, not those with 10.
			const Visual& visual = *attributes.visual;
			if (visual.red_mask != 0xFF0000 || visual.green_mask != 0xFF00 || visual.blue_mask != 0xFF)
				return false;
			const Pixmap content = g_x.nameWindowPixmap(g_display, m_window);
			const auto width = static_cast<unsigned int>(attributes.width);
			const auto height = static_cast<unsigned int>(attributes.height);
			XImage* const picture = g_x.getImage(g_display, content, 0, 0, width, height, AllPlanes, ZPixmap);
			g_x.freePixmap(g_display, content);
			if (picture == nullptr)
				return false;
			image.width = width;
			image.height = height;
			image.pixels.clear();
			image.pixels.reserve(size_t{width} * height * 4);
			for (int y = 0; y < picture->height; ++y)
			{
				for (int x = 0; x < picture->width; ++x)
				{
					const unsigned long pixel = XGetPixel(picture, x, y);
					for (const unsigned int shift : {16U, 8U, 0U})
						image.pixels.push_back(static_cast<uint8_t>((pixel >> shift) & 0xFF));
					image.pixels.push_back(255);
				}
			}
			XDestroyImage(picture);
			return true;
		}

		// A floating editor makes its windows itself; the plugin gets GNUbase's window as their owner.
		class X11Floating final : public FloatingEditor
		{
		public:
			void created() override {}
			void beforeShow() override { X11Frame::followOwners(); }
			void shown() override {}
			WindowHandle owner() const override { return {WindowApi::X11, g_owner, {}}; }
		};

		// Xlib's own handler ends the process, for example when a plugin's view or GNUbase's window went just before a
		// request about it. This one is for the plugins' connections too, unless they set theirs.
		int noteError(Display* /*display*/, XErrorEvent* error)
		{
			logging::debug("X11 error {} of request {}", static_cast<int>(error->error_code),
				static_cast<int>(error->request_code));
			return 0;
		}

		// Connects to the X server unless it is already; false if there is none.
		bool connect()
		{
			if (g_display != nullptr)
				return true;
			static const bool loaded = g_x.load();
			if (!loaded)
			{
				logging::warning("Cannot load libX11 for the plugins' editors");
				return false;
			}
			g_x.initThreads(); // plugins use Xlib on other threads; from version 1.8 on it does this itself
			g_display = g_x.openDisplay(nullptr);
			if (g_display == nullptr)
			{
				logging::warning("Cannot connect to the X server for the plugins' editors");
				return false;
			}
			g_x.setErrorHandler(&noteError);
			g_root = DefaultRootWindow(g_display);
			const auto atom = [](const char* name) { return g_x.internAtom(g_display, name, False); };
			g_atoms.activeWindow = atom("_NET_ACTIVE_WINDOW");
			g_atoms.clientList = atom("_NET_CLIENT_LIST");
			g_atoms.deleteWindow = atom("WM_DELETE_WINDOW");
			g_atoms.embed = atom("_XEMBED");
			g_atoms.embedInfo = atom("_XEMBED_INFO");
			g_atoms.frameExtents = atom("_NET_FRAME_EXTENTS");
			g_atoms.name = atom("_NET_WM_NAME");
			g_atoms.process = atom("_NET_WM_PID");
			g_atoms.protocols = atom("WM_PROTOCOLS");
			g_atoms.skipTaskbar = atom("_NET_WM_STATE_SKIP_TASKBAR");
			g_atoms.state = atom("_NET_WM_STATE");
			g_atoms.userTime = atom("_NET_WM_USER_TIME");
			g_atoms.utf8 = atom("UTF8_STRING");
			int event = 0;
			int error = 0;
			g_composite = g_x.queryComposite != nullptr && g_x.queryComposite(g_display, &event, &error) != 0;
			g_x.setDetectableAutoRepeat(g_display, True, nullptr); // a held key repeats its press only
			g_x.selectInput(g_display, g_root, PropertyChangeMask);
			watchPresses();
			g_owner = findOwner();
			return true;
		}
	}

	EditorFrames::EditorFrames(bool visible, uint32_t engine, const std::function<void()>& /*serve*/)
	{
		g_visible = visible;
		g_engine = engine;
		// A headless run without an X server goes without frames; the user's editors fail to open then.
		if (!visible && std::getenv("DISPLAY") == nullptr)
			return;
		m_factory = [](WindowApi api, const std::string& title,
						EditorFrameListener& listener) -> std::unique_ptr<EditorFrame>
		{
			if (api == WindowApi::Wayland)
				return g_visible ? wayland::makeFrame(title, listener) : nullptr;
			if (api != WindowApi::X11 || !connect())
				return nullptr;
			return std::make_unique<X11Frame>(title, listener);
		};
		m_floatingFactory = [](WindowApi api, EditorFrameListener& /*listener*/) -> std::unique_ptr<FloatingEditor>
		{
			if (api != WindowApi::X11 || !connect())
				return nullptr;
			return std::make_unique<X11Floating>();
		};
	}

	EditorFrames::~EditorFrames()
	{
		if (g_display != nullptr)
			g_x.closeDisplay(std::exchange(g_display, nullptr));
		g_owner = None;
		wayland::disconnect();
	}

	void EditorFrames::pump(const std::function<void()>& serve)
	{
		if (g_display != nullptr)
			handleEvents();
		wayland::pump();
		serve();
		wayland::readUnread();
	}
}
