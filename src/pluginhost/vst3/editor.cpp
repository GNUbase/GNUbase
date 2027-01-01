// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/vst3/editor.h"

#include "pluginhost/vst3/hostobjects.h"
#include "pluginterfaces/gui/iplugviewcontentscalesupport.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <utility>

namespace gnubase::pluginhost::vst3
{
	namespace
	{
#ifdef __linux__
		constexpr bool g_needsRunLoop = true;
#else
		constexpr bool g_needsRunLoop = false; // the OS has a run loop that editors use themselves
#endif

		// VST3's name for windows of this kind; null for Wayland where there is none.
		vst::FIDString platformType(plugin::WindowApi api)
		{
			switch (api)
			{
			case plugin::WindowApi::Win32:
				return vst::kPlatformTypeHWND;
			case plugin::WindowApi::Cocoa:
				return vst::kPlatformTypeNSView;
			case plugin::WindowApi::X11:
				return vst::kPlatformTypeX11EmbedWindowID;
			case plugin::WindowApi::Wayland:
#ifdef __linux__
				return vst::kPlatformTypeWaylandSurfaceID;
#else
				break;
#endif
			}
			return nullptr;
		}

		vst::ViewRect rectOf(uint32_t width, uint32_t height)
		{
			constexpr uint32_t max = std::numeric_limits<vst::int32>::max();
			return {
				0, 0, static_cast<vst::int32>(std::min(width, max)), static_cast<vst::int32>(std::min(height, max))};
		}

		// The size of a plugin's rectangle; false if it is empty.
		bool sizeOf(const vst::ViewRect& rect, uint32_t& width, uint32_t& height)
		{
			if (rect.right <= rect.left || rect.bottom <= rect.top)
				return false;
			// Unsigned, as the difference of two 32-bit positions can be larger than a signed one.
			width = static_cast<uint32_t>(rect.right) - static_cast<uint32_t>(rect.left);
			height = static_cast<uint32_t>(rect.bottom) - static_cast<uint32_t>(rect.top);
			return true;
		}
	}

	// ---- RunLoop ----

	void RunLoop::setHost(plugin::HostTimers* timers, plugin::HostFileDescriptors* fileDescriptors)
	{
		m_hostTimers = timers;
		m_hostFileDescriptors = fileDescriptors;
	}

	void RunLoop::clear()
	{
		// Moved out first: releasing a handler may call back.
		const std::vector<Timer> timers = std::exchange(m_timers, {});
		const std::vector<Watch> watches = std::exchange(m_watches, {});
		for (const Timer& timer : timers)
			m_hostTimers->unregisterTimer(timer.id);
		for (const Watch& watch : watches)
			m_hostFileDescriptors->unregisterFileDescriptor(watch.fd);
	}

	vst::tresult PLUGIN_API RunLoop::registerEventHandler(
		vst::Linux::IEventHandler* handler, vst::Linux::FileDescriptor fd)
	{
		if (handler == nullptr || fd < 0)
			return vst::kInvalidArgument;
		// The host watches a descriptor once, so it has one handler.
		const bool watched =
			std::any_of(m_watches.begin(), m_watches.end(), [fd](const Watch& watch) { return watch.fd == fd; });
		if (!available() || !isMainThread() || watched ||
			!m_hostFileDescriptors->registerFileDescriptor(fd, plugin::FileDescriptorRead))
			return vst::kResultFalse;
		m_watches.push_back(Watch{handler, fd});
		return vst::kResultOk;
	}

	vst::tresult PLUGIN_API RunLoop::unregisterEventHandler(vst::Linux::IEventHandler* handler)
	{
		if (!isMainThread())
			return vst::kResultFalse;
		// A handler can watch several descriptors: all of them go.
		std::vector<Watch> gone;
		for (size_t i = 0; i < m_watches.size();)
		{
			if (m_watches[i].handler.get() == handler)
			{
				gone.push_back(m_watches[i]);
				m_watches.erase(m_watches.begin() + static_cast<std::ptrdiff_t>(i));
			}
			else
			{
				++i;
			}
		}
		for (const Watch& watch : gone)
			m_hostFileDescriptors->unregisterFileDescriptor(watch.fd);
		return gone.empty() ? vst::kResultFalse : vst::kResultOk;
	}

	vst::tresult PLUGIN_API RunLoop::registerTimer(
		vst::Linux::ITimerHandler* handler, vst::Linux::TimerInterval milliseconds)
	{
		if (handler == nullptr || milliseconds == 0)
			return vst::kInvalidArgument;
		if (!available() || !isMainThread())
			return vst::kResultFalse;
		constexpr vst::Linux::TimerInterval max = std::numeric_limits<uint32_t>::max();
		const uint32_t id = m_hostTimers->registerTimer(static_cast<uint32_t>(std::min(milliseconds, max)));
		if (id == 0)
			return vst::kResultFalse;
		m_timers.push_back(Timer{handler, id});
		return vst::kResultOk;
	}

	vst::tresult PLUGIN_API RunLoop::unregisterTimer(vst::Linux::ITimerHandler* handler)
	{
		if (!isMainThread())
			return vst::kResultFalse;
		const auto found = std::find_if(
			m_timers.begin(), m_timers.end(), [handler](const Timer& timer) { return timer.handler.get() == handler; });
		if (found == m_timers.end())
			return vst::kResultFalse;
		const uint32_t id = found->id;
		m_timers.erase(found);
		m_hostTimers->unregisterTimer(id);
		return vst::kResultOk;
	}

	void RunLoop::timerFired(uint32_t timerId) noexcept
	{
		const auto found = std::find_if(
			m_timers.begin(), m_timers.end(), [timerId](const Timer& timer) { return timer.id == timerId; });
		if (found == m_timers.end())
			return;
		// The handler may unregister itself in the call.
		const vst::IPtr<vst::Linux::ITimerHandler> handler = found->handler;
		handler->onTimer();
	}

	void RunLoop::fileDescriptorReady(int fd, uint32_t /*flags*/) noexcept
	{
		const auto found =
			std::find_if(m_watches.begin(), m_watches.end(), [fd](const Watch& watch) { return watch.fd == fd; });
		if (found == m_watches.end())
			return;
		const vst::IPtr<vst::Linux::IEventHandler> handler = found->handler;
		handler->onFDIsSet(fd);
	}

	// ---- Editor ----

	void Editor::connect(vst::Vst::IEditController* controller, plugin::Host& host)
	{
		m_controller = controller;
		m_hostGui = plugin::extension<plugin::HostGui>(host);
		if constexpr (g_needsRunLoop)
			m_runLoop.setHost(
				plugin::extension<plugin::HostTimers>(host), plugin::extension<plugin::HostFileDescriptors>(host));
	}

	void Editor::disconnect()
	{
		guiDestroy();
		m_controller = nullptr;
	}

	vst::tresult PLUGIN_API Editor::queryInterface(const vst::TUID interfaceId, void** obj)
	{
		if (obj != nullptr && m_runLoop.available() &&
			vst::FUnknownPrivate::iidEqual(interfaceId, vst::Linux::IRunLoop::iid))
			return m_runLoop.queryInterface(interfaceId, obj);
#ifdef __linux__
		if (obj != nullptr && m_api == plugin::WindowApi::Wayland)
		{
			if (vst::FUnknownPrivate::iidEqual(interfaceId, vst::IWaylandFrame::iid))
				return m_waylandFrame.queryInterface(interfaceId, obj);
			if (vst::FUnknownPrivate::iidEqual(interfaceId, vst::IWaylandHost::iid))
				return frameWaylandHost().queryInterface(interfaceId, obj);
		}
#endif
		return Base::queryInterface(interfaceId, obj);
	}

	vst::tresult PLUGIN_API Editor::resizeView(vst::IPlugView* view, vst::ViewRect* newSize)
	{
		uint32_t width = 0;
		uint32_t height = 0;
		if (view == nullptr || newSize == nullptr || !sizeOf(*newSize, width, height))
			return vst::kInvalidArgument;
		// A view that asks again while it takes the size it asked for would never come to an end.
		if (std::this_thread::get_id() != m_mainThread || !m_created || view != m_view.get() || m_resizing)
			return vst::kResultFalse;
		// Not the view's own size: many views resize their content before they ask, and report the new size already.
		if (width == m_hostWidth && height == m_hostHeight)
			return vst::kResultOk;
		m_resizing = true;
		m_sized = false;
		vst::tresult result = vst::kResultFalse;
		if (m_hostGui != nullptr && m_hostGui->guiRequestResize(width, height))
		{
			// VST3 wants the view told in the same call. A host in another process learns the size later, so this
			// happens here unless the host already did it.
			result = vst::kResultOk;
			if (!m_sized)
			{
				hostKnows(width, height);
				if (!guiSetSize(width, height))
					result = vst::kResultFalse;
			}
		}
		m_resizing = false;
		return result;
	}

	void Editor::hostKnows(uint32_t width, uint32_t height) const
	{
		m_hostWidth = width;
		m_hostHeight = height;
	}

	bool Editor::guiIsApiSupported(plugin::WindowApi api, bool floating) const
	{
		const vst::FIDString type = platformType(api);
		if (floating || type == nullptr || m_controller == nullptr)
			return false;
		if (m_view == nullptr)
			m_view = vst::IPtr<vst::IPlugView>::adopt(m_controller->createView(vst::Vst::ViewType::kEditor));
		if (m_view != nullptr && m_view->isPlatformTypeSupported(type) == vst::kResultTrue)
			return true;
		if (!m_created)
			m_view = nullptr;
		return false;
	}

	bool Editor::guiCreate(plugin::WindowApi api, bool floating)
	{
		if (m_created || !guiIsApiSupported(api, floating))
			return false;
		m_api = api;
		m_created = true;
		m_view->setFrame(this);
		return true;
	}

	void Editor::guiDestroy()
	{
		// The frame goes last: on Linux the view needs its run loop to unregister from it.
		detach();
		if (m_created)
			m_view->setFrame(nullptr);
		m_created = false;
		m_view = nullptr;
		hostKnows(0, 0);
		m_runLoop.clear();
	}

	void Editor::detach()
	{
		m_handler.dropMenu();
		if (m_attached)
			m_view->removed();
		m_attached = false;
	}

	bool Editor::guiSetScale(double scale)
	{
		// macOS and Wayland's compositors scale views themselves: their sizes are in points.
		if (!m_created || m_api == plugin::WindowApi::Cocoa || m_api == plugin::WindowApi::Wayland || !(scale > 0.0))
			return false;
		const auto support = vst::U::cast<vst::IPlugViewContentScaleSupport>(m_view);
		return support != nullptr && support->setContentScaleFactor(static_cast<float>(scale)) == vst::kResultTrue;
	}

	bool Editor::guiSize(uint32_t& width, uint32_t& height) const
	{
		vst::ViewRect rect;
		if (!m_created || m_view->getSize(&rect) != vst::kResultTrue || !sizeOf(rect, width, height))
			return false;
		hostKnows(width, height);
		return true;
	}

	bool Editor::guiCanResize() const
	{
		return m_created && m_view->canResize() == vst::kResultTrue;
	}

	bool Editor::guiAdjustSize(uint32_t& width, uint32_t& height) const
	{
		if (!guiCanResize())
			return false;
		vst::ViewRect rect = rectOf(width, height);
		return m_view->checkSizeConstraint(&rect) == vst::kResultTrue && sizeOf(rect, width, height);
	}

	bool Editor::guiSetSize(uint32_t width, uint32_t height)
	{
		if (!m_created || width == 0 || height == 0)
			return false;
		m_sized = true;
		// Known before the call, in which the view may ask for this size, or for another one that then stays.
		const uint32_t oldWidth = m_hostWidth;
		const uint32_t oldHeight = m_hostHeight;
		hostKnows(width, height);
		vst::ViewRect rect = rectOf(width, height);
		if (m_view->onSize(&rect) == vst::kResultTrue)
			return true;
		if (m_hostWidth == width && m_hostHeight == height)
			hostKnows(oldWidth, oldHeight);
		return false;
	}

	bool Editor::guiSetParent(const plugin::WindowHandle& parent)
	{
		if (!m_created || parent.api != m_api || parent.handle == 0)
			return false;
		detach();
		// NOLINTNEXTLINE(performance-no-int-to-ptr): a native window handle, which VST3 passes as a pointer
		void* window = reinterpret_cast<void*>(static_cast<uintptr_t>(parent.handle));
#ifdef __linux__
		if (m_api == plugin::WindowApi::Wayland)
		{
			m_waylandFrame.setWindow(parent.handle);
			m_attached = attachOnWayland(window);
			return m_attached;
		}
#endif
		m_attached = m_view->attached(window, platformType(m_api)) == vst::kResultTrue;
		return m_attached;
	}

#ifdef __linux__
	// iwaylandframe.h says that a view gets its window's wl_surface. The SDK's own toolkit wants none: it asks its
	// frame for the connection and the surface, shows nothing in a window that it is given, and still answers that all
	// went well. So a view that asked for nothing is attached once more without a window.
	bool Editor::attachOnWayland(void* window)
	{
		const uint64_t before = waylandQuestions();
		if (!m_takesNoWindow)
		{
			if (m_view->attached(window, vst::kPlatformTypeWaylandSurfaceID) != vst::kResultTrue)
				return false;
			// A plugin that connected earlier, through its host application, needs nothing but the window.
			if (waylandQuestions() != before || m_application.waylandConnected())
				return true;
		}
		// Not removed() before: the toolkit counts the editors that it shows, didn't count this one, and would never
		// give its controls their values after a count below zero.
		const bool taken = m_view->attached(nullptr, vst::kPlatformTypeWaylandSurfaceID) == vst::kResultTrue;
		if (taken && waylandQuestions() != before)
		{
			m_takesNoWindow = true;
			return true;
		}
		if (taken || !m_takesNoWindow)
			m_view->removed();
		return false;
	}
#endif
}
