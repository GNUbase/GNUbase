// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/vst3/wayland.h"

#include "pluginhost/waylandframes.h"

DEF_CLASS_IID(vst::IWaylandFrame)
DEF_CLASS_IID(vst::IWaylandHost)

namespace gnubase::pluginhost::vst3
{
	wl_display* PLUGIN_API WaylandHost::openWaylandConnection()
	{
		return wayland::openConnection();
	}

	vst::tresult PLUGIN_API WaylandHost::closeWaylandConnection(wl_display* display)
	{
		return wayland::closeConnection(display) ? vst::kResultTrue : vst::kInvalidArgument;
	}

	wl_surface* PLUGIN_API WaylandFrame::getWaylandSurface(wl_display* /*display*/)
	{
		return wayland::objectsOf(m_window).value_or(wayland::FrameObjects()).surface;
	}

	xdg_surface* PLUGIN_API WaylandFrame::getParentSurface(vst::ViewRect& parentSize, wl_display* /*display*/)
	{
		const wayland::FrameObjects frame = wayland::objectsOf(m_window).value_or(wayland::FrameObjects());
		// The view covers the frame, whose title bar is the compositor's.
		parentSize = {0, 0, static_cast<vst::int32>(frame.width), static_cast<vst::int32>(frame.height)};
		return frame.shellSurface;
	}

	xdg_toplevel* PLUGIN_API WaylandFrame::getParentToplevel(wl_display* /*display*/)
	{
		return wayland::objectsOf(m_window).value_or(wayland::FrameObjects()).toplevel;
	}
}
