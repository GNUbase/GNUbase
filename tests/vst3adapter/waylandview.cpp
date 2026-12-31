// SPDX-License-Identifier: GPL-3.0-or-later
#include "waylandview.h"

#include <pluginterfaces/base/funknownimpl.h>
#include <pluginterfaces/gui/iwaylandframe.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include <cstdint>
#include <string_view>
#include <vector>

DEF_CLASS_IID(vst::IWaylandFrame)
DEF_CLASS_IID(vst::IWaylandHost)

namespace gnubase::tests::vst3adapter
{
	namespace
	{
		class View final : public WaylandView,
						   public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::Linux::IEventHandler>>
		{
		public:
			View(vst::IPtr<vst::IWaylandHost> host, vst::IPtr<vst::Linux::IRunLoop> loop)
				: m_host(std::move(host)), m_loop(std::move(loop)), m_display(m_host->openWaylandConnection())
			{
			}
			~View() override
			{
				if (m_display == nullptr)
					return;
				m_loop->unregisterEventHandler(this);
				if (m_subsurface != nullptr)
					wl_subsurface_destroy(m_subsurface);
				if (m_surface != nullptr)
					wl_surface_destroy(m_surface);
				if (m_buffer != nullptr)
					wl_buffer_destroy(m_buffer);
				if (m_subcompositor != nullptr)
					wl_subcompositor_destroy(m_subcompositor);
				if (m_memory != nullptr)
					wl_shm_destroy(m_memory);
				if (m_compositor != nullptr)
					wl_compositor_destroy(m_compositor);
				if (m_registry != nullptr)
					wl_registry_destroy(m_registry);
				wl_display_roundtrip(m_display);
				m_host->closeWaylandConnection(m_display);
			}
			View(const View&) = delete;
			View& operator=(const View&) = delete;
			View(View&&) = delete;
			View& operator=(View&&) = delete;

			bool embed(vst::IWaylandFrame& frame, void* parent)
			{
				if (m_display == nullptr)
					return false;
				static const wl_registry_listener listener = {
					[](void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t /*version*/)
					{
						View& view = *static_cast<View*>(data);
						const std::string_view kind(interface);
						if (kind == wl_compositor_interface.name)
							view.m_compositor = static_cast<wl_compositor*>(
								wl_registry_bind(registry, name, &wl_compositor_interface, 1));
						else if (kind == wl_subcompositor_interface.name)
							view.m_subcompositor = static_cast<wl_subcompositor*>(
								wl_registry_bind(registry, name, &wl_subcompositor_interface, 1));
						else if (kind == wl_shm_interface.name)
							view.m_memory =
								static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
					},
					[](void* /*data*/, wl_registry* /*registry*/, uint32_t /*name*/) {}};
				m_registry = wl_display_get_registry(m_display);
				wl_registry_add_listener(m_registry, &listener, this);
				wl_display_roundtrip(m_display);
				vst::ViewRect area;
				wl_surface* const window = frame.getWaylandSurface(m_display);
				if (m_compositor == nullptr || m_subcompositor == nullptr || m_memory == nullptr || window != parent ||
					window == nullptr || frame.getParentSurface(area, m_display) == nullptr || area.right <= 0 ||
					frame.getParentToplevel(m_display) == nullptr)
					return false;
				m_surface = wl_compositor_create_surface(m_compositor);
				// It stays synchronized: what it draws shows with the frame's next commit.
				m_subsurface = wl_subcompositor_get_subsurface(m_subcompositor, m_surface, window);
				return m_loop->registerEventHandler(this, wl_display_get_fd(m_display)) == vst::kResultOk;
			}

			void resize(int width, int height) override
			{
				const int stride = width * 4;
				const int file = memfd_create("gnubase-test-view", MFD_CLOEXEC);
				const std::vector<uint32_t> grey(static_cast<size_t>(width) * static_cast<size_t>(height), 0xFF808080U);
				const size_t size = grey.size() * sizeof(uint32_t);
				if (write(file, grey.data(), size) != static_cast<ssize_t>(size))
				{
					close(file);
					return;
				}
				wl_shm_pool* const pool = wl_shm_create_pool(m_memory, file, stride * height);
				wl_buffer* const buffer =
					wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
				wl_shm_pool_destroy(pool);
				close(file);
				wl_surface_attach(m_surface, buffer, 0, 0);
				wl_surface_damage(m_surface, 0, 0, width, height);
				wl_surface_commit(m_surface);
				if (m_buffer != nullptr)
					wl_buffer_destroy(m_buffer);
				m_buffer = buffer;
				wl_display_flush(m_display);
			}

			void PLUGIN_API onFDIsSet(vst::Linux::FileDescriptor /*fd*/) override
			{
				if (wl_display_prepare_read(m_display) == 0)
					wl_display_read_events(m_display);
				wl_display_dispatch_pending(m_display);
			}

		private:
			vst::IPtr<vst::IWaylandHost> m_host;
			vst::IPtr<vst::Linux::IRunLoop> m_loop;
			wl_display* m_display;
			wl_registry* m_registry = nullptr;
			wl_compositor* m_compositor = nullptr;
			wl_subcompositor* m_subcompositor = nullptr;
			wl_shm* m_memory = nullptr;
			wl_surface* m_surface = nullptr;
			wl_subsurface* m_subsurface = nullptr;
			wl_buffer* m_buffer = nullptr;
		};
	}

	std::unique_ptr<WaylandView> WaylandView::open(
		vst::Vst::IHostApplication* host, vst::IPlugFrame* frame, void* parent, int width, int height)
	{
		vst::IWaylandHost* made = nullptr;
		vst::TUID id;
		vst::IWaylandHost::iid.toTUID(id);
		if (host == nullptr || host->createInstance(id, id, reinterpret_cast<void**>(&made)) != vst::kResultTrue)
			return nullptr;
		const auto connection = vst::IPtr<vst::IWaylandHost>::adopt(made);
		const auto window = vst::U::cast<vst::IWaylandFrame>(frame);
		const auto loop = vst::U::cast<vst::Linux::IRunLoop>(frame);
		if (window == nullptr || loop == nullptr)
			return nullptr;
		auto view = std::make_unique<View>(connection, loop);
		if (!view->embed(*window, parent))
			return nullptr;
		view->resize(width, height);
		return view;
	}
}
