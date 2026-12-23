// SPDX-License-Identifier: GPL-3.0-or-later
#include "wayland/compositor.h"

#include <linux/input-event-codes.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <wayland-server.h>
#include <xdg-shell-server-protocol.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace gnubase::test
{
	namespace
	{
		struct Surface
		{
			std::string title;
			wl_resource* xdgSurface = nullptr;
			wl_resource* toplevel = nullptr;
			bool configured = false;
			std::vector<wl_resource*> frames; // callbacks for the next commit
		};

		struct Drag
		{
			wl_resource* source = nullptr;
			wl_resource* over = nullptr;  // the surface the mouse is over
			wl_resource* offer = nullptr; // to its client
			bool accepted = false;
			uint32_t action = 0;
			bool dropped = false; // waits for the target to finish
		};

		// Requests the tests don't need.
		template <typename... Arguments>
		void ignore(wl_client* /*client*/, wl_resource* /*resource*/, Arguments... /*arguments*/)
		{
		}

		void destroy(wl_client* /*client*/, wl_resource* resource)
		{
			wl_resource_destroy(resource);
		}
	}

	struct Compositor::State
	{
		static State& of(wl_resource* resource) { return *static_cast<State*>(wl_resource_get_user_data(resource)); }

		wl_resource* make(wl_client* client, const wl_interface& interface, int version, uint32_t id,
			const void* requests, wl_resource_destroy_func_t destroyed = nullptr)
		{
			wl_resource* resource = wl_resource_create(client, &interface, version, id);
			if (resource == nullptr)
				std::abort(); // out of memory
			wl_resource_set_implementation(resource, requests, this, destroyed);
			return resource;
		}

		uint32_t serial() const { return wl_display_next_serial(display); }

		wl_resource* titled(const std::string& title) const
		{
			const auto found = std::find_if(
				surfaces.begin(), surfaces.end(), [&](const auto& each) { return each.second.title == title; });
			return title.empty() || found == surfaces.end() ? nullptr : found->first;
		}

		// Those of a surface's client.
		static std::vector<wl_resource*> ofClient(const std::vector<wl_resource*>& all, wl_resource* surface)
		{
			std::vector<wl_resource*> found;
			std::copy_if(all.begin(), all.end(), std::back_inserter(found), [surface](wl_resource* each)
				{ return surface != nullptr && wl_resource_get_client(each) == wl_resource_get_client(surface); });
			return found;
		}

		void focusOn(wl_resource* surface, wl_fixed_t x, wl_fixed_t y)
		{
			if (surface == focus)
				return;
			for (wl_resource* pointer : ofClient(pointers, focus))
			{
				wl_pointer_send_leave(pointer, serial(), focus);
				wl_pointer_send_frame(pointer);
			}
			focus = surface;
			for (wl_resource* pointer : ofClient(pointers, focus))
			{
				wl_pointer_send_enter(pointer, serial(), focus, x, y);
				wl_pointer_send_frame(pointer);
			}
		}

		void move(const std::string& title, wl_fixed_t x, wl_fixed_t y)
		{
			if (drag.source != nullptr)
			{
				dragOver(titled(title), x, y);
				return;
			}
			if (!held)
				focusOn(titled(title), x, y);
			for (wl_resource* pointer : ofClient(pointers, focus))
			{
				wl_pointer_send_motion(pointer, ++time, x, y);
				wl_pointer_send_frame(pointer);
			}
		}

		void button(bool down)
		{
			held = down;
			if (!down && drag.source != nullptr)
			{
				drop();
				return;
			}
			const uint32_t pressed = serial();
			if (down)
				grabSerial = pressed;
			for (wl_resource* pointer : ofClient(pointers, focus))
			{
				wl_pointer_send_button(pointer, pressed, ++time, BTN_LEFT,
					down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
				wl_pointer_send_frame(pointer);
			}
		}

		// The drag is over the surface now, or over none, which hasn't said yet that it takes it.
		void enterDrag(wl_resource* surface)
		{
			drag.over = surface;
			drag.offer = nullptr;
			drag.accepted = false;
			drag.action = 0;
		}

		void dragOver(wl_resource* surface, wl_fixed_t x, wl_fixed_t y)
		{
			if (surface == drag.over)
			{
				for (wl_resource* device : ofClient(devices, surface))
					wl_data_device_send_motion(device, ++time, x, y);
				return;
			}
			for (wl_resource* device : ofClient(devices, drag.over))
				wl_data_device_send_leave(device);
			enterDrag(surface);
			for (wl_resource* device : ofClient(devices, surface))
			{
				static const struct wl_data_offer_interface requests = offerRequests();
				drag.offer = make(wl_resource_get_client(device), wl_data_offer_interface,
					wl_resource_get_version(device), 0, &requests, offerDestroyed);
				wl_data_device_send_data_offer(device, drag.offer);
				for (const std::string& type : types[drag.source])
					wl_data_offer_send_offer(drag.offer, type.c_str());
				wl_data_offer_send_source_actions(drag.offer, actions[drag.source]);
				wl_data_device_send_enter(device, serial(), surface, x, y, drag.offer);
			}
		}

		void drop()
		{
			if (drag.accepted && drag.action != 0)
			{
				drag.dropped = true;
				wl_data_source_send_dnd_drop_performed(drag.source);
				for (wl_resource* device : ofClient(devices, drag.over))
					wl_data_device_send_drop(device);
				return;
			}
			for (wl_resource* device : ofClient(devices, drag.over))
				wl_data_device_send_leave(device);
			wl_data_source_send_cancelled(drag.source);
			drag = {};
		}

		static void offerDestroyed(wl_resource* offer)
		{
			State& state = of(offer);
			if (state.drag.offer != offer)
				return;
			state.drag.offer = nullptr;
			if (!state.drag.dropped)
				return;
			wl_data_source_send_cancelled(state.drag.source); // dropped, but never finished
			state.drag = {};
		}

		static struct wl_data_offer_interface offerRequests()
		{
			struct wl_data_offer_interface requests = {};
			requests.accept = [](wl_client* /*client*/, wl_resource* offer, uint32_t /*serial*/, const char* type)
			{
				Drag& drag = of(offer).drag;
				if (drag.offer != offer)
					return;
				drag.accepted = type != nullptr;
				wl_data_source_send_target(drag.source, type);
			};
			requests.receive = [](wl_client* /*client*/, wl_resource* offer, const char* type, int32_t file)
			{
				if (of(offer).drag.offer == offer)
					wl_data_source_send_send(of(offer).drag.source, type, file);
				close(file);
			};
			requests.destroy = destroy;
			requests.finish = [](wl_client* /*client*/, wl_resource* offer)
			{
				State& state = of(offer);
				if (state.drag.offer != offer || !state.drag.dropped)
					return;
				wl_data_source_send_dnd_finished(state.drag.source);
				state.drag = {};
			};
			requests.set_actions =
				[](wl_client* /*client*/, wl_resource* offer, uint32_t offered, uint32_t /*preferred*/)
			{
				State& state = of(offer);
				if (state.drag.offer != offer)
					return;
				state.drag.action = offered & state.actions[state.drag.source] & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
				wl_data_offer_send_action(offer, state.drag.action);
				wl_data_source_send_action(state.drag.source, state.drag.action);
			};
			return requests;
		}

		static void startDrag(wl_client* /*client*/, wl_resource* device, wl_resource* source, wl_resource* origin,
			wl_resource* /*icon*/, uint32_t serial)
		{
			State& state = of(device);
			if (std::exchange(state.ignoresDrag, false) || !state.held || state.focus != origin ||
				state.grabSerial != serial || source == nullptr)
				return;
			state.drag.source = source;
			state.focusOn(nullptr, 0, 0);
		}

		static void bindDataDevices(wl_client* client, void* data, uint32_t version, uint32_t id)
		{
			static const struct wl_data_device_manager_interface requests = []
			{
				struct wl_data_device_manager_interface made = {};
				made.create_data_source = [](wl_client* owner, wl_resource* manager, uint32_t source)
				{
					static const struct wl_data_source_interface sourceRequests = []
					{
						struct wl_data_source_interface each = {};
						each.offer = [](wl_client* /*client*/, wl_resource* offered, const char* type)
						{ of(offered).types[offered].emplace_back(type); };
						each.destroy = destroy;
						each.set_actions = [](wl_client* /*client*/, wl_resource* offered, uint32_t wanted)
						{ of(offered).actions[offered] = wanted; };
						return each;
					}();
					of(manager).make(owner, wl_data_source_interface, wl_resource_get_version(manager), source,
						&sourceRequests,
						[](wl_resource* gone)
						{
							State& state = of(gone);
							state.types.erase(gone);
							state.actions.erase(gone);
							if (state.drag.source == gone)
								state.drag = {};
						});
				};
				made.get_data_device =
					[](wl_client* owner, wl_resource* manager, uint32_t device, wl_resource* /*seat*/)
				{
					static const struct wl_data_device_interface deviceRequests = []
					{
						struct wl_data_device_interface each = {};
						each.start_drag = startDrag;
						each.set_selection = ignore;
						each.release = destroy;
						return each;
					}();
					State& state = of(manager);
					state.devices.push_back(
						state.make(owner, wl_data_device_interface, wl_resource_get_version(manager), device,
							&deviceRequests, [](wl_resource* gone) { drop(of(gone).devices, gone); }));
				};
				return made;
			}();
			static_cast<State*>(data)->make(
				client, wl_data_device_manager_interface, static_cast<int>(version), id, &requests);
		}

		static void drop(std::vector<wl_resource*>& from, wl_resource* resource)
		{
			from.erase(std::remove(from.begin(), from.end(), resource), from.end());
		}

		static struct wl_surface_interface surfaceRequests()
		{
			struct wl_surface_interface requests = {};
			requests.destroy = destroy;
			requests.attach = ignore;
			requests.damage = ignore;
			requests.frame = [](wl_client* client, wl_resource* surface, uint32_t id)
			{
				State& state = of(surface);
				state.surfaces[surface].frames.push_back(state.make(client, wl_callback_interface, 1, id, nullptr,
					[](wl_resource* gone)
					{
						for (auto& [last, shown] : of(gone).surfaces)
							drop(shown.frames, gone);
					}));
			};
			requests.set_opaque_region = ignore;
			requests.set_input_region = ignore;
			requests.commit = [](wl_client* /*client*/, wl_resource* resource)
			{
				Surface& surface = of(resource).surfaces[resource];
				// Nothing is shown, so the next frame may come at once.
				for (wl_resource* callback : std::exchange(surface.frames, {}))
				{
					wl_callback_send_done(callback, ++of(resource).time);
					wl_resource_destroy(callback);
				}
				if (surface.toplevel == nullptr || std::exchange(surface.configured, true))
					return;
				wl_array states;
				wl_array_init(&states);
				xdg_toplevel_send_configure(surface.toplevel, 0, 0, &states); // the client chooses its size
				wl_array_release(&states);
				xdg_surface_send_configure(surface.xdgSurface, of(resource).serial());
			};
			requests.set_buffer_transform = ignore;
			requests.set_buffer_scale = ignore;
			requests.damage_buffer = ignore;
			return requests;
		}

		static void bindCompositor(wl_client* client, void* data, uint32_t version, uint32_t id)
		{
			static const struct wl_compositor_interface requests = []
			{
				struct wl_compositor_interface made = {};
				made.create_surface = [](wl_client* owner, wl_resource* compositor, uint32_t surface)
				{
					static const struct wl_surface_interface each = surfaceRequests();
					State& state = of(compositor);
					state.surfaces[state.make(owner, wl_surface_interface, wl_resource_get_version(compositor), surface,
						&each,
						[](wl_resource* gone)
						{
							State& last = of(gone);
							last.surfaces.erase(gone);
							if (last.focus == gone)
								last.focus = nullptr;
							if (last.drag.over == gone)
								last.enterDrag(nullptr);
						})];
				};
				made.create_region = [](wl_client* owner, wl_resource* compositor, uint32_t region)
				{
					static const struct wl_region_interface each = {destroy, ignore, ignore};
					of(compositor).make(owner, wl_region_interface, 1, region, &each);
				};
				return made;
			}();
			static_cast<State*>(data)->make(client, wl_compositor_interface, static_cast<int>(version), id, &requests);
		}

		static void bindSeat(wl_client* client, void* data, uint32_t version, uint32_t id)
		{
			static const struct wl_seat_interface requests = []
			{
				struct wl_seat_interface made = {};
				made.get_pointer = [](wl_client* owner, wl_resource* seat, uint32_t pointer)
				{
					static const struct wl_pointer_interface each = {ignore, destroy};
					State& state = of(seat);
					state.pointers.push_back(state.make(owner, wl_pointer_interface, wl_resource_get_version(seat),
						pointer, &each, [](wl_resource* gone) { drop(of(gone).pointers, gone); }));
				};
				made.get_keyboard = ignore;
				made.get_touch = ignore;
				made.release = destroy;
				return made;
			}();
			wl_resource* seat =
				static_cast<State*>(data)->make(client, wl_seat_interface, static_cast<int>(version), id, &requests);
			wl_seat_send_capabilities(seat, WL_SEAT_CAPABILITY_POINTER);
			wl_seat_send_name(seat, "test");
		}

		static void bindOutput(wl_client* client, void* data, uint32_t version, uint32_t id)
		{
			wl_resource* output =
				static_cast<State*>(data)->make(client, wl_output_interface, static_cast<int>(version), id, nullptr);
			wl_output_send_geometry(
				output, 0, 0, 480, 270, WL_OUTPUT_SUBPIXEL_UNKNOWN, "GNUbase", "test", WL_OUTPUT_TRANSFORM_NORMAL);
			wl_output_send_mode(output, WL_OUTPUT_MODE_CURRENT, 1920, 1080, 60000);
			wl_output_send_scale(output, 1);
			wl_output_send_done(output);
		}

		static struct xdg_surface_interface xdgSurfaceRequests()
		{
			struct xdg_surface_interface requests = {};
			requests.destroy = destroy;
			requests.get_toplevel = [](wl_client* client, wl_resource* xdgSurface, uint32_t id)
			{
				static const struct xdg_toplevel_interface each = []
				{
					struct xdg_toplevel_interface made = {};
					made.destroy = destroy;
					made.set_parent = ignore;
					made.set_title = [](wl_client* /*client*/, wl_resource* toplevel, const char* title)
					{
						for (auto& [surface, shown] : of(toplevel).surfaces)
							if (shown.toplevel == toplevel)
								shown.title = title;
					};
					made.set_app_id = ignore;
					made.show_window_menu = ignore;
					made.move = ignore;
					made.resize = ignore;
					made.set_max_size = ignore;
					made.set_min_size = ignore;
					made.set_maximized = ignore;
					made.unset_maximized = ignore;
					made.set_fullscreen = ignore;
					made.unset_fullscreen = ignore;
					made.set_minimized = ignore;
					return made;
				}();
				State& state = of(xdgSurface);
				for (auto& [surface, shown] : state.surfaces)
					if (shown.xdgSurface == xdgSurface)
						shown.toplevel = state.make(client, xdg_toplevel_interface, 1, id, &each,
							[](wl_resource* gone)
							{
								for (auto& [last, closed] : of(gone).surfaces)
									if (closed.toplevel == gone)
									{
										closed.title.clear();
										closed.toplevel = nullptr;
										closed.configured = false;
									}
							});
			};
			requests.get_popup = ignore;
			requests.set_window_geometry = ignore;
			requests.ack_configure = ignore;
			return requests;
		}

		static void bindShell(wl_client* client, void* data, uint32_t version, uint32_t id)
		{
			static const struct xdg_wm_base_interface requests = []
			{
				struct xdg_wm_base_interface made = {};
				made.destroy = destroy;
				made.create_positioner = ignore;
				made.get_xdg_surface = [](wl_client* owner, wl_resource* shell, uint32_t created, wl_resource* surface)
				{
					static const struct xdg_surface_interface each = xdgSurfaceRequests();
					State& state = of(shell);
					state.surfaces[surface].xdgSurface = state.make(owner, xdg_surface_interface, 1, created, &each,
						[](wl_resource* gone)
						{
							for (auto& [last, closed] : of(gone).surfaces)
								if (closed.xdgSurface == gone)
									closed.xdgSurface = nullptr;
						});
				};
				made.pong = ignore;
				return made;
			}();
			static_cast<State*>(data)->make(client, xdg_wm_base_interface, static_cast<int>(version), id, &requests);
		}

		// Runs task on the compositor's thread, sends the clients what it brought and waits for that.
		void run(std::function<void()> task)
		{
			std::packaged_task<void()> packaged(std::move(task));
			std::future<void> done = packaged.get_future();
			{
				const std::scoped_lock lock(mutex);
				tasks.push_back(std::move(packaged));
			}
			eventfd_write(wakeUp, 1);
			done.get();
		}

		static int runTasks(int file, uint32_t /*mask*/, void* data)
		{
			State& state = *static_cast<State*>(data);
			eventfd_t count = 0;
			eventfd_read(file, &count);
			std::vector<std::packaged_task<void()>> due;
			{
				const std::scoped_lock lock(state.mutex);
				due.swap(state.tasks);
			}
			for (std::packaged_task<void()>& task : due)
				task();
			return 0;
		}

		wl_display* display = nullptr;
		int wakeUp = -1;
		wl_event_source* wakeUpSource = nullptr;
		std::thread thread;
		std::mutex mutex; // guards tasks
		std::vector<std::packaged_task<void()>> tasks;

		// The compositor's thread's.
		std::map<wl_resource*, Surface> surfaces;
		std::vector<wl_resource*> pointers;
		std::vector<wl_resource*> devices;
		std::map<wl_resource*, std::vector<std::string>> types; // of the data sources
		std::map<wl_resource*, uint32_t> actions;
		wl_resource* focus = nullptr; // the surface that has the mouse
		bool held = false;            // the left button
		uint32_t grabSerial = 0;
		uint32_t time = 0;
		Drag drag;
		bool ignoresDrag = false;
	};

	Compositor::Compositor() : m_state(std::make_unique<State>())
	{
		State& state = *m_state;
		state.display = wl_display_create();
		state.wakeUp = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
		if (state.display == nullptr || state.wakeUp < 0 || wl_display_add_socket(state.display, g_socket) != 0)
			throw std::runtime_error("the test compositor cannot start");
		wl_display_init_shm(state.display);
		wl_global_create(state.display, &wl_compositor_interface, 4, &state, State::bindCompositor);
		wl_global_create(state.display, &wl_output_interface, 2, &state, State::bindOutput);
		wl_global_create(state.display, &wl_seat_interface, 5, &state, State::bindSeat);
		wl_global_create(state.display, &wl_data_device_manager_interface, 3, &state, State::bindDataDevices);
		wl_global_create(state.display, &xdg_wm_base_interface, 1, &state, State::bindShell);
		state.wakeUpSource = wl_event_loop_add_fd(
			wl_display_get_event_loop(state.display), state.wakeUp, WL_EVENT_READABLE, State::runTasks, &state);
		state.thread = std::thread([&state] { wl_display_run(state.display); });
	}

	Compositor::~Compositor()
	{
		m_state->run([this] { wl_display_terminate(m_state->display); });
		m_state->thread.join();
		wl_event_source_remove(m_state->wakeUpSource);
		wl_display_destroy_clients(m_state->display);
		wl_display_destroy(m_state->display);
		close(m_state->wakeUp);
	}

	void Compositor::move(const std::string& title, double x, double y)
	{
		m_state->run(
			[&]
			{
				m_state->move(title, wl_fixed_from_double(x), wl_fixed_from_double(y));
				wl_display_flush_clients(m_state->display);
			});
	}

	void Compositor::press()
	{
		m_state->run(
			[&]
			{
				m_state->button(true);
				wl_display_flush_clients(m_state->display);
			});
	}

	void Compositor::release()
	{
		m_state->run(
			[&]
			{
				m_state->button(false);
				wl_display_flush_clients(m_state->display);
			});
	}

	bool Compositor::dragging()
	{
		bool result = false;
		m_state->run([&] { result = m_state->drag.source != nullptr; });
		return result;
	}

	bool Compositor::accepted()
	{
		bool result = false;
		m_state->run([&] { result = m_state->drag.accepted && m_state->drag.action != 0; });
		return result;
	}

	void Compositor::ignoreNextDrag()
	{
		m_state->run([&] { m_state->ignoresDrag = true; });
	}
}
