// SPDX-License-Identifier: GPL-3.0-or-later
// Mixer snapshots (#542, reference manual pp. 444, 451-454): up to ten saved states of the audio-related channels'
// and busses' settings, recalled in one undo step.
#include "engine/document/mixersnapshots.h"

#include "engine/document/channelsettings.h"
#include "engine/document/document.h"
#include "engine/document/mixerviews.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/processors/builtin.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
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

		bool isVca(const Project& project, const Channel& channel)
		{
			return project.trackById.at(channel.track).type == TrackType::Vca;
		}

		// The settings of the busses and of the channels with audio, and the VCA faders; MIDI channels have none.
		std::vector<SnapshotChannel> capture(const Project& project, const ProjectModel& model)
		{
			std::vector<ObjectId> inserts; // without the hosted instruments, which a snapshot doesn't save
			inserts.reserve(project.slots.size());
			for (const auto& [id, slot] : project.slots)
				inserts.push_back(id);
			const plugins::SlotInstances::LiveStates states = model.liveStates(inserts);
			std::vector<SnapshotChannel> channels;
			for (const Bus& bus : project.busses)
			{
				SnapshotChannel saved;
				saved.id = bus.id;
				saved.volume = bus.volume;
				saved.sections = bus.sections;
				for (const ObjectId slot : bus.slots)
					saved.slots.push_back(liveSlot(project, states, slot));
				saved.preFaderSlots = bus.preFaderSlots;
				channels.push_back(std::move(saved));
			}
			for (const auto& [id, channel] : project.channels)
			{
				const bool vca = isVca(project, channel);
				if (channel.format == ChannelFormat::None && !vca)
					continue;
				SnapshotChannel saved;
				saved.id = id;
				saved.volume = channel.volume;
				if (!vca)
				{
					saved.pan = channel.pan;
					saved.panner = channel.panner;
					saved.channelPanner = channel.channelPanner;
					saved.panLeft = channel.panLeft;
					saved.panRight = channel.panRight;
					saved.panBypass = channel.panBypass;
					saved.sections = channel.sections;
					saved.sends = channel.sends;
					for (const ObjectId slot : channel.slots)
						saved.slots.push_back(liveSlot(project, states, slot));
					saved.preFaderSlots = channel.preFaderSlots;
				}
				channels.push_back(std::move(saved));
			}
			return channels;
		}

		// What a recall gives back (the snapshot recall settings, p. 454).
		struct RecallSettings
		{
			bool pre = true; // the filters, the gain and the phase
			bool inserts = true;
			bool eq = true;
			bool strip = true; // the gate, the compressor and the limiter
			bool sends = true;
			bool pan = true;
			bool volume = true;
		};

		void recallSections(ChannelSections& to, const ChannelSections& from, const RecallSettings& what)
		{
			if (what.pre)
			{
				to.gain = from.gain;
				to.phase = from.phase;
				to.lowCut = from.lowCut;
				to.highCut = from.highCut;
			}
			if (what.eq)
			{
				to.eqBypass = from.eqBypass;
				to.eq = from.eq;
			}
			if (what.strip)
			{
				to.gate = from.gate;
				to.compressor = from.compressor;
				to.limiter = from.limiter;
				to.modules = from.modules;
				to.stripOrder = from.stripOrder;
				to.stripPreInserts = from.stripPreInserts;
			}
		}

		// Whether the inserts are the saved ones, apart from their ids and from what their hosted plugins hold, if the
		// snapshot has it (restorePlugins).
		bool sameInserts(const Project& project, const std::vector<ObjectId>& slots, const std::vector<Slot>& saved)
		{
			if (slots.size() != saved.size())
				return false;
			for (size_t i = 0; i < saved.size(); ++i)
			{
				const Slot& current = project.slots.at(slots[i]);
				Slot slot = saved[i];
				slot.id = current.id;
				slot.channel = current.channel;
				if (slot.state && processors::findBuiltinPlugin(slot.plugin) == nullptr)
				{
					slot.state = current.state;
					slot.parameters = current.parameters;
				}
				if (!(slot == current))
					return false;
			}
			return true;
		}

		// Gives the hosted plugins of inserts that are the saved ones the settings saved, unless they have them. The
		// slots stay, with their automation: a plugin's state often differs only by what automation played last.
		void restorePlugins(const ProjectModel& model, Project& project, const std::vector<ObjectId>& slots,
			const std::vector<Slot>& saved, const plugins::SlotInstances::LiveStates& states, CommandContext& context)
		{
			for (size_t i = 0; i < saved.size(); ++i)
			{
				Slot& slot = project.slots.at(slots[i]);
				if (!saved[i].state || processors::findBuiltinPlugin(slot.plugin) != nullptr)
					continue;
				const Slot now = liveSlot(project, states, slot.id);
				if (now.state && *now.state == *saved[i].state && now.parameters == saved[i].parameters)
					continue;
				// A copy, as the plugin may have been made with this very state and changed itself since: only another
				// one makes it again (SlotInstances::update).
				slot.state = std::make_shared<const std::vector<uint8_t>>(*saved[i].state);
				slot.parameters = saved[i].parameters;
				project.pluginParameters.erase(slot.id); // the new plugin reports its own
				context.emit("plugin.changed", {{"slot", model.describeSlot(project, slot.id)}});
			}
		}

		void recallBus(const ProjectModel& model, Project& project, Bus& bus, const SnapshotChannel& saved,
			const RecallSettings& what, const plugins::SlotInstances::LiveStates& states, CommandContext& context)
		{
			const Bus before = bus;
			if (what.volume)
				bus.volume = std::clamp(saved.volume, g_minChannelVolume, project.maxVolume);
			recallSections(bus.sections, saved.sections, what);
			if (what.inserts && insertChain(project, bus.id))
			{
				bus.preFaderSlots = saved.preFaderSlots;
				if (sameInserts(project, bus.slots, saved.slots))
					restorePlugins(model, project, bus.slots, saved.slots, states, context);
				else
					replaceSlots(project, context, bus.id, saved.slots);
				if (bus.slots != before.slots || bus.preFaderSlots != before.preFaderSlots)
				{
					context.emit("bus.changed", {{"bus", toJson(bus)}});
					if (bus.slots != before.slots)
						for (const ObjectId slot : bus.slots)
							context.emit("plugin.added", {{"slot", model.describeSlot(project, slot)}});
					return;
				}
			}
			if (!(bus.sections == before.sections))
				context.emit("bus.sections.changed", {{"bus", toJson(bus)}});
			else if (bus.volume != before.volume)
				context.emit("bus.volume.changed", {{"bus", toJson(bus)}});
		}

		// Inserts that are as saved stay, so that their plugins keep their automation. The sends' destinations are
		// checked once every recalled channel has its saved sends (keepSendableDestinations). Returns whether the
		// inserts were replaced.
		bool recallChannel(const ProjectModel& model, Project& project, ObjectId id, const SnapshotChannel& saved,
			const RecallSettings& what, const plugins::SlotInstances::LiveStates& states, CommandContext& context)
		{
			Channel& channel = project.channels.at(id);
			if (what.volume)
				channel.volume = std::clamp(saved.volume, g_minChannelVolume, project.maxVolume);
			if (isVca(project, channel))
				return false;
			if (what.pan)
			{
				channel.pan = saved.pan;
				channel.panner = saved.panner;
				channel.channelPanner = saved.channelPanner;
				channel.panLeft = saved.panLeft;
				channel.panRight = saved.panRight;
				channel.panBypass = saved.panBypass;
				channel.sections.surround = saved.sections.surround;
				channel.sections.speakers = saved.sections.speakers;
				// The converter stands in for the panner, so it is part of the pan (p. 835).
				channel.sections.converter = saved.sections.converter;
			}
			recallSections(channel.sections, saved.sections, what);
			if (what.sends)
			{
				channel.sends = saved.sends;
				for (Send& send : channel.sends)
					send.level = std::clamp(send.level, g_minChannelVolume, project.maxVolume);
			}
			if (!what.inserts)
				return false;
			if (saved.preFaderSlots != channel.preFaderSlots)
				channel.preFaderSlots = saved.preFaderSlots;
			if (sameInserts(project, channel.slots, saved.slots))
			{
				restorePlugins(model, project, channel.slots, saved.slots, states, context);
				return false;
			}
			replaceSlots(project, context, id, saved.slots);
			return true;
		}

		// A recalled send keeps its destination only where the channel may still send, as channel.pasteSettings
		// does. Checked against the sends of all recalled channels as saved, so the order of the recall doesn't
		// matter.
		void keepSendableDestinations(Project& project, ObjectId id)
		{
			for (Send& send : project.channels.at(id).sends)
			{
				if (send.destination != 0 &&
					(!isRouteDestination(project, send.destination, send.sideChainInput) ||
						routingLoops(project, id, send.destination)))
					send.destination = 0;
				if (!isSideChainDestination(project, send.destination, send.sideChainInput))
					send.sideChainInput = 0;
			}
		}

		// Whether the channel's track has automation data: a lane with points (pp. 452-453: a recall to a channel
		// that contains automation data warns, as plug-in automation the recall deletes goes with the inserts).
		bool hasAutomation(const Project& project, const Channel& channel)
		{
			return std::any_of(project.automation.begin(), project.automation.end(), [&channel](const auto& entry)
				{ return entry.second.track == channel.track && !entry.second.points.empty(); });
		}

		// The channels and busses a recall is limited to (Selected Channels only), when the parameters give them.
		std::optional<std::set<ObjectId>> channelsOnly(const Project& project, const Json& parameters)
		{
			if (!parameters.contains("channels"))
				return std::nullopt;
			std::optional<std::set<ObjectId>> only = parameters.at("channels").get<std::set<ObjectId>>();
			for (const ObjectId id : *only)
				require(!mixerChannelType(project, id).empty(),
					"no channel or bus " + std::to_string(id) + " in the project");
			return only;
		}

		// The recalled channels that have automation data, read before the recall changes or deletes any of it
		// (pp. 452-453): the recall warns for them, as snapshots don't save automation.
		Json automationOf(
			const Project& project, const MixerSnapshot& snapshot, const std::optional<std::set<ObjectId>>& only)
		{
			Json automation = Json::array();
			for (const SnapshotChannel& saved : snapshot.channels)
			{
				if (only && only->count(saved.id) == 0)
					continue;
				const auto channel = project.channels.find(saved.id);
				if (channel != project.channels.end() && hasAutomation(project, channel->second))
					automation.push_back(saved.id);
			}
			return automation;
		}

		Json snapshotJson(const Project& project, size_t index)
		{
			const MixerSnapshot& snapshot = project.mixerSnapshots.at(index);
			return {{"snapshot", index + 1}, {"name", snapshot.name}, {"notes", snapshot.notes}};
		}

		Json snapshotsJson(const Project& project)
		{
			Json snapshots = Json::array();
			for (size_t i = 0; i < project.mixerSnapshots.size(); ++i)
				snapshots.push_back(snapshotJson(project, i));
			return {{"snapshots", std::move(snapshots)}};
		}

		// The snapshot a command's "snapshot" names, from 1.
		size_t snapshotIndex(const Project& project, const Json& parameters)
		{
			const auto number = parameters.at("snapshot").get<size_t>();
			require(number >= 1 && number <= project.mixerSnapshots.size(), "no snapshot " + std::to_string(number));
			return number - 1;
		}

		// The snapshot changed: mixer.snapshots.changed with the list, and the snapshot as the result.
		Json announce(const Project& project, size_t index, CommandContext& context)
		{
			context.emit("mixer.snapshots.changed", snapshotsJson(project));
			return snapshotJson(project, index);
		}
	}

	void registerMixerSnapshotCommands(ProjectModel& model, Engine& engine)
	{
		const Json numberSchema = {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxMixerSnapshots}};
		const Json textSchema = {{"type", "string"}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json snapshotSchema = {{"type", "object"},
			{"properties", {{"snapshot", numberSchema}, {"name", textSchema}, {"notes", textSchema}}},
			{"required", {"snapshot", "name", "notes"}}};
		const Json numberOnly = {{"type", "object"}, {"properties", {{"snapshot", numberSchema}}},
			{"required", {"snapshot"}}, {"additionalProperties", false}};
		const std::string what =
			"the fader, the pan, the pre section (filters, gain and phase), the equalizer, the strip modules, the "
			"sends "
			"and the inserts of the channels with audio, the faders of the VCA channels, and the faders, pre sections, "
			"equalizers and strip modules of the busses, with the inserts of top-level busses; not MIDI channels and "
			"not "
			"automation";

		engine.registerCommand(
			{"mixer.snapshots", 1,
				"The mixer snapshots (reference manual p. 444), numbered from 1 in the order they "
				"were saved, with their names and notes.",
				{{"type", "object"}, {"additionalProperties", false}},
				{{"type", "object"}, {"properties", {{"snapshots", {{"type", "array"}, {"items", snapshotSchema}}}}},
					{"required", {"snapshots"}}},
				true},
			[&model](CommandContext&) { return snapshotsJson(model.project()); });

		const Json channelsSchema = {{"type", "array"}, {"items", {{"type", "integer"}}}};
		engine.registerCommand(
			{"mixer.snapshotAutomation", 1,
				"Which of a mixer snapshot's recalled channels contain automation data (reference manual pp. 452-454): "
				"automation is not saved in snapshots, so a recall to one of them warns before it might delete plug-in "
				"automation. channels (ids of channels and busses), when given, limits the answer to those (Selected "
				"Channels only). Read-only: nothing is recalled.",
				{{"type", "object"}, {"properties", {{"snapshot", numberSchema}, {"channels", channelsSchema}}},
					{"required", {"snapshot"}}, {"additionalProperties", false}},
				{{"type", "object"}, {"properties", {{"automation", channelsSchema}}}, {"required", {"automation"}}},
				true},
			[&model](CommandContext& context)
			{
				const Project& project = model.project();
				const Json& parameters = context.parameters();
				const MixerSnapshot& snapshot = project.mixerSnapshots.at(snapshotIndex(project, parameters));
				return Json{{"automation", automationOf(project, snapshot, channelsOnly(project, parameters))}};
			});

		model.addEdit(engine,
			{"mixer.saveSnapshot", 1,
				"Save Mixer Snapshot (reference manual p. 451): saves " + what + ", as snapshot " +
					"number count + 1, up to " + std::to_string(g_maxMixerSnapshots) +
					". name defaults to \"Snapshot <number>\", notes to none. Snapshots are settings saved with the "
					"project, not undo steps, like the mixers' views. Emits mixer.snapshots.changed with the list; "
					"returns the snapshot.",
				{{"type", "object"}, {"properties", {{"name", textSchema}, {"notes", textSchema}}},
					{"additionalProperties", false}},
				snapshotSchema, false},
			"Save Mixer Snapshot",
			[&model](Project& project, CommandContext& context)
			{
				require(project.mixerSnapshots.size() < g_maxMixerSnapshots,
					"there are " + std::to_string(g_maxMixerSnapshots) +
						" snapshots already: mixer.updateSnapshot updates one");
				const Json& parameters = context.parameters();
				MixerSnapshot snapshot;
				snapshot.name =
					parameters.value("name", "Snapshot " + std::to_string(project.mixerSnapshots.size() + 1));
				require(!snapshot.name.empty(), "a snapshot needs a name");
				snapshot.notes = parameters.value("notes", std::string());
				snapshot.channels = capture(project, model);
				project.mixerSnapshots.push_back(std::move(snapshot));
				return announce(project, project.mixerSnapshots.size() - 1, context);
			});

		model.addEdit(engine,
			{"mixer.updateSnapshot", 1,
				"Update Selected Snapshot (reference manual p. 451): the snapshot saves " + what +
					" again, as they are now, keeping its name and notes. Emits mixer.snapshots.changed; returns the "
					"snapshot. Settings the snapshot already has change nothing: no event, and the project doesn't "
					"count "
					"as modified.",
				numberOnly, snapshotSchema, false},
			"Update Mixer Snapshot",
			[&model](Project& project, CommandContext& context)
			{
				const size_t index = snapshotIndex(project, context.parameters());
				std::vector<SnapshotChannel> channels = capture(project, model);
				// The snapshot the settings already have changes nothing (#1258).
				if (channels == project.mixerSnapshots[index].channels)
				{
					context.markUnchanged();
					return snapshotJson(project, index);
				}
				project.mixerSnapshots[index].channels = std::move(channels);
				return announce(project, index, context);
			});

		model.addEdit(engine,
			{"mixer.setSnapshot", 1,
				"Renames a mixer snapshot or changes its notes (reference manual pp. 451, 453); what isn't given "
				"stays. Emits mixer.snapshots.changed; returns the snapshot. The name and notes the snapshot has "
				"already change nothing: no event, and the project doesn't count as modified.",
				{{"type", "object"},
					{"properties", {{"snapshot", numberSchema}, {"name", textSchema}, {"notes", textSchema}}},
					{"required", {"snapshot"}}, {"additionalProperties", false}},
				snapshotSchema, false},
			"Change Mixer Snapshot",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const size_t index = snapshotIndex(project, parameters);
				MixerSnapshot& snapshot = project.mixerSnapshots[index];
				const std::string name = parameters.value("name", snapshot.name);
				require(!name.empty(), "a snapshot needs a name");
				const std::string notes = parameters.value("notes", snapshot.notes);
				// The name and notes it has change nothing (#1258).
				if (name == snapshot.name && notes == snapshot.notes)
				{
					context.markUnchanged();
					return snapshotJson(project, index);
				}
				snapshot.name = name;
				snapshot.notes = notes;
				return announce(project, index, context);
			});

		model.addEdit(engine,
			{"mixer.recallSnapshot", 1,
				"Recall Snapshot (reference manual pp. 452-454): gives the channels and busses what the snapshot "
				"saved of " +
					what +
					", in one undo step. The recall settings choose what: pre, inserts, eq, strip (the strip "
					"modules), sends, pan and volume, all true by default; channels (ids of channels and busses), "
					"when given, recalls only those (Selected Channels only). Channels and busses added after the save "
					"stay as they are, those removed since are left out. Inserts that are as saved stay, with the "
					"automation of their plugins, and so do those where only hosted plugins' settings differ, which "
					"get the saved ones; the others are replaced by copies of the saved ones, whose plugins' "
					"automation goes. A send keeps its destination only if the channel may still send there. Emits "
					"channel.changed, bus.volume.changed, bus.sections.changed, automationLane.removed, "
					"plugin.removed, "
					"plugin.added, plugin.changed and mixer.snapshotRecalled with the snapshot, its name, the recalled "
					"channels and "
					"busses and those of them that had automation data. Returns the channels and busses recalled, and "
					"of them the ones that contain automation data (automation): snapshots don't save automation, so a "
					"recall to one of them warns (pp. 452-454).",
				{{"type", "object"},
					{"properties",
						{{"snapshot", numberSchema}, {"pre", booleanSchema}, {"inserts", booleanSchema},
							{"eq", booleanSchema}, {"strip", booleanSchema}, {"sends", booleanSchema},
							{"pan", booleanSchema}, {"volume", booleanSchema},
							{"channels", {{"type", "array"}, {"items", {{"type", "integer"}}}}}}},
					{"required", {"snapshot"}}, {"additionalProperties", false}},
				{{"type", "object"},
					{"properties",
						{{"channels", {{"type", "array"}, {"items", {{"type", "integer"}}}}},
							{"automation", {{"type", "array"}, {"items", {{"type", "integer"}}}}}}},
					{"required", {"channels", "automation"}}},
				false},
			"Recall Mixer Snapshot",
			[&model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const size_t index = snapshotIndex(project, parameters);
				const MixerSnapshot snapshot = project.mixerSnapshots.at(index);
				RecallSettings what;
				for (auto [key, value] : {std::pair{"pre", &what.pre}, std::pair{"inserts", &what.inserts},
						 std::pair{"eq", &what.eq}, std::pair{"strip", &what.strip}, std::pair{"sends", &what.sends},
						 std::pair{"pan", &what.pan}, std::pair{"volume", &what.volume}})
					*value = parameters.value(key, true);
				const std::optional<std::set<ObjectId>> only = channelsOnly(project, parameters);
				// Read before the recall changes any of it; mixer.snapshotAutomation answers the same without
				// recalling.
				Json automation = automationOf(project, snapshot, only);
				std::vector<ObjectId> slots;
				if (what.inserts)
					for (const SnapshotChannel& saved : snapshot.channels)
						if (const InsertChain chain = insertChain(project, saved.id);
							chain && (!only || only->count(saved.id) != 0))
							slots.insert(slots.end(), chain.slots->begin(), chain.slots->end());
				const plugins::SlotInstances::LiveStates states = model.liveStates(slots);
				Json recalled = Json::array();
				std::vector<std::pair<Channel, bool>> changed; // each recalled channel before, and if its inserts went
				for (const SnapshotChannel& saved : snapshot.channels)
				{
					if (only && only->count(saved.id) == 0)
						continue;
					const auto bus = std::find_if(project.busses.begin(), project.busses.end(),
						[&saved](const Bus& candidate) { return candidate.id == saved.id; });
					if (bus != project.busses.end())
					{
						recallBus(model, project, *bus, saved, what, states, context);
						recalled.push_back(saved.id);
					}
					else if (const auto channel = project.channels.find(saved.id); channel != project.channels.end())
					{
						Channel before = channel->second;
						const bool replaced = recallChannel(model, project, saved.id, saved, what, states, context);
						changed.emplace_back(std::move(before), replaced);
						recalled.push_back(saved.id);
					}
				}
				if (what.sends)
					for (const auto& entry : changed)
						keepSendableDestinations(project, entry.first.id);
				for (const auto& [before, replaced] : changed)
				{
					const Channel& after = project.channels.at(before.id);
					if (after == before)
						continue;
					context.emit("channel.changed", {{"channel", toJson(after)}});
					if (replaced)
						for (const ObjectId slot : after.slots)
							context.emit("plugin.added", {{"slot", model.describeSlot(project, slot)}});
				}
				// The mixers say that the snapshot was recalled (pp. 452-453).
				context.emit("mixer.snapshotRecalled",
					{{"snapshot", index + 1}, {"name", snapshot.name}, {"channels", recalled},
						{"automation", automation}});
				return Json{{"channels", std::move(recalled)}, {"automation", std::move(automation)}};
			});
	}
}
