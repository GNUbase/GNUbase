// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"
#include "plugin/extensions.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace gnubase::engine
{
	struct Project;
}

namespace gnubase::engine::plugins::hostmenu
{
	// What the engine's own entries of a plugin's parameter menu do. A plugin's entries keep the plugin's actions.
	inline constexpr uint32_t g_readAutomation = 1;
	inline constexpr uint32_t g_writeAutomation = 2;
	inline constexpr uint32_t g_remoteControlEditor = 3;
	inline constexpr uint32_t g_addQuickControl = 4;
	inline constexpr uint32_t g_quickControlSlot = 100; // plus the slot, 0 to 7

	inline constexpr uint32_t quickControlSlotAction(uint32_t slot)
	{
		return g_quickControlSlot + slot;
	}
	inline constexpr bool isQuickControlSlotAction(uint32_t action)
	{
		return action >= g_quickControlSlot && action < g_quickControlSlot + 8;
	}

	// What the menu needs of a slot, kept by the engine for the plugin threads that answer a plugin's menu
	// questions (slots' plugins run on the job thread). A lane is the parameter's automation lane, if it has one.
	struct Lane
	{
		uint64_t id = 0;
		bool read = false;
		bool write = false;
	};

	struct Slot
	{
		bool instrument = false; // a hosted instrument, whose slot is its channel's id
		uint64_t channel = 0;
		uint64_t track = 0;             // the track (0 for a bus's or an input's slot)
		uint64_t bus = 0;               // the bus (0 for a track's channel)
		std::map<uint32_t, Lane> lanes; // by parameter id
	};

	struct Snapshot
	{
		std::map<uint64_t, Slot> slots; // by slot id

		bool hasOwner(uint64_t slot) const;
	};

	// The slots and their lanes for the menu, from the project on the command thread.
	Snapshot snapshot(const Project& project);

	// One entry of a menu, of the engine's or a plugin's, as the UI builds it and the engine hands it on.
	struct Item
	{
		plugin::MenuItem::Kind kind = plugin::MenuItem::Kind::Entry;
		uint32_t action = 0;
		std::string label;    // English, for a plugin that shows GNUbase's entries itself
		std::string stringId; // the UI's StringTable id, empty for a plugin's own entries
		std::map<std::string, std::string> arguments;
		bool enabled = true;
		bool checked = false;
		bool plugin = false; // one of the plugin's own entries
	};

	// The engine's entries for a parameter (or the whole plugin when hasParameter is false). False when the slot
	// isn't in the snapshot, or has no such automation owner.
	bool hostItems(const Snapshot& snapshot, uint64_t slot, uint32_t parameter, const std::string& parameterName,
		bool hasParameter, std::vector<Item>& items);

	// The plugin's entries below the engine's.
	void appendPluginItems(const std::vector<plugin::MenuItem>& pluginItems, std::vector<Item>& items);

	std::vector<plugin::MenuItem> menuItems(const std::vector<Item>& items);
	Json itemsJson(const std::vector<Item>& items);
}
