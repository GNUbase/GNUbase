// SPDX-License-Identifier: GPL-3.0-or-later
// The frames on Windows. macOS' are in editorframes.mm, Linux' in editorframesx11.cpp.
#include "pluginhost/editorframes.h"

#include "platform/log.h"
#include "platform/winutf8.h"
#include "pluginhost/keyusages.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <ole2.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <array>
#include <exception>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::pluginhost
{
	namespace
	{
		using plugin::EditorArea;
		using plugin::WindowApi;
		using plugin::WindowHandle;
		using plugin::remote::EditorFrame;
		using plugin::remote::EditorFrameListener;
		using plugin::remote::FloatingEditor;

		constexpr const wchar_t* g_frameClass = L"GNUbasePluginEditor";
		constexpr UINT_PTR g_floatingSubclass = 1;
		constexpr UINT_PTR g_serveTimer = 1;
		constexpr UINT g_servePeriod = 20;           // ms, as often as the host's main loop
		constexpr UINT g_renderFullContent = 2;      // PW_RENDERFULLCONTENT, which older SDK headers lack
		constexpr ULONGLONG g_blankPictureMs = 1000; // how long a picture of one color is taken again
		constexpr int g_nowhere = -32000; // left of and above every monitor, where Windows also puts minimized windows
		constexpr int g_maxMessages =
			1000; // per pump, so a window that floods the queue can't keep the host from serving

		// What the window procedure and the foreground hook need, which Windows gives no context.
		bool g_visible = false;
		uint32_t g_engine = 0;
		HWINEVENTHOOK g_foregroundHook = nullptr;
		HWND g_foreground = nullptr; // the active window, of any process, as the hook last heard
		HWINEVENTHOOK g_minimizeHook = nullptr;
		bool g_minimized = false;      // GNUbase is minimized, and the host's windows with it
		std::vector<HWND> g_withdrawn; // the windows that show again when it is restored
		ATOM g_frameAtom = 0;          // the frames' window class
		class Win32Floating;
		std::map<HWND, Win32Floating*> g_floating; // the floating editors' windows on this thread

		// What this thread sees of windows and sizes, and what its new windows are: aware of the monitors' scales, or
		// scaled by Windows, as everything is in this process by default.
		class ThreadDpi
		{
		public:
			explicit ThreadDpi(bool aware)
				: m_before(SetThreadDpiAwarenessContext(
					  aware ? DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 : DPI_AWARENESS_CONTEXT_UNAWARE))
			{
			}
			~ThreadDpi()
			{
				if (m_before != nullptr)
					SetThreadDpiAwarenessContext(m_before);
			}
			ThreadDpi(const ThreadDpi&) = delete;
			ThreadDpi& operator=(const ThreadDpi&) = delete;
			ThreadDpi(ThreadDpi&&) = delete;
			ThreadDpi& operator=(ThreadDpi&&) = delete;

		private:
			DPI_AWARENESS_CONTEXT m_before;
		};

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

		// The host's visible windows, front to back.
		std::vector<HWND> hostWindows()
		{
			std::vector<HWND> windows;
			EnumThreadWindows(
				GetCurrentThreadId(),
				[](HWND window, LPARAM list) -> BOOL
				{
					if (IsWindowVisible(window) != FALSE)
						reinterpret_cast<std::vector<HWND>*>(list)->push_back(window);
					return TRUE;
				},
				reinterpret_cast<LPARAM>(&windows));
			return windows;
		}

		// Hides the host's windows, the plugins' own too, while GNUbase is minimized: they have no owner that would
		// take them along.
		void setMinimized(bool minimized)
		{
			if (minimized == std::exchange(g_minimized, minimized))
				return;
			const std::vector<HWND> windows = minimized ? hostWindows() : std::exchange(g_withdrawn, {});
			if (minimized)
				g_withdrawn = windows;
			for (HWND window : windows)
				if (IsWindow(window) != FALSE)
					SetWindowPos(window, nullptr, 0, 0, 0, 0,
						g_keep | SWP_NOZORDER | (minimized ? SWP_HIDEWINDOW : SWP_SHOWWINDOW));
		}

		// Keeps the host's windows in front of GNUbase's without a relationship between the windows, which would tie
		// the processes' input queues together: they are topmost while GNUbase or one of its plugin hosts is the active
		// application, and otherwise right behind the application that is.
		void order()
		{
			const bool front = gnubaseActive();
			// Front to back, each behind the one before it: they keep their order.
			HWND behind = activeAmong(front);
			for (HWND window : hostWindows())
			{
				if (GetWindow(window, GW_OWNER) != nullptr)
					continue; // such as a plugin's menu or dialog, which follows its owner
				if (topmost(window) != front)
					place(window, front, behind);
				behind = window;
			}
		}

		// Puts GNUbase's window under a docked frame in front of the others: a click into that, which looks like a part
		// of the window, makes only this process the active one, which then may do so. The editor keeps the keys.
		void raiseEngineUnder(HWND frame)
		{
			const ThreadDpi pixels(true);
			struct Search
			{
				RECT area = {};
				HWND found = nullptr;
			} search;
			GetWindowRect(frame, &search.area);
			EnumWindows( // front to back
				[](HWND window, LPARAM context) -> BOOL
				{
					auto& wanted = *reinterpret_cast<Search*>(context);
					DWORD process = 0;
					GetWindowThreadProcessId(window, &process);
					RECT bounds = {};
					RECT common = {};
					if (process != g_engine || IsWindowVisible(window) == FALSE || IsIconic(window) != FALSE ||
						topmost(window) || GetWindowRect(window, &bounds) == FALSE ||
						IntersectRect(&common, &bounds, &wanted.area) == FALSE)
						return TRUE;
					wanted.found = window;
					return FALSE;
				},
				reinterpret_cast<LPARAM>(&search));
			if (search.found != nullptr) // without waiting for GNUbase's thread
				SetWindowPos(search.found, HWND_TOP, 0, 0, 0, 0, g_keep | SWP_ASYNCWINDOWPOS);
		}

		void CALLBACK foregroundChanged(HWINEVENTHOOK /*hook*/, DWORD /*event*/, HWND window, LONG /*object*/,
			LONG /*child*/, DWORD /*thread*/, DWORD /*time*/)
		{
			if (window == nullptr)
				return;
			g_foreground = window;
			DWORD process = 0;
			GetWindowThreadProcessId(window, &process);
			if (g_minimized && process == g_engine && IsIconic(window) == FALSE)
				setMinimized(false); // e.g. a new window of GNUbase's
			order();
		}

		// Whether every window GNUbase shows is minimized. The one an event is about counts as the event says, since
		// Windows sends it before or after the change.
		bool engineMinimized(HWND changed, bool minimized)
		{
			struct Search
			{
				HWND changed;
				bool minimized;
				bool any = false;
				bool open = false;
			} search{changed, minimized};
			EnumWindows(
				[](HWND window, LPARAM context) -> BOOL
				{
					auto& found = *reinterpret_cast<Search*>(context);
					DWORD process = 0;
					GetWindowThreadProcessId(window, &process);
					if (process != g_engine || IsWindowVisible(window) == FALSE ||
						GetWindow(window, GW_OWNER) != nullptr)
						return TRUE;
					found.any = true;
					if (!(window == found.changed ? found.minimized : IsIconic(window) != FALSE))
						found.open = true;
					return TRUE;
				},
				reinterpret_cast<LPARAM>(&search));
			return search.any && !search.open;
		}

		void CALLBACK minimizeChanged(HWINEVENTHOOK /*hook*/, DWORD event, HWND window, LONG object, LONG /*child*/,
			DWORD /*thread*/, DWORD /*time*/)
		{
			if (window == nullptr || object != OBJID_WINDOW)
				return;
			setMinimized(engineMinimized(window, event == EVENT_SYSTEM_MINIMIZESTART));
			order(); // another application may have become the active one while they were hidden
		}

		// A key's USB HID usage by the scan code of its message, or 0.
		uint32_t hidUsage(WPARAM key, LPARAM details)
		{
			auto code = static_cast<UINT>((details >> 16) & 0xFF);
			bool extended = (details & (LPARAM{1} << 24)) != 0;
			if (code == 0) // from a program that sent only the virtual key
			{
				const UINT full = MapVirtualKeyW(static_cast<UINT>(key), MAPVK_VK_TO_VSC_EX);
				code = full & 0xFF;
				// Windows gives the arrows and the keys around them the place of the keypad's.
				extended = (full & 0xFF00) == 0xE000 || (key >= VK_PRIOR && key <= VK_DOWN) || key == VK_INSERT ||
					key == VK_DELETE;
			}
			if (extended)
			{
				switch (code)
				{
				case 0x1C: // keypad Enter
					return 88;
				case 0x35: // keypad /
					return 84;
				case 0x37: // Print Screen
					return 70;
				case 0x45: // Num Lock
					return 83;
				case 0x47: // Home
					return 74;
				case 0x48: // Up
					return 82;
				case 0x49: // Page Up
					return 75;
				case 0x4B: // Left
					return 80;
				case 0x4D: // Right
					return 79;
				case 0x4F: // End
					return 77;
				case 0x50: // Down
					return 81;
				case 0x51: // Page Down
					return 78;
				case 0x52: // Insert
					return 73;
				case 0x53: // Delete
					return 76;
				case 0x5D: // the menu key
					return 101;
				default: // the modifiers on the right, the Windows keys and media keys
					return 0;
				}
			}
			return usageOfScanCode(code);
		}

		bool isKey(UINT message)
		{
			return message == WM_KEYDOWN || message == WM_KEYUP || message == WM_SYSKEYDOWN || message == WM_SYSKEYUP;
		}

		// A mouse button that went down, which GNUbase's editor header closes its menus with (#69).
		bool isPress(UINT message)
		{
			return message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN || message == WM_MBUTTONDOWN ||
				message == WM_XBUTTONDOWN;
		}

		struct KeyState
		{
			std::map<uint32_t, uint32_t> held; // the keys GNUbase got, which are down: characters by scancode
			MSG passed = {};                   // the key GNUbase got before the editor's view did, which may send it on
		};

		bool sameKey(const MSG& first, UINT message, WPARAM wParam, LPARAM lParam)
		{
			return first.message == message && first.wParam == wParam && first.lParam == lParam;
		}

		// A key that the editor has no use for, and whether GNUbase takes it.
		bool forwardKey(EditorFrameListener& listener, KeyState& state, UINT message, WPARAM wParam, LPARAM lParam)
		{
			const uint32_t scancode = hidUsage(wParam, lParam);
			const bool system = message == WM_SYSKEYDOWN || message == WM_SYSKEYUP;
			if (scancode == 0 || (system && wParam == VK_F4)) // Alt+F4 closes the window
				return false;
			const auto held = [](int code) { return GetKeyState(code) < 0; };
			plugin::KeyEvent event;
			event.scancode = scancode;
			// The character on the key, whatever the modifiers make of it: key commands are bound to that.
			event.character = MapVirtualKeyW(static_cast<UINT>(wParam), MAPVK_VK_TO_CHAR) & 0xFFFF;
			event.modifiers = (held(VK_SHIFT) ? plugin::KeyEvent::Shift : 0U) |
				(held(VK_CONTROL) ? plugin::KeyEvent::Control : 0U) |
				(held(VK_MENU) || (lParam & (LPARAM{1} << 29)) != 0 ? plugin::KeyEvent::Alt : 0U) |
				(held(VK_LWIN) || held(VK_RWIN) ? plugin::KeyEvent::Command : 0U);
			event.down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
			event.repeat = event.down && (lParam & (LPARAM{1} << 30)) != 0;
			if (event.down)
				state.held[scancode] = event.character;
			else if (state.held.erase(scancode) == 0)
				return false; // GNUbase didn't get the press
			listener.frameKey(event);
			return true;
		}

		// Another window gets the keys from now on, their releases too.
		void releaseHeldKeys(EditorFrameListener& listener, KeyState& state)
		{
			for (const auto& [scancode, character] : std::exchange(state.held, {}))
			{
				plugin::KeyEvent event;
				event.scancode = scancode;
				event.character = character;
				event.down = false;
				listener.frameKey(event);
			}
		}

		// A key message goes to a window of the editor: passes it to GNUbase if that window has no use for it. Returns
		// whether the window must not get it then. `root`: the window is a floating editor's own top-level window,
		// which has no parent; its view sends the keys it didn't use on to it.
		bool passKey(EditorFrameListener& listener, KeyState& state, const MSG& message, bool root)
		{
			if (root && sameKey(state.passed, message.message, message.wParam, message.lParam))
			{
				state.passed = {};
				return true; // the view sent it on, and GNUbase got it already
			}
			state.passed = {};
			// What a window answers a dialog about the keys it wants. A text field wants them, and so do the views of
			// common plugin frameworks, which send the frame the keys they didn't use.
			const LRESULT wants =
				SendMessageW(message.hwnd, WM_GETDLGCODE, message.wParam, reinterpret_cast<LPARAM>(&message));
			const bool arrow = message.wParam >= VK_LEFT && message.wParam <= VK_DOWN;
			if ((wants & (DLGC_WANTALLKEYS | DLGC_WANTCHARS | DLGC_HASSETSEL | (arrow ? DLGC_WANTARROWS : 0))) != 0)
				return false;
			if (!forwardKey(listener, state, message.message, message.wParam, message.lParam))
				return false;
			// Other keys still go to the window, which may use them without saying so. With Alt they would open the
			// frame's menu.
			if (message.message == WM_SYSKEYDOWN || message.message == WM_SYSKEYUP)
				return true;
			if (!root)
				state.passed = message; // a view may send it on to its frame, or to its floating window
			return false;
		}

		class Win32Frame final : public EditorFrame
		{
		public:
			Win32Frame(const std::string& title, EditorFrameListener& listener, std::function<void()> serve)
				: m_title(wide(title)), m_listener(listener), m_serve(std::move(serve))
			{
				m_window = create(false);
			}

			~Win32Frame() override { destroy(m_window); }

			Win32Frame(const Win32Frame&) = delete;
			Win32Frame& operator=(const Win32Frame&) = delete;
			Win32Frame(Win32Frame&&) = delete;
			Win32Frame& operator=(Win32Frame&&) = delete;

			bool created() const { return m_window != nullptr; }

			WindowHandle window() const override
			{
				return {WindowApi::Win32, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(m_window)), {}};
			}

			bool bounds(EditorArea& result) const override
			{
				if (m_docked)
					return false;
				const ThreadDpi dpi(true);
				RECT outer = {};
				if (GetWindowRect(m_window, &outer) == FALSE || outer.right <= outer.left || outer.bottom <= outer.top)
					return false;
				result.x = outer.left;
				result.y = outer.top;
				result.width = static_cast<uint32_t>(outer.right - outer.left);
				result.height = static_cast<uint32_t>(outer.bottom - outer.top);
				return true;
			}

			double scale() const override
			{
				const ThreadDpi aware(true);
				UINT horizontal = USER_DEFAULT_SCREEN_DPI;
				UINT vertical = USER_DEFAULT_SCREEN_DPI;
				if (FAILED(GetDpiForMonitor(MonitorFromWindow(m_window, MONITOR_DEFAULTTONEAREST), MDT_EFFECTIVE_DPI,
						&horizontal, &vertical)))
					return 1.0;
				return static_cast<double>(horizontal) / USER_DEFAULT_SCREEN_DPI;
			}

			bool setScales(bool scales) override
			{
				if (scales == m_scales)
					return false;
				HWND window = create(scales); // a window can't change it
				if (window == nullptr)
					return false;
				destroy(std::exchange(m_window, window));
				m_scales = scales;
				m_haveBounds = false;
				return true;
			}

			std::shared_ptr<void> threadContext() const override { return std::make_shared<ThreadDpi>(m_scales); }

			void setSize(uint32_t width, uint32_t height) override
			{
				const ThreadDpi dpi(m_scales);
				RECT outer = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
				addBorders(outer);
				const bool before = std::exchange(m_setting, true);
				SetWindowPos(m_window, nullptr, 0, 0, outer.right - outer.left, outer.bottom - outer.top,
					SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
				m_setting = before;
			}

			void setResizable(bool resizable) override
			{
				const ThreadDpi dpi(m_scales);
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
				if (g_minimized) // it shows with GNUbase
				{
					forget(m_window);
					g_withdrawn.push_back(m_window);
					return;
				}
				SetWindowPos(m_window, nullptr, 0, 0, 0, 0, g_keep | SWP_NOZORDER | SWP_SHOWWINDOW);
				m_haveBounds = false;
				notifyBounds();
			}

			void hide() override
			{
				forget(m_window);
				const bool before = std::exchange(m_setting, true); // Windows sends WM_SIZE with the first ShowWindow
				ShowWindow(m_window, SW_HIDE);
				m_setting = before;
			}

			bool capture(plugin::EditorImage& image) override
			{
				const ThreadDpi dpi(m_scales);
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
					// the picture of a new window is black or its background. On a busy machine, or while the
					// monitors are off, that takes more than the one frame DwmFlush waits for, so a picture of one
					// color is taken again for a while. Without a compositor, Windows has them paint into it.
					RedrawWindow(m_window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
					const HGDIOBJ before = SelectObject(context, bitmap);
					const auto* const pixels = static_cast<const uint32_t*>(bits);
					const size_t count = static_cast<size_t>(area.right) * static_cast<size_t>(area.bottom);
					const auto blank = [pixels, count]
					{
						return std::all_of(pixels, pixels + count,
							[pixels](uint32_t pixel) { return ((pixel ^ *pixels) & 0xFFFFFFU) == 0; });
					};
					const ULONGLONG start = GetTickCount64();
					UINT content = 0;
					do
					{
						content = SUCCEEDED(DwmFlush()) ? g_renderFullContent : 0;
						captured = PrintWindow(m_window, context, PW_CLIENTONLY | content) != FALSE;
						GdiFlush();
					} while (captured && content != 0 && blank() && GetTickCount64() - start < g_blankPictureMs);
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
				const ThreadDpi dpi(m_scales);
				m_docked = area != nullptr;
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
					// GNUbase's area is in the monitors' own pixels, whatever the frame sees.
					const ThreadDpi pixels(true);
					SetWindowPos(m_window, nullptr, g_visible ? area->x : g_nowhere, g_visible ? area->y : g_nowhere,
						static_cast<int>(area->width), static_cast<int>(area->height), keep);
				}
				m_setting = before;
				RECT content = {};
				GetClientRect(m_window, &content);
				width = static_cast<uint32_t>(content.right);
				height = static_cast<uint32_t>(content.bottom);
				return true;
			}

			// Before a key's or a mouse button's message goes to a view of the editor: passes a key to GNUbase if
			// that view has no use for it, and tells of the press, which closes the menu GNUbase's editor header has
			// open (#69). Returns whether the view must not get the message then.
			static bool pass(const MSG& message)
			{
				const bool key = isKey(message.message);
				const bool press = isPress(message.message);
				// A key that the frame itself gets is its own, which keySentOn passes on; a press on the frame is the
				// user's too, and a click into the editor's view reaches it as one on the view below.
				HWND root = key || press ? GetAncestor(message.hwnd, GA_ROOT) : nullptr;
				if (root == nullptr || (key && root == message.hwnd) || GetClassLongPtrW(root, GCW_ATOM) != g_frameAtom)
					return false;
				auto* frame = reinterpret_cast<Win32Frame*>(GetWindowLongPtrW(root, GWLP_USERDATA));
				if (frame == nullptr)
					return false;
				if (!key)
				{
					if (frame->m_docked)
						raiseEngineUnder(root);
					frame->m_listener.framePressed();
					return false; // the editor gets its press
				}
				return passKey(frame->m_listener, frame->m_keyState, message, false);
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

			HWND create(bool scales)
			{
				const ThreadDpi dpi(scales);
				HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | (g_visible ? 0 : WS_EX_NOACTIVATE), g_frameClass,
					m_title.c_str(), g_style, g_visible ? CW_USEDEFAULT : g_nowhere,
					g_visible ? CW_USEDEFAULT : g_nowhere, CW_USEDEFAULT, CW_USEDEFAULT, nullptr, nullptr,
					GetModuleHandleW(nullptr), nullptr);
				if (window != nullptr)
					SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
				return window;
			}

			static void destroy(HWND window)
			{
				if (window == nullptr)
					return;
				forget(window);
				SetWindowLongPtrW(window, GWLP_USERDATA, 0);
				DestroyWindow(window);
			}

			// It doesn't show again when GNUbase is restored.
			static void forget(HWND window)
			{
				g_withdrawn.erase(std::remove(g_withdrawn.begin(), g_withdrawn.end(), window), g_withdrawn.end());
			}

			void addBorders(RECT& rectangle) const
			{
				AdjustWindowRectExForDpi(&rectangle, static_cast<DWORD>(GetWindowLongPtrW(m_window, GWL_STYLE)), FALSE,
					static_cast<DWORD>(GetWindowLongPtrW(m_window, GWL_EXSTYLE)), GetDpiForWindow(m_window));
			}

			// A key that a view of the editor sent on to its frame.
			bool keySentOn(UINT message, WPARAM wParam, LPARAM lParam)
			{
				const MSG passed = std::exchange(m_keyState.passed, {});
				return sameKey(passed, message, wParam, lParam) ||
					forwardKey(m_listener, m_keyState, message, wParam, lParam);
			}

			void scaled(double scale, const RECT* suggested)
			{
				if (!m_scales)
					return;
				// Its size is the old one scaled, and the editor decides on that. A docked one stays over its area.
				if (suggested != nullptr && !m_docked)
				{
					const bool before = std::exchange(m_setting, true);
					SetWindowPos(m_window, nullptr, suggested->left, suggested->top, 0, 0,
						SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
					m_setting = before;
				}
				m_listener.frameScaled(scale);
				notifyBounds();
			}

			// Tells the plug-in's stub where the frame is, so that GNUbase's editor header follows it.
			void notifyBounds()
			{
				if (m_docked || IsWindowVisible(m_window) == FALSE)
					return;
				const ThreadDpi dpi(true);
				RECT outer = {};
				if (GetWindowRect(m_window, &outer) == FALSE || outer.right <= outer.left || outer.bottom <= outer.top)
					return;
				const int32_t x = outer.left;
				const int32_t y = outer.top;
				const uint32_t width = static_cast<uint32_t>(outer.right - outer.left);
				const uint32_t height = static_cast<uint32_t>(outer.bottom - outer.top);
				if (m_haveBounds && x == m_reportedX && y == m_reportedY && width == m_reportedWidth &&
					height == m_reportedHeight)
					return;
				m_haveBounds = true;
				m_reportedX = x;
				m_reportedY = y;
				m_reportedWidth = width;
				m_reportedHeight = height;
				m_listener.frameMoved(x, y, width, height);
			}

			// Whether the message needs nothing more. The frame may be gone after WM_TIMER.
			bool handle(UINT message, WPARAM wParam, LPARAM lParam)
			{
				if (isKey(message))
					return keySentOn(message, wParam, lParam);
				switch (message)
				{
				case WM_ACTIVATE:
					if (LOWORD(wParam) == WA_INACTIVE)
						releaseHeldKeys(m_listener, m_keyState);
					return false;
				case WM_DPICHANGED:
					scaled(static_cast<double>(HIWORD(wParam)) / USER_DEFAULT_SCREEN_DPI,
						reinterpret_cast<const RECT*>(lParam));
					return true;
				case WM_CLOSE:
					m_listener.frameClosed();
					return true;
				case WM_SYSCOMMAND:
					// Alt, Alt+Space or F10 would open the frame's menu, whose loop takes the next key. Windows doesn't
					// see the key that GNUbase got while Alt was down, so it takes every Alt for one pressed alone.
					return (wParam & 0xFFF0) == SC_KEYMENU;
				case WM_SETFOCUS:
					if (HWND view = GetWindow(m_window, GW_CHILD); view != nullptr)
						SetFocus(view);
					return true;
				case WM_MOVE:
					notifyBounds();
					return false;
				case WM_SIZING:
					adjust(wParam, *reinterpret_cast<RECT*>(lParam));
					return true;
				case WM_SIZE:
					if (wParam != SIZE_MINIMIZED)
					{
						if (!m_setting)
							m_listener.frameResized(LOWORD(lParam), HIWORD(lParam));
						notifyBounds();
					}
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
					const ThreadDpi dpi(false);                  // not as this window sees them: for every plugin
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

			std::wstring m_title;
			EditorFrameListener& m_listener;
			std::function<void()> m_serve;
			HWND m_window = nullptr;
			bool m_setting = false; // the size changes by a call, not by the user
			bool m_docked = false;  // over an area of the desktop
			bool m_scales = false;  // the editor draws at the monitor's scale; otherwise Windows scales the window
			bool m_haveBounds = false;
			int32_t m_reportedX = 0;
			int32_t m_reportedY = 0;
			uint32_t m_reportedWidth = 0;
			uint32_t m_reportedHeight = 0;
			KeyState m_keyState;
		};

		// A floating editor has no frame of the host process: the plugin makes its own windows on the host's main
		// thread. The host process finds them right after the plugin creates and shows the editor, and passes their
		// unhandled keys to GNUbase, as the frame does for an embedded editor's views.
		class Win32Floating final : public FloatingEditor
		{
		public:
			explicit Win32Floating(EditorFrameListener& listener) : m_listener(listener) { threadWindows(m_known); }

			~Win32Floating() override
			{
				for (HWND window : m_windows)
				{
					if (IsWindow(window) != FALSE)
						RemoveWindowSubclass(window, &subclassProcedure, g_floatingSubclass);
					const auto found = g_floating.find(window);
					if (found != g_floating.end() && found->second == this)
						g_floating.erase(found);
				}
			}

			Win32Floating(const Win32Floating&) = delete;
			Win32Floating& operator=(const Win32Floating&) = delete;
			Win32Floating(Win32Floating&&) = delete;
			Win32Floating& operator=(Win32Floating&&) = delete;

			void created() override { discover(); }
			void beforeShow() override
			{
				m_known.clear();
				threadWindows(m_known);
			}
			void shown() override { discover(); }

			// Before a key goes to a view of the editor: passes it to GNUbase if the view has no use for it.
			// Returns whether the view must not get it then.
			bool pass(const MSG& message) { return passKey(m_listener, m_keyState, message, false); }

			void forget(HWND window)
			{
				const auto found = g_floating.find(window);
				if (found != g_floating.end() && found->second == this)
					g_floating.erase(found);
				m_windows.erase(window);
			}

		private:
			static void threadWindows(std::set<HWND>& windows)
			{
				EnumThreadWindows(
					GetCurrentThreadId(),
					[](HWND window, LPARAM list) -> BOOL
					{
						reinterpret_cast<std::set<HWND>*>(list)->insert(window);
						return TRUE;
					},
					reinterpret_cast<LPARAM>(&windows));
			}

			// The top-level windows of this thread that weren't there before are the editor's.
			void discover()
			{
				std::set<HWND> current;
				threadWindows(current);
				for (HWND window : current)
				{
					if (!m_known.insert(window).second)
						continue;
					if (GetClassLongPtrW(window, GCW_ATOM) == g_frameAtom || g_floating.count(window) != 0)
						continue;
					if (SetWindowSubclass(
							window, &subclassProcedure, g_floatingSubclass, reinterpret_cast<DWORD_PTR>(this)) == FALSE)
						continue;
					g_floating[window] = this;
					m_windows.insert(window);
				}
			}

			// Before a message goes on to one of the editor's own windows: passes its keys to GNUbase and keeps
			// the menu and releases as for an embedded editor's frame. Returns whether it took the message.
			bool handle(HWND window, UINT message, WPARAM wParam, LPARAM lParam, LRESULT& result)
			{
				if (isKey(message))
				{
					MSG key = {};
					key.hwnd = window;
					key.message = message;
					key.wParam = wParam;
					key.lParam = lParam;
					result = 0;
					return passKey(m_listener, m_keyState, key, true);
				}
				if (message == WM_ACTIVATE)
				{
					if (LOWORD(wParam) == WA_INACTIVE)
						releaseHeldKeys(m_listener, m_keyState);
					return false;
				}
				if (message == WM_SYSCOMMAND && (wParam & 0xFFF0) == SC_KEYMENU)
				{
					result = 0; // Alt, Alt+Space or F10 would open the window's menu
					return true;
				}
				return false;
			}

			static LRESULT CALLBACK subclassProcedure(
				HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR data)
			{
				auto* floating = reinterpret_cast<Win32Floating*>(data);
				if (message == WM_NCDESTROY)
				{
					if (floating != nullptr)
						floating->forget(window);
					RemoveWindowSubclass(window, &subclassProcedure, id);
					return DefSubclassProc(window, message, wParam, lParam);
				}
				if (floating != nullptr)
				{
					try
					{
						LRESULT result = 0;
						if (floating->handle(window, message, wParam, lParam, result))
							return result;
					}
					catch (const std::exception& error)
					{
						logging::error("A floating editor's window failed: {}", error.what());
					}
				}
				return DefSubclassProc(window, message, wParam, lParam);
			}

			EditorFrameListener& m_listener;
			KeyState m_keyState;
			std::set<HWND> m_known;   // the top-level windows of this thread seen so far
			std::set<HWND> m_windows; // the editor's windows, which have subclassProcedure in front of theirs
		};

		bool passFloating(const MSG& message)
		{
			if (message.hwnd == nullptr || !isKey(message.message))
				return false;
			HWND root = GetAncestor(message.hwnd, GA_ROOT);
			if (root == nullptr || root == message.hwnd)
				return false; // the editor's own window handles its messages in subclassProcedure
			const auto found = g_floating.find(root);
			return found != g_floating.end() && found->second->pass(message);
		}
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
		g_frameAtom = RegisterClassExW(&frame);
		if (g_frameAtom == 0)
		{
			logging::error("Cannot register the window class for the plugins' editors");
			return;
		}
		g_foreground = GetForegroundWindow();
		g_foregroundHook = SetWinEventHook(
			EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, &foregroundChanged, 0, 0, WINEVENT_OUTOFCONTEXT);
		g_minimizeHook = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr,
			&minimizeChanged, engine, 0, WINEVENT_OUTOFCONTEXT);
		g_minimized = engineMinimized(nullptr, false); // no event comes for what is minimized already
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
		m_floatingFactory = [](WindowApi api, EditorFrameListener& listener) -> std::unique_ptr<FloatingEditor>
		{
			if (api != WindowApi::Win32)
				return nullptr;
			return std::make_unique<Win32Floating>(listener);
		};
	}

	EditorFrames::~EditorFrames()
	{
		if (g_foregroundHook != nullptr)
			UnhookWinEvent(std::exchange(g_foregroundHook, nullptr));
		if (g_minimizeHook != nullptr)
			UnhookWinEvent(std::exchange(g_minimizeHook, nullptr));
		UnregisterClassW(g_frameClass, GetModuleHandleW(nullptr));
	}

	void EditorFrames::pump(const std::function<void()>& serve)
	{
		MSG message = {};
		for (int i = 0; i < g_maxMessages && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE; ++i)
		{
			if (Win32Frame::pass(message) || passFloating(message))
				continue;
			// A plugin's WM_QUIT doesn't end the host: only the engine does.
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
		serve();
	}
}
