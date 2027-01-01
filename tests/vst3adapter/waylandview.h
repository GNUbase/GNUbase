// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "adaptertest.h"
#include "pluginhost/vst3/vst3ns.h"

#include <pluginterfaces/gui/iplugview.h>
#include <pluginterfaces/gui/iwaylandframe.h>
#include <pluginterfaces/vst/ivsthostapplication.h>

#include <memory>

namespace gnubase::tests::vst3adapter
{
	// What the adapter test's editor shows on Wayland, over the host's connection as the plugins' toolkits do: a grey
	// subsurface in the host's frame.
	class WaylandView
	{
	public:
		virtual ~WaylandView() = default;
		virtual void resize(int width, int height) = 0;

		// Null if the host lacks something: the connection, the frame or its objects for the view's own windows.
		static std::unique_ptr<WaylandView> open(const vst::IPtr<vst::IWaylandHost>& host, vst::IPlugFrame* frame,
			void* parent, int width, int height, ViewOnWayland behavior);

		// The host's side of the connection, as plugins can get it: made by the host application, from the frame, or
		// from the host application and connected from now on until it is released. Null if the host has none.
		static vst::IPtr<vst::IWaylandHost> hostOf(vst::Vst::IHostApplication* host);
		static vst::IPtr<vst::IWaylandHost> hostOf(vst::IPlugFrame* frame);
		static vst::IPtr<vst::IWaylandHost> connect(vst::Vst::IHostApplication* host);
	};
}
