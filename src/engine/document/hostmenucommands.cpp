// SPDX-License-Identifier: GPL-3.0-or-later
// The engine's side of plugin host menus (#2741, docs/plugin-api.md): plugin.hostMenuChoose, plugin.hostMenuClose and
// plugin.hostMenuAction, and the popup state that tells an offered entry from one that isn't.
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/plugins/hostmenu.h"
#include "engine/processors/builtin.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		struct SlotTarget
		{
			ObjectId slot = 0;
			ObjectId channel = 0;
			ObjectId track = 0;
			ObjectId bus = 0;
			bool instrument = false;
			AutomationTarget automation;
			Json json;
		};

		bool resolveSlot(const Project& project, ObjectId slotId, uint32_t parameter, SlotTarget& target)
		{
			target.slot = slotId;
			if (const auto slot = project.slots.find(slotId); slot != project.slots.end())
			{
				target.channel = slot->second.channel;
				if (const auto channel = project.channels.find(target.channel); channel != project.channels.end())
					if (project.trackById.count(channel->second.track) != 0)
						target.track = channel->second.track;
				if (target.track == 0 && isBus(project, target.channel))
					target.bus = target.channel;
				target.automation = {AutomationTargetType::Plugin, parameter, 0, 0, slotId};
				target.json = {{"type", "plugin"}, {"slot", slotId}, {"parameter", parameter}};
				return true;
			}
			const auto channel = project.channels.find(slotId);
			if (channel == project.channels.end() || channel->second.instrument.empty() ||
				processors::findBuiltin(channel->second.instrument) != nullptr ||
				!isPluginId(channel->second.instrument))
				return false;
			const auto track = project.trackById.find(channel->second.track);
			if (track == project.trackById.end() || !hostsInstrument(track->second.type))
				return false;
			target.channel = slotId;
			target.track = channel->second.track;
			target.instrument = true;
			target.automation = {AutomationTargetType::Instrument, parameter, 0, 0, 0};
			target.json = {{"type", "instrument"}, {"parameter", parameter}};
			return true;
		}

		Json performHostMenuAction(
			ProjectModel& model, CommandContext& context, ObjectId slotId, uint32_t parameter, uint32_t action)
		{
			using namespace plugins;
			if (action == hostmenu::g_remoteControlEditor)
			{
				SlotTarget target;
				require(resolveSlot(model.project(), slotId, 0, target), "no slot " + std::to_string(slotId));
				context.emit("remoteControlEditor.open", {{"slot", slotId}});
				return Json::object();
			}
			const bool read = action == hostmenu::g_readAutomation;
			const bool write = action == hostmenu::g_writeAutomation;
			const bool addQuick = action == hostmenu::g_addQuickControl;
			const bool quickSlot = hostmenu::isQuickControlSlotAction(action);
			require(read || write || addQuick || quickSlot, "unknown menu action " + std::to_string(action));
			require(parameter != plugin::g_noParam, "the menu entry needs a parameter");
			SlotTarget target;
			require(resolveSlot(model.project(), slotId, parameter, target), "no slot " + std::to_string(slotId));
			require(target.track != 0 || target.bus != 0, "the plugin's channel has no track or bus");
			if (read || write)
			{
				const Project& project = model.project();
				const ObjectId owner = target.track != 0 ? target.track : target.bus;
				const ObjectId laneId = [&]() -> ObjectId
				{
					for (const auto& [id, lane] : project.automation)
					{
						const ObjectId laneOwner = lane.track != 0 ? lane.track : lane.bus;
						if (laneOwner == owner && lane.target == target.automation)
							return id;
					}
					return 0;
				}();
				if (laneId != 0)
				{
					const AutomationLane lane = project.automation.at(laneId);
					const bool current = read ? lane.read : lane.write;
					context.call("automationLane.set", {{"lane", laneId}, {read ? "read" : "write", !current}});
				}
				else
				{
					Json parameters = {{"target", target.json}, {read ? "read" : "write", true}};
					if (target.track != 0)
						parameters["track"] = target.track;
					else
						parameters["bus"] = target.bus;
					context.call("automationLane.add", parameters);
				}
				return Json::object();
			}
			require(target.track != 0, "the plugin's channel has no track for quick controls");
			uint32_t slot = 0;
			if (quickSlot)
			{
				slot = action - hostmenu::g_quickControlSlot;
				require(slot < 8, "a track has 8 quick controls");
			}
			else
			{
				const Json listed = context.call("quickControl.list", {{"track", target.track}});
				bool found = false;
				for (const Json& each : listed.at("quickControls"))
				{
					if (!each.at("target").is_null())
						continue;
					slot = each.at("slot").get<uint32_t>();
					found = true;
					break;
				}
				if (!found)
					return Json::object();
			}
			context.call("quickControl.assign", {{"track", target.track}, {"slot", slot}, {"target", target.json}});
			return Json::object();
		}
	}

	void ProjectModel::noteHostMenuOpened(ObjectId slot, uint32_t popup, bool hasParameter, uint32_t parameter,
		std::vector<uint32_t> pluginActions, bool pluginPopup)
	{
		HostMenuPopup state;
		state.popup = popup;
		state.hasParameter = hasParameter;
		state.parameter = parameter;
		state.pluginPopup = pluginPopup;
		state.pluginActions.insert(pluginActions.begin(), pluginActions.end());
		m_hostMenus[slot] = std::move(state);
	}

	void ProjectModel::noteHostMenuClosed(ObjectId slot, uint32_t popup)
	{
		const auto found = m_hostMenus.find(slot);
		if (found != m_hostMenus.end() && found->second.popup == popup)
			m_hostMenus.erase(found);
	}

	void ProjectModel::registerHostMenuCommands(Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json actionSchema = {{"type", "integer"}, {"minimum", 0}};
		const Json noResult = {{"type", "object"}, {"properties", Json::object()}, {"additionalProperties", false}};
		addControl(engine,
			{"plugin.hostMenuAction", 1,
				"Runs one of GNUbase's entries of a plugin's parameter menu, as HostContextMenu::"
				"performHostContextMenuAction asks from the plugin: read or write automation (g_readAutomation, "
				"g_writeAutomation), the Remote Control Editor (g_remoteControlEditor), adding the parameter to the "
				"track's next empty quick control (g_addQuickControl) or to the quick control slot n "
				"(g_quickControlSlot "
				"+ n). Engine-posted work only; the entry's effects are ordinary undo steps and events.",
				{{"type", "object"},
					{"properties", {{"slot", idSchema}, {"parameter", idSchema}, {"action", actionSchema}}},
					{"required", {"slot", "parameter", "action"}}, {"additionalProperties", false}},
				noResult, false},
			[this](CommandContext& context)
			{
				require(context.internal(), "engine-posted work only");
				const Json& parameters = context.parameters();
				return performHostMenuAction(*this, context, parameters.at("slot").get<ObjectId>(),
					parameters.at("parameter").get<uint32_t>(), parameters.at("action").get<uint32_t>());
			});
		addControl(engine,
			{"plugin.hostMenuChoose", 1,
				"Chooses an entry of the open plugin host menu of a slot (plugin.hostMenu): one of GNUbase's entries "
				"(plugin false), which GNUbase runs itself, or one of the plugin's own entries (plugin true), which "
				"the "
				"plugin hears through MenuPopup::hostMenuClosed. Closes the popup, emits plugin.hostMenuClosed and "
				"returns chosen: whether it ran one of the plugin's entries. Refused when the slot has no such open "
				"popup; an entry the plugin didn't offer closes the popup without a choice.",
				{{"type", "object"},
					{"properties",
						{{"slot", idSchema}, {"popup", idSchema}, {"plugin", booleanSchema}, {"action", actionSchema}}},
					{"required", {"slot", "popup", "plugin", "action"}}, {"additionalProperties", false}},
				{{"type", "object"}, {"properties", {{"chosen", booleanSchema}}}, {"required", {"chosen"}},
					{"additionalProperties", false}},
				false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ObjectId slot = parameters.at("slot").get<ObjectId>();
				const uint32_t popup = parameters.at("popup").get<uint32_t>();
				const bool pluginEntry = parameters.at("plugin").get<bool>();
				const uint32_t action = parameters.at("action").get<uint32_t>();
				const auto found = m_hostMenus.find(slot);
				require(found != m_hostMenus.end() && found->second.popup == popup, "the slot has no such open menu");
				const HostMenuPopup state = found->second;
				if (pluginEntry)
				{
					const bool chosen = state.pluginActions.count(action) != 0;
					m_hostMenus.erase(found);
					context.emit("plugin.hostMenuClosed",
						{{"slot", slot}, {"popup", popup}, {"chosen", chosen}, {"action", chosen ? action : 0u}});
					if (m_hostMenuClosed && state.pluginPopup)
						m_hostMenuClosed(slot, popup, chosen, chosen ? action : 0);
					return Json{{"chosen", chosen}};
				}
				performHostMenuAction(
					*this, context, slot, state.hasParameter ? state.parameter : plugin::g_noParam, action);
				if (const auto current = m_hostMenus.find(slot);
					current != m_hostMenus.end() && current->second.popup == popup)
					m_hostMenus.erase(current);
				context.emit(
					"plugin.hostMenuClosed", {{"slot", slot}, {"popup", popup}, {"chosen", false}, {"action", 0u}});
				if (m_hostMenuClosed && state.pluginPopup)
					m_hostMenuClosed(slot, popup, false, 0);
				return Json{{"chosen", false}};
			});
		addControl(engine,
			{"plugin.hostMenuClose", 1,
				"Closes the open plugin host menu of a slot without a choice (plugin.hostMenu), e.g. when the user "
				"clicks elsewhere: emits plugin.hostMenuClosed and tells the plugin through MenuPopup::hostMenuClosed. "
				"Does nothing when the slot has no such open popup.",
				{{"type", "object"}, {"properties", {{"slot", idSchema}, {"popup", idSchema}}},
					{"required", {"slot", "popup"}}, {"additionalProperties", false}},
				noResult, false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ObjectId slot = parameters.at("slot").get<ObjectId>();
				const uint32_t popup = parameters.at("popup").get<uint32_t>();
				const auto found = m_hostMenus.find(slot);
				if (found == m_hostMenus.end() || found->second.popup != popup)
					return Json::object();
				const bool pluginPopup = found->second.pluginPopup;
				m_hostMenus.erase(found);
				context.emit(
					"plugin.hostMenuClosed", {{"slot", slot}, {"popup", popup}, {"chosen", false}, {"action", 0u}});
				if (m_hostMenuClosed && pluginPopup)
					m_hostMenuClosed(slot, popup, false, 0);
				return Json::object();
			});
	}
}
