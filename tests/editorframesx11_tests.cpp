// SPDX-License-Identifier: GPL-3.0-or-later
// The frame windows of the plugin host process on X11 (#69, docs/features/plugin-editor-windows.md), driven from
// outside the host process as the user, the window manager and the engine do, on an X server of the test's own (Xvfb).
#include "engine/plugins/hostmanager.h"
#include "plugin/extensions.h"
#include "plugin/remote/proxy.h"
#include "testutils/testutils.h"
#include "testutils/xvfb.h"
#include "ui/x11windows.h"
#include "vst3adapter/adaptertest.h"

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>
#include <unistd.h>

// CMake passes the full paths; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#ifndef GNUBASE_LV2_ADAPTERTEST
#define GNUBASE_LV2_ADAPTERTEST "adaptertest.lv2"
#endif
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif
#ifndef GNUBASE_VST3_ADAPTERTEST
#define GNUBASE_VST3_ADAPTERTEST "gnubase-vst3-adaptertest.vst3"
#endif

using namespace gnubase;
using namespace std::chrono_literals;

namespace
{
	using Size = std::pair<uint32_t, uint32_t>;

	// test:editor's parameters (pluginhost/testformat.cpp).
	constexpr uint32_t g_request = 1; // 1 resize, 2 show, 3 hide
	constexpr uint32_t g_width = 2;
	constexpr uint32_t g_height = 3;
	constexpr uint32_t g_scale = 10; // 1: its size follows the scale
	constexpr uint32_t g_fixed = 13; // 1: it can't be resized

	bool eventually(const std::function<bool()>& condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (!condition())
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(5ms);
		}
		return true;
	}

	// An X server that shows nothing (test::Xvfb), as the one of this process and the host processes it starts.
	class XServer
	{
	public:
		XServer() : m_display(XOpenDisplay(m_server.name().c_str()))
		{
			REQUIRE(m_display != nullptr);
			setenv("DISPLAY", m_server.name().c_str(), 1);
			XSetErrorHandler([](Display*, XErrorEvent*) { return 0; }); // e.g. for a window that has just gone
			m_root = DefaultRootWindow(m_display);
		}
		~XServer()
		{
			unsetenv("DISPLAY");
			XCloseDisplay(m_display);
		}
		XServer(const XServer&) = delete;
		XServer& operator=(const XServer&) = delete;
		XServer(XServer&&) = delete;
		XServer& operator=(XServer&&) = delete;

		Display* display() const { return m_display; }
		Window root() const { return m_root; }
		Atom atom(const char* name) const { return XInternAtom(m_display, name, False); }

		// A window's property of 32-bit values.
		std::vector<unsigned long> values(Window window, const char* property) const
		{
			const std::string bytes = this->bytes(window, property, 32);
			std::vector<unsigned long> result(bytes.size() / sizeof(unsigned long));
			if (!result.empty())
				std::memcpy(result.data(), bytes.data(), bytes.size());
			return result;
		}
		std::string text(Window window, const char* property) const { return bytes(window, property, 8); }
		void setValues(Window window, const char* property, Atom type, const std::vector<unsigned long>& values) const
		{
			XChangeProperty(m_display, window, atom(property), type, 32, PropModeReplace,
				reinterpret_cast<const unsigned char*>(values.data()), static_cast<int>(values.size()));
			XSync(m_display, False);
		}

		std::vector<Window> children(Window window) const
		{
			Window root = None;
			Window parent = None;
			Window* list = nullptr;
			unsigned int count = 0;
			std::vector<Window> result;
			if (XQueryTree(m_display, window, &root, &parent, &list, &count) != 0 && list != nullptr)
			{
				result.assign(list, list + count);
				XFree(list);
			}
			return result;
		}

		// The state of a window: null if it doesn't exist.
		std::unique_ptr<XWindowAttributes> state(Window window) const
		{
			auto attributes = std::make_unique<XWindowAttributes>();
			return XGetWindowAttributes(m_display, window, attributes.get()) != 0 ? std::move(attributes) : nullptr;
		}
		bool shows(Window window) const
		{
			const auto attributes = state(window);
			return attributes && attributes->map_state == IsViewable;
		}
		Size size(Window window) const
		{
			const auto attributes = state(window);
			return attributes ? Size(attributes->width, attributes->height) : Size();
		}
		Window transientFor(Window window) const
		{
			const std::vector<unsigned long> owner = values(window, "WM_TRANSIENT_FOR");
			return owner.empty() ? None : owner.front();
		}

		// A window of a process, as SDL makes GNUbase's.
		Window makeWindow(pid_t process) const
		{
			const Window window = XCreateSimpleWindow(m_display, m_root, 0, 0, 100, 100, 0, 0, 0);
			setValues(window, "_NET_WM_PID", XA_CARDINAL, {static_cast<unsigned long>(process)});
			return window;
		}
		// As a window manager does.
		void listWindows(const std::vector<unsigned long>& windows) const
		{
			setValues(m_root, "_NET_CLIENT_LIST", XA_WINDOW, windows);
		}
		void activate(Window window) const { setValues(m_root, "_NET_ACTIVE_WINDOW", XA_WINDOW, {window}); }

		void sendMessage(Window window, const char* type, const std::vector<long>& data) const
		{
			XEvent event = {};
			event.xclient.type = ClientMessage;
			event.xclient.window = window;
			event.xclient.message_type = atom(type);
			event.xclient.format = 32;
			for (size_t i = 0; i < data.size(); ++i)
				event.xclient.data.l[i] = data[i];
			XSendEvent(m_display, window, False, NoEventMask, &event);
			XFlush(m_display);
		}

		// A key of the keyboard, which the server sends where the focus is. It repeats a key that stays down.
		void pressKey(KeySym symbol, bool down) const
		{
			XTestFakeKeyEvent(m_display, XKeysymToKeycode(m_display, symbol), down ? True : False, CurrentTime);
			XFlush(m_display);
		}
		void giveFocus(Window window) const
		{
			XSetInputFocus(m_display, window, RevertToParent, CurrentTime);
			XFlush(m_display);
		}
		// The left mouse button, where the pointer then is.
		void click(int x, int y) const
		{
			XTestFakeMotionEvent(m_display, -1, x, y, CurrentTime);
			XTestFakeButtonEvent(m_display, 1, True, CurrentTime);
			XTestFakeButtonEvent(m_display, 1, False, CurrentTime);
			XFlush(m_display);
		}
		Window focus() const
		{
			Window window = None;
			int revert = 0;
			XGetInputFocus(m_display, &window, &revert);
			return window;
		}

		// The sizes the window manager may give a window: its smallest and its largest, 0 for one it doesn't name.
		std::pair<Size, Size> limits(Window window) const
		{
			XSizeHints hints = {};
			long supplied = 0;
			std::pair<Size, Size> result;
			if (XGetWMNormalHints(m_display, window, &hints, &supplied) == 0)
				return result;
			if ((hints.flags & PMinSize) != 0)
				result.first = {hints.min_width, hints.min_height};
			if ((hints.flags & PMaxSize) != 0)
				result.second = {hints.max_width, hints.max_height};
			return result;
		}

	private:
		std::string bytes(Window window, const char* property, int expected) const
		{
			Atom type = None;
			int format = 0;
			unsigned long count = 0;
			unsigned long left = 0;
			unsigned char* data = nullptr;
			std::string result;
			if (XGetWindowProperty(m_display, window, atom(property), 0, 1024, False, AnyPropertyType, &type, &format,
					&count, &left, &data) == Success &&
				data != nullptr && format == expected)
				result.assign(reinterpret_cast<const char*>(data), count * (format == 32 ? sizeof(unsigned long) : 1));
			if (data != nullptr)
				XFree(data);
			return result;
		}

		test::Xvfb m_server;
		Display* m_display = nullptr;
		Window m_root = None;
	};

	// The engine's side of the editor: what the host process reports.
	class EditorHost final : public plugin::Host, public plugin::HostGui
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override { return plugin::provide<plugin::HostGui>(this, id); }

		bool guiRequestResize(uint32_t width, uint32_t height) override
		{
			const std::scoped_lock lock(m_mutex);
			m_sizes.emplace_back(width, height);
			return true;
		}
		bool guiRequestShow() override { return true; }
		bool guiRequestHide() override { return true; }
		void guiClosed(bool destroyed) override { closed = destroyed ? 2 : 1; }
		void guiKeyUnhandled(const plugin::KeyEvent& key) override
		{
			const std::scoped_lock lock(m_mutex);
			m_keys.push_back(key);
		}
		std::vector<plugin::KeyEvent> keys() const
		{
			const std::scoped_lock lock(m_mutex);
			return m_keys;
		}
		std::vector<Size> sizes() const
		{
			const std::scoped_lock lock(m_mutex);
			return m_sizes;
		}
		void guiFrameMoved(int32_t x, int32_t y, uint32_t width, uint32_t height) override
		{
			const std::scoped_lock lock(m_mutex);
			m_bounds = {x, y, width, height};
		}
		// The frame's outer rectangle as it was told last.
		plugin::EditorArea bounds() const
		{
			const std::scoped_lock lock(m_mutex);
			return m_bounds;
		}
		void guiFramePressed() override { ++presses; }

		std::atomic<int> closed{0}; // 1: closed, 2: closed and destroyed
		std::atomic<int> presses{0};

	private:
		mutable std::mutex m_mutex;
		std::vector<plugin::KeyEvent> m_keys;
		std::vector<Size> m_sizes;
		plugin::EditorArea m_bounds;
	};

	// A plugin in a host process on a new X server, with a window of GNUbase's, which is this process.
	struct Fixture
	{
		explicit Fixture(const std::string& id = "test:gain", const std::string& path = {}, bool visible = false)
			: engineWindow(x.makeWindow(getpid())), manager(options())
		{
			manager.setVisibleEditors(visible);
			x.listWindows({engineWindow});
			remote = manager.create({id, path, "GNUbase"}, &host);
			REQUIRE(remote->init());
			gui = plugin::extension<plugin::Gui>(*remote);
			REQUIRE(gui != nullptr);
		}

		static engine::plugins::HostManager::Options options()
		{
			engine::plugins::HostManager::Options options;
			options.executable = GNUBASE_PLUGINHOST;
			return options;
		}

		// The top-level windows of the plugin's process with a class or, without one, those that aren't frames.
		Window windowOf(std::string_view kind) const
		{
			for (const Window window : x.children(x.root()))
			{
				const std::vector<unsigned long> process = x.values(window, "_NET_WM_PID");
				const bool frame = x.text(window, "WM_CLASS").find("GNUbasePluginEditor") != std::string::npos;
				if (kind.empty() ? !frame && x.text(window, "WM_NAME") == remote->descriptor().name
								 : frame && process == std::vector<unsigned long>{remote->host()->processId()})
					return window;
			}
			return None;
		}
		Window frame() const { return windowOf("frame"); }

		Window open() const
		{
			REQUIRE(gui->guiCreate(plugin::WindowApi::X11, false));
			REQUIRE(gui->guiShow());
			const Window window = frame();
			REQUIRE(window != None);
			return window;
		}

		Window viewIn(Window window) const
		{
			const std::vector<Window> views = x.children(window);
			REQUIRE(views.size() == 1);
			return views.front();
		}

		void set(std::initializer_list<std::pair<uint32_t, double>> values) const
		{
			plugin::EventList in(8);
			for (const auto& [param, value] : values)
			{
				plugin::Event event;
				event.type = plugin::EventType::ParamValue;
				event.param = param;
				event.value = value;
				in.push(event);
			}
			plugin::EventList out(8);
			plugin::extension<plugin::Params>(*remote)->flushParams(in, out);
		}

		Size editorSize() const
		{
			Size size;
			REQUIRE(gui->guiSize(size.first, size.second));
			return size;
		}

		XServer x;
		Window engineWindow;
		EditorHost host;
		engine::plugins::HostManager manager;
		std::unique_ptr<plugin::remote::RemotePlugin> remote;
		plugin::Gui* gui = nullptr;
	};
}

TEST_CASE("an embedded editor opens in an X11 frame window of its host process", "[integration]")
{
	Fixture f;
	CHECK(f.frame() == None);
	const Window frame = f.open();

	CHECK(f.x.shows(frame));
	CHECK(f.x.size(frame) == Size(640, 480));
	CHECK(f.x.text(frame, "_NET_WM_NAME") == f.remote->descriptor().name);
	CHECK(f.x.size(f.viewIn(frame)) == Size(640, 480));
	CHECK(f.x.shows(f.viewIn(frame)));
	// The window manager keeps it in front of GNUbase's window and doesn't give it the focus when it shows.
	CHECK(f.x.transientFor(frame) == f.engineWindow);
	CHECK(f.x.values(frame, "_NET_WM_USER_TIME") == std::vector<unsigned long>{0});
	CHECK(f.x.values(frame, "_NET_WM_STATE") == std::vector<unsigned long>{f.x.atom("_NET_WM_STATE_SKIP_TASKBAR")});
	CHECK(f.x.values(frame, "WM_PROTOCOLS") == std::vector<unsigned long>{f.x.atom("WM_DELETE_WINDOW")});
	// Tests' frames don't show on a monitor, whatever a window manager would do with them.
	const auto state = f.x.state(frame);
	REQUIRE(state != nullptr);
	CHECK(state->override_redirect == True);
	CHECK(state->x + state->width < 0);

	// The engine resizes and hides the editor: the frame follows, and nothing is reported as the user's doing.
	REQUIRE(f.gui->guiSetSize(800, 600));
	CHECK(eventually([&] { return f.x.size(frame) == Size(800, 600); }));
	CHECK(eventually([&] { return f.x.size(f.viewIn(frame)) == Size(800, 600); }));
	REQUIRE(f.gui->guiHide());
	CHECK(!f.x.shows(frame));
	REQUIRE(f.gui->guiShow());
	CHECK(f.x.shows(frame));
	CHECK(f.host.sizes().empty());
	CHECK(f.host.closed == 0);

	f.gui->guiDestroy();
	CHECK(f.x.state(frame) == nullptr);
}

TEST_CASE("an X11 frame stays in front of the window of GNUbase's that was active last", "[integration]")
{
	Fixture f;
	const Window second = f.x.makeWindow(getpid());
	const Window other = f.x.makeWindow(1); // another application's
	f.x.listWindows({other, f.engineWindow, second});
	const Window frame = f.open();
	CHECK(f.x.transientFor(frame) == f.engineWindow);

	f.x.activate(second);
	CHECK(eventually([&] { return f.x.transientFor(frame) == second; }));
	// Neither another application nor the editor itself changes that. The host process has heard of both by the time it
	// hides the frame for the engine: it handles the X server's events first.
	f.x.activate(other);
	f.x.activate(frame);
	REQUIRE(f.gui->guiHide());
	REQUIRE(f.gui->guiShow());
	CHECK(f.x.transientFor(frame) == second);

	// The window goes: the frame gets one that is left, and none without any.
	XDestroyWindow(f.x.display(), second);
	f.x.listWindows({other, f.engineWindow});
	CHECK(eventually([&] { return f.x.transientFor(frame) == f.engineWindow; }));
	XDestroyWindow(f.x.display(), f.engineWindow);
	f.x.listWindows({other});
	CHECK(eventually([&] { return f.x.transientFor(frame) == None; }));
	CHECK(f.x.shows(frame));
}

namespace
{
	// A plugin whose editor can be docked, and windows of GNUbase's that show.
	struct DockFixture : Fixture
	{
		explicit DockFixture(bool visible = false) : Fixture("test:editor", {}, visible)
		{
			dock = plugin::extension<plugin::GuiDock>(*remote);
			REQUIRE(dock != nullptr);
		}

		Window show(int left, int top) const
		{
			const Window window = XCreateSimpleWindow(x.display(), x.root(), left, top, 400, 300, 0, 0, 0);
			XMapWindow(x.display(), window);
			XSync(x.display(), False);
			return window;
		}
		bool place(int32_t left, int32_t top, uint32_t width, uint32_t height, Window window) const
		{
			const plugin::EditorArea area{left, top, width, height, window};
			return dock->guiDock(&area);
		}
		// The frame in that window, and where it is there.
		Window docked(Window window) const
		{
			const std::vector<Window> children = x.children(window);
			return children.size() == 1 ? children.front() : None;
		}
		std::pair<int, int> at(Window window) const
		{
			const auto attributes = x.state(window);
			return attributes ? std::pair(attributes->x, attributes->y) : std::pair(-1, -1);
		}

		plugin::GuiDock* dock = nullptr;
	};
}

TEST_CASE("an X11 frame docks inside a window of GNUbase's and becomes a window again", "[integration]")
{
	const DockFixture f;
	const Window panel = f.show(50, 60);
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::X11, false));
	const Size own = f.editorSize();
	CHECK(!f.place(70, 90, 200, 100, None)); // the window is missing
	CHECK(!f.place(70, 90, 200, 100, 0x1FFFFFFF));
	// The test editor's sizes are multiples of 16: it takes the nearest one and is cut off.
	REQUIRE(f.place(70, 90, 200, 100, panel));
	REQUIRE(f.gui->guiShow());
	const Window frame = f.docked(panel);
	REQUIRE(frame != None);
	CHECK(f.frame() == None); // on the desktop
	CHECK(f.x.shows(frame));
	CHECK(f.x.shows(f.viewIn(frame)));
	CHECK(f.at(frame) == std::pair(20, 30));
	CHECK(f.x.size(frame) == Size(200, 100));
	CHECK(f.editorSize() == Size(208, 112));
	// The engine hears of clicks into it there, too, but not where it is, as for a window of its own.
	auto* const frames = plugin::extension<plugin::GuiFrame>(*f.remote);
	REQUIRE(frames != nullptr);
	plugin::EditorArea bounds;
	CHECK(!frames->guiFrameBounds(bounds));
	f.x.click(80, 100);
	CHECK(eventually([&] { return f.host.presses == 1; }));

	// It moves with its area, and off the desktop while something else shows there.
	REQUIRE(f.place(55, 65, 300, 200, panel));
	CHECK(f.at(frame) == std::pair(5, 5));
	CHECK(f.x.size(frame) == Size(300, 200));
	CHECK(f.editorSize() == Size(304, 208));
	REQUIRE(f.place(-32000, -32000, 300, 200, panel));
	CHECK(f.at(frame).first < -300);
	const Window other = f.show(500, 0);
	REQUIRE(f.place(510, 20, 300, 200, other));
	CHECK(f.docked(panel) == None);
	CHECK(f.docked(other) == frame);
	CHECK(f.at(frame) == std::pair(10, 20));

	REQUIRE(f.dock->guiDock(nullptr));
	CHECK(f.docked(other) == None);
	CHECK(f.frame() == frame);
	CHECK(f.x.shows(frame));
	// Hidden, it goes into a window without showing there.
	REQUIRE(f.gui->guiHide());
	REQUIRE(f.place(70, 90, own.first, own.second, panel));
	CHECK(f.docked(panel) == frame);
	CHECK(!f.x.shows(frame));
	REQUIRE(f.gui->guiShow());
	CHECK(f.x.shows(frame));
	f.gui->guiDestroy();
	CHECK(f.docked(panel) == None);
}

TEST_CASE("an X11 frame outlives a window of GNUbase's that it is docked in", "[integration]")
{
	DockFixture f;
	const Window panel = f.show(50, 60);
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::X11, false));
	REQUIRE(f.place(70, 90, 200, 100, panel));
	REQUIRE(f.gui->guiShow());
	const Window frame = f.docked(panel);
	// GNUbase puts it out of the window before that goes.
	ui::releaseX11Editors(f.x.display(), panel);
	XDestroyWindow(f.x.display(), panel);
	XSync(f.x.display(), False);
	CHECK(f.frame() == frame);
	CHECK(!f.x.shows(frame));
	const Window next = f.show(0, 0);
	// As soon as its host process knows.
	CHECK(eventually([&] { return f.place(10, 20, 200, 100, next) && f.docked(next) == frame && f.x.shows(frame); }));

	// Without that the server destroys it with the window, as when GNUbase crashes: the editor closes.
	XDestroyWindow(f.x.display(), next);
	XSync(f.x.display(), False);
	CHECK(eventually([&] { return static_cast<void>(f.remote->refresh()), f.host.closed == 1; }));
}

TEST_CASE("GNUbase takes the keyboard back from an editor docked in its window on X11", "[integration]")
{
	const DockFixture f;
	const Window panel = f.show(0, 0);
	const Window other = f.show(500, 0);
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::X11, false));
	REQUIRE(f.place(10, 10, 200, 100, panel));
	REQUIRE(f.gui->guiShow());
	const Window view = f.viewIn(f.docked(panel));
	f.x.giveFocus(view);
	REQUIRE(eventually([&] { return f.x.focus() == view; }));
	ui::takeX11Focus(f.x.display(), other); // a click in another window leaves it to the window manager
	CHECK(f.x.focus() == view);
	ui::takeX11Focus(f.x.display(), panel);
	CHECK(f.x.focus() == panel);
	f.x.giveFocus(other);
	ui::takeX11Focus(f.x.display(), panel);
	CHECK(f.x.focus() == other);
}

TEST_CASE("an X11 frame docks once the window manager has let go of it", "[integration]")
{
	const DockFixture f(true);
	const Window panel = f.show(50, 60);
	const Window frame = f.open();
	// As a window manager does: the frame goes into a window with a title bar, and some time after it hides back on
	// the desktop.
	const Window decorated = f.show(300, 300);
	XReparentWindow(f.x.display(), frame, decorated, 0, 20);
	XSync(f.x.display(), False);
	std::promise<void> watching;
	std::thread manager(
		[&, name = std::string(XDisplayString(f.x.display()))]
		{
			Display* const display = XOpenDisplay(name.c_str());
			watching.set_value();
			const auto giveUp = std::chrono::steady_clock::now() + test::g_waitTimeout;
			XWindowAttributes attributes = {};
			while (XGetWindowAttributes(display, frame, &attributes) != 0 && attributes.map_state != IsUnmapped &&
				std::chrono::steady_clock::now() < giveUp)
				std::this_thread::sleep_for(1ms);
			std::this_thread::sleep_for(50ms);
			XReparentWindow(display, frame, DefaultRootWindow(display), 300, 320);
			XSync(display, False);
			XCloseDisplay(display);
		});
	watching.get_future().wait();
	const bool docked = f.place(70, 90, 200, 100, panel);
	manager.join();
	CHECK(docked);
	CHECK(f.docked(panel) == frame);
	CHECK(f.at(frame) == std::pair(20, 30));
	CHECK(f.x.shows(frame));
}

TEST_CASE("the engine hears where an X11 frame is and of clicks into it", "[integration]")
{
	Fixture f;
	const Window frame = f.open();
	auto* const frames = plugin::extension<plugin::GuiFrame>(*f.remote);
	REQUIRE(frames != nullptr);
	plugin::EditorArea bounds;
	REQUIRE(frames->guiFrameBounds(bounds));
	CHECK(bounds == plugin::EditorArea{-32000, -32000, 640, 480});
	XMoveWindow(f.x.display(), frame, 100, 200);
	XFlush(f.x.display());
	CHECK(eventually([&] { return f.host.bounds() == plugin::EditorArea{100, 200, 640, 480}; }));

	// The window manager's borders count: left, right, top and bottom.
	f.x.setValues(frame, "_NET_FRAME_EXTENTS", XA_CARDINAL, {2, 3, 20, 4});
	CHECK(eventually([&] { return f.host.bounds() == plugin::EditorArea{98, 180, 645, 504}; }));
	REQUIRE(f.gui->guiSetSize(800, 600));
	CHECK(eventually([&] { return f.host.bounds() == plugin::EditorArea{98, 180, 805, 624}; }));

	// The view gets its clicks itself, and the frame hears of them all the same.
	f.x.click(150, 250);
	CHECK(eventually([&] { return f.host.presses == 1; }));
	f.x.click(1200, 1000); // beside it
	f.x.click(150, 250);
	CHECK(eventually([&] { return f.host.presses == 2; }));
	REQUIRE(f.gui->guiHide());
	CHECK(!frames->guiFrameBounds(bounds));
	CHECK(f.host.presses == 2);
}

TEST_CASE("resizing and closing an X11 frame reaches the plugin and the engine", "[integration]")
{
	Fixture f;
	const Window frame = f.open();

	// The user drags the border: the editor takes the next size it has, and the frame follows that.
	XResizeWindow(f.x.display(), frame, 700, 410);
	XFlush(f.x.display());
	CHECK(eventually([&] { return f.x.size(frame) == Size(704, 416); }));
	CHECK(eventually([&] { return !f.host.sizes().empty() && f.host.sizes().back() == Size(704, 416); }));
	CHECK(f.editorSize() == Size(704, 416));
	CHECK(eventually([&] { return f.x.size(f.viewIn(frame)) == Size(704, 416); }));

	// A size the engine sets meanwhile isn't taken for the user's.
	const size_t reported = f.host.sizes().size();
	for (const uint32_t width : {640U, 800U, 704U, 640U})
		REQUIRE(f.gui->guiSetSize(width, 480));
	CHECK(eventually([&] { return f.x.size(frame) == Size(640, 480); }));

	// The user closes it: it goes at once, and the engine destroys the editor. The engine hears of it after every size.
	f.x.sendMessage(frame, "WM_PROTOCOLS", {static_cast<long>(f.x.atom("WM_DELETE_WINDOW")), CurrentTime});
	REQUIRE(eventually([&] { return f.host.closed == 1; }));
	CHECK(f.host.sizes().size() == reported);
	CHECK(f.editorSize() == Size(640, 480));
	CHECK(f.x.state(frame) != nullptr);
	CHECK(!f.x.shows(frame));
	f.gui->guiDestroy();
	CHECK(f.x.state(frame) == nullptr);
}

TEST_CASE("an X11 frame follows what the plugin asks for", "[integration]")
{
	Fixture f("test:editor");
	const Window frame = f.open();
	f.set({{g_width, 500.0}, {g_height, 300.0}, {g_request, 1.0}});
	CHECK(eventually([&] { return f.x.size(frame) == Size(500, 300); }));
	CHECK(eventually([&] { return f.host.sizes() == std::vector<Size>{{500, 300}}; }));
	f.set({{g_request, 3.0}});
	CHECK(eventually([&] { return !f.x.shows(frame); }));
	f.set({{g_request, 2.0}});
	CHECK(eventually([&] { return f.x.shows(frame); }));
}

TEST_CASE("an X11 frame tells the window manager which sizes the editor takes", "[integration]")
{
	using Limits = std::pair<Size, Size>;
	SECTION("any")
	{
		const Fixture f("test:editor");
		CHECK(f.x.limits(f.open()) == Limits{{1, 1}, {}});
	}
	SECTION("one that only the engine and the plugin change")
	{
		const Fixture f("test:editor");
		f.set({{g_fixed, 1.0}});
		const Window frame = f.open();
		CHECK(f.x.limits(frame) == Limits{{640, 480}, {640, 480}});
		REQUIRE(f.gui->guiSetSize(800, 600));
		CHECK(eventually([&] { return f.x.limits(frame) == Limits{{800, 600}, {800, 600}}; }));
		CHECK(eventually([&] { return f.x.size(frame) == Size(800, 600); }));
	}
	SECTION("any, which an LV2 editor says only once it has its parent")
	{
		const Fixture f("lv2:urn:gnubase:test:effect", GNUBASE_LV2_ADAPTERTEST);
		const Window frame = f.open();
		CHECK(f.x.limits(frame) == Limits{{1, 1}, {}});
		CHECK(eventually([&] { return f.x.size(frame) == Size(320, 200); }));
	}
}

TEST_CASE("an X11 frame has the scale of the desktop's fonts", "[integration]")
{
	const Fixture f("test:editor");
	const std::string resources = "Xft.dpi:\t144\n";
	XChangeProperty(f.x.display(), f.x.root(), XA_RESOURCE_MANAGER, XA_STRING, 8, PropModeReplace,
		reinterpret_cast<const unsigned char*>(resources.data()), static_cast<int>(resources.size()));
	XSync(f.x.display(), False);
	f.set({{g_scale, 1.0}});
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::X11, false));
	REQUIRE(f.gui->guiSetScale(1.0));
	REQUIRE(f.gui->guiShow());
	CHECK(f.editorSize() == Size(960, 720));
	const Window frame = f.frame();
	REQUIRE(frame != None);
	CHECK(eventually([&] { return f.x.size(frame) == Size(960, 720); }));
	// Another UI scale while it shows, as of plugin.setEditorScale: the frame takes the editor's new size.
	CHECK(f.gui->guiSetScale(0.5));
	CHECK(f.editorSize() == Size(480, 360));
	CHECK(eventually([&] { return f.x.size(frame) == Size(480, 360); }));
}

TEST_CASE("the keys an editor doesn't use reach the engine on X11", "[integration]")
{
	Fixture f;
	const Window frame = f.open();
	const Window view = f.viewIn(frame);
	// Without those the server repeats, as this test may be slow to release one.
	const auto keys = [&]
	{
		std::vector<plugin::KeyEvent> all = f.host.keys();
		all.erase(
			std::remove_if(all.begin(), all.end(), [](const plugin::KeyEvent& key) { return key.repeat; }), all.end());
		return all;
	};

	// Without a window manager this test gives the frame the focus. The view selects no keys, so the frame keeps it.
	f.x.giveFocus(frame);
	f.x.pressKey(XK_space, true);
	REQUIRE(eventually([&] { return f.host.keys().size() > 1; }));
	CHECK(f.x.focus() == frame);
	const plugin::KeyEvent repeated = f.host.keys()[1];
	CHECK(repeated.repeat);
	CHECK(repeated.down);
	CHECK(repeated.scancode == 44);
	f.x.pressKey(XK_space, false);
	f.x.pressKey(XK_Shift_L, true);
	f.x.pressKey(XK_Control_L, true);
	f.x.pressKey(XK_a, true);
	f.x.pressKey(XK_Control_L, false);
	f.x.pressKey(XK_Shift_L, false);
	f.x.pressKey(XK_Alt_L, true);
	f.x.pressKey(XK_Up, true);
	f.x.pressKey(XK_Alt_L, false);
	REQUIRE(eventually([&] { return keys().size() == 4; }));
	std::vector<plugin::KeyEvent> got = keys();
	CHECK(got[0].scancode == 44);
	CHECK(got[0].character == ' ');
	CHECK(got[0].modifiers == 0);
	CHECK(got[0].down);
	CHECK(!got[1].down);
	CHECK(got[1].scancode == 44);
	CHECK(got[2].scancode == 4);
	CHECK(got[2].character == 'a');
	CHECK(got[2].modifiers == (plugin::KeyEvent::Shift | plugin::KeyEvent::Control));
	CHECK(got[3].scancode == 82);
	CHECK(got[3].character == 0);
	CHECK(got[3].modifiers == plugin::KeyEvent::Alt);

	// When another window gets the focus, the keys that are down are released.
	XMapWindow(f.x.display(), f.engineWindow);
	f.x.giveFocus(f.engineWindow);
	REQUIRE(eventually([&] { return keys().size() == 6; }));
	got = keys();
	for (const size_t i : {4, 5})
		CHECK(!got[i].down);
	CHECK(got[4].scancode + got[5].scancode == 82 + 4);
	f.x.pressKey(XK_a, false);
	f.x.pressKey(XK_Up, false);

	// A view that selects keys, which this test does for it, gets the focus from the frame, and the keys with it.
	XSelectInput(f.x.display(), view, KeyPressMask | KeyReleaseMask);
	f.x.giveFocus(frame);
	REQUIRE(eventually([&] { return f.x.focus() == view; }));
	f.x.pressKey(XK_b, true);
	f.x.pressKey(XK_b, false);
	XEvent event = {};
	CHECK(eventually([&] { return XCheckTypedWindowEvent(f.x.display(), view, KeyRelease, &event) == True; }));
	// Only the next key that it doesn't select arrives.
	XSelectInput(f.x.display(), view, NoEventMask);
	f.x.giveFocus(f.engineWindow);
	f.x.giveFocus(frame);
	f.x.pressKey(XK_c, true);
	f.x.pressKey(XK_c, false);
	REQUIRE(eventually([&] { return keys().size() == 8; }));
	CHECK(keys()[6].character == 'c');
	CHECK(f.x.focus() == frame);
}

TEST_CASE("an X11 frame gives a picture of what the editor paints, also on no monitor", "[integration]")
{
	Fixture f;
	auto* capture = plugin::extension<plugin::GuiCapture>(*f.remote);
	REQUIRE(capture != nullptr);
	const Window frame = f.open();
	plugin::EditorImage image;
	std::string error;
	const auto pixel = [&image](uint32_t x, uint32_t y)
	{
		const size_t at = ((size_t{y} * image.width) + x) * 4;
		return std::vector<uint8_t>(image.pixels.begin() + static_cast<std::ptrdiff_t>(at),
			image.pixels.begin() + static_cast<std::ptrdiff_t>(at + 4));
	};
	// Right after it opened: the view hasn't painted yet.
	const bool captured = capture->guiCapture(image, error);
	INFO(error);
	REQUIRE(captured);
	REQUIRE(Size(image.width, image.height) == Size(640, 480));
	REQUIRE(image.pixels.size() == size_t{640} * 480 * 4);
	CHECK(pixel(0, 0) == std::vector<uint8_t>{255, 128, 0, 255});
	CHECK(pixel(639, 479) == std::vector<uint8_t>{0, 64, 255, 255});

	REQUIRE(f.gui->guiHide());
	CHECK(!capture->guiCapture(image, error));
	CHECK(error.find("hidden") != std::string::npos);
	CHECK(f.x.state(frame) != nullptr);
}

TEST_CASE("a picture waits until the window manager shows the X11 frame", "[integration]")
{
	Fixture f("test:gain", {}, true);
	auto* capture = plugin::extension<plugin::GuiCapture>(*f.remote);
	REQUIRE(capture != nullptr);
	XSelectInput(f.x.display(), f.x.root(), SubstructureRedirectMask);
	XSync(f.x.display(), False);
	const Window frame = f.open();
	const auto state = f.x.state(frame);
	REQUIRE(state != nullptr);
	CHECK(state->override_redirect == False);

	plugin::EditorImage image;
	std::string error;
	auto captured = std::async(std::launch::async, [&] { return capture->guiCapture(image, error); });
	// Long enough that the host process has tried it, and far less than it waits.
	std::this_thread::sleep_for(50ms);
	CHECK(!f.x.shows(frame));
	bool asked = false;
	while (XPending(f.x.display()) > 0)
	{
		XEvent event = {};
		XNextEvent(f.x.display(), &event);
		if (event.type == ConfigureRequest)
		{
			const XConfigureRequestEvent& request = event.xconfigurerequest;
			XWindowChanges changes = {};
			changes.width = request.width;
			changes.height = request.height;
			XConfigureWindow(f.x.display(), request.window,
				static_cast<unsigned int>(request.value_mask) & (CWWidth | CWHeight), &changes);
		}
		else if (event.type == MapRequest && event.xmaprequest.window == frame)
		{
			asked = true;
		}
	}
	XMapWindow(f.x.display(), frame);
	XFlush(f.x.display());
	const bool taken = captured.get();
	INFO(error);
	CHECK(asked);
	REQUIRE(taken);
	CHECK(Size(image.width, image.height) == Size(640, 480));
}

TEST_CASE("an X11 frame shows a view that uses XEmbed and tells it so", "[integration]")
{
	Fixture f;
	const Window frame = f.open();
	// A toolkit's view, which this test puts into the frame.
	const Window view = XCreateSimpleWindow(f.x.display(), f.x.root(), 0, 0, 50, 50, 0, 0, 0);
	XSelectInput(f.x.display(), view, StructureNotifyMask);
	f.x.setValues(view, "_XEMBED_INFO", f.x.atom("_XEMBED_INFO"), {0, 0}); // it doesn't want to be shown yet
	XReparentWindow(f.x.display(), view, frame, 0, 0);
	XFlush(f.x.display());
	std::vector<long> told;
	const auto listen = [&]
	{
		while (XPending(f.x.display()) > 0)
		{
			XEvent event = {};
			XNextEvent(f.x.display(), &event);
			if (event.type == ClientMessage && event.xclient.message_type == f.x.atom("_XEMBED"))
			{
				told.push_back(event.xclient.data.l[1]);
				if (told.size() == 1)
					CHECK(static_cast<Window>(event.xclient.data.l[3]) == frame);
			}
		}
		return told;
	};
	CHECK(eventually([&] { return listen() == std::vector<long>{0}; })); // embedded
	CHECK(!f.x.shows(view));
	f.x.setValues(view, "_XEMBED_INFO", f.x.atom("_XEMBED_INFO"), {0, 1});
	CHECK(eventually([&] { return f.x.shows(view); }));

	f.x.giveFocus(frame);
	CHECK(eventually([&] { return listen() == std::vector<long>{0, 1, 4}; })); // active, with the focus
	XMapWindow(f.x.display(), f.engineWindow);
	f.x.giveFocus(f.engineWindow);
	CHECK(eventually([&] { return listen() == std::vector<long>{0, 1, 4, 2, 5}; })); // neither
}

TEST_CASE("a floating X11 editor stays in front of GNUbase's window", "[integration]")
{
	Fixture f;
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::X11, true));
	REQUIRE(f.gui->guiShow());
	CHECK(f.frame() == None);
	const Window window = f.windowOf("");
	REQUIRE(window != None);
	CHECK(eventually([&] { return f.x.shows(window); }));
	CHECK(f.x.transientFor(window) == f.engineWindow);
	f.gui->guiDestroy();
}

TEST_CASE("a CLAP editor opens embedded in an X11 frame window", "[integration]")
{
	Fixture f("clap:org.gnubase.test.gain",
		(std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "clap" / "gnubase-test-gain.clap").string());
	REQUIRE(f.gui->guiIsApiSupported(plugin::WindowApi::X11, false));
	const Window frame = f.open();
	CHECK(f.x.shows(frame));
	CHECK(f.x.size(frame) == f.editorSize());
	CHECK(f.x.transientFor(frame) == f.engineWindow);
	f.gui->guiDestroy();
	CHECK(f.x.state(frame) == nullptr);
}

TEST_CASE("an LV2 editor opens embedded in an X11 frame window", "[integration]")
{
	Fixture f("lv2:urn:gnubase:test:effect", GNUBASE_LV2_ADAPTERTEST);
	REQUIRE(f.gui->guiIsApiSupported(plugin::WindowApi::X11, false));
	const Window frame = f.open();
	CHECK(f.x.shows(frame));
	CHECK(eventually([&] { return f.x.size(frame) == Size(320, 200); }));
	CHECK(f.x.transientFor(frame) == f.engineWindow);
	REQUIRE(f.gui->guiHide());
	CHECK(eventually([&] { return !f.x.shows(frame); }));
	REQUIRE(f.gui->guiShow());
	CHECK(eventually([&] { return f.x.shows(frame); }));
	f.gui->guiDestroy();
	CHECK(f.x.state(frame) == nullptr);
}

TEST_CASE("a VST3 editor opens embedded in an X11 frame window", "[integration]")
{
	using namespace gnubase::tests::vst3adapter;
	Fixture f(std::string("vst3:") + g_classId, GNUBASE_VST3_ADAPTERTEST);
	REQUIRE(f.gui->guiIsApiSupported(plugin::WindowApi::X11, false));
	const Window frame = f.open();
	CHECK(f.x.shows(frame));
	CHECK(f.x.size(frame) == Size(400, 300));
	std::string log;
	REQUIRE(plugin::extension<plugin::Params>(*f.remote)->paramValueToText(ViewLog, 1.0, log));
	CHECK(log.find("attach=X11EmbedWindowID:" + std::to_string(frame) + ";") != std::string::npos);

	// The view's size request resizes the frame.
	f.set({{ViewResize, 1.0}});
	CHECK(eventually([&] { return f.x.size(frame) == Size(500, 350); }));
	CHECK(eventually([&] { return f.host.sizes() == std::vector<Size>{{500, 350}}; }));
	f.gui->guiDestroy();
	CHECK(f.x.state(frame) == nullptr);
}
