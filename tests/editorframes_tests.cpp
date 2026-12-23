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
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase;
using namespace std::chrono_literals;

namespace
{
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

	bool eventually(const std::function<bool()>& condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + 30s;
		while (!condition())
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(5ms);
		}
		return true;
	}

	// The frame window of a host process with one editor, or null.
	HWND frameOf(uint32_t process)
	{
		std::pair<DWORD, HWND> search{process, nullptr};
		EnumWindows(
			[](HWND window, LPARAM parameter) -> BOOL
			{
				auto& [wanted, found] = *reinterpret_cast<std::pair<DWORD, HWND>*>(parameter);
				DWORD owner = 0;
				GetWindowThreadProcessId(window, &owner);
				wchar_t name[64] = {};
				GetClassNameW(window, name, 64);
				if (owner != wanted || std::wstring_view(name) != L"GNUbasePluginEditor")
					return TRUE;
				found = window;
				return FALSE;
			},
			reinterpret_cast<LPARAM>(&search));
		return search.second;
	}

	std::pair<uint32_t, uint32_t> contentOf(HWND frame)
	{
		RECT content = {};
		GetClientRect(frame, &content);
		return {static_cast<uint32_t>(content.right), static_cast<uint32_t>(content.bottom)};
	}

	// As dragging the border does, but at once.
	void resizeByUser(HWND frame, uint32_t width, uint32_t height)
	{
		RECT outer = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
		AdjustWindowRectEx(&outer, static_cast<DWORD>(GetWindowLongPtrW(frame, GWL_STYLE)), FALSE,
			static_cast<DWORD>(GetWindowLongPtrW(frame, GWL_EXSTYLE)));
		SetWindowPos(frame, nullptr, 0, 0, outer.right - outer.left, outer.bottom - outer.top,
			SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	}

	struct Fixture
	{
		Fixture() : manager(options()), remote(manager.create({"test:gain", "", "GNUbase"}, &host))
		{
			// The host process isn't aware of the monitors' scales, so its windows are measured the same way.
			SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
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

		HWND open()
		{
			REQUIRE(gui->guiCreate(plugin::WindowApi::Win32, false));
			REQUIRE(gui->guiShow());
			HWND frame = frameOf(remote->host()->processId());
			REQUIRE(frame != nullptr);
			return frame;
		}

		EditorHost host;
		engine::plugins::HostManager manager;
		std::unique_ptr<plugin::remote::RemotePlugin> remote;
		plugin::Gui* gui = nullptr;
	};
}

TEST_CASE("an embedded editor opens in a frame window of its host process", "[integration]")
{
	Fixture f;
	const uint32_t process = f.remote->host()->processId();
	CHECK(frameOf(process) == nullptr);
	HWND frame = f.open();

	CHECK(IsWindowVisible(frame) != FALSE);
	CHECK(contentOf(frame) == std::pair<uint32_t, uint32_t>(640, 480));
	wchar_t title[64] = {};
	GetWindowTextW(frame, title, 64);
	CHECK(utf8(title) == f.remote->descriptor().name);
	// The plugin's view is in it, and no relationship to another window ties the processes' input together. The
	// taskbar doesn't show it.
	CHECK(FindWindowExW(frame, nullptr, L"Static", nullptr) != nullptr);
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
	CHECK(frameOf(process) == nullptr);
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

TEST_CASE("an editor's frame is in front of GNUbase's windows and not of another application's", "[integration]")
{
	Fixture f;
	HWND frame = f.open();
	const auto topmost = [](HWND window) { return (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0; };
	// Windows' event for a new active window, without taking the user's: this process is the engine's.
	const auto activate = [](HWND window)
	{ NotifyWinEvent(EVENT_SYSTEM_FOREGROUND, window, OBJID_WINDOW, CHILDID_SELF); };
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
			// Any window of another program.
			HWND other = GetTopWindow(nullptr);
			for (; other != nullptr; other = GetWindow(other, GW_HWNDNEXT))
			{
				DWORD process = 0;
				GetWindowThreadProcessId(other, &process);
				if (!topmost(other) && process != GetCurrentProcessId() && process != f.remote->host()->processId())
					break;
			}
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
