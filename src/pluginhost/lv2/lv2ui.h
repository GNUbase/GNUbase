// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/extensions.h"

#include <lilv/lilv.h>
#include <lv2/data-access/data-access.h>
#include <lv2/instance-access/instance-access.h>
#include <lv2/options/options.h>
#include <lv2/ui/ui.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gnubase::pluginhost::lv2
{
	class Lv2Plugin;

	// An LV2 plugin's X11 editor (ui:X11UI) as the Gui extension. LV2 makes a UI inside its parent window, so the
	// editor exists from guiSetParent on. It runs in the host process, next to the plugin, and so gets the features
	// that let it reach the instance directly. A host timer runs its idle callback and tells it what the plugin's
	// control ports and atom outputs have become.
	class Lv2Ui final : public plugin::Gui
	{
	public:
		explicit Lv2Ui(Lv2Plugin& plugin) : m_plugin(plugin) {}
		~Lv2Ui() { guiDestroy(); }
		Lv2Ui(const Lv2Ui&) = delete;
		Lv2Ui& operator=(const Lv2Ui&) = delete;
		Lv2Ui(Lv2Ui&&) = delete;
		Lv2Ui& operator=(Lv2Ui&&) = delete;

		// [main] Whether the plugin has an editor that can be shown.
		void connect(plugin::Host& host);
		bool available() const { return m_ui != nullptr; }
		void timerFired(uint32_t timerId) noexcept;
		// [main] Closes an open editor and tells the host: the plugin gets another instance, which the editor may hold,
		// or the user closed the editor.
		void closeEditor();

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
		bool guiSetTransient(const plugin::WindowHandle& /*owner*/) override { return false; }
		// Its parent window shows and hides it.
		bool guiShow() override { return m_handle != nullptr; }
		bool guiHide() override { return m_handle != nullptr; }

	private:
		void close();

		Lv2Plugin& m_plugin;
		plugin::HostGui* m_hostGui = nullptr;
		plugin::HostTimers* m_hostTimers = nullptr;
		std::unique_ptr<LilvUIs, void (*)(LilvUIs*)> m_uis{nullptr, nullptr};
		const LilvUI* m_ui = nullptr; // of m_uis
		bool m_fixedSize = false;

		bool m_created = false;
		float m_scale = 1.0f;
		uint32_t m_width = 0; // 0 until the editor says its size
		uint32_t m_height = 0;
		const LV2UI_Descriptor* m_descriptor = nullptr;
		LV2UI_Handle m_handle = nullptr;
		LV2UI_Widget m_widget = nullptr;
		const LV2UI_Idle_Interface* m_idle = nullptr;
		const LV2UI_Resize* m_resize = nullptr;
		uint32_t m_timer = 0;
		std::vector<float> m_shown; // what the editor knows of the control ports; NaN: nothing yet

		// The host's features, which the editor may use until it is gone.
		LV2UI_Resize m_hostResize{};
		LV2UI_Port_Map m_portMap{};
		LV2UI_Touch m_touch{};
		LV2_Extension_Data_Feature m_dataAccess{};
		float m_sampleRate = 0.0f;
		float m_updateRate = 0.0f;
		std::vector<LV2_Options_Option> m_options;
	};
}
