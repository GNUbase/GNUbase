// SPDX-License-Identifier: GPL-3.0-or-later
// What the automation plays at the project cursor (#2874, reference manual pp. 871, 873): automation.values, and the
// event of the same name that the faders, knobs and buttons follow. The values come from the compiled curves of the
// newest render snapshot, so only the command thread works for them.
#include "engine/audio/automation.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/dsp/dsp.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		using Played = std::vector<std::pair<AutomationTarget, double>>;

		// What a lane plays at a position, in its target's unit; none in a gap, where the static value plays.
		std::optional<double> playedAt(const RenderAutomationLane& lane, int64_t at)
		{
			if (lane.points.empty())
				return std::nullopt;
			const auto after = std::upper_bound(lane.points.begin(), lane.points.end(), at,
				[](int64_t position, const RenderAutomationPoint& point) { return position < point.position; });
			if ((after == lane.points.begin() ? *after : *std::prev(after)).gap)
				return std::nullopt;
			const double value = automationValue(lane.points, at);
			const AutomationTarget& target = lane.target;
			const bool gain = isLevelAutomation(target.type) ||
				(target.type == AutomationTargetType::Strip && target.parameter == StripParameter::PreGain);
			return gain ? std::max(dsp::gainToDb(value), g_minChannelVolume) : value;
		}

		void play(Played& played, const RenderAutomationLane& lane, int64_t at)
		{
			// A channel plays the first lane of a target (channelAutomation).
			if (std::any_of(
					played.begin(), played.end(), [&lane](const auto& each) { return each.first == lane.target; }))
				return;
			if (const std::optional<double> value = playedAt(lane, at))
				played.emplace_back(lane.target, *value);
		}

		// The keys of a channel or bus, as project.get shows it, whose controls the automation moves, with the values
		// it plays: whole sections, sends and instrument parameters, as the automated one is one of many in them.
		Json shownKeys(const Played& played, ChannelSections sections, const Channel* channel, uint8_t midiChannel)
		{
			Json shown = Json::object();
			std::vector<Send> sends;
			std::vector<CueSend> cueSends;
			std::map<uint32_t, double> instrument;
			std::pair<midi::EffectRack, midi::EffectRack> effects; // the MIDI inserts and sends
			uint8_t routes = 0;                                    // the direct routing switches that are on, as bits
			if (channel != nullptr)
			{
				routes = channel->directRouting.actives;
				effects = {channel->midiInserts, channel->midiSends};
				sends.assign(channel->sends.begin(), channel->sends.end());
				cueSends.assign(channel->cueSends.begin(), channel->cueSends.end());
				instrument = channel->instrumentParameters;
			}
			for (const auto& [target, value] : played)
			{
				Send* send = isSendAutomation(target.type) && target.number >= 1 && target.number <= sends.size()
					? &sends[target.number - 1U]
					: nullptr;
				switch (target.type)
				{
				case AutomationTargetType::Volume:
					shown["volume"] = value;
					break;
				case AutomationTargetType::Pan:
					shown["pan"] = value;
					break;
				case AutomationTargetType::PanLeft:
					shown["panLeft"] = value;
					break;
				case AutomationTargetType::PanRight:
					shown["panRight"] = value;
					break;
				case AutomationTargetType::Mute:
					shown["mute"] = value >= 0.5;
					break;
				case AutomationTargetType::SendLevel:
					if (send != nullptr)
						send->level = value;
					break;
				case AutomationTargetType::SendOn:
					if (send != nullptr)
						send->on = value >= 0.5;
					break;
				case AutomationTargetType::SendPreFader:
					if (send != nullptr)
						send->preFader = value >= 0.5;
					break;
				case AutomationTargetType::CueSendLevel:
					// The cue send of the slot the lane names, as channel.set's cueSends shows it.
					if (target.number >= 1 && target.number <= cueSends.size())
						cueSends[target.number - 1U].level = value;
					shown["cueSends"] = nullptr;
					break;
				case AutomationTargetType::DirectRoute:
					// Each lane plays its own switch, with Summing Mode off too; a slot without a destination is off.
					if (channel != nullptr && target.number >= 1 && target.number <= g_maxDirectRoutes)
					{
						const size_t slot = target.number - 1U;
						const ObjectId destination =
							slot == 0 ? channel->output : channel->directRouting.destinations[slot - 1];
						const auto bit = static_cast<uint8_t>(1U << slot);
						routes = static_cast<uint8_t>(
							value >= 0.5 && destination != 0 ? routes | bit : routes & static_cast<uint8_t>(~bit));
						shown["directRouting"] = nullptr;
					}
					break;
				case AutomationTargetType::Strip:
					// Within its range, as channel.set takes it: a gain comes back from a linear one.
					if (const processors::ParameterInfo* info = findStripParameter(target.parameter))
						setStripValue(sections, target.parameter, std::clamp(value, info->minimum, info->maximum));
					shown[stripKey(target.parameter)] = nullptr; // filled below, with all its values
					break;
				case AutomationTargetType::Instrument:
					instrument[target.parameter] = value;
					break;
				case AutomationTargetType::MidiEffect:
				{
					const bool insert = target.number < midi::g_effectSlots;
					std::vector<double>& values =
						(insert ? effects.first : effects.second).slots[target.number % midi::g_effectSlots].parameters;
					if (target.parameter < values.size())
						values[target.parameter] = value;
					shown[insert ? "midiInserts" : "midiSends"] = nullptr;
					break;
				}
				case AutomationTargetType::Controller:
					// A MIDI channel's fader and pan are the static values of these controllers.
					if (target.channel == midiChannel && (target.number == 7 || target.number == 10))
						shown[target.number == 7 ? "midiVolume" : "midiPan"] = std::lround(value * 127.0);
					break;
				default:
					break;
				}
				if (send != nullptr)
					shown["sends"] = nullptr;
				if (target.type == AutomationTargetType::Instrument)
					shown["instrumentParameters"] = nullptr;
			}
			for (const char* key : {"pre", "eq", "strip", "surround"})
				if (shown.contains(key))
					shown[key] = toJson(sections).at(key);
			if (shown.contains("midiInserts"))
				shown["midiInserts"] = toJson(effects.first, false);
			if (shown.contains("midiSends"))
				shown["midiSends"] = toJson(effects.second, true);
			if (shown.contains("sends"))
			{
				shown["sends"] = Json::array();
				for (const Send& send : sends)
					shown["sends"].push_back(toJson(send));
			}
			if (shown.contains("cueSends"))
			{
				shown["cueSends"] = Json::array();
				for (size_t slot = 0; slot < cueSends.size(); ++slot)
					shown["cueSends"].push_back(toJson(cueSends[slot], static_cast<int>(slot + 1)));
			}
			if (channel != nullptr && shown.contains("directRouting"))
				shown["directRouting"] = directRoutingJson(*channel, routes);
			if (shown.contains("instrumentParameters"))
			{
				shown["instrumentParameters"] = Json::array();
				for (const auto& [parameter, value] : instrument)
					shown["instrumentParameters"].push_back({{"parameter", parameter}, {"value", value}});
			}
			return shown;
		}

		// Switches an output bus's hardware slots as its lanes play them; one without ports is off.
		void playSwitches(const Played& played, HardwareRouting& routing)
		{
			for (const auto& [target, value] : played)
			{
				if (target.type != AutomationTargetType::DirectRoute || target.number < 1 ||
					target.number > g_maxDirectRoutes)
					continue;
				const bool on =
					value >= 0.5 && (target.number == 1 || !routing.destinations[target.number - 2U].ports.empty());
				const auto bit = static_cast<uint8_t>(1U << (target.number - 1U));
				routing.actives = static_cast<uint8_t>(on ? routing.actives | bit : routing.actives & ~bit);
			}
		}

		void append(Json& channels, const char* key, ObjectId id, const Played& played, Json shown)
		{
			Json values = Json::array();
			for (const auto& [target, value] : played)
				values.push_back({{"target", toJson(target)}, {"value", value}});
			channels.push_back({{key, id}, {"values", std::move(values)}, {"shown", std::move(shown)}});
		}
	}

	std::optional<double> ProjectModel::playedValue(ObjectId owner, const AutomationTarget& target, int64_t at) const
	{
		const auto played = [&](const std::vector<RenderAutomationLane>& lanes) -> std::optional<double>
		{
			const auto lane = std::find_if(lanes.begin(), lanes.end(),
				[&target](const RenderAutomationLane& each) { return each.target == target; });
			return lane != lanes.end() ? playedAt(*lane, at) : std::nullopt;
		};
		const RenderSnapshot& snapshot = m_snapshots.latest();
		for (const RenderChannel& channel : snapshot.channels)
			if (channel.track == owner)
				return played(channel.automation);
		for (const RenderBus& bus : snapshot.busses)
			if (bus.id == owner)
				return played(bus.automation);
		return std::nullopt;
	}

	// ponytail: works out every playing lane each time; only the lanes that move would do if projects with thousands
	// of lanes make the command thread busy.
	Json ProjectModel::automationValues(CommandContext& context) const
	{
		Json channels = Json::array();
		if (!playsAutomation())
			return channels;
		const RenderSnapshot& snapshot = m_snapshots.latest();
		const int64_t at = context.call("transport.get").at("position").get<int64_t>();
		std::map<ObjectId, Played> played; // by channel
		// The fader's own curve: the channel's volume lane in the snapshot has its VCA faders' curves in it.
		for (const auto& [channel, lane] : snapshot.faders)
			play(played[channel], lane, at);
		std::map<ObjectId, uint8_t> midiChannels;
		for (const RenderChannel& channel : snapshot.channels)
		{
			midiChannels[channel.id] = channel.midiChannel;
			// Not those of the source's inserts on a layer (midi::g_feedSlots), whose slots the layer doesn't have.
			for (const RenderAutomationLane& lane : channel.automation)
				if (lane.target.type != AutomationTargetType::Volume &&
					(lane.target.type != AutomationTargetType::MidiEffect || lane.target.number < midi::g_feedSlots))
					play(played[channel.id], lane, at);
		}
		for (const auto& [id, values] : played)
			if (const auto channel = m_project.channels.find(id);
				channel != m_project.channels.end() && !values.empty())
				append(channels, "channel", id, values,
					shownKeys(values, channel->second.sections, &channel->second, midiChannels[id]));
		for (const RenderBus& bus : snapshot.busses)
		{
			Played values;
			for (const RenderAutomationLane& lane : bus.automation)
				play(values, lane, at);
			if (values.empty())
				continue;
			Json shown = shownKeys(values, bus.sections, nullptr, 0);
			if (automatesDirectRoutes(bus.automation))
				for (const Bus& each : m_project.busses)
					if (each.id == bus.id)
					{
						Bus switched = each;
						playSwitches(values, switched.directRouting);
						shown["directRouting"] = toJson(switched).at("directRouting");
					}
			append(channels, "bus", bus.id, values, std::move(shown));
		}
		return channels;
	}

	void ProjectModel::announceAutomationValues(CommandContext& context)
	{
		Json channels = automationValues(context);
		if (channels == m_announcedValues)
			return;
		m_announcedValues = channels;
		context.emit("automation.values", {{"channels", std::move(channels)}});
	}

	void ProjectModel::registerAutomationValueCommands(Engine& engine)
	{
		const Json object = {{"type", "object"}};
		const Json idSchema = {{"type", "integer"}};
		const Json value = {{"type", "object"}, {"properties", {{"target", object}, {"value", {{"type", "number"}}}}},
			{"required", {"target", "value"}}};
		const Json item = {{"type", "object"},
			{"properties",
				{{"channel", idSchema}, {"bus", idSchema}, {"values", {{"type", "array"}, {"items", value}}},
					{"shown", object}}},
			{"required", {"values", "shown"}}};
		addControl(engine,
			{"automation.values", 1,
				"The values that the automation plays at the project cursor, for the channels and busses with lanes "
				"that "
				"read and aren't suspended (reference manual pp. 871, 873): what the faders, knobs and buttons show in "
				"place of the static values, which stay as they are in project.get and parameter.get. Each item has "
				"its "
				"channel or bus; values, a value in the target's unit for each target that automation plays there, a "
				"MIDI track's instrument lanes on the channel of the instrument they play on; and shown, the keys of "
				"the channel or bus, as project.get has them, whose controls move, with the played values in them "
				"(pre, "
				"eq, strip, sends, directRouting, midiInserts, midiSends and instrumentParameters whole). A target in "
				"a gap of its "
				"curve plays its static value "
				"and isn't listed. The event automation.values announces the list whenever it changes: about 25 times "
				"a "
				"second while the device plays, and when the cursor or a curve changes. Changes nothing.",
				{{"type", "object"}, {"properties", Json::object()}, {"additionalProperties", false}},
				{{"type", "object"}, {"properties", {{"channels", {{"type", "array"}, {"items", item}}}}},
					{"required", {"channels"}}},
				true},
			[this](CommandContext& context) { return Json{{"channels", automationValues(context)}}; });
		addControl(engine,
			{"automation.syncValues", 1,
				"Announces the values that the automation plays at the project cursor now (event automation.values), "
				"if "
				"they changed since the last announcement. The engine posts this command itself while the device "
				"plays, "
				"so clients need it only where playback is rendered offline (audio.render). Changes nothing in the "
				"project.",
				{{"type", "object"}, {"properties", Json::object()}, {"additionalProperties", false}}, Json::object(),
				false},
			[this](CommandContext& context)
			{
				context.leaveOutOfLog(); // the engine's own run, many times a second
				announceAutomationValues(context);
				return Json::object();
			});
	}
}
