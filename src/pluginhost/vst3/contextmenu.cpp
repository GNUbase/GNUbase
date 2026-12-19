// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/vst3/hostobjects.h"

#include "public.sdk/source/vst/utility/stringconvert.h"

#include <algorithm>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace gnubase::pluginhost::vst3
{
	namespace
	{
		bool onMainThread(std::thread::id mainThread) noexcept
		{
			return std::this_thread::get_id() == mainThread;
		}

		bool sameItem(const vst::Vst::IContextMenuItem& a, const vst::Vst::IContextMenuItem& b) noexcept
		{
			if (a.tag != b.tag || a.flags != b.flags)
				return false;
			for (size_t i = 0; i < 128; ++i)
			{
				if (a.name[i] != b.name[i])
					return false;
			}
			return true;
		}

		// A menu label as a String128: UTF-16 when it fits, otherwise as much ASCII as fits, always terminated.
		void copyLabel(vst::Vst::String128 out, const std::string& text) noexcept
		{
			for (size_t i = 0; i < 128; ++i)
				out[i] = 0;
			bool converted = false;
			try
			{
				converted = vst::Vst::StringConvert::convert(text, out);
			}
			catch (const std::exception&)
			{
				converted = false;
			}
			if (converted)
				return;
			for (size_t i = 0; i < 127 && i < text.size(); ++i)
				out[i] = static_cast<vst::Vst::TChar>(static_cast<unsigned char>(text[i]));
			out[std::min<size_t>(text.size(), 127)] = 0;
		}

		// The target of GNUbase's own entries: runs the host's action for the parameter.
		class HostTarget final : public vst::U::Implements<vst::U::Directly<vst::Vst::IContextMenuTarget>>
		{
		public:
			HostTarget(plugin::HostContextMenu& host, uint32_t param, std::thread::id mainThread)
				: m_host(host), m_param(param), m_mainThread(mainThread)
			{
			}

			vst::tresult PLUGIN_API executeMenuItem(vst::int32 tag) override
			{
				if (!onMainThread(m_mainThread))
					return vst::kResultFalse;
				return m_host.performHostContextMenuAction(m_param, static_cast<uint32_t>(tag)) ? vst::kResultOk
																								: vst::kResultFalse;
			}

		private:
			plugin::HostContextMenu& m_host;
			uint32_t m_param;
			std::thread::id m_mainThread;
		};

		class ContextMenu final : public vst::U::Implements<vst::U::Directly<vst::Vst::IContextMenu>>
		{
		public:
			ContextMenu(plugin::HostContextMenu& host, uint32_t param, std::thread::id mainThread)
				: m_host(host), m_param(param), m_mainThread(mainThread)
			{
				auto target = std::make_unique<HostTarget>(host, param, mainThread);
				m_hostTarget = vst::IPtr<vst::Vst::IContextMenuTarget>::adopt(target.release());
			}

			void addHostItems(const std::vector<plugin::MenuItem>& items)
			{
				for (const plugin::MenuItem& item : items)
				{
					Entry entry;
					switch (item.kind)
					{
					case plugin::MenuItem::Kind::Entry:
						copyLabel(entry.item.name, item.label);
						entry.item.tag = static_cast<vst::int32>(item.action);
						entry.item.flags = (item.enabled ? 0 : vst::Vst::IContextMenuItem::kIsDisabled) |
							(item.checked ? vst::Vst::IContextMenuItem::kIsChecked : 0);
						entry.target = m_hostTarget;
						break;
					case plugin::MenuItem::Kind::Separator:
						entry.item.flags = vst::Vst::IContextMenuItem::kIsSeparator;
						break;
					case plugin::MenuItem::Kind::BeginSubmenu:
						copyLabel(entry.item.name, item.label);
						entry.item.flags = vst::Vst::IContextMenuItem::kIsGroupStart;
						break;
					case plugin::MenuItem::Kind::EndSubmenu:
						entry.item.flags = vst::Vst::IContextMenuItem::kIsGroupEnd;
						break;
					}
					m_items.push_back(std::move(entry));
				}
			}

			vst::int32 PLUGIN_API getItemCount() override { return static_cast<vst::int32>(m_items.size()); }

			vst::tresult PLUGIN_API getItem(
				vst::int32 index, vst::Vst::IContextMenuItem& item, vst::Vst::IContextMenuTarget** target) override
			{
				if (target != nullptr)
					*target = nullptr;
				if (index < 0 || static_cast<size_t>(index) >= m_items.size())
					return vst::kInvalidArgument;
				const Entry& entry = m_items[static_cast<size_t>(index)];
				item = entry.item;
				if (target != nullptr && entry.target != nullptr)
				{
					*target = entry.target.get();
					(*target)->addRef();
				}
				return vst::kResultOk;
			}

			vst::tresult PLUGIN_API addItem(
				const vst::Vst::IContextMenuItem& item, vst::Vst::IContextMenuTarget* target) override
			{
				if (!onMainThread(m_mainThread))
					return vst::kResultFalse;
				try
				{
					Entry entry;
					entry.item = item;
					entry.plugin = true;
					if (target != nullptr)
						entry.target = vst::IPtr<vst::Vst::IContextMenuTarget>(target);
					m_items.push_back(std::move(entry));
				}
				catch (const std::exception&)
				{
					return vst::kResultFalse;
				}
				return vst::kResultOk;
			}

			vst::tresult PLUGIN_API removeItem(
				const vst::Vst::IContextMenuItem& item, vst::Vst::IContextMenuTarget* target) override
			{
				if (!onMainThread(m_mainThread))
					return vst::kResultFalse;
				const auto it = std::find_if(m_items.begin(), m_items.end(), [&item, target](const Entry& entry)
					{ return sameItem(entry.item, item) && entry.target.get() == target; });
				if (it == m_items.end())
					return vst::kResultFalse;
				m_items.erase(it);
				return vst::kResultOk;
			}

			vst::tresult PLUGIN_API popup(vst::UCoord x, vst::UCoord y) override
			{
				if (!onMainThread(m_mainThread) || !m_host.hostContextMenuCanPopup())
					return vst::kResultFalse;
				for (const Entry& entry : m_items)
				{
					if (entry.plugin)
						return vst::kResultFalse;
				}
				return m_host.hostContextMenuPopup(m_param, x, y) ? vst::kResultOk : vst::kResultFalse;
			}

		private:
			struct Entry
			{
				vst::Vst::IContextMenuItem item{};
				vst::IPtr<vst::Vst::IContextMenuTarget> target;
				bool plugin = false;
			};

			plugin::HostContextMenu& m_host;
			uint32_t m_param = plugin::g_noParam;
			std::thread::id m_mainThread;
			vst::IPtr<vst::Vst::IContextMenuTarget> m_hostTarget;
			std::vector<Entry> m_items;
		};
	}

	vst::Vst::IContextMenu* PLUGIN_API ComponentHandler::createContextMenu(
		vst::IPlugView* /*plugView*/, const vst::Vst::ParamID* paramID)
	{
		if (!onMainThread(m_mainThread) || m_hostContextMenu == nullptr)
			return nullptr;
		const uint32_t param = paramID != nullptr ? static_cast<uint32_t>(*paramID) : plugin::g_noParam;
		try
		{
			std::vector<plugin::MenuItem> items;
			if (!m_hostContextMenu->populateHostContextMenu(param, items))
				return nullptr;
			auto menu = std::make_unique<ContextMenu>(*m_hostContextMenu, param, m_mainThread);
			menu->addHostItems(items);
			return menu.release();
		}
		catch (const std::exception&)
		{
			return nullptr;
		}
	}
}
