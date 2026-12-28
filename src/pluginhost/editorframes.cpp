// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/editorframes.h"

#ifdef _WIN32

#include "platform/log.h"
#include "platform/winutf8.h"

#include <dwmapi.h>
#include <ole2.h>

#include <algorithm>
#include <exception>
#include <memory>
#include <string>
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

		constexpr const wchar_t* g_frameClass = L"GNUbasePluginEditor";
		constexpr UINT_PTR g_serveTimer = 1;
		constexpr UINT g_servePeriod = 20;      // ms, as often as the host's main loop
		constexpr UINT g_renderFullContent = 2; // PW_RENDERFULLCONTENT, which older SDK headers lack
		constexpr int g_nowhere = -32000; // left of and above every monitor, where Windows also puts minimized windows
		constexpr int g_maxMessages =
			1000; // per pump, so a window that floods the queue can't keep the host from serving

		// What the window procedure and the foreground hook need, which Windows gives no context.
		bool g_visible = false;
		uint32_t g_engine = 0;
		HWINEVENTHOOK g_foregroundHook = nullptr;
		HWND g_foreground = nullptr; // the active window, of any process, as the hook last heard

		// The program a process runs, or empty.
		std::wstring programOf(DWORD process)
		{
			const HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process);
			if (handle == nullptr)
				return {};
			std::wstring path(32768, L'\0');
			auto size = static_cast<DWORD>(path.size());
			const bool known = QueryFullProcessImageNameW(handle, 0, path.data(), &size) != FALSE;
			CloseHandle(handle);
			path.resize(known ? size : 0);
			return path;
		}

		bool topmost(HWND window)
		{
			return (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
		}

		// Whether GNUbase or one of its plugin hosts has the active window.
		bool gnubaseActive()
		{
			DWORD process = 0;
			GetWindowThreadProcessId(g_foreground, &process);
			return process == g_engine || process == GetCurrentProcessId() ||
				programOf(process) == programOf(GetCurrentProcessId());
		}

		constexpr UINT g_keep = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;

		// Puts a window among the topmost ones or the others, right behind another of them. With null, Windows puts it
		// in front of them, or behind some if this process isn't the active one.
		void place(HWND window, bool front, HWND behind)
		{
			SetWindowPos(window, front ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, g_keep);
			if (behind != nullptr && behind != window)
				SetWindowPos(window, behind, 0, 0, 0, 0, g_keep);
		}

		// The active window if it is among the topmost ones or the others, as `front` says; else null.
		HWND activeAmong(bool front)
		{
			return topmost(g_foreground) == front ? g_foreground : nullptr;
		}

		// Keeps the host's windows in front of GNUbase's without a relationship between the windows, which would tie
		// the processes' input queues together: they are topmost while GNUbase or one of its plugin hosts is the active
		// application, and otherwise right behind the application that is.
		void order()
		{
			const bool front = gnubaseActive();
			std::vector<HWND> windows;
			EnumThreadWindows(
				GetCurrentThreadId(),
				[](HWND window, LPARAM list) -> BOOL
				{
					// An owned window, such as a plugin's menu or dialog, follows its owner.
					if (IsWindowVisible(window) != FALSE && GetWindow(window, GW_OWNER) == nullptr)
						reinterpret_cast<std::vector<HWND>*>(list)->push_back(window);
					return TRUE;
				},
				reinterpret_cast<LPARAM>(&windows));
			// Front to back, each behind the one before it: they keep their order.
			HWND behind = activeAmong(front);
			for (HWND window : windows)
			{
				if (topmost(window) != front)
					place(window, front, behind);
				behind = window;
			}
		}

		void CALLBACK foregroundChanged(HWINEVENTHOOK /*hook*/, DWORD /*event*/, HWND window, LONG /*object*/,
			LONG /*child*/, DWORD /*thread*/, DWORD /*time*/)
		{
			if (window == nullptr)
				return;
			g_foreground = window;
			order();
		}

		class Win32Frame final : public EditorFrame
		{
		public:
			Win32Frame(const std::string& title, EditorFrameListener& listener, std::function<void()> serve)
				: m_listener(listener), m_serve(std::move(serve))
			{
				m_window = CreateWindowExW(WS_EX_TOOLWINDOW | (g_visible ? 0 : WS_EX_NOACTIVATE), g_frameClass,
					wide(title).c_str(), g_style, g_visible ? CW_USEDEFAULT : g_nowhere,
					g_visible ? CW_USEDEFAULT : g_nowhere, CW_USEDEFAULT, CW_USEDEFAULT, nullptr, nullptr,
					GetModuleHandleW(nullptr), nullptr);
				if (m_window != nullptr)
					SetWindowLongPtrW(m_window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
			}

			~Win32Frame() override
			{
				if (m_window == nullptr)
					return;
				SetWindowLongPtrW(m_window, GWLP_USERDATA, 0);
				DestroyWindow(m_window);
			}

			Win32Frame(const Win32Frame&) = delete;
			Win32Frame& operator=(const Win32Frame&) = delete;
			Win32Frame(Win32Frame&&) = delete;
			Win32Frame& operator=(Win32Frame&&) = delete;

			bool created() const { return m_window != nullptr; }

			WindowHandle window() const override
			{
				return {WindowApi::Win32, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(m_window)), {}};
			}

			void setSize(uint32_t width, uint32_t height) override
			{
				RECT outer = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
				addBorders(outer);
				const bool before = std::exchange(m_setting, true);
				SetWindowPos(m_window, nullptr, 0, 0, outer.right - outer.left, outer.bottom - outer.top,
					SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
				m_setting = before;
			}

			void setResizable(bool resizable) override
			{
				RECT content = {};
				GetClientRect(m_window, &content);
				SetWindowLongPtrW(m_window, GWL_STYLE,
					(GetWindowLongPtrW(m_window, GWL_STYLE) & ~static_cast<LONG_PTR>(WS_THICKFRAME)) |
						(resizable ? WS_THICKFRAME : 0));
				const bool before = std::exchange(m_setting, true);
				SetWindowPos(m_window, nullptr, 0, 0, 0, 0,
					SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
				m_setting = before;
				setSize(static_cast<uint32_t>(content.right), static_cast<uint32_t>(content.bottom));
			}

			// Without taking the keyboard focus from GNUbase, and at its place already, as ShowWindow would put it in
			// front of another application's window first.
			void show() override
			{
				const bool front = gnubaseActive();
				place(m_window, front, activeAmong(front));
				SetWindowPos(m_window, nullptr, 0, 0, 0, 0, g_keep | SWP_NOZORDER | SWP_SHOWWINDOW);
			}

			void hide() override
			{
				const bool before = std::exchange(m_setting, true); // Windows sends WM_SIZE with the first ShowWindow
				ShowWindow(m_window, SW_HIDE);
				m_setting = before;
			}

			bool capture(plugin::EditorImage& image) override
			{
				RECT area = {};
				GetClientRect(m_window, &area);
				if (IsWindowVisible(m_window) == FALSE || area.right <= 0 || area.bottom <= 0)
					return false;
				const HDC context = CreateCompatibleDC(nullptr);
				BITMAPINFO info = {};
				info.bmiHeader.biSize = sizeof(info.bmiHeader);
				info.bmiHeader.biWidth = area.right;
				info.bmiHeader.biHeight = -area.bottom; // rows from the top
				info.bmiHeader.biPlanes = 1;
				info.bmiHeader.biBitCount = 32;
				void* bits = nullptr;
				const HBITMAP bitmap = CreateDIBSection(context, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
				bool captured = false;
				if (bitmap != nullptr)
				{
					// The window and the views in it paint now, also outside every monitor, and the compositor
					// takes that and what they present with the GPU before it gives the picture: until it has,
					// the picture of a new window is black. Without a compositor, Windows has them paint into it.
					RedrawWindow(m_window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
					const UINT content = SUCCEEDED(DwmFlush()) ? g_renderFullContent : 0;
					const HGDIOBJ before = SelectObject(context, bitmap);
					captured = PrintWindow(m_window, context, PW_CLIENTONLY | content) != FALSE;
					GdiFlush();
					if (captured)
					{
						image.width = static_cast<uint32_t>(area.right);
						image.height = static_cast<uint32_t>(area.bottom);
						const auto* const from = static_cast<const uint8_t*>(bits);
						image.pixels.assign(from, from + (size_t{image.width} * image.height * 4));
						for (size_t i = 0; i < image.pixels.size(); i += 4)
						{
							std::swap(image.pixels[i], image.pixels[i + 2]); // from blue, green, red
							image.pixels[i + 3] = 255;
						}
					}
					SelectObject(context, before);
					DeleteObject(bitmap);
				}
				DeleteDC(context);
				return captured;
			}

			bool dock(const plugin::EditorArea* area, uint32_t& width, uint32_t& height) override
			{
				const LONG_PTR shown = GetWindowLongPtrW(m_window, GWL_STYLE) & WS_VISIBLE;
				SetWindowLongPtrW(m_window, GWL_STYLE,
					static_cast<LONG_PTR>(area != nullptr ? WS_POPUP | WS_CLIPCHILDREN : g_style) | shown);
				const bool before = std::exchange(m_setting, true);
				const UINT keep = SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE;
				if (area == nullptr)
				{
					SetWindowPos(m_window, nullptr, 0, 0, 0, 0, keep | SWP_NOMOVE | SWP_NOSIZE);
				}
				else
				{
					// GNUbase's area is in the monitors' own pixels, whatever Windows makes of this process's.
					const DPI_AWARENESS_CONTEXT own =
						SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
					SetWindowPos(m_window, nullptr, g_visible ? area->x : g_nowhere, g_visible ? area->y : g_nowhere,
						static_cast<int>(area->width), static_cast<int>(area->height), keep);
					SetThreadDpiAwarenessContext(own);
				}
				m_setting = before;
				RECT content = {};
				GetClientRect(m_window, &content);
				width = static_cast<uint32_t>(content.right);
				height = static_cast<uint32_t>(content.bottom);
				return true;
			}

			static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
			{
				auto* frame = reinterpret_cast<Win32Frame*>(GetWindowLongPtrW(window, GWLP_USERDATA));
				try
				{
					if (frame != nullptr && frame->handle(message, wParam, lParam))
						return message == WM_SIZING ? TRUE : 0;
				}
				catch (const std::exception& error)
				{
					logging::error("An editor's frame failed: {}", error.what());
				}
				return DefWindowProcW(window, message, wParam, lParam); // may destroy the frame: a loop of Windows' own
			}

		private:
			static constexpr DWORD g_style = WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;

			void addBorders(RECT& rectangle) const
			{
				AdjustWindowRectEx(&rectangle, static_cast<DWORD>(GetWindowLongPtrW(m_window, GWL_STYLE)), FALSE,
					static_cast<DWORD>(GetWindowLongPtrW(m_window, GWL_EXSTYLE)));
			}

			// Whether the message needs nothing more. The frame may be gone after WM_TIMER.
			bool handle(UINT message, WPARAM wParam, LPARAM lParam)
			{
				switch (message)
				{
				case WM_CLOSE:
					m_listener.frameClosed();
					return true;
				case WM_SETFOCUS:
					if (HWND view = GetWindow(m_window, GW_CHILD); view != nullptr)
						SetFocus(view);
					return true;
				case WM_SIZING:
					adjust(wParam, *reinterpret_cast<RECT*>(lParam));
					return true;
				case WM_SIZE:
					if (!m_setting && wParam != SIZE_MINIMIZED)
						m_listener.frameResized(LOWORD(lParam), HIWORD(lParam));
					return true;
				// Windows runs a loop of its own while the user moves or resizes the window or has its menu open.
				case WM_ENTERSIZEMOVE:
				case WM_ENTERMENULOOP:
					SetTimer(m_window, g_serveTimer, g_servePeriod, nullptr);
					return false;
				case WM_EXITSIZEMOVE:
				case WM_EXITMENULOOP:
					KillTimer(m_window, g_serveTimer);
					return false;
				case WM_TIMER:
				{
					if (wParam != g_serveTimer)
						return false;
					const std::function<void()> serve = m_serve; // outlives the frame
					serve();
					return true;
				}
				default:
					return false;
				}
			}

			// Offers a size the editor takes: the edge the user drags moves, the opposite one stays.
			void adjust(WPARAM edge, RECT& outer)
			{
				RECT borders = {};
				addBorders(borders);
				const LONG horizontal = borders.right - borders.left;
				const LONG vertical = borders.bottom - borders.top;
				auto width = static_cast<uint32_t>(std::max(outer.right - outer.left - horizontal, 1L));
				auto height = static_cast<uint32_t>(std::max(outer.bottom - outer.top - vertical, 1L));
				m_listener.frameAdjustSize(width, height);
				if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT)
					outer.left = outer.right - static_cast<LONG>(width) - horizontal;
				else
					outer.right = outer.left + static_cast<LONG>(width) + horizontal;
				if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT)
					outer.top = outer.bottom - static_cast<LONG>(height) - vertical;
				else
					outer.bottom = outer.top + static_cast<LONG>(height) + vertical;
			}

			EditorFrameListener& m_listener;
			std::function<void()> m_serve;
			HWND m_window = nullptr;
			bool m_setting = false; // the size changes by a call, not by the user
		};
	}

	EditorFrames::EditorFrames(bool visible, uint32_t engine, const std::function<void()>& serve)
	{
		g_visible = visible;
		g_engine = engine;
		// Editors use the clipboard, drag and drop and file dialogs, which need COM's apartment for windows.
		if (FAILED(OleInitialize(nullptr)))
			logging::warning("Cannot initialize OLE for the plugins' editors");
		WNDCLASSEXW frame = {};
		frame.cbSize = sizeof(frame);
		frame.lpfnWndProc = &Win32Frame::procedure;
		frame.hInstance = GetModuleHandleW(nullptr);
		frame.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
		frame.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
		frame.lpszClassName = g_frameClass;
		if (RegisterClassExW(&frame) == 0)
		{
			logging::error("Cannot register the window class for the plugins' editors");
			return;
		}
		g_foreground = GetForegroundWindow();
		g_foregroundHook = SetWinEventHook(
			EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, &foregroundChanged, 0, 0, WINEVENT_OUTOFCONTEXT);
		m_factory = [serve](WindowApi api, const std::string& title,
						EditorFrameListener& listener) -> std::unique_ptr<EditorFrame>
		{
			if (api != WindowApi::Win32)
				return nullptr;
			auto made = std::make_unique<Win32Frame>(title, listener, serve);
			if (!made->created())
				return nullptr;
			return made;
		};
	}

	EditorFrames::~EditorFrames()
	{
		if (g_foregroundHook != nullptr)
			UnhookWinEvent(std::exchange(g_foregroundHook, nullptr));
		UnregisterClassW(g_frameClass, GetModuleHandleW(nullptr));
	}

	void EditorFrames::pump(const std::function<void()>& serve)
	{
		MSG message = {};
		for (int i = 0; i < g_maxMessages && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE; ++i)
		{
			// A plugin's WM_QUIT doesn't end the host: only the engine does.
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
		serve();
	}
}

#else // macOS has its own in editorframes.mm

namespace gnubase::pluginhost
{
	EditorFrames::EditorFrames(bool /*visible*/, uint32_t /*engine*/, const std::function<void()>& /*serve*/)
	{
	}
	EditorFrames::~EditorFrames() = default;
	void EditorFrames::pump(const std::function<void()>& serve)
	{
		serve();
	}
}

#endif
