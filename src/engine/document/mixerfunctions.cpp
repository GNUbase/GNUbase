// SPDX-License-Identifier: GPL-3.0-or-later
// The mixer Functions menu's items that change channels (#542, docs/features/mixer-window.md, reference manual
// pp. 461-463): mixer.resetChannels (Reset Mixer Channels, p. 462) and mixer.saveChannels and mixer.loadChannels
// (Save and Load Selected Channels, pp. 462-463), which keep the selected channels' settings in a JSON file of their
// own, so that they load into any project. Scroll to Selected Channel changes no channel: it is view-only, in the UI.
#include "engine/document/mixerfunctions.h"

#include "engine/document/channelsettings.h"
#include "engine/document/document.h"
#include "engine/document/mixerviews.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		namespace fs = std::filesystem;

		// The mixer channel settings file's own format, so that a file of another kind is refused.
		constexpr const char* g_fileFormat = "gnubase-mixer-channels";
		constexpr int g_fileVersion = 1;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// For the file's own errors, which the load command reports as its CommandError.
		void fail(const std::string& message)
		{
			throw std::invalid_argument(message);
		}

		// A channel with audio: what Save and Load Selected Channels work on. MIDI and VCA channels and busses have
		// no channel settings, as channel.copySettings refuses them too.
		const Channel& audioChannel(const Project& project, ObjectId id)
		{
			const auto found = project.channels.find(id);
			require(found != project.channels.end(),
				"no channel " + std::to_string(id) + ": busses have no channel settings");
			require(found->second.format != ChannelFormat::None,
				"channel " + std::to_string(id) + " has no audio: MIDI and VCA channels have no channel settings");
			return found->second;
		}

		// The ids of channels and busses, once each, in the order given, which is the order the settings apply in.
		std::vector<ObjectId> uniqueIds(const Json& list)
		{
			std::vector<ObjectId> ids;
			for (const Json& item : list)
			{
				const ObjectId id = item.get<ObjectId>();
				if (std::find(ids.begin(), ids.end(), id) == ids.end())
					ids.push_back(id);
			}
			return ids;
		}

		// One channel's settings as mixer.saveChannels writes them: the fader, the pan, the pre section, the
		// equalizer, the strip modules, the sends and the inserts with their plugins' settings, and its track's name
		// to read. Not the input/output routing (reference manual p. 463), the buttons, the notes or the MIDI parts.
		SnapshotChannel capture(const Project& project, const plugins::SlotInstances::LiveStates& states, ObjectId id)
		{
			const Channel& channel = audioChannel(project, id);
			SnapshotChannel saved;
			saved.id = id;
			saved.volume = channel.volume;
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
			return saved;
		}

		// The name of a channel's track, which the file keeps with each send's destination id, with the plugin for one
		// to a slot's side-chain input (#74): ids are per project and another project reuses them, so alone they don't
		// say where a send goes there (reference manual p. 463).
		std::string channelName(const Project& project, const Channel& channel)
		{
			const auto track = project.trackById.find(channel.track);
			return track != project.trackById.end() ? track->second.name : std::string();
		}

		std::string destinationName(const Project& project, ObjectId destination)
		{
			if (const auto slot = project.slots.find(destination); slot != project.slots.end())
				return channelName(project, project.channels.at(slot->second.channel)) + " / " + slot->second.plugin;
			const auto channel = project.channels.find(destination);
			return channel != project.channels.end() ? channelName(project, channel->second) : std::string();
		}

		// One channel's settings as the file keeps them, with the name each send's destination had when saved.
		struct SavedChannel
		{
			SnapshotChannel settings;
			std::array<std::string, g_maxSends> sendNames = {};
		};

		Json savedJson(const Project& project, const SnapshotChannel& saved)
		{
			Json sends = Json::array();
			for (const Send& send : saved.sends)
			{
				Json item = toJson(send);
				item["destinationName"] = destinationName(project, send.destination);
				sends.push_back(std::move(item));
			}
			Json slots = Json::array();
			for (const Slot& slot : saved.slots)
				slots.push_back(toJson(slot));
			Json json = {{"name", project.trackById.at(project.channels.at(saved.id).track).name},
				{"volume", saved.volume}, {"pan", saved.pan},
				{"panner", saved.panner == StereoPanner::Combined ? "combined" : "balance"},
				// The Channel Panner submenu's choice is part of the pan (reference manual pp. 831-833, 835).
				{"channelPanner", channelPannerName(saved.channelPanner)}, {"panLeft", saved.panLeft},
				{"panRight", saved.panRight}, {"panBypass", saved.panBypass}, {"sends", std::move(sends)},
				{"slots", std::move(slots)}, {"preFaderSlots", saved.preFaderSlots}};
			json.update(toJson(saved.sections));
			return json;
		}

		// A finite number in its range from a file, or the fallback where there is none; throws std::invalid_argument
		// naming what, for a value out of range.
		double checkedNumber(const Json& json, double fallback, double minimum, double maximum, const std::string& name)
		{
			if (json.is_null())
				return fallback;
			if (!json.is_number())
				throw std::invalid_argument(name + " must be a number");
			const double value = json.get<double>();
			if (!std::isfinite(value) || value < minimum || value > maximum)
				throw std::invalid_argument(
					name + " must be from " + std::to_string(minimum) + " to " + std::to_string(maximum));
			return value;
		}

		// One channel's Channel Panner choice, which the pan carries (reference manual pp. 831-833, 835); throws
		// std::invalid_argument under another name, as the snapshot file warns of it.
		ChannelPanner readChannelPanner(const Json& entry, const std::string& name)
		{
			const Json stored = entry.value("channelPanner", Json("panner"));
			const std::optional<ChannelPanner> choice =
				stored.is_string() ? channelPannerFromName(stored.get<std::string>()) : std::nullopt;
			if (!choice)
				throw std::invalid_argument(name + R"( channelPanner must be "panner" or "converter")");
			return *choice;
		}

		// One channel's settings as savedJson wrote them, checked as the snapshot file checks them; throws
		// std::invalid_argument naming the channel for values out of range.
		SavedChannel savedFromJson(const Json& entry, const std::string& name)
		{
			SavedChannel saved;
			SnapshotChannel& settings = saved.settings;
			settings.id = entry.value("id", ObjectId{0});
			settings.volume = checkedNumber(
				entry.value("volume", Json(0.0)), 0.0, g_minChannelVolume, g_maxChannelVolume, name + " volume");
			settings.pan = checkedNumber(entry.value("pan", Json(0.0)), 0.0, -1.0, 1.0, name + " pan");
			settings.panner =
				entry.value("panner", "balance") == "combined" ? StereoPanner::Combined : StereoPanner::Balance;
			settings.channelPanner = readChannelPanner(entry, name);
			settings.panLeft = checkedNumber(entry.value("panLeft", Json(-1.0)), -1.0, -1.0, 1.0, name + " panLeft");
			settings.panRight = checkedNumber(entry.value("panRight", Json(1.0)), 1.0, -1.0, 1.0, name + " panRight");
			settings.panBypass = entry.value("panBypass", false);
			settings.sections = sectionsFromJson(entry);
			if (entry.contains("preFaderSlots"))
				settings.preFaderSlots = static_cast<size_t>(checkedNumber(entry.at("preFaderSlots"), g_maxSlots, 0.0,
					static_cast<double>(g_maxSlots), name + " preFaderSlots"));
			const Json sends = entry.value("sends", Json::array());
			for (size_t s = 0; s < std::min(sends.size(), g_maxSends); ++s)
			{
				settings.sends[s] = {sends[s].value("destination", ObjectId{0}), sends[s].value("on", false),
					checkedNumber(sends[s].value("level", Json(0.0)), 0.0, g_minChannelVolume, g_maxChannelVolume,
						name + " send " + std::to_string(s + 1) + " level"),
					sends[s].value("preFader", false)};
				readSendPanning(settings.sends[s], sends[s]);
				settings.sends[s].sideChainInput = sideChainInputFromJson(sends[s]);
				saved.sendNames[s] = sends[s].value("destinationName", std::string());
			}
			linkSendPannersLikeTheFile(settings.sends, sends.size());
			const Json slots = entry.value("slots", Json::array());
			for (const Json& slot : slots)
				settings.slots.push_back(readSlot(slot));
			if (settings.slots.size() > g_maxSlots)
				throw std::invalid_argument(name + " has more than " + std::to_string(g_maxSlots) + " slots");
			return saved;
		}

		// The settings file's channels, in the order they were saved; throws std::invalid_argument for a file that
		// isn't one.
		std::vector<SavedChannel> readChannelsFile(const std::string& path)
		{
			std::ifstream in(fs::u8path(path), std::ios::binary);
			if (!in)
				fail("can't open " + path);
			const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
			Json json;
			try
			{
				json = Json::parse(text);
			}
			catch (const std::exception& error)
			{
				fail(path + " isn't JSON: " + error.what());
			}
			if (!json.is_object() || json.value("format", std::string()) != g_fileFormat ||
				json.value("version", 0) != g_fileVersion)
				fail(path + " is not a mixer channel settings file");
			const Json& entries = json.at("channels");
			if (!entries.is_array() || entries.empty())
				fail(path + " has no channels");
			std::vector<SavedChannel> saved;
			saved.reserve(entries.size());
			for (size_t i = 0; i < entries.size(); ++i)
				saved.push_back(savedFromJson(entries.at(i), path + " channel " + std::to_string(i + 1)));
			return saved;
		}

		// Gives a channel the saved settings: the fader below the project's maximum volume, the pan, the strip
		// sections, the sends with their levels below it, and the inserts replaced by copies of the saved slots, whose
		// plugins' automation goes with the ones they had. Emits nothing: the caller announces once every loaded
		// channel has its saved sends, so that their destinations can be checked.
		void applySaved(Project& project, CommandContext& context, ObjectId id, const SnapshotChannel& saved)
		{
			Channel& channel = project.channels.at(id);
			channel.volume = std::clamp(saved.volume, g_minChannelVolume, project.maxVolume);
			channel.pan = saved.pan;
			channel.panner = saved.panner;
			channel.channelPanner = saved.channelPanner;
			channel.panLeft = saved.panLeft;
			channel.panRight = saved.panRight;
			channel.panBypass = saved.panBypass;
			// The combined panner is for stereo channels (as channel.set requires).
			if (channel.panner == StereoPanner::Combined && channel.format != ChannelFormat::Stereo)
				channel.panner = StereoPanner::Balance;
			channel.sections = saved.sections;
			channel.sends = saved.sends;
			for (Send& send : channel.sends)
				send.level = std::clamp(send.level, g_minChannelVolume, project.maxVolume);
			channel.preFaderSlots = saved.preFaderSlots;
			replaceSlots(project, context, id, saved.slots);
		}

		// A loaded send's destination, resolved by the name it had when saved, since ids are per project and another
		// project reuses them (reference manual p. 463): the saved id only while the channel or slot with that id still
		// has that name, otherwise the first channel of that name in track order this one may send to, otherwise none.
		// Checked once every loaded channel has its saved sends, so that the order of the loads doesn't matter.
		void resolveSendDestinations(Project& project, ObjectId id, const std::array<std::string, g_maxSends>& names)
		{
			for (size_t s = 0; s < g_maxSends; ++s)
			{
				Send& send = project.channels.at(id).sends[s];
				if (send.destination == 0)
					continue;
				ObjectId found = 0;
				const bool there =
					project.channels.count(send.destination) != 0 || project.slots.count(send.destination) != 0;
				if (there && destinationName(project, send.destination) == names[s])
					found = send.destination;
				else
					for (const ObjectId track : project.trackOrder())
					{
						const Track& each = project.trackById.at(track);
						if (each.channel != 0 && each.name == names[s] && isSendDestination(project, each.channel) &&
							!routingLoops(project, id, each.channel))
						{
							found = each.channel;
							break;
						}
					}
				send.destination = found != 0 && isRouteDestination(project, found, send.sideChainInput) &&
						!routingLoops(project, id, found)
					? found
					: 0;
				if (!isSideChainDestination(project, send.destination, send.sideChainInput))
					send.sideChainInput = 0;
			}
		}

		// Reset Mixer Channels (reference manual p. 462) on one channel: the equalizer, the inserts and the sends to
		// their defaults, solo and mute off, the fader at 0 dB and the pan at the center, where the channel has them.
		void resetChannel(Project& project, CommandContext& context, ObjectId id)
		{
			Channel& channel = project.channels.at(id);
			const Channel before = channel;
			const TrackType type = project.trackById.at(channel.track).type;
			if (channel.format != ChannelFormat::None)
			{
				channel.sections.eq = ChannelSections{}.eq;
				channel.sections.eqBypass = false;
				replaceSlots(project, context, id, {}); // the inserts go, with their plugins' automation
				channel.preFaderSlots = g_maxSlots;
				channel.sends = {};
			}
			else if (type == TrackType::Midi)
			{
				// A MIDI channel's inserts and sends are its MIDI effects.
				Channel defaults = channel;
				defaults.midiInserts = midi::EffectRack{};
				defaults.midiSends = midi::EffectRack{};
				removeMidiEffectLanes(project, context, channel, defaults);
				channel.midiInserts = std::move(defaults.midiInserts);
				channel.midiSends = std::move(defaults.midiSends);
			}
			channel.mute = false;
			channel.solo = false;
			if (channel.format != ChannelFormat::None || type == TrackType::Vca)
				channel.volume = 0.0;                  // MIDI channels have no fader
			if (channel.format != ChannelFormat::None) // VCA faders have no pan
			{
				channel.pan = 0.0;
				channel.sections.surround = {};                // the rest of the position in the room
				channel.sections.speakers = {};                // and the speakers' solo, mute and disable
				channel.sections.converter = {};               // the panner's stand-in's settings, which go with it
				channel.channelPanner = ChannelPanner::Panner; // and the panner it stands in for
				if (channel.panner == StereoPanner::Combined)
				{
					channel.panLeft = 0.0;
					channel.panRight = 0.0;
				}
			}
			if (!(channel == before))
				context.emit("channel.changed", {{"channel", toJson(channel)}});
		}

		// Reset Mixer Channels on one bus: its fader at 0 dB, its equalizer to its defaults and its inserts gone.
		void resetBus(Project& project, CommandContext& context, ObjectId id)
		{
			const auto found = std::find_if(
				project.busses.begin(), project.busses.end(), [id](const Bus& bus) { return bus.id == id; });
			if (found == project.busses.end())
				return;
			Bus& bus = *found;
			const Bus before = bus;
			bus.volume = 0.0;
			bus.sections.eq = ChannelSections{}.eq;
			bus.sections.eqBypass = false;
			if (insertChain(project, id))
				replaceSlots(project, context, id, {});
			bus.preFaderSlots = g_maxSlots;
			if (bus.slots != before.slots || bus.preFaderSlots != before.preFaderSlots)
				context.emit("bus.changed", {{"bus", toJson(bus)}});
			else if (!(bus.sections == before.sections))
				context.emit("bus.sections.changed", {{"bus", toJson(bus)}});
			else if (!(bus.volume == before.volume))
				context.emit("bus.volume.changed", {{"bus", toJson(bus)}});
		}
	}

	void registerMixerFunctionCommands(ProjectModel& model, Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json idsSchema = {{"type", "array"}, {"items", idSchema}, {"minItems", 1}};
		const Json pathSchema = {{"type", "string"}, {"minLength", 1}};
		const Json channelsResult = {
			{"type", "object"}, {"properties", {{"channels", idsSchema}}}, {"required", {"channels"}}};

		model.addEdit(engine,
			{"mixer.resetChannels", 1,
				"Reset Mixer Channels (reference manual p. 462): resets the equalizer, the insert and the send effect "
				"settings of channels (ids of channels and busses), the solo and mute buttons off, the volume fader at "
				"0 dB, the pan at the center and the surround panner and its speakers at their defaults, where they "
				"have them: MIDI "
				"channels have no fader or pan, VCA faders no pan, child busses no inserts, and busses no buttons, pan "
				"or "
				"sends. The equalizer's bands and bypass go to their defaults, an audio channel's or top-level bus's "
				"insert slots go with their plugins' automation, its sends go off, and a "
				"MIDI channel's MIDI inserts and sends go to their defaults. The pre section and the strip modules "
				"stay, and so does the routing. Without channels, every channel and bus of the project is reset. One "
				"undo step. Emits channel.changed, bus.changed, bus.volume.changed, bus.sections.changed, "
				"automationLane.removed "
				"and plugin.removed. Returns the channels and busses reset.",
				{{"type", "object"}, {"properties", {{"channels", idsSchema}}}, {"additionalProperties", false}},
				channelsResult, false},
			"Reset Mixer Channels",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				std::vector<ObjectId> ids;
				if (parameters.contains("channels"))
				{
					ids = uniqueIds(parameters.at("channels"));
					for (const ObjectId id : ids)
						require(!mixerChannelType(project, id).empty(),
							"no channel or bus " + std::to_string(id) + " in the project");
				}
				else
				{
					for (const Bus& bus : project.busses)
						ids.push_back(bus.id);
					for (const auto& [id, channel] : project.channels)
						ids.push_back(id);
				}
				for (const ObjectId id : ids)
				{
					if (project.channels.count(id) != 0)
						resetChannel(project, context, id);
					else
						resetBus(project, context, id);
				}
				return Json{{"channels", ids}};
			});

		engine.registerCommand(
			{"mixer.saveChannels", 1,
				"Save Selected Channels (reference manual pp. 462-463): saves the settings of channels (ids of audio "
				"channels, in the order given, as the mixer shows the selected ones) to a JSON file at path, in the "
				"format \"gnubase-mixer-channels\": each channel's name, fader, pan, pre section, equalizer, strip "
				"modules, sends (with each destination's id and its track's name, as ids are per project) and inserts "
				"(the plugin slots with their settings). Not the input/output routing "
				"(p. 463), the buttons, the notes or the MIDI settings. MIDI and VCA channels and busses are refused: "
				"they have no channel settings. Changes nothing in the project and adds no undo step. Returns the "
				"path and the channels.",
				{{"type", "object"}, {"properties", {{"channels", idsSchema}, {"path", pathSchema}}},
					{"required", {"channels", "path"}}, {"additionalProperties", false}},
				{{"type", "object"}, {"properties", {{"path", pathSchema}, {"channels", idsSchema}}},
					{"required", {"path", "channels"}}},
				true, true},
			[&model](CommandContext& context)
			{
				const Project& project = model.project();
				const auto channels = uniqueIds(context.parameters().at("channels"));
				for (const ObjectId id : channels)
					audioChannel(project, id); // refused before anything is written
				std::vector<ObjectId> slots;
				for (const ObjectId id : channels)
				{
					const Channel& channel = project.channels.at(id);
					slots.insert(slots.end(), channel.slots.begin(), channel.slots.end());
				}
				const plugins::SlotInstances::LiveStates states = model.liveStates(slots);
				Json list = Json::array();
				for (const ObjectId id : channels)
					list.push_back(savedJson(project, capture(project, states, id)));
				const std::string path = context.parameters().at("path").get<std::string>();
				const Json file = {{"format", g_fileFormat}, {"version", g_fileVersion}, {"channels", std::move(list)}};
				try
				{
					const fs::path target = fs::u8path(path);
					if (target.has_parent_path())
						fs::create_directories(target.parent_path());
					std::ofstream out(target, std::ios::binary | std::ios::trunc);
					out << file.dump(2) << '\n';
					out.close();
					require(static_cast<bool>(out), "can't write " + path);
				}
				catch (const CommandError&)
				{
					throw;
				}
				catch (const std::exception& error)
				{
					throw CommandError(error.what());
				}
				return Json{{"path", path}, {"channels", channels}};
			});

		model.addEdit(engine,
			{"mixer.loadChannels", 1,
				"Load Selected Channels (reference manual pp. 462-463): loads the channel settings that "
				"mixer.saveChannels saved at path and gives them to channels (ids of audio channels), in the order "
				"given: the first saved channel's settings go to the first given channel, the second's to the second "
				"and so on, as the reference applies them from left to right (p. 463). Fewer given channels than saved "
				"leave the rightmost saved settings unused; more leave the extra channels as they are. Each channel "
				"gets the saved fader (below the project's maxVolume), pan, pre section, equalizer, strip modules, "
				"sends and inserts, which are replaced by copies of the saved slots, the automation of the plugins "
				"they had going with them. A send's destination resolves by the name it had when saved, since ids are "
				"per "
				"project: the saved id only while that channel, or the plugin a side-chain send goes to, still has "
				"the name, otherwise a channel of the name the "
				"channel may send to, otherwise none. The input/output routing stays as it is (p. 463). One undo step. "
				"Emits channel.changed, automationLane.removed, plugin.removed and plugin.added. Returns the channels "
				"loaded.",
				{{"type", "object"}, {"properties", {{"channels", idsSchema}, {"path", pathSchema}}},
					{"required", {"channels", "path"}}, {"additionalProperties", false}},
				channelsResult, false},
			"Load Selected Channels",
			[&model](Project& project, CommandContext& context)
			{
				const auto targets = uniqueIds(context.parameters().at("channels"));
				for (const ObjectId id : targets)
					audioChannel(project, id);
				std::vector<SavedChannel> saved;
				try
				{
					saved = readChannelsFile(context.parameters().at("path").get<std::string>());
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(error.what());
				}
				std::vector<std::pair<ObjectId, Channel>> before; // each loaded channel, as it was
				const size_t count = std::min(saved.size(), targets.size());
				for (size_t i = 0; i < count; ++i)
				{
					before.emplace_back(targets.at(i), project.channels.at(targets.at(i)));
					applySaved(project, context, targets.at(i), saved.at(i).settings);
				}
				for (size_t i = 0; i < count; ++i)
					resolveSendDestinations(project, targets.at(i), saved.at(i).sendNames);
				Json loaded = Json::array();
				for (size_t i = 0; i < count; ++i)
				{
					const Channel& after = project.channels.at(targets.at(i));
					if (!(after == before.at(i).second))
						context.emit("channel.changed", {{"channel", toJson(after)}});
					for (const ObjectId slot : after.slots)
						context.emit("plugin.added", {{"slot", model.describeSlot(project, slot)}});
					loaded.push_back(targets.at(i));
				}
				return Json{{"channels", std::move(loaded)}};
			});
	}
}
