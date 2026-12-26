// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/lv2/lv2ui.h"

#include "platform/log.h"
#include "pluginhost/lv2/lv2plugin.h"

#include <lv2/atom/atom.h>
#include <lv2/atom/util.h>
#include <lv2/data-access/data-access.h>
#include <lv2/parameters/parameters.h>

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <string_view>

namespace gnubase::pluginhost::lv2
{
	namespace
	{
		constexpr uint32_t g_period = 33; // ms between two idle calls: 30 times a second, as LV2 suggests
		constexpr uint32_t g_defaultWidth = 640;
		constexpr uint32_t g_defaultHeight = 400;

		// What a UI may require of its host, besides what it shares with its plugin.
		constexpr std::array<std::string_view, 9> g_uiFeatures{LV2_UI__parent, LV2_UI__resize, LV2_UI__portMap,
			LV2_UI__idleInterface, LV2_UI__touch, LV2_UI__fixedSize, LV2_UI__noUserResize, LV2_INSTANCE_ACCESS_URI,
			LV2_DATA_ACCESS_URI};

		// The features a UI names with a predicate: lv2:requiredFeature or lv2:optionalFeature.
		std::vector<std::string> featuresOf(const Bundle& bundle, const LilvUI* ui, const char* predicate)
		{
			std::vector<std::string> features;
			LilvNodes* nodes =
				lilv_world_find_nodes(bundle.world(), lilv_ui_get_uri(ui), bundle.uri(predicate).get(), nullptr);
			LILV_FOREACH(nodes, i, nodes)
			features.push_back(textOf(lilv_nodes_get(nodes, i)));
			lilv_nodes_free(nodes);
			return features;
		}
	}

	void Lv2Ui::connect(plugin::Host& host)
	{
		m_hostGui = plugin::extension<plugin::HostGui>(host);
		m_hostTimers = plugin::extension<plugin::HostTimers>(host);
		m_uis = {lilv_plugin_get_uis(m_plugin.lilvPlugin()), lilv_uis_free};
		const Bundle& bundle = m_plugin.bundle();
		const Node x11 = bundle.uri(LV2_UI__X11UI);
		LILV_FOREACH(uis, i, m_uis.get())
		{
			const LilvUI* ui = lilv_uis_get(m_uis.get(), i);
			lilv_world_load_resource(bundle.world(), lilv_ui_get_uri(ui));
			std::vector<std::string> features = featuresOf(bundle, ui, LV2_CORE__requiredFeature);
			const auto runs = [](const std::string& feature)
			{
				return std::find(g_uiFeatures.begin(), g_uiFeatures.end(), feature) != g_uiFeatures.end() ||
					Lv2Plugin::hasFeature(feature);
			};
			if (m_ui != nullptr || !lilv_ui_is_a(ui, x11.get()) || !std::all_of(features.begin(), features.end(), runs))
				continue;
			m_ui = ui;
			for (std::string& optional : featuresOf(bundle, ui, LV2_CORE__optionalFeature))
				features.push_back(std::move(optional));
			m_fixedSize = std::any_of(features.begin(), features.end(), [](const std::string& feature)
				{ return feature == LV2_UI__fixedSize || feature == LV2_UI__noUserResize; });
		}
	}

	bool Lv2Ui::guiIsApiSupported(plugin::WindowApi api, bool floating) const
	{
		return available() && api == plugin::WindowApi::X11 && !floating;
	}

	bool Lv2Ui::guiCreate(plugin::WindowApi api, bool floating)
	{
		if (m_created || !guiIsApiSupported(api, floating))
			return false;
		m_created = true;
		return true;
	}

	void Lv2Ui::guiDestroy()
	{
		close();
		m_created = false;
		m_scale = 1.0f;
		m_width = 0;
		m_height = 0;
	}

	void Lv2Ui::close()
	{
		if (m_timer != 0)
			m_hostTimers->unregisterTimer(m_timer);
		m_timer = 0;
		m_plugin.setEditorOpen(false);
		if (m_handle != nullptr)
			m_descriptor->cleanup(m_handle);
		m_handle = nullptr;
		m_widget = nullptr;
		m_idle = nullptr;
		m_resize = nullptr;
		m_descriptor = nullptr;
	}

	void Lv2Ui::closeEditor()
	{
		if (m_handle == nullptr)
			return;
		guiDestroy();
		if (m_hostGui != nullptr)
			m_hostGui->guiClosed(true);
	}

	bool Lv2Ui::guiSetScale(double scale)
	{
		// The scale is an option the UI reads when it is made.
		if (!m_created || m_handle != nullptr || !(scale > 0.0))
			return false;
		m_scale = static_cast<float>(scale);
		return true;
	}

	bool Lv2Ui::guiSize(uint32_t& width, uint32_t& height) const
	{
		if (!m_created)
			return false;
		width = m_width != 0 ? m_width : g_defaultWidth;
		height = m_height != 0 ? m_height : g_defaultHeight;
		return true;
	}

	bool Lv2Ui::guiCanResize() const
	{
		return m_resize != nullptr && !m_fixedSize;
	}

	bool Lv2Ui::guiAdjustSize(uint32_t& width, uint32_t& height) const
	{
		return guiCanResize() && width != 0 && height != 0;
	}

	bool Lv2Ui::guiSetSize(uint32_t width, uint32_t height)
	{
		if (!guiCanResize() || width == 0 || height == 0 ||
			m_resize->ui_resize(m_handle, static_cast<int>(width), static_cast<int>(height)) != 0)
			return false;
		m_width = width;
		m_height = height;
		return true;
	}

	bool Lv2Ui::guiSetParent(const plugin::WindowHandle& parent)
	{
		if (!m_created || parent.api != plugin::WindowApi::X11 || parent.handle == 0 || m_plugin.instance() == nullptr)
			return false;
		close();

		const std::string binary = pathOf(lilv_ui_get_binary_uri(m_ui));
		const std::string bundlePath = pathOf(lilv_ui_get_bundle_uri(m_ui));
		void* const library = openLibrary(binary);
		if (library == nullptr)
			return false;
		const auto descriptorAt = reinterpret_cast<LV2UI_DescriptorFunction>(dlsym(library, "lv2ui_descriptor"));
		const std::string uri = textOf(lilv_ui_get_uri(m_ui));
		for (uint32_t i = 0; descriptorAt != nullptr; ++i)
		{
			const LV2UI_Descriptor* const descriptor = descriptorAt(i);
			if (descriptor == nullptr || uri == descriptor->URI)
			{
				m_descriptor = descriptor;
				break;
			}
		}
		if (m_descriptor == nullptr)
		{
			logging::error("The LV2 UI {} is not in {}", uri, binary);
			return false;
		}

		Urids& urids = Urids::instance();
		const LV2_URID floatType = urids.map(LV2_ATOM__Float);
		m_sampleRate = static_cast<float>(m_plugin.sampleRate());
		m_updateRate = 1000.0f / static_cast<float>(g_period);
		m_options = {
			{LV2_OPTIONS_INSTANCE, 0, urids.map(LV2_PARAMETERS__sampleRate), sizeof(float), floatType, &m_sampleRate},
			{LV2_OPTIONS_INSTANCE, 0, urids.map(LV2_UI__updateRate), sizeof(float), floatType, &m_updateRate},
			{LV2_OPTIONS_INSTANCE, 0, urids.map(LV2_UI__scaleFactor), sizeof(float), floatType, &m_scale},
			{LV2_OPTIONS_INSTANCE, 0, 0, 0, 0, nullptr}};
		m_hostResize = {this, [](LV2UI_Feature_Handle self, int width, int height)
			{
				auto& ui = *static_cast<Lv2Ui*>(self);
				if (width <= 0 || height <= 0)
					return 1;
				ui.m_width = static_cast<uint32_t>(width);
				ui.m_height = static_cast<uint32_t>(height);
				return ui.m_hostGui != nullptr && ui.m_hostGui->guiRequestResize(ui.m_width, ui.m_height) ? 0 : 1;
			}};
		m_portMap = {this, [](LV2UI_Feature_Handle self, const char* symbol)
			{ return static_cast<Lv2Ui*>(self)->m_plugin.portIndex(symbol); }};
		m_touch = {this, [](LV2UI_Feature_Handle self, uint32_t port, bool grabbed)
			{ static_cast<Lv2Ui*>(self)->m_plugin.editorTouched(port, grabbed); }};
		m_dataAccess = {lilv_instance_get_descriptor(m_plugin.instance())->extension_data};

		// NOLINTNEXTLINE(performance-no-int-to-ptr): a native window handle, which LV2 passes as a pointer
		void* const window = reinterpret_cast<void*>(static_cast<uintptr_t>(parent.handle));
		const std::array<LV2_Feature, 10> own{
			{{LV2_UI__parent, window}, {LV2_UI__resize, &m_hostResize}, {LV2_UI__portMap, &m_portMap},
				{LV2_UI__touch, &m_touch}, {LV2_UI__idleInterface, nullptr}, {LV2_OPTIONS__options, m_options.data()},
				{LV2_URID__map, urids.mapFeature()}, {LV2_URID__unmap, urids.unmapFeature()},
				{LV2_INSTANCE_ACCESS_URI, lilv_instance_get_handle(m_plugin.instance())},
				{LV2_DATA_ACCESS_URI, &m_dataAccess}}};
		std::vector<const LV2_Feature*> features;
		features.reserve(own.size() + 1);
		for (const LV2_Feature& feature : own)
			features.push_back(&feature);
		features.push_back(nullptr);

		const auto write = [](LV2UI_Controller self, uint32_t port, uint32_t size, uint32_t protocol, const void* data)
		{ static_cast<Lv2Ui*>(self)->m_plugin.editorWrote(port, size, protocol, data); };
		m_handle = m_descriptor->instantiate(m_descriptor, textOf(lilv_plugin_get_uri(m_plugin.lilvPlugin())).c_str(),
			bundlePath.c_str(), write, this, &m_widget, features.data());
		if (m_handle == nullptr)
		{
			logging::error("The LV2 UI {} could not be made", uri);
			close();
			return false;
		}
		if (m_descriptor->extension_data != nullptr)
		{
			m_idle = static_cast<const LV2UI_Idle_Interface*>(m_descriptor->extension_data(LV2_UI__idleInterface));
			m_resize = static_cast<const LV2UI_Resize*>(m_descriptor->extension_data(LV2_UI__resize));
		}
		m_shown.assign(m_plugin.portCount(), std::numeric_limits<float>::quiet_NaN());
		m_plugin.setEditorOpen(true);
		if (m_hostTimers != nullptr)
			m_timer = m_hostTimers->registerTimer(g_period);
		return true;
	}

	void Lv2Ui::timerFired(uint32_t timerId) noexcept
	{
		if (m_handle == nullptr || timerId != m_timer)
			return;
		if (m_descriptor->port_event != nullptr)
		{
			for (uint32_t port = 0; port < m_shown.size(); ++port)
			{
				const std::optional<float> value = m_plugin.controlValue(port);
				if (!value.has_value() || *value == m_shown[port])
					continue;
				m_shown[port] = *value;
				m_descriptor->port_event(m_handle, port, sizeof(float), 0, &m_shown[port]);
			}
			const LV2_URID transfer = Urids::instance().map(LV2_ATOM__eventTransfer);
			uint32_t port = 0;
			while (const LV2_Atom* atom = m_plugin.nextForEditor(port))
				m_descriptor->port_event(m_handle, port, lv2_atom_total_size(atom), transfer, atom);
		}
		if (m_idle != nullptr && m_idle->idle(m_handle) != 0)
			closeEditor(); // the UI closed itself
	}
}
