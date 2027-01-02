// SPDX-License-Identifier: GPL-3.0-or-later
// Plugin slots (#282): plugin.insert, plugin.remove, plugin.move, plugin.copy and plugin.set change the plugins in the
// slots of a channel or a top-level bus (#2911), each as one undo step that changes nothing if it fails
// (ProjectModel::add); plugin.list and plugin.get read them. The engine makes and runs the plugins from the render
// snapshot.
#include "engine/audio/externaleffects.h"
#include "engine/audio/externalinstruments.h"
#include "engine/document/channelsettings.h"
#include "engine/document/document.h"
#include "engine/document/editorsettings.h"
#include "engine/document/extensions.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "engine/media/png.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/plugins/pluginslot.h"
#include "engine/processors/builtin.h"
#include "engine/processors/builtinplugin.h"
#include "platform/files.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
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

		// Releases a load's rescan hold when its job's work ends, whether its finish command ran or it failed.
		struct LoadHoldRelease
		{
			plugins::SlotInstances::LoadHold& hold;
			~LoadHoldRelease() { hold.release(); }
		};

		// What a job that saves or loads a plugin's settings waits for, which its turn started.
		struct SettingsStart
		{
			bool first = false; // plugin.compare: the slot has no banks yet
			plugins::SlotInstances::PendingSave saved;
			plugins::SlotInstances::PendingLoad loaded;
		};

		class NullHost final : public plugin::Host
		{
		public:
			void requestRestart() override {}
			void requestProcess() override {}
			void requestCallback() override {}
			void* extension(std::string_view /*id*/) override { return nullptr; }
		};

		// Stands for the settings clipboard among the slots that jobs take turns with; no object has this id.
		constexpr ObjectId g_clipboardTurn = 0;

		// What a job loads into a slot's plugin, chosen when its turn comes.
		struct SettingsChoice
		{
			std::function<bool(plugins::PluginSlot&)> load;
			std::string failure;  // the job's error if the plugin refuses it
			std::string identity; // the preset it makes the slot's current one; empty for none
		};

		// Lets the next job that saves or loads the slots' settings begin, however this one ends.
		struct TurnEnd
		{
			std::promise<void>& over;
			~TurnEnd() { over.set_value(); }
		};

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		Json enumSchema(std::initializer_list<const char*> values)
		{
			Json list = Json::array();
			for (const char* value : values)
				list.push_back(value);
			return {{"type", "string"}, {"enum", std::move(list)}};
		}

		Json arraySchema(Json items)
		{
			return {{"type", "array"}, {"items", std::move(items)}};
		}

		// The slots of what a command's channel names: a channel with audio or a top-level bus.
		template <typename AnyProject> auto slotsOn(AnyProject& project, ObjectId id)
		{
			const auto chain = insertChain(project, id);
			if (!chain)
			{
				require(!isBus(project, id), "only channels and top-level busses have plugin slots");
				require(project.channels.count(id) != 0, "no channel " + std::to_string(id));
				throw CommandError("a MIDI channel has no plugin slots");
			}
			return chain;
		}

		Slot& findSlot(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("slot").get<ObjectId>();
			const auto found = project.slots.find(id);
			require(found != project.slots.end(), "no slot " + std::to_string(id));
			return found->second;
		}

		// What an editor command acts on: a channel's insert slot, or a hosted instrument slot, whose channel's id is
		// the slot (#73).
		struct EditorSlot
		{
			ObjectId slot = 0;
			std::string plugin;
		};

		EditorSlot findEditorSlot(const Project& project, const Json& parameters)
		{
			const auto id = parameters.at("slot").get<ObjectId>();
			if (const auto slot = project.slots.find(id); slot != project.slots.end())
				return {id, slot->second.plugin};
			const auto channel = project.channels.find(id);
			require(channel != project.channels.end(), "no slot " + std::to_string(id));
			const auto track = project.trackById.find(channel->second.track);
			require(track != project.trackById.end() && hostsInstrument(track->second.type) &&
					!channel->second.instrument.empty() &&
					processors::findBuiltin(channel->second.instrument) == nullptr &&
					isPluginId(channel->second.instrument),
				"channel " + std::to_string(id) + " has no hosted instrument");
			return {id, channel->second.instrument};
		}

		// The plugin whose editors a command is about: the one it names, or that of the slot.
		std::string editorPlugin(const Project& project, const Json& parameters)
		{
			require(parameters.contains("slot") != parameters.contains("plugin"), "give a slot or a plugin");
			if (parameters.contains("slot"))
				return findEditorSlot(project, parameters).plugin;
			auto plugin = parameters.at("plugin").get<std::string>();
			require(isPluginId(plugin), "plugin must be a plugin id");
			return plugin;
		}

		using SlotStatus = std::function<std::string(ObjectId)>;

		Json describe(const Project& project, const Slot& slot, const SlotStatus& status)
		{
			Json json = toJson(slot);
			json.erase("state"); // only files need them
			json.erase("otherState");
			const ConstInsertChain chain = insertChain(project, slot.channel);
			const size_t index = chain.indexOf(slot.id);
			json["index"] = index;
			json["preFader"] = index < *chain.preFaderSlots;
			json["status"] = status ? status(slot.id) : "noDevice";
			return json;
		}

		void requireIndex(int64_t index, size_t size)
		{
			require(
				index >= 0 && index <= static_cast<int64_t>(size), "index must be from 0 to " + std::to_string(size));
		}

		void requireRoom(const std::vector<ObjectId>& slots)
		{
			require(slots.size() < g_maxSlots, "a channel has at most " + std::to_string(g_maxSlots) + " plugin slots");
		}

		// What the plugin manager knows of a plugin that plugin.insert can put into a slot: a built-in effect or one
		// the scan found (#66, #282).
		struct KnownPlugin
		{
			std::string name;
			std::string kind;
			bool builtin = false;
		};

		KnownPlugin knownPlugin(const std::string& plugin, const plugins::PluginManager& manager)
		{
			const Json entry = manager.entry(plugin);
			require(!entry.is_null(), "no plugin " + plugin);
			return KnownPlugin{entry.at("name").get<std::string>(), entry.at("kind").get<std::string>(),
				processors::findBuiltinPlugin(plugin) != nullptr};
		}

		Json insertPlugin(Project& project, CommandContext& context, const SlotStatus& status, const Engine& engine,
			const plugins::PluginManager& manager, const plugins::HostManager& hosts)
		{
			const Json& parameters = context.parameters();
			const auto owner = parameters.at("channel").get<ObjectId>();
			std::vector<ObjectId>& slots = *slotsOn(project, owner).slots;
			const auto plugin = parameters.at("plugin").get<std::string>();
			const std::optional<std::string> external = externalEffectName(plugin);
			if (external)
				require(engine.setting("audio.externalEffects").contains(*external),
					"there is no external effect " + *external);
			const KnownPlugin known = external ? KnownPlugin{*external, "effect", false} : knownPlugin(plugin, manager);
			require(known.kind != "instrument", plugin + " is an instrument, not an effect");
			require(known.kind == "effect", plugin + " is not an effect");
			if (!known.builtin && !external)
				require(!hosts.deactivated(), "third-party plugins are deactivated: GNUbase started in safe mode");
			// The selectors only offer plugins that are neither hidden nor outside their kind's active collection.
			require(!manager.hidden(plugin), plugin + " is hidden");
			require(external || manager.inActiveCollection(plugin), plugin + " is not in the active collection");
			requireRoom(slots);
			const auto index = parameters.value("index", static_cast<int64_t>(slots.size()));
			requireIndex(index, slots.size());

			Slot slot;
			slot.id = project.newId();
			slot.channel = owner;
			slot.plugin = plugin;
			slot.name = known.name;
			slot.state = ProjectModel::defaultPluginState(engine, plugin);
			slots.insert(slots.begin() + index, slot.id);
			const ObjectId id = slot.id;
			project.slots[id] = std::move(slot);
			announceSlotOwner(project, context, owner);
			Json described = describe(project, project.slots.at(id), status);
			context.emit("plugin.added", {{"slot", described}});
			return {{"slot", std::move(described)}};
		}

		Json removePlugin(Project& project, CommandContext& context)
		{
			const Slot& slot = findSlot(project, context.parameters());
			const ObjectId id = slot.id;
			const ObjectId owner = slot.channel;
			std::vector<ObjectId>& slots = *slotsOn(project, owner).slots;
			slots.erase(std::find(slots.begin(), slots.end(), id));
			project.slots.erase(id);
			removePluginAutomation(project, context, id);
			disconnectSideChain(project, context, id);
			announceSlotOwner(project, context, owner);
			context.emit("plugin.removed", {{"slot", id}});
			return Json::object();
		}

		Json movePlugin(Project& project, CommandContext& context, const SlotStatus& status)
		{
			const Json& parameters = context.parameters();
			Slot& slot = findSlot(project, parameters);
			const ObjectId from = slot.channel;
			const ObjectId to = parameters.value("channel", from);
			std::vector<ObjectId>& left = *slotsOn(project, from).slots;
			std::vector<ObjectId>& entered = *slotsOn(project, to).slots;
			// The index counts the slots without the moved one.
			if (to != from)
				requireRoom(entered);
			const auto index = parameters.at("index").get<int64_t>();
			requireIndex(index, entered.size() - (to == from ? 1 : 0));

			left.erase(std::find(left.begin(), left.end(), slot.id));
			entered.insert(entered.begin() + index, slot.id);
			slot.channel = to;
			// As undo and redo announce it (ProjectModel): the channels by id; for another channel then the slot and
			// the automation lanes that stay behind. Within its channel only the order changes, which the channel has.
			if (to == from)
			{
				Json described = describe(project, slot, status);
				announceSlotOwner(project, context, from);
				return {{"slot", std::move(described)}};
			}
			// Side-chain connections are kept when an effect moves within its channel, and lost when it moves to
			// another one (reference manual p. 558). So is a split output that can't go on from there.
			slot.clearSideChain();
			disconnectSideChain(project, context, slot.id);
			if (slot.splitLeft != 0 &&
				(isBus(project, to) || routingLoops(project, to, slot.splitLeft) ||
					routingLoops(project, to, slot.splitRight)))
			{
				slot.splitLeft = 0;
				slot.splitRight = 0;
			}
			Json described = describe(project, slot, status);
			for (const Bus& bus : project.busses)
				if (bus.id == from || bus.id == to)
					announceSlotOwner(project, context, bus.id);
			for (const ObjectId id : {std::min(from, to), std::max(from, to)})
				if (project.channels.count(id) != 0)
					announceSlotOwner(project, context, id);
			context.emit("plugin.changed", {{"slot", described}});
			removePluginAutomation(project, context, slot.id);
			return {{"slot", std::move(described)}};
		}

		// Puts a copy of a slot at an index of a channel or bus, with what its hosted plugin holds now (states). Like a
		// pasted channel's slots (replaceSlots) it has no split output and no side-chain connections.
		Json copyPlugin(Project& project, CommandContext& context, const SlotStatus& status,
			const std::function<plugins::SlotInstances::LiveStates(ObjectId slot)>& states)
		{
			const Json& parameters = context.parameters();
			Slot copy = findSlot(project, parameters);
			const ObjectId to = parameters.value("channel", copy.channel);
			std::vector<ObjectId>& slots = *slotsOn(project, to).slots;
			requireRoom(slots);
			const auto index = parameters.at("index").get<int64_t>();
			requireIndex(index, slots.size());
			const plugins::SlotInstances::LiveStates live = states(copy.id);
			if (const auto state = live.find(copy.id); state != live.end())
				state->second.store(copy.plugin, copy.state, copy.parameters);
			copy.id = project.newId();
			copy.channel = to;
			copy.splitLeft = 0;
			copy.splitRight = 0;
			copy.clearSideChain();
			const ObjectId id = copy.id;
			slots.insert(slots.begin() + index, id);
			project.slots[id] = std::move(copy);
			announceSlotOwner(project, context, to);
			Json described = describe(project, project.slots.at(id), status);
			context.emit("plugin.added", {{"slot", described}});
			return {{"slot", std::move(described)}};
		}

		// A channel that hosts a plugin instrument, whose slot has the channel's id (#73).
		bool isHostedInstrument(const Channel& channel)
		{
			return !channel.instrument.empty() && processors::findBuiltin(channel.instrument) == nullptr &&
				isPluginId(channel.instrument);
		}

		const Channel* hostedInstrumentChannel(const Project& project, ObjectId id)
		{
			const auto found = project.channels.find(id);
			if (found == project.channels.end() || !isHostedInstrument(found->second))
				return nullptr;
			const auto track = project.trackById.find(found->second.track);
			return track != project.trackById.end() && hostsInstrument(track->second.type) ? &found->second : nullptr;
		}

		Channel* hostedInstrumentChannel(Project& project, ObjectId id)
		{
			return const_cast<Channel*>(hostedInstrumentChannel(static_cast<const Project&>(project), id));
		}

		// A channel that hosts a plugin instrument, whose side-chain sources instrument.setSideChain changes.
		Channel& hostedInstrumentChannel(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("channel").get<ObjectId>();
			require(project.channels.count(id) != 0, "no channel " + std::to_string(id));
			Channel* channel = hostedInstrumentChannel(project, id);
			require(channel != nullptr, "channel " + std::to_string(id) + " plays no hosted instrument");
			return *channel;
		}

		// A slot that plugin presets can address: an insert slot, or a hosted instrument slot, which has its channel's
		// id (#73).
		struct PresetSlot
		{
			ObjectId id = 0;
			ObjectId channel = 0;
			std::string plugin;
			bool instrument = false;
		};

		PresetSlot presetSlot(const Project& project, ObjectId id)
		{
			if (const auto found = project.slots.find(id); found != project.slots.end())
				return {found->second.id, found->second.channel, found->second.plugin, false};
			if (const Channel* channel = hostedInstrumentChannel(project, id); channel != nullptr)
				return {channel->id, channel->id, channel->instrument, true};
			throw CommandError("no slot " + std::to_string(id));
		}

		PresetSlot presetSlot(const Project& project, const Json& parameters)
		{
			return presetSlot(project, parameters.at("slot").get<ObjectId>());
		}

		// Both kinds of plugin slot keep their active settings and a second bank in the document.
		struct SettingsBanks
		{
			using State = std::shared_ptr<const std::vector<uint8_t>>;
			using Values = std::map<uint32_t, double>;
			State& state;
			Values& parameters;
			State& otherState;
			std::optional<Values>& otherParameters;
			bool& settingsB;
		};

		SettingsBanks settingsBanks(Project& project, ObjectId id, bool instrument)
		{
			if (instrument)
			{
				Channel& channel = project.channels.at(id);
				return {channel.instrumentState, channel.instrumentParameters, channel.otherInstrumentState,
					channel.otherParameters, channel.settingsB};
			}
			Slot& slot = project.slots.at(id);
			return {slot.state, slot.parameters, slot.otherState, slot.otherParameters, slot.settingsB};
		}

		// The return that plays an output of the instrument on a channel, or none.
		const Channel* outputReturn(const Project& project, const InstrumentOutput& output)
		{
			const auto found = std::find_if(project.channels.begin(), project.channels.end(),
				[&output](const auto& entry) { return entry.second.instrumentOutput == output; });
			return found != project.channels.end() ? &found->second : nullptr;
		}

		// The strip that a command's channel names: a bus's, or a channel's with audio.
		struct NamedStrip
		{
			Channel* channel; // or null for a bus's
			Bus* bus;
			ChannelSections& sections;
			std::vector<SideChainSource>& sideChain;
		};
		NamedStrip namedStrip(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("channel").get<ObjectId>();
			for (Bus& bus : project.busses)
				if (bus.id == id)
					return {nullptr, &bus, bus.sections, bus.stripSideChain};
			const auto found = project.channels.find(id);
			require(found != project.channels.end(), "no channel or bus " + std::to_string(id));
			Channel& channel = found->second;
			require(channel.format != ChannelFormat::None, "channel " + std::to_string(id) + " has no audio");
			return {&channel, nullptr, channel.sections, channel.stripSideChain};
		}

		// The side-chain sources a command gives, checked against the project as it is: a channel with audio, a level
		// in the fader's range and no loop back from target, the slot or the instrument's channel.
		std::vector<SideChainSource> sideChainSources(
			const Project& project, ObjectId target, const Json& sideChain, const char* what)
		{
			std::vector<SideChainSource> sources;
			if (sideChain.is_null())
				return sources;
			require(sideChain.is_array(), "sideChain must be an array or null");
			require(sideChain.size() <= g_maxSideChainSources,
				std::string("a ") + what + " has at most " + std::to_string(g_maxSideChainSources) +
					" side-chain sources");
			for (const Json& item : sideChain)
			{
				SideChainSource source;
				source.input = item.value("input", 0U);
				source.channel = item.at("channel").get<ObjectId>();
				source.level = item.value("level", 0.0);
				source.preFader = item.value("preFader", false);
				source.enabled = item.value("enabled", true);
				require(source.input < g_maxSideChainInputs,
					"a side-chain input index must be below " + std::to_string(g_maxSideChainInputs));
				const auto channel = project.channels.find(source.channel);
				require(channel != project.channels.end(),
					"no channel " + std::to_string(source.channel) + " for a side-chain source");
				require(channel->second.format != ChannelFormat::None, "a MIDI channel cannot be a side-chain source");
				require(source.level >= g_minChannelVolume && source.level <= project.maxVolume,
					"a side-chain level must be from " + std::to_string(g_minChannelVolume) + " to " +
						std::to_string(project.maxVolume) + " dB");
				require(!routingLoops(project, source.channel, target),
					"a side-chain from channel " + std::to_string(source.channel) + " would make a loop");
				sources.push_back(source);
			}
			return sources;
		}

		// Keep each configured connection as a separate row, including inactive sends and direct routes.
		// strip: to the inputs of the channel's strip, not to those of a plugin.
		Json sideChainRoutes(
			const Project& project, ObjectId slot, const std::vector<SideChainSource>& sources, bool strip = false)
		{
			Json routes = Json::array();
			for (size_t index = 0; index < sources.size(); ++index)
			{
				const SideChainSource& source = sources[index];
				routes.push_back(
					{{"type", "source"}, {"input", source.input}, {"channel", source.channel}, {"index", index},
						{"enabled", source.enabled}, {"level", source.level}, {"preFader", source.preFader}});
			}
			for (const auto& [id, channel] : project.channels)
			{
				if (channel.format == ChannelFormat::None)
					continue;
				const auto add = [&routes, strip, sourceId = id](
									 const char* type, uint32_t input, size_t index, bool enabled)
				{
					if ((input >= g_stripSideChainInput) != strip)
						return false;
					routes.push_back({{"type", type}, {"input", strip ? input - g_stripSideChainInput : input},
						{"channel", sourceId}, {"index", index}, {"enabled", enabled}});
					return true;
				};
				const std::array<uint32_t, g_maxDirectRoutes>& inputs = channel.directRouting.sideChainInputs;
				if (channel.output == slot)
					add("output", inputs[0], 0, (channel.directRouting.actives & 1u) != 0);
				for (size_t i = 0; i < channel.directRouting.destinations.size(); ++i)
					if (channel.directRouting.destinations[i] == slot)
						add("directRoute", inputs[i + 1], i + 1,
							(channel.directRouting.actives & (1u << (i + 1))) != 0);
				for (size_t i = 0; i < channel.sends.size(); ++i)
					if (const Send& send = channel.sends[i];
						send.destination == slot && add("send", send.sideChainInput, i, send.on))
						routes.back().update({{"level", send.level}, {"preFader", send.preFader}});
			}
			return routes;
		}

		// channel.setSideChain.
		Json setStripSideChain(Project& project, CommandContext& context)
		{
			const NamedStrip strip = namedStrip(project, context.parameters());
			const ObjectId id = strip.bus != nullptr ? strip.bus->id : strip.channel->id;
			std::vector<SideChainSource> sources =
				sideChainSources(project, id, context.parameters().at("sideChain"), "channel strip");
			for (const SideChainSource& source : sources)
				require(source.input < g_stripSideChains.size(), "a channel strip has the side-chain inputs 0 to 2");
			strip.sideChain = std::move(sources);
			const char* const kind = strip.bus != nullptr ? "bus" : "channel";
			Json described = strip.bus != nullptr ? toJson(*strip.bus) : toJson(*strip.channel);
			context.emit(strip.bus != nullptr ? "bus.changed" : "channel.changed", {{kind, described}});
			return Json{{kind, std::move(described)}};
		}

		// channel.sideChainRouting.
		Json stripSideChainRouting(Project& project, CommandContext& context)
		{
			const NamedStrip strip = namedStrip(project, context.parameters());
			const StripModules& modules = strip.sections.modules;
			const std::array<double, g_stripSideChains.size()> on = {
				modules.gateSideChain, modules.compressorSideChain, modules.toolsSideChain};
			Json inputs = Json::array();
			for (size_t i = 0; i < on.size(); ++i)
				inputs.push_back({{"input", i}, {"name", g_stripSideChains.at(i)}, {"enabled", on.at(i) >= 0.5}});
			return Json{{"inputs", std::move(inputs)},
				{"routes",
					sideChainRoutes(
						project, context.parameters().at("channel").get<ObjectId>(), strip.sideChain, true)}};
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
			if (parameters.contains("sideChainEnabled"))
				slot.sideChainEnabled = parameters.at("sideChainEnabled").get<bool>();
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
					require(!isBus(project, slot.channel), "a slot on a bus can't split its output");
					require(split.contains("left") || split.contains("right"), "split needs left, right or both");
					require(slot.splitLeft != 0 || (split.contains("left") && split.contains("right")),
						"slot " + std::to_string(slot.id) + "'s output isn't split: give both left and right");
					const ObjectId left = split.value("left", slot.splitLeft);
					const ObjectId right = split.value("right", slot.splitRight);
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
				slot.sideChain = sideChainSources(project, slot.id, parameters.at("sideChain"), "slot");
			// The inserts link at the slot level (reference manual p. 460): the switches the parameters give go on
			// to the same slot of the linked channels, whatever plugin is in it; other slots are unaffected.
			if (parameters.value("linked", true))
			{
				const size_t index = insertChain(project, slot.channel).indexOf(slot.id);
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
			Json described = describe(project, slot, status);
			context.emit("plugin.changed", {{"slot", described}});
			return {{"slot", std::move(described)}};
		}

		Json listPlugins(Project& project, CommandContext& context, const SlotStatus& status)
		{
			const InsertChain chain = slotsOn(project, context.parameters().at("channel").get<ObjectId>());
			Json slots = Json::array();
			for (const ObjectId id : *chain.slots)
				slots.push_back(describe(project, project.slots.at(id), status));
			return {{"slots", std::move(slots)}};
		}

		Json getPlugin(Project& project, CommandContext& context, const SlotStatus& status)
		{
			return {{"slot", describe(project, findSlot(project, context.parameters()), status)}};
		}

		const char* presetExtension(const std::string& plugin)
		{
			const size_t colon = plugin.find(':');
			const std::string_view format =
				colon == std::string::npos ? std::string_view(plugin) : std::string_view(plugin).substr(0, colon);
			if (format == "vst3")
				return ".vstpreset";
			if (format == "clap")
				return ".clap-preset";
			if (format == "au")
				return ".aupreset";
			if (format == "fst" || format == "vst2")
				return ".fxp";
			return ".state";
		}

		constexpr const char* g_defaultPresetsKey = "plugins.defaultPresets";
		constexpr const char* g_presetFavoritesKey = "plugins.presetFavorites";

		struct PresetRef
		{
			std::string source;
			std::string name;
			std::string location;
			std::string key;
		};

		bool samePresetRef(const PresetRef& one, const PresetRef& other)
		{
			if (one.source != other.source)
				return false;
			if (one.source == "user")
				return one.name == other.name;
			if (!one.location.empty() || !one.key.empty() || !other.location.empty() || !other.key.empty())
				return one.location == other.location && one.key == other.key;
			return one.name == other.name;
		}

		PresetRef presetRefFromJson(const Json& entry)
		{
			return {entry.value("source", std::string()), entry.value("name", std::string()),
				entry.value("location", std::string()), entry.value("key", std::string())};
		}

		std::optional<bool> presetFavoriteOverride(
			const Engine& engine, const std::string& plugin, const PresetRef& ref)
		{
			const Json& all = engine.setting(g_presetFavoritesKey);
			if (!all.is_object())
				return {};
			const auto found = all.find(plugin);
			if (found == all.end() || !found->is_array())
				return {};
			for (const Json& entry : *found)
				if (entry.is_object() && samePresetRef(ref, presetRefFromJson(entry)))
					return entry.value("favorite", false);
			return {};
		}

		bool presetIsFavorite(
			const Engine& engine, const std::string& plugin, const PresetRef& ref, bool pluginFavorite)
		{
			if (const std::optional<bool> mark = presetFavoriteOverride(engine, plugin, ref))
				return *mark;
			return pluginFavorite;
		}

		Json withoutPresetFavorites(Json all, const std::string& plugin, const PresetRef& ref)
		{
			if (!all.is_object())
				return Json::object();
			const auto found = all.find(plugin);
			if (found == all.end() || !found->is_array())
				return all;
			Json kept = Json::array();
			for (const Json& entry : *found)
				if (!entry.is_object() || !samePresetRef(ref, presetRefFromJson(entry)))
					kept.push_back(entry);
			if (kept.empty())
				all.erase(plugin);
			else
				all[plugin] = std::move(kept);
			return all;
		}

		Json renamePresetFavorites(Json all, const std::string& plugin, const PresetRef& from, const PresetRef& to)
		{
			if (!all.is_object())
				return Json::object();
			const auto found = all.find(plugin);
			if (found == all.end() || !found->is_array())
				return all;
			Json changed = Json::array();
			for (const Json& entry : *found)
			{
				if (!entry.is_object() || !samePresetRef(from, presetRefFromJson(entry)))
				{
					changed.push_back(entry);
					continue;
				}
				Json updated = entry;
				updated["name"] = to.name;
				updated["location"] = to.location;
				changed.push_back(std::move(updated));
			}
			all[plugin] = std::move(changed);
			return all;
		}

		Json withPresetFavorite(Json all, const std::string& plugin, const PresetRef& ref, bool favorite)
		{
			if (!all.is_object())
				all = Json::object();
			all = withoutPresetFavorites(std::move(all), plugin, ref);
			Json list = Json::array();
			if (const auto found = all.find(plugin); found != all.end() && found->is_array())
				list = *found;
			list.push_back({{"source", ref.source}, {"name", ref.name}, {"location", ref.location}, {"key", ref.key},
				{"favorite", favorite}});
			all[plugin] = std::move(list);
			return all;
		}

		std::filesystem::path presetFolder(const Engine& engine, const std::string& plugin)
		{
			return engine.settingsDirectory() / "Plugin Presets" / safeFileName(plugin);
		}

		constexpr std::array<const char*, 7> g_presetAttributes = {
			"category", "subCategory", "style", "subStyle", "character", "author", "comment"};

		Json presetAttributesSchema()
		{
			Json properties = Json::object();
			for (const char* attribute : g_presetAttributes)
				properties[attribute] = {{"type", "string"}};
			return objectSchema(std::move(properties));
		}

		std::filesystem::path presetAttributesFile(const std::filesystem::path& folder)
		{
			return folder / "Preset Attributes.json";
		}

		Json readPresetAttributes(const std::filesystem::path& file)
		{
			const std::optional<std::string> text = files::readFile(file);
			const Json attributes = text ? Json::parse(*text, nullptr, false) : Json::object();
			return attributes.is_object() ? attributes : Json::object();
		}

		Json presetAttributes(const Engine& engine, const std::string& plugin)
		{
			if (engine.settingsDirectory().empty())
				return Json::object();
			return readPresetAttributes(presetAttributesFile(presetFolder(engine, plugin)));
		}

		void setPresetAttributes(const std::filesystem::path& file, const std::string& name, const Json& attributes)
		{
			Json all = readPresetAttributes(file);
			if (attributes.empty() && !all.contains(name))
				return;
			if (attributes.empty())
				all.erase(name);
			else
				all[name] = attributes;
			files::writeAtomically(file, all.dump(1, '\t'));
		}

		void setPresetAttributes(
			const Engine& engine, const std::string& plugin, const std::string& name, const Json& attributes)
		{
			setPresetAttributes(presetAttributesFile(presetFolder(engine, plugin)), name, attributes);
		}

		std::filesystem::path presetFile(const Engine& engine, const std::string& plugin, const std::string& name)
		{
			const std::string problem = fileNameProblem(name);
			require(problem.empty(), problem);
			require(!engine.settingsDirectory().empty(), "there is no settings folder to keep plugin presets in");
			return presetFolder(engine, plugin) / std::filesystem::u8path(name + presetExtension(plugin));
		}

		// The preset file a plugin's default preset names, or empty when the plugin has none or its name isn't valid.
		std::filesystem::path defaultPresetFile(const Engine& engine, const std::string& plugin)
		{
			if (engine.settingsDirectory().empty())
				return {};
			const Json& defaults = engine.setting(g_defaultPresetsKey);
			if (!defaults.is_object())
				return {};
			const auto found = defaults.find(plugin);
			if (found == defaults.end() || !found->is_string())
				return {};
			const std::string name = found->get<std::string>();
			if (name.empty() || !fileNameProblem(name).empty())
				return {};
			return presetFolder(engine, plugin) / std::filesystem::u8path(name + presetExtension(plugin));
		}

		std::string lowerAscii(std::string text)
		{
			std::transform(text.begin(), text.end(), text.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return text;
		}

		Json presetJson(const plugin::PresetInfo& preset, const char* source)
		{
			return {{"name", preset.name}, {"location", preset.location}, {"key", preset.key},
				{"category", preset.category}, {"source", source},
				{"factory", (preset.flags & plugin::PresetInfo::Factory) != 0},
				{"user", (preset.flags & plugin::PresetInfo::User) != 0},
				{"favorite", (preset.flags & plugin::PresetInfo::Favorite) != 0}, {"default", false},
				{"attributes", Json::object()}};
		}

		std::vector<std::filesystem::path> userPresetFiles(const Engine& engine, const std::string& plugin)
		{
			std::vector<std::filesystem::path> files;
			if (engine.settingsDirectory().empty())
				return files;
			const std::string extension = lowerAscii(presetExtension(plugin));
			std::error_code error;
			for (const std::filesystem::directory_entry& entry :
				std::filesystem::directory_iterator(presetFolder(engine, plugin), error))
			{
				if (error)
					break;
				std::error_code fileError;
				if (!entry.is_regular_file(fileError) || fileError ||
					lowerAscii(entry.path().extension().u8string()) != extension)
					continue;
				files.push_back(entry.path());
			}
			std::sort(files.begin(), files.end());
			return files;
		}

		std::vector<uint8_t> readPresetFile(const std::filesystem::path& file, const std::string& name)
		{
			std::error_code error;
			require(std::filesystem::is_regular_file(file, error) && !error, "there is no plugin preset " + name);
			std::ifstream input(file, std::ios::binary);
			require(input.good(), "cannot read plugin preset " + name);
			std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
			return bytes;
		}

		// One preset in the order plugin.presets lists them: the plugin's own, then GNUbase user presets.
		struct PresetStep
		{
			bool user = false;
			plugin::PresetInfo info;
			std::filesystem::path file;
			std::string identity;
		};

		void setDefaultPreset(
			Engine& engine, CommandContext& context, const std::string& plugin, const std::string& name)
		{
			engine.modifySetting(context, g_defaultPresetsKey,
				[&plugin, &name](const Json& current)
				{
					Json defaults = current.is_object() ? current : Json::object();
					defaults[plugin] = name;
					return defaults;
				});
		}

		std::string presetIdentity(const char* source, const plugin::PresetInfo& preset)
		{
			// What loads a preset is its source, location and key; the name only tells presets apart that have neither.
			std::string identity = std::string(source) + '\x1f' + preset.location + '\x1f' + preset.key;
			if (preset.location.empty() && preset.key.empty())
				identity += '\x1f' + preset.name;
			return identity;
		}

		std::vector<PresetStep> presetSteps(
			const Engine& engine, const PresetSlot& slot, const ProjectModel::SlotPresets& presets, bool& pending)
		{
			std::vector<PresetStep> steps;
			const ProjectModel::SlotPresets::List listed =
				presets.list ? presets.list(slot.plugin) : ProjectModel::SlotPresets::List{};
			pending = listed.pending;
			for (const plugin::PresetInfo& preset : listed.presets)
			{
				PresetStep step;
				step.info = preset;
				step.identity = presetIdentity("plugin", preset);
				steps.push_back(std::move(step));
			}
			for (const std::filesystem::path& file : userPresetFiles(engine, slot.plugin))
			{
				PresetStep step;
				step.user = true;
				step.info.name = file.stem().u8string();
				step.info.location = file.u8string();
				step.info.flags = plugin::PresetInfo::User;
				step.file = file;
				step.identity = presetIdentity("user", step.info);
				steps.push_back(std::move(step));
			}
			return steps;
		}

		SettingsChoice pluginPresetChoice(const plugin::PresetInfo& preset)
		{
			return {[preset = preset](plugins::PluginSlot& processor) { return processor.loadPreset(preset); },
				"the plugin cannot load the preset " + preset.name, presetIdentity("plugin", preset)};
		}

		SettingsChoice userPresetChoice(const std::filesystem::path& file, const std::string& name)
		{
			const plugin::PresetInfo preset{name, file.u8string(), {}, {}, plugin::PresetInfo::User};
			return {[file = file, name = name](plugins::PluginSlot& processor)
				{ return processor.loadState(readPresetFile(file, name), plugin::StateContext::Preset); },
				"the plugin cannot load the preset " + name, presetIdentity("user", preset)};
		}

		struct StepState
		{
			std::string plugin;
			std::string identity;
			uint64_t project = 0;
		};

		// What plugin.copySettings keeps for plugin.pasteSettings. Not part of the project or of undo.
		struct PluginSettingsClipboard
		{
			std::string plugin;
			std::vector<uint8_t> state;
		};

		Json pluginParametersJson(const std::vector<plugins::PluginParameter>& parameters)
		{
			Json list = Json::array();
			for (const plugins::PluginParameter& parameter : parameters)
			{
				const plugin::ParamInfo& info = parameter.info;
				list.push_back({{"id", info.id}, {"name", info.name}, {"module", info.module}, {"unit", info.unit},
					{"minimum", info.minimum}, {"maximum", info.maximum}, {"default", info.defaultValue},
					{"stepCount", info.stepCount}, {"stepped", (info.flags & plugin::ParamInfo::Stepped) != 0},
					{"automatable", (info.flags & plugin::ParamInfo::Automatable) != 0},
					{"hidden", (info.flags & plugin::ParamInfo::Hidden) != 0},
					{"readOnly", (info.flags & plugin::ParamInfo::ReadOnly) != 0},
					{"file", (info.flags & plugin::ParamInfo::File) != 0}, {"value", parameter.value},
					{"interpolated", parameter.interpolates}});
			}
			return list;
		}

		PluginParameter pluginParameterFromJson(const Json& item)
		{
			PluginParameter parameter;
			parameter.id = item.at("id").get<uint32_t>();
			parameter.name = item.at("name").get<std::string>();
			parameter.module = item.at("module").get<std::string>();
			parameter.unit = item.at("unit").get<std::string>();
			parameter.minimum = item.at("minimum").get<double>();
			parameter.maximum = item.at("maximum").get<double>();
			parameter.defaultValue = item.at("default").get<double>();
			parameter.stepCount = item.at("stepCount").get<uint32_t>();
			parameter.stepped = item.at("stepped").get<bool>();
			parameter.automatable = item.at("automatable").get<bool>();
			parameter.hidden = item.at("hidden").get<bool>();
			parameter.readOnly = item.at("readOnly").get<bool>();
			parameter.file = item.value("file", false);
			parameter.value = item.at("value").get<double>();
			parameter.interpolates = item.value("interpolated", false);
			parameter.fromPlugin = true;
			const std::string name = "plugin parameter " + std::to_string(parameter.id);
			require(std::isfinite(parameter.minimum) && std::isfinite(parameter.maximum) &&
					std::isfinite(parameter.defaultValue) && std::isfinite(parameter.value),
				name + " must have finite numbers");
			require(parameter.minimum <= parameter.maximum, name + " must have a minimum at most its maximum");
			return parameter;
		}

		std::map<uint32_t, SlotParameterValue> reportedParameterValues(const Project& project, const Slot& slot)
		{
			std::map<uint32_t, SlotParameterValue> values;
			if (const auto reported = project.pluginParameters.find(slot.id);
				reported != project.pluginParameters.end())
				for (const PluginParameter& parameter : reported->second)
					values[parameter.id] = SlotParameterValue{parameter.value, parameter.fromPlugin};
			return values;
		}

		constexpr const char* g_fxChainFolder = "FX Chain Presets";
		constexpr const char* g_fxChainExtension = ".json";
		constexpr int g_fxChainVersion = 1;

		// A channel's insert chain as channel.saveFxChainPreset keeps it and channel.loadFxChainPreset applies it.
		struct FxChainPreset
		{
			std::optional<size_t> preFaderSlots;
			std::vector<Slot> slots;
		};

		std::filesystem::path fxChainPresetFile(const Engine& engine, const std::string& name)
		{
			const std::string problem = fileNameProblem(name);
			require(problem.empty(), problem);
			require(!engine.settingsDirectory().empty(), "there is no settings folder to keep FX chain presets in");
			return engine.settingsDirectory() / g_fxChainFolder / std::filesystem::u8path(name + g_fxChainExtension);
		}

		Json fxChainSlotJson(const Slot& slot)
		{
			Slot copy = slot;
			copy.id = 0;
			copy.channel = 0;
			copy.splitLeft = 0;
			copy.splitRight = 0;
			copy.clearSideChain();
			copy.settingsB = false;
			copy.otherParameters.reset();
			copy.otherState.reset();
			copy.otherValues.clear();
			Json json = toJson(copy);
			json.erase("id");
			json.erase("channel");
			return json;
		}

		FxChainPreset readFxChainPreset(const Engine& engine, const std::string& name)
		{
			const std::filesystem::path file = fxChainPresetFile(engine, name);
			std::error_code error;
			require(std::filesystem::is_regular_file(file, error) && !error, "there is no FX chain preset " + name);
			const std::optional<std::string> text = files::readFile(file);
			if (!text.has_value())
				throw CommandError("cannot read FX chain preset " + name);
			const Json json = Json::parse(*text, nullptr, false);
			require(json.is_object(), "the FX chain preset " + name + " isn't readable");
			require(json.contains("version") && json.at("version").is_number_integer() &&
					json.at("version").get<int64_t>() == g_fxChainVersion,
				"the FX chain preset " + name + " has another version");
			FxChainPreset preset;
			if (json.contains("preFaderSlots"))
			{
				const Json& value = json.at("preFaderSlots");
				require(value.is_number_integer() && value.get<int64_t>() >= 0 &&
						value.get<int64_t>() <= static_cast<int64_t>(g_maxSlots),
					"the FX chain preset " + name + " preFaderSlots must be from 0 to " + std::to_string(g_maxSlots));
				preset.preFaderSlots = static_cast<size_t>(value.get<int64_t>());
			}
			require(json.contains("slots") && json.at("slots").is_array(),
				"the FX chain preset " + name + " slots must be a list");
			const Json& slots = json.at("slots");
			require(slots.size() <= g_maxSlots,
				"the FX chain preset " + name + " has more than " + std::to_string(g_maxSlots) + " slots");
			for (const Json& item : slots)
			{
				require(item.is_object(), "the FX chain preset " + name + " has a slot that isn't an object");
				Json slot = item;
				slot["id"] = 0;
				slot["channel"] = 0;
				try
				{
					preset.slots.push_back(readSlot(slot));
				}
				catch (const std::exception& problem)
				{
					throw CommandError("the FX chain preset " + name + ": " + problem.what());
				}
				Slot& loaded = preset.slots.back();
				loaded.id = 0;
				loaded.channel = 0;
				loaded.splitLeft = 0;
				loaded.splitRight = 0;
				loaded.clearSideChain();
				loaded.settingsB = false;
				loaded.otherParameters.reset();
				loaded.otherState.reset();
				loaded.otherValues.clear();
			}
			return preset;
		}

		Json fxChainPresetsJson(const Engine& engine)
		{
			std::vector<std::filesystem::path> files;
			std::error_code error;
			if (!engine.settingsDirectory().empty())
				for (const std::filesystem::directory_entry& entry :
					std::filesystem::directory_iterator(engine.settingsDirectory() / g_fxChainFolder, error))
					if (entry.path().extension() == g_fxChainExtension && entry.is_regular_file(error))
						files.push_back(entry.path());
			std::sort(files.begin(), files.end());
			Json presets = Json::array();
			for (const std::filesystem::path& file : files)
			{
				const std::string name = file.stem().u8string();
				try
				{
					const FxChainPreset preset = readFxChainPreset(engine, name);
					Json plugins = Json::array();
					for (const Slot& slot : preset.slots)
						plugins.push_back(slot.plugin);
					presets.push_back({{"name", name}, {"file", file.u8string()}, {"plugins", std::move(plugins)}});
				}
				catch (const std::exception&)
				{
					continue; // not a preset GNUbase can read
				}
			}
			return {{"presets", std::move(presets)}};
		}
	}

	Json ProjectModel::describeSlot(const Project& project, ObjectId slot) const
	{
		const auto found = project.slots.find(slot);
		return found != project.slots.end() ? describe(project, found->second, m_slotStatus) : Json();
	}

	std::string ProjectModel::instrumentName(const std::string& plugin) const
	{
		// An external instrument is no plugin the manager knows: it is named by the part of its id after the prefix,
		// also while it isn't set up any more (#1867).
		if (const std::optional<std::string> external = externalInstrumentName(plugin))
			return *external;
		if (std::string name = m_pluginName ? m_pluginName(plugin) : std::string(); !name.empty())
			return name;
		const auto saved = m_project.instrumentNames.find(plugin);
		return saved != m_project.instrumentNames.end() ? saved->second : plugin;
	}

	void ProjectModel::takeLiveSettings(
		Project& project, ObjectId id, const std::shared_ptr<const std::vector<uint8_t>>& state)
	{
		std::map<uint32_t, double>* set = nullptr;
		if (const auto slot = project.slots.find(id); slot != project.slots.end())
		{
			slot->second.state = state;
			set = &slot->second.parameters;
		}
		else if (const auto channel = project.channels.find(id); channel != project.channels.end())
		{
			channel->second.instrumentState = state;
			set = &channel->second.instrumentParameters;
		}
		const auto reported = project.pluginParameters.find(id);
		if (set == nullptr || reported == project.pluginParameters.end())
			return;
		// The set value isn't dropped: a new plugin gets it on top of the state.
		for (const PluginParameter& parameter : reported->second)
			if (const auto value = set->find(parameter.id); value != set->end() && parameter.fromPlugin)
				value->second = parameter.value;
	}

	void ProjectModel::keepLiveSettings(
		Project& project, ObjectId id, std::shared_ptr<const std::vector<uint8_t>> state, bool loaded)
	{
		takeLiveSettings(project, id, state);
		m_liveSettingsLoaded = loaded;
		m_liveSettings.emplace(id, std::move(state));
	}

	void ProjectModel::giveBackLiveSettings()
	{
		if (!m_liveSettings || !m_slotPresets.adoptState || !m_slotPresets.restoreState)
			return;
		const auto& [id, live] = *m_liveSettings;
		if (const auto slot = m_project.slots.find(id); slot != m_project.slots.end())
			m_slotPresets.adoptState(id, slot->second.state);
		else if (const auto channel = m_project.channels.find(id); channel != m_project.channels.end())
			m_slotPresets.adoptState(id, channel->second.instrumentState);
		// Nothing waits for it: the slot's next settings job and saves come after it on the plugin job thread.
		if (m_liveSettingsLoaded)
			m_slotPresets.restoreState(id, live);
	}

	std::shared_ptr<const std::vector<uint8_t>> ProjectModel::defaultPluginState(
		const Engine& engine, const std::string& plugin)
	{
		const std::filesystem::path preset = defaultPresetFile(engine, plugin);
		if (preset.empty())
			return nullptr;
		const std::optional<std::string> bytes = files::readFile(preset);
		if (!bytes.has_value() || bytes->empty())
			return nullptr;
		return std::make_shared<const std::vector<uint8_t>>(bytes->begin(), bytes->end());
	}

	void ProjectModel::registerSlotCommands(Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json countSchema = {{"type", "integer"}, {"minimum", 0}};
		const Json sideChainSchema = {{"type", {"array", "null"}},
			{"items",
				objectSchema({{"input", countSchema}, {"channel", idSchema}, {"level", {{"type", "number"}}},
								 {"preFader", booleanSchema}, {"enabled", booleanSchema}},
					{"channel"})}};
		const Json indexSchema = {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxSlots}};
		const Json slotResult = {
			{"type", "object"}, {"properties", {{"slot", {{"type", "object"}}}}}, {"required", {"slot"}}};
		const Json settingsResult = {
			{"type", "object"}, {"properties", {{"slot", {{"type", "object"}}}, {"channel", {{"type", "object"}}}}}};
		const auto announceSettings = [this](const Project& project, CommandContext& context, const PresetSlot& target)
		{
			if (target.instrument)
			{
				Json channel = toJson(project.channels.at(target.id));
				context.emit("channel.changed", {{"channel", channel}});
				return Json{{"channel", std::move(channel)}};
			}
			Json slot = describeSlot(project, target.id);
			context.emit("plugin.changed", {{"slot", slot}});
			return Json{{"slot", std::move(slot)}};
		};
		const std::string slotText =
			"A slot has its id, channel (the channel or top-level bus it is on), index (0 is the top), preFader "
			"(whether "
			"the preFaderSlots divider of its channel or bus "
			"puts it before the fader; otherwise it is after the fader), plugin, name, bypass, active, the parameters "
			"set on its plugin (see parameter.list), its split (the mono channels its stereo output is routed to, "
			"left and right, absent when off), its sideChain (the sources of its side-chain inputs: each input, "
			"channel, level, preFader and optional enabled, absent when there are no sources), its sideChainEnabled "
			"(the explicit side-chain switch, absent in automatic mode), its A/B settings (settingsB, which bank is "
			"active, and "
			"the inactive bank's otherParameters once the first switch or plugin.applyCompare made it) and the status "
			"of its plugin in "
			"the audio engine: "
			"\"loading\" (being made or "
			"activated, while the audio passes it unchanged), \"active\", \"inactive\", \"failed\" (it couldn't be "
			"made or activated), \"unavailable\" (this build has no such plugin) or \"noDevice\" (no audio device is "
			"open). A command reports the status as of the command; plugin.changed announces it when it changes.";
		const auto with = [this](Json (*handler)(Project&, CommandContext&, const SlotStatus&))
		{
			return [this, handler](Project& project, CommandContext& context)
			{ return handler(project, context, m_slotStatus); };
		};
		// plugin.insert also needs the plugin manager and host manager, for what the selectors offer and safe mode.
		const plugins::PluginManager& manager = engine.pluginManager();
		const plugins::HostManager& hosts = engine.pluginHosts();
		m_pluginName = [&manager](const std::string& plugin)
		{
			const Json entry = manager.entry(plugin);
			return entry.is_null() ? std::string() : entry.at("name").get<std::string>();
		};

		add(engine,
			{"plugin.problems", 1,
				"The plugins of the project that couldn't be loaded on this computer, in slots and as instruments: "
				"each with its slot (a hosted instrument's is its channel's id), channel, track, trackName (for an "
				"top-level bus the bus as channel, track 0 and the bus's name), plugin id, "
				"name, whether it is the track's instrument, its status as the plugin.* commands report it "
				"(\"failed\" or \"unavailable\") and the reason: \"missing\" (this computer doesn't have it, or no "
				"plugin scan found it), \"safeMode\" (GNUbase started without third-party plugins), "
				"\"externalEffect\" (no external effect of that name is set up), \"externalInstrument\" (no external "
				"instrument of that name is set up) or \"failed\" (it couldn't be made or activated), with the error "
				"if there is one. The project keeps such a plugin with its id, state and "
				"automation. settled is false while plugins are still being loaded, a plugin scan may still find one "
				"or the project has plugins but no audio device is open, as plugins load for a device. "
				"plugin.problemsChanged tells when to ask "
				"again: other plugins couldn't be loaded, or all have been tried (settled).",
				objectSchema(Json::object()),
				objectSchema({{"settled", {{"type", "boolean"}}},
								 {"plugins",
									 arraySchema(objectSchema(
										 {{"slot", idSchema}, {"channel", idSchema}, {"track", idSchema},
											 {"trackName", {{"type", "string"}}}, {"plugin", {{"type", "string"}}},
											 {"name", {{"type", "string"}}}, {"instrument", {{"type", "boolean"}}},
											 {"status", enumSchema({"failed", "unavailable"})},
											 {"reason",
												 enumSchema({"missing", "safeMode", "externalEffect",
													 "externalInstrument", "failed"})},
											 {"error", {{"type", "string"}}}},
										 {"slot", "channel", "track", "trackName", "plugin", "name", "instrument",
											 "status", "reason", "error"}))}},
					{"settled", "plugins"}),
				true},
			[this](Project& project, CommandContext&)
			{
				Json result =
					m_pluginProblems ? m_pluginProblems() : Json{{"settled", true}, {"plugins", Json::array()}};
				Json known = Json::array();
				for (Json& each : result.at("plugins"))
				{
					const auto id = each.at("slot").get<ObjectId>();
					const auto slot = project.slots.find(id);
					const bool instrument = slot == project.slots.end();
					const ObjectId owner = instrument ? id : slot->second.channel;
					ObjectId track = 0;
					std::string trackName;
					if (const auto channel = project.channels.find(owner); channel != project.channels.end())
					{
						track = channel->second.track;
						if (const auto found = project.trackById.find(track); found != project.trackById.end())
							trackName = found->second.name;
					}
					else
					{
						const auto bus = std::find_if(project.busses.begin(), project.busses.end(),
							[owner](const Bus& candidate) { return candidate.id == owner; });
						if (bus == project.busses.end())
							continue;
						trackName = bus->name;
					}
					const auto plugin = each.at("plugin").get<std::string>();
					each["channel"] = owner;
					each["track"] = track;
					each["trackName"] = trackName;
					if (instrument)
						each["name"] = instrumentName(plugin);
					else
						each["name"] = slot->second.name.empty() ? plugin : slot->second.name;
					each["instrument"] = instrument;
					known.push_back(std::move(each));
				}
				result["plugins"] = std::move(known);
				return result;
			});
		add(engine,
			{"plugin.insert", 1,
				"Puts a plugin into a slot of a channel with audio (not a MIDI channel) or of a top-level bus "
				"(channel is the bus's id; master effects and input effects, reference manual p. 545), at index or "
				"else below the "
				"others; the slot at the index and those below it move down. A channel has at most 16 slots. The "
				"audio passes through the slots from top to bottom, those before the channel's preFaderSlots divider "
				"before the fader and the others after it. plugin is a built-in effect, "
				"\"builtin:<id>\" with an id from processor.list that isn't an instrument, or an effect of another "
				"format the plugin scan knows (\"<format>:<id>\", see plugins.get), or an external effect "
				"(\"external:<name>\", see externalEffect.add). A plugin must be one the "
				"selectors offer: not hidden (plugins.setHidden) and in its kind's active collection "
				"(plugins.collectionActivate); in the safe mode third-party plugins are refused. The plugin starts "
				"with its parameters at their defaults, active and not "
				"bypassed. Emits channel.changed or bus.changed, then plugin.added with the slot. Returns the slot. " +
					slotText,
				objectSchema({{"channel", idSchema}, {"plugin", {{"type", "string"}}}, {"index", indexSchema}},
					{"channel", "plugin"}),
				slotResult, false},
			[this, &engine, &manager, &hosts](Project& project, CommandContext& context)
			{ return insertPlugin(project, context, m_slotStatus, engine, manager, hosts); });
		add(engine,
			{"plugin.remove", 1,
				"Removes a slot and its plugin; the slots below it move up. Emits plugin.removed with the slot's id. "
				"Undo puts the plugin back with its parameters.",
				objectSchema({{"slot", idSchema}}, {"slot"}), {{"type", "object"}}, false},
			removePlugin);
		add(engine,
			{"plugin.move", 1,
				"Moves a slot to index on its channel or on another channel with audio or top-level bus "
				"(channel); the index counts the "
				"slots without the moved one. The plugin keeps its parameters; the automation lanes of its parameters "
				"and its side-chain connections are removed when it moves to another channel, and so is a split that "
				"would close a loop or be on a bus. Emits channel.changed with the channel's new order of "
				"slots (bus.changed for a bus); a move to another channel emits it for both channels, then "
				"plugin.changed with the slot and "
				"automationLane.removed for its lanes, in the order undo and redo do. Returns the slot.",
				objectSchema({{"slot", idSchema}, {"channel", idSchema}, {"index", indexSchema}}, {"slot", "index"}),
				slotResult, false},
			with(movePlugin));
		add(engine,
			{"plugin.copy", 1,
				"Copies a slot to index on its channel or on another channel with audio or top-level bus "
				"(channel; Copying Insert Effects, reference manual p. 546); the slot at the index and those below it "
				"move down. The copy has the plugin's settings: its parameters, bypass, active and A/B settings, and a "
				"hosted plugin is copied as it is now, with what was changed in its editor. It is independent of the "
				"original, and has no split output, no side-chain connections and no automation. Refuses a MIDI "
				"channel and one with 16 slots. Emits channel.changed or bus.changed, then plugin.added with the new "
				"slot. Returns the new slot.",
				objectSchema({{"slot", idSchema}, {"channel", idSchema}, {"index", indexSchema}}, {"slot", "index"}),
				slotResult, false},
			[this](Project& project, CommandContext& context)
			{
				return copyPlugin(project, context, m_slotStatus,
					[this](ObjectId slot) { return liveStates(std::vector<ObjectId>{slot}); });
			});
		add(engine,
			{"plugin.set", 1,
				"Changes a slot: bypass lets the audio pass the plugin unchanged while the plugin keeps processing, so "
				"switching it doesn't click; the audio is delayed by the plugin's latency, so bypassing never shifts "
				"timing. active false deactivates the plugin, which stays in its slot, and the audio passes it "
				"unchanged. split treats the plugin's stereo output as two mono ones (#638): left and right give the "
				"mono channels its left and right side are routed to, each through a channel-mapped connection into "
				"that channel before its inserts, so that channel's track has its own effects, routing and pan for "
				"that side; while it is set, the slot's own channel gets no audio from it, and both sides may go to "
				"the same channel, which then carries their sum. While it is set, left or right alone changes that "
				"side and keeps the other. The destinations must be mono channels with audio, "
				"and routing to them must not close a loop; a slot on a bus has no split. split null turns it "
				"off, and the slot's own stereo output "
				"plays on its channel again. On a channel in a link group that links the inserts (linkGroup.add), the "
				"switches given go on to the same slot of the other channels, whatever plugin is in it, unless linked "
				"is false (reference manual p. 460); the split stays the slot's own. sideChain gives the sources of "
				"the "
				"plugin's side-chain inputs, each a send from a channel into the side-chain input named by its index "
				"(0 "
				"for the first), at a level in dB, before or after that channel's fader. A channel that would come "
				"back "
				"to the slot's channel through other routing is refused as a loop, and so is a MIDI channel or a level "
				"outside the fader's range. A source may be disabled with enabled false; null or an empty array "
				"removes the sources. sideChainEnabled independently switches all side-chain audio on or off, "
				"including outputs, direct routes and sends, and keeps the configured routes. Emits "
				"plugin.changed with the slot, and for every slot it passed the change on to. Returns the slot.",
				objectSchema(
					{{"slot", idSchema}, {"bypass", {{"type", "boolean"}}}, {"active", {{"type", "boolean"}}},
						{"linked", {{"type", "boolean"}}},
						{"split",
							{{"type", {"object", "null"}}, {"properties", {{"left", idSchema}, {"right", idSchema}}},
								{"additionalProperties", false}}},
						{"sideChain", sideChainSchema}, {"sideChainEnabled", booleanSchema}},
					{"slot"}),
				slotResult, false},
			with(setPlugin));
		add(engine,
			{"plugin.list", 1,
				"The slots of a channel with audio or a top-level bus (channel), from top to bottom. " + slotText,
				objectSchema({{"channel", idSchema}}, {"channel"}),
				{{"type", "object"}, {"properties", {{"slots", {{"type", "array"}}}}}, {"required", {"slots"}}}, true},
			with(listPlugins));
		add(engine,
			{"plugin.get", 1, "One slot. " + slotText, objectSchema({{"slot", idSchema}}, {"slot"}), slotResult, true},
			with(getPlugin));
		registerNoteExpressionCommands(engine);

		add(engine,
			{"instrument.setSideChain", 1,
				"Gives the hosted instrument of an instrument track or rack return (a plugin instrument, see "
				"channel.set) the sources of its side-chain inputs: each is a send from a channel into the "
				"instrument's side-chain input named by input (0 for the first), at a level in dB, before or after "
				"that channel's fader, and sources into one input add up in their list order. A channel that would "
				"come back to the instrument's channel through other routing is refused as a loop, and so is a MIDI "
				"channel or a level outside the fader's range. A source may be disabled with enabled false; null or "
				"an empty array removes the sources. sideChainEnabled independently switches all side-chain audio "
				"on or off and keeps the configured routes. Give either or both fields. The channel exposes the "
				"sources as instrumentSideChain and the switch as instrumentSideChainEnabled. Loading another "
				"instrument clears both. One undo step; emits channel.changed and returns the channel.",
				objectSchema(
					{{"channel", idSchema}, {"sideChain", sideChainSchema}, {"sideChainEnabled", booleanSchema}},
					{"channel"}),
				{{"type", "object"}, {"properties", {{"channel", {{"type", "object"}}}}}, {"required", {"channel"}}},
				false},
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Channel& channel = hostedInstrumentChannel(project, parameters);
				require(parameters.contains("sideChain") || parameters.contains("sideChainEnabled"),
					"give sideChain or sideChainEnabled");
				if (parameters.contains("sideChain"))
					channel.instrumentSideChain =
						sideChainSources(project, channel.id, parameters.at("sideChain"), "hosted instrument");
				if (parameters.contains("sideChainEnabled"))
					channel.instrumentSideChainEnabled = parameters.at("sideChainEnabled").get<bool>();
				Json described = toJson(channel);
				context.emit("channel.changed", {{"channel", described}});
				return Json{{"channel", std::move(described)}};
			});

		const std::string stripInputs = "The inputs are 0 for the gate, 1 for the compressor, whatever its type, and 2 "
										"for the tools, the de-esser or "
										"the envelope shaper. ";
		add(engine,
			{"channel.setSideChain", 1,
				"Gives the channel strip's dynamics of a channel with audio or a bus (channel) their side-chain "
				"sources: each "
				"is a send from a channel into an input, at a level in dB, before or after that channel's fader; "
				"sources "
				"into one input add up. " +
					stripInputs +
					"A module goes by them instead of the channel's own audio while its sideChain switch in "
					"channel.set's "
					"strip (gate, compressor or tools) is on. What sideChain gives replaces all sources; null or an "
					"empty "
					"array removes them. Loops, MIDI channels and levels outside the fader's range are refused, and "
					"enabled "
					"false silences a source. project.get has the sources as the channel's or bus's stripSideChain. "
					"The outputs, direct routes and sends of channels go into a channel's strip too (channel.set's "
					"sideChainInput), and those stay as they are. One undo step; emits channel.changed or "
					"bus.changed and returns the channel or bus.",
				objectSchema({{"channel", idSchema}, {"sideChain", sideChainSchema}}, {"channel", "sideChain"}),
				{{"type", "object"},
					{"properties", {{"channel", {{"type", "object"}}}, {"bus", {{"type", "object"}}}}}},
				false},
			setStripSideChain);

		const Json stringSchema = {{"type", "string"}};
		const Json routeTypeSchema = {{"type", "string"}, {"enum", {"source", "output", "directRoute", "send"}}};
		const Json routeSchema = objectSchema(
			{{"type", routeTypeSchema}, {"input", countSchema}, {"channel", idSchema}, {"index", countSchema},
				{"enabled", booleanSchema}, {"level", {{"type", "number"}}}, {"preFader", booleanSchema}},
			{"type", "input", "channel", "index", "enabled"});
		const Json inputSchema = objectSchema(
			{{"input", countSchema}, {"name", stringSchema}, {"channels", countSchema}}, {"input", "name", "channels"});
		add(engine,
			{"plugin.sideChainRouting", 1,
				"Describes the side-chain routing of an insert or hosted instrument (use its channel id as slot). "
				"Inputs are in side-chain order and empty while the plugin isn't loaded. Routes include every "
				"configured source, output, direct route and send, with zero-based input and source or routing index. "
				"Output is direct routing slot 0; channel.set's outputSideChainInput gives an output's input, and "
				"sideChainInput the input of a direct route or a send. "
				"The enabled field gives the plugin's side-chain switch, or whether any route is configured when "
				"no explicit switch was saved. Each route also has its own enabled state, independent of the switch.",
				objectSchema({{"slot", idSchema}}, {"slot"}),
				objectSchema({{"enabled", booleanSchema}, {"status", stringSchema},
								 {"inputs", arraySchema(inputSchema)}, {"routes", arraySchema(routeSchema)}},
					{"enabled", "status", "inputs", "routes"}),
				true},
			[this](Project& project, CommandContext& context)
			{
				const PresetSlot target = presetSlot(project, context.parameters());
				const Slot* slot = target.instrument ? nullptr : &project.slots.at(target.id);
				const Channel* channel = target.instrument ? &project.channels.at(target.id) : nullptr;
				Json routes = sideChainRoutes(
					project, target.id, slot != nullptr ? slot->sideChain : channel->instrumentSideChain);
				const auto enabled = slot != nullptr ? slot->sideChainEnabled : channel->instrumentSideChainEnabled;
				Json inputs = Json::array();
				if (m_slotSideChainInputs)
					for (const plugin::AudioPortInfo& input : m_slotSideChainInputs(target.id))
						inputs.push_back(
							{{"input", inputs.size()}, {"name", input.name}, {"channels", input.channelCount}});
				return Json{{"enabled", enabled.value_or(!routes.empty())},
					{"status", m_slotStatus ? m_slotStatus(target.id) : "noDevice"}, {"inputs", std::move(inputs)},
					{"routes", std::move(routes)}};
			});

		add(engine,
			{"channel.sideChainRouting", 1,
				"Describes the side-chain routing of a channel strip's dynamics, as plugin.sideChainRouting does a "
				"plugin's: "
				"inputs, each with its name, which is its module's key in channel.set's strip, and enabled, that "
				"module's "
				"sideChain switch, and routes: the sources (channel.setSideChain) and, into a channel's strip, the "
				"outputs, direct routes and sends. channel can be a bus too. " +
					stripInputs,
				objectSchema({{"channel", idSchema}}, {"channel"}),
				objectSchema({{"inputs",
								  arraySchema(objectSchema(
									  {{"input", countSchema}, {"name", stringSchema}, {"enabled", booleanSchema}},
									  {"input", "name", "enabled"}))},
								 {"routes", arraySchema(routeSchema)}},
					{"inputs", "routes"}),
				true},
			stripSideChainRouting);

		const auto outputsOf = [this](ObjectId channel)
		{ return m_slotOutputs ? m_slotOutputs(channel) : std::vector<plugin::AudioPortInfo>{}; };
		add(engine,
			{"instrument.outputs", 1,
				"The audio outputs of the hosted instrument of an instrument track or rack return (a plugin "
				"instrument, see channel.set), in the plugin's order: output (its index), name, channels, main (true "
				"for the one that plays on the instrument's own channel), and return, the channel of the rack return "
				"that plays a further output while it is active (instrument.setOutputActive), or 0. Empty while the "
				"plugin isn't loaded or without an audio device.",
				objectSchema({{"channel", idSchema}}, {"channel"}),
				objectSchema({{"outputs",
								 arraySchema(objectSchema(
									 {{"output", countSchema}, {"name", {{"type", "string"}}},
										 {"channels", countSchema}, {"main", booleanSchema}, {"return", idSchema}},
									 {"output", "name", "channels", "main", "return"}))}},
					{"outputs"}),
				true},
			[outputsOf](Project& project, CommandContext& context)
			{
				const ObjectId channel = hostedInstrumentChannel(project, context.parameters()).id;
				Json outputs = Json::array();
				const std::vector<plugin::AudioPortInfo> ports = outputsOf(channel);
				for (uint32_t i = 0; i < ports.size(); ++i)
				{
					const Channel* plays = outputReturn(project, {channel, i});
					outputs.push_back({{"output", i}, {"name", ports[i].name}, {"channels", ports[i].channelCount},
						{"main", (ports[i].flags & plugin::AudioPortInfo::Main) != 0},
						{"return", plays != nullptr ? plays->id : 0}});
				}
				return Json{{"outputs", std::move(outputs)}};
			});
		add(engine,
			{"instrument.setOutputActive", 1,
				"Activates or deactivates a further output of a hosted instrument (Activate Outputs, reference manual "
				"pp. 987-988), named by its index in instrument.outputs. An active output plays on a rack return of "
				"its own (track type rackInstrument, whose channel has instrumentOutput with the instrument's channel "
				"and the output), with its own inserts, fader, sends and routing. Activating adds that track after "
				"the instrument's, named after both, in the output's channel format and with the instrument "
				"channel's output; deactivating removes the track. The plugin restarts to switch the output, so it "
				"is silent for a moment. Refuses the main output, an output the plugin doesn't have, a plugin that "
				"isn't loaded and a frozen instrument. Setting the state it has changes nothing. One undo step; emits "
				"track.added and channel.changed, or track.removed. Returns the return's track and channel ids, 0 "
				"while the output is inactive.",
				objectSchema({{"channel", idSchema}, {"output", countSchema}, {"active", booleanSchema}},
					{"channel", "output", "active"}),
				objectSchema({{"track", idSchema}, {"channel", idSchema}}, {"track", "channel"}), false},
			[this, outputsOf](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Channel instrument = hostedInstrumentChannel(project, parameters);
				const InstrumentOutput output{instrument.id, parameters.at("output").get<uint32_t>()};
				const bool active = parameters.at("active").get<bool>();
				const Channel* plays = outputReturn(project, output);
				if (active == (plays != nullptr))
					return Json{{"track", active ? plays->track : 0}, {"channel", active ? plays->id : 0}};
				if (!active)
				{
					runEdit("track.remove", project, {{"track", plays->track}}, context);
					return Json{{"track", 0}, {"channel", 0}};
				}
				const Track& track = project.trackById.at(instrument.track);
				require(!track.frozen, track.name + " is frozen");
				const std::vector<plugin::AudioPortInfo> ports = outputsOf(instrument.id);
				require(!ports.empty(), "the instrument of channel " + std::to_string(instrument.id) + " isn't loaded");
				require(output.output < ports.size(), "the instrument has no output " + std::to_string(output.output));
				const plugin::AudioPortInfo& port = ports[output.output];
				require((port.flags & plugin::AudioPortInfo::Main) == 0,
					"the main output plays on the instrument's own channel");
				const std::vector<ObjectId>& siblings =
					track.parent != 0 ? project.trackById.at(track.parent).children : project.tracks;
				const auto after =
					std::distance(siblings.begin(), std::find(siblings.begin(), siblings.end(), track.id)) + 1;
				const bool format = defaultFormat(static_cast<int>(port.channelCount)) != ChannelFormat::None;
				Json arguments = {{"type", "rackInstrument"}, {"name", track.name + " " + port.name}, {"index", after},
					{"channels", format ? port.channelCount : 2U}, {"output", instrument.output}};
				if (track.parent != 0)
					arguments["parent"] = track.parent;
				const Json added = runEdit("track.add", project, arguments, context);
				Channel& channel = project.channels.at(added.at("channel").at("id").get<ObjectId>());
				channel.instrumentOutput = output;
				context.emit("channel.changed", {{"channel", toJson(channel)}});
				return Json{{"track", channel.track}, {"channel", channel.id}};
			});
		const Json attributesSchema = presetAttributesSchema();
		const Json preset = objectSchema(
			{{"name", {{"type", "string"}}}, {"location", {{"type", "string"}}}, {"key", {{"type", "string"}}},
				{"category", {{"type", "string"}}}, {"source", enumSchema({"plugin", "user"})},
				{"factory", booleanSchema}, {"user", booleanSchema}, {"favorite", booleanSchema},
				{"default", booleanSchema}, {"current", booleanSchema}, {"attributes", attributesSchema}});
		const Json jobResult = objectSchema({{"job", Jobs::schema()}}, {"job"});
		// Where plugin.stepPreset keeps the preset each slot loaded last, and the settings plugin.copySettings copied.
		const auto stepStates = std::make_shared<std::map<ObjectId, StepState>>();
		const auto pluginClipboard = std::make_shared<std::optional<PluginSettingsClipboard>>();
		// The jobs that save or load a slot's settings run one after the other (#2973), so that each saves and loads
		// what the one before it left: begin, which starts the saving and loading, runs at once if the slots have no
		// such job, or else, on the command thread, when the jobs before it are done. So what depends on them, such as
		// the preset a step loads, is chosen in begin (#3044); what it refuses is the command's error or the job's.
		// Copies and pastes also take turns with each other, whatever their slots, as they share the clipboard
		// (g_clipboardTurn). begins has what waits, by a number of its own, turns each slot's last job.
		const auto begins = std::make_shared<std::map<uint64_t, std::function<void()>>>();
		const auto turns = std::make_shared<std::map<ObjectId, std::shared_future<void>>>();
		const auto lastBegin = std::make_shared<uint64_t>(0);
		const auto startSettingsJob = [this, &engine, begins, turns, lastBegin](const std::string& kind,
										  const std::vector<PresetSlot>& slots, bool clipboard,
										  std::function<void()> begin, Jobs::Work work) -> Json
		{
			require(m_slotPresets.saveState && m_slotPresets.load, "plugin presets are not available");
			std::vector<ObjectId> shared;
			shared.reserve(slots.size() + 1);
			for (const PresetSlot& slot : slots)
				shared.push_back(slot.id);
			if (clipboard)
				shared.push_back(g_clipboardTurn);
			std::vector<std::shared_future<void>> before;
			for (const ObjectId id : shared)
				if (const auto turn = turns->find(id);
					turn != turns->end() && turn->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
					before.push_back(turn->second);
			uint64_t number = 0;
			if (before.empty())
			{
				begin();
			}
			else
			{
				number = ++*lastBegin;
				(*begins)[number] = [this, slots, revision = openedRevision(), begin = std::move(begin)]
				{
					require(revision == openedRevision(), "another project was opened");
					for (const PresetSlot& slot : slots)
						require(presetSlot(m_project, slot.id).plugin == slot.plugin,
							"the slot's plugin changed before its settings were saved or loaded");
					begin();
				};
			}
			const auto over = std::make_shared<std::promise<void>>();
			const std::shared_future<void> turn = over->get_future().share();
			for (const ObjectId id : shared)
				(*turns)[id] = turn;
			return engine.startJob(kind,
				[over, number, before = std::move(before), work = std::move(work),
					detail = slots.size() == 1 ? slots.front().plugin : std::string()](JobContext& job)
				{
					const TurnEnd end{*over};
					for (const std::shared_future<void>& each : before)
						each.wait();
					job.progress(0.0, detail); // its turn has come
					if (number != 0)
					{
						const bool cancelled = job.cancelled(); // once it began, it goes on to its end
						job.command("plugin.beginSettings", {{"start", number}, {"cancelled", cancelled}});
						if (cancelled)
							throw JobCancelled();
					}
					return work(job);
				});
		};
		addControl(engine,
			{"plugin.beginSettings", 1,
				"Internal first step of a job that saves or loads the settings of slots' plugins (plugin.compare, "
				"plugin.applyCompare, plugin.loadPreset, plugin.stepPreset, plugin.savePreset, plugin.copySettings, "
				"plugin.pasteSettings, channel.saveFxChainPreset) and had to wait for an earlier one of the same slot "
				"or, for a copy or paste, of the settings clipboard: chooses what to load and starts the saving and "
				"loading, or only forgets it if the job was cancelled. Refuses a slot whose plugin changed since the "
				"command, and what the job's own command refuses. Engine-posted work only.",
				objectSchema(
					{{"start", {{"type", "integer"}}}, {"cancelled", {{"type", "boolean"}}}}, {"start", "cancelled"}),
				objectSchema(Json::object()), false},
			[begins](CommandContext& context)
			{
				require(context.internal(), "only a job that saves or loads settings can begin it");
				const auto found = begins->find(context.parameters().at("start").get<uint64_t>());
				require(found != begins->end(), "no such settings job");
				const std::function<void()> begin = std::move(found->second);
				begins->erase(found);
				if (!context.parameters().at("cancelled").get<bool>())
					begin();
				return Json::object();
			});
		const auto startPresetLoad = [this, startSettingsJob](const PresetSlot& slot, const std::string& kind,
										 bool clipboard, std::function<SettingsChoice()> choose) -> Json
		{
			struct LoadStart
			{
				SettingsChoice choice;
				plugins::SlotInstances::PendingLoad loaded;
			};
			const auto start = std::make_shared<LoadStart>();
			return startSettingsJob(
				kind, {slot}, clipboard,
				[this, start, slotId = slot.id, choose = std::move(choose)]
				{
					start->choice = choose();
					start->loaded = m_slotPresets.load(slotId, start->choice.load);
				},
				[start, slotId = slot.id, plugin = slot.plugin](JobContext& job)
				{
					const LoadHoldRelease release{start->loaded.hold};
					const plugins::SlotInstances::PresetResult loaded = start->loaded.result.get();
					if (!loaded.ok)
						throw std::runtime_error(start->choice.failure);
					return job.command("plugin.finishPresetLoad",
						{{"slot", slotId}, {"plugin", plugin}, {"generation", start->loaded.generation},
							{"state", toBase64(loaded.state)}, {"before", toBase64(loaded.before)},
							{"parameters", pluginParametersJson(loaded.parameters)},
							{"preset", start->choice.identity}});
				});
		};
		addControl(engine,
			{"plugin.presets", 1,
				"The presets of a slot's plugin: the factory presets it reported (source \"plugin\") and GNUbase user "
				"presets saved with plugin.savePreset (source \"user\"), each with name, location, key, category and "
				"its flags (factory, user, favorite (the plugin's own or one marked with plugin.setPresetFavorite), "
				"default for the plugin's default preset, plugin.setDefaultPreset, and current for the one the slot "
				"loaded last, see plugin.stepPreset), and "
				"the attributes it was saved with (empty without). A plugin "
				"preset's location is its file, empty for one inside "
				"the plugin, and key is the plugin's own load key. User presets are files in Plugin Presets in the "
				"settings folder. A slot is an insert slot, or a hosted instrument's slot, which has its channel's id "
				"(#73). A plugin's presets are discovered once and cached by plugin id and its file's modification "
				"time "
				"and size; pending is true while the background discovery is still running, and plugin.presetsChanged "
				"with the plugin id announces when the list is ready.",
				objectSchema({{"slot", idSchema}}, {"slot"}),
				objectSchema({{"presets", {{"type", "array"}, {"items", preset}}}, {"pending", {{"type", "boolean"}}}},
					{"presets", "pending"}),
				true},
			[this, &engine, stepStates](CommandContext& context)
			{
				const PresetSlot slot = presetSlot(m_project, context.parameters());
				const auto state = stepStates->find(slot.id);
				const std::string current = state != stepStates->end() && state->second.project == openedRevision() &&
						state->second.plugin == slot.plugin
					? state->second.identity
					: std::string();
				const ProjectModel::SlotPresets::List listed =
					m_slotPresets.list ? m_slotPresets.list(slot.plugin) : ProjectModel::SlotPresets::List{};
				const Json attributes = presetAttributes(engine, slot.plugin);
				const std::filesystem::path defaultFile = defaultPresetFile(engine, slot.plugin);
				Json list = Json::array();
				for (const plugin::PresetInfo& each : listed.presets)
				{
					list.push_back(presetJson(each, "plugin"));
					list.back()["favorite"] =
						presetIsFavorite(engine, slot.plugin, PresetRef{"plugin", each.name, each.location, each.key},
							(each.flags & plugin::PresetInfo::Favorite) != 0);
					list.back()["current"] = presetIdentity("plugin", each) == current;
				}
				for (const std::filesystem::path& file : userPresetFiles(engine, slot.plugin))
				{
					const std::string name = file.stem().u8string();
					list.push_back({{"name", name}, {"location", file.u8string()}, {"key", ""}, {"category", ""},
						{"source", "user"}, {"factory", false}, {"user", true},
						{"favorite",
							presetIsFavorite(engine, slot.plugin, PresetRef{"user", name, file.u8string(), ""}, false)},
						{"default", file == defaultFile},
						{"current",
							presetIdentity("user", {name, file.u8string(), {}, {}, plugin::PresetInfo::User}) ==
								current},
						{"attributes", attributes.value(name, Json::object())}});
				}
				return Json{{"presets", std::move(list)}, {"pending", listed.pending}};
			});
		addControl(engine,
			{"plugin.loadPreset", 1,
				"Loads a preset into a slot's plugin as a background job and returns its job. The slot is an insert "
				"slot, or a hosted instrument's slot, which has its channel's id (#73). With source \"user\", name is "
				"a GNUbase user preset saved with plugin.savePreset; with source \"plugin\", location, key and "
				"category name a preset from plugin.presets (or name alone picks one the plugin lists). The job "
				"loads the preset into the live plugin, saves the resulting state and updates the slot's state and "
				"parameters in one undo step, announcing plugin.changed for an insert slot or channel.changed for a "
				"hosted instrument. job.finished or job.get reports the slot, or the channel for a hosted instrument, "
				"or why it failed.",
				objectSchema({{"slot", idSchema}, {"name", {{"type", "string"}}},
								 {"source", enumSchema({"plugin", "user"})}, {"location", {{"type", "string"}}},
								 {"key", {{"type", "string"}}}, {"category", {{"type", "string"}}}},
					{"slot", "name"}),
				jobResult, false},
			[this, &engine, startPresetLoad](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const PresetSlot slot = presetSlot(m_project, parameters);
				const std::string name = parameters.at("name").get<std::string>();
				const std::string source = parameters.value("source", std::string());
				const bool userSource = source == "user" ||
					(source.empty() && !parameters.contains("location") && !parameters.contains("key"));
				if (userSource)
				{
					const std::filesystem::path file = presetFile(engine, slot.plugin, name);
					return startPresetLoad(
						slot, "plugin.loadPreset", false, [choice = userPresetChoice(file, name)] { return choice; });
				}
				plugin::PresetInfo chosen;
				chosen.name = name;
				chosen.location = parameters.value("location", std::string());
				chosen.key = parameters.value("key", std::string());
				chosen.category = parameters.value("category", std::string());
				if (chosen.location.empty() && chosen.key.empty())
				{
					const ProjectModel::SlotPresets::List listed =
						m_slotPresets.list ? m_slotPresets.list(slot.plugin) : ProjectModel::SlotPresets::List{};
					const auto found = std::find_if(listed.presets.begin(), listed.presets.end(),
						[&name](const plugin::PresetInfo& each) { return each.name == name || each.key == name; });
					if (found != listed.presets.end())
						chosen = *found;
					else
						chosen.key = name;
				}
				return startPresetLoad(
					slot, "plugin.loadPreset", false, [choice = pluginPresetChoice(chosen)] { return choice; });
			});
		addControl(engine,
			{"plugin.stepPreset", 1,
				"Loads the next (direction 1) or previous (direction -1) preset of a slot's plugin in the order "
				"plugin.presets lists them (the plugin's own presets, then GNUbase user presets), wrapping at the "
				"ends. The slot is an insert slot, or a hosted instrument's slot, which has its channel's id (#73). "
				"When no preset is current, 1 loads the first and -1 the last; plugin.loadPreset and plugin.stepPreset "
				"make the preset they load the current one. Runs as a background job through the same path as "
				"plugin.loadPreset: the job loads the preset into the live plugin and updates the slot's state and "
				"parameters in one undo step named Load plugin preset, announcing plugin.changed or channel.changed; "
				"job.finished or job.get reports the slot, or the channel for a hosted instrument, or why it failed. "
				"The preset is chosen when the slot's earlier jobs that save or load settings are done, so several "
				"steps called without waiting move on by one preset each; one that fails or is cancelled before its "
				"turn leaves the current preset. Refuses a missing or empty slot and a plugin without presets; if it "
				"has to wait for an earlier job, the job fails for a plugin without presets.",
				objectSchema({{"slot", idSchema},
								 {"direction",
									 {{"type", "integer"}, {"enum", Json::array({1, -1})},
										 {"description", "1 for the next preset, -1 for the previous one."}}}},
					{"slot", "direction"}),
				jobResult, false},
			[this, &engine, stepStates, startPresetLoad](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const PresetSlot slot = presetSlot(m_project, parameters);
				const ObjectId slotId = slot.id;
				require(!slot.plugin.empty(), "slot " + std::to_string(slotId) + " is empty");
				const int64_t direction = parameters.at("direction").get<int64_t>();
				require(direction == 1 || direction == -1, "direction must be 1 (next) or -1 (previous)");
				return startPresetLoad(slot, "plugin.stepPreset", false,
					[this, &engine, stepStates, slot = slot, direction]
					{
						bool pending = false;
						const std::vector<PresetStep> steps = presetSteps(engine, slot, m_slotPresets, pending);
						require(!steps.empty(),
							pending ? "the plugin's presets are still being discovered"
									: slot.plugin + " has no presets to step through");
						size_t current = steps.size();
						const auto state = stepStates->find(slot.id);
						if (state != stepStates->end() && state->second.project == openedRevision() &&
							state->second.plugin == slot.plugin)
							for (size_t i = 0; i < steps.size(); ++i)
								if (steps[i].identity == state->second.identity)
								{
									current = i;
									break;
								}
						size_t next = 0;
						if (current == steps.size())
							next = direction > 0 ? 0 : steps.size() - 1;
						else
							next = (current + steps.size() + (direction > 0 ? 1 : steps.size() - 1)) % steps.size();
						const PresetStep& chosen = steps[next];
						return chosen.user ? userPresetChoice(chosen.file, chosen.info.name)
										   : pluginPresetChoice(chosen.info);
					});
			});
		addControl(engine,
			{"plugin.savePreset", 1,
				"Saves a slot's plugin state as a GNUbase user preset named name in Plugin Presets in the settings "
				"folder, in the plugin format's own preset file extension, replacing one of that name. The slot is "
				"an insert slot, or a hosted instrument's slot, which has its channel's id (#73). Optional attributes "
				"describe the preset (the Attribute Inspector, reference manual p. 568): category, subCategory, "
				"style, subStyle, character, author and comment, as text; empty ones are left out, and saving replaces "
				"the ones the name had. default true also makes it the plugin's default preset, as "
				"plugin.setDefaultPreset does (Save as Default Preset, p. 569). A parameter that automation or "
				"modulation "
				"moves is saved with its own value, and the live plugin gets its moved value back afterwards. Runs as "
				"a "
				"background job: the job's result has name and file. Changes no project or history.",
				objectSchema({{"slot", idSchema}, {"name", {{"type", "string"}}}, {"attributes", attributesSchema},
								 {"default", booleanSchema}},
					{"slot", "name"}),
				objectSchema({{"job", Jobs::schema()}}, {"job"}), false},
			[this, &engine, startSettingsJob](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const PresetSlot slot = presetSlot(m_project, parameters);
				const std::string name = parameters.at("name").get<std::string>();
				const std::filesystem::path file = presetFile(engine, slot.plugin, name);
				Json attributes = parameters.value("attributes", Json::object());
				for (auto entry = attributes.begin(); entry != attributes.end();)
					entry = entry->get<std::string>().empty() ? attributes.erase(entry) : std::next(entry);
				const ObjectId slotId = slot.id;
				const auto start = std::make_shared<SettingsStart>();
				return startSettingsJob(
					"plugin.savePreset", {slot}, false,
					[this, start, slotId]
					{
						const auto own = automatedStaticValues(m_project);
						const auto found = own.find(slotId);
						start->saved = m_slotPresets.saveState(slotId, plugin::StateContext::Preset,
							found != own.end() ? found->second : std::map<uint32_t, double>{});
					},
					[slotId, name, file, attributes, start,
						defaultOf = parameters.value("default", false) ? slot.plugin : std::string()](JobContext& job)
					{
						const plugins::SlotInstances::StateResult saved = start->saved.result.get();
						if (!saved.ok)
							throw std::runtime_error("the plugin cannot save its state");
						files::writeAtomically(file, std::string(saved.data.begin(), saved.data.end()));
						return job.command("plugin.finishSavePreset",
							{{"slot", slotId}, {"name", name}, {"file", file.u8string()}, {"attributes", attributes},
								{"defaultOf", defaultOf}});
					});
			});
		addControl(engine,
			{"plugin.finishSavePreset", 1,
				"Internal save-preset job completion: stores the preset's attributes, makes it the default preset of "
				"the plugin defaultOf unless that is empty, announces plugin.presetsChanged "
				"with the slot and the preset name, and returns name and file. Engine-posted work only.",
				objectSchema({{"slot", idSchema}, {"name", {{"type", "string"}}}, {"file", {{"type", "string"}}},
								 {"attributes", attributesSchema}, {"defaultOf", {{"type", "string"}}}},
					{"slot", "name", "file", "attributes"}),
				objectSchema({{"name", {{"type", "string"}}}, {"file", {{"type", "string"}}}}, {"name", "file"}),
				false},
			[&engine](CommandContext& context)
			{
				require(context.internal(), "only a preset save job can finish it");
				const Json& parameters = context.parameters();
				const ObjectId slot = parameters.at("slot").get<ObjectId>();
				const std::string name = parameters.at("name").get<std::string>();
				const std::filesystem::path file = std::filesystem::u8path(parameters.at("file").get<std::string>());
				setPresetAttributes(presetAttributesFile(file.parent_path()), name, parameters.at("attributes"));
				if (const std::string plugin = parameters.value("defaultOf", std::string()); !plugin.empty())
					setDefaultPreset(engine, context, plugin, name);
				context.emit("plugin.presetsChanged", {{"slot", slot}, {"name", name}});
				return Json{{"name", name}, {"file", parameters.at("file")}};
			});
		addControl(engine,
			{"plugin.removePreset", 1,
				"Removes a GNUbase user preset of a slot's plugin (an insert slot, or a hosted instrument's slot, "
				"which has its channel's id, #73), saved with plugin.savePreset. Emits plugin.presetsChanged with the "
				"slot and the name.",
				objectSchema({{"slot", idSchema}, {"name", {{"type", "string"}}}}, {"slot", "name"}),
				objectSchema({{"name", {{"type", "string"}}}, {"file", {{"type", "string"}}}}, {"name", "file"}),
				false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const PresetSlot slot = presetSlot(m_project, parameters);
				const std::string name = parameters.at("name").get<std::string>();
				const std::filesystem::path file = presetFile(engine, slot.plugin, name);
				std::error_code error;
				require(std::filesystem::is_regular_file(file, error) && !error, "there is no plugin preset " + name);
				require(std::filesystem::remove(file, error) && !error, "cannot remove plugin preset " + name);
				setPresetAttributes(engine, slot.plugin, name, Json::object());
				engine.modifySetting(context, g_presetFavoritesKey, [&slot, &name](const Json& current)
					{ return withoutPresetFavorites(current, slot.plugin, PresetRef{"user", name, "", ""}); });
				const std::string plugin = slot.plugin;
				const Json& defaults = engine.setting(g_defaultPresetsKey);
				if (defaults.is_object() && defaults.value(plugin, std::string()) == name)
					engine.modifySetting(context, g_defaultPresetsKey,
						[&plugin](const Json& current)
						{
							Json remaining = current.is_object() ? current : Json::object();
							remaining.erase(plugin);
							return remaining;
						});
				const Json result = {{"name", name}, {"file", file.u8string()}};
				context.emit("plugin.presetsChanged", {{"slot", slot.id}, {"name", name}});
				return result;
			});
		addControl(engine,
			{"plugin.renamePreset", 1,
				"Renames the GNUbase user preset name of a slot's plugin (an insert slot, or a hosted instrument's "
				"slot, which has its channel's id) to newName, which no other user preset of the plugin may have "
				"(Preset Management, reference manual p. 983). The preset keeps its attributes and stays the plugin's "
				"default preset and the current one of the slots that loaded it last under its new name. Changes no "
				"project or history. Emits plugin.presetsChanged with "
				"the slot and newName as name, and returns newName as name and its file.",
				objectSchema({{"slot", idSchema}, {"name", {{"type", "string"}}}, {"newName", {{"type", "string"}}}},
					{"slot", "name", "newName"}),
				objectSchema({{"name", {{"type", "string"}}}, {"file", {{"type", "string"}}}}, {"name", "file"}),
				false},
			[this, &engine, stepStates](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const PresetSlot slot = presetSlot(m_project, parameters);
				const std::string name = parameters.at("name").get<std::string>();
				const std::string newName = parameters.at("newName").get<std::string>();
				const std::filesystem::path file = presetFile(engine, slot.plugin, name);
				const std::filesystem::path renamed = presetFile(engine, slot.plugin, newName);
				std::error_code error;
				require(std::filesystem::is_regular_file(file, error) && !error, "there is no plugin preset " + name);
				// Another spelling of the same name is the same file where the file system ignores case.
				require(!std::filesystem::exists(renamed, error) || std::filesystem::equivalent(file, renamed, error),
					"there already is a plugin preset " + newName);
				const bool isDefault = file == defaultPresetFile(engine, slot.plugin);
				std::filesystem::rename(file, renamed, error);
				require(!error, "cannot rename plugin preset " + name);
				const Json attributes = presetAttributes(engine, slot.plugin).value(name, Json::object());
				setPresetAttributes(engine, slot.plugin, name, Json::object());
				setPresetAttributes(engine, slot.plugin, newName, attributes);
				engine.modifySetting(context, g_presetFavoritesKey,
					[&slot, &name, &newName](const Json& current)
					{
						return renamePresetFavorites(
							current, slot.plugin, PresetRef{"user", name, "", ""}, PresetRef{"user", newName, "", ""});
					});
				if (isDefault)
					engine.modifySetting(context, g_defaultPresetsKey,
						[&slot, &newName](const Json& current)
						{
							Json defaults = current.is_object() ? current : Json::object();
							defaults[slot.plugin] = newName;
							return defaults;
						});
				// It stays the current preset of the slots that loaded it last.
				const std::string before = presetIdentity("user", {name, file.u8string(), {}, {}, {}});
				for (auto& [id, state] : *stepStates)
					if (state.plugin == slot.plugin && state.identity == before)
						state.identity = presetIdentity("user", {newName, renamed.u8string(), {}, {}, {}});
				context.emit("plugin.presetsChanged", {{"slot", slot.id}, {"name", newName}});
				return Json{{"name", newName}, {"file", renamed.u8string()}};
			});
		const Json settingsPlugin = objectSchema({{"plugin", {{"type", "string"}, {"minLength", 1}}}}, {"plugin"});
		addControl(engine,
			{"plugin.copySettings", 1,
				"Copies a slot's plugin settings for plugin.pasteSettings (reference manual p. 565): the live "
				"plugin's state saved with the duplicate state context, kept in an engine-side clipboard, not in the "
				"project or undo. A parameter that automation or modulation moves is saved with its own value, and the "
				"live plugin gets its moved value back afterwards. The slot is an insert slot, or a hosted "
				"instrument's slot, which has its channel's id (#73). Runs as a background job: when the job finishes, "
				"the clipboard holds the plugin id and "
				"state, and the job's result has plugin (the plugin id). The job fails if the slot has no plugin "
				"instance or the plugin cannot save its state; the clipboard then keeps what it had, as when the job "
				"is cancelled. Copies and pastes run one after the other in the order of their commands, whatever "
				"their slots. Refuses a missing or empty slot.",
				objectSchema({{"slot", idSchema}}, {"slot"}), jobResult, false},
			[this, startSettingsJob](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const PresetSlot slot = presetSlot(m_project, parameters);
				const ObjectId slotId = slot.id;
				require(!slot.plugin.empty(), "slot " + std::to_string(slotId) + " is empty");
				const std::string plugin = slot.plugin;
				const auto start = std::make_shared<SettingsStart>();
				return startSettingsJob(
					"plugin.copySettings", {slot}, true,
					[this, start, slotId]
					{
						const auto own = automatedStaticValues(m_project);
						const auto found = own.find(slotId);
						start->saved = m_slotPresets.saveState(slotId, plugin::StateContext::Duplicate,
							found != own.end() ? found->second : std::map<uint32_t, double>{});
					},
					[slotId, plugin, start](JobContext& job)
					{
						const plugins::SlotInstances::StateResult saved = start->saved.result.get();
						if (!saved.ok)
							throw std::runtime_error("the plugin cannot save its settings");
						job.checkCancelled();
						return job.command("plugin.finishCopySettings",
							{{"slot", slotId}, {"plugin", plugin}, {"generation", start->saved.generation},
								{"state", toBase64(saved.data)}});
					});
			});
		addControl(engine,
			{"plugin.finishCopySettings", 1,
				"Internal copy-settings job completion: stores the copied state in the clipboard if the slot still "
				"hosts the same plugin instance (by plugin id and generation); otherwise refuses it. Returns plugin. "
				"Engine-posted work only.",
				objectSchema(
					{{"slot", idSchema}, {"plugin", {{"type", "string"}, {"minLength", 1}}},
						{"generation", {{"type", "integer"}, {"minimum", 0}}}, {"state", {{"type", "string"}}}},
					{"slot", "plugin", "generation", "state"}),
				settingsPlugin, false},
			[this, pluginClipboard](CommandContext& context)
			{
				require(context.internal(), "only a settings copy job can finish it");
				const Json& parameters = context.parameters();
				const PresetSlot slot = presetSlot(m_project, parameters);
				const std::string plugin = parameters.at("plugin").get<std::string>();
				require(slot.plugin == plugin, "the slot's plugin changed while the settings were copied");
				require(m_slotPresets.generation &&
						m_slotPresets.generation(slot.id) == parameters.at("generation").get<uint64_t>(),
					"the slot's plugin changed while the settings were copied");
				const std::optional<std::vector<uint8_t>> state = fromBase64(parameters.at("state").get<std::string>());
				require(state.has_value(), "state isn't base64");
				*pluginClipboard = PluginSettingsClipboard{plugin, *state};
				return Json{{"plugin", plugin}};
			});
		addControl(engine,
			{"plugin.pasteSettings", 1,
				"Applies the settings plugin.copySettings copied to a slot's plugin, as a background job, and returns "
				"its job. The slot is an insert slot, or a hosted instrument's slot, which has its channel's id "
				"(#73), and must host the same plugin the settings were copied from. The job loads the copied state "
				"into the live plugin with the duplicate state context, then updates the slot's state and parameters "
				"through plugin.finishPresetLoad's path in one undo step named Load plugin preset, announcing "
				"plugin.changed or channel.changed; job.finished or job.get reports the slot, or the channel for a "
				"hosted instrument, or why it failed. A paste called while a copy still runs waits for it and pastes "
				"what it copied; if that copy fails or is cancelled, it pastes the settings copied before. Refuses a "
				"missing or empty slot, a different plugin and an empty clipboard; if it has to wait for an earlier "
				"job, the job fails for the last two.",
				objectSchema({{"slot", idSchema}}, {"slot"}), jobResult, false},
			[this, pluginClipboard, startPresetLoad](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const PresetSlot slot = presetSlot(m_project, parameters);
				require(!slot.plugin.empty(), "slot " + std::to_string(slot.id) + " is empty");
				return startPresetLoad(slot, "plugin.pasteSettings", true,
					[pluginClipboard, plugin = slot.plugin]() -> SettingsChoice
					{
						if (!pluginClipboard->has_value())
							throw CommandError("nothing copied: plugin.copySettings copies a plugin's settings");
						const PluginSettingsClipboard& copied = **pluginClipboard;
						require(copied.plugin == plugin,
							"the copied settings are for " + copied.plugin + ", not " + plugin);
						return {[state = copied.state](plugins::PluginSlot& processor)
							{ return processor.loadState(state, plugin::StateContext::Duplicate); },
							"the plugin cannot load the settings", {}};
					});
			});
		const Json defaultEntry = objectSchema(
			{{"plugin", {{"type", "string"}}}, {"name", {{"type", "string"}}}, {"file", {{"type", "string"}}}},
			{"plugin", "name", "file"});
		const Json pluginId = {{"type", "string"}, {"minLength", 1}};
		addControl(engine,
			{"plugin.setDefaultPreset", 1,
				"Makes the GNUbase user preset name (plugin.savePreset) the default preset of the plugin id (Default "
				"Preset, reference manual pp. 569, 988). Every new slot of that plugin that plugin.insert creates "
				"starts with its state in the same undo step as the creation, and so does a hosted instrument that "
				"track.add, instrument.createRack or channel.set loads. The defaults are kept in the user setting "
				"plugins.defaultPresets, not in the project. Refuses a missing user preset. Changes no project or "
				"history; announces plugin.presetsChanged with the plugin id.",
				objectSchema(
					{{"plugin", pluginId}, {"name", {{"type", "string"}, {"minLength", 1}}}}, {"plugin", "name"}),
				defaultEntry, false},
			[&engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string& plugin = parameters.at("plugin").get<std::string>();
				const std::string& name = parameters.at("name").get<std::string>();
				const std::filesystem::path file = presetFile(engine, plugin, name);
				std::error_code error;
				require(std::filesystem::is_regular_file(file, error) && !error, "there is no plugin preset " + name);
				setDefaultPreset(engine, context, plugin, name);
				context.emit("plugin.presetsChanged", {{"plugin", plugin}});
				return Json{{"plugin", plugin}, {"name", name}, {"file", file.u8string()}};
			});
		addControl(engine,
			{"plugin.clearDefaultPreset", 1,
				"Clears the default preset of the plugin id (plugin.setDefaultPreset). New slots of the plugin start "
				"with its defaults again. Changes no project or history; announces plugin.presetsChanged with the "
				"plugin id.",
				objectSchema({{"plugin", pluginId}}, {"plugin"}), objectSchema({{"plugin", pluginId}}, {"plugin"}),
				false},
			[&engine](CommandContext& context)
			{
				const std::string& plugin = context.parameters().at("plugin").get<std::string>();
				engine.modifySetting(context, g_defaultPresetsKey,
					[&plugin](const Json& current)
					{
						Json defaults = current.is_object() ? current : Json::object();
						defaults.erase(plugin);
						return defaults;
					});
				context.emit("plugin.presetsChanged", {{"plugin", plugin}});
				return Json{{"plugin", plugin}};
			});
		addControl(engine,
			{"plugin.defaultPresets", 1,
				"The default preset of each plugin that has one (plugin.setDefaultPreset): each entry has the plugin "
				"id, the user preset name and its file. The defaults are the user setting plugins.defaultPresets.",
				objectSchema({}),
				objectSchema({{"defaults", {{"type", "array"}, {"items", defaultEntry}}}}, {"defaults"}), true},
			[&engine](CommandContext&)
			{
				Json defaults = Json::array();
				const Json& setting = engine.setting(g_defaultPresetsKey);
				if (setting.is_object())
					for (const auto& entry : setting.items())
					{
						const std::string& plugin = entry.key();
						if (!entry.value().is_string())
							continue;
						const std::string name = entry.value().get<std::string>();
						const std::filesystem::path file = defaultPresetFile(engine, plugin);
						const std::filesystem::path resolved = file.empty()
							? presetFolder(engine, plugin) / std::filesystem::u8path(name + presetExtension(plugin))
							: file;
						defaults.push_back({{"plugin", plugin}, {"name", name}, {"file", resolved.u8string()}});
					}
				return Json{{"defaults", std::move(defaults)}};
			});
		addControl(engine,
			{"plugin.setPresetFavorite", 1,
				"Marks a slot plugin's preset as a favorite or removes the mark. The slot is an insert slot, or a "
				"hosted instrument's slot, which has its channel's id (#73). source \"plugin\" or \"user\" and the "
				"preset's name, location and key name it as in plugin.loadPreset; with source \"user\" the user preset "
				"must exist, and a plugin preset must be one the plugin lists. favorite true marks it, false unmarks "
				"it, also one the plugin itself reports as a favorite. Favorites are kept per plugin in the user "
				"setting plugins.presetFavorites, not in the project, and plugin.presets reports them in each preset's "
				"favorite flag. Changes no project or history; emits plugin.presetsChanged with the plugin id and "
				"returns slot, name and favorite.",
				objectSchema(
					{{"slot", idSchema}, {"name", {{"type", "string"}}}, {"source", enumSchema({"plugin", "user"})},
						{"location", {{"type", "string"}}}, {"key", {{"type", "string"}}}, {"favorite", booleanSchema}},
					{"slot", "name", "favorite"}),
				objectSchema({{"slot", idSchema}, {"name", {{"type", "string"}}}, {"favorite", booleanSchema}},
					{"slot", "name", "favorite"}),
				false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const PresetSlot slot = presetSlot(m_project, parameters);
				require(!slot.plugin.empty(), "slot " + std::to_string(slot.id) + " is empty");
				const std::string source = parameters.value("source", std::string());
				require(
					source.empty() || source == "plugin" || source == "user", R"(source must be "plugin" or "user")");
				const bool userSource = source == "user" ||
					(source.empty() && !parameters.contains("location") && !parameters.contains("key"));
				const std::string name = parameters.at("name").get<std::string>();
				const std::string location = userSource ? std::string() : parameters.value("location", std::string());
				const std::string key = userSource ? std::string() : parameters.value("key", std::string());
				PresetRef ref;
				if (userSource)
				{
					require(!name.empty(), "name must not be empty");
					const std::filesystem::path file = presetFile(engine, slot.plugin, name);
					std::error_code error;
					require(
						std::filesystem::is_regular_file(file, error) && !error, "there is no plugin preset " + name);
					ref = PresetRef{"user", name, {}, {}};
				}
				else
				{
					require(!name.empty() || !location.empty() || !key.empty(),
						"a plugin preset needs its name, location or key");
					const ProjectModel::SlotPresets::List listed =
						m_slotPresets.list ? m_slotPresets.list(slot.plugin) : ProjectModel::SlotPresets::List{};
					const auto found = std::find_if(listed.presets.begin(), listed.presets.end(),
						[&](const plugin::PresetInfo& each)
						{
							if (location.empty() && key.empty())
								return each.name == name || each.key == name;
							return each.location == location && each.key == key;
						});
					std::string label = name;
					if (label.empty())
						label = key.empty() ? location : key;
					require(found != listed.presets.end(), "the plugin does not list preset " + label);
					ref = PresetRef{"plugin", found->name, found->location, found->key};
				}
				const bool favorite = parameters.at("favorite").get<bool>();
				engine.modifySetting(context, g_presetFavoritesKey, [&slot, &ref, favorite](const Json& current)
					{ return withPresetFavorite(current, slot.plugin, ref, favorite); });
				context.emit("plugin.presetsChanged", {{"plugin", slot.plugin}});
				return Json{{"slot", slot.id}, {"name", ref.name}, {"favorite", favorite}};
			});
		addControl(engine,
			{"plugin.compare", 1,
				"Switches a slot between its A and B settings (reference manual pp. 565-566) as a background job and "
				"returns its job. The live plugin's state is saved with the duplicate state context: on the first "
				"switch it goes into both banks, with the copy in B made active so that edits after it change B; on "
				"later switches it goes into the bank being left. The other bank's state is then loaded into the "
				"running plugin and its parameter values become active. A slot's settingsB says which bank is active; "
				"both banks are saved in native project data and GNUbase's entry in DAWproject files. Refuses an empty "
				"slot. The job fails if the plugin cannot save or load its state; on success its result has the slot, "
				"in one undo step named Switch plugin A/B settings that emits plugin.changed. The jobs of a slot that "
				"save or load its plugin's settings (this command's, plugin.applyCompare's, and those of the preset, "
				"copy and paste commands) run one after the other, each on what the one before it left. One that is "
				"cancelled before its turn does nothing. For a hosted instrument (pp. 982, 988), slot is its channel "
				"id; it emits channel.changed and returns the channel instead of the slot.",
				objectSchema({{"slot", idSchema}}, {"slot"}), jobResult, false},
			[this, startSettingsJob](CommandContext& context)
			{
				const PresetSlot slot = presetSlot(m_project, context.parameters());
				const ObjectId slotId = slot.id;
				const std::string plugin = slot.plugin;
				require(!plugin.empty(), "slot " + std::to_string(slotId) + " is empty");
				const auto start = std::make_shared<SettingsStart>();
				return startSettingsJob(
					"plugin.compare", {slot}, false,
					[this, start, slotId, instrument = slot.instrument]
					{
						const SettingsBanks now = settingsBanks(m_project, slotId, instrument);
						start->first = !now.otherParameters.has_value();
						const std::shared_ptr<const std::vector<uint8_t>> other = now.otherState;
						require(start->first || other != nullptr, "the slot has no other A/B settings state");
						start->saved = m_slotPresets.saveState(slotId, plugin::StateContext::Duplicate, {});
						if (!start->first)
							start->loaded = m_slotPresets.load(slotId, [other](plugins::PluginSlot& processor)
								{ return processor.loadState(*other, plugin::StateContext::Duplicate); });
					},
					[slotId, plugin, start](JobContext& job)
					{
						const LoadHoldRelease release{start->loaded.hold};
						const plugins::SlotInstances::StateResult live = start->saved.result.get();
						if (!live.ok)
							throw std::runtime_error("the plugin cannot save its settings");
						plugins::SlotInstances::PresetResult target;
						if (!start->first)
						{
							target = start->loaded.result.get();
							if (!target.ok)
								throw std::runtime_error("the plugin cannot load the other settings");
						}
						return job.command("plugin.finishCompare",
							{{"slot", slotId}, {"plugin", plugin}, {"generation", start->saved.generation},
								{"first", start->first}, {"liveState", toBase64(live.data)},
								{"state", toBase64(target.state)},
								{"parameters", pluginParametersJson(target.parameters)}});
					});
			});
		const Json pluginParameter = objectSchema(
			{{"id", {{"type", "integer"}}}, {"name", {{"type", "string"}}}, {"module", {{"type", "string"}}},
				{"unit", {{"type", "string"}}}, {"minimum", {{"type", "number"}}}, {"maximum", {{"type", "number"}}},
				{"default", {{"type", "number"}}}, {"stepCount", {{"type", "integer"}}},
				{"stepped", {{"type", "boolean"}}}, {"automatable", {{"type", "boolean"}}},
				{"hidden", {{"type", "boolean"}}}, {"readOnly", {{"type", "boolean"}}}, {"file", {{"type", "boolean"}}},
				{"value", {{"type", "number"}}}, {"interpolated", {{"type", "boolean"}}}},
			{"id", "name", "module", "unit", "minimum", "maximum", "default", "stepCount", "stepped", "automatable",
				"hidden", "readOnly", "file", "value"});
		addEdit(engine,
			{"plugin.finishCompare", 1,
				"Internal A/B settings compare job completion: stores the live plugin state the job saved in the bank "
				"being left and, on a later switch, makes the other bank active with the state and reported parameters "
				"that loading it produced, in one undo step named Switch plugin A/B settings. Refuses a slot whose "
				"plugin "
				"instance changed meanwhile. Emits plugin.changed with the slot and returns it, or channel.changed "
				"with the channel for a hosted instrument. Engine-posted work only.",
				objectSchema({{"slot", idSchema}, {"plugin", {{"type", "string"}, {"minLength", 1}}},
								 {"generation", {{"type", "integer"}, {"minimum", 0}}},
								 {"first", {{"type", "boolean"}}}, {"liveState", {{"type", "string"}}},
								 {"state", {{"type", "string"}}}, {"parameters", arraySchema(pluginParameter)}},
					{"slot", "plugin", "generation", "first", "liveState", "state", "parameters"}),
				settingsResult, false},
			"Switch plugin A/B settings",
			[this, announceSettings](Project& project, CommandContext& context)
			{
				require(context.internal(), "only an A/B settings compare job can finish it");
				const Json& parameters = context.parameters();
				const PresetSlot target = presetSlot(project, parameters);
				const ObjectId id = target.id;
				SettingsBanks slot = settingsBanks(project, id, target.instrument);
				require(target.plugin == parameters.at("plugin").get<std::string>(),
					"the slot's plugin changed while its A/B settings switched");
				require(m_slotPresets.generation &&
						m_slotPresets.generation(id) == parameters.at("generation").get<uint64_t>(),
					"the slot's plugin changed while its A/B settings switched");
				const std::optional<std::vector<uint8_t>> liveBytes =
					fromBase64(parameters.at("liveState").get<std::string>());
				require(liveBytes.has_value(), "live state isn't base64");
				const auto live = std::make_shared<const std::vector<uint8_t>>(*liveBytes);
				const bool first = parameters.at("first").get<bool>();
				keepLiveSettings(project, id, live, !first);
				// The live state has an automated or modulated parameter where its lane or signal moved it last, so the
				// bank that is left gets the parameter's own value too.
				const std::map<uint32_t, double> own = std::move(automatedStaticValues(project)[id]);
				if (!target.instrument)
					project.slots.at(id).otherValues = reportedParameterValues(project, project.slots.at(id));
				if (first)
				{
					require(!slot.otherParameters.has_value(), "the slot already has two A/B settings banks");
					slot.otherParameters = slot.parameters;
					slot.otherState = live;
					// B's own copy, as the plugin changes it from here: undo loads A's again (SlotInstances::update).
					slot.state = std::make_shared<const std::vector<uint8_t>>(*live);
					slot.settingsB = true;
				}
				else
				{
					require(slot.otherParameters.has_value(), "the slot has no other A/B settings bank");
					const std::optional<std::vector<uint8_t>> stateBytes =
						fromBase64(parameters.at("state").get<std::string>());
					require(stateBytes.has_value(), "state isn't base64");
					std::vector<PluginParameter> parsed;
					std::set<uint32_t> seen;
					for (const Json& item : parameters.at("parameters"))
					{
						PluginParameter parameter = pluginParameterFromJson(item);
						require(seen.insert(parameter.id).second,
							"duplicate plugin parameter " + std::to_string(parameter.id));
						parsed.push_back(std::move(parameter));
					}
					std::map<uint32_t, double> targetParameters = std::move(*slot.otherParameters);
					slot.otherParameters = std::move(slot.parameters);
					slot.parameters = std::move(targetParameters);
					slot.otherState = live;
					slot.state = std::make_shared<const std::vector<uint8_t>>(*stateBytes);
					slot.settingsB = !slot.settingsB;
					for (PluginParameter& parameter : parsed)
						if (const auto active = slot.parameters.find(parameter.id); active != slot.parameters.end())
						{
							parameter.value = active->second;
							parameter.fromPlugin = false;
						}
					if (parsed.empty())
						project.pluginParameters.erase(id);
					else
						project.pluginParameters[id] = std::move(parsed);
				}
				for (const auto& [parameter, value] : own)
					(*slot.otherParameters)[parameter] = value;
				if (m_slotPresets.adoptState)
					m_slotPresets.adoptState(id, slot.state);
				return announceSettings(project, context, target);
			});
		addControl(engine,
			{"plugin.applyCompare", 1,
				"Applies a slot's current settings to both of its A and B settings (reference manual p. 564) as a "
				"background job and returns its job: the live plugin's state, saved with the duplicate state context, "
				"and the active parameter values go into both banks, where a value the plugin changed itself since it "
				"was set is the plugin's current one, and the active bank stays active. A slot "
				"that has no banks yet gets both, with A active. Refuses an empty slot. The job fails if the plugin "
				"cannot save its state; on success its result has the slot, in one undo step named Apply plugin "
				"settings to A and B that emits plugin.changed. For a hosted instrument (pp. 982, 988), slot is its "
				"channel id; it emits channel.changed and returns the channel. See plugin.compare for several jobs "
				"of one slot.",
				objectSchema({{"slot", idSchema}}, {"slot"}), jobResult, false},
			[this, startSettingsJob](CommandContext& context)
			{
				const PresetSlot slot = presetSlot(m_project, context.parameters());
				const ObjectId slotId = slot.id;
				const std::string plugin = slot.plugin;
				require(!plugin.empty(), "slot " + std::to_string(slotId) + " is empty");
				const auto start = std::make_shared<SettingsStart>();
				return startSettingsJob(
					"plugin.applyCompare", {slot}, false, [this, start, slotId]
					{ start->saved = m_slotPresets.saveState(slotId, plugin::StateContext::Duplicate, {}); },
					[slotId, plugin, start](JobContext& job)
					{
						const plugins::SlotInstances::StateResult live = start->saved.result.get();
						if (!live.ok)
							throw std::runtime_error("the plugin cannot save its settings");
						return job.command("plugin.finishApplyCompare",
							{{"slot", slotId}, {"plugin", plugin}, {"generation", start->saved.generation},
								{"state", toBase64(live.data)}});
					});
			});
		addEdit(engine,
			{"plugin.finishApplyCompare", 1,
				"Internal job completion of plugin.applyCompare: stores the state the job saved and the active "
				"parameter values, the plugin's current one for a value it changed itself, in both A/B settings banks, "
				"in one undo step named Apply plugin settings to A and B. Refuses a slot whose plugin instance changed "
				"meanwhile. Emits plugin.changed with the slot and returns it, or channel.changed with the channel "
				"for a hosted instrument. Engine-posted work only.",
				objectSchema(
					{{"slot", idSchema}, {"plugin", {{"type", "string"}, {"minLength", 1}}},
						{"generation", {{"type", "integer"}, {"minimum", 0}}}, {"state", {{"type", "string"}}}},
					{"slot", "plugin", "generation", "state"}),
				settingsResult, false},
			"Apply plugin settings to A and B",
			[this, announceSettings](Project& project, CommandContext& context)
			{
				require(context.internal(), "only an A/B settings apply job can finish it");
				const Json& parameters = context.parameters();
				const PresetSlot target = presetSlot(project, parameters);
				const ObjectId id = target.id;
				SettingsBanks slot = settingsBanks(project, id, target.instrument);
				require(target.plugin == parameters.at("plugin").get<std::string>() && m_slotPresets.generation &&
						m_slotPresets.generation(id) == parameters.at("generation").get<uint64_t>(),
					"the slot's plugin changed while its settings were applied to A and B");
				const std::optional<std::vector<uint8_t>> state = fromBase64(parameters.at("state").get<std::string>());
				require(state.has_value(), "state isn't base64");
				keepLiveSettings(project, id, std::make_shared<const std::vector<uint8_t>>(*state), false);
				slot.otherState = slot.state;
				if (!target.instrument)
					project.slots.at(id).otherValues = reportedParameterValues(project, project.slots.at(id));
				slot.otherParameters = slot.parameters;
				const std::map<uint32_t, double> own = std::move(automatedStaticValues(project)[id]);
				for (const auto& [parameter, value] : own) // as when the banks switch
					(*slot.otherParameters)[parameter] = value;
				if (m_slotPresets.adoptState)
					m_slotPresets.adoptState(id, slot.state);
				return announceSettings(project, context, target);
			});
		addEdit(engine,
			{"plugin.finishPresetLoad", 1,
				"Internal preset load job completion: applies the state and parameter values that plugin.loadPreset, "
				"plugin.stepPreset or plugin.pasteSettings loaded into a slot's plugin if the slot still hosts the "
				"same plugin instance (by plugin id and generation); otherwise refuses it. Replaces the slot's state, "
				"clears the values set with parameter.set and replaces the parameters plugin.parameters reported, in "
				"one undo step named Load plugin preset, whose undo restores before, the state the plugin had when the "
				"load began, with its own changes. For a hosted instrument slot, which has its channel's id "
				"(#73), it replaces the channel's instrumentState and instrumentParameters instead. An optional preset "
				"identity records the preset as the slot's current one for plugin.stepPreset (empty clears it). Emits "
				"plugin.changed with the slot and effectPresetLoaded, or channel.changed with the channel for a hosted "
				"instrument, and returns it: the hint tells the UI of an editor's header that the preset names another "
				"one now. Engine-posted work only.",
				objectSchema({{"slot", idSchema}, {"plugin", {{"type", "string"}, {"minLength", 1}}},
								 {"generation", {{"type", "integer"}, {"minimum", 0}}}, {"state", {{"type", "string"}}},
								 {"before", {{"type", "string"}}}, {"parameters", arraySchema(pluginParameter)},
								 {"preset", {{"type", "string"}}}},
					{"slot", "plugin", "generation", "state", "parameters"}),
				{{"type", "object"},
					{"properties", {{"slot", {{"type", "object"}}}, {"channel", {{"type", "object"}}}}}},
				false},
			"Load plugin preset",
			[this, stepStates](Project& project, CommandContext& context)
			{
				require(context.internal(), "only a preset load job can finish it");
				const Json& parameters = context.parameters();
				const PresetSlot target = presetSlot(project, parameters);
				require(target.plugin == parameters.at("plugin").get<std::string>(),
					"the slot's plugin changed while the preset loaded");
				require(m_slotPresets.generation &&
						m_slotPresets.generation(target.id) == parameters.at("generation").get<uint64_t>(),
					"the slot's plugin changed while the preset loaded");
				const std::optional<std::vector<uint8_t>> state = fromBase64(parameters.at("state").get<std::string>());
				require(state.has_value(), "state isn't base64");
				std::vector<PluginParameter> parsed;
				std::set<uint32_t> seen;
				for (const Json& item : parameters.at("parameters"))
				{
					PluginParameter parameter = pluginParameterFromJson(item);
					require(
						seen.insert(parameter.id).second, "duplicate plugin parameter " + std::to_string(parameter.id));
					parsed.push_back(std::move(parameter));
				}
				const std::shared_ptr<const std::vector<uint8_t>> bytes =
					state->empty() ? nullptr : std::make_shared<const std::vector<uint8_t>>(*state);
				const std::optional<std::vector<uint8_t>> before =
					fromBase64(parameters.value("before", std::string()));
				require(before.has_value(), "before isn't base64");
				if (!before->empty())
					keepLiveSettings(project, target.id, std::make_shared<const std::vector<uint8_t>>(*before), true);
				Json described;
				if (target.instrument)
				{
					Channel& channel = project.channels.at(target.id);
					channel.instrumentParameters.clear();
					channel.instrumentState = bytes;
					if (parsed.empty())
						project.pluginParameters.erase(channel.id);
					else
						project.pluginParameters[channel.id] = std::move(parsed);
					if (m_slotPresets.adoptState)
						m_slotPresets.adoptState(channel.id, channel.instrumentState);
					described = toJson(channel);
					context.emit("channel.changed", {{"channel", described}, {"instrumentPresetLoaded", true}});
				}
				else
				{
					Slot& slot = project.slots.at(target.id);
					slot.parameters.clear();
					slot.state = bytes;
					if (parsed.empty())
						project.pluginParameters.erase(slot.id);
					else
						project.pluginParameters[slot.id] = std::move(parsed);
					if (m_slotPresets.adoptState)
						m_slotPresets.adoptState(slot.id, slot.state);
					described = describe(project, slot, m_slotStatus);
					context.emit("plugin.changed", {{"slot", described}, {"effectPresetLoaded", true}});
				}
				if (parameters.contains("preset"))
				{
					const std::string identity = parameters.at("preset").get<std::string>();
					if (identity.empty())
						stepStates->erase(target.id);
					else
						(*stepStates)[target.id] = StepState{target.plugin, identity, openedRevision()};
				}
				if (target.instrument)
					return Json{{"channel", std::move(described)}};
				return Json{{"slot", std::move(described)}};
			});
		addControl(engine,
			{"channel.fxChainPresets", 1,
				"The GNUbase FX chain presets of the user (channel.saveFxChainPreset), sorted by name: each has its "
				"name, file and the plugin ids of its insert effects from top to bottom. Unreadable files are left "
				"out.",
				objectSchema({}),
				objectSchema(
					{{"presets",
						{{"type", "array"},
							{"items",
								objectSchema({{"name", {{"type", "string"}}}, {"file", {{"type", "string"}}},
												 {"plugins", {{"type", "array"}, {"items", {{"type", "string"}}}}}},
									{"name", "file", "plugins"})}}}},
					{"presets"}),
				true},
			[&engine](CommandContext&) { return fxChainPresetsJson(engine); });
		addControl(engine,
			{"channel.saveFxChainPreset", 1,
				"Saves a channel's insert chain as a GNUbase FX chain preset named name (Save FX Chain Preset, "
				"reference manual pp. 570-571), replacing one of that name. The preset keeps the insert effects in "
				"order with their plugin ids, names, bypass and active switches, parameter values and live plugin "
				"states saved with the preset state context, and the channel's preFaderSlots divider; not its split "
				"outputs, side-chain connections or A/B banks. A parameter that automation or modulation moves is "
				"saved "
				"with its own value, and the live plugin gets its moved value back afterwards. Channels with audio and "
				"top-level busses have inserts. Runs as a background "
				"job: the job's result has name and file. The file is FX Chain Presets/<name>.json in the settings "
				"folder. Changes no project or history.",
				objectSchema({{"channel", idSchema}, {"name", {{"type", "string"}}}}, {"channel", "name"}),
				objectSchema({{"job", Jobs::schema()}}, {"job"}), false},
			[this, &engine, startSettingsJob](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ConstInsertChain inserts =
					slotsOn(std::as_const(m_project), parameters.at("channel").get<ObjectId>());
				const std::string name = parameters.at("name").get<std::string>();
				const std::filesystem::path file = fxChainPresetFile(engine, name);
				std::vector<PresetSlot> chain;
				chain.reserve(inserts.slots->size());
				for (const ObjectId id : *inserts.slots)
					chain.push_back(presetSlot(m_project, id));
				struct ChainStart
				{
					std::vector<Slot> slots;
					std::vector<plugins::SlotInstances::PendingSave> saves;
				};
				const auto start = std::make_shared<ChainStart>();
				const size_t preFaderSlots = *inserts.preFaderSlots;
				return startSettingsJob(
					"channel.saveFxChainPreset", chain, false,
					[this, start, chain]
					{
						const auto own = automatedStaticValues(m_project);
						for (const PresetSlot& slot : chain)
						{
							start->slots.push_back(m_project.slots.at(slot.id));
							const auto found = own.find(slot.id);
							start->saves.push_back(m_slotPresets.saveState(slot.id, plugin::StateContext::Preset,
								found != own.end() ? found->second : std::map<uint32_t, double>{}));
						}
					},
					[start, preFaderSlots, name, file](JobContext&)
					{
						std::vector<Slot>& slots = start->slots;
						for (size_t i = 0; i < slots.size(); ++i)
						{
							const plugins::SlotInstances::StateResult saved = start->saves[i].result.get();
							if (!saved.ok)
								throw std::runtime_error(
									"the plugin in slot " + std::to_string(slots[i].id) + " cannot save its state");
							slots[i].state = saved.data.empty()
								? nullptr
								: std::make_shared<const std::vector<uint8_t>>(saved.data.begin(), saved.data.end());
						}
						Json entries = Json::array();
						for (const Slot& slot : slots)
							entries.push_back(fxChainSlotJson(slot));
						const Json document = {{"version", g_fxChainVersion}, {"preFaderSlots", preFaderSlots},
							{"slots", std::move(entries)}};
						files::writeAtomically(file, document.dump(1, '\t'));
						return Json{{"name", name}, {"file", file.u8string()}};
					});
			});
		addControl(engine,
			{"channel.removeFxChainPreset", 1,
				"Removes a GNUbase FX chain preset of the user (channel.saveFxChainPreset). Changes no project or "
				"history; returns its name and file.",
				objectSchema({{"name", {{"type", "string"}}}}, {"name"}),
				objectSchema({{"name", {{"type", "string"}}}, {"file", {{"type", "string"}}}}, {"name", "file"}),
				false},
			[&engine](CommandContext& context)
			{
				const std::string name = context.parameters().at("name").get<std::string>();
				const std::filesystem::path file = fxChainPresetFile(engine, name);
				std::error_code error;
				require(std::filesystem::is_regular_file(file, error) && !error, "there is no FX chain preset " + name);
				require(std::filesystem::remove(file, error) && !error, "cannot remove FX chain preset " + name);
				return Json{{"name", name}, {"file", file.u8string()}};
			});
		addEdit(engine,
			{"channel.loadFxChainPreset", 1,
				"Applies a GNUbase FX chain preset (channel.saveFxChainPreset) to a channel with audio or a top-level "
				"bus (channel) in one undo "
				"step named Load FX chain preset (Load FX Chain Preset, reference manual p. 571): its inserts are "
				"replaced by copies of the preset's, with the preset's preFaderSlots divider, bypass and active "
				"switches, parameter values and states, and the automation of the plugins they replace goes with "
				"them. Split outputs and side-chain connections are left off, as for copied channel settings. Refuses "
				"a missing or unreadable preset and a preset that names an instrument or a third-party plugin in the "
				"safe mode. Emits channel.changed or bus.changed, automationLane.removed, plugin.removed and "
				"plugin.added, and returns the channel or bus and its new slots.",
				objectSchema({{"channel", idSchema}, {"name", {{"type", "string"}}}}, {"channel", "name"}),
				objectSchema({{"channel", {{"type", "object"}}}, {"bus", {{"type", "object"}}},
								 {"slots", {{"type", "array"}, {"items", {{"type", "object"}}}}}},
					{"slots"}),
				false},
			"Load FX chain preset",
			[this, &engine, &manager, &hosts](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto owner = parameters.at("channel").get<ObjectId>();
				const InsertChain chain = slotsOn(project, owner);
				const std::string name = parameters.at("name").get<std::string>();
				FxChainPreset preset = readFxChainPreset(engine, name);
				for (const Slot& slot : preset.slots)
				{
					require(processors::findBuiltinPlugin(slot.plugin) != nullptr || !hosts.deactivated(),
						"third-party plugins are deactivated: GNUbase started in safe mode");
					require(!manager.ref(slot.plugin).has_value() || !manager.isInstrument(slot.plugin),
						"the FX chain preset " + name + " has an instrument " + slot.plugin);
				}
				if (preset.preFaderSlots.has_value())
					*chain.preFaderSlots = *preset.preFaderSlots;
				replaceSlots(project, context, owner, preset.slots);
				Json slots = Json::array();
				for (const ObjectId id : *chain.slots)
					slots.push_back(describe(project, project.slots.at(id), m_slotStatus));
				Json described = announceSlotOwner(project, context, owner);
				for (const Json& slot : slots)
					context.emit("plugin.added", {{"slot", slot}});
				return Json{
					{isBus(project, owner) ? "bus" : "channel", std::move(described)}, {"slots", std::move(slots)}};
			});
		registerSlotEditorCommands(engine);
	}

	void ProjectModel::registerNoteExpressionCommands(Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		add(engine,
			{"plugin.noteExpressions", 1,
				"The note expressions a slot's plugin lists for a note input port and channel (docs/plugin-api.md, "
				"NoteExpressions): its own, with their names and ranges (#1516), and the common ones it names. Each "
				"has id, type (the name a note's expression points use: a common expression's name, or plugin<id> for "
				"the plugin's own), name, shortName, unit, minimum, maximum, default, stepCount and the flags bipolar, "
				"oneShot and absolute. port (0) and channel (0-15) name the note input port and MIDI channel, both 0 "
				"by "
				"default. Empty for a plugin that lists none, without the NoteExpressions extension or while its "
				"plugin isn't made. A hosted instrument's slot has its channel's id (#73), a built-in instrument its "
				"id. Broken entries the plugin reports are left out, as the proxy leaves them out.",
				objectSchema({{"slot", idSchema}, {"port", {{"type", "integer"}, {"minimum", 0}, {"maximum", 255}}},
								 {"channel", {{"type", "integer"}, {"minimum", 0}, {"maximum", 15}}}},
					{"slot"}),
				objectSchema(
					{{"expressions", {{"type", "array"}, {"items", noteExpressionSchema()}}}}, {"expressions"}),
				true},
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ObjectId id = parameters.at("slot").get<ObjectId>();
				const auto port = static_cast<uint32_t>(parameters.value("port", 0));
				const auto channel = static_cast<uint32_t>(parameters.value("channel", 0));
				std::string plugin;
				if (const auto slot = project.slots.find(id); slot != project.slots.end())
				{
					plugin = slot->second.plugin;
				}
				else
				{
					const auto found = project.channels.find(id);
					require(found != project.channels.end() && !found->second.instrument.empty(),
						"no slot " + std::to_string(id));
					plugin = found->second.instrument;
				}
				std::vector<plugin::NoteExpressionInfo> list;
				const processors::BuiltinInfo* info = processors::findBuiltin(plugin);
				if (info == nullptr)
					info = processors::findBuiltinPlugin(plugin);
				if (info != nullptr)
				{
					NullHost host;
					processors::BuiltinPlugin instrument(*info, host, 2);
					if (instrument.init())
						if (auto* expressions = plugin::extension<plugin::NoteExpressions>(instrument))
							list = expressions->noteExpressions(port, channel);
				}
				else if (m_slotNoteExpressions)
				{
					list = m_slotNoteExpressions(id, plugin, port, channel);
				}
				Json expressions = Json::array();
				for (const plugin::NoteExpressionInfo& each : list)
					expressions.push_back(noteExpressionJson(each));
				return Json{{"expressions", std::move(expressions)}};
			});
	}

	void ProjectModel::registerSlotEditorCommands(Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json jobResult = objectSchema({{"job", Jobs::schema()}}, {"job"});
		const Json frameSchema = objectSchema(
			{{"x", {{"type", "integer"}}}, {"y", {{"type", "integer"}}},
				{"width", {{"type", "integer"}, {"minimum", 1}}}, {"height", {{"type", "integer"}, {"minimum", 1}}}},
			{"x", "y", "width", "height"});
		const Json editorSchema = objectSchema(
			{{"slot", idSchema}, {"name", {{"type", "string"}}}, {"floating", {{"type", "boolean"}}},
				{"width", {{"type", "integer"}, {"minimum", 1}}}, {"height", {{"type", "integer"}, {"minimum", 1}}},
				{"canResize", {{"type", "boolean"}}}, {"shown", {{"type", "boolean"}}}, {"frame", frameSchema}},
			{"slot", "name", "floating", "width", "height", "canResize", "shown"});
		const auto editorName = [this](const EditorSlot& editor)
		{
			const auto slot = m_project.slots.find(editor.slot);
			if (slot == m_project.slots.end())
				return instrumentName(editor.plugin);
			return slot->second.name.empty() ? editor.plugin : slot->second.name;
		};
		const Json editorSlotSchema = objectSchema({{"slot", idSchema}}, {"slot"});
		// The jobs of the editor commands for one slot run one after the other, in the order the commands were sent:
		// each waits for the one before it to be done, so a close and an open sent without waiting announce
		// plugin.editorClosed and plugin.editorOpened in that order, whichever job thread gets there first.
		struct EditorTurn
		{
			std::shared_future<void> previous;
			std::shared_ptr<std::promise<void>> done;
			void begin() const
			{
				if (previous.valid())
					previous.wait();
			}
			void finish()
			{
				std::call_once(finished, [this] { done->set_value(); });
			}
			std::once_flag finished;
			// A job that never ran still lets the next one go on.
			~EditorTurn() { finish(); }
		};
		// Ends its turn when the job's function ends, however it does.
		struct EditorTurnEnd
		{
			const std::shared_ptr<EditorTurn>& turn;
			~EditorTurnEnd() { turn->finish(); }
		};
		const auto takeTurn = [this](ObjectId slot)
		{
			for (auto turn = m_editorJobs.begin(); turn != m_editorJobs.end();)
				turn =
					turn->first != slot && turn->second.wait_for(std::chrono::seconds(0)) == std::future_status::ready
					? m_editorJobs.erase(turn)
					: std::next(turn);
			auto done = std::make_shared<std::promise<void>>();
			std::shared_future<void> previous = std::exchange(m_editorJobs[slot], done->get_future().share());
			auto turn = std::make_shared<EditorTurn>();
			turn->previous = std::move(previous);
			turn->done = std::move(done);
			return turn;
		};
		addControl(engine,
			{"plugin.setAllowWindowResize", 1,
				"Runs the window of a slot's plugin editor without per-monitor DPI awareness, so that the OS scales it "
				"as a whole, also when the editor would take a scale: the reference manual's Allow Window to be "
				"Resized (pp. 565, 988). A plugin-specific setting, kept per plugin id in the user setting "
				"plugins.allowWindowResize, not in the project; the setting takes effect the next time the editor "
				"opens. Give the plugin's id, such as an extension's, or a slot that has it: an insert slot or a "
				"hosted instrument slot, whose slot id is the channel's id "
				"(#73). Emits settings.changed and returns the plugin and allow.",
				objectSchema({{"slot", idSchema}, {"plugin", {{"type", "string"}, {"minLength", 1}}},
								 {"allow", {{"type", "boolean"}}}},
					{"allow"}),
				objectSchema({{"plugin", {{"type", "string"}, {"minLength", 1}}}, {"allow", {{"type", "boolean"}}}},
					{"plugin", "allow"}),
				false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string plugin = editorPlugin(m_project, parameters);
				const bool allow = parameters.at("allow").get<bool>();
				engine.modifySetting(context, g_allowWindowResizeKey,
					[&plugin, allow](const Json& current)
					{
						Json plugins = current.is_object() ? current : Json::object();
						if (allow)
							plugins[plugin] = true;
						else
							plugins.erase(plugin);
						return plugins;
					});
				return Json{{"plugin", plugin}, {"allow", allow}};
			});
		addControl(engine,
			{"plugin.setEditorScale", 1,
				"Scales the editor of a slot's plugin up or down: the reference manual's User Interface Scaling (p. "
				"565). scale is a factor on top of the UI scale (the user setting ui.scale). It is kept per plugin id "
				"in the user setting plugins.editorScale, not in the project, and counts for every slot with the "
				"plugin: open editors take it at once, and plugin.editorResized follows with their new size, except "
				"LV2 editors, which take it the next time they open. The id of a built-in instrument (builtin:<id>) "
				"scales its panel. Without effect on an editor that takes no scale, "
				"as those that leave scaling to the operating system and those with Allow Window to be Resized "
				"(plugin.setAllowWindowResize). Give the plugin's id, such as an extension's, or a slot that has it: "
				"an insert slot or a "
				"hosted instrument slot, whose slot id is the channel's id (#73). Emits settings.changed and returns "
				"the plugin and the scale.",
				objectSchema({{"slot", idSchema}, {"plugin", {{"type", "string"}, {"minLength", 1}}},
								 {"scale", {{"type", "number"}, {"minimum", 0.5}, {"maximum", 4}}}},
					{"scale"}),
				objectSchema({{"plugin", {{"type", "string"}, {"minLength", 1}}}, {"scale", {{"type", "number"}}}},
					{"plugin", "scale"}),
				false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string plugin = editorPlugin(m_project, parameters);
				const auto scale = parameters.at("scale").get<double>();
				engine.modifySetting(context, g_editorScaleKey,
					[&plugin, scale](const Json& current)
					{
						Json plugins = current.is_object() ? current : Json::object();
						if (scale == 1.0)
							plugins.erase(plugin);
						else
							plugins[plugin] = scale;
						return plugins;
					});
				const double whole = engine.setting("ui.scale").get<double>() * scale;
				if (m_slotEditors.setScale)
					m_slotEditors.setScale(plugin, whole);
				extensionEditors().setScale(plugin, whole);
				return Json{{"plugin", plugin}, {"scale", scale}};
			});
		addControl(engine,
			{"plugin.setEditorOwner", 1,
				"Sets the window that the windows of the plugins' editors stay in front of while GNUbase runs natively "
				"on Wayland, where only GNUbase itself can name its windows: window is the handle that the xdg-foreign "
				"protocol gives an exported window, or empty for none. The UI sets it to the window the user was in "
				"last, and open editors on Wayland follow it. While there is one, plugin.openEditor opens the editors "
				"that can on Wayland, the others on X11. Without effect on other window systems, whose host processes "
				"find GNUbase's windows themselves. Not part of the project. Returns the window.",
				objectSchema({{"window", {{"type", "string"}, {"maxLength", 1024}}}}, {"window"}),
				objectSchema({{"window", {{"type", "string"}}}}, {"window"}), false},
			[&engine](CommandContext& context)
			{
				const auto window = context.parameters().at("window").get<std::string>();
				engine.pluginHosts().setEditorOwner(window);
				return Json{{"window", window}};
			});
		addControl(engine,
			{"plugin.openEditor", 1,
				"Opens a slot's plugin editor as a background job and returns its job. The slot is an insert slot or a "
				"hosted instrument slot, whose slot id is the channel's id (#73). The plugin's Gui extension creates "
				"and shows the editor in its host process; floating asks for a window of the plugin's own instead of "
				"one "
				"that the host process makes for it, a plugin that only has the other kind opens that, and scale is "
				"the UI scale (the user setting ui.scale by default), on top of the scale of the monitor and the "
				"plugin's own (plugin.setEditorScale). On success "
				"plugin.editorOpened follows with the slot, the plugin's name, whether it is floating, "
				"its size, whether it can be resized, whether the plugin has it shown (shown is false while the "
				"plugin hid its editor) and, for an editor in a frame window of its host process, frame: the outer "
				"rectangle of that window on the desktop (x, y, width, height), for GNUbase's editor header, in the "
				"desktop's pixels, on macOS in points from the primary monitor's upper left corner. On X11 it can be "
				"missing until the window manager has placed the window and plugin.editorFrame tells where, and on "
				"Wayland no frame has one. "
				"plugin.editorFrame announces later moves and resizes of the frame. The job's result is the "
				"same editor. If the slot's editor is already "
				"open this is a no-op that calls neither the plugin nor emits plugin.editorOpened, and the job's "
				"result is the "
				"current editor. The job fails if the plugin has no editor or cannot open it.",
				objectSchema({{"slot", idSchema}, {"floating", {{"type", "boolean"}}},
								 {"scale", {{"type", "number"}, {"exclusiveMinimum", 0}}}},
					{"slot"}),
				jobResult, false},
			[this, &engine, takeTurn, editorName](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const EditorSlot slot = findEditorSlot(m_project, parameters);
				const bool floating = parameters.value("floating", false);
				double scale = parameters.contains("scale") ? parameters.at("scale").get<double>()
															: engine.setting("ui.scale").get<double>();
				require(std::isfinite(scale) && scale > 0.0, "scale must be positive");
				const ObjectId slotId = slot.slot;
				const std::string plugin = slot.plugin;
				const auto open = m_slotEditors.open;
				require(static_cast<bool>(open), "plugin editors are not available");
				scale *= editorScaleFactor(engine, plugin);
				plugins::SlotInstances::PendingEditor pending =
					open(slotId, floating, scale, allowsWindowResize(engine, plugin));
				const auto turn = takeTurn(slotId);
				const auto result =
					std::make_shared<std::future<plugins::SlotInstances::EditorResult>>(std::move(pending.result));
				return engine.startJob("plugin.openEditor",
					[slotId, plugin, name = editorName(slot), generation = pending.generation, result, turn](
						JobContext& job)
					{
						turn->begin();
						const EditorTurnEnd end{turn};
						const plugins::SlotInstances::EditorResult opened = result->get();
						if (!opened.ok)
							throw std::runtime_error(
								opened.error.empty() ? "the plugin cannot open its editor" : opened.error);
						Json editor = {{"slot", slotId}, {"name", name}, {"floating", opened.floating},
							{"width", opened.width}, {"height", opened.height}, {"canResize", opened.canResize},
							{"shown", opened.shown}};
						Json frame = Json();
						if (opened.frame)
						{
							frame = {{"x", opened.frame->x}, {"y", opened.frame->y}, {"width", opened.frame->width},
								{"height", opened.frame->height}};
							editor["frame"] = frame;
						}
						if (!opened.changed)
							return editor;
						Json finish = {{"slot", slotId}, {"plugin", plugin}, {"generation", generation},
							{"floating", opened.floating}, {"width", opened.width}, {"height", opened.height},
							{"canResize", opened.canResize}, {"shown", opened.shown}};
						if (!frame.is_null())
							finish["frame"] = std::move(frame);
						return job.command("plugin.finishOpenEditor", std::move(finish));
					});
			});
		addControl(engine,
			{"plugin.finishOpenEditor", 1,
				"Internal open-editor job completion: announces plugin.editorOpened with the slot and editor if the "
				"slot "
				"still hosts the same plugin instance (by plugin id and generation); otherwise refuses it. Returns the "
				"editor. Engine-posted work only.",
				objectSchema(
					{{"slot", idSchema}, {"plugin", {{"type", "string"}, {"minLength", 1}}},
						{"generation", {{"type", "integer"}, {"minimum", 0}}}, {"floating", {{"type", "boolean"}}},
						{"width", {{"type", "integer"}, {"minimum", 1}}},
						{"height", {{"type", "integer"}, {"minimum", 1}}}, {"canResize", {{"type", "boolean"}}},
						{"shown", {{"type", "boolean"}}}, {"frame", frameSchema}},
					{"slot", "plugin", "generation", "floating", "width", "height", "canResize", "shown"}),
				editorSchema, false},
			[this, editorName](CommandContext& context)
			{
				require(context.internal(), "only an editor open job can finish it");
				const Json& parameters = context.parameters();
				const EditorSlot slot = findEditorSlot(m_project, parameters);
				require(slot.plugin == parameters.at("plugin").get<std::string>(),
					"the slot's plugin changed while the editor opened");
				require(m_slotEditors.generation &&
						m_slotEditors.generation(slot.slot) == parameters.at("generation").get<uint64_t>(),
					"the slot's plugin changed while the editor opened");
				Json editor = {{"slot", slot.slot}, {"name", editorName(slot)}, {"floating", parameters.at("floating")},
					{"width", parameters.at("width")}, {"height", parameters.at("height")},
					{"canResize", parameters.at("canResize")}, {"shown", parameters.at("shown")}};
				if (parameters.contains("frame") && parameters.at("frame").is_object())
					editor["frame"] = parameters.at("frame");
				context.emit("plugin.editorOpened", editor);
				return editor;
			});
		addControl(engine,
			{"plugin.closeEditor", 1,
				"Closes a slot's plugin editor as a background job and returns its job. The slot is an insert slot or "
				"a hosted instrument slot, whose slot id is the channel's id (#73). If the slot has no editor open "
				"this is a no-op that calls neither the plugin nor emits plugin.editorClosed, and the job's result "
				"has the slot. On success plugin.editorClosed follows with the slot, and the job's result has the "
				"slot.",
				editorSlotSchema, jobResult, false},
			[this, &engine, takeTurn](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const EditorSlot slot = findEditorSlot(m_project, parameters);
				const ObjectId slotId = slot.slot;
				const auto close = m_slotEditors.close;
				require(static_cast<bool>(close), "plugin editors are not available");
				plugins::SlotInstances::PendingEditor pending = close(slotId);
				const auto turn = takeTurn(slotId);
				const auto result =
					std::make_shared<std::future<plugins::SlotInstances::EditorResult>>(std::move(pending.result));
				return engine.startJob("plugin.closeEditor",
					[slotId, result, turn](JobContext& job)
					{
						turn->begin();
						const EditorTurnEnd end{turn};
						const plugins::SlotInstances::EditorResult closed = result->get();
						if (!closed.ok)
							throw std::runtime_error(
								closed.error.empty() ? "the plugin cannot close its editor" : closed.error);
						if (!closed.changed)
							return Json{{"slot", slotId}};
						return job.command("plugin.finishCloseEditor", {{"slot", slotId}});
					});
			});
		addControl(engine,
			{"plugin.finishCloseEditor", 1,
				"Internal close-editor job completion: announces plugin.editorClosed with the slot and returns the "
				"slot. "
				"Engine-posted work only.",
				editorSlotSchema, editorSlotSchema, false},
			[this](CommandContext& context)
			{
				require(context.internal(), "only an editor close job can finish it");
				const EditorSlot slot = findEditorSlot(m_project, context.parameters());
				context.emit("plugin.editorClosed", {{"slot", slot.slot}});
				return Json{{"slot", slot.slot}};
			});
		const Json editorSizeSchema =
			objectSchema({{"slot", idSchema}, {"width", {{"type", "integer"}, {"minimum", 1}}},
							 {"height", {{"type", "integer"}, {"minimum", 1}}}},
				{"slot", "width", "height"});
		const Json editorShownSchema =
			objectSchema({{"slot", idSchema}, {"shown", {{"type", "boolean"}}}}, {"slot", "shown"});
		addControl(engine,
			{"plugin.setEditorShown", 1,
				"Shows or hides a slot's plugin editor as a background job and returns its job. The slot is an insert "
				"slot or a hosted instrument slot, whose slot id is the channel's id (#73), and its editor must be "
				"open by plugin.openEditor. On success plugin.editorShown or plugin.editorHidden follows with the "
				"slot, and "
				"the job's result has the slot and shown. Asking for the state the editor has already is a no-op that "
				"calls neither the plugin nor emits an event, and the job's result is the current state. The job fails "
				"if the slot has no plugin, the plugin failed, the editor isn't open, the plugin has no editor or the "
				"plugin refuses to show or hide it.",
				editorShownSchema, jobResult, false},
			[this, &engine, takeTurn](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const EditorSlot slot = findEditorSlot(m_project, parameters);
				const bool shown = parameters.at("shown").get<bool>();
				const ObjectId slotId = slot.slot;
				const std::string plugin = slot.plugin;
				const auto setShown = m_slotEditors.setShown;
				require(static_cast<bool>(setShown), "plugin editors are not available");
				plugins::SlotInstances::PendingEditor pending = setShown(slotId, shown);
				const auto turn = takeTurn(slotId);
				const auto result =
					std::make_shared<std::future<plugins::SlotInstances::EditorResult>>(std::move(pending.result));
				return engine.startJob("plugin.setEditorShown",
					[slotId, plugin, generation = pending.generation, shown, result, turn](JobContext& job)
					{
						turn->begin();
						const EditorTurnEnd end{turn};
						const plugins::SlotInstances::EditorResult changed = result->get();
						if (!changed.ok)
						{
							if (!changed.error.empty())
								throw std::runtime_error(changed.error);
							throw std::runtime_error(
								shown ? "the plugin cannot show its editor" : "the plugin cannot hide its editor");
						}
						if (!changed.changed)
							return Json{{"slot", slotId}, {"shown", changed.shown}};
						return job.command("plugin.finishSetEditorShown",
							{{"slot", slotId}, {"plugin", plugin}, {"generation", generation},
								{"shown", changed.shown}});
					});
			});
		addControl(engine,
			{"plugin.finishSetEditorShown", 1,
				"Internal set-editor-shown job completion: announces plugin.editorShown or plugin.editorHidden with "
				"the slot if the slot still hosts the same plugin instance (by plugin id and generation); otherwise "
				"refuses it. Returns the slot and shown state. Engine-posted work only.",
				objectSchema(
					{{"slot", idSchema}, {"plugin", {{"type", "string"}, {"minLength", 1}}},
						{"generation", {{"type", "integer"}, {"minimum", 0}}}, {"shown", {{"type", "boolean"}}}},
					{"slot", "plugin", "generation", "shown"}),
				editorShownSchema, false},
			[this](CommandContext& context)
			{
				require(context.internal(), "only an editor shown job can finish it");
				const Json& parameters = context.parameters();
				const EditorSlot slot = findEditorSlot(m_project, parameters);
				require(slot.plugin == parameters.at("plugin").get<std::string>(),
					"the slot's plugin changed while the editor was shown or hidden");
				require(m_slotEditors.generation &&
						m_slotEditors.generation(slot.slot) == parameters.at("generation").get<uint64_t>(),
					"the slot's plugin changed while the editor was shown or hidden");
				const bool shown = parameters.at("shown").get<bool>();
				context.emit(shown ? "plugin.editorShown" : "plugin.editorHidden", {{"slot", slot.slot}});
				return Json{{"slot", slot.slot}, {"shown", shown}};
			});
		addControl(engine,
			{"plugin.resizeEditor", 1,
				"Resizes a slot's plugin editor as a background job and returns its job. The slot is an insert slot or "
				"a hosted instrument slot, whose slot id is the channel's id (#73). The plugin's Gui extension adjusts "
				"the requested width and height to the nearest size it takes, sets it and reports the editor's "
				"size in its host process. The slot's editor must be open; the tracked size follows the plugin's "
				"reported size. On success plugin.editorResized follows with the slot and the resulting width and "
				"height, and the job's result is the same size. The job fails if the slot has no plugin, the plugin "
				"failed, the slot's editor isn't open, the editor cannot be resized or the plugin refuses the size.",
				editorSizeSchema, jobResult, false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const EditorSlot slot = findEditorSlot(m_project, parameters);
				const uint32_t width = parameters.at("width").get<uint32_t>();
				const uint32_t height = parameters.at("height").get<uint32_t>();
				const ObjectId slotId = slot.slot;
				const std::string plugin = slot.plugin;
				const auto resize = m_slotEditors.resize;
				require(static_cast<bool>(resize), "plugin editors are not available");
				plugins::SlotInstances::PendingEditor pending = resize(slotId, width, height);
				const auto result =
					std::make_shared<std::future<plugins::SlotInstances::EditorResult>>(std::move(pending.result));
				return engine.startJob("plugin.resizeEditor",
					[slotId, plugin, generation = pending.generation, result](JobContext& job)
					{
						const plugins::SlotInstances::EditorResult resized = result->get();
						if (!resized.ok)
							throw std::runtime_error(
								resized.error.empty() ? "the plugin cannot resize its editor" : resized.error);
						return job.command("plugin.finishResizeEditor",
							{{"slot", slotId}, {"plugin", plugin}, {"generation", generation}, {"width", resized.width},
								{"height", resized.height}});
					});
			});
		addControl(engine,
			{"plugin.saveEditorScreenshot", 1,
				"Saves a picture of a slot's plugin editor as a PNG file at path, as a background job, and returns its "
				"job, whose result has the slot, the path, and the picture's width and height in the editor's pixels. "
				"The slot is an insert slot or a hosted instrument slot, whose slot id is the channel's id (#73). Its "
				"editor must be open and shown in a frame window of its host process, not floating "
				"(plugin.openEditor); the picture shows the plugin's own part of the window, also while other windows "
				"cover it or no monitor shows it. There is none of an editor in a frame on Wayland, which no program "
				"can take a picture of. The job fails without such an editor and where the file can't be "
				"written. Over MCP, the tool plugin_editorScreenshot returns the picture itself.",
				objectSchema({{"slot", idSchema}, {"path", {{"type", "string"}, {"minLength", 1}}}}, {"slot", "path"}),
				jobResult, false},
			[this, &engine, takeTurn](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ObjectId slot = findEditorSlot(m_project, parameters).slot;
				const std::string path = parameters.at("path").get<std::string>();
				require(static_cast<bool>(m_slotEditors.capture), "plugin editors are not available");
				const auto capture =
					std::make_shared<std::future<plugins::SlotInstances::EditorCapture>>(m_slotEditors.capture(slot));
				// In turn with the jobs that open and close the editor.
				return engine.startJob("plugin.saveEditorScreenshot",
					[slot, path, capture, turn = takeTurn(slot)](JobContext& /*job*/)
					{
						turn->begin();
						const EditorTurnEnd end{turn};
						const plugins::SlotInstances::EditorCapture taken = capture->get();
						if (!taken.error.empty())
							throw std::runtime_error(taken.error);
						writePng(taken.image, std::filesystem::u8path(path));
						return Json{{"slot", slot}, {"path", path}, {"width", taken.image.width},
							{"height", taken.image.height}};
					});
			});
		addControl(engine,
			{"plugin.finishResizeEditor", 1,
				"Internal resize-editor job completion: announces plugin.editorResized with the slot and size if the "
				"slot still hosts the same plugin instance (by plugin id and generation); otherwise refuses it. "
				"Returns "
				"the size. Engine-posted work only.",
				objectSchema({{"slot", idSchema}, {"plugin", {{"type", "string"}, {"minLength", 1}}},
								 {"generation", {{"type", "integer"}, {"minimum", 0}}},
								 {"width", {{"type", "integer"}, {"minimum", 1}}},
								 {"height", {{"type", "integer"}, {"minimum", 1}}}},
					{"slot", "plugin", "generation", "width", "height"}),
				editorSizeSchema, false},
			[this](CommandContext& context)
			{
				require(context.internal(), "only an editor resize job can finish it");
				const Json& parameters = context.parameters();
				const EditorSlot slot = findEditorSlot(m_project, parameters);
				require(slot.plugin == parameters.at("plugin").get<std::string>(),
					"the slot's plugin changed while the editor resized");
				require(m_slotEditors.generation &&
						m_slotEditors.generation(slot.slot) == parameters.at("generation").get<uint64_t>(),
					"the slot's plugin changed while the editor resized");
				Json resized = {
					{"slot", slot.slot}, {"width", parameters.at("width")}, {"height", parameters.at("height")}};
				context.emit("plugin.editorResized", resized);
				return resized;
			});
	}
}
