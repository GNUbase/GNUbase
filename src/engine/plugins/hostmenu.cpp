// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/plugins/hostmenu.h"

#include "engine/document/document.h"
#include "engine/processors/builtin.h"

#include <algorithm>
#include <utility>

namespace gnubase::engine::plugins::hostmenu
{
	namespace
	{
		bool isHostedInstrument(const Project& project, const Channel& channel)
		{
			if (channel.instrument.empty() || processors::findBuiltin(channel.instrument) != nullptr ||
				!isPluginId(channel.instrument))
				return false;
			const auto track = project.trackById.find(channel.track);
			return track != project.trackById.end() && hostsInstrument(track->second.type);
		}

		std::string quotedName(const std::string& name)
		{
			return "\"" + name + "\"";
		}

		const char* kindName(plugin::MenuItem::Kind kind)
		{
			switch (kind)
			{
			case plugin::MenuItem::Kind::Entry:
				return "entry";
			case plugin::MenuItem::Kind::Separator:
				return "separator";
			case plugin::MenuItem::Kind::BeginSubmenu:
				return "beginSubmenu";
			case plugin::MenuItem::Kind::EndSubmenu:
				return "endSubmenu";
			}
			return "entry";
		}

		Item entry(uint32_t action, std::string label, std::string stringId,
			std::map<std::string, std::string> arguments, bool enabled, bool checked)
		{
			Item item;
			item.action = action;
			item.label = std::move(label);
			item.stringId = std::move(stringId);
			item.arguments = std::move(arguments);
			item.enabled = enabled;
			item.checked = checked;
			return item;
		}

		void addQuickControlItems(const std::string& name, bool enabled, std::vector<Item>& items)
		{
			const std::string quoted = quotedName(name);
			const std::map<std::string, std::string> arguments{{"name", quoted}};
			items.push_back(entry(g_addQuickControl, "Add " + quoted + " to Quick Controls", "inserts.addQuickControl",
				arguments, enabled, false));
			items.push_back(entry(0, "Add " + quoted + " to Quick Controls Slot", "inserts.addQuickControlSlot",
				arguments, enabled, false));
			items.back().kind = plugin::MenuItem::Kind::BeginSubmenu;
			for (uint32_t slot = 0; slot < 8; ++slot)
			{
				const std::string number = std::to_string(slot + 1);
				items.push_back(entry(quickControlSlotAction(slot), "Quick Control " + number,
					"inserts.quickControlSlot", {{"number", number}}, enabled, false));
			}
			Item end;
			end.kind = plugin::MenuItem::Kind::EndSubmenu;
			items.push_back(std::move(end));
		}
	}

	bool Snapshot::hasOwner(uint64_t slot) const
	{
		const auto found = slots.find(slot);
		return found != slots.end() && (found->second.track != 0 || found->second.bus != 0);
	}

	Snapshot snapshot(const Project& project)
	{
		Snapshot result;
		for (const auto& [id, slot] : project.slots)
		{
			Slot state;
			state.channel = slot.channel;
			if (const auto channel = project.channels.find(slot.channel); channel != project.channels.end())
			{
				if (project.trackById.count(channel->second.track) != 0)
					state.track = channel->second.track;
			}
			if (state.track == 0 && isBus(project, slot.channel))
				state.bus = slot.channel;
			result.slots.emplace(id, std::move(state));
		}
		for (const auto& [id, channel] : project.channels)
		{
			if (!isHostedInstrument(project, channel))
				continue;
			Slot state;
			state.instrument = true;
			state.channel = id;
			if (project.trackById.count(channel.track) != 0)
				state.track = channel.track;
			result.slots.emplace(id, std::move(state));
		}
		for (const auto& [id, lane] : project.automation)
		{
			uint64_t slotId = 0;
			bool instrument = false;
			if (lane.target.type == AutomationTargetType::Plugin)
			{
				slotId = lane.target.slot;
			}
			else if (lane.target.type == AutomationTargetType::Instrument)
			{
				const auto track = project.trackById.find(lane.track);
				if (track == project.trackById.end())
					continue;
				const auto channel = project.channels.find(track->second.channel);
				if (channel == project.channels.end() || !isHostedInstrument(project, channel->second))
					continue;
				slotId = channel->second.id;
				instrument = true;
			}
			else
			{
				continue;
			}
			const auto found = result.slots.find(slotId);
			if (found == result.slots.end() || found->second.instrument != instrument)
				continue;
			found->second.lanes[lane.target.parameter] = Lane{id, lane.read, lane.write};
		}
		return result;
	}

	bool hostItems(const Snapshot& snapshot, uint64_t slot, uint32_t parameter, const std::string& parameterName,
		bool hasParameter, std::vector<Item>& items)
	{
		items.clear();
		const auto found = snapshot.slots.find(slot);
		if (found == snapshot.slots.end())
			return false;
		const Slot& state = found->second;
		items.push_back(
			entry(g_remoteControlEditor, "Remote Control Editor", "inserts.remoteControlEditor", {}, true, false));
		if (!hasParameter)
			return true;
		const bool owner = state.track != 0 || state.bus != 0;
		const auto lane = state.lanes.find(parameter);
		Item read = entry(g_readAutomation, "Read Automation", "automation.read", {}, owner,
			lane != state.lanes.end() && lane->second.read);
		Item write = entry(g_writeAutomation, "Write Automation", "automation.write", {}, owner,
			lane != state.lanes.end() && lane->second.write);
		Item separator;
		separator.kind = plugin::MenuItem::Kind::Separator;
		items = {std::move(read), std::move(write), std::move(separator), std::move(items.front())};
		Item second;
		second.kind = plugin::MenuItem::Kind::Separator;
		items.push_back(std::move(second));
		addQuickControlItems(parameterName, state.track != 0, items);
		return true;
	}

	void appendPluginItems(const std::vector<plugin::MenuItem>& pluginItems, std::vector<Item>& items)
	{
		for (const plugin::MenuItem& source : pluginItems)
		{
			Item item;
			item.kind = source.kind;
			item.action = source.action;
			item.label = source.label;
			item.enabled = source.enabled;
			item.checked = source.checked;
			item.plugin = true;
			items.push_back(std::move(item));
		}
	}

	std::vector<plugin::MenuItem> menuItems(const std::vector<Item>& items)
	{
		std::vector<plugin::MenuItem> result;
		result.reserve(items.size());
		for (const Item& item : items)
			if (!item.plugin)
				result.push_back({item.kind, item.action, item.label, item.enabled, item.checked});
		return result;
	}

	Json itemsJson(const std::vector<Item>& items)
	{
		Json result = Json::array();
		for (const Item& item : items)
		{
			Json json = {{"kind", kindName(item.kind)}, {"label", item.label}, {"action", item.action},
				{"enabled", item.enabled}, {"checked", item.checked}, {"plugin", item.plugin}};
			if (!item.stringId.empty())
			{
				json["string"] = item.stringId;
				if (!item.arguments.empty())
					json["arguments"] = item.arguments;
			}
			result.push_back(std::move(json));
		}
		return result;
	}
}
