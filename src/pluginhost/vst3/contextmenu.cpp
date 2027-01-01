// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/popupitems.h"
#include "pluginhost/vst3/hostobjects.h"

#include "public.sdk/source/vst/utility/stringconvert.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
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

		// A menu label as a String128, always terminated: UTF-16 with a question mark for each invalid byte, cut after
		// a whole character, so never inside a surrogate pair.
		void copyLabel(vst::Vst::String128 out, std::string_view text) noexcept
		{
			constexpr size_t room = 127;
			size_t units = 0;
			while (!text.empty())
			{
				const size_t length = utf8Length(text);
				const size_t needed = length == 4 ? 2 : 1;
				if (units + needed > room)
					break;
				const auto byte = [text](size_t i)
				{ return static_cast<uint32_t>(static_cast<unsigned char>(text[i])); };
				uint32_t character = U'?';
				if (length == 1)
					character = byte(0);
				else if (length > 1)
					character = byte(0) & (0x7fU >> length);
				for (size_t i = 1; i < length; ++i)
					character = (character << 6) | (byte(i) & 0x3fU);
				if (needed == 2)
				{
					character -= 0x10000;
					out[units++] = static_cast<vst::Vst::TChar>(0xd800 + (character >> 10));
					character = 0xdc00 + (character & 0x3ffU);
				}
				out[units++] = static_cast<vst::Vst::TChar>(character);
				text.remove_prefix(std::max<size_t>(length, 1));
			}
			out[units] = 0;
		}

		// A plugin's label as UTF-8. String128 may lack its terminator, and the converter lets some invalid UTF-16
		// through: unpaired surrogates become question marks, and one at the end that a pair was cut at is left out.
		std::string labelOf(const vst::Vst::IContextMenuItem& item)
		{
			const auto isHigh = [](char16_t unit) { return unit >= 0xd800 && unit < 0xdc00; };
			const auto isLow = [](char16_t unit) { return unit >= 0xdc00 && unit < 0xe000; };
			std::u16string text;
			for (size_t i = 0; i + 1 < std::size(item.name) && item.name[i] != 0; ++i)
				text += static_cast<char16_t>(item.name[i]);
			if (!text.empty() && isHigh(text.back()))
				text.pop_back();
			for (size_t i = 0; i < text.size(); ++i)
			{
				if (isHigh(text[i]) && isLow(text[i + 1])) // the last one isn't high
					++i;
				else if (isHigh(text[i]) || isLow(text[i]))
					text[i] = u'?';
			}
			return vst::Vst::StringConvert::convert(text);
		}

		// The bits that only a group's start and end have: the SDK's flags for them contain a disabled entry's and a
		// separator's as well, which a plugin may leave out.
		constexpr vst::int32 g_groupStart =
			vst::Vst::IContextMenuItem::kIsGroupStart & ~vst::Vst::IContextMenuItem::kIsDisabled;
		constexpr vst::int32 g_groupEnd =
			vst::Vst::IContextMenuItem::kIsGroupEnd & ~vst::Vst::IContextMenuItem::kIsSeparator;

		bool hasFlags(const vst::Vst::IContextMenuItem& item, vst::int32 flags) noexcept
		{
			return (item.flags & flags) == flags;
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
			ContextMenu(
				plugin::HostContextMenu& host, ComponentHandler& handler, uint32_t param, std::thread::id mainThread)
				: m_host(host), m_handler(handler), m_param(param), m_mainThread(mainThread)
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
				if (std::none_of(m_items.begin(), m_items.end(), [](const Entry& entry) { return entry.plugin; }))
				{
					if (!m_host.hostContextMenuPopup(m_param, x, y))
						return vst::kResultFalse;
					m_handler.dropMenu(); // it replaced one with the plugin's items
					return vst::kResultOk;
				}
				if (!m_handler.canPopUpMenu())
					return vst::kResultFalse;
				try
				{
					return popUpWithPluginItems(x, y) ? vst::kResultOk : vst::kResultFalse;
				}
				catch (const std::exception&)
				{
					return vst::kResultFalse;
				}
			}

		private:
			// GNUbase shows its own entries; the plugin's go with it, each with its target's index as its action.
			bool popUpWithPluginItems(vst::UCoord x, vst::UCoord y)
			{
				using Item = vst::Vst::IContextMenuItem;
				std::vector<plugin::MenuItem> items;
				std::vector<MenuTarget> targets;
				for (const Entry& entry : m_items)
				{
					if (!entry.plugin)
						continue;
					plugin::MenuItem item;
					if (hasFlags(entry.item, g_groupEnd))
					{
						item.kind = plugin::MenuItem::Kind::EndSubmenu;
					}
					else if (hasFlags(entry.item, g_groupStart))
					{
						item.kind = plugin::MenuItem::Kind::BeginSubmenu;
						item.label = labelOf(entry.item);
					}
					else if (hasFlags(entry.item, Item::kIsSeparator))
					{
						item.kind = plugin::MenuItem::Kind::Separator;
					}
					else
					{
						item.action = static_cast<uint32_t>(targets.size());
						item.label = labelOf(entry.item);
						// Nothing can happen on an entry without a target.
						item.enabled = !hasFlags(entry.item, Item::kIsDisabled) && entry.target != nullptr;
						item.checked = hasFlags(entry.item, Item::kIsChecked);
						targets.push_back({entry.target, entry.item.tag});
					}
					items.push_back(std::move(item));
				}
				return m_handler.popUpMenu(m_param, popupItems(std::move(items)), std::move(targets), x, y);
			}

			struct Entry
			{
				vst::Vst::IContextMenuItem item{};
				vst::IPtr<vst::Vst::IContextMenuTarget> target;
				bool plugin = false;
			};

			plugin::HostContextMenu& m_host;
			ComponentHandler& m_handler;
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
			auto menu = std::make_unique<ContextMenu>(*m_hostContextMenu, *this, param, m_mainThread);
			menu->addHostItems(items);
			return menu.release();
		}
		catch (const std::exception&)
		{
			return nullptr;
		}
	}

	bool ComponentHandler::popUpMenu(uint32_t param, const std::vector<plugin::MenuItem>& items,
		std::vector<MenuTarget> targets, vst::UCoord x, vst::UCoord y)
	{
		const uint32_t popup = m_hostMenuPopup != nullptr ? m_hostMenuPopup->popUpHostMenu(param, items, x, y) : 0;
		if (popup == 0)
			return false; // a popup that is still open stays
		m_popup = popup;
		m_popupTargets.swap(targets); // the replaced popup's go here, once the handler has its new state
		return true;
	}

	void ComponentHandler::menuClosed(uint32_t popup, bool chosen, uint32_t action) noexcept
	{
		if (popup == 0 || popup != m_popup)
			return;
		// The targets leave the handler first: the chosen one may open another popup.
		m_popup = 0;
		std::vector<MenuTarget> targets;
		targets.swap(m_popupTargets);
		if (chosen && action < targets.size() && targets[action].target != nullptr)
			targets[action].target->executeMenuItem(targets[action].tag);
	}

	void ComponentHandler::dropMenu() noexcept
	{
		m_popup = 0;
		std::vector<MenuTarget> targets;
		targets.swap(m_popupTargets);
	}
}
