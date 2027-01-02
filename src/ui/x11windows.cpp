// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/x11windows.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <dlfcn.h>

#include <string_view>

namespace gnubase::ui
{
	namespace
	{
		constexpr int g_nowhere = -32000; // left of and above every monitor

		// libX11, which SDL has loaded for its windows.
		struct X11Library
		{
			decltype(&XFree) free = nullptr;
			decltype(&XGetClassHint) getClassHint = nullptr;
			decltype(&XGetInputFocus) getInputFocus = nullptr;
			decltype(&XQueryTree) queryTree = nullptr;
			decltype(&XReparentWindow) reparentWindow = nullptr;
			decltype(&XSetErrorHandler) setErrorHandler = nullptr;
			decltype(&XSetInputFocus) setInputFocus = nullptr;
			decltype(&XSync) sync = nullptr;
			decltype(&XUnmapWindow) unmapWindow = nullptr;
			bool loaded = false;

			X11Library()
			{
				void* const library = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
				loaded = library != nullptr && symbol(library, free, "XFree") &&
					symbol(library, getClassHint, "XGetClassHint") &&
					symbol(library, getInputFocus, "XGetInputFocus") && symbol(library, queryTree, "XQueryTree") &&
					symbol(library, reparentWindow, "XReparentWindow") &&
					symbol(library, setErrorHandler, "XSetErrorHandler") &&
					symbol(library, setInputFocus, "XSetInputFocus") && symbol(library, sync, "XSync") &&
					symbol(library, unmapWindow, "XUnmapWindow");
			}

		private:
			template <typename Function> static bool symbol(void* library, Function& function, const char* name)
			{
				function = reinterpret_cast<Function>(dlsym(library, name));
				return function != nullptr;
			}
		};

		const X11Library& x11()
		{
			static const X11Library library;
			return library;
		}

		// While it lives, an error about a window of another process that has just gone is none; Xlib would end
		// the process.
		class IgnoredErrors
		{
		public:
			explicit IgnoredErrors(Display* display) : m_display(display)
			{
				x11().sync(m_display, False);
				m_before = x11().setErrorHandler([](Display*, XErrorEvent*) { return 0; });
			}
			~IgnoredErrors()
			{
				x11().sync(m_display, False);
				x11().setErrorHandler(m_before);
			}
			IgnoredErrors(const IgnoredErrors&) = delete;
			IgnoredErrors& operator=(const IgnoredErrors&) = delete;
			IgnoredErrors(IgnoredErrors&&) = delete;
			IgnoredErrors& operator=(IgnoredErrors&&) = delete;

		private:
			Display* m_display;
			XErrorHandler m_before = nullptr;
		};

		bool isEditor(Display* display, Window window)
		{
			XClassHint names = {};
			if (x11().getClassHint(display, window, &names) == 0)
				return false;
			const bool editor =
				names.res_class != nullptr && std::string_view(names.res_class) == "GNUbasePluginEditor";
			if (names.res_name != nullptr)
				x11().free(names.res_name);
			if (names.res_class != nullptr)
				x11().free(names.res_class);
			return editor;
		}

		Window parentOf(Display* display, Window window)
		{
			Window root = None;
			Window parent = None;
			Window* children = nullptr;
			unsigned int count = 0;
			if (x11().queryTree(display, window, &root, &parent, &children, &count) == 0)
				return None;
			if (children != nullptr)
				x11().free(children);
			return parent;
		}
	}

	void releaseX11Editors(void* display, uint64_t window)
	{
		auto* const server = static_cast<Display*>(display);
		if (server == nullptr || window == 0 || !x11().loaded)
			return;
		const IgnoredErrors ignored(server);
		Window root = None;
		Window parent = None;
		Window* children = nullptr;
		unsigned int count = 0;
		if (x11().queryTree(server, static_cast<Window>(window), &root, &parent, &children, &count) == 0 ||
			children == nullptr)
			return;
		for (unsigned int i = 0; i < count; ++i)
			if (isEditor(server, children[i]))
			{
				x11().unmapWindow(server, children[i]);
				x11().reparentWindow(server, children[i], root, g_nowhere, g_nowhere);
			}
		x11().free(children);
	}

	void takeX11Focus(void* display, uint64_t window)
	{
		auto* const server = static_cast<Display*>(display);
		if (server == nullptr || window == 0 || !x11().loaded)
			return;
		const auto own = static_cast<Window>(window);
		const IgnoredErrors ignored(server);
		Window focus = None;
		int revert = 0;
		x11().getInputFocus(server, &focus, &revert);
		if (focus == own || focus == None || focus == PointerRoot)
			return;
		for (Window each = parentOf(server, focus); each != None; each = parentOf(server, each))
			if (each == own)
			{
				x11().setInputFocus(server, own, RevertToParent, CurrentTime);
				return;
			}
	}
}
