// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/extensions.h"

#include <AudioToolbox/AudioToolbox.h>

#include <atomic>
#include <cstdint>
#include <memory>

namespace gnubase::pluginhost::au
{
	// A unit's Cocoa view (kAudioUnitProperty_CocoaUI) as the Gui extension. The view sizes itself: it can be resized
	// if its autoresizing mask says so, and what it changes itself is asked of the host's window.
	class AuEditor final : public plugin::Gui
	{
	public:
		AuEditor();
		~AuEditor();
		AuEditor(const AuEditor&) = delete;
		AuEditor& operator=(const AuEditor&) = delete;
		AuEditor(AuEditor&&) = delete;
		AuEditor& operator=(AuEditor&&) = delete;

		// [main] Before the other calls.
		void connect(AudioUnit unit, plugin::Host& host);
		bool available() const { return m_available; }
		// [any]
		bool open() const { return m_open.load(std::memory_order_acquire); }

		// Gui
		bool guiIsApiSupported(plugin::WindowApi api, bool floating) const override;
		bool guiCreate(plugin::WindowApi api, bool floating) override;
		void guiDestroy() override;
		bool guiSetScale(double /*scale*/) override { return false; } // sizes are in points
		bool guiSize(uint32_t& width, uint32_t& height) const override;
		bool guiCanResize() const override;
		bool guiAdjustSize(uint32_t& width, uint32_t& height) const override;
		bool guiSetSize(uint32_t width, uint32_t height) override;
		bool guiSetParent(const plugin::WindowHandle& parent) override;
		bool guiSetTransient(const plugin::WindowHandle& /*owner*/) override { return false; }
		bool guiShow() override;
		bool guiHide() override;

	private:
		void viewResized();

		struct Cocoa; // the Objective-C objects

		AudioUnit m_unit = nullptr;
		plugin::HostGui* m_hostGui = nullptr;
		bool m_available = false;
		std::atomic<bool> m_open{false};
		bool m_setting = false; // the host sets the size, not the view
		std::unique_ptr<Cocoa> m_cocoa;
	};
}
