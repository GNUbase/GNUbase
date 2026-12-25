// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/plugins/slotinstances.h"

#include <vector>

// Copying and pasting channel settings (#112, docs/features/channel-settings.md): channel.copySettings and
// channel.pasteSettings.
namespace gnubase::engine
{
	class CommandContext;
	class Engine;
	class ProjectModel;

	// Removes the automation lanes of a slot's plugin, which go with the plugin when it leaves its channel
	// (automationLane.removed).
	void removePluginAutomation(Project& project, CommandContext& context, ObjectId slot);

	// Clears the routes of the project's audio channels to the side-chain input of a plugin that goes, by its slot's id
	// or its hosted instrument's channel's (isSideChainDestination), as its side-chain sources go with it
	// (channel.changed).
	void disconnectSideChain(Project& project, CommandContext& context, ObjectId plugin);

	// A copy of a slot with the state its hosted plugin has now (ProjectModel::liveStates), not the one it was made
	// with (#3038).
	Slot liveSlot(const Project& project, const plugins::SlotInstances::LiveStates& states, ObjectId slot);

	// Replaces an audio channel's inserts by copies of slots, with new ids: the automation of the plugins it had goes
	// with them (automationLane.removed, plugin.removed). The caller announces the channel and the new slots.
	void replaceSlots(Project& project, CommandContext& context, ObjectId id, const std::vector<Slot>& slots);

	// Removes the automation lanes of the MIDI slots of a channel whose effect changes from before to after, in the
	// same undo step (automationLane.removed): they automate another effect's parameters, or none.
	void removeMidiEffectLanes(Project& project, CommandContext& context, const Channel& before, const Channel& after);

	void registerChannelSettingsCommands(ProjectModel& model, Engine& engine);
}
