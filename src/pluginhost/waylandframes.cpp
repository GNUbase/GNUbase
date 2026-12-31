// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/waylandframes.h"

#include "platform/log.h"

#include <dlfcn.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client-core.h>

#include <algorithm>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::pluginhost::wayland
{
	namespace
	{
		// libwayland-client. It is loaded when the first editor asks for it, so that a host process starts and GNUbase
		// builds a 32-bit one where it is missing.
		struct Library
		{
			decltype(&wl_proxy_add_listener) addListener = nullptr;
			decltype(&wl_proxy_create_wrapper) createWrapper = nullptr;
			decltype(&wl_proxy_destroy) destroy = nullptr;
			decltype(&wl_proxy_get_user_data) getUserData = nullptr;
			decltype(&wl_proxy_get_version) getVersion = nullptr;
			decltype(&wl_proxy_marshal_flags) marshalFlags = nullptr;
			decltype(&wl_proxy_set_queue) setQueue = nullptr;
			decltype(&wl_proxy_set_user_data) setUserData = nullptr;
			decltype(&wl_proxy_wrapper_destroy) destroyWrapper = nullptr;

			decltype(&wl_display_connect) connect = nullptr;
			decltype(&wl_display_create_queue) createQueue = nullptr;
			decltype(&wl_display_disconnect) disconnect = nullptr;
			decltype(&wl_display_dispatch_pending) dispatchDefault = nullptr;
			decltype(&wl_display_dispatch_queue_pending) dispatchPending = nullptr;
			decltype(&wl_display_flush) flush = nullptr;
			decltype(&wl_display_get_error) error = nullptr;
			decltype(&wl_display_get_fd) file = nullptr;
			decltype(&wl_display_prepare_read_queue) prepareRead = nullptr;
			decltype(&wl_display_read_events) readEvents = nullptr;
			decltype(&wl_display_roundtrip_queue) roundtrip = nullptr;
			decltype(&wl_event_queue_destroy) destroyQueue = nullptr;

			bool load()
			{
				void* const library = dlopen("libwayland-client.so.0", RTLD_NOW | RTLD_LOCAL);
				return library != nullptr && symbol(library, addListener, "wl_proxy_add_listener") &&
					symbol(library, createWrapper, "wl_proxy_create_wrapper") &&
					symbol(library, destroy, "wl_proxy_destroy") &&
					symbol(library, getUserData, "wl_proxy_get_user_data") &&
					symbol(library, getVersion, "wl_proxy_get_version") &&
					symbol(library, marshalFlags, "wl_proxy_marshal_flags") &&
					symbol(library, setQueue, "wl_proxy_set_queue") &&
					symbol(library, setUserData, "wl_proxy_set_user_data") &&
					symbol(library, destroyWrapper, "wl_proxy_wrapper_destroy") &&
					symbol(library, connect, "wl_display_connect") &&
					symbol(library, createQueue, "wl_display_create_queue") &&
					symbol(library, disconnect, "wl_display_disconnect") &&
					symbol(library, dispatchDefault, "wl_display_dispatch_pending") &&
					symbol(library, dispatchPending, "wl_display_dispatch_queue_pending") &&
					symbol(library, flush, "wl_display_flush") && symbol(library, error, "wl_display_get_error") &&
					symbol(library, file, "wl_display_get_fd") &&
					symbol(library, prepareRead, "wl_display_prepare_read_queue") &&
					symbol(library, readEvents, "wl_display_read_events") &&
					symbol(library, roundtrip, "wl_display_roundtrip_queue") &&
					symbol(library, destroyQueue, "wl_event_queue_destroy");
			}

		private:
			template <typename Function> static bool symbol(void* library, Function& function, const char* name)
			{
				function = reinterpret_cast<Function>(dlsym(library, name));
				return function != nullptr;
			}
		};

		Library g_library;
	}
}

// The protocols, whose functions call those of g_library (CMakeLists.txt).
#include <gnubase-wayland.h>
#include <gnubase-xdg-decoration-unstable-v1.h>
#include <gnubase-xdg-foreign-unstable-v2.h>
#include <gnubase-xdg-shell.h>

namespace gnubase::pluginhost::wayland
{
	namespace
	{
		using plugin::WindowApi;
		using plugin::WindowHandle;
		using plugin::remote::EditorFrame;
		using plugin::remote::EditorFrameListener;

		constexpr uint32_t g_maxSize = 16384; // 1 GiB of 32-bit pixels, which a pool's 32-bit size holds
		constexpr int g_patience = 3;         // turns of the main loop

		class WaylandFrame;

		// What the frames share. The connection opens with the first editor that asks for it.
		wl_display* g_display = nullptr;
		wl_event_queue* g_queue = nullptr; // the frames' events, so that a plugin's calls never handle them
		wl_registry* g_registry = nullptr;
		wl_compositor* g_compositor = nullptr;
		wl_shm* g_memory = nullptr;
		xdg_wm_base* g_shell = nullptr;
		zxdg_decoration_manager_v1* g_decorations = nullptr;
		zxdg_importer_v2* g_importer = nullptr; // null: the frames stay in front of no window
		std::vector<WaylandFrame*> g_frames;
		int g_connections = 0; // of plugins, which read the connection then
		int g_unread = 0;      // the turns in a row in which the plugins left events unread
		bool g_failed = false; // the compositor ended the connection

		class WaylandFrame final : public EditorFrame
		{
		public:
			WaylandFrame(std::string title, EditorFrameListener& listener)
				: m_listener(listener), m_title(std::move(title)), m_surface(wl_compositor_create_surface(g_compositor))
			{
				makeWindow();
				g_frames.push_back(this);
			}

			~WaylandFrame() override
			{
				g_frames.erase(std::remove(g_frames.begin(), g_frames.end(), this), g_frames.end());
				destroyWindow();
				wl_surface_destroy(m_surface);
				g_library.flush(g_display);
			}

			WaylandFrame(const WaylandFrame&) = delete;
			WaylandFrame& operator=(const WaylandFrame&) = delete;
			WaylandFrame(WaylandFrame&&) = delete;
			WaylandFrame& operator=(WaylandFrame&&) = delete;

			WindowHandle window() const override { return {WindowApi::Wayland, handle(), {}}; }

			FrameObjects objects() const
			{
				return {m_surface, m_shellSurface, m_toplevel, m_size.first, m_size.second};
			}

			void setSize(uint32_t width, uint32_t height) override
			{
				const Size size(std::clamp(width, 1U, g_maxSize), std::clamp(height, 1U, g_maxSize));
				if (size == m_size)
					return;
				m_before = std::exchange(m_size, size);
				limit();
				draw();
				g_library.flush(g_display);
			}

			void setResizable(bool resizable) override
			{
				m_resizable = resizable;
				limit();
			}

			// The compositor answers with an event, after which draw() makes the window appear. It decides itself
			// whether the window gets the keyboard focus.
			void show() override
			{
				if (std::exchange(m_shown, true))
					return;
				xdg_toplevel_set_title(m_toplevel, m_title.c_str());
				xdg_toplevel_set_app_id(m_toplevel, "gnubase-plugin-editor");
				zxdg_toplevel_decoration_v1_set_mode(m_decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
				limit();
				followOwner();
				wl_surface_commit(m_surface);
				g_library.flush(g_display);
			}

			// A hidden window forgets everything that was said about it, so a new one takes its place.
			void hide() override
			{
				if (!std::exchange(m_shown, false))
					return;
				wl_surface_attach(m_surface, nullptr, 0, 0);
				wl_surface_commit(m_surface);
				destroyWindow();
				makeWindow();
				g_library.flush(g_display);
			}

			void setOwner(const WindowHandle& owner) override
			{
				m_owner = owner.exported;
				if (m_shown)
					followOwner();
				g_library.flush(g_display);
			}

			// No compositor gives an application the picture of a window.
			bool capture(plugin::EditorImage& /*image*/) override { return false; }

			// What the events since the last call ask for. It may call the plugin, but never destroys the frame.
			void report()
			{
				if (std::exchange(m_closed, false))
				{
					m_listener.frameClosed();
					return;
				}
				if (std::exchange(m_answers, false))
				{
					xdg_surface_ack_configure(m_shellSurface, m_serial);
					m_drawable = true;
					// The frame goes to the size the editor takes that is nearest.
					Size size = m_offered;
					if (std::exchange(m_resized, false))
					{
						m_listener.frameAdjustSize(size.first, size.second);
						if (size != m_size)
							m_listener.frameResized(size.first, size.second); // which sets the frame's size
					}
					draw();
				}
				else if (m_drawable)
				{
					// What a view draws may show only with the next commit of its parent, which isn't told of it: that
					// is how subsurfaces start out.
					wl_surface_commit(m_surface);
				}
			}

			void close() { m_closed = true; }

		private:
			using Size = std::pair<uint32_t, uint32_t>;

			uint64_t handle() const { return reinterpret_cast<uintptr_t>(m_surface); }

			void makeWindow()
			{
				static const xdg_surface_listener surfaceListener = {
					[](void* frame, xdg_surface* /*surface*/, uint32_t serial)
					{ static_cast<WaylandFrame*>(frame)->configured(serial); }};
				static const xdg_toplevel_listener toplevelListener = []
				{
					xdg_toplevel_listener made = {};
					made.configure =
						[](void* frame, xdg_toplevel* /*toplevel*/, int32_t width, int32_t height, wl_array* states)
					{ static_cast<WaylandFrame*>(frame)->offered(width, height, *states); };
					made.close = [](void* frame, xdg_toplevel* /*toplevel*/)
					{ static_cast<WaylandFrame*>(frame)->close(); };
					return made;
				}();
				m_shellSurface = xdg_wm_base_get_xdg_surface(g_shell, m_surface);
				xdg_surface_add_listener(m_shellSurface, &surfaceListener, this);
				m_toplevel = xdg_surface_get_toplevel(m_shellSurface);
				xdg_toplevel_add_listener(m_toplevel, &toplevelListener, this);
				m_decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(g_decorations, m_toplevel);
			}

			void destroyWindow()
			{
				if (m_imported != nullptr)
					zxdg_imported_v2_destroy(std::exchange(m_imported, nullptr));
				zxdg_toplevel_decoration_v1_destroy(m_decoration);
				xdg_toplevel_destroy(m_toplevel);
				xdg_surface_destroy(m_shellSurface);
				m_drawable = false;
				m_answers = false;
				m_resized = false;
				m_drawn = {};
				m_offered = {};
				m_placement = 0;
			}

			// Has the compositor keep it in front of GNUbase's window, and minimize it with that.
			void followOwner()
			{
				if (m_imported != nullptr)
					zxdg_imported_v2_destroy(std::exchange(m_imported, nullptr));
				if (g_importer == nullptr || m_owner.empty())
					return;
				m_imported = zxdg_importer_v2_import_toplevel(g_importer, m_owner.c_str());
				zxdg_imported_v2_set_parent_of(m_imported, m_surface);
			}

			// The sizes the user can drag it to, from the next commit on.
			void limit() const
			{
				const auto width = static_cast<int32_t>(m_resizable ? 0 : m_size.first); // 0: any
				const auto height = static_cast<int32_t>(m_resizable ? 0 : m_size.second);
				xdg_toplevel_set_min_size(m_toplevel, width, height);
				xdg_toplevel_set_max_size(m_toplevel, width, height);
			}

			// The size the compositor would like, 0 for any. Only one that the user chose counts, not one that repeats
			// what the frame has or had when the compositor last heard of it. Maximizing the window, putting it on a
			// part of the screen and the end of either are the user's choices too.
			void offered(int32_t width, int32_t height, const wl_array& states)
			{
				bool chosen = false;
				uint32_t placement = 0;
				const auto* const state = static_cast<const uint32_t*>(states.data);
				std::for_each(state, state + (states.size / sizeof(uint32_t)),
					[&](uint32_t each)
					{
						chosen = chosen || each == XDG_TOPLEVEL_STATE_RESIZING || each == XDG_TOPLEVEL_STATE_MAXIMIZED;
						if (each == XDG_TOPLEVEL_STATE_MAXIMIZED || each == XDG_TOPLEVEL_STATE_FULLSCREEN ||
							(each >= XDG_TOPLEVEL_STATE_TILED_LEFT && each <= XDG_TOPLEVEL_STATE_TILED_BOTTOM))
							placement |= 1U << each;
					});
				Size size(static_cast<uint32_t>(std::max(width, 0)), static_cast<uint32_t>(std::max(height, 0)));
				if (m_placement == 0 && placement != 0)
					m_free = m_size;
				const bool moved = std::exchange(m_placement, placement) != placement;
				if (moved && placement == 0 && (size.first == 0 || size.second == 0))
					size = m_free;
				if (size.first == 0 || size.second == 0)
					return;
				// The compositor may repeat a size before report() took it.
				chosen = chosen || moved || (size == m_offered ? m_resized : size != m_before);
				m_resized = m_resizable && size != m_size && chosen;
				m_offered = size;
			}

			// The end of what the compositor says at once.
			void configured(uint32_t serial)
			{
				m_serial = serial;
				m_answers = true;
			}

			// Fills the frame with black in its size, which the editor's view covers.
			void draw()
			{
				if (!m_drawable)
					return;
				if (m_drawn != m_size)
				{
					if (wl_buffer* const buffer = makeBuffer())
					{
						wl_surface_attach(m_surface, buffer, 0, 0);
						wl_surface_damage(
							m_surface, 0, 0, static_cast<int32_t>(m_size.first), static_cast<int32_t>(m_size.second));
						m_drawn = m_size;
					}
				}
				wl_surface_commit(m_surface);
			}

			// The compositor's to use until it releases it, also after the frame.
			wl_buffer* makeBuffer() const
			{
				const auto width = static_cast<int32_t>(m_size.first);
				const auto height = static_cast<int32_t>(m_size.second);
				const int32_t stride = width * 4;
				const int file = memfd_create("gnubase-plugin-editor", MFD_CLOEXEC); // full of zeros
				if (file < 0 || ftruncate(file, static_cast<off_t>(stride) * height) != 0)
				{
					logging::warning("Cannot allocate a plugin editor's frame of {} x {}", width, height);
					if (file >= 0)
						::close(file);
					return nullptr;
				}
				wl_shm_pool* const pool = wl_shm_create_pool(g_memory, file, stride * height);
				wl_buffer* const buffer =
					wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
				wl_shm_pool_destroy(pool);
				::close(file);
				static const wl_buffer_listener listener = {
					[](void* /*data*/, wl_buffer* released) { wl_buffer_destroy(released); }};
				wl_buffer_add_listener(buffer, &listener, nullptr);
				return buffer;
			}

			EditorFrameListener& m_listener;
			std::string m_title;
			std::string m_owner; // the exported handle of GNUbase's window; empty: none
			wl_surface* m_surface = nullptr;
			xdg_surface* m_shellSurface = nullptr;
			xdg_toplevel* m_toplevel = nullptr;
			zxdg_toplevel_decoration_v1* m_decoration = nullptr;
			zxdg_imported_v2* m_imported = nullptr; // the owner's window, while the frame is linked to it
			Size m_size{400, 300};
			Size m_before; // the size before this one
			Size m_drawn;
			Size m_offered; // by the compositor
			Size m_free;    // before it got its placement
			// The states in which the compositor gives it its size, a bit each: maximized, or on a part of the screen.
			uint32_t m_placement = 0;
			uint32_t m_serial = 0;
			bool m_resizable = false; // by the user
			bool m_shown = false;     // asked to show
			bool m_drawable = false;  // the compositor lets it show
			bool m_answers = false;   // the compositor waits for the answer to m_serial
			bool m_resized = false;   // m_offered is the user's doing
			bool m_closed = false;    // by the user, which the listener doesn't know yet
		};

		// Takes a part of the compositor, of a version up to the one whose events and requests are used here.
		template <typename Global> void take(Global*& global, const wl_interface& interface, wl_registry* registry,
			uint32_t name, uint32_t version, uint32_t most)
		{
			if (global == nullptr)
				global = static_cast<Global*>(wl_registry_bind(registry, name, &interface, std::min(version, most)));
		}

		void takeGlobal(void* /*data*/, wl_registry* registry, uint32_t name, const char* interface, uint32_t version)
		{
			const std::string_view kind(interface);
			if (kind == gnubase_wl_compositor_interface.name)
				take(g_compositor, gnubase_wl_compositor_interface, registry, name, version, 4);
			else if (kind == gnubase_wl_shm_interface.name)
				take(g_memory, gnubase_wl_shm_interface, registry, name, version, 1);
			else if (kind == gnubase_xdg_wm_base_interface.name)
				take(g_shell, gnubase_xdg_wm_base_interface, registry, name, version, 2);
			else if (kind == gnubase_zxdg_decoration_manager_v1_interface.name)
				take(g_decorations, gnubase_zxdg_decoration_manager_v1_interface, registry, name, version, 1);
			else if (kind == gnubase_zxdg_importer_v2_interface.name)
				take(g_importer, gnubase_zxdg_importer_v2_interface, registry, name, version, 1);
		}

		// Connects to the compositor unless it is already; false if there is none.
		bool connect()
		{
			if (g_failed && g_frames.empty() && g_connections == 0)
				disconnect(); // a new compositor may run by now
			if (g_display != nullptr)
				return !g_failed;
			static const bool loaded = g_library.load();
			if (!loaded)
			{
				logging::warning("Cannot load libwayland-client for the plugins' editors");
				return false;
			}
			g_display = g_library.connect(nullptr);
			if (g_display == nullptr)
			{
				logging::warning("Cannot connect to the Wayland compositor for the plugins' editors");
				return false;
			}
			g_queue = g_library.createQueue(g_display);
			// What is made through the wrapper, and through what that made, has its events in the queue.
			auto* const wrapper = static_cast<wl_display*>(g_library.createWrapper(g_display));
			g_library.setQueue(reinterpret_cast<wl_proxy*>(wrapper), g_queue);
			g_registry = wl_display_get_registry(wrapper);
			g_library.destroyWrapper(wrapper);
			static const wl_registry_listener listener = {
				takeGlobal, [](void* /*data*/, wl_registry* /*registry*/, uint32_t /*name*/) {}};
			wl_registry_add_listener(g_registry, &listener, nullptr);
			g_library.roundtrip(g_display, g_queue);
			if (g_shell != nullptr)
			{
				static const xdg_wm_base_listener alive = {
					[](void* /*data*/, xdg_wm_base* shell, uint32_t serial) { xdg_wm_base_pong(shell, serial); }};
				xdg_wm_base_add_listener(g_shell, &alive, nullptr);
			}
			return true;
		}

		bool readable()
		{
			pollfd ready{g_library.file(g_display), POLLIN, 0};
			return poll(&ready, 1, 0) > 0;
		}

		// Reads the events that wait into the queues of those they are for, and handles the frames'.
		void read()
		{
			while (g_library.prepareRead(g_display, g_queue) != 0)
				if (g_library.dispatchPending(g_display, g_queue) < 0)
					return;
			g_library.readEvents(g_display);
			g_library.dispatchPending(g_display, g_queue);
		}
	}

	std::unique_ptr<EditorFrame> makeFrame(const std::string& title, EditorFrameListener& listener)
	{
		if (!connect() || g_compositor == nullptr || g_memory == nullptr || g_shell == nullptr ||
			g_decorations == nullptr)
			return nullptr;
		return std::make_unique<WaylandFrame>(title, listener);
	}

	void pump()
	{
		if (g_display == nullptr || g_failed)
			return;
		if (g_connections == 0 && readable())
			read();
		else
			g_library.dispatchPending(g_display, g_queue);
		if (const int error = g_library.error(g_display); error != 0)
		{
			// Such as when a plugin breaks the protocol. The editors can't come back: the engine closes them.
			logging::error(
				"The Wayland connection of the plugins' editors failed: {}", std::string_view(std::strerror(error)));
			g_failed = true;
			for (WaylandFrame* const frame : g_frames)
				frame->close();
		}
		for (WaylandFrame* const frame : g_frames)
			frame->report();
		g_library.flush(g_display);
	}

	void readUnread()
	{
		if (g_display == nullptr || g_failed || g_connections == 0)
			return;
		g_unread = readable() ? g_unread + 1 : 0;
		if (g_unread <= g_patience)
			return;
		g_unread = 0;
		read();
		// Events may also have come since the plugins read, in each of these turns. The file no longer tells them of
		// what was read here.
		g_library.dispatchDefault(g_display);
	}

	void disconnect()
	{
		if (g_display == nullptr)
			return;
		if (g_importer != nullptr)
			zxdg_importer_v2_destroy(std::exchange(g_importer, nullptr));
		if (g_decorations != nullptr)
			zxdg_decoration_manager_v1_destroy(std::exchange(g_decorations, nullptr));
		if (g_shell != nullptr)
			xdg_wm_base_destroy(std::exchange(g_shell, nullptr));
		if (g_memory != nullptr)
			wl_shm_destroy(std::exchange(g_memory, nullptr));
		if (g_compositor != nullptr)
			wl_compositor_destroy(std::exchange(g_compositor, nullptr));
		wl_registry_destroy(std::exchange(g_registry, nullptr));
		// The buffers that the compositor still has are gone after its answer.
		if (!g_failed)
			g_library.roundtrip(g_display, g_queue);
		g_library.destroyQueue(std::exchange(g_queue, nullptr));
		g_library.disconnect(std::exchange(g_display, nullptr));
		g_failed = false;
		g_unread = 0;
	}

	wl_display* openConnection()
	{
		if (!connect())
			return nullptr;
		++g_connections;
		return g_display;
	}

	bool closeConnection(wl_display* display)
	{
		if (display == nullptr || display != g_display || g_connections == 0)
			return false;
		--g_connections;
		return true;
	}

	std::optional<FrameObjects> objectsOf(uint64_t window)
	{
		for (const WaylandFrame* const frame : g_frames)
			if (frame->window().handle == window)
				return frame->objects();
		return std::nullopt;
	}
}
