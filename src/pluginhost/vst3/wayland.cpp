// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/vst3/wayland.h"

#include "pluginhost/waylandframes.h"

DEF_CLASS_IID(vst::IWaylandFrame)
DEF_CLASS_IID(vst::IWaylandHost)

namespace gnubase::pluginhost::vst3
{
	namespace
	{
		uint64_t g_questions = 0;

		wayland::FrameObjects askedObjects(uint64_t window)
		{
			++g_questions;
			return wayland::objectsOf(window).value_or(wayland::FrameObjects());
		}
	}

	WaylandHost& frameWaylandHost()
	{
		static WaylandHost host;
		return host;
	}

	uint64_t waylandQuestions()
	{
		return g_questions;
	}

	wl_display* PLUGIN_API WaylandHost::openWaylandConnection()
	{
		++g_questions;
		wl_display* const display = wayland::openConnection();
		if (display != nullptr)
			++m_open;
		return display;
	}

	vst::tresult PLUGIN_API WaylandHost::closeWaylandConnection(wl_display* display)
	{
		if (!wayland::closeConnection(display))
			return vst::kInvalidArgument;
		if (m_open > 0)
			--m_open;
		return vst::kResultTrue;
	}

	wl_surface* PLUGIN_API WaylandFrame::getWaylandSurface(wl_display* /*display*/)
	{
		return askedObjects(m_window).surface;
	}

	xdg_surface* PLUGIN_API WaylandFrame::getParentSurface(vst::ViewRect& parentSize, wl_display* /*display*/)
	{
		const wayland::FrameObjects frame = askedObjects(m_window);
		// The view covers the frame, whose title bar is the compositor's.
		parentSize = {0, 0, static_cast<vst::int32>(frame.width), static_cast<vst::int32>(frame.height)};
		return frame.shellSurface;
	}

	xdg_toplevel* PLUGIN_API WaylandFrame::getParentToplevel(wl_display* /*display*/)
	{
		return askedObjects(m_window).toplevel;
	}
}
