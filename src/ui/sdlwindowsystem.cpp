// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/sdlwindowsystem.h"

#include "platform/log.h"
#ifdef __linux__
#include "ui/displaywatch.h"
#include "ui/x11windows.h"
#endif
#ifdef __APPLE__
#include "ui/macmenubar.h"
#include "ui/macwindows.h"
#endif
#include "ui/widgets.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/TextInputContext.h>
#include <RmlUi_Platform_SDL.h>
#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <csignal>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <commctrl.h>
#include <dwmapi.h>
#include <tlhelp32.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <unistd.h>
#endif

namespace gnubase::ui
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		// SIGINT and SIGTERM, which SDL no longer turns into its quit event: the UI handles them by auto saving and
		// quitting without the unsaved changes question (docs/features/project-files.md).
		volatile std::sig_atomic_t g_signalQuit = 0;
		int g_signalUsers = 0;
		using SignalHandler = void (*)(int);
		std::array<SignalHandler, 2> g_previousSignalHandlers{SIG_DFL, SIG_DFL};

		void handleSignal(int signal)
		{
#ifdef _WIN32
			// Windows' signal() resets the handler to the default before calling it.
			(void)std::signal(signal, handleSignal);
#else
			(void)signal;
#endif
			g_signalQuit = 1;
		}

#ifdef _WIN32
		HWND nativeWindow(SDL_Window* window)
		{
			return static_cast<HWND>(
				SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
		}

		// ---- The layer of the plugin editors' frames (WindowSpec::frameLayer, #69) ----
		//
		// A header over a frame is no window of GNUbase's to place: it has no owner that takes it along and nothing
		// raises it, so it follows what the plugin hosts do with their frames (pluginhost/editorframes.cpp). Windows
		// tells of the application that becomes the active one and of GNUbase's windows being minimized with
		// notifications, which arrive on the UI thread while SDL waits for events: they only push the event that
		// followLayerWindows takes the layer's state with.
		HWND g_foreground = nullptr;         // the active window, of any process, as the notification last heard
		HWND g_minimizedWindow = nullptr;    // the window the last minimize notification named,
		bool g_minimizedWindowState = false; // and whether it was minimized or restored
		bool g_minimizedHeard = false;
		uint32_t g_layerEvent = 0; // the SDL event type the notifications push

		void pushLayerEvent()
		{
			if (g_layerEvent == 0)
				return;
			SDL_Event event{};
			event.type = g_layerEvent;
			if (!SDL_PushEvent(&event))
				logging::debug("Cannot hand a window's change to the UI: {}", SDL_GetError());
		}

		void CALLBACK foregroundChanged(HWINEVENTHOOK /*hook*/, DWORD /*event*/, HWND window, LONG /*object*/,
			LONG /*child*/, DWORD /*thread*/, DWORD /*time*/)
		{
			if (window == nullptr)
				return;
			g_foreground = window;
			pushLayerEvent();
		}

		void CALLBACK minimizeChanged(HWINEVENTHOOK /*hook*/, DWORD event, HWND window, LONG object, LONG /*child*/,
			DWORD /*thread*/, DWORD /*time*/)
		{
			if (window == nullptr || object != OBJID_WINDOW)
				return;
			g_minimizedWindow = window;
			g_minimizedWindowState = event == EVENT_SYSTEM_MINIMIZESTART;
			g_minimizedHeard = true;
			pushLayerEvent();
		}

		// Whether the process is this one or one it started, which the plugin host processes are: their frames are
		// GNUbase's, as far as the header over one of them goes.
		bool startedHere(DWORD process)
		{
			if (process == GetCurrentProcessId())
				return true;
			const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
			if (snapshot == INVALID_HANDLE_VALUE)
				return false;
			PROCESSENTRY32W entry{};
			entry.dwSize = sizeof(entry);
			bool child = false;
			if (Process32FirstW(snapshot, &entry) != FALSE)
			{
				do
				{
					if (entry.th32ProcessID != process)
						continue;
					child = entry.th32ParentProcessID == GetCurrentProcessId();
					break;
				} while (Process32NextW(snapshot, &entry) != FALSE);
			}
			CloseHandle(snapshot);
			return child;
		}

		// Whether GNUbase or one of its plugin hosts has the active window.
		bool applicationActive()
		{
			const HWND active = g_foreground != nullptr ? g_foreground : GetForegroundWindow();
			if (active == nullptr)
				return false;
			DWORD process = 0;
			GetWindowThreadProcessId(active, &process);
			return process != 0 && startedHere(process);
		}

		bool topmost(HWND window)
		{
			return (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
		}

		constexpr UINT g_keep = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
#endif

		void installSignalHandlers()
		{
			if (g_signalUsers++ > 0)
				return;
			g_signalQuit = 0;
			g_previousSignalHandlers = {std::signal(SIGINT, handleSignal), std::signal(SIGTERM, handleSignal)};
		}

		void restoreSignalHandlers()
		{
			if (--g_signalUsers > 0)
				return;
			g_signalQuit = 0;
			if (g_previousSignalHandlers[0] != SIG_ERR)
				std::signal(SIGINT, g_previousSignalHandlers[0]);
			if (g_previousSignalHandlers[1] != SIG_ERR)
				std::signal(SIGTERM, g_previousSignalHandlers[1]);
		}

		std::runtime_error sdlError(const std::string& what)
		{
			return std::runtime_error(what + ": " + SDL_GetError());
		}

		Rect toRect(const SDL_Rect& rect)
		{
			return {rect.x, rect.y, rect.w, rect.h};
		}

		bool isInput(Uint32 type)
		{
			switch (type)
			{
			case SDL_EVENT_MOUSE_MOTION:
			case SDL_EVENT_MOUSE_BUTTON_DOWN:
			case SDL_EVENT_MOUSE_BUTTON_UP:
			case SDL_EVENT_MOUSE_WHEEL:
			case SDL_EVENT_KEY_DOWN:
			case SDL_EVENT_KEY_UP:
			case SDL_EVENT_TEXT_INPUT:
			case SDL_EVENT_FINGER_DOWN:
			case SDL_EVENT_FINGER_UP:
			case SDL_EVENT_FINGER_MOTION:
			case SDL_EVENT_WINDOW_MOUSE_LEAVE:
			case SDL_EVENT_WINDOW_FOCUS_LOST:
				return true;
			default:
				return false;
			}
		}

		// The OS's pointers for the CSS names in g_systemCursors, in the same order.
		constexpr std::array<SDL_SystemCursor, g_systemCursors.size()> g_sdlCursors = {SDL_SYSTEM_CURSOR_CROSSHAIR,
			SDL_SYSTEM_CURSOR_EW_RESIZE, SDL_SYSTEM_CURSOR_MOVE, SDL_SYSTEM_CURSOR_NESW_RESIZE,
			SDL_SYSTEM_CURSOR_NOT_ALLOWED, SDL_SYSTEM_CURSOR_NS_RESIZE, SDL_SYSTEM_CURSOR_NWSE_RESIZE,
			SDL_SYSTEM_CURSOR_POINTER, SDL_SYSTEM_CURSOR_PROGRESS, SDL_SYSTEM_CURSOR_TEXT, SDL_SYSTEM_CURSOR_WAIT};
		static_assert(g_sdlCursors.back() != SDL_SYSTEM_CURSOR_DEFAULT, "a pointer for every name in g_systemCursors");

		// The OS's pointer for a CSS cursor name.
		std::optional<SDL_SystemCursor> systemCursor(const std::string& name)
		{
			for (size_t index = 0; index < g_systemCursors.size(); ++index)
				if (name == g_systemCursors.at(index))
					return g_sdlCursors.at(index);
			return std::nullopt;
		}

		// An SDL surface over the picture's pixels, which SDL only reads.
		SDL_Surface* surfaceOf(const CursorImage& image)
		{
			// NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): SDL's surfaces take non-const pixels
			auto* pixels = const_cast<uint8_t*>(image.pixels.data());
			SDL_Surface* surface =
				SDL_CreateSurfaceFrom(image.width, image.height, SDL_PIXELFORMAT_RGBA32, pixels, image.width * 4);
			if (surface == nullptr)
				return nullptr;
			// Each scale's own hotspot, which SDL takes for that scale's picture (else the first one's, unscaled).
			const SDL_PropertiesID properties = SDL_GetSurfaceProperties(surface);
			SDL_SetNumberProperty(properties, SDL_PROP_SURFACE_HOTSPOT_X_NUMBER, image.hotspot.x);
			SDL_SetNumberProperty(properties, SDL_PROP_SURFACE_HOTSPOT_Y_NUMBER, image.hotspot.y);
			return surface;
		}

		// A file dialog that is open: what SDL needs until the dialog calls back.
		struct DialogRequest
		{
			uint32_t eventType = 0;
			uint64_t id = 0;
			std::vector<std::string> patterns;         // the filters' extensions, which filters points into
			std::vector<SDL_DialogFileFilter> filters; // SDL keeps a pointer to them until it calls back
		};

		// What a file dialog returned, on its way to the main thread as an SDL event.
		struct DialogResult
		{
			uint64_t id = 0;
			std::vector<std::filesystem::path> files;
			std::string error;
		};

		// SDL calls this when the dialog is answered, on the main thread or another one, depending on the OS: it
		// posts the result as an event, which nextEvent turns into a FileDialogClosed.
		void SDLCALL dialogClosed(void* userdata, const char* const* files, int /*filter*/)
		{
			const std::unique_ptr<DialogRequest> request(static_cast<DialogRequest*>(userdata));
			auto result = std::make_unique<DialogResult>();
			result->id = request->id;
			if (files == nullptr)
				result->error = SDL_GetError();
			else
				for (const char* const* file = files; *file != nullptr; ++file)
					result->files.push_back(std::filesystem::u8path(*file));
			SDL_Event event{};
			event.type = request->eventType;
			event.user.data1 = result.release(); // nextEvent takes it back
			if (!SDL_PushEvent(&event))
				const std::unique_ptr<DialogResult> lost(static_cast<DialogResult*>(event.user.data1));
		}

		SDL_FileDialogType dialogType(FileDialogKind kind)
		{
			switch (kind)
			{
			case FileDialogKind::Save:
				return SDL_FILEDIALOG_SAVEFILE;
			case FileDialogKind::Folder:
				return SDL_FILEDIALOG_OPENFOLDER;
			default:
				return SDL_FILEDIALOG_OPENFILE;
			}
		}

		// The window's pixels per window coordinate: 2 on a Retina display, 1 where windows count in pixels.
		float pixelDensity(SDL_Window* window)
		{
			const float density = SDL_GetWindowPixelDensity(window);
			return density > 0.0F ? density : 1.0F;
		}

		// A mouse position in SDL's window coordinates, in the window's pixels: rounded down, as Wayland's positions
		// have fractions, so that one just left of or above the window stays outside it.
		Point pixelsOf(SDL_Window* window, float x, float y)
		{
			const float density = pixelDensity(window);
			return {static_cast<int>(std::floor(x * density)), static_cast<int>(std::floor(y * density))};
		}

		// What an SDL event means to the shell; empty for events it doesn't care about.
		std::optional<WindowEventKind> kindOf(Uint32 type)
		{
			switch (type)
			{
			case SDL_EVENT_QUIT:
				return WindowEventKind::Quit;
			case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
				return WindowEventKind::CloseRequested;
			case SDL_EVENT_WINDOW_MOVED:
				return WindowEventKind::Moved;
			case SDL_EVENT_WINDOW_RESIZED:
			case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
				return WindowEventKind::Resized;
			case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
			case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
				return WindowEventKind::ScaleChanged;
			case SDL_EVENT_WINDOW_SHOWN:
			case SDL_EVENT_WINDOW_EXPOSED:
			case SDL_EVENT_WINDOW_RESTORED:
			case SDL_EVENT_WINDOW_MAXIMIZED:
				return WindowEventKind::Exposed;
			case SDL_EVENT_DISPLAY_ADDED:
			case SDL_EVENT_DISPLAY_REMOVED:
			case SDL_EVENT_DISPLAY_MOVED:
			case SDL_EVENT_DISPLAY_ORIENTATION:
			case SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED:
			case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
			case SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED:
			case SDL_EVENT_DISPLAY_USABLE_BOUNDS_CHANGED: // e.g. a taskbar moved to another edge
				return WindowEventKind::DisplaysChanged;
			case SDL_EVENT_KEYMAP_CHANGED:
				return WindowEventKind::KeymapChanged;
			default:
				return std::nullopt;
			}
		}
	}

	// Turns SDL's text input on for a window while one of its text fields has the focus, places the IME's candidate
	// window at the field, and hands the IME's compositions to the field through RmlUi's own SDL IME code.
	class SdlTextInput final : public Rml::TextInputHandler
	{
	public:
		explicit SdlTextInput(SDL_Window* window) : m_window(window) {}

		void OnActivate(Rml::TextInputContext* input) override
		{
			m_active = input;
			m_ime.OnActivate(input);
			Rml::Rectanglef box;
			if (input->GetBoundingBox(box))
			{
				const float density = pixelDensity(m_window);
				const SDL_Rect area{static_cast<int>(box.Left() / density), static_cast<int>(box.Top() / density),
					static_cast<int>(std::ceil(box.Width() / density)),
					static_cast<int>(std::ceil(box.Height() / density))};
				SDL_SetTextInputArea(m_window, &area, 0);
			}
			SDL_StartTextInput(m_window);
		}

		void OnDeactivate(Rml::TextInputContext* input) override
		{
			m_ime.OnDeactivate(input);
			if (input != m_active)
				return; // another field took the focus first
			m_active = nullptr;
			SDL_StopTextInput(m_window);
		}

		void OnDestroy(Rml::TextInputContext* input) override
		{
			m_ime.OnDestroy(input);
			if (input != m_active)
				return;
			// The focused field's widget went without a blur: its document closed, or the field stopped being a text
			// field. One that changed into another kind of text field, e.g. a password field, has a new widget that
			// gets no focus event, so the text input stays off until the field loses the focus and gets it again.
			m_active = nullptr;
			SDL_StopTextInput(m_window);
		}

		// The IME's text while the user composes it, e.g. kana before they become kanji.
		void edit(const SDL_TextEditingEvent& event) { m_ime.HandleEdit(event); }

	private:
		SDL_Window* m_window;
		TextInputMethodEditor_SDL m_ime;
		Rml::TextInputContext* m_active = nullptr;
	};

	SdlWindowSystem::SdlWindowSystem()
#ifdef __APPLE__
		: m_minimizedNotice(static_cast<uint32_t>(getpid()))
#endif
	{
		// The UI handles SIGINT and SIGTERM itself, rather than SDL turning them into a quit request that asks about
		// unsaved changes.
		SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
		// On Windows, mouse pointers with pictures for several scales show the one for the monitor's scale.
		SDL_SetHint(SDL_HINT_MOUSE_DPI_SCALE_CURSORS, "1");
		// The click that gives a window the keyboard focus also acts on what is under it. SDL throws it away by
		// default.
		SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
		if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
			throw sdlError("SDL cannot start its video subsystem");
		m_windowPositionsKnown = std::string(driver()) != "wayland";
		installSignalHandlers();
		m_dialogEvent = SDL_RegisterEvents(1);
		m_wakeEvent = SDL_RegisterEvents(1);
		m_menuBarEvent = SDL_RegisterEvents(1);
		m_layerEvent = SDL_RegisterEvents(1);
#ifdef _WIN32
		g_layerEvent = m_layerEvent;
#endif
#ifdef __APPLE__
		// AppKit runs the main run loop in this mode (NSEventTrackingRunLoopMode) while a menu is open or the user
		// moves or resizes a window, and SDL never does: the timer costs nothing otherwise.
		CFRunLoopTimerContext context{0, this, nullptr, nullptr, nullptr};
		CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
			nullptr, CFAbsoluteTimeGetCurrent(), 1.0 / 60.0, 0, 0, [](CFRunLoopTimerRef /*timer*/, void* self)
			{ static_cast<SdlWindowSystem*>(self)->waitInside(); }, &context);
		CFRunLoopAddTimer(CFRunLoopGetMain(), timer, CFSTR("NSEventTrackingRunLoopMode"));
		m_trackingTimer = std::shared_ptr<void>(timer,
			[](CFRunLoopTimerRef added)
			{
				CFRunLoopTimerInvalidate(added);
				CFRelease(added);
			});
#endif
	}

	SdlWindowSystem::~SdlWindowSystem()
	{
		restoreSignalHandlers();
#ifdef _WIN32
		if (m_foregroundHook != nullptr)
			UnhookWinEvent(static_cast<HWINEVENTHOOK>(m_foregroundHook));
		if (m_minimizeHook != nullptr)
			UnhookWinEvent(static_cast<HWINEVENTHOOK>(m_minimizeHook));
		g_layerEvent = 0;
#endif
		// Dialog results that nobody took.
		SDL_Event event;
		while (m_dialogEvent != 0 && SDL_PeepEvents(&event, 1, SDL_GETEVENT, m_dialogEvent, m_dialogEvent) == 1)
			const std::unique_ptr<DialogResult> unused(static_cast<DialogResult*>(event.user.data1));
		m_trackingTimer.reset();
		m_systemMenuBar.reset();
		SDL_SetCursor(SDL_GetDefaultCursor());
		m_cursors.clear();
		m_icon.reset();
		SDL_QuitSubSystem(SDL_INIT_VIDEO);
	}

	const char* SdlWindowSystem::driver()
	{
		const char* name = SDL_GetCurrentVideoDriver();
		return name != nullptr ? name : "";
	}

	bool SdlWindowSystem::windowPositionsKnown() const
	{
		return m_windowPositionsKnown;
	}

	bool SdlWindowSystem::beginDrag(WindowId window, const std::string& payload)
	{
		if (!(m_startDrag ? m_startDrag(window, payload)
						  : SDL_StartTextDrag(sdlWindow(window), g_dragType, payload.c_str())))
		{
			logging::debug("SDL cannot start a drag: {}", SDL_GetError());
			return false;
		}
		m_dragSource = window;
		return true;
	}

	bool SdlWindowSystem::hasAltGr()
	{
#ifdef _WIN32
		// AltGr is Ctrl and Alt for Windows: a layout that has it types some of these with that state (bits 2 and 4
		// of VkKeyScanEx's high byte). SDL drops the Ctrl that AltGr sends first, so the key can't be told by its
		// events.
		constexpr std::array<wchar_t, 9> probes = {L'@', L'{', L'}', L'[', L']', L'\\', L'|', L'~', L'\u20ac'};
		auto* const layout = GetKeyboardLayout(0);
		return std::any_of(probes.begin(), probes.end(),
			[layout](wchar_t probe)
			{
				const SHORT scan = VkKeyScanExW(probe, layout);
				return scan != -1 && (((scan >> 8) & 6) == 6);
			});
#else
		return false;
#endif
	}

	int SdlWindowSystem::ask(const std::string& title, const std::string& message,
		const std::vector<std::string>& buttons, Severity severity)
	{
		std::vector<SDL_MessageBoxButtonData> data;
		data.reserve(buttons.size());
		for (size_t i = 0; i < buttons.size(); ++i)
			data.push_back(
				{i == 0 ? SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT : 0U,
					static_cast<int>(i), buttons[i].c_str()});
		const SDL_MessageBoxData box{
			severity == Severity::Warning ? SDL_MESSAGEBOX_WARNING : SDL_MESSAGEBOX_INFORMATION, nullptr, title.c_str(),
			message.c_str(), static_cast<int>(data.size()), data.data(), nullptr};
		int chosen = -1;
		return SDL_ShowMessageBox(&box, &chosen) ? chosen : -1;
	}

	void SdlWindowSystem::DestroySurface::operator()(SDL_Surface* surface) const
	{
		SDL_DestroySurface(surface);
	}

	bool SdlWindowSystem::loadIcon(const std::filesystem::path& file)
	{
		m_icon.reset(SDL_LoadPNG(file.u8string().c_str()));
		if (m_icon == nullptr)
			logging::warning("Cannot load the program icon {}: {}", file.u8string(), SDL_GetError());
		return m_icon != nullptr;
	}

	std::vector<Display> SdlWindowSystem::displays() const
	{
		std::vector<Display> result;
		int count = 0;
		SDL_DisplayID* ids = SDL_GetDisplays(&count);
		if (ids == nullptr)
			return result;
		const SDL_DisplayID primary = SDL_GetPrimaryDisplay();
		for (int i = 0; i < count; ++i)
		{
			Display display;
			display.id = ids[i];
			// SDL names a display the OS gives no name, e.g. the offscreen driver's, after its ID, which changes from
			// one start to the next: such a display has no name that a saved layout could find it by again (#163).
			const char* name = SDL_GetDisplayName(ids[i]);
			display.name = name != nullptr && std::to_string(ids[i]) != name ? name : "";
			SDL_Rect rect;
			if (SDL_GetDisplayBounds(ids[i], &rect))
				display.bounds = toRect(rect);
			display.usable = SDL_GetDisplayUsableBounds(ids[i], &rect) ? toRect(rect) : display.bounds;
			const float scale = SDL_GetDisplayContentScale(ids[i]);
			display.scale = scale > 0.0F ? scale : 1.0F;
			result.push_back(display);
		}
		SDL_free(ids);
		std::stable_partition(result.begin(), result.end(), [primary](const Display& d) { return d.id == primary; });
		return result;
	}

#ifdef _WIN32
	namespace
	{
		constexpr UINT_PTR g_waitTimer = 0x4D20; // a timer of GNUbase's windows, beside SDL's

		// While the user moves or resizes a window or has its system menu open, DefWindowProc runs a message loop of
		// its own, which still sends the window its timers. SDL's expose events for that come to event watches, but SDL
		// holds a lock while it runs them, which another thread's SDL_PushEvent (wake) then waits for.
		LRESULT CALLBACK waitingProc(
			HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR windows)
		{
			switch (message)
			{
			case WM_ENTERSIZEMOVE:
			case WM_ENTERMENULOOP:
				SetTimer(hwnd, g_waitTimer, USER_TIMER_MINIMUM, nullptr);
				break;
			case WM_EXITSIZEMOVE:
			case WM_EXITMENULOOP:
				KillTimer(hwnd, g_waitTimer);
				break;
			case WM_TIMER:
				if (wParam != g_waitTimer)
					break;
				reinterpret_cast<SdlWindowSystem*>(windows)->waitInside(); // which may destroy the window
				return 0;
			case WM_NCDESTROY:
				RemoveWindowSubclass(hwnd, waitingProc, id);
				break;
			default:
				break;
			}
			return DefSubclassProc(hwnd, message, wParam, lParam);
		}
	}
#endif

	WindowId SdlWindowSystem::createWindow(const WindowSpec& spec)
	{
		const Rect bounds = spec.bounds.value_or(Rect{0, 0, spec.size.width, spec.size.height});
		const SDL_PropertiesID properties = SDL_CreateProperties();
		SDL_SetStringProperty(properties, SDL_PROP_WINDOW_CREATE_TITLE_STRING, spec.title.c_str());
		if (spec.bounds)
		{
			SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_X_NUMBER, bounds.x);
			SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_Y_NUMBER, bounds.y);
		}
		SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, bounds.width);
		SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, bounds.height);
		SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
		SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
		SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, spec.hidden);
		if (spec.borderless)
			SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_BORDERLESS_BOOLEAN, true);
		if (spec.utility)
			SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_UTILITY_BOOLEAN, true);
		if (!spec.focusable)
			SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_FOCUSABLE_BOOLEAN, false);
#ifdef __linux__
		if (spec.frameLayer)
			SDL_SetPointerProperty(properties, SDL_PROP_WINDOW_CREATE_PARENT_POINTER, layerOwner());
#endif
		SDL_Window* window = SDL_CreateWindowWithProperties(properties);
		SDL_DestroyProperties(properties);
		if (window == nullptr)
			throw sdlError("SDL cannot open a window");
		const WindowId id = SDL_GetWindowID(window);
		m_textInputs[id] = std::make_unique<SdlTextInput>(window);
#ifdef _WIN32
		if (HWND hwnd = nativeWindow(window); hwnd != nullptr)
			SetWindowSubclass(hwnd, waitingProc, 0, reinterpret_cast<DWORD_PTR>(this));
#endif
		if (m_icon != nullptr && !SDL_SetWindowIcon(window, m_icon.get()))
			logging::debug("SDL cannot set a window's icon: {}", SDL_GetError());
		if (spec.frameLayer)
			addLayerWindow(id);
#ifdef __linux__
		if (m_displayWatch == nullptr)
			watchDisplay(window);
#endif
		return id;
	}

#ifdef __linux__
	namespace
	{
		// A function of a library that SDL's video driver has loaded; null if it isn't there.
		template <typename Function> Function* loadedFunction(const char* library, const char* name)
		{
			SDL_SharedObject* object = SDL_LoadObject(library);
			if (object == nullptr)
				return nullptr;
			auto* function = reinterpret_cast<Function*>(SDL_LoadFunction(object, name));
			SDL_UnloadObject(object); // SDL holds it as long as its video runs
			return function;
		}

		void* x11Display(SDL_Window* window)
		{
			return SDL_GetPointerProperty(
				SDL_GetWindowProperties(window), SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
		}

		constexpr const char* g_xlib = "libX11.so.6";
		std::thread::id g_uiThread; // for xlibError: Xlib hands its handler no data

		// Xlib calls it on the thread that used a broken connection, and ends the process once it returns. Going on
		// isn't safe either (XSetIOErrorExitHandler): SDL's calls then overrun Xlib's buffers.
		int xlibError(void* /*display*/)
		{
			logging::warning("The connection to the X server is broken");
			if (std::this_thread::get_id() == g_uiThread)
				std::this_thread::sleep_for(std::chrono::hours(1)); // until the rescue has ended the process
			return 0;
		}
	}

	void SdlWindowSystem::watchDisplay(SDL_Window* window)
	{
		const SDL_PropertiesID properties = SDL_GetWindowProperties(window);
		int connection = -1;
		if (void* wayland = SDL_GetPointerProperty(properties, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr))
		{
			if (auto* socketOf = loadedFunction<int(void*)>("libwayland-client.so.0", "wl_display_get_fd"))
				connection = socketOf(wayland);
		}
		else if (void* x11 = x11Display(window))
		{
			if (auto* socketOf = loadedFunction<int(void*)>(g_xlib, "XConnectionNumber"))
				connection = socketOf(x11);
		}
		if (connection < 0)
			return;
		try
		{
			m_displayWatch = std::make_unique<DisplayWatch>(connection, [this] { displayLost(); });
			m_watchingDisplay = true;
		}
		catch (const std::system_error& error)
		{
			logging::warning("{}", error.what());
		}
	}
#endif

	void SdlWindowSystem::displayLost()
	{
		// nextEvent sees it within checkSignal.
		if (!m_displayLost.exchange(true))
			logging::warning("The display server is gone");
	}

	void SdlWindowSystem::rescueFromLostDisplay(
		[[maybe_unused]] std::chrono::milliseconds grace, [[maybe_unused]] std::function<void()> rescue)
	{
#ifdef __linux__
		if (m_displayWatch == nullptr)
			return;
		m_displayWatch->setRescue(grace, std::move(rescue));
		if (std::string(driver()) != "x11")
			return;
		using ErrorHandler = int(void* display);
		g_uiThread = std::this_thread::get_id();
		if (auto* setErrorHandler = loadedFunction<ErrorHandler*(ErrorHandler*)>(g_xlib, "XSetIOErrorHandler"))
			setErrorHandler(xlibError);
#endif
	}

#ifdef _WIN32
	namespace
	{
		// Show Menu Bar's id in a window's system menu: below 0xF000, the system's own, with the low four bits
		// clear, which Windows uses itself.
		constexpr UINT_PTR g_showMenuBar = 0x4D10;

		// Sees Show Menu Bar picked in the system menu, which Windows sends to the window rather than posting it,
		// and passes it on as an SDL event of the type in data, for the window whose SDL id is window.
		LRESULT CALLBACK systemMenuProc(
			HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR window, DWORD_PTR data)
		{
			if (message == WM_SYSCOMMAND && (wParam & 0xFFF0) == g_showMenuBar)
			{
				SDL_Event event{};
				event.type = static_cast<Uint32>(data);
				event.user.windowID = static_cast<SDL_WindowID>(window);
				if (!SDL_PushEvent(&event))
					logging::warning("Cannot pass Show Menu Bar on: {}", SDL_GetError());
				return 0;
			}
			if (message == WM_NCDESTROY)
				RemoveWindowSubclass(hwnd, systemMenuProc, window);
			return DefSubclassProc(hwnd, message, wParam, lParam);
		}
	}
#endif

	namespace
	{
		// The scancode's key identifier for a key that types no character, whatever the layout.
		Rml::Input::KeyIdentifier specialKey(SDL_Scancode code)
		{
			using namespace Rml::Input;
			if (code >= SDL_SCANCODE_F1 && code <= SDL_SCANCODE_F12)
				return static_cast<KeyIdentifier>(KI_F1 + (code - SDL_SCANCODE_F1));
			if (code >= SDL_SCANCODE_F13 && code <= SDL_SCANCODE_F24)
				return static_cast<KeyIdentifier>(KI_F13 + (code - SDL_SCANCODE_F13));
			switch (code)
			{
			case SDL_SCANCODE_KP_0:
				return KI_NUMPAD0;
			case SDL_SCANCODE_KP_1:
				return KI_NUMPAD1;
			case SDL_SCANCODE_KP_2:
				return KI_NUMPAD2;
			case SDL_SCANCODE_KP_3:
				return KI_NUMPAD3;
			case SDL_SCANCODE_KP_4:
				return KI_NUMPAD4;
			case SDL_SCANCODE_KP_5:
				return KI_NUMPAD5;
			case SDL_SCANCODE_KP_6:
				return KI_NUMPAD6;
			case SDL_SCANCODE_KP_7:
				return KI_NUMPAD7;
			case SDL_SCANCODE_KP_8:
				return KI_NUMPAD8;
			case SDL_SCANCODE_KP_9:
				return KI_NUMPAD9;
			case SDL_SCANCODE_ESCAPE:
				return KI_ESCAPE;
			case SDL_SCANCODE_SPACE:
				return KI_SPACE;
			case SDL_SCANCODE_TAB:
				return KI_TAB;
			case SDL_SCANCODE_RETURN:
				return KI_RETURN;
			case SDL_SCANCODE_BACKSPACE:
				return KI_BACK;
			case SDL_SCANCODE_DELETE:
				return KI_DELETE;
			case SDL_SCANCODE_INSERT:
				return KI_INSERT;
			case SDL_SCANCODE_HOME:
				return KI_HOME;
			case SDL_SCANCODE_END:
				return KI_END;
			case SDL_SCANCODE_PAGEUP:
				return KI_PRIOR;
			case SDL_SCANCODE_PAGEDOWN:
				return KI_NEXT;
			case SDL_SCANCODE_UP:
				return KI_UP;
			case SDL_SCANCODE_DOWN:
				return KI_DOWN;
			case SDL_SCANCODE_LEFT:
				return KI_LEFT;
			case SDL_SCANCODE_RIGHT:
				return KI_RIGHT;
			case SDL_SCANCODE_LSHIFT:
				return KI_LSHIFT;
			case SDL_SCANCODE_RSHIFT:
				return KI_RSHIFT;
			case SDL_SCANCODE_LCTRL:
				return KI_LCONTROL;
			case SDL_SCANCODE_RCTRL:
				return KI_RCONTROL;
			case SDL_SCANCODE_LALT:
				return KI_LMENU;
			case SDL_SCANCODE_RALT:
				return KI_RMENU;
			case SDL_SCANCODE_LGUI:
				return KI_LMETA;
			case SDL_SCANCODE_RGUI:
				return KI_RMETA;
			case SDL_SCANCODE_CAPSLOCK:
				return KI_CAPITAL;
			case SDL_SCANCODE_PAUSE:
				return KI_PAUSE;
			case SDL_SCANCODE_SCROLLLOCK:
				return KI_SCROLL;
			case SDL_SCANCODE_NUMLOCKCLEAR:
				return KI_NUMLOCK;
			case SDL_SCANCODE_KP_ENTER:
				return KI_NUMPADENTER;
			case SDL_SCANCODE_KP_DIVIDE:
				return KI_DIVIDE;
			case SDL_SCANCODE_KP_MULTIPLY:
				return KI_MULTIPLY;
			case SDL_SCANCODE_KP_MINUS:
				return KI_SUBTRACT;
			case SDL_SCANCODE_KP_PLUS:
				return KI_ADD;
			case SDL_SCANCODE_KP_PERIOD:
				return KI_DECIMAL;
			case SDL_SCANCODE_KP_EQUALS:
				return KI_OEM_NEC_EQUAL;
			default:
				return KI_UNKNOWN;
			}
		}

		// SDL's scancodes name the physical keys after a US keyboard's, as RmlUi's key identifiers: every key, so
		// that a layout's letter at another place, such as a French layout's M at the semicolon's, keeps that place.
		// KI_UNKNOWN only for keys that neither knows.
		Rml::Input::KeyIdentifier positionOf(SDL_Scancode code)
		{
			using namespace Rml::Input;
			if (code >= SDL_SCANCODE_A && code <= SDL_SCANCODE_Z)
				return static_cast<KeyIdentifier>(KI_A + (code - SDL_SCANCODE_A));
			if (code >= SDL_SCANCODE_1 && code <= SDL_SCANCODE_9)
				return static_cast<KeyIdentifier>(KI_1 + (code - SDL_SCANCODE_1));
			switch (code)
			{
			case SDL_SCANCODE_0:
				return KI_0;
			case SDL_SCANCODE_COMMA:
				return KI_OEM_COMMA;
			case SDL_SCANCODE_SEMICOLON:
				return KI_OEM_1;
			case SDL_SCANCODE_EQUALS:
				return KI_OEM_PLUS;
			case SDL_SCANCODE_MINUS:
				return KI_OEM_MINUS;
			case SDL_SCANCODE_PERIOD:
				return KI_OEM_PERIOD;
			case SDL_SCANCODE_SLASH:
				return KI_OEM_2;
			case SDL_SCANCODE_GRAVE:
				return KI_OEM_3;
			case SDL_SCANCODE_LEFTBRACKET:
				return KI_OEM_4;
			case SDL_SCANCODE_BACKSLASH:
			case SDL_SCANCODE_NONUSHASH:
				return KI_OEM_5;
			case SDL_SCANCODE_RIGHTBRACKET:
				return KI_OEM_6;
			case SDL_SCANCODE_APOSTROPHE:
				return KI_OEM_7;
			case SDL_SCANCODE_NONUSBACKSLASH:
				return KI_OEM_102;
			default:
				return specialKey(code);
			}
		}

		SDL_Scancode scancodeOf(Rml::Input::KeyIdentifier position)
		{
			using namespace Rml::Input;
			if (position >= KI_A && position <= KI_Z)
				return static_cast<SDL_Scancode>(SDL_SCANCODE_A + (position - KI_A));
			if (position >= KI_1 && position <= KI_9)
				return static_cast<SDL_Scancode>(SDL_SCANCODE_1 + (position - KI_1));
			if (position == KI_0)
				return SDL_SCANCODE_0;
			return position == KI_OEM_COMMA ? SDL_SCANCODE_COMMA : SDL_SCANCODE_UNKNOWN;
		}

		// The key identifier a character types, or KI_UNKNOWN for one that has none of its own: control characters
		// have none, as Ctrl+M arrives as 13 but is the M key.
		Rml::Input::KeyIdentifier characterKey(uint32_t character)
		{
			using namespace Rml::Input;
			if (character >= 'a' && character <= 'z')
				return static_cast<KeyIdentifier>(KI_A + (character - 'a'));
			if (character >= 'A' && character <= 'Z')
				return static_cast<KeyIdentifier>(KI_A + (character - 'A'));
			if (character >= '0' && character <= '9')
				return static_cast<KeyIdentifier>(KI_0 + (character - '0'));
			switch (character)
			{
			case ' ':
				return KI_SPACE;
			case '.':
				return KI_OEM_PERIOD;
			case ',':
				return KI_OEM_COMMA;
			case '-':
				return KI_OEM_MINUS;
			case '+':
			case '=':
				return KI_OEM_PLUS;
			default:
				return KI_UNKNOWN;
			}
		}

		bool keypadScancode(SDL_Scancode code)
		{
			const int value = static_cast<int>(code);
			if (value >= SDL_SCANCODE_KP_DIVIDE && value <= SDL_SCANCODE_KP_PERIOD)
				return true;
			if (value >= SDL_SCANCODE_KP_LEFTPAREN && value <= SDL_SCANCODE_KP_HEXADECIMAL)
				return true;
			return code == SDL_SCANCODE_KP_EQUALS || code == SDL_SCANCODE_KP_COMMA ||
				code == SDL_SCANCODE_KP_EQUALSAS400 || code == SDL_SCANCODE_KP_00 || code == SDL_SCANCODE_KP_000;
		}
	}

	KeyPress editorKeyPress(uint32_t scancode, uint32_t character, int modifiers, bool repeat)
	{
		using namespace Rml::Input;
		KeyPress keys;
		const auto code = static_cast<SDL_Scancode>(scancode);
		keys.position = positionOf(code);
		// A keypad key stays the keypad key whatever character it types, since NumLock makes the digits type theirs.
		keys.key = !keypadScancode(code) && character != 0 ? characterKey(character) : KI_UNKNOWN;
		if (keys.key == KI_UNKNOWN)
			keys.key = keys.position;
		keys.modifiers = modifiers & (KM_CTRL | KM_ALT | KM_SHIFT | KM_META);
		keys.repeat = repeat;
		return keys;
	}

	std::string SdlWindowSystem::keyLabel(Rml::Input::KeyIdentifier position) const
	{
		const SDL_Scancode code = scancodeOf(position);
		if (code == SDL_SCANCODE_UNKNOWN)
			return {};
		const char* name = SDL_GetKeyName(SDL_GetKeyFromScancode(code, SDL_KMOD_NONE, false));
		return name != nullptr ? name : "";
	}

	void SdlWindowSystem::setMenuBarShown([[maybe_unused]] WindowId window, [[maybe_unused]] bool shown)
	{
#ifdef _WIN32
		// Show Menu Bar in the title bar's context menu, the system menu (reference manual p. 55).
		HWND hwnd = nativeWindow(sdlWindow(window));
		HMENU menu = hwnd != nullptr ? GetSystemMenu(hwnd, FALSE) : nullptr;
		if (menu == nullptr)
			return;
		if (GetMenuState(menu, g_showMenuBar, MF_BYCOMMAND) == static_cast<UINT>(-1))
		{
			AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
			AppendMenuW(menu, MF_STRING, g_showMenuBar, L"Show Menu Bar");
			SetWindowSubclass(hwnd, systemMenuProc, window, m_menuBarEvent);
		}
		CheckMenuItem(menu, g_showMenuBar, MF_BYCOMMAND | (shown ? MF_CHECKED : MF_UNCHECKED));
#endif
	}

	bool SdlWindowSystem::hasSystemMenuBar() const
	{
		return std::string(driver()) == "cocoa";
	}

	void SdlWindowSystem::setSystemMenuBar([[maybe_unused]] const SystemMenuBar& menuBar)
	{
#ifdef __APPLE__
		m_systemMenuBar.reset(); // before the next takes over
		if (hasSystemMenuBar())
			m_systemMenuBar = showMacMenuBar(menuBar);
#endif
	}

	WindowId SdlWindowSystem::focusedWindow() const
	{
		SDL_Window* window = SDL_GetKeyboardFocus();
		return window != nullptr ? SDL_GetWindowID(window) : 0;
	}

	std::string SdlWindowSystem::exportedHandle(WindowId window) const
	{
		SDL_Window* const known = SDL_GetWindowFromID(window);
		if (known == nullptr)
			return {};
		return SDL_GetStringProperty(
			SDL_GetWindowProperties(known), SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_EXPORT_HANDLE_STRING, "");
	}

	uint64_t SdlWindowSystem::x11Window(WindowId window) const
	{
		SDL_Window* const known = SDL_GetWindowFromID(window);
		return known != nullptr ? static_cast<uint64_t>(SDL_GetNumberProperty(
									  SDL_GetWindowProperties(known), SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0))
								: 0;
	}

	void SdlWindowSystem::destroyWindow(WindowId window)
	{
#ifdef __linux__
		if (const uint64_t x11 = x11Window(window); x11 != 0 && !m_displayLost)
			releaseX11Editors(x11Display(sdlWindow(window)), x11);
#endif
		m_inputTargets.erase(window);
		m_drops.erase(window);
		m_layerWindows.erase(window);
#ifdef __linux__
		// SDL destroys a window's children with it: the next followLayerWindows gives the layer another one.
		for (const auto& [id, state] : m_layerWindows)
			if (SDL_Window* sdl = sdlWindow(id); sdl != nullptr && SDL_GetWindowParent(sdl) == sdlWindow(window))
				SDL_SetWindowParent(sdl, nullptr);
#endif
		if (m_dragSource == window)
			m_dragSource = 0; // SDL no longer tells of its end
		SDL_DestroyWindow(sdlWindow(window));
		m_textInputs.erase(window);
	}

	SDL_Window* SdlWindowSystem::sdlWindow(WindowId window)
	{
		return SDL_GetWindowFromID(window);
	}

	void SdlWindowSystem::setTitle(WindowId window, const std::string& title)
	{
		if (SDL_Window* sdl = sdlWindow(window); sdl != nullptr && !SDL_SetWindowTitle(sdl, title.c_str()))
			logging::warning("SDL cannot set a window's title: {}", SDL_GetError());
	}

	Rect SdlWindowSystem::bounds(WindowId window) const
	{
		Rect result;
		SDL_Window* sdl = sdlWindow(window);
		SDL_GetWindowPosition(sdl, &result.x, &result.y);
		SDL_GetWindowSize(sdl, &result.width, &result.height);
		return result;
	}

	void SdlWindowSystem::setBounds(WindowId window, const Rect& bounds)
	{
		SDL_Window* sdl = sdlWindow(window);
#ifndef _WIN32
		// A header that grows over its frame for a menu comes in front of it, as a click into the frame put that there.
		if (int height = 0;
			m_layerWindows.count(window) != 0 && SDL_GetWindowSize(sdl, nullptr, &height) && bounds.height > height)
		{
			SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_RAISED, "0");
			SDL_RaiseWindow(sdl);
			SDL_ResetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_RAISED);
		}
#endif
		SDL_SetWindowPosition(sdl, bounds.x, bounds.y);
		SDL_SetWindowSize(sdl, bounds.width, bounds.height);
	}

	void SdlWindowSystem::minimize(WindowId window)
	{
		if (SDL_Window* sdl = sdlWindow(window); sdl != nullptr && !SDL_MinimizeWindow(sdl))
			logging::warning("SDL cannot minimize a window: {}", SDL_GetError());
	}

	void SdlWindowSystem::restore(WindowId window)
	{
		SDL_Window* sdl = sdlWindow(window);
		if (sdl != nullptr && (SDL_GetWindowFlags(sdl) & SDL_WINDOW_MINIMIZED) != 0 && !SDL_RestoreWindow(sdl))
			logging::warning("SDL cannot restore a window: {}", SDL_GetError());
	}

	bool SdlWindowSystem::maximized(WindowId window) const
	{
		SDL_Window* sdl = sdlWindow(window);
		return sdl != nullptr && (SDL_GetWindowFlags(sdl) & SDL_WINDOW_MAXIMIZED) != 0;
	}

	void SdlWindowSystem::setMaximized(WindowId window, bool maximized)
	{
		SDL_Window* sdl = sdlWindow(window);
		if (sdl == nullptr || this->maximized(window) == maximized)
			return;
		if (!(maximized ? SDL_MaximizeWindow(sdl) : SDL_RestoreWindow(sdl)))
			logging::warning("SDL cannot maximize or restore a window: {}", SDL_GetError());
	}

	bool SdlWindowSystem::covered(WindowId window, [[maybe_unused]] const Rect& area) const
	{
		SDL_Window* sdl = sdlWindow(window);
		const bool minimized = sdl == nullptr || (SDL_GetWindowFlags(sdl) & SDL_WINDOW_MINIMIZED) != 0;
#ifdef _WIN32
		if (minimized)
			return true;
		struct Search
		{
			HWND own = nullptr;
			RECT area = {};
			std::set<HWND> others;
			bool covered = false;
		} search;
		search.own = nativeWindow(sdl);
		search.area = {area.x, area.y, area.x + area.width, area.y + area.height};
		int count = 0;
		SDL_Window** windows = SDL_GetWindows(&count);
		for (int i = 0; i < count; ++i)
		{
			// Hidden windows, as the UI tests', are only in front of each other.
			const SDL_WindowFlags flags = SDL_GetWindowFlags(windows[i]);
			if ((flags & SDL_WINDOW_MINIMIZED) == 0 && ((flags ^ SDL_GetWindowFlags(sdl)) & SDL_WINDOW_HIDDEN) == 0)
				search.others.insert(nativeWindow(windows[i]));
		}
		SDL_free(windows);
		// From the front to the back, until the window itself.
		EnumWindows(
			[](HWND each, LPARAM parameter) -> BOOL
			{
				auto& search = *reinterpret_cast<Search*>(parameter);
				if (each == search.own)
					return FALSE;
				if (search.others.count(each) == 0)
					return TRUE;
				// Without the invisible borders, which overlap a window beside it.
				RECT bounds = {};
				if (FAILED(DwmGetWindowAttribute(each, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))))
					GetWindowRect(each, &bounds);
				RECT common = {};
				search.covered = IntersectRect(&common, &bounds, &search.area) != FALSE;
				return search.covered ? FALSE : TRUE;
			},
			reinterpret_cast<LPARAM>(&search));
		return search.covered;
#elif defined(__APPLE__)
		return minimized ||
			macWindowCovered(
				SDL_GetPointerProperty(SDL_GetWindowProperties(sdl), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr),
				area);
#else
		return minimized;
#endif
	}

	bool SdlWindowSystem::activeWithDockedEditor()
	{
#ifdef __APPLE__
		return macApplicationActive();
#else
		return true; // Windows' host process puts the window in front
#endif
	}

	FrameLayerState SdlWindowSystem::frameLayer(WindowId window) const
	{
		FrameLayerState state;
		const auto found = m_layerWindows.find(window);
		if (found == m_layerWindows.end())
			return state;
		state.topmost = found->second.topmost;
		state.putAway = found->second.putAway;
		return state;
	}

	// Puts a new window into the layer of the plugin editors' frames, with what Windows or macOS tells of the active
	// application and of GNUbase's windows being minimized. On Linux the window manager does it all for a window that
	// belongs to another one.
	void SdlWindowSystem::addLayerWindow(WindowId window)
	{
		m_layerWindows[window] = LayerWindow{};
#ifdef _WIN32
		if (m_foregroundHook == nullptr)
		{
			g_foreground = GetForegroundWindow();
			m_foregroundHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
				foregroundChanged, 0, 0, WINEVENT_OUTOFCONTEXT);
		}
		if (m_minimizeHook == nullptr)
			m_minimizeHook = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr,
				minimizeChanged, 0, 0, WINEVENT_OUTOFCONTEXT);
#elif defined(__APPLE__)
		if (void* const own = SDL_GetPointerProperty(
				SDL_GetWindowProperties(sdlWindow(window)), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr))
			macJoinFrameLayer(own);
		if (m_framesShow == nullptr)
			m_framesShow = watchMacFramesShow(
				[event = m_layerEvent]
				{
					SDL_Event changed{};
					changed.type = event;
					if (event == 0 || !SDL_PushEvent(&changed))
						logging::debug("Cannot hand a window's change to the UI: {}", SDL_GetError());
				});
#endif
		followLayerWindows();
	}

	// Whether every window of GNUbase's that it shows is minimized, the layer's left out: the one a notification named
	// counts as it said, since Windows sends it before or after the change. A window GNUbase doesn't show is none of
	// them, as the hosts count only the engine's visible windows (pluginhost/editorframes.cpp).
	bool SdlWindowSystem::windowsMinimized() const
	{
		int count = 0;
		SDL_Window** windows = SDL_GetWindows(&count);
		bool any = false;
		bool open = false;
		for (int i = 0; i < count; ++i)
		{
			const WindowId id = SDL_GetWindowID(windows[i]);
			if (m_layerWindows.count(id) != 0)
				continue;
			const SDL_WindowFlags flags = SDL_GetWindowFlags(windows[i]);
			const bool showing = (flags & SDL_WINDOW_HIDDEN) == 0;
#ifdef _WIN32
			const HWND window = nativeWindow(windows[i]);
			bool minimized = (flags & SDL_WINDOW_MINIMIZED) != 0 || (window != nullptr && IsIconic(window) != FALSE);
			if (g_minimizedHeard && window != nullptr && window == g_minimizedWindow)
				minimized = g_minimizedWindowState;
			if (!showing && !minimized)
				continue;
			any = true;
			open = open || !minimized;
#else
			if (!showing && (flags & SDL_WINDOW_MINIMIZED) == 0)
				continue;
			any = true;
			open = open || (flags & SDL_WINDOW_MINIMIZED) == 0;
#endif
		}
		SDL_free(static_cast<void*>(windows));
		return any && !open;
	}

#ifdef __linux__
	SDL_Window* SdlWindowSystem::layerOwner() const
	{
		const auto belongs = [this](SDL_Window* window)
		{ return window != nullptr && m_layerWindows.count(SDL_GetWindowID(window)) == 0; };
		if (SDL_Window* focused = SDL_GetKeyboardFocus(); belongs(focused))
			return focused;
		for (const auto& [id, state] : m_layerWindows)
			if (SDL_Window* sdl = sdlWindow(id); sdl != nullptr && SDL_GetWindowParent(sdl) != nullptr)
				return SDL_GetWindowParent(sdl); // while another application has the focus
		int count = 0;
		SDL_Window** windows = SDL_GetWindows(&count);
		SDL_Window* first = nullptr; // SDL lists the newest one first, so this is the project window
		for (int i = 0; i < count; ++i)
			if (belongs(windows[i]))
				first = windows[i];
		SDL_free(static_cast<void*>(windows));
		return first;
	}
#endif

	// Keeps the layer windows with the plugin editors' frames, as the hosts keep those (pluginhost/editorframes.cpp):
	// topmost while GNUbase or one of its plugin hosts is the active application, otherwise right behind the active
	// one's window, and put away while every window GNUbase shows is minimized. A window that was hidden before shows
	// again as it was.
	void SdlWindowSystem::followLayerWindows()
	{
		if (m_layerWindows.empty())
			return;
#ifdef __linux__
		// The window manager keeps them in front of their parent and minimizes them with it.
		SDL_Window* const owner = layerOwner();
		for (const auto& [id, state] : m_layerWindows)
			if (SDL_Window* sdl = sdlWindow(id);
				sdl != nullptr && SDL_GetWindowParent(sdl) != owner && !SDL_SetWindowParent(sdl, owner))
				logging::debug("SDL cannot set a window's parent: {}", SDL_GetError());
#else
#ifdef _WIN32
		const bool minimized = windowsMinimized();
		const bool active = applicationActive();
		const HWND activeWindow = g_foreground;
#else
		const bool active = macFramesShow();
		const bool minimized = windowsMinimized() || !active; // macOS' frames hide with another application, too
#endif
		for (auto& [id, state] : m_layerWindows)
		{
			SDL_Window* sdl = sdlWindow(id);
			if (sdl == nullptr)
				continue;
			state.topmost = active;
#ifdef _WIN32
			if (HWND window = nativeWindow(sdl); window != nullptr)
			{
				if (active)
				{
					if (!topmost(window))
						SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, g_keep);
				}
				else
				{
					if (topmost(window))
						SetWindowPos(window, HWND_NOTOPMOST, 0, 0, 0, 0, g_keep);
					// Behind the active application's window, which Windows puts in front of this application's.
					if (activeWindow != nullptr && activeWindow != window)
						SetWindowPos(window, activeWindow, 0, 0, 0, 0, g_keep);
				}
			}
#endif
			if (minimized != state.putAway)
			{
				state.putAway = minimized;
				const bool showing = (SDL_GetWindowFlags(sdl) & SDL_WINDOW_HIDDEN) == 0;
				if (minimized && showing)
				{
					SDL_HideWindow(sdl);
					state.hidItself = true;
				}
				else if (!minimized && state.hidItself)
				{
					SDL_ShowWindow(sdl);
					state.hidItself = false;
				}
			}
		}
#endif
	}

	void SdlWindowSystem::raise(WindowId window)
	{
		SDL_Window* sdl = sdlWindow(window);
		if (sdl == nullptr)
			return;
		const SDL_WindowFlags flags = SDL_GetWindowFlags(sdl);
		// Only a minimized one: restoring a maximized window would make it smaller.
		if ((flags & SDL_WINDOW_MINIMIZED) != 0 && !SDL_RestoreWindow(sdl))
			logging::warning("SDL cannot restore a window: {}", SDL_GetError());
#ifdef _WIN32
		// SDL doesn't raise a hidden window, as the UI tests', but covered() reads the order they are in too.
		if ((flags & SDL_WINDOW_HIDDEN) != 0)
		{
			if (HWND hwnd = nativeWindow(sdl); hwnd != nullptr)
			{
				// Behind another program's foreground window, HWND_TOP doesn't put this one in front of it, so put
				// our other hidden windows directly behind this one instead: their order is what covered() reads.
				int count = 0;
				SDL_Window** windows = SDL_GetWindows(&count);
				for (int i = 0; i < count; ++i)
				{
					if (windows[i] == sdl || (SDL_GetWindowFlags(windows[i]) & SDL_WINDOW_HIDDEN) == 0)
						continue;
					if (HWND other = nativeWindow(windows[i]); other != nullptr)
						SetWindowPos(other, hwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
				}
				SDL_free(static_cast<void*>(windows));
			}
		}
#endif
		SDL_RaiseWindow(sdl);
	}

	Size SdlWindowSystem::pixelSize(WindowId window) const
	{
		Size result;
		SDL_GetWindowSizeInPixels(sdlWindow(window), &result.width, &result.height);
		return result;
	}

	float SdlWindowSystem::scale(WindowId window) const
	{
		const float scale = SDL_GetWindowDisplayScale(sdlWindow(window));
		return scale > 0.0F ? scale : 1.0F;
	}

	void SdlWindowSystem::setInputTarget(WindowId window, Rml::Context* context)
	{
		if (context != nullptr)
			m_inputTargets[window] = context;
		else
			m_inputTargets.erase(window);
	}

	Rml::TextInputHandler* SdlWindowSystem::textInputHandler(WindowId window)
	{
		const auto it = m_textInputs.find(window);
		return it == m_textInputs.end() ? nullptr : it->second.get();
	}

	bool SdlWindowSystem::textInputActive(WindowId window) const
	{
		return SDL_TextInputActive(sdlWindow(window));
	}

	std::string SdlWindowSystem::clipboardText() const
	{
		char* text = SDL_GetClipboardText();
		std::string result = text != nullptr ? text : "";
		SDL_free(text);
		return result;
	}

	void SdlWindowSystem::setClipboardText(const std::string& text)
	{
		SDL_SetClipboardText(text.c_str());
	}

	void SdlWindowSystem::DestroyCursor::operator()(SDL_Cursor* cursor) const
	{
		SDL_DestroyCursor(cursor);
	}

	void SdlWindowSystem::setCursor(const Cursor& cursor)
	{
		auto found = m_cursors.find(cursor.name);
		if (found == m_cursors.end())
		{
			SDL_Cursor* made = nullptr;
			if (!cursor.images.empty())
			{
				// The picture at scale 1, with the others for HiDPI monitors, of which SDL takes the nearest to the
				// monitor's scale (Windows, macOS, Wayland; X11 shows the first).
				SDL_Surface* base = surfaceOf(cursor.images.front());
				for (size_t i = 1; base != nullptr && i < cursor.images.size(); ++i)
					if (SDL_Surface* scaled = surfaceOf(cursor.images[i]))
					{
						SDL_AddSurfaceAlternateImage(base, scaled);
						SDL_DestroySurface(scaled); // the base keeps a reference
					}
				if (base != nullptr)
				{
					const Point hotspot = cursor.images.front().hotspot;
					made = SDL_CreateColorCursor(base, hotspot.x, hotspot.y);
					SDL_DestroySurface(base);
				}
			}
			else if (const std::optional<SDL_SystemCursor> system = systemCursor(cursor.name))
			{
				made = SDL_CreateSystemCursor(*system);
			}
			if (made == nullptr && !cursor.name.empty())
				logging::debug("The mouse pointer {} is the OS's arrow: {}", cursor.name, SDL_GetError());
			found = m_cursors.emplace(cursor.name, std::unique_ptr<SDL_Cursor, DestroyCursor>(made)).first;
		}
		SDL_SetCursor(found->second != nullptr ? found->second.get() : SDL_GetDefaultCursor());
	}

	void SdlWindowSystem::showFileDialog(uint64_t id, const FileDialog& dialog)
	{
		auto request = std::make_unique<DialogRequest>();
		request->eventType = m_dialogEvent;
		request->id = id;
		request->patterns.reserve(dialog.filters.size());
		for (const FileFilter& filter : dialog.filters)
			request->patterns.push_back(filter.extensions);
		for (size_t i = 0; i < dialog.filters.size(); ++i)
			request->filters.push_back({dialog.filters[i].name.c_str(), request->patterns[i].c_str()});

		const SDL_PropertiesID properties = SDL_CreateProperties();
		if (!request->filters.empty())
		{
			SDL_SetPointerProperty(properties, SDL_PROP_FILE_DIALOG_FILTERS_POINTER, request->filters.data());
			SDL_SetNumberProperty(
				properties, SDL_PROP_FILE_DIALOG_NFILTERS_NUMBER, static_cast<Sint64>(request->filters.size()));
		}
		if (SDL_Window* parent = sdlWindow(dialog.parent))
			SDL_SetPointerProperty(properties, SDL_PROP_FILE_DIALOG_WINDOW_POINTER, parent);
		if (!dialog.location.empty())
			SDL_SetStringProperty(properties, SDL_PROP_FILE_DIALOG_LOCATION_STRING, dialog.location.u8string().c_str());
		if (!dialog.title.empty())
			SDL_SetStringProperty(properties, SDL_PROP_FILE_DIALOG_TITLE_STRING, dialog.title.c_str());
		SDL_SetBooleanProperty(properties, SDL_PROP_FILE_DIALOG_MANY_BOOLEAN, dialog.many);
		// The callback owns the request; it may run before this returns.
		SDL_ShowFileDialogWithProperties(dialogType(dialog.kind), dialogClosed, request.release(), properties);
		SDL_DestroyProperties(properties);
	}

	std::optional<WindowEvent> SdlWindowSystem::nextEvent(std::optional<std::chrono::milliseconds> timeout)
	{
		const Clock::time_point deadline = timeout ? Clock::now() + *timeout : Clock::time_point::max();
		constexpr auto checkSignal = std::chrono::milliseconds(100);
		for (;;)
		{
			if (m_displayLost && !m_displayLostTold)
			{
				m_displayLostTold = true;
				return WindowEvent{WindowEventKind::DisplayLost};
			}
			if (m_displayLost)
			{
				// SDL has nothing to tell any more, and would return at once: the shell looks for posted work instead.
				if (timeout && *timeout <= std::chrono::milliseconds(0))
					return std::nullopt;
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				return WindowEvent{WindowEventKind::Wake};
			}
			if (g_signalQuit != 0)
			{
				g_signalQuit = 0;
				return WindowEvent{WindowEventKind::SignalQuit};
			}
			// Wake once in a while to notice a signal while the shell waits for events.
			auto wait = static_cast<Sint32>(checkSignal.count());
			if (timeout)
			{
				const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
				wait = static_cast<Sint32>(
					std::clamp<std::chrono::milliseconds::rep>(left.count(), 0, checkSignal.count()));
			}
			SDL_Event event;
			m_waitedInside = false;
			m_waitingForEvent = true;
			const bool arrived = SDL_WaitEventTimeout(&event, wait);
			m_waitingForEvent = false;
			if (!arrived)
			{
				if (g_signalQuit != 0)
				{
					g_signalQuit = 0;
					return WindowEvent{WindowEventKind::SignalQuit};
				}
				if (m_waitedInside) // what the handler did may need the caller before the timeout
					return WindowEvent{WindowEventKind::Wake};
				if (timeout && Clock::now() >= deadline)
					return std::nullopt;
				continue;
			}
			if (std::optional<WindowEvent> translated = translate(event))
				return translated;
			if (m_waitedInside)
				return WindowEvent{WindowEventKind::Wake};
		}
	}

	void SdlWindowSystem::waitInside()
	{
		if (!m_waitingForEvent || !m_onWaiting)
			return;
		m_waitingForEvent = false; // the handler doesn't run inside itself
		m_waitedInside = true;
		SDL_FlushEvent(m_wakeEvent); // they pile up as long as the loop runs, and the handler does what they are for
		m_onWaiting();
		m_waitingForEvent = true;
	}

	void SdlWindowSystem::wake()
	{
#ifdef __linux__
		// SDL's X11 driver wakes its own wait through Xlib, which ends the process when the server is gone.
		if (m_watchingDisplay && m_displayWatch->lost())
			displayLost();
#endif
		if (m_displayLost)
			return; // nextEvent doesn't wait
		// SDL's event queue takes events from any thread.
		SDL_Event event{};
		event.type = m_wakeEvent;
		if (m_wakeEvent == 0 || !SDL_PushEvent(&event))
			logging::warning("Cannot wake the UI thread: {}", SDL_GetError());
	}

	std::optional<WindowEvent> SdlWindowSystem::translate(SDL_Event& event)
	{
#ifdef __APPLE__
		if (event.type == SDL_EVENT_WINDOW_MINIMIZED || event.type == SDL_EVENT_WINDOW_RESTORED ||
			event.type == SDL_EVENT_WINDOW_MAXIMIZED || event.type == SDL_EVENT_WINDOW_SHOWN ||
			event.type == SDL_EVENT_WINDOW_HIDDEN || event.type == SDL_EVENT_WINDOW_DESTROYED ||
			// The system has it on the screen only now, or no longer: the plugin hosts ask the system.
			event.type == SDL_EVENT_WINDOW_EXPOSED || event.type == SDL_EVENT_WINDOW_OCCLUDED)
		{
			m_minimizedNotice.set(windowsMinimized());
			followLayerWindows();
		}
#endif
#ifdef __linux__
		if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED || event.type == SDL_EVENT_WINDOW_DESTROYED)
			followLayerWindows();
#endif
		if (event.type == m_wakeEvent && m_wakeEvent != 0)
			return WindowEvent{WindowEventKind::Wake};
		if (event.type == m_layerEvent && m_layerEvent != 0)
		{
			// The active application or GNUbase's minimized state changed: the layer windows follow.
			followLayerWindows();
			return std::nullopt;
		}
		if (event.type == m_menuBarEvent && m_menuBarEvent != 0)
			return WindowEvent{WindowEventKind::MenuBarToggled, event.user.windowID};
		if (event.type == m_dialogEvent)
		{
			const std::unique_ptr<DialogResult> result(static_cast<DialogResult*>(event.user.data1));
			WindowEvent closed{WindowEventKind::FileDialogClosed};
			closed.dialog = result->id;
			closed.files = std::move(result->files);
			closed.error = std::move(result->error);
			return closed;
		}
		// Joystick events wake the shell so that the joysticks are read in its next step.
		if (event.type == SDL_EVENT_JOYSTICK_AXIS_MOTION || event.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN ||
			event.type == SDL_EVENT_JOYSTICK_BUTTON_UP || event.type == SDL_EVENT_JOYSTICK_ADDED ||
			event.type == SDL_EVENT_JOYSTICK_REMOVED)
			return WindowEvent{WindowEventKind::Wake};

#ifdef __linux__
		// SDL's Wayland driver asks to quit when the compositor is gone, and may notice it before the watch.
		if (event.type == SDL_EVENT_QUIT && m_displayWatch != nullptr && m_displayWatch->lost())
		{
			displayLost(); // it quits without a question, which nobody would see
			return std::nullopt;
		}
#endif
		SDL_Window* window = SDL_GetWindowFromEvent(&event);
		const WindowId id = window != nullptr ? SDL_GetWindowID(window) : 0;
		switch (event.type)
		{
		case SDL_EVENT_TEXT_EDITING:
			if (const auto input = m_textInputs.find(id); input != m_textInputs.end())
			{
				input->second->edit(event.edit);
				return WindowEvent{WindowEventKind::Input, id};
			}
			return std::nullopt;
		case SDL_EVENT_DROP_BEGIN:
			m_drops[id] = {};
			return std::nullopt;
		case SDL_EVENT_DROP_FILE:
		case SDL_EVENT_DROP_POSITION:
		{
			Drop& drop = m_drops[id];
			if (event.type == SDL_EVENT_DROP_FILE && event.drop.data != nullptr)
				drop.files.push_back(std::filesystem::u8path(event.drop.data));
			if (window != nullptr)
				drop.position = pixelsOf(window, event.drop.x, event.drop.y);
			if (event.type != SDL_EVENT_DROP_POSITION || m_dragSource == 0)
				return std::nullopt;
			WindowEvent moved{WindowEventKind::DragMoved, id};
			moved.position = drop.position;
			moved.modifiers = RmlSDL::GetKeyModifierState();
			return moved;
		}
		case SDL_EVENT_DROP_TEXT:
		{
			if (window == nullptr || event.drop.source == nullptr || event.drop.data == nullptr ||
				std::string(event.drop.source) != g_dragType)
				return std::nullopt; // another application's text
			WindowEvent dropped{WindowEventKind::DragDropped, id};
			dropped.position = pixelsOf(window, event.drop.x, event.drop.y);
			dropped.payload = event.drop.data;
			dropped.modifiers = RmlSDL::GetKeyModifierState();
			return dropped;
		}
		case SDL_EVENT_DRAG_FINISHED:
			m_dragSource = 0;
			m_leftHeld.erase(id);
			return WindowEvent{WindowEventKind::DragEnded, id};
		case SDL_EVENT_DROP_COMPLETE:
		{
			const auto drop = m_drops.find(id);
			if (drop == m_drops.end())
				return std::nullopt;
			WindowEvent dropped{WindowEventKind::FilesDropped, id};
			dropped.position = drop->second.position;
			dropped.files = std::move(drop->second.files);
			m_drops.erase(drop);
			if (dropped.files.empty())
				return std::nullopt; // text, or a drag that left without dropping
			return dropped;
		}
		default:
			break;
		}

		// A window manager moves, resizes or fullscreens the window for a shortcut that uses Alt, such as Alt and a
		// mouse drag, and takes the other key or button itself: the Alt held then isn't pressed alone.
		if (event.type == SDL_EVENT_WINDOW_MOVED || event.type == SDL_EVENT_WINDOW_RESIZED ||
			event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED || event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN ||
			event.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN || event.type == SDL_EVENT_WINDOW_MAXIMIZED ||
			event.type == SDL_EVENT_WINDOW_MINIMIZED || event.type == SDL_EVENT_WINDOW_RESTORED)
			cancelMenuBarAlt();
		if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
		{
			m_keyboardGained = id;
			m_keyboardGainedAt = event.window.timestamp;
		}
		if (isInput(event.type))
		{
			const auto target = m_inputTargets.find(id);
			if (target == m_inputTargets.end())
				return std::nullopt;
			// The window system took the mouse over for a drag: SDL lets the button go, but the drag goes on.
			if (id == m_dragSource &&
				(event.type == SDL_EVENT_WINDOW_MOUSE_LEAVE ||
					(event.type == SDL_EVENT_MOUSE_BUTTON_UP && event.button.button == SDL_BUTTON_LEFT)))
				return std::nullopt;
			// A hidden window has no mouse to lose: the OS may still say so, e.g. for UI tests' windows, which would
			// take the hover from what the tests point at.
			if (event.type == SDL_EVENT_WINDOW_MOUSE_LEAVE && (SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN) != 0)
				return std::nullopt;
			// Alt pressed and released alone opens the menu bar (Popups in popupwidgets.cpp, docs/features/widgets.md),
			// but not when SDL presses or releases it for a change of the keyboard focus. When the window loses the
			// keyboard, e.g. to Alt+Tab, SDL releases the keys still held. When it gets the keyboard, e.g. by a window
			// manager's Alt+J, SDL presses the keys held for it on Linux, right after the focus event: that Alt's press
			// and release don't count.
			const bool alt = (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
				(event.key.key == SDLK_LALT || event.key.key == SDLK_RALT);
			const bool pressedForFocus = alt && event.type == SDL_EVENT_KEY_DOWN && id == m_keyboardGained &&
				event.key.timestamp < m_keyboardGainedAt + 100'000'000;
			if (event.type != SDL_EVENT_KEY_DOWN || alt)
				m_keyboardGained = 0;
			if (alt && event.type == SDL_EVENT_KEY_DOWN)
				m_altHeldOnGaining = pressedForFocus ? id : 0;
			if (pressedForFocus)
				return std::nullopt;
			if (alt && event.type == SDL_EVENT_KEY_UP && (SDL_GetKeyboardFocus() != window || m_altHeldOnGaining == id))
			{
				m_altHeldOnGaining = 0;
				return std::nullopt;
			}
			// A button goes down where the event says, not where the mouse was seen last: macOS sends no motion for a
			// click on a window that stays behind another, and a drag must not start from the old position.
			if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
			{
				const Point at = pixelsOf(window, event.button.x, event.button.y);
				target->second->ProcessMouseMove(at.x, at.y, RmlSDL::GetKeyModifierState());
			}
			if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && event.button.button == SDL_BUTTON_LEFT)
				m_leftHeld.insert(id);
			else if (event.type == SDL_EVENT_MOUSE_BUTTON_UP && event.button.button == SDL_BUTTON_LEFT)
				m_leftHeld.erase(id);
			// SDL doesn't release the mouse buttons with the focus, and the button may go up over another application,
			// e.g. after Alt+Tab: the context's drag ends here instead of following the mouse without a button
			// (#1191). The mouse leaves first, so that the button going up clicks nothing.
			WindowEvent input{WindowEventKind::Input, id};
			if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST && id != m_dragSource && m_leftHeld.erase(id) != 0)
			{
				target->second->ProcessMouseLeave();
				target->second->ProcessMouseButtonUp(0, RmlSDL::GetKeyModifierState());
				input.buttonUp = 0;
			}
			if (event.type == SDL_EVENT_MOUSE_MOTION && (event.motion.state & SDL_BUTTON_LMASK) != 0)
			{
				const Point at = pixelsOf(window, event.motion.x, event.motion.y);
				const Size size = pixelSize(id);
				if (at.x < 0 || at.y < 0 || at.x >= size.width || at.y >= size.height)
					input.draggedOut = at;
			}
			if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
				input.buttonDown = RmlSDL::ConvertMouseButton(event.button.button);
#ifdef __linux__
			if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
				if (const uint64_t x11 = x11Window(id); x11 != 0)
					takeX11Focus(x11Display(window), x11); // the editors in it get no such event
#endif
			if (event.type == SDL_EVENT_MOUSE_BUTTON_UP)
				input.buttonUp = RmlSDL::ConvertMouseButton(event.button.button);
			const bool unused = RmlSDL::InputEventHandler(target->second, window, event);
			// AltGr alone isn't Alt alone, as native menu bars have it (#568). Its key still reaches the keys.
			if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_RALT && hasAltGr())
				cancelMenuBarAlt();
			// One key command per press, and again on the OS's key repeats for those that ask for them.
			if (event.type == SDL_EVENT_KEY_DOWN && unused)
				input.key = KeyPress{RmlSDL::ConvertKey(static_cast<int>(event.key.key)), RmlSDL::GetKeyModifierState(),
					positionOf(event.key.scancode), false, event.key.repeat};
			else if (event.type == SDL_EVENT_KEY_UP)
				input.keyUp =
					KeyPress{RmlSDL::ConvertKey(static_cast<int>(event.key.key)), 0, positionOf(event.key.scancode)};
			else if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) // a key held then goes up elsewhere
				input.keyUp = KeyPress{Rml::Input::KI_UNKNOWN, 0, Rml::Input::KI_UNKNOWN, true};
			return input;
		}
		if (const std::optional<WindowEventKind> kind = kindOf(event.type))
			return WindowEvent{*kind, id};
		return std::nullopt;
	}
}
