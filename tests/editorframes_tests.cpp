// SPDX-License-Identifier: GPL-3.0-or-later
// The frame windows of the plugin host process that hold embedded plugin editors (#69,
// docs/features/plugin-editor-windows.md), driven from outside the host process as the user and the engine do. The
// hosts put them where no monitor shows them.
#ifdef _WIN32

#include "engine/plugins/hostmanager.h"
#include "platform/winutf8.h"
#include "plugin/extensions.h"
#include "plugin/remote/proxy.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase;
using namespace std::chrono_literals;

namespace
{
	// test:editor's parameters (pluginhost/testformat.cpp).
	constexpr uint32_t g_request = 1; // 1 resize, 2 show, 3 hide
	constexpr uint32_t g_width = 2;
	constexpr uint32_t g_height = 3;
	constexpr uint32_t g_attachTime = 9;
	constexpr uint32_t g_scale = 10; // 0 takes a scale and keeps its size, 1 follows it, 2 refuses
	constexpr uint32_t g_early = 11; // 1 makes the view in guiCreate, not in its parent, 2 too, but only once
	constexpr uint32_t g_side = 12;  // 1 makes a window beside the editor, which it keeps top-level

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
			size = (static_cast<uint64_t>(width) << 32) | height;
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
		void guiFrameMoved(int32_t x, int32_t y, uint32_t width, uint32_t height) override
		{
			frameX.store(x);
			frameY.store(y);
			frameWidth.store(width);
			frameHeight.store(height);
			frameMoves.fetch_add(1);
		}
		std::vector<plugin::KeyEvent> keys() const
		{
			const std::scoped_lock lock(m_mutex);
			return m_keys;
		}

		std::atomic<uint64_t> size{0}; // width in the high half
		std::atomic<int> closed{0};    // 1: closed, 2: closed and destroyed
		std::atomic<int32_t> frameX{0};
		std::atomic<int32_t> frameY{0};
		std::atomic<uint32_t> frameWidth{0};
		std::atomic<uint32_t> frameHeight{0};
		std::atomic<int> frameMoves{0};

	private:
		mutable std::mutex m_mutex;
		std::vector<plugin::KeyEvent> m_keys;
	};

	bool eventually(const std::function<bool()>& condition, std::chrono::milliseconds limit = 30s)
	{
		const auto deadline = std::chrono::steady_clock::now() + limit;
		while (!condition())
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(5ms);
		}
		return true;
	}

	// The top-level windows, front to back.
	std::vector<HWND> windows()
	{
		std::vector<HWND> result;
		EnumWindows(
			[](HWND window, LPARAM list) -> BOOL
			{
				reinterpret_cast<std::vector<HWND>*>(list)->push_back(window);
				return TRUE;
			},
			reinterpret_cast<LPARAM>(&result));
		return result;
	}

	bool inFront(HWND window, HWND other)
	{
		const std::vector<HWND> all = windows();
		return std::find(all.begin(), all.end(), window) < std::find(all.begin(), all.end(), other);
	}

	DWORD processOf(HWND window)
	{
		DWORD process = 0;
		GetWindowThreadProcessId(window, &process);
		return process;
	}

	bool isFrame(HWND window)
	{
		wchar_t name[64] = {};
		GetClassNameW(window, name, 64);
		return std::wstring_view(name) == L"GNUbasePluginEditor";
	}

	// The frame window of a plugin's editor, or null.
	HWND frameOf(const plugin::remote::RemotePlugin& remote)
	{
		for (HWND window : windows())
		{
			wchar_t title[64] = {};
			GetWindowTextW(window, title, 64);
			if (isFrame(window) && processOf(window) == remote.host()->processId() &&
				utf8(title) == remote.descriptor().name)
				return window;
		}
		return nullptr;
	}

	// The window a floating editor made for itself, or null.
	HWND floatingWindowOf(const plugin::remote::RemotePlugin& remote)
	{
		for (HWND window : windows())
		{
			wchar_t title[64] = {};
			GetWindowTextW(window, title, 64);
			if (!isFrame(window) && processOf(window) == remote.host()->processId() &&
				utf8(title) == remote.descriptor().name)
				return window;
		}
		return nullptr;
	}

	// The window a test plug-in made beside its editor, or null.
	HWND sideWindowOf(const plugin::remote::RemotePlugin& remote)
	{
		for (HWND window : windows())
		{
			wchar_t title[64] = {};
			GetWindowTextW(window, title, 64);
			if (processOf(window) == remote.host()->processId() && utf8(title) == "GNUbase Test Editor Side")
				return window;
		}
		return nullptr;
	}

	bool topmost(HWND window)
	{
		return (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
	}

	// Windows' event for a new active window, without taking the user's: this process is the engine's.
	void activate(HWND window)
	{
		NotifyWinEvent(EVENT_SYSTEM_FOREGROUND, window, OBJID_WINDOW, CHILDID_SELF);
	}

	// What Windows sends for a key. The lParam has its scan code, and bits for a repeat (30) and a release (30, 31).
	LPARAM keyDetails(UINT key, bool down, bool repeat = false, bool alt = false)
	{
		const UINT code = MapVirtualKeyW(key, MAPVK_VK_TO_VSC);
		return static_cast<LPARAM>(1U | (code << 16) | (key == VK_RIGHT ? 1U << 24 : 0U) | (alt ? 1U << 29 : 0U) |
			(repeat || !down ? 1U << 30 : 0U) | (down ? 0U : 1U << 31));
	}

	void press(HWND window, UINT key)
	{
		PostMessageW(window, WM_KEYDOWN, key, keyDetails(key, true));
		PostMessageW(window, WM_KEYUP, key, keyDetails(key, false));
	}

	// Windows' event for a window of this process, the engine's, being minimized or restored, without doing so.
	void minimize(HWND window, bool minimized)
	{
		NotifyWinEvent(
			minimized ? EVENT_SYSTEM_MINIMIZESTART : EVENT_SYSTEM_MINIMIZEEND, window, OBJID_WINDOW, CHILDID_SELF);
	}

	// A window of another application, or null.
	HWND otherApplication()
	{
		for (HWND window : windows())
			if (IsWindowVisible(window) != FALSE && !topmost(window) && processOf(window) != GetCurrentProcessId() &&
				!isFrame(window))
				return window;
		return nullptr;
	}

	std::pair<uint32_t, uint32_t> contentOf(HWND frame)
	{
		RECT content = {};
		GetClientRect(frame, &content);
		return {static_cast<uint32_t>(content.right), static_cast<uint32_t>(content.bottom)};
	}

	// A frame's whole size for a content.
	SIZE outerSize(HWND frame, LONG width, LONG height)
	{
		RECT outer = {0, 0, width, height};
		AdjustWindowRectEx(&outer, static_cast<DWORD>(GetWindowLongPtrW(frame, GWL_STYLE)), FALSE,
			static_cast<DWORD>(GetWindowLongPtrW(frame, GWL_EXSTYLE)));
		return {outer.right - outer.left, outer.bottom - outer.top};
	}

	// As dragging the border does, but at once.
	void resizeByUser(HWND frame, LONG width, LONG height)
	{
		const SIZE outer = outerSize(frame, width, height);
		SetWindowPos(frame, nullptr, 0, 0, outer.cx, outer.cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	}

	using Options = engine::plugins::HostManager::Options;

	Options testOptions()
	{
		Options options;
		options.executable = GNUBASE_PLUGINHOST;
		return options;
	}

	// A plugin in a host process, and its editor.
	struct Editor
	{
		Editor(engine::plugins::HostManager& manager, const char* id)
			: remote(manager.create({id, "", "GNUbase"}, &host))
		{
			// The host process isn't aware of the monitors' scales, so its windows are measured the same way.
			SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
			REQUIRE(remote->init());
			gui = plugin::extension<plugin::Gui>(*remote);
			REQUIRE(gui != nullptr);
		}

		HWND open()
		{
			REQUIRE(gui->guiCreate(plugin::WindowApi::Win32, false));
			REQUIRE(gui->guiShow());
			HWND frame = frameOf(*remote);
			REQUIRE(frame != nullptr);
			return frame;
		}

		// Sets parameters of the plugin, which test:editor's requests are.
		void set(std::initializer_list<std::pair<uint32_t, double>> values)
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

		EditorHost host;
		std::unique_ptr<plugin::remote::RemotePlugin> remote;
		plugin::Gui* gui = nullptr;
	};

	struct Manager
	{
		explicit Manager(Options options) : manager(std::move(options)) {}
		engine::plugins::HostManager manager;
	};

	struct Fixture : Manager, Editor
	{
		explicit Fixture(const char* id = "test:gain", Options options = testOptions())
			: Manager(std::move(options)), Editor(manager, id)
		{
		}
	};
}

TEST_CASE("an embedded editor opens in a frame window of its host process", "[integration]")
{
	Fixture f;
	CHECK(frameOf(*f.remote) == nullptr);
	HWND frame = f.open();

	CHECK(IsWindowVisible(frame) != FALSE);
	CHECK(contentOf(frame) == std::pair<uint32_t, uint32_t>(640, 480));
	wchar_t title[64] = {};
	GetWindowTextW(frame, title, 64);
	CHECK(utf8(title) == f.remote->descriptor().name);
	// The plugin's view is in it, and no relationship to another window ties the processes' input together. The
	// taskbar doesn't show it.
	HWND view = FindWindowExW(frame, nullptr, L"Static", nullptr);
	REQUIRE(view != nullptr);
	CHECK(contentOf(view) == std::pair<uint32_t, uint32_t>(640, 480)); // it got a parent of its final size
	CHECK(GetWindow(frame, GW_OWNER) == nullptr);
	CHECK((GetWindowLongPtrW(frame, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0);
	// The click that activates the frame also goes to what is under it (WM_LBUTTONDOWN in lParam's high word).
	for (HWND clicked : {frame, view})
		CHECK(SendMessageW(clicked, WM_MOUSEACTIVATE, reinterpret_cast<WPARAM>(frame),
				  MAKELPARAM(HTCLIENT, WM_LBUTTONDOWN)) == MA_ACTIVATE);
	// Tests' frames don't show on a monitor.
	CHECK(MonitorFromWindow(frame, MONITOR_DEFAULTTONULL) == nullptr);

	// The engine resizes and hides the editor: the frame follows, and nothing is reported as the user's doing.
	REQUIRE(f.gui->guiSetSize(816, 608));
	CHECK(contentOf(frame) == std::pair<uint32_t, uint32_t>(816, 608));
	REQUIRE(f.gui->guiHide());
	CHECK(IsWindowVisible(frame) == FALSE);
	REQUIRE(f.gui->guiShow());
	CHECK(IsWindowVisible(frame) != FALSE);
	CHECK(f.host.size == 0);

	f.gui->guiDestroy();
	CHECK(IsWindow(frame) == FALSE);

	// A floating editor opens its own window, without a frame.
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::Win32, true));
	REQUIRE(f.gui->guiShow());
	CHECK(frameOf(*f.remote) == nullptr);
	f.gui->guiDestroy();
}

TEST_CASE("an editor's frame gives a picture of what the editor paints, also on no monitor", "[integration]")
{
	Fixture f;
	const auto* capture = plugin::extension<plugin::GuiCapture>(*f.remote);
	REQUIRE(capture != nullptr);
	plugin::EditorImage image;
	std::string error;
	CHECK(!capture->guiCapture(image, error));
	CHECK(error == "the plugin's editor has no frame window to take a picture of");

	HWND frame = f.open();
	REQUIRE(MonitorFromWindow(frame, MONITOR_DEFAULTTONULL) == nullptr);
	const auto pixel = [&image](uint32_t x, uint32_t y)
	{
		const auto at = image.pixels.begin() + ((static_cast<std::ptrdiff_t>(y) * image.width) + x) * 4;
		return std::vector<uint8_t>(at, at + 4);
	};
	const std::vector<uint8_t> orange = {255, 128, 0, 255};
	const std::vector<uint8_t> blue = {0, 64, 255, 255};
	REQUIRE(capture->guiCapture(image, error));
	CHECK(image.width == 640);
	CHECK(image.height == 480);
	REQUIRE(image.pixels.size() == size_t{640} * 480 * 4);
	CHECK(pixel(0, 0) == orange);
	CHECK(pixel(639, 0) == orange);
	CHECK(pixel(0, 479) == orange);
	CHECK(pixel(607, 447) == orange);
	CHECK(pixel(608, 448) == blue);
	CHECK(pixel(639, 479) == blue);

	// It has the size the engine gave the editor, and there is none of a hidden or a floating one.
	REQUIRE(f.gui->guiSetSize(816, 608));
	REQUIRE(capture->guiCapture(image, error));
	CHECK(image.width == 816);
	CHECK(image.height == 608);
	REQUIRE(f.gui->guiHide());
	CHECK(!capture->guiCapture(image, error));
	CHECK(error == "the plugin's editor is hidden or can't be captured");
	f.gui->guiDestroy();
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::Win32, true));
	REQUIRE(f.gui->guiShow());
	CHECK(!capture->guiCapture(image, error));
	CHECK(error == "the plugin's editor has no frame window to take a picture of");
	f.gui->guiDestroy();
}

TEST_CASE("an editor's frame covers an area without a border, and is a window of its own again", "[integration]")
{
	Fixture f;
	auto* dock = plugin::extension<plugin::GuiDock>(*f.remote);
	REQUIRE(dock != nullptr);
	const plugin::EditorArea area{100, 200, 640, 320};
	CHECK(!dock->guiDock(&area)); // no editor is open

	HWND frame = f.open();
	REQUIRE(dock->guiDock(&area));
	CHECK((GetWindowLongPtrW(frame, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME)) == 0);
	CHECK(IsWindowVisible(frame) != FALSE);
	// Tests' frames stay where no monitor shows them, with the area's size, which the editor gets too.
	CHECK(MonitorFromWindow(frame, MONITOR_DEFAULTTONULL) == nullptr);
	RECT content = {};
	GetClientRect(frame, &content);
	RECT outer = {};
	GetWindowRect(frame, &outer);
	CHECK(content.right == outer.right - outer.left);
	CHECK(content.bottom == outer.bottom - outer.top);
	uint32_t width = 0;
	uint32_t height = 0;
	REQUIRE(f.gui->guiSize(width, height));
	const std::pair<uint32_t, uint32_t> docked(width, height);
	CHECK(docked == contentOf(frame));

	// The editor's own size leaves the frame as it is.
	REQUIRE(f.gui->guiSetSize(816, 608));
	CHECK(contentOf(frame) == docked);
	REQUIRE(f.gui->guiHide());
	CHECK(IsWindowVisible(frame) == FALSE);
	REQUIRE(f.gui->guiShow());

	REQUIRE(dock->guiDock(nullptr));
	CHECK((GetWindowLongPtrW(frame, GWL_STYLE) & WS_CAPTION) == WS_CAPTION);
	CHECK(contentOf(frame) == std::pair<uint32_t, uint32_t>(816, 608));
	CHECK(f.host.size == 0); // nothing of it was the user's doing
	f.gui->guiDestroy();
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::Win32, true));
	CHECK(!dock->guiDock(&area)); // a floating editor has no frame
	f.gui->guiDestroy();
}

TEST_CASE("resizing and closing an editor's frame reaches the plugin and the engine", "[integration]")
{
	Fixture f;
	HWND frame = f.open();
	CHECK((GetWindowLongPtrW(frame, GWL_STYLE) & WS_THICKFRAME) != 0); // the test plugin's editor can be resized

	// The editor takes multiples of 16: the frame ends at the size it took, which the engine hears of.
	resizeByUser(frame, 701, 401);
	REQUIRE(eventually([&] { return f.host.size == ((uint64_t{704} << 32) | 416); }));
	uint32_t width = 0;
	uint32_t height = 0;
	REQUIRE(f.gui->guiSize(width, height));
	CHECK(width == 704);
	CHECK(height == 416);
	CHECK(contentOf(frame) == std::pair<uint32_t, uint32_t>(704, 416));

	// The user closes it: it goes at once, and the engine destroys the editor.
	PostMessageW(frame, WM_CLOSE, 0, 0);
	REQUIRE(eventually([&] { return f.host.closed == 1; }));
	CHECK(IsWindow(frame) != FALSE);
	CHECK(IsWindowVisible(frame) == FALSE);
	f.gui->guiDestroy();
	CHECK(IsWindow(frame) == FALSE);

	// An editor that is open when its plugin goes takes its frame along.
	frame = f.open();
	f.remote = nullptr;
	CHECK(eventually([&] { return IsWindow(frame) == FALSE; }));
}

TEST_CASE("dragging the border of an editor's frame offers sizes the editor takes", "[integration]")
{
	Fixture f;
	HWND frame = f.open();
	const SIZE asked = outerSize(frame, 701, 401);
	const SIZE taken = outerSize(frame, 704, 416); // the editor takes multiples of 16
	const RECT dragged = {100, 100, 100 + asked.cx, 100 + asked.cy};
	for (const WPARAM edge :
		{WMSZ_LEFT, WMSZ_RIGHT, WMSZ_TOP, WMSZ_TOPLEFT, WMSZ_TOPRIGHT, WMSZ_BOTTOM, WMSZ_BOTTOMLEFT, WMSZ_BOTTOMRIGHT})
	{
		CAPTURE(edge);
		RECT offered = dragged;
		CHECK(SendMessageW(frame, WM_SIZING, edge, reinterpret_cast<LPARAM>(&offered)) == TRUE);
		CHECK(offered.right - offered.left == taken.cx);
		CHECK(offered.bottom - offered.top == taken.cy);
		// The edge opposite to the dragged one stays.
		if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT)
			CHECK(offered.right == dragged.right);
		else
			CHECK(offered.left == dragged.left);
		if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT)
			CHECK(offered.bottom == dragged.bottom);
		else
			CHECK(offered.top == dragged.top);
	}
}

TEST_CASE("an editor's frame follows what the plugin asks for", "[integration]")
{
	Fixture f("test:editor");
	HWND frame = f.open();
	f.set({{g_width, 801.0}, {g_height, 601.0}, {g_request, 1.0}});
	CHECK(eventually([&] { return contentOf(frame) == std::pair<uint32_t, uint32_t>(801, 601); }));
	CHECK(eventually([&] { return f.host.size == ((uint64_t{801} << 32) | 601); }));
	f.set({{g_request, 3.0}});
	CHECK(eventually([&] { return IsWindowVisible(frame) == FALSE; }));
	f.set({{g_request, 2.0}});
	CHECK(eventually([&] { return IsWindowVisible(frame) != FALSE; }));
}

TEST_CASE("an editor that takes long to build its view opens", "[integration]")
{
	Options options = testOptions();
	options.deadlines.query = 500ms;
	Fixture f("test:editor", options);
	f.set({{g_attachTime, 1500.0}});
	CHECK(IsWindowVisible(f.open()) != FALSE);
}

TEST_CASE("the editor the user activates is in front of the other editors", "[integration]")
{
	Fixture f;
	HWND first = f.open();
	Editor editor(f.manager, "test:editor");
	REQUIRE(editor.remote->host()->processId() == f.remote->host()->processId());
	HWND second = editor.open();
	for (HWND active : {first, second, first})
	{
		HWND behind = active == first ? second : first;
		// The user may activate a window meanwhile, so all of it is done until it shows.
		CHECK(eventually(
			[&]
			{
				HWND other = otherApplication();
				if (other == nullptr)
					return false;
				activate(other);
				if (!eventually([&] { return !topmost(first) && !topmost(second); }, 2s))
					return false;
				// Windows puts the window the user clicks in front of the others.
				SetWindowPos(behind, active, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
				activate(active);
				return eventually([&] { return topmost(first) && topmost(second) && inFront(active, behind); }, 2s);
			}));
	}
}

TEST_CASE("an editor opens behind the active editor of another host process", "[integration]")
{
	Fixture f;
	HWND active = f.open();
	Fixture g;
	REQUIRE(g.remote->host()->processId() != f.remote->host()->processId());
	HWND frame = g.open();
	CHECK(eventually(
		[&]
		{
			activate(active);
			if (!eventually([&] { return topmost(active) && topmost(frame); }, 2s))
				return false;
			REQUIRE(g.gui->guiHide());
			REQUIRE(g.gui->guiShow());
			return topmost(frame) && inFront(active, frame);
		}));
}

TEST_CASE("an editor that opens while another application is active stays behind its window", "[integration]")
{
	Fixture f;
	HWND frame = f.open();
	CHECK(eventually(
		[&]
		{
			HWND other = otherApplication();
			if (other == nullptr)
				return false;
			activate(other);
			if (!eventually([&] { return !topmost(frame); }, 2s))
				return false;
			REQUIRE(f.gui->guiHide());
			REQUIRE(f.gui->guiShow());
			return !topmost(frame) && inFront(other, frame);
		}));
}

TEST_CASE("an editor's frame is in front of GNUbase's windows and not of another application's", "[integration]")
{
	Fixture f;
	HWND frame = f.open();
	HWND ours = CreateWindowExW(0, L"Static", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, nullptr, nullptr);
	REQUIRE(ours != nullptr);
	// The user may activate a window meanwhile, so each event is sent until it shows.
	CHECK(eventually(
		[&]
		{
			activate(ours);
			return topmost(frame);
		}));
	CHECK(eventually(
		[&]
		{
			HWND other = otherApplication();
			if (other == nullptr)
				return false;
			activate(other);
			return !topmost(frame);
		}));
	DestroyWindow(ours);
}

TEST_CASE("a click into a docked editor puts the window of GNUbase's under it in front of the others", "[integration]")
{
	Fixture f;
	auto* const dock = plugin::extension<plugin::GuiDock>(*f.remote);
	REQUIRE(dock != nullptr);
	// Tests' frames are where no monitor shows them, and so are these windows, which this process, the engine's, has.
	const auto open = [](int x)
	{
		HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"Static", L"GNUbase Test", WS_POPUP, x,
			-32000, 800, 600, nullptr, nullptr, nullptr, nullptr);
		ShowWindow(window, SW_SHOWNOACTIVATE);
		return window;
	};
	HWND frame = f.open();
	const plugin::EditorArea area{100, 200, 640, 320};
	REQUIRE(dock->guiDock(&area));
	RECT place = {};
	GetWindowRect(frame, &place);
	HWND under = open(place.left);
	HWND beside = open(place.right + 1000);
	REQUIRE(under != nullptr);
	REQUIRE(beside != nullptr);
	SetWindowPos(under, beside, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	REQUIRE(inFront(beside, under));
	HWND view = FindWindowExW(frame, nullptr, L"Static", nullptr);
	REQUIRE(view != nullptr);
	PostMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(20, 20));
	// The host process doesn't wait for this thread, which handles the change when Windows tells it.
	CHECK(eventually(
		[&]
		{
			MSG message = {};
			while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE)
				DispatchMessageW(&message);
			return inFront(under, beside);
		}));
	DestroyWindow(under);
	DestroyWindow(beside);
}

TEST_CASE("the keys an editor doesn't use reach the engine", "[integration]")
{
	using plugin::KeyEvent;
	Fixture f;
	HWND frame = f.open();
	HWND view = FindWindowExW(frame, nullptr, L"Static", nullptr);
	REQUIRE(view != nullptr);
	// The scancodes of the keys that arrived, each with + for a press and - for a release.
	const auto scancodes = [&f]
	{
		std::string result;
		for (const KeyEvent& key : f.host.keys())
			result += std::to_string(key.scancode) + (key.down ? "+ " : "- ");
		return result;
	};

	// A view that says nothing about keys: they reach GNUbase by their place on the keyboard and their character.
	press(view, VK_SPACE);
	PostMessageW(view, WM_KEYDOWN, VK_RIGHT, keyDetails(VK_RIGHT, true));
	PostMessageW(view, WM_KEYDOWN, VK_RIGHT, keyDetails(VK_RIGHT, true, true));
	PostMessageW(view, WM_KEYUP, VK_RIGHT, keyDetails(VK_RIGHT, false));
	// A modifier alone is no key command.
	press(view, VK_SHIFT);
	// The release of Alt doesn't open the frame's menu, which would take the next key.
	PostMessageW(view, WM_APP + 1, 0, 0);
	PostMessageW(view, WM_SYSKEYDOWN, VK_MENU, keyDetails(VK_MENU, true, false, true));
	PostMessageW(view, WM_SYSKEYDOWN, VK_F5, keyDetails(VK_F5, true, false, true));
	PostMessageW(view, WM_SYSKEYUP, VK_F5, keyDetails(VK_F5, false, false, true));
	PostMessageW(view, WM_SYSKEYUP, VK_MENU, keyDetails(VK_MENU, false));
	press(view, VK_SPACE);
	std::string expected = "44+ 44- 79+ 79+ 79- 62+ 62- 44+ 44- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	CHECK(scancodes() == expected);
	std::vector<KeyEvent> keys = f.host.keys();
	CHECK(keys[0].character == ' ');
	CHECK(!keys[0].repeat);
	CHECK(!keys[2].repeat);
	CHECK(keys[3].repeat);
	CHECK((keys[5].modifiers & KeyEvent::Alt) != 0);

	// A view that wants the keys, as a text field does, keeps those it uses. The Enter after them shows that they are
	// through.
	SetPropW(view, L"keys", reinterpret_cast<HANDLE>(uintptr_t{1}));
	press(view, VK_SPACE);
	press(frame, VK_RETURN);
	expected += "40+ 40- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	CHECK(scancodes() == expected);

	// It sends the others on to its parent.
	SetPropW(view, L"keys", reinterpret_cast<HANDLE>(uintptr_t{2}));
	press(view, VK_SPACE);
	expected += "44+ 44- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	CHECK(scancodes() == expected);

	// One that sends them on without saying that it wants them: GNUbase gets each once.
	SetPropW(view, L"keys", reinterpret_cast<HANDLE>(uintptr_t{3}));
	PostMessageW(view, WM_KEYDOWN, VK_SPACE, keyDetails(VK_SPACE, true));
	expected += "44+ ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	PostMessageW(view, WM_KEYUP, VK_SPACE, keyDetails(VK_SPACE, false));
	expected += "44- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	press(frame, VK_RETURN);
	expected += "40+ 40- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	CHECK(scancodes() == expected);
	RemovePropW(view, L"keys");

	// A key that is down when another window becomes the active one is up for GNUbase, once, with its character, by
	// which GNUbase finds the command.
	PostMessageW(view, WM_KEYDOWN, 'G', keyDetails('G', true));
	PostMessageW(frame, WM_ACTIVATE, WA_INACTIVE, 0);
	PostMessageW(view, WM_KEYUP, 'G', keyDetails('G', false));
	// Without a scan code, as some programs send keys, the key's place comes from what it is.
	PostMessageW(view, WM_KEYDOWN, VK_LEFT, 1);
	PostMessageW(view, WM_KEYUP, VK_LEFT, 1);
	expected += "10+ 10- 80+ 80- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	CHECK(scancodes() == expected);
	keys = f.host.keys();
	CHECK(keys[keys.size() - 4].character == 'G');
	CHECK(keys[keys.size() - 3].character == 'G');
}

TEST_CASE("the keys a floating editor doesn't use reach the engine", "[integration]")
{
	using plugin::KeyEvent;
	Fixture f("test:editor");
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::Win32, true));
	REQUIRE(f.gui->guiShow());
	HWND window = floatingWindowOf(*f.remote);
	REQUIRE(window != nullptr);
	CHECK(IsWindowVisible(window) != FALSE);
	HWND view = FindWindowExW(window, nullptr, L"Static", nullptr);
	REQUIRE(view != nullptr);
	const auto scancodes = [&f]
	{
		std::string result;
		for (const KeyEvent& key : f.host.keys())
			result += std::to_string(key.scancode) + (key.down ? "+ " : "- ");
		return result;
	};

	// The floating window and its view say nothing about keys: they reach GNUbase by their place on the keyboard.
	press(view, VK_SPACE);
	PostMessageW(view, WM_SYSKEYDOWN, VK_F5, keyDetails(VK_F5, true, false, true));
	PostMessageW(view, WM_SYSKEYUP, VK_F5, keyDetails(VK_F5, false, false, true));
	std::string expected = "44+ 44- 62+ 62- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	CHECK(scancodes() == expected);
	std::vector<KeyEvent> keys = f.host.keys();
	CHECK(keys[0].character == ' ');
	CHECK((keys[2].modifiers & KeyEvent::Alt) != 0);

	// A view that wants the keys, as a text field does, keeps those it uses. The Enter to the window shows that the
	// keys after them are through.
	SetPropW(view, L"keys", reinterpret_cast<HANDLE>(uintptr_t{1}));
	press(view, VK_SPACE);
	press(window, VK_RETURN);
	expected += "40+ 40- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	CHECK(scancodes() == expected);

	// It sends the others on to its floating window.
	SetPropW(view, L"keys", reinterpret_cast<HANDLE>(uintptr_t{2}));
	press(view, VK_SPACE);
	expected += "44+ 44- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	CHECK(scancodes() == expected);

	// One that sends them on without saying that it wants them: GNUbase gets each once.
	SetPropW(view, L"keys", reinterpret_cast<HANDLE>(uintptr_t{3}));
	PostMessageW(view, WM_KEYDOWN, VK_SPACE, keyDetails(VK_SPACE, true));
	expected += "44+ ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	PostMessageW(view, WM_KEYUP, VK_SPACE, keyDetails(VK_SPACE, false));
	expected += "44- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	press(window, VK_RETURN);
	expected += "40+ 40- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	CHECK(scancodes() == expected);

	// A view that wants its keys and sends them on with SendMessage: GNUbase gets each once.
	SetPropW(view, L"keys", reinterpret_cast<HANDLE>(uintptr_t{4}));
	press(view, VK_SPACE);
	expected += "44+ 44- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	CHECK(scancodes() == expected);
	RemovePropW(view, L"keys");

	// The release of Alt doesn't open the floating window's menu, which would take the next key.
	PostMessageW(view, WM_APP + 1, 0, 0);
	PostMessageW(view, WM_SYSKEYDOWN, VK_MENU, keyDetails(VK_MENU, true, false, true));
	PostMessageW(view, WM_SYSKEYDOWN, VK_F5, keyDetails(VK_F5, true, false, true));
	PostMessageW(view, WM_SYSKEYUP, VK_F5, keyDetails(VK_F5, false, false, true));
	PostMessageW(view, WM_SYSKEYUP, VK_MENU, keyDetails(VK_MENU, false));
	press(view, VK_SPACE);
	expected += "62+ 62- 44+ 44- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	CHECK(scancodes() == expected);

	// A key that is down when another window becomes the active one is up for GNUbase, once, with its character.
	// Windows sends activation to the window, not through the message queue.
	PostMessageW(view, WM_KEYDOWN, 'G', keyDetails('G', true));
	expected += "10+ ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	SendMessageW(window, WM_ACTIVATE, WA_INACTIVE, 0);
	expected += "10- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	PostMessageW(view, WM_KEYUP, 'G', keyDetails('G', false));
	press(window, VK_RETURN);
	expected += "40+ 40- ";
	REQUIRE(eventually([&] { return scancodes().size() >= expected.size(); }));
	CHECK(scancodes() == expected);
	keys = f.host.keys();
	CHECK(keys[keys.size() - 4].character == 'G');
	CHECK(keys[keys.size() - 3].character == 'G');

	f.gui->guiDestroy();
	CHECK(IsWindow(window) == FALSE);
}

TEST_CASE("showing a floating editor again doesn't take another plugin's windows", "[integration]")
{
	using plugin::KeyEvent;
	Fixture f("test:editor");
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::Win32, true));
	REQUIRE(f.gui->guiShow());
	HWND window = floatingWindowOf(*f.remote);
	REQUIRE(window != nullptr);
	REQUIRE(f.gui->guiHide());

	// Another plugin of the same host process opens a window while the editor is hidden.
	Editor other(f.manager, "test:editor");
	REQUIRE(other.remote->host()->processId() == f.remote->host()->processId());
	other.set({{g_side, 1.0}});
	REQUIRE(other.gui->guiCreate(plugin::WindowApi::Win32, false));
	REQUIRE(other.gui->guiShow());
	HWND side = sideWindowOf(*other.remote);
	REQUIRE(side != nullptr);

	// Showing the floating editor again leaves the other plugin's window out: its keys aren't GNUbase's.
	REQUIRE(f.gui->guiShow());
	press(side, VK_SPACE);
	HWND view = FindWindowExW(window, nullptr, L"Static", nullptr);
	REQUIRE(view != nullptr);
	press(view, VK_SPACE);
	REQUIRE(eventually([&] { return f.host.keys().size() >= 2; }));
	CHECK(f.host.keys().size() == 2);
	const std::vector<KeyEvent> keys = f.host.keys();
	CHECK(keys[0].character == ' ');
	CHECK(keys[0].down);
	CHECK(keys[1].character == ' ');
	CHECK(!keys[1].down);

	other.gui->guiDestroy();
	f.gui->guiDestroy();
	CHECK(IsWindow(window) == FALSE);
	CHECK(IsWindow(side) == FALSE);
}

TEST_CASE("an editor hides while GNUbase is minimized", "[integration]")
{
	Fixture f;
	HWND frame = f.open();
	Editor hidden(f.manager, "test:editor");
	HWND other = hidden.open();
	REQUIRE(hidden.gui->guiHide());
	// GNUbase's windows: the main one and another, such as the mixer.
	std::vector<HWND> ours;
	for (int i = 0; i < 2; ++i)
	{
		ours.push_back(CreateWindowExW(WS_EX_TOOLWINDOW, L"Static", L"", WS_POPUP | WS_VISIBLE, -32000, -32000, 1, 1,
			nullptr, nullptr, nullptr, nullptr));
		REQUIRE(ours.back() != nullptr);
	}
	ShowWindow(ours[1], SW_HIDE);
	minimize(ours[0], true);
	REQUIRE(eventually([&] { return IsWindowVisible(frame) == FALSE; }));
	// With the other window still there, GNUbase isn't minimized.
	ShowWindow(ours[1], SW_SHOWNA);
	minimize(ours[0], true);
	CHECK(eventually([&] { return IsWindowVisible(frame) != FALSE; }));
	ShowWindow(ours[1], SW_HIDE);
	minimize(ours[0], true);
	REQUIRE(eventually([&] { return IsWindowVisible(frame) == FALSE; }));

	// What the engine shows and hides meanwhile counts when GNUbase is restored.
	REQUIRE(hidden.gui->guiShow());
	CHECK(IsWindowVisible(other) == FALSE);
	REQUIRE(f.gui->guiHide());
	minimize(ours[0], false);
	CHECK(eventually([&] { return IsWindowVisible(other) != FALSE; }));
	CHECK(IsWindowVisible(frame) == FALSE);
	for (HWND window : ours)
		DestroyWindow(window);
}

TEST_CASE("an editor stays behind another application's window when GNUbase is restored", "[integration]")
{
	Fixture f;
	HWND frame = f.open();
	HWND ours = CreateWindowExW(WS_EX_TOOLWINDOW, L"Static", L"", WS_POPUP | WS_VISIBLE, -32000, -32000, 1, 1, nullptr,
		nullptr, nullptr, nullptr);
	REQUIRE(ours != nullptr);
	// The user may activate a window meanwhile, so all of it is done until it shows.
	CHECK(eventually(
		[&]
		{
			HWND other = otherApplication();
			if (other == nullptr)
				return false;
			minimize(ours, false);
			activate(ours);
			if (!eventually([&] { return IsWindowVisible(frame) != FALSE && topmost(frame); }, 2s))
				return false;
			minimize(ours, true);
			if (!eventually([&] { return IsWindowVisible(frame) == FALSE; }, 2s))
				return false;
			activate(other);
			minimize(ours, false);
			return eventually([&] { return IsWindowVisible(frame) != FALSE && !topmost(frame); }, 2s);
		}));
	DestroyWindow(ours);
}

TEST_CASE("an editor of a host process that starts while GNUbase is minimized shows with it", "[integration]")
{
	HWND ours = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"Static", L"",
		WS_POPUP | WS_VISIBLE | WS_MINIMIZE, -32000, -32000, 1, 1, nullptr, nullptr, nullptr, nullptr);
	REQUIRE(ours != nullptr);
	REQUIRE(IsIconic(ours) != FALSE);
	Fixture f;
	HWND frame = f.open();
	CHECK(IsWindowVisible(frame) == FALSE);
	minimize(ours, false);
	CHECK(eventually([&] { return IsWindowVisible(frame) != FALSE; }));
	DestroyWindow(ours);
}

TEST_CASE("an editor that takes a scale draws in its monitor's pixels and follows a new scale", "[integration]")
{
	const auto aware = [](HWND window)
	{
		return AreDpiAwarenessContextsEqual(
				   GetWindowDpiAwarenessContext(window), DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE;
	};
	const auto open = [](Editor& editor, double scale)
	{
		REQUIRE(editor.gui->guiCreate(plugin::WindowApi::Win32, false));
		const bool taken = editor.gui->guiSetScale(scale);
		REQUIRE(editor.gui->guiShow());
		return std::pair<HWND, bool>(frameOf(*editor.remote), taken);
	};
	// How aware the thread was in the plugin's last guiSetParent or guiSetSize (pluginhost/testformat.cpp).
	const auto awareness = [](HWND view) { return reinterpret_cast<uintptr_t>(RemovePropW(view, L"awareness")); };
	Fixture f("test:editor");
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	// It takes the scale: Windows doesn't scale its frame, whose content has the size it chose.
	f.set({{g_scale, 1.0}});
	auto [frame, taken] = open(f, 0.75);
	REQUIRE(frame != nullptr);
	CHECK(taken);
	CHECK(aware(frame));
	const double monitor = GetDpiForWindow(frame) / 96.0;
	const auto sized = [](double scale)
	{ return std::pair<uint32_t, uint32_t>(std::lround(640.0 * scale), std::lround(480.0 * scale)); };
	CHECK(contentOf(frame) == sized(0.75 * monitor));
	// The view the plugin made in it is in the same pixels.
	HWND view = FindWindowExW(frame, nullptr, L"Static", nullptr);
	REQUIRE(view != nullptr);
	CHECK(aware(view));
	CHECK(contentOf(view) == sized(0.75 * monitor));
	CHECK(awareness(view) == 2);
	REQUIRE(f.gui->guiSetSize(640, 480));
	CHECK(awareness(view) == 2);

	// The frame comes to a monitor of twice the scale: the editor gets it along with the UI scale, and the engine
	// hears of the new size, which fits on a monitor of 1024x768: Windows allows no larger window than the desktop.
	DWORD_PTR result = 0;
	RECT suggested = {-32000, -32000, -31000, -31000};
	REQUIRE(SendMessageTimeoutW(frame, WM_DPICHANGED, MAKEWPARAM(192, 192), reinterpret_cast<LPARAM>(&suggested),
				SMTO_NORMAL, 30000, &result) != 0);
	CHECK(contentOf(frame) == sized(1.5));
	CHECK(eventually([&] { return f.host.size == ((uint64_t{960} << 32) | 720); }));
	// Another UI scale while it shows, as of plugin.setEditorScale: the frame stays aware and takes the editor's size.
	CHECK(f.gui->guiSetScale(0.5));
	CHECK(aware(frame));
	CHECK(contentOf(frame) == sized(0.5 * (GetDpiForWindow(frame) / 96.0)));
	const auto halfWidth = static_cast<uint64_t>(contentOf(frame).first);
	const uint32_t halfHeight = contentOf(frame).second;
	CHECK(eventually([&] { return f.host.size == ((halfWidth << 32) | halfHeight); }));
	f.gui->guiDestroy();

	// It refuses: Windows scales its frame, as before.
	f.set({{g_scale, 2.0}});
	std::tie(frame, taken) = open(f, 1.5);
	REQUIRE(frame != nullptr);
	CHECK(!taken);
	CHECK(!aware(frame));
	CHECK(!f.gui->guiSetScale(1.25)); // also while it shows
	CHECK(!aware(frame));
	view = FindWindowExW(frame, nullptr, L"Static", nullptr);
	REQUIRE(view != nullptr);
	CHECK(awareness(view) == 1);
	REQUIRE(f.gui->guiSetSize(800, 600));
	CHECK(awareness(view) == 1);
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
}

TEST_CASE("a docked editor that takes a scale covers its area in the monitor's pixels", "[integration]")
{
	Fixture f("test:editor");
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	f.set({{g_scale, 1.0}});
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::Win32, false));
	REQUIRE(f.gui->guiSetScale(1.0));
	auto* dock = plugin::extension<plugin::GuiDock>(*f.remote);
	REQUIRE(dock != nullptr);
	const plugin::EditorArea area{100, 200, 640, 320};
	REQUIRE(dock->guiDock(&area));
	REQUIRE(f.gui->guiShow());
	HWND frame = frameOf(*f.remote);
	REQUIRE(frame != nullptr);
	CHECK((GetWindowLongPtrW(frame, GWL_STYLE) & WS_CAPTION) == 0);
	CHECK(contentOf(frame) == std::pair<uint32_t, uint32_t>(640, 320));

	// A new scale is the editor's, and the frame stays over its area.
	RECT before = {};
	GetWindowRect(frame, &before);
	DWORD_PTR result = 0;
	RECT suggested = {-31000, -31000, -30000, -30000};
	REQUIRE(SendMessageTimeoutW(frame, WM_DPICHANGED, MAKEWPARAM(192, 192), reinterpret_cast<LPARAM>(&suggested),
				SMTO_NORMAL, 30000, &result) != 0);
	RECT after = {};
	GetWindowRect(frame, &after);
	CHECK(EqualRect(&before, &after) != FALSE);
	f.gui->guiDestroy();
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
}

TEST_CASE("an editor that makes its view before it has a parent shows it in its frame", "[integration]")
{
	Options options = testOptions();
	options.deadlines.query = 500ms;
	Fixture f("test:editor", options);
	const auto awareness = [](HWND window) { return GetWindowDpiAwarenessContext(window); };
	for (const double scale : {0.0, 1.0, 2.0}) // takes it, follows it, refuses
	{
		CAPTURE(scale);
		const bool takes = scale < 2.0;
		f.set({{g_scale, scale}, {g_early, 1.0}, {g_attachTime, takes ? 700.0 : 0.0}}); // longer than a query
		REQUIRE(f.gui->guiCreate(plugin::WindowApi::Win32, false));
		CHECK(f.gui->guiSetScale(1.25) == takes);
		CHECK(f.gui->guiSetScale(1.25) == takes); // again changes nothing
		REQUIRE(f.gui->guiShow());
		HWND frame = frameOf(*f.remote);
		REQUIRE(frame != nullptr);
		HWND view = FindWindowExW(frame, nullptr, L"Static", nullptr);
		REQUIRE(view != nullptr);
		CHECK(IsWindowVisible(view) != FALSE);
		CHECK(AreDpiAwarenessContextsEqual(awareness(view), awareness(frame)) != FALSE);
		CHECK(AreDpiAwarenessContextsEqual(awareness(frame),
				  takes ? DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 : DPI_AWARENESS_CONTEXT_UNAWARE) != FALSE);
		CHECK(contentOf(view) == contentOf(frame));
		f.gui->guiDestroy();
		CHECK(IsWindow(view) == FALSE);
	}

	// It can't be made again as aware as the frame: it doesn't open, rather than with an empty frame.
	f.set({{g_scale, 1.0}, {g_early, 2.0}, {g_attachTime, 0.0}});
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::Win32, false));
	CHECK(!f.gui->guiSetScale(1.25));
	CHECK(!f.gui->guiShow());
	f.gui->guiDestroy();
	CHECK(frameOf(*f.remote) == nullptr);
}

TEST_CASE("the host process answers the engine while Windows moves a frame", "[integration]")
{
	Fixture f;
	HWND frame = f.open();
	HWND view = FindWindowExW(frame, nullptr, L"Static", nullptr);
	REQUIRE(view != nullptr);
	// Windows announces the move and then runs a message loop of its own, which the test plugin's view stands in for:
	// dragging the window would take the user's mouse.
	PostMessageW(frame, WM_ENTERSIZEMOVE, 0, 0);
	PostMessageW(view, WM_APP, 0, 0);
	REQUIRE(eventually([&] { return GetPropW(view, L"loop") != nullptr; }));
	uint32_t width = 0;
	uint32_t height = 0;
	CHECK(f.gui->guiSize(width, height));
	CHECK(width == 640);
	// Even destroying the frame, which ends the loop.
	f.gui->guiDestroy();
	CHECK(IsWindow(frame) == FALSE);
	CHECK(f.gui->guiCreate(plugin::WindowApi::Win32, false));
}

TEST_CASE("an editor's frame reports where it is on the desktop and follows a move", "[integration]")
{
	Fixture f;
	auto* frame = plugin::extension<plugin::GuiFrame>(*f.remote);
	REQUIRE(frame != nullptr);
	plugin::EditorArea bounds;
	CHECK(!frame->guiFrameBounds(bounds)); // no editor is open

	HWND window = f.open();
	REQUIRE(frame->guiFrameBounds(bounds));
	// The frame's outer rectangle, also where no monitor shows it.
	const auto outerOf = [](HWND each)
	{
		const DPI_AWARENESS_CONTEXT before = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
		RECT outer = {};
		GetWindowRect(each, &outer);
		SetThreadDpiAwarenessContext(before);
		return std::array<LONG, 4>{outer.left, outer.top, outer.right - outer.left, outer.bottom - outer.top};
	};
	const std::array<LONG, 4> outer = outerOf(window);
	CHECK(bounds.x == outer[0]);
	CHECK(bounds.y == outer[1]);
	CHECK(bounds.width == static_cast<uint32_t>(outer[2]));
	CHECK(bounds.height == static_cast<uint32_t>(outer[3]));
	// The engine hears of it, and of a move by the user.
	REQUIRE(eventually([&] { return f.host.frameMoves.load() > 0; }));
	CHECK(f.host.frameX.load() == outer[0]);
	CHECK(f.host.frameY.load() == outer[1]);
	CHECK(f.host.frameWidth.load() == static_cast<uint32_t>(outer[2]));
	CHECK(f.host.frameHeight.load() == static_cast<uint32_t>(outer[3]));
	const int moves = f.host.frameMoves.load();
	SetWindowPos(window, nullptr, outer[0] + 40, outer[1] + 30, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
	REQUIRE(eventually([&] { return f.host.frameMoves.load() > moves; }));
	CHECK(f.host.frameX.load() == outer[0] + 40);
	CHECK(f.host.frameY.load() == outer[1] + 30);
	// A floating editor has no frame.
	f.gui->guiDestroy();
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::Win32, true));
	REQUIRE(f.gui->guiShow());
	CHECK(!frame->guiFrameBounds(bounds));
	f.gui->guiDestroy();
}

TEST_CASE(
	"Allow Window to be Resized runs an editor that takes a scale without per-monitor DPI awareness", "[integration]")
{
	const auto aware = [](HWND window)
	{
		return AreDpiAwarenessContextsEqual(
				   GetWindowDpiAwarenessContext(window), DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE;
	};
	const auto awareness = [](HWND view) { return reinterpret_cast<uintptr_t>(RemovePropW(view, L"awareness")); };
	Fixture f("test:editor");
	auto* frameExtension = plugin::extension<plugin::GuiFrame>(*f.remote);
	REQUIRE(frameExtension != nullptr);
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	f.set({{g_scale, 1.0}}); // follows the scale and would take it
	REQUIRE(frameExtension->guiSetAllowWindowResize(true));
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::Win32, false));
	CHECK(!f.gui->guiSetScale(0.75));
	REQUIRE(f.gui->guiShow());
	HWND frame = frameOf(*f.remote);
	REQUIRE(frame != nullptr);
	CHECK(!aware(frame));
	// The editor gets no scale and is unaware too, so Windows scales the whole frame as the OS does.
	CHECK(contentOf(frame) == std::pair<uint32_t, uint32_t>(640, 480));
	HWND view = FindWindowExW(frame, nullptr, L"Static", nullptr);
	REQUIRE(view != nullptr);
	CHECK(awareness(view) == 1);
	// Another scale has no effect on it while it shows.
	CHECK(!f.gui->guiSetScale(1.25));
	CHECK(!aware(frame));
	CHECK(contentOf(frame) == std::pair<uint32_t, uint32_t>(640, 480));
	f.gui->guiDestroy();

	// Off again, the same editor takes the scale.
	REQUIRE(frameExtension->guiSetAllowWindowResize(false));
	REQUIRE(f.gui->guiCreate(plugin::WindowApi::Win32, false));
	REQUIRE(f.gui->guiSetScale(0.75));
	REQUIRE(f.gui->guiShow());
	frame = frameOf(*f.remote);
	REQUIRE(frame != nullptr);
	CHECK(aware(frame));
	f.gui->guiDestroy();
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
}
#endif
