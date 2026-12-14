// SPDX-License-Identifier: GPL-3.0-or-later
// Plugin slots (#282): plugin.insert, plugin.remove, plugin.move and plugin.set change the plugins in a channel's
// slots, each as one undo step that changes nothing if it fails (ProjectModel::add); plugin.list and plugin.get read
// them. The engine makes and runs the plugins from the render snapshot.
#include "engine/document/channelsettings.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/processors/builtin.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <iterator>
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

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		// A channel that slots can be on: one with audio.
		Channel& audioChannel(Project& project, ObjectId id)
		{
			const auto found = project.channels.find(id);
			require(found != project.channels.end(), "no channel " + std::to_string(id));
			require(found->second.format != ChannelFormat::None, "a MIDI channel has no plugin slots");
			return found->second;
		}

		Slot& findSlot(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("slot").get<ObjectId>();
			const auto found = project.slots.find(id);
			require(found != project.slots.end(), "no slot " + std::to_string(id));
			return found->second;
		}

		using SlotStatus = std::function<std::string(ObjectId)>;

		Json describe(const Project& project, const Slot& slot, const SlotStatus& status)
		{
			Json json = toJson(slot);
			json.erase("state"); // only files need it
			const std::vector<ObjectId>& slots = project.channels.at(slot.channel).slots;
			json["index"] = std::distance(slots.begin(), std::find(slots.begin(), slots.end(), slot.id));
			json["status"] = status ? status(slot.id) : "noDevice";
			return json;
		}

		void requireIndex(int64_t index, size_t size)
		{
			require(
				index >= 0 && index <= static_cast<int64_t>(size), "index must be from 0 to " + std::to_string(size));
		}

		void requireRoom(const Channel& channel)
		{
			require(channel.slots.size() < g_maxSlots,
				"a channel has at most " + std::to_string(g_maxSlots) + " plugin slots");
		}

		// The built-in plugin a plugin id names, or nullptr. Other formats come with the plugin scan (#66).
		const processors::BuiltinInfo* knownPlugin(const std::string& plugin)
		{
			return processors::findBuiltinPlugin(plugin);
		}

		Json insertPlugin(
			Project& project, CommandContext& context, const SlotStatus& status, const plugins::PluginManager& manager)
		{
			const Json& parameters = context.parameters();
			Channel& channel = audioChannel(project, parameters.at("channel").get<ObjectId>());
			const auto plugin = parameters.at("plugin").get<std::string>();
			const processors::BuiltinInfo* info = knownPlugin(plugin);
			require(info != nullptr, "no plugin " + plugin);
			require(!info->instrument, plugin + " is an instrument, not an effect");
			// The selectors only offer plugins that are neither hidden nor outside their kind's active collection.
			require(!manager.hidden(plugin), plugin + " is hidden");
			require(manager.inActiveCollection(plugin), plugin + " is not in the active collection");
			requireRoom(channel);
			const auto index = parameters.value("index", static_cast<int64_t>(channel.slots.size()));
			requireIndex(index, channel.slots.size());

			Slot slot;
			slot.id = project.newId();
			slot.channel = channel.id;
			slot.plugin = plugin;
			slot.name = info->name;
			channel.slots.insert(channel.slots.begin() + index, slot.id);
			const ObjectId id = slot.id;
			project.slots[id] = std::move(slot);
			context.emit("channel.changed", {{"channel", toJson(channel)}});
			Json described = describe(project, project.slots.at(id), status);
			context.emit("plugin.added", {{"slot", described}});
			return {{"slot", std::move(described)}};
		}

		Json removePlugin(Project& project, CommandContext& context)
		{
			const Slot& slot = findSlot(project, context.parameters());
			const ObjectId id = slot.id;
			Channel& channel = project.channels.at(slot.channel);
			channel.slots.erase(std::find(channel.slots.begin(), channel.slots.end(), id));
			project.slots.erase(id);
			removePluginAutomation(project, context, id);
			context.emit("channel.changed", {{"channel", toJson(channel)}});
			context.emit("plugin.removed", {{"slot", id}});
			return Json::object();
		}

		Json movePlugin(Project& project, CommandContext& context, const SlotStatus& status)
		{
			const Json& parameters = context.parameters();
			Slot& slot = findSlot(project, parameters);
			Channel& from = project.channels.at(slot.channel);
			Channel& to = audioChannel(project, parameters.value("channel", slot.channel));
			// The index counts the slots without the moved one.
			const size_t size = to.slots.size() - (to.id == from.id ? 1 : 0);
			if (to.id != from.id)
				requireRoom(to);
			const auto index = parameters.at("index").get<int64_t>();
			requireIndex(index, size);

			from.slots.erase(std::find(from.slots.begin(), from.slots.end(), slot.id));
			to.slots.insert(to.slots.begin() + index, slot.id);
			// Side-chain connections are kept when an effect moves within its channel, and lost when it moves to
			// another one (reference manual p. 558).
			if (to.id != from.id)
				slot.sideChain.clear();
			slot.channel = to.id;
			Json described = describe(project, slot, status);
			// As undo and redo announce it (ProjectModel): the channels by id; for another channel then the slot and
			// the automation lanes that stay behind. Within its channel only the order changes, which the channel has.
			if (to.id == from.id)
			{
				context.emit("channel.changed", {{"channel", toJson(from)}});
				return {{"slot", std::move(described)}};
			}
			for (const Channel* channel : from.id < to.id ? std::array{&from, &to} : std::array{&to, &from})
				context.emit("channel.changed", {{"channel", toJson(*channel)}});
			context.emit("plugin.changed", {{"slot", described}});
			removePluginAutomation(project, context, slot.id);
			return {{"slot", std::move(described)}};
		}

		// A channel a slot's split output may be routed to (#638): a mono one with audio, not the slot's own.
		void requireSplitDestination(const Project& project, ObjectId destination, ObjectId own)
		{
			const auto found = project.channels.find(destination);
			require(found != project.channels.end(), "no channel " + std::to_string(destination));
			require(destination != own,
				"splitting a slot's output to its own channel " + std::to_string(own) + " would make a loop");
			require(found->second.format == ChannelFormat::Mono,
				"channel " + std::to_string(destination) + " is not a mono channel");
		}

		Json setPlugin(Project& project, CommandContext& context, const SlotStatus& status)
		{
			const Json& parameters = context.parameters();
			Slot& slot = findSlot(project, parameters);
			slot.bypass = parameters.value("bypass", slot.bypass);
			slot.active = parameters.value("active", slot.active);
			if (parameters.contains("split"))
			{
				const Json& split = parameters.at("split");
				if (split.is_null())
				{
					slot.splitLeft = 0;
					slot.splitRight = 0;
				}
				else
				{
					const ObjectId left = split.at("left").get<ObjectId>();
					const ObjectId right = split.at("right").get<ObjectId>();
					requireSplitDestination(project, left, slot.channel);
					requireSplitDestination(project, right, slot.channel);
					slot.splitLeft = left;
					slot.splitRight = right;
					require(!routingLoops(project, slot.channel, left) && !routingLoops(project, slot.channel, right),
						"splitting slot " + std::to_string(slot.id) + "'s output to channel " + std::to_string(left) +
							" or " + std::to_string(right) + " would make a loop");
				}
			}
			if (parameters.contains("sideChain"))
			{
				std::vector<SideChainSource> sources;
				const Json& sideChain = parameters.at("sideChain");
				if (!sideChain.is_null())
				{
					require(sideChain.is_array(), "sideChain must be an array or null");
					require(sideChain.size() <= g_maxSideChainSources,
						"a slot has at most " + std::to_string(g_maxSideChainSources) + " side-chain sources");
					for (const Json& item : sideChain)
					{
						SideChainSource source;
						source.input = item.value("input", 0U);
						source.channel = item.at("channel").get<ObjectId>();
						source.level = item.value("level", 0.0);
						source.preFader = item.value("preFader", false);
						require(source.input < g_maxSideChainInputs,
							"a side-chain input index must be below " + std::to_string(g_maxSideChainInputs));
						const auto channel = project.channels.find(source.channel);
						require(channel != project.channels.end(),
							"no channel " + std::to_string(source.channel) + " for a side-chain source");
						require(channel->second.format != ChannelFormat::None,
							"a MIDI channel cannot be a side-chain source");
						require(source.level >= g_minChannelVolume && source.level <= project.maxVolume,
							"a side-chain level must be from " + std::to_string(g_minChannelVolume) + " to " +
								std::to_string(project.maxVolume) + " dB");
						require(!routingLoops(project, source.channel, slot.channel),
							"a side-chain from channel " + std::to_string(source.channel) + " would make a loop");
						sources.push_back(source);
					}
				}
				slot.sideChain = std::move(sources);
			}
			// The inserts link at the slot level (reference manual p. 460): the switches the parameters give go on
			// to the same slot of the linked channels, whatever plugin is in it; other slots are unaffected.
			if (parameters.value("linked", true))
			{
				const std::vector<ObjectId>& slots = project.channels.at(slot.channel).slots;
				const auto at = std::find(slots.begin(), slots.end(), slot.id);
				if (at != slots.end())
				{
					const auto index = static_cast<size_t>(std::distance(slots.begin(), at));
					for (const ObjectId other : linkedTo(project, slot.channel, "inserts", true))
					{
						Channel& otherChannel = project.channels.at(other);
						if (otherChannel.format == ChannelFormat::None || index >= otherChannel.slots.size())
							continue;
						Slot& otherSlot = project.slots.at(otherChannel.slots[index]);
						if (otherSlot.id == slot.id)
							continue;
						const bool bypass = otherSlot.bypass;
						const bool active = otherSlot.active;
						if (parameters.contains("bypass"))
							otherSlot.bypass = slot.bypass;
						if (parameters.contains("active"))
							otherSlot.active = slot.active;
						if (otherSlot.bypass == bypass && otherSlot.active == active)
							continue;
						context.emit("plugin.changed", {{"slot", describe(project, otherSlot, status)}});
					}
				}
			}
			Json described = describe(project, slot, status);
			context.emit("plugin.changed", {{"slot", described}});
			return {{"slot", std::move(described)}};
		}

		Json listPlugins(Project& project, CommandContext& context, const SlotStatus& status)
		{
			const Channel& channel = audioChannel(project, context.parameters().at("channel").get<ObjectId>());
			Json slots = Json::array();
			for (const ObjectId id : channel.slots)
				slots.push_back(describe(project, project.slots.at(id), status));
			return {{"slots", std::move(slots)}};
		}

		Json getPlugin(Project& project, CommandContext& context, const SlotStatus& status)
		{
			return {{"slot", describe(project, findSlot(project, context.parameters()), status)}};
		}
	}

	Json ProjectModel::describeSlot(const Project& project, ObjectId slot) const
	{
		const auto found = project.slots.find(slot);
		return found != project.slots.end() ? describe(project, found->second, m_slotStatus) : Json();
	}

	void ProjectModel::registerSlotCommands(Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json indexSchema = {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxSlots}};
		const Json slotResult = {
			{"type", "object"}, {"properties", {{"slot", {{"type", "object"}}}}}, {"required", {"slot"}}};
		const std::string slotText =
			"A slot has its id, channel, index (0 is the top), plugin, name, bypass, active, the parameters set on its "
			"plugin (see parameter.list), its split (the mono channels its stereo output is routed to, left and right, "
			"absent when off), its sideChain (the sources of its side-chain inputs: each input, channel, level and "
			"preFader, absent when off) and the status of its plugin in the audio engine: \"loading\" (being made or "
			"activated, while the audio passes it unchanged), \"active\", \"inactive\", \"failed\" (it couldn't be "
			"made or activated), \"unavailable\" (this build has no such plugin) or \"noDevice\" (no audio device is "
			"open). A command reports the status as of the command; plugin.changed announces it when it changes.";
		const auto with = [this](Json (*handler)(Project&, CommandContext&, const SlotStatus&))
		{
			return [this, handler](Project& project, CommandContext& context)
			{ return handler(project, context, m_slotStatus); };
		};
		// plugin.insert also needs the plugin manager, for what the selectors offer.
		const plugins::PluginManager& manager = engine.pluginManager();

		add(engine,
			{"plugin.insert", 1,
				"Puts a plugin into a slot of a channel with audio (not a MIDI channel), at index or else below the "
				"others; the slot at the index and those below it move down. A channel has at most 16 slots. The "
				"audio passes through the slots from top to bottom before the fader. plugin is a built-in effect, "
				"\"builtin:<id>\" with an id from processor.list that isn't an instrument; plugins of other formats "
				"come with the plugin scan. The plugin must be one the selectors offer: not hidden "
				"(plugins.setHidden) and in its kind's active collection (plugins.collectionActivate). The plugin "
				"starts with its parameters at their defaults, active and not "
				"bypassed. Emits plugin.added with the slot. Returns the slot. " +
					slotText,
				objectSchema({{"channel", idSchema}, {"plugin", {{"type", "string"}}}, {"index", indexSchema}},
					{"channel", "plugin"}),
				slotResult, false},
			[this, &manager](Project& project, CommandContext& context)
			{ return insertPlugin(project, context, m_slotStatus, manager); });
		add(engine,
			{"plugin.remove", 1,
				"Removes a slot and its plugin; the slots below it move up. Emits plugin.removed with the slot's id. "
				"Undo puts the plugin back with its parameters.",
				objectSchema({{"slot", idSchema}}, {"slot"}), {{"type", "object"}}, false},
			removePlugin);
		add(engine,
			{"plugin.move", 1,
				"Moves a slot to index on its channel or on another channel with audio (channel); the index counts the "
				"slots without the moved one. The plugin keeps its parameters; the automation lanes of its parameters "
				"are removed when it moves to another channel. Emits channel.changed with the channel's new order of "
				"slots; a move to another channel emits it for both channels, then plugin.changed with the slot and "
				"automationLane.removed for its lanes, in the order undo and redo do. Returns the slot.",
				objectSchema({{"slot", idSchema}, {"channel", idSchema}, {"index", indexSchema}}, {"slot", "index"}),
				slotResult, false},
			with(movePlugin));
		add(engine,
			{"plugin.set", 1,
				"Changes a slot: bypass lets the audio pass the plugin unchanged while the plugin keeps processing, so "
				"switching it doesn't click; the audio is delayed by the plugin's latency, so bypassing never shifts "
				"timing. active false deactivates the plugin, which stays in its slot, and the audio passes it "
				"unchanged. split treats the plugin's stereo output as two mono ones (#638): left and right give the "
				"mono channels its left and right side are routed to, each through a channel-mapped connection into "
				"that channel before its inserts, so that channel's track has its own effects, routing and pan for "
				"that side; while it is set, the slot's own channel gets no audio from it, and both sides may go to "
				"the same channel, which then carries their sum. The destinations must be mono channels with audio, "
				"and routing to them must not close a loop. split null turns it off, and the slot's own stereo output "
				"plays on its channel again. On a channel in a link group that links the inserts (linkGroup.add), the "
				"switches given go on to the same slot of the other channels, whatever plugin is in it, unless linked "
				"is false (reference manual p. 460); the split stays the slot's own. sideChain gives the sources of "
				"the "
				"plugin's side-chain inputs, each a send from a channel into the side-chain input named by its index "
				"(0 "
				"for the first), at a level in dB, before or after that channel's fader. A channel that would come "
				"back "
				"to the slot's channel through other routing is refused as a loop, and so is a MIDI channel or a level "
				"outside the fader's range. sideChain null or an empty array turns side-chaining off. Emits "
				"plugin.changed with the slot, and for every slot it passed the change on to. Returns the slot.",
				objectSchema(
					{{"slot", idSchema}, {"bypass", {{"type", "boolean"}}}, {"active", {{"type", "boolean"}}},
						{"linked", {{"type", "boolean"}}},
						{"split",
							{{"type", {"object", "null"}}, {"properties", {{"left", idSchema}, {"right", idSchema}}},
								{"required", {"left", "right"}}, {"additionalProperties", false}}},
						{"sideChain",
							{{"type", {"array", "null"}},
								{"items",
									{{"type", "object"},
										{"properties",
											{{"input", {{"type", "integer"}, {"minimum", 0}}}, {"channel", idSchema},
												{"level", {{"type", "number"}}}, {"preFader", {{"type", "boolean"}}}}},
										{"required", {"channel"}}, {"additionalProperties", false}}}}}},
					{"slot"}),
				slotResult, false},
			with(setPlugin));
		add(engine,
			{"plugin.list", 1, "The slots of a channel with audio, from top to bottom. " + slotText,
				objectSchema({{"channel", idSchema}}, {"channel"}),
				{{"type", "object"}, {"properties", {{"slots", {{"type", "array"}}}}}, {"required", {"slots"}}}, true},
			with(listPlugins));
		add(engine,
			{"plugin.get", 1, "One slot. " + slotText, objectSchema({{"slot", idSchema}}, {"slot"}), slotResult, true},
			with(getPlugin));
	}
}
