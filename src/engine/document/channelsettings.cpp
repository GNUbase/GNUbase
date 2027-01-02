// SPDX-License-Identifier: GPL-3.0-or-later
// Copying and pasting channel settings (#112, reference manual pp. 461, 499-503): the pre section, the equalizer, the
// strip, the sends and the inserts of one channel onto others.
#include "engine/document/channelsettings.h"

#include "engine/document/document.h"
#include "engine/document/modulators.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		// What channel.copySettings keeps for channel.pasteSettings. Not part of the project or of undo.
		struct ChannelClipboard
		{
			ChannelSections sections;
			std::array<Send, g_maxSends> sends = {};
			std::vector<Slot> slots; // the inserts, from top to bottom
			size_t preFaderSlots = g_maxSlots;
			uint64_t project = 0; // the project it was copied in (ProjectModel::openedRevision)
		};

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		const Channel& audioChannel(const Project& project, ObjectId id)
		{
			const auto found = project.channels.find(id);
			require(found != project.channels.end(), "no channel " + std::to_string(id));
			require(found->second.format != ChannelFormat::None,
				"channel " + std::to_string(id) + " has no audio: MIDI and VCA channels have no channel settings");
			return found->second;
		}

		ChannelClipboard copySettings(const ProjectModel& model, ObjectId id)
		{
			const Project& project = model.project();
			const Channel& channel = audioChannel(project, id);
			ChannelClipboard clipboard{
				channel.sections, channel.sends, {}, channel.preFaderSlots, model.openedRevision()};
			const plugins::SlotInstances::LiveStates states = model.liveStates(channel.slots);
			for (const ObjectId slot : channel.slots)
				clipboard.slots.push_back(liveSlot(project, states, slot));
			return clipboard;
		}

		// Gives a channel the copied settings: its inserts are copies of the copied ones, and a send keeps its
		// destination only where the channel may send, and only in the project it was copied in, as ids start again in
		// every project. Its level stays below the project's fader top, which can be lower than the one it was copied
		// under.
		void pasteSettings(const ProjectModel& model, Project& project, CommandContext& context, ObjectId id,
			const ChannelClipboard& clipboard)
		{
			Channel& channel = project.channels.at(id);
			// Not the surround panner and its speakers, which are part of the pan, nor the format converter that stands
			// in for the panner (p. 835).
			const SurroundPan surround = channel.sections.surround;
			const SpeakerStates speakers = channel.sections.speakers;
			const FormatConverter converter = channel.sections.converter;
			channel.sections = clipboard.sections;
			channel.sections.surround = surround;
			channel.sections.speakers = speakers;
			channel.sections.converter = converter;
			channel.sends = clipboard.sends;
			channel.preFaderSlots = clipboard.preFaderSlots;
			for (Send& send : channel.sends)
			{
				send.level = std::clamp(send.level, g_minChannelVolume, project.maxVolume);
				if (send.destination != 0 &&
					(clipboard.project != model.openedRevision() ||
						!isRouteDestination(project, send.destination, send.sideChainInput) ||
						routingLoops(project, id, send.destination)))
				{
					send.destination = 0;
					send.sideChainInput = 0;
				}
			}
			replaceSlots(project, context, id, clipboard.slots);
			context.emit("channel.changed", {{"channel", toJson(channel)}});
			for (const ObjectId slot : channel.slots)
				context.emit("plugin.added", {{"slot", model.describeSlot(project, slot)}});
		}
	}

	void removePluginAutomation(Project& project, CommandContext& context, ObjectId slot)
	{
		for (auto lane = project.automation.begin(); lane != project.automation.end();)
		{
			const bool gone =
				lane->second.target.type == AutomationTargetType::Plugin && lane->second.target.slot == slot;
			if (gone)
				context.emit("automationLane.removed", {{"lane", lane->first}});
			lane = gone ? project.automation.erase(lane) : std::next(lane);
		}
		if (modulatorSlotRemoved(project, slot))
			context.emit("modulators.changed", {{"modulators", modulatorsJson(project)}});
	}

	void disconnectSideChain(Project& project, CommandContext& context, ObjectId plugin)
	{
		for (auto& [id, channel] : project.channels)
			if (channel.format != ChannelFormat::None &&
				dropDestinations(channel,
					// A hosted instrument has its channel's id, which the routes into that channel's strip go to too.
					[plugin](ObjectId destination, uint32_t input)
					{ return destination == plugin && input < g_stripSideChainInput; }))
				context.emit("channel.changed", {{"channel", toJson(channel)}});
	}

	Slot liveSlot(const Project& project, const plugins::SlotInstances::LiveStates& states, ObjectId slot)
	{
		Slot copy = project.slots.at(slot);
		if (const auto live = states.find(slot); live != states.end())
			live->second.store(copy.plugin, copy.state, copy.parameters);
		return copy;
	}

	void replaceSlots(Project& project, CommandContext& context, ObjectId id, const std::vector<Slot>& slots)
	{
		const InsertChain chain = insertChain(project, id);
		for (const ObjectId slot : *chain.slots)
		{
			project.slots.erase(slot);
			removePluginAutomation(project, context, slot);
			disconnectSideChain(project, context, slot);
			context.emit("plugin.removed", {{"slot", slot}});
		}
		chain.slots->clear();
		for (Slot slot : slots)
		{
			slot.id = project.newId();
			slot.channel = id;
			// The pasted slot's split output stays off: it was routed to the copied channel's destinations (#638), and
			// its side-chain connections are lost (#74).
			slot.splitLeft = 0;
			slot.splitRight = 0;
			slot.clearSideChain();
			chain.slots->push_back(slot.id);
			project.slots[slot.id] = std::move(slot);
		}
	}

	Json announceSlotOwner(const Project& project, CommandContext& context, ObjectId id)
	{
		const auto channel = project.channels.find(id);
		if (channel != project.channels.end())
		{
			Json described = toJson(channel->second);
			context.emit("channel.changed", {{"channel", described}});
			return described;
		}
		const auto bus =
			std::find_if(project.busses.begin(), project.busses.end(), [id](const Bus& each) { return each.id == id; });
		if (bus == project.busses.end())
			return {};
		Json described = toJson(*bus);
		context.emit("bus.changed", {{"bus", described}});
		return described;
	}

	void removeMidiEffectLanes(Project& project, CommandContext& context, const Channel& before, const Channel& after)
	{
		for (auto lane = project.automation.begin(); lane != project.automation.end();)
		{
			const AutomationTarget& target = lane->second.target;
			const bool gone = lane->second.track == before.track && target.type == AutomationTargetType::MidiEffect &&
				midiEffectSlot(before, target.number).effect != midiEffectSlot(after, target.number).effect;
			if (gone)
				context.emit("automationLane.removed", {{"lane", lane->first}});
			lane = gone ? project.automation.erase(lane) : std::next(lane);
		}
	}

	void registerChannelSettingsCommands(ProjectModel& model, Engine& engine)
	{
		auto clipboard = std::make_shared<std::optional<ChannelClipboard>>();
		const Json idSchema = {{"type", "integer"}};
		const std::string what = "the pre section, the equalizer, the strip, the sends and the inserts (the plugin "
								 "slots with their plugins' settings, also those changed in the plugins' editors)";
		engine.registerCommand(
			{"channel.copySettings", 1,
				"Copies a channel's settings for channel.pasteSettings (Copy Channel Settings, reference manual pp. "
				"461, 503): " +
					what +
					"; not the fader, the pan, the buttons, the routing or the notes. MIDI and VCA channels have none. "
					"Changes nothing in the project.",
				{{"type", "object"}, {"properties", {{"channel", idSchema}}}, {"required", {"channel"}},
					{"additionalProperties", false}},
				Json::object(), false},
			[&model, clipboard](CommandContext& context)
			{
				*clipboard = copySettings(model, context.parameters().at("channel").get<ObjectId>());
				return Json::object();
			});
		model.addEdit(engine,
			{"channel.pasteSettings", 1,
				"Pastes what channel.copySettings copied onto channels, in one undo step (Paste Channel Settings): " +
					what +
					". Their inserts are replaced by copies of the copied ones, the automation of the plugins they "
					"had goes with them. A send keeps its destination only if the channel may send there, so not to "
					"itself and never in a loop, and only in the project it was copied in, and its level stays below "
					"the project's maxVolume. Emits channel.changed, automationLane.removed, plugin.removed and "
					"plugin.added. Returns the channels.",
				{{"type", "object"},
					{"properties", {{"channels", {{"type", "array"}, {"items", idSchema}, {"minItems", 1}}}}},
					{"required", {"channels"}}, {"additionalProperties", false}},
				{{"type", "object"}, {"properties", {{"channels", {{"type", "array"}, {"items", idSchema}}}}},
					{"required", {"channels"}}},
				false},
			"Paste Channel Settings",
			[&model, clipboard](Project& project, CommandContext& context)
			{
				require(clipboard->has_value(), "nothing copied: channel.copySettings copies a channel's settings");
				const auto channels = context.parameters().at("channels").get<std::vector<ObjectId>>();
				for (const ObjectId id : channels)
					audioChannel(project, id);
				for (const ObjectId id : channels)
					pasteSettings(model, project, context, id, **clipboard);
				return Json{{"channels", channels}};
			});
	}
}
