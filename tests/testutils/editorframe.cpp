// SPDX-License-Identifier: GPL-3.0-or-later
#include "testutils/editorframe.h"

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>

#include <string>
#elif defined(__linux__)
#include "testutils/environment.h"
#include "testutils/xvfb.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#endif

namespace gnubase::test
{
#ifdef _WIN32
	namespace
	{
		HWND frameOf(uint32_t process)
		{
			struct Search
			{
				uint32_t process;
				HWND found = nullptr;
			} search{process};
			EnumWindows(
				[](HWND window, LPARAM data) -> BOOL
				{
					auto& wanted = *reinterpret_cast<Search*>(data);
					wchar_t type[64] = {};
					DWORD owner = 0;
					GetClassNameW(window, type, 64);
					GetWindowThreadProcessId(window, &owner);
					if (owner != wanted.process || std::wstring(type) != L"GNUbasePluginEditor")
						return TRUE;
					wanted.found = window;
					return FALSE;
				},
				reinterpret_cast<LPARAM>(&search));
			return search.found;
		}
	}

	struct FrameDesktop::Server
	{
	};

	FrameDesktop::FrameDesktop() = default;

	bool FrameDesktop::move(uint32_t process, int x, int y) const
	{
		HWND frame = frameOf(process);
		return frame != nullptr &&
			SetWindowPos(frame, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
	}

	bool FrameDesktop::press(uint32_t process) const
	{
		HWND frame = frameOf(process);
		return frame != nullptr && PostMessageW(frame, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(20, 20)) != FALSE;
	}
#elif defined(__linux__)
	struct FrameDesktop::Server
	{
		Server() : display(XOpenDisplay(xvfb.name().c_str())) {}
		~Server()
		{
			if (display != nullptr)
				XCloseDisplay(display);
		}
		Server(const Server&) = delete;
		Server& operator=(const Server&) = delete;
		Server(Server&&) = delete;
		Server& operator=(Server&&) = delete;

		// The window of the process that has a name, as the frames do: None if it has none.
		Window frameOf(uint32_t process) const
		{
			Window root = None;
			Window parent = None;
			Window* windows = nullptr;
			unsigned int count = 0;
			Window found = None;
			if (display == nullptr ||
				XQueryTree(display, DefaultRootWindow(display), &root, &parent, &windows, &count) == 0)
				return None;
			for (unsigned int i = 0; i < count && found == None; ++i)
			{
				Atom type = None;
				int format = 0;
				unsigned long values = 0;
				unsigned long left = 0;
				unsigned char* data = nullptr;
				if (XGetWindowProperty(display, windows[i], XInternAtom(display, "_NET_WM_PID", False), 0, 1, False,
						XA_CARDINAL, &type, &format, &values, &left, &data) == Success &&
					values == 1 && *reinterpret_cast<const unsigned long*>(data) == process)
					found = windows[i];
				if (data != nullptr)
					XFree(data);
			}
			if (windows != nullptr)
				XFree(windows);
			return found;
		}

		Xvfb xvfb;
		Environment environment{"DISPLAY", xvfb.name()};
		Display* display;
	};

	FrameDesktop::FrameDesktop() : m_server(std::make_unique<Server>())
	{
	}

	bool FrameDesktop::move(uint32_t process, int x, int y) const
	{
		const Window frame = m_server->frameOf(process);
		if (frame == None)
			return false;
		XMoveWindow(m_server->display, frame, x, y);
		XSync(m_server->display, False);
		return true;
	}

	bool FrameDesktop::press(uint32_t process) const
	{
		const Window frame = m_server->frameOf(process);
		int x = 0;
		int y = 0;
		Window child = None;
		if (frame == None ||
			XTranslateCoordinates(
				m_server->display, frame, DefaultRootWindow(m_server->display), 20, 20, &x, &y, &child) == 0)
			return false;
		XTestFakeMotionEvent(m_server->display, -1, x, y, CurrentTime);
		XTestFakeButtonEvent(m_server->display, 1, True, CurrentTime);
		XTestFakeButtonEvent(m_server->display, 1, False, CurrentTime);
		XSync(m_server->display, False);
		return true;
	}
#else
	struct FrameDesktop::Server
	{
	};

	FrameDesktop::FrameDesktop() = default;

	bool FrameDesktop::move(uint32_t /*process*/, int /*x*/, int /*y*/) const
	{
		return false;
	}

	bool FrameDesktop::press(uint32_t /*process*/) const
	{
		return false;
	}
#endif

	FrameDesktop::~FrameDesktop() = default;
}
