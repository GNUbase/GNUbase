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
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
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
		void guiKeyUnhandled(const plugin::KeyEvent& /*key*/) override {}

		std::atomic<uint64_t> size{0}; // width in the high half
		std::atomic<int> closed{0};    // 1: closed, 2: closed and destroyed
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

	bool topmost(HWND window)
	{
		return (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
	}

	// Windows' event for a new active window, without taking the user's: this process is the engine's.
	void activate(HWND window)
	{
		NotifyWinEvent(EVENT_SYSTEM_FOREGROUND, window, OBJID_WINDOW, CHILDID_SELF);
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

#endif
