// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "pluginhost/vst3/vst3ns.h"

#include "pluginterfaces/base/funknownimpl.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/gui/iwaylandframe.h"

#include <cstdint>

// What VST3 editors on Wayland ask of their host: a connection to it, in which the window they go into exists, and that
// window. Both are the host process's own (pluginhost/waylandframes.h). Main thread only.
namespace gnubase::pluginhost::vst3
{
	class WaylandHost final : public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::IWaylandHost>>
	{
	public:
		wl_display* PLUGIN_API openWaylandConnection() override;
		vst::tresult PLUGIN_API closeWaylandConnection(wl_display* display) override;

		// Whether a connection that was opened here is still open.
		bool connected() const { return m_open > 0; }

	private:
		int m_open = 0;
	};

	// The one that frames give. It lives as long as the process, since the SDK's toolkit keeps the first one that a
	// view of a module got for all of the module's views, also after that frame is gone.
	WaylandHost& frameWaylandHost();

	// How often plugins asked for a connection or for the objects of their frame so far.
	uint64_t waylandQuestions();

	class WaylandFrame final : public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::IWaylandFrame>>
	{
	public:
		// The handle of the frame that the view is in; 0 for none.
		void setWindow(uint64_t window) { m_window = window; }

		wl_surface* PLUGIN_API getWaylandSurface(wl_display* display) override;
		xdg_surface* PLUGIN_API getParentSurface(vst::ViewRect& parentSize, wl_display* display) override;
		xdg_toplevel* PLUGIN_API getParentToplevel(wl_display* display) override;

	private:
		uint64_t m_window = 0;
	};
}
