// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "pluginhost/vst3/vst3ns.h"

#include "pluginterfaces/base/funknownimpl.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#ifdef __linux__
#include "pluginhost/vst3/wayland.h"
#endif

#include <cstdint>
#include <thread>
#include <vector>

namespace gnubase::pluginhost::vst3
{
	class ComponentHandler;
	class HostApplication;

	// The run loop a VST3 editor needs on Linux, where the OS has none that every toolkit shares: its timers and file
	// descriptor watches become the host's (HostTimers, HostFileDescriptors), which call back here. Everything is on
	// the main thread; a registration from another one is refused.
	class RunLoop final : public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::Linux::IRunLoop>>,
						  public plugin::Timers,
						  public plugin::FileDescriptors
	{
	public:
		// [main]
		void setHost(plugin::HostTimers* timers, plugin::HostFileDescriptors* fileDescriptors);
		bool available() const { return m_hostTimers != nullptr && m_hostFileDescriptors != nullptr; }
		// [main] Drops what is still registered, e.g. when the editor closes.
		void clear();

		vst::tresult PLUGIN_API registerEventHandler(
			vst::Linux::IEventHandler* handler, vst::Linux::FileDescriptor fd) override;
		vst::tresult PLUGIN_API unregisterEventHandler(vst::Linux::IEventHandler* handler) override;
		vst::tresult PLUGIN_API registerTimer(
			vst::Linux::ITimerHandler* handler, vst::Linux::TimerInterval milliseconds) override;
		vst::tresult PLUGIN_API unregisterTimer(vst::Linux::ITimerHandler* handler) override;

		// Timers, FileDescriptors
		void timerFired(uint32_t timerId) noexcept override;
		void fileDescriptorReady(int fd, uint32_t flags) noexcept override;

	private:
		struct Timer
		{
			vst::IPtr<vst::Linux::ITimerHandler> handler;
			uint32_t id = 0; // the host's
		};
		struct Watch
		{
			vst::IPtr<vst::Linux::IEventHandler> handler;
			int fd = -1;
		};

		bool isMainThread() const noexcept { return std::this_thread::get_id() == m_mainThread; }

		plugin::HostTimers* m_hostTimers = nullptr;
		plugin::HostFileDescriptors* m_hostFileDescriptors = nullptr;
		std::vector<Timer> m_timers;
		std::vector<Watch> m_watches;
		const std::thread::id m_mainThread = std::this_thread::get_id();
	};

	// The controller's editor (IPlugView) as the Gui extension, and the frame it asks for another size. VST3 editors
	// are embedded: they show once they are attached to a window of the host process (guiSetParent), and that window
	// shows, hides and titles them.
	class Editor final : public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::IPlugFrame>>, public plugin::Gui
	{
	public:
		// The controller's handler, which holds the targets of the host's menu that the view opened, and the plugin's
		// host application.
		Editor(ComponentHandler& handler, [[maybe_unused]] const HostApplication& application)
			: m_handler(handler)
#ifdef __linux__
			  ,
			  m_application(application)
#endif
		{
		}

		// [main] The plugin's controller and host, from Vst3Plugin::init.
		void connect(vst::Vst::IEditController* controller, plugin::Host& host);
		// [main] Closes the editor and forgets the controller, before it terminates.
		void disconnect();
		RunLoop& runLoop() { return m_runLoop; }

		// IPlugFrame, with the run loop and Wayland's frame and host on Linux
		vst::tresult PLUGIN_API queryInterface(const vst::TUID interfaceId, void** obj) override;
		vst::tresult PLUGIN_API resizeView(vst::IPlugView* view, vst::ViewRect* newSize) override;

		// Gui
		bool guiIsApiSupported(plugin::WindowApi api, bool floating) const override;
		bool guiCreate(plugin::WindowApi api, bool floating) override;
		void guiDestroy() override;
		bool guiSetScale(double scale) override;
		bool guiSize(uint32_t& width, uint32_t& height) const override;
		bool guiCanResize() const override;
		bool guiAdjustSize(uint32_t& width, uint32_t& height) const override;
		bool guiSetSize(uint32_t width, uint32_t height) override;
		bool guiSetParent(const plugin::WindowHandle& parent) override;
		// Only floating editors have an owner.
		bool guiSetTransient(const plugin::WindowHandle& /*owner*/) override { return false; }
		// Its parent window shows and hides it. Without one there is nothing to show.
		bool guiShow() override { return m_attached; }
		bool guiHide() override { return m_attached; }

	private:
		// Takes the view out of its window. An open menu's targets go first: they may use the view.
		void detach();
		void hostKnows(uint32_t width, uint32_t height) const;

		ComponentHandler& m_handler;
		vst::IPtr<vst::Vst::IEditController> m_controller;
		plugin::HostGui* m_hostGui = nullptr;
		// Made by the first question about it (guiIsApiSupported) and kept for guiCreate, as views can be expensive.
		mutable vst::IPtr<vst::IPlugView> m_view;
		plugin::WindowApi m_api = plugin::WindowApi::Win32;
		bool m_created = false;
		bool m_attached = false;
		bool m_resizing = false; // inside resizeView
		bool m_sized = false;    // the host set a size since resizeView asked it
		// The size the host last read, set or accepted; 0 before the first one.
		mutable uint32_t m_hostWidth = 0;
		mutable uint32_t m_hostHeight = 0;
		RunLoop m_runLoop;
#ifdef __linux__
		bool attachOnWayland(void* window);

		const HostApplication& m_application;
		WaylandFrame m_waylandFrame;
		bool m_takesNoWindow = false; // the plugin's views on Wayland want none (attachOnWayland)
#endif
		const std::thread::id m_mainThread = std::this_thread::get_id();
	};
}
