// SPDX-License-Identifier: GPL-3.0-or-later
// Parameters (#30): parameter.list, parameter.get and parameter.set read and change the static value of every
// automatable parameter of a channel: the fader's volume, pan, panLeft and panRight, mute, the parameters of an
// instrument track's built-in instrument, the channel strip's sections and the built-in plugins in its slots. They name
// parameters by the targets automation lanes take, and give values with their display text. parameter.set is one undo
// step and changes nothing if it fails (ProjectModel::add); playback takes the values from the render snapshot like
// those of channel.set, and the parameters a link group links go on to the channel's other channels as channel.set
// passes them on (docs/features/link-groups.md). instrument.loadProgram loads a program of an instrument track's
// instrument into its parameters. The quickControl.* commands (#195, docs/features/quick-controls.md) assign those
// parameters to a track's quick control slots and change their values.
#include "engine/audio/externalinstruments.h"
#include "engine/document/document.h"
#include "engine/document/midifader.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/dsp/dsp.h"
#include "engine/engine.h"
#include "engine/midi/chords.h"
#include "engine/processors/builtin.h"
#include "engine/processors/builtinplugin.h"
#include "engine/processors/midieffects.h"
#include "engine/rulepresets.h"
#include "engine/settings/store.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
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

		std::string idText(ObjectId id)
		{
			return std::to_string(id);
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		Channel& findChannel(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("channel").get<ObjectId>();
			const auto found = project.channels.find(id);
			require(found != project.channels.end(), "no channel " + idText(id));
			return found->second;
		}

		Channel& instrumentChannel(Project& project, CommandContext& context, bool allowHosted = false)
		{
			Channel& channel = findChannel(project, context.parameters());
			require(hostsInstrument(project.trackById.at(channel.track).type) &&
					(processors::isInstrument(channel.instrument) || (allowHosted && isPluginId(channel.instrument))),
				"the channel has no loaded instrument");
			return channel;
		}

		Json instrumentResult(Channel& channel, CommandContext& context)
		{
			Json described = toJson(channel);
			context.emit("channel.changed", {{"channel", described}});
			return {{"channel", std::move(described)}};
		}

		struct ChannelParameter
		{
			ChannelParameter() = default;
			ChannelParameter(AutomationTarget parameterTarget, processors::ParameterInfo parameterInfo)
				: target(parameterTarget), info(std::move(parameterInfo))
			{
			}
			AutomationTarget target;
			processors::ParameterInfo info; // its range, default, unit and options
			std::string module;             // the plugin parameter's group path, as the plugin reported it
			std::string unit;               // the plugin parameter's unit, metadata only: its values are 0 to 1 here
			bool pluginText = false;        // use the slot plugin's own value and text conversion
			bool file = false;       // the parameter is a file: the value is the hash of its path, the text the path
			ObjectId pluginSlot = 0; // the slot whose plugin converts the text, or 0 for target.slot
		};

		// The switch of a direct routing slot (1-8) as a parameter: a new channel's or bus's first one is on.
		processors::ParameterInfo directRouteInfo(uint8_t number)
		{
			return {0, "Direct routing " + std::to_string(number), 0.0, 1.0, number == 1 ? 1.0 : 0.0, "", true, 1,
				{"Off", "On"}};
		}

		// A channel that hosts a plugin instrument (#73), whose slot id is the channel's.
		bool isHostedInstrument(const Channel& channel)
		{
			return !channel.instrument.empty() && processors::findBuiltin(channel.instrument) == nullptr &&
				isPluginId(channel.instrument);
		}

		// The channel whose hosted instrument is the slot with this id, or nullptr.
		const Channel* hostedInstrumentChannel(const Project& project, ObjectId slot)
		{
			const auto found = project.channels.find(slot);
			if (found == project.channels.end() || !isHostedInstrument(found->second))
				return nullptr;
			const auto track = project.trackById.find(found->second.track);
			return track != project.trackById.end() && hostsInstrument(track->second.type) ? &found->second : nullptr;
		}

		// The target of a channel's lane for a parameter.set target: a hosted instrument's parameter named as one of
		// the plugin in the slot with the channel's id has an instrument lane (#2954).
		AutomationTarget laneTarget(const Project& project, const Channel& channel, AutomationTarget target)
		{
			if (target.type == AutomationTargetType::Plugin && target.slot == channel.id &&
				hostedInstrumentChannel(project, target.slot) != nullptr)
				return {AutomationTargetType::Instrument, target.parameter, 0, 0, 0};
			return target;
		}

		// A command's value and text conversions through the plugins of its slots. A plugin that got no answer to one
		// query isn't asked again for the rest of the command, so a hung host stalls the command once, not per
		// parameter.
		class SlotTexts
		{
		public:
			explicit SlotTexts(const ProjectModel& model) : m_model(model) {}

			std::optional<std::string> toText(const ChannelParameter& parameter, double value)
			{
				const ObjectId slot = textSlot(parameter);
				if (!parameter.pluginText || m_unanswered.count(slot) != 0)
					return std::nullopt;
				const ProjectModel::SlotParameterText& text = m_model.slotParameterText();
				if (text.valueToText == nullptr)
					return std::nullopt;
				const ProjectModel::SlotParameterText::ValueText converted =
					text.valueToText(slot, parameter.target.parameter, value);
				if (converted.unanswered)
					m_unanswered.insert(slot);
				return converted.text;
			}

			std::optional<double> toValue(const ChannelParameter& parameter, const std::string& text)
			{
				const ObjectId slot = textSlot(parameter);
				if (!parameter.pluginText || m_unanswered.count(slot) != 0)
					return std::nullopt;
				const ProjectModel::SlotParameterText& converter = m_model.slotParameterText();
				if (converter.textToValue == nullptr)
					return std::nullopt;
				const ProjectModel::SlotParameterText::TextValue converted =
					converter.textToValue(slot, parameter.target.parameter, text);
				if (converted.unanswered)
					m_unanswered.insert(slot);
				return converted.value;
			}

		private:
			static ObjectId textSlot(const ChannelParameter& parameter)
			{
				return parameter.pluginSlot != 0 ? parameter.pluginSlot : parameter.target.slot;
			}

			const ProjectModel& m_model;
			std::set<ObjectId> m_unanswered;
		};

		// What a parameter command's channel names: a channel, or a top-level bus (#2911), for which busSlots
		// becomes a channel without a track that has the bus's id and insert slots. Only its plugins' parameters are
		// parameters here: bus.set changes a bus's fader and sections.
		Channel& parameterChannel(Project& project, const Json& parameters, Channel& busSlots)
		{
			const auto id = parameters.at("channel").get<ObjectId>();
			if (!isBus(project, id))
				return findChannel(project, parameters);
			const InsertChain chain = insertChain(project, id);
			require(static_cast<bool>(chain), "bus " + idText(id) + " is no top-level bus: it has no parameters");
			busSlots.id = id;
			busSlots.slots = *chain.slots;
			return busSlots;
		}

		// The same for what a remote control shows, or nullptr for an id that is neither.
		const Channel* controlledChannel(const Project& project, ObjectId id, Channel& busSlots)
		{
			if (const auto found = project.channels.find(id); found != project.channels.end())
				return &found->second;
			const ConstInsertChain chain = insertChain(project, id);
			if (!chain)
				return nullptr;
			busSlots.slots = *chain.slots;
			return &busSlots;
		}

		void addPluginParameters(
			const Project& project, const Channel& channel, std::vector<ChannelParameter>& parameters);

		// A channel's parameters, in the order parameter.list returns them.
		std::vector<ChannelParameter> channelParameters(const Project& project, const Channel& channel)
		{
			std::vector<ChannelParameter> parameters;
			if (channel.track == 0) // a bus's slots (parameterChannel)
			{
				addPluginParameters(project, channel, parameters);
				return parameters;
			}
			const ChannelParameter mute{
				{AutomationTargetType::Mute, 0, 0, 0, 0}, {0, "Mute", 0.0, 1.0, 0.0, {}, true, 1, {"Off", "On"}}};
			if (channel.format != ChannelFormat::None)
			{
				const auto pan = [](const char* name, double defaultValue)
				{ return processors::ParameterInfo{0, name, -1.0, 1.0, defaultValue, {}, false, 0, {}}; };
				parameters.push_back({{AutomationTargetType::Volume, 0, 0, 0, 0},
					{0, "Volume", g_minChannelVolume, project.maxVolume, 0.0, "dB", false, 0, {}}});
				parameters.push_back({{AutomationTargetType::Pan, 0, 0, 0, 0}, pan("Pan", 0.0)});
				parameters.push_back({{AutomationTargetType::PanLeft, 0, 0, 0, 0}, pan("Pan left", -1.0)});
				parameters.push_back({{AutomationTargetType::PanRight, 0, 0, 0, 0}, pan("Pan right", 1.0)});
				parameters.push_back(mute);
			}
			else if (project.trackById.at(channel.track).type == TrackType::Vca) // a VCA fader: its fader only
			{
				parameters.push_back({{AutomationTargetType::Volume, 0, 0, 0, 0},
					{0, "Volume", g_minChannelVolume, project.maxVolume, 0.0, "dB", false, 0, {}}});
			}
			else // a MIDI track: its mute, which silences its notes and controllers
			{
				parameters.push_back(mute);
			}
			if (const processors::BuiltinInfo* instrument = processors::findBuiltin(channel.instrument))
				for (const processors::ParameterInfo& parameter : instrument->parameters)
					parameters.push_back({{AutomationTargetType::Instrument, parameter.id, 0, 0, 0}, parameter});
			if (isHostedInstrument(channel))
				if (const auto reported = project.pluginParameters.find(channel.id);
					reported != project.pluginParameters.end())
					for (const PluginParameter& parameter : reported->second)
					{
						if (!parameter.automatable || parameter.hidden || parameter.readOnly)
							continue;
						ChannelParameter each;
						each.target = {AutomationTargetType::Instrument, parameter.id, 0, 0, 0};
						each.info.id = parameter.id;
						each.info.name = parameter.name;
						each.info.minimum = parameter.minimum;
						each.info.maximum = parameter.maximum;
						each.info.defaultValue = parameter.defaultValue;
						each.info.stepped = parameter.stepped;
						each.info.stepCount = parameter.stepCount;
						each.module = parameter.module;
						each.pluginText = true;
						each.file = parameter.file;
						each.pluginSlot = channel.id;
						parameters.push_back(std::move(each));
					}
			if (channel.format != ChannelFormat::None)
			{
				const Panner panner = pannerFor(channel.format, destinationFormat(project, channel));
				for (const processors::ParameterInfo& parameter : stripParameters())
					if (pannerHasParameter(panner, parameter.id))
						parameters.push_back({{AutomationTargetType::Strip, parameter.id, 0, 0, 0}, parameter});
				for (uint8_t number = 1; number <= g_maxSends; ++number)
				{
					parameters.push_back({{AutomationTargetType::SendLevel, 0, number, 0, 0},
						{0, "Send " + std::to_string(number) + " level", g_minChannelVolume, project.maxVolume, 0.0,
							"dB", false, 0, {}}});
					parameters.push_back({{AutomationTargetType::SendOn, 0, number, 0, 0},
						{0, "Send " + std::to_string(number) + " on", 0.0, 1.0, 0.0, "", true, 1, {"Off", "On"}}});
					parameters.push_back({{AutomationTargetType::SendPreFader, 0, number, 0, 0},
						{0, "Send " + std::to_string(number) + " pre/post", 0.0, 1.0, 0.0, "", true, 1,
							{"Post", "Pre"}}});
				}
				for (uint8_t number = 1; number <= g_maxDirectRoutes; ++number)
					parameters.push_back(
						{{AutomationTargetType::DirectRoute, 0, number, 0, 0}, directRouteInfo(number)});
			}
			// The MIDI effects in its MIDI insert and send slots.
			for (uint8_t number = 0; number < 2 * midi::g_effectSlots; ++number)
				if (const processors::BuiltinInfo* effect =
						processors::findMidiEffect(midiEffectSlot(channel, number).effect))
					for (const processors::ParameterInfo& parameter : effect->parameters)
						parameters.push_back(
							{{AutomationTargetType::MidiEffect, parameter.id, number, 0, 0}, parameter});
			addPluginParameters(project, channel, parameters);
			return parameters;
		}

		// The parameters of the plugins in its slots, top to bottom: built-in ones, and what the plugins reported when
		// the engine made them (plugin.parameters, #70), for a plugin that isn't built in or has parameters of its own.
		void addPluginParameters(
			const Project& project, const Channel& channel, std::vector<ChannelParameter>& parameters)
		{
			for (const ObjectId id : channel.slots)
			{
				std::set<uint32_t> listed;
				if (const processors::BuiltinInfo* plugin = processors::findBuiltinPlugin(project.slots.at(id).plugin))
					for (const processors::ParameterInfo& parameter : plugin->parameters)
					{
						listed.insert(parameter.id);
						parameters.push_back({{AutomationTargetType::Plugin, parameter.id, 0, 0, id}, parameter});
					}
				const auto reported = project.pluginParameters.find(id);
				if (reported == project.pluginParameters.end())
					continue;
				for (const PluginParameter& parameter : reported->second)
				{
					if (listed.count(parameter.id) != 0 || !parameter.automatable || parameter.hidden ||
						parameter.readOnly)
						continue;
					ChannelParameter each;
					each.target = {AutomationTargetType::Plugin, parameter.id, 0, 0, id};
					each.info.id = parameter.id;
					each.info.name = parameter.name;
					each.info.minimum = parameter.minimum;
					each.info.maximum = parameter.maximum;
					each.info.defaultValue = parameter.defaultValue;
					each.info.stepped = parameter.stepped;
					each.info.stepCount = parameter.stepCount;
					each.unit = parameter.unit;
					each.module = parameter.module;
					each.pluginText = true;
					each.file = parameter.file;
					parameters.push_back(std::move(each));
				}
			}
		}

		void setInstrumentValue(Project& project, Channel& channel, uint32_t id, double value)
		{
			channel.instrumentParameters[id] = value;
			if (!isHostedInstrument(channel))
				return;
			// The document's value follows what the plugin has, and it came from the host: the automation sends it.
			if (const auto reported = project.pluginParameters.find(channel.id);
				reported != project.pluginParameters.end())
				for (PluginParameter& each : reported->second)
					if (each.id == id)
					{
						each.value = value;
						each.fromPlugin = false;
					}
		}

		// A hosted effect's default quick controls: the first 8 automatable, non-hidden, writable parameters, in the
		// order the plug-in reported them (plugin.parameters), of the first hosted (non-built-in) insert in a channel's
		// slot order that has any, as plugin targets of that insert's slot. Built-in plugins are left out, their
		// parameters are the processor's own.
		std::vector<AutomationTarget> hostedEffectQuickControlTargets(const Project& project, const Channel& channel)
		{
			for (const ObjectId slotId : channel.slots)
			{
				const auto slot = project.slots.find(slotId);
				const auto reported = project.pluginParameters.find(slotId);
				if (slot == project.slots.end() || processors::findBuiltinPlugin(slot->second.plugin) != nullptr ||
					reported == project.pluginParameters.end())
					continue;
				std::vector<AutomationTarget> targets;
				for (const PluginParameter& parameter : reported->second)
				{
					if (!parameter.automatable || parameter.hidden || parameter.readOnly)
						continue;
					targets.push_back({AutomationTargetType::Plugin, parameter.id, 0, 0, slotId});
					if (targets.size() == g_maxQuickControls)
						break;
				}
				if (!targets.empty())
					return targets;
			}
			return {};
		}

		// The target a command names, which must be one parameter.list can return.
		AutomationTarget target(const Json& json)
		{
			require(
				json.is_object() && json.contains("type") && json.at("type").is_string(), "target.type is required");
			const std::optional<AutomationTargetType> type =
				automationTargetTypeFromName(json.at("type").get<std::string>());
			if (!type.has_value() ||
				(*type != AutomationTargetType::Volume && *type != AutomationTargetType::Pan &&
					*type != AutomationTargetType::PanLeft && *type != AutomationTargetType::PanRight &&
					*type != AutomationTargetType::Mute && *type != AutomationTargetType::Instrument &&
					*type != AutomationTargetType::Plugin && *type != AutomationTargetType::Strip &&
					*type != AutomationTargetType::MidiEffect && *type != AutomationTargetType::DirectRoute &&
					!isSendAutomation(*type)))
				throw CommandError("target.type must be volume, pan, panLeft, panRight, mute, instrument, plugin, "
								   "strip, midiEffect, sendLevel, sendOn, sendPreFader or directRoute");
			const bool plugin = *type == AutomationTargetType::Plugin;
			const bool effect = *type == AutomationTargetType::MidiEffect;
			const bool send = isSendAutomation(*type);
			const bool route = *type == AutomationTargetType::DirectRoute;
			const bool parameter =
				*type == AutomationTargetType::Instrument || *type == AutomationTargetType::Strip || plugin || effect;
			for (const auto& item : json.items())
				require(item.key() == "type" || (item.key() == "parameter" && parameter) ||
						(item.key() == "slot" && plugin) || (item.key() == "number" && (effect || send || route)),
					"target." + item.key() + " doesn't belong to a " + json.at("type").get<std::string>() + " target");
			AutomationTarget result;
			result.type = *type;
			if (parameter)
			{
				require(json.contains("parameter") && isParameterId(json.at("parameter")),
					"target.parameter must be a parameter id (see parameter.list)");
				result.parameter = json.at("parameter").get<uint32_t>();
			}
			if (plugin)
			{
				require(json.contains("slot") && json.at("slot").is_number_unsigned(),
					"target.slot must be a slot id (see plugin.list)");
				result.slot = json.at("slot").get<ObjectId>();
			}
			if (effect)
			{
				require(json.contains("number") && json.at("number").is_number_integer() &&
						json.at("number").get<int64_t>() >= 0 && json.at("number").get<int64_t>() < 8,
					"target.number must be a MIDI slot, 0 to 3 the inserts, 4 to 7 the sends");
				result.number = json.at("number").get<uint8_t>();
			}
			if (send)
			{
				require(json.contains("number") && json.at("number").is_number_integer() &&
						json.at("number").get<int64_t>() >= 1 &&
						json.at("number").get<int64_t>() <= static_cast<int64_t>(g_maxSends),
					"target.number must be an audio send, 1 to 16");
				result.number = json.at("number").get<uint8_t>();
			}
			if (route)
			{
				require(json.contains("number") && json.at("number").is_number_integer() &&
						json.at("number").get<int64_t>() >= 1 &&
						json.at("number").get<int64_t>() <= static_cast<int64_t>(g_maxDirectRoutes),
					"target.number must be a direct routing slot, 1 to 8");
				result.number = json.at("number").get<uint8_t>();
			}
			return result;
		}

		ChannelParameter findParameter(const Project& project, const Channel& channel, const AutomationTarget& target)
		{
			const std::vector<ChannelParameter> parameters = channelParameters(project, channel);
			const auto found = std::find_if(parameters.begin(), parameters.end(),
				[&target](const ChannelParameter& parameter) { return parameter.target == target; });
			if (found != parameters.end())
				return *found;
			if (target.type == AutomationTargetType::Plugin)
			{
				const auto slot = project.slots.find(target.slot);
				if (slot == project.slots.end())
				{
					// A hosted instrument's slot has the channel's id (#73).
					if (const Channel* hosted = hostedInstrumentChannel(project, target.slot);
						hosted != nullptr && hosted->id == channel.id)
					{
						const std::vector<ChannelParameter>& listed = parameters;
						const auto instrument = std::find_if(listed.begin(), listed.end(),
							[&target](const ChannelParameter& parameter)
							{
								return parameter.target.type == AutomationTargetType::Instrument &&
									parameter.target.parameter == target.parameter;
							});
						if (instrument != listed.end())
						{
							ChannelParameter alias = *instrument;
							alias.target = target;
							alias.pluginSlot = channel.id;
							return alias;
						}
						throw CommandError(
							channel.instrument + " has no parameter " + std::to_string(target.parameter));
					}
					throw CommandError("channel " + idText(channel.id) + " has no slot " + idText(target.slot));
				}
				require(slot->second.channel == channel.id,
					"channel " + idText(channel.id) + " has no slot " + idText(target.slot));
				throw CommandError(slot->second.plugin + " has no parameter " + std::to_string(target.parameter));
			}
			require(channel.track != 0, "a bus only has its plugins' parameters: bus.set changes the others");
			if (target.type == AutomationTargetType::Strip && channel.format != ChannelFormat::None)
				throw CommandError("the channel strip has no parameter " + std::to_string(target.parameter));
			if (target.type == AutomationTargetType::MidiEffect)
			{
				const std::string& effect = midiEffectSlot(channel, target.number).effect;
				require(!effect.empty(), "MIDI slot " + std::to_string(target.number) + " holds no effect");
				throw CommandError(effect + " has no parameter " + std::to_string(target.parameter));
			}
			// A channel without the parameter: a VCA channel has only its fader, a MIDI channel only its mute.
			if (target.type != AutomationTargetType::Instrument)
			{
				const bool vca = project.trackById.at(channel.track).type == TrackType::Vca;
				if (target.type == AutomationTargetType::Strip)
					throw CommandError(vca ? "a VCA channel has no channel strip sections"
										   : "a MIDI channel has no channel strip sections");
				if (target.type == AutomationTargetType::Mute)
					throw CommandError("a VCA channel's mute isn't a parameter");
				throw CommandError(vca ? "a VCA channel has no pan" : "a MIDI channel has no volume or pan");
			}
			require(!channel.instrument.empty(), "channel " + idText(channel.id) + " plays no instrument");
			throw CommandError(channel.instrument + " has no parameter " + std::to_string(target.parameter));
		}

		double value(const Project& project, const Channel& channel, const ChannelParameter& parameter)
		{
			if (parameter.target.type == AutomationTargetType::Plugin)
			{
				const auto slotIt = project.slots.find(parameter.target.slot);
				if (slotIt == project.slots.end())
				{
					if (const Channel* hosted = hostedInstrumentChannel(project, parameter.target.slot);
						hosted != nullptr && hosted->id == channel.id)
					{
						if (const auto reported = project.pluginParameters.find(channel.id);
							reported != project.pluginParameters.end())
							for (const PluginParameter& each : reported->second)
								if (each.id == parameter.target.parameter)
								{
									if (each.fromPlugin)
										return each.value;
									if (const auto set = channel.instrumentParameters.find(parameter.target.parameter);
										set != channel.instrumentParameters.end())
										return set->second;
									return each.value;
								}
						if (const auto set = channel.instrumentParameters.find(parameter.target.parameter);
							set != channel.instrumentParameters.end())
							return set->second;
						return parameter.info.defaultValue;
					}
					return parameter.info.defaultValue;
				}
				const Slot& slot = slotIt->second;
				const processors::BuiltinInfo* builtin = processors::findBuiltinPlugin(slot.plugin);
				// A parameter of the built-in plugin itself: its state and the values set on top of it.
				if (builtin != nullptr && processors::findParameter(*builtin, parameter.target.parameter) != nullptr)
					return processors::BuiltinPlugin::staticValue(parameter.info, slot.parameters, slot.state.get());
				// A plugin that isn't built in, or a parameter the built-in plugin reported of its own: its reports
				// are the current value, which a value set updates.
				if (const auto reported = project.pluginParameters.find(slot.id);
					reported != project.pluginParameters.end())
					for (const PluginParameter& each : reported->second)
						if (each.id == parameter.target.parameter)
						{
							if (each.fromPlugin)
								return each.value;
							if (const auto set = slot.parameters.find(parameter.target.parameter);
								set != slot.parameters.end())
								return set->second;
							return each.value;
						}
				if (const auto set = slot.parameters.find(parameter.target.parameter); set != slot.parameters.end())
					return set->second;
				if (builtin != nullptr)
					return processors::BuiltinPlugin::staticValue(parameter.info, slot.parameters, slot.state.get());
				return parameter.info.defaultValue;
			}
			switch (parameter.target.type)
			{
			case AutomationTargetType::SendOn:
				return channel.sends[parameter.target.number - 1].on ? 1.0 : 0.0;
			case AutomationTargetType::SendPreFader:
				return channel.sends[parameter.target.number - 1].preFader ? 1.0 : 0.0;
			case AutomationTargetType::SendLevel:
				return channel.sends[parameter.target.number - 1].level;
			case AutomationTargetType::DirectRoute:
				return (channel.directRouting.actives >> (parameter.target.number - 1)) & 1;
			case AutomationTargetType::Volume:
				return channel.volume;
			case AutomationTargetType::Pan:
				return channel.pan;
			case AutomationTargetType::PanLeft:
				return channel.panLeft;
			case AutomationTargetType::PanRight:
				return channel.panRight;
			case AutomationTargetType::Mute:
				return channel.mute ? 1.0 : 0.0;
			case AutomationTargetType::Strip:
				return stripValue(channel.sections, parameter.target.parameter);
			case AutomationTargetType::MidiEffect:
			{
				const std::vector<double>& values = midiEffectSlot(channel, parameter.target.number).parameters;
				return parameter.target.parameter < values.size() ? values[parameter.target.parameter]
																  : parameter.info.defaultValue;
			}
			default:
			{
				if (isHostedInstrument(channel))
				{
					if (const auto reported = project.pluginParameters.find(channel.id);
						reported != project.pluginParameters.end())
						for (const PluginParameter& each : reported->second)
							if (each.id == parameter.target.parameter)
							{
								if (each.fromPlugin)
									return each.value;
								if (const auto set = channel.instrumentParameters.find(parameter.target.parameter);
									set != channel.instrumentParameters.end())
									return set->second;
								return each.value;
							}
				}
				const auto set = channel.instrumentParameters.find(parameter.target.parameter);
				return set != channel.instrumentParameters.end() ? set->second : parameter.info.defaultValue;
			}
			}
		}

		void setValue(Project& project, Channel& channel, const ChannelParameter& parameter, double value)
		{
			if (parameter.target.type == AutomationTargetType::Plugin)
			{
				const auto slotIt = project.slots.find(parameter.target.slot);
				if (slotIt != project.slots.end())
				{
					Slot& slot = slotIt->second;
					slot.parameters[parameter.target.parameter] = value;
					// The document's value follows what the plugin has, and it came from the host: the automation
					// sends it.
					if (const auto reported = project.pluginParameters.find(slot.id);
						reported != project.pluginParameters.end())
						for (PluginParameter& each : reported->second)
							if (each.id == parameter.target.parameter)
							{
								each.value = value;
								each.fromPlugin = false;
							}
					return;
				}
				if (const Channel* hosted = hostedInstrumentChannel(project, parameter.target.slot);
					hosted != nullptr && hosted->id == channel.id)
				{
					setInstrumentValue(project, channel, parameter.target.parameter, value);
					return;
				}
				return;
			}
			switch (parameter.target.type)
			{
			case AutomationTargetType::SendOn:
				channel.sends[parameter.target.number - 1].on = value != 0.0;
				break;
			case AutomationTargetType::SendPreFader:
				channel.sends[parameter.target.number - 1].preFader = value != 0.0;
				break;
			case AutomationTargetType::SendLevel:
				channel.sends[parameter.target.number - 1].level = value;
				break;
			case AutomationTargetType::DirectRoute:
				require(switchDirectRoute(channel, parameter.target.number - 1, value != 0.0),
					"a direct routing slot needs a destination to be active");
				break;
			case AutomationTargetType::Volume:
				channel.volume = value;
				break;
			case AutomationTargetType::Pan:
				channel.pan = value;
				break;
			case AutomationTargetType::PanLeft:
				channel.panLeft = value;
				break;
			case AutomationTargetType::PanRight:
				channel.panRight = value;
				break;
			case AutomationTargetType::Mute:
				channel.mute = value != 0.0;
				break;
			case AutomationTargetType::Strip:
				setStripValue(channel.sections, parameter.target.parameter, value);
				break;
			case AutomationTargetType::MidiEffect:
			{
				midi::EffectRack& rack =
					parameter.target.number < midi::g_effectSlots ? channel.midiInserts : channel.midiSends;
				std::vector<double>& values = rack.slots[parameter.target.number % midi::g_effectSlots].parameters;
				if (parameter.target.parameter < values.size())
					values[parameter.target.parameter] = value;
				break;
			}
			default:
				setInstrumentValue(project, channel, parameter.target.parameter, value);
				break;
			}
		}

		std::string displayText(const ChannelParameter& parameter, double current, SlotTexts& texts)
		{
			if (const std::optional<std::string> pluginText = texts.toText(parameter, current); pluginText.has_value())
				return *pluginText;
			return processors::valueToText(parameter.info, current);
		}

		std::optional<double> parseText(const ChannelParameter& parameter, const std::string& text, SlotTexts& texts)
		{
			const processors::ParameterInfo& info = parameter.info;
			const auto clamped = [&info](double parsed)
			{ return dsp::clampParameterStep(parsed, info.minimum, info.maximum, info.stepCount, info.stepped); };
			if (const std::optional<double> parsed = texts.toValue(parameter, text);
				parsed.has_value() && std::isfinite(*parsed))
				return clamped(*parsed);
			const std::optional<double> parsed = processors::textToValue(info, text);
			return parsed.has_value() ? std::optional<double>(clamped(*parsed)) : std::nullopt;
		}

		Json describe(
			const Project& project, const Channel& channel, const ChannelParameter& parameter, SlotTexts& texts)
		{
			const processors::ParameterInfo& info = parameter.info;
			const double current = value(project, channel, parameter);
			return {{"target", toJson(parameter.target)}, {"name", info.name}, {"module", parameter.module},
				{"minimum", info.minimum}, {"maximum", info.maximum}, {"default", info.defaultValue},
				{"unit", parameter.pluginText ? parameter.unit : info.unit}, {"stepped", info.stepped},
				{"stepCount", info.stepCount}, {"options", info.options}, {"file", parameter.file}, {"value", current},
				{"text", displayText(parameter, current, texts)}};
		}

		// The channel.set key a parameter's change passes on as, or none for the parameters a link group doesn't link:
		// an instrument's, a MIDI effect's, and the pre section's, which channel.set doesn't pass on either
		// (docs/features/link-groups.md). A plugin's parameter goes on at the slot level instead (p. 460).
		const char* linkKey(const AutomationTarget& target)
		{
			switch (target.type)
			{
			case AutomationTargetType::Volume:
				return "volume";
			case AutomationTargetType::Pan:
				return "pan";
			case AutomationTargetType::Mute:
				return "mute";
			case AutomationTargetType::SendOn:
			case AutomationTargetType::SendPreFader:
			case AutomationTargetType::SendLevel:
				return "sends";
			case AutomationTargetType::DirectRoute:
				return "routing";
			case AutomationTargetType::Strip:
				if (isPreSection(target.parameter))
					return nullptr;
				return isSurroundPan(target.parameter) ? "pan" : stripKey(target.parameter);
			default:
				return nullptr;
			}
		}

		// Passes a parameter's new value on to the channels linked to the channel's, as channel.set does: the fader
		// and the pan by as much as they moved, stopping at their ends, the mute as it is now, a send's level and a
		// section's parameter by as much as they moved (a switch as it is now, p. 460 without Abs), and a plugin's
		// parameter to the same slot of the others. With absolute (Abs, p. 460) every value goes on as it is now. The
		// channels of quickLink (Q-Link, p. 461) take the change as if a group linked them all, with the channels
		// linked to them, and also the pre section and the combined panner's sides, which no group links. Announces
		// every channel and slot it changed.
		void passOn(Project& project, const ProjectModel& model, const Channel& channel,
			const ChannelParameter& parameter, double before, double newValue, const Json& parameters,
			CommandContext& context)
		{
			const bool linked = parameters.value("linked", true);
			const bool absolute = parameters.value("absolute", false);
			std::vector<ObjectId> quick;
			for (const ObjectId other : parameters.value("quickLink", std::vector<ObjectId>{}))
				if (other != channel.id && std::find(quick.begin(), quick.end(), other) == quick.end())
					quick.push_back(other);
			// By as much as it moved, stopping at the parameter's ends (p. 460), or as it is now with Abs or when
			// stepped, as the sections' switches go on.
			const bool level = parameter.target.type == AutomationTargetType::Volume ||
				parameter.target.type == AutomationTargetType::SendLevel;
			const double moved = level ? linkedLevelMove(before, newValue) : newValue - before;
			const auto follow = [&](double old, const processors::ParameterInfo& info)
			{ return absolute || info.stepped ? newValue : std::clamp(old + moved, info.minimum, info.maximum); };
			if (parameter.target.type == AutomationTargetType::Plugin)
			{
				// The inserts link at the slot level (p. 460): the parameter goes on to the same slot of the linked
				// channels that have the same plugin in it.
				const std::vector<ObjectId>& slots = channel.slots;
				const auto at = std::find(slots.begin(), slots.end(), parameter.target.slot);
				if (at == slots.end())
					return;
				const auto index = static_cast<size_t>(std::distance(slots.begin(), at));
				const std::string& plugin = project.slots.at(parameter.target.slot).plugin;
				for (const ObjectId other : linkedTo(project, channel.id, "inserts", linked, quick))
				{
					Channel& otherChannel = project.channels.at(other);
					if (otherChannel.format == ChannelFormat::None || index >= otherChannel.slots.size())
						continue;
					const Slot& otherSlot = project.slots.at(otherChannel.slots[index]);
					if (otherSlot.plugin != plugin)
						continue;
					// From what its plugin has, which may have changed the parameter itself.
					ChannelParameter otherParameter = parameter;
					otherParameter.target.slot = otherSlot.id;
					const double old = value(project, otherChannel, otherParameter);
					const double followed = follow(old, parameter.info);
					if (followed == old)
						continue;
					setValue(project, otherChannel, otherParameter, followed);
					context.emit("plugin.changed", {{"slot", model.describeSlot(project, otherSlot.id)}});
				}
				return;
			}
			const char* key = linkKey(parameter.target);
			std::vector<ObjectId> targets;
			if (key != nullptr)
				targets = linkedTo(project, channel.id, key, linked, quick);
			else if (parameter.target.type == AutomationTargetType::Strip ||
				parameter.target.type == AutomationTargetType::PanLeft ||
				parameter.target.type == AutomationTargetType::PanRight)
				targets = quick; // the pre section and the combined panner's sides: Q-Link only
			for (const ObjectId other : targets)
			{
				Channel& to = project.channels.at(other);
				const Channel unchanged = to;
				switch (parameter.target.type)
				{
				case AutomationTargetType::Volume:
				case AutomationTargetType::Pan:
					followLinkedMove(project, to, key, absolute ? newValue - value(project, to, parameter) : moved);
					break;
				case AutomationTargetType::PanLeft:
				case AutomationTargetType::PanRight:
					if (to.format != ChannelFormat::None)
					{
						double& side =
							parameter.target.type == AutomationTargetType::PanLeft ? to.panLeft : to.panRight;
						side = follow(side, parameter.info);
					}
					break;
				case AutomationTargetType::Mute:
					to.mute = newValue != 0.0;
					break;
				case AutomationTargetType::SendOn:
					if (to.format != ChannelFormat::None)
						to.sends[parameter.target.number - 1].on = newValue != 0.0;
					break;
				case AutomationTargetType::SendPreFader:
					if (to.format != ChannelFormat::None)
						to.sends[parameter.target.number - 1].preFader = newValue != 0.0;
					break;
				case AutomationTargetType::DirectRoute: // a channel without the slot's destination keeps its own
					if (to.format != ChannelFormat::None)
						switchDirectRoute(to, parameter.target.number - 1, newValue != 0.0);
					break;
				case AutomationTargetType::SendLevel: // only a channel with audio has sends
					if (to.format != ChannelFormat::None)
					{
						double& sendLevel = to.sends[parameter.target.number - 1].level;
						sendLevel = follow(sendLevel, parameter.info);
					}
					break;
				default: // a section's parameter, which only a channel with audio has
					if (to.format != ChannelFormat::None)
					{
						const processors::ParameterInfo* info = findStripParameter(parameter.target.parameter);
						setStripValue(to.sections, parameter.target.parameter,
							info == nullptr ? newValue
											: follow(stripValue(to.sections, parameter.target.parameter), *info));
					}
					break;
				}
				if (to == unchanged)
					continue;
				context.emit("channel.changed", {{"channel", toJson(to)}});
			}
		}

		// The mixer section a strip parameter is in.
		std::string sectionName(uint32_t parameter)
		{
			if (isPreSection(parameter))
				return "Pre";
			if (isSurroundPan(parameter))
				return isSurroundDecoder(parameter) ? "Ambisonics Decoder" : "Surround Pan";
			return parameter < StripParameter::GateOn ? "Equalizer" : "Strip";
		}

		Json listParameters(const ProjectModel& model, Project& project, CommandContext& context)
		{
			Channel busSlots;
			const Channel& channel = parameterChannel(project, context.parameters(), busSlots);
			SlotTexts texts(model);
			Json parameters = Json::array();
			for (const ChannelParameter& parameter : channelParameters(project, channel))
				parameters.push_back(describe(project, channel, parameter, texts));
			return {{"parameters", std::move(parameters)}};
		}

		// The parameter set of its group that a target is in, from 1, or 0 for the groups without sets: the equalizer's
		// bands (the first with the bypass), the strip's modules by their switches' ids, the sends, and the pan
		// before the combined panner's sides and the surround panner. The automation panel's Show options step through
		// them (reference manual p. 893). Plugins' depend on the channel: see listAutomationTargets.
		uint32_t automationSet(const AutomationTarget& target)
		{
			if (target.type == AutomationTargetType::Pan)
				return 1;
			if (target.type == AutomationTargetType::PanLeft || target.type == AutomationTargetType::PanRight)
				return 2;
			if (isSendAutomation(target.type))
				return target.number;
			if (target.type != AutomationTargetType::Strip || isPreSection(target.parameter))
				return 0;
			if (isSurroundPan(target.parameter))
				return 3;
			if (target.parameter < StripParameter::GateOn)
				return ((target.parameter - StripParameter::EqBypass) / 10) + 1;
			return ((stripModuleOn(target.parameter) - StripParameter::GateOn) / 10) + 1;
		}

		// What a track's automation tracks can show (reference manual p. 880): its channel's parameters, a MIDI track's
		// instrument's, and on MIDI and instrument tracks pitch bend, channel pressure, the controllers and each
		// pitch's poly pressure, each with the lane the track has for it.
		// What an input or output bus's lanes can automate (#2339, #3045): the parameters of its pre, equalizer and
		// strip sections, the parameters of the plugins in its slots and a top-level output bus's direct routing
		// switches, each with the lane the bus has for it.
		Json listBusAutomationTargets(const ProjectModel& model, const Project& project, ObjectId id)
		{
			const auto bus = std::find_if(
				project.busses.begin(), project.busses.end(), [id](const Bus& each) { return each.id == id; });
			require(bus != project.busses.end(), "no bus " + idText(id));
			Json targets = Json::array();
			const auto add = [&](const AutomationTarget& target, const processors::ParameterInfo& info, double current,
								 const std::string& group)
			{
				ObjectId lane = 0;
				for (const auto& [laneId, other] : project.automation)
					if (other.bus == id && other.target == target)
						lane = laneId;
				targets.push_back({{"target", toJson(target)}, {"name", info.name}, {"module", ""},
					{"minimum", info.minimum}, {"maximum", info.maximum}, {"default", info.defaultValue},
					{"unit", info.unit}, {"stepped", info.stepped}, {"options", info.options}, {"value", current},
					{"text", processors::valueToText(info, current)}, {"group", group}, {"lane", lane},
					{"parameterGroup", automationGroup(target)}, {"parameterSet", automationSet(target)}});
			};
			for (const processors::ParameterInfo& info : stripParameters())
				if (!isSurroundPan(info.id))
					add({AutomationTargetType::Strip, info.id, 0, 0, 0}, info, stripValue(bus->sections, info.id),
						sectionName(info.id));
			if (hasHardwareRouting(*bus))
				for (uint8_t number = 1; number <= g_maxDirectRoutes; ++number)
					add({AutomationTargetType::DirectRoute, 0, number, 0, 0}, directRouteInfo(number),
						(bus->directRouting.actives >> (number - 1)) & 1, "Direct Routing");
			Channel slotsChannel;
			slotsChannel.id = id;
			if (const ConstInsertChain chain = insertChain(project, id))
				slotsChannel.slots = *chain.slots;
			// A plugin's parameters come in sets of eight, numbered so that the slots of all channels and busses line
			// up.
			constexpr uint32_t setSize = 8;
			constexpr uint32_t slotSets = 100000;
			std::map<ObjectId, uint32_t> pluginParameters; // by slot, how many were added
			SlotTexts texts(model);
			for (const ChannelParameter& parameter : channelParameters(project, slotsChannel))
			{
				const Slot& slot = project.slots.at(parameter.target.slot);
				std::string group;
				if (!parameter.module.empty())
					group = parameter.module;
				else if (const processors::BuiltinInfo* builtin = processors::findBuiltinPlugin(slot.plugin))
					group = builtin->name;
				else
					group = !slot.name.empty() ? slot.name : slot.plugin;
				const auto index = static_cast<uint32_t>(
					std::find(slotsChannel.slots.begin(), slotsChannel.slots.end(), parameter.target.slot) -
					slotsChannel.slots.begin());
				Json description = describe(project, slotsChannel, parameter, texts);
				ObjectId lane = 0;
				for (const auto& [laneId, other] : project.automation)
					if (other.bus == id && other.target == parameter.target)
						lane = laneId;
				description["group"] = group;
				description["lane"] = lane;
				description["parameterGroup"] = automationGroup(parameter.target);
				description["parameterSet"] =
					(index * slotSets) + (pluginParameters[parameter.target.slot]++ / setSize) + 1;
				targets.push_back(std::move(description));
			}
			return {{"targets", std::move(targets)}};
		}

		Json listAutomationTargets(const ProjectModel& model, Project& project, CommandContext& context)
		{
			if (context.parameters().contains("bus"))
			{
				require(!context.parameters().contains("track"), "give a track or a bus, not both");
				return listBusAutomationTargets(model, project, context.parameters().at("bus").get<ObjectId>());
			}
			require(context.parameters().contains("track"), "give a track or a bus");
			const auto id = context.parameters().at("track").get<ObjectId>();
			const auto track = project.trackById.find(id);
			require(track != project.trackById.end(), "no track " + idText(id));
			Json targets = Json::array();
			if (track->second.channel == 0)
				return {{"targets", std::move(targets)}};
			const Channel& channel = project.channels.at(track->second.channel);
			// A plugin's parameters come in sets of eight, numbered so that the slots of all channels line up.
			constexpr uint32_t setSize = 8;
			constexpr uint32_t slotSets = 100000;          // the sets a slot has numbers for
			std::map<ObjectId, uint32_t> pluginParameters; // by slot, how many were added
			const auto add = [&](const AutomationTarget& target, Json description, const std::string& group)
			{
				ObjectId lane = 0;
				for (const auto& [laneId, other] : project.automation)
					if (other.track == id && other.target == target)
						lane = laneId;
				description["group"] = group;
				description["lane"] = lane;
				description["parameterGroup"] = automationGroup(target);
				uint32_t set = automationSet(target);
				if (target.type == AutomationTargetType::Plugin)
				{
					const auto slot = std::find(channel.slots.begin(), channel.slots.end(), target.slot);
					set = (static_cast<uint32_t>(slot - channel.slots.begin()) * slotSets) +
						(pluginParameters[target.slot]++ / setSize) + 1;
				}
				description["parameterSet"] = set;
				targets.push_back(std::move(description));
			};
			SlotTexts texts(model);
			for (const ChannelParameter& parameter : channelParameters(project, channel))
			{
				std::string group = "Channel";
				if (isSendAutomation(parameter.target.type))
					group = "Sends";
				if (parameter.target.type == AutomationTargetType::DirectRoute)
					group = "Direct Routing";
				if (parameter.target.type == AutomationTargetType::Instrument)
				{
					if (const processors::BuiltinInfo* info = processors::findBuiltin(channel.instrument))
						group = info->name;
					else
						group = parameter.module.empty() ? channel.instrument : parameter.module;
				}
				else if (parameter.target.type == AutomationTargetType::Plugin)
				{
					const Slot& slot = project.slots.at(parameter.target.slot);
					if (!parameter.module.empty())
						group = parameter.module;
					else if (const processors::BuiltinInfo* builtin = processors::findBuiltinPlugin(slot.plugin))
						group = builtin->name;
					else
						group = !slot.name.empty() ? slot.name : slot.plugin;
				}
				else if (parameter.target.type == AutomationTargetType::Strip)
				{
					group = sectionName(parameter.target.parameter);
				}
				else if (parameter.target.type == AutomationTargetType::MidiEffect)
				{
					group = std::string(parameter.target.number < midi::g_effectSlots ? "MIDI Insert " : "MIDI Send ") +
						std::to_string((parameter.target.number % midi::g_effectSlots) + 1) + ": " +
						processors::findMidiEffect(midiEffectSlot(channel, parameter.target.number).effect)->name;
				}
				add(parameter.target, describe(project, channel, parameter, texts), group);
			}
			// A MIDI track's also those of the instrument it plays (#639), as that instrument's channel has them.
			if (track->second.type == TrackType::Midi)
				if (const Channel* played = instrumentChannelOf(project, track->second))
					for (const ChannelParameter& parameter : channelParameters(project, *played))
						if (parameter.target.type == AutomationTargetType::Instrument)
						{
							const processors::BuiltinInfo* info = processors::findBuiltin(played->instrument);
							std::string groupName = played->instrument;
							if (info != nullptr)
								groupName = info->name;
							else if (!parameter.module.empty())
								groupName = parameter.module;
							add(parameter.target, describe(project, *played, parameter, texts), groupName);
						}
			if (track->second.type != TrackType::Midi && track->second.type != TrackType::Instrument)
				return {{"targets", std::move(targets)}};
			const auto midi = [&](AutomationTargetType type, uint8_t number, const std::string& name, double value)
			{
				const AutomationTarget target{type, 0, number, 0, 0};
				add(target,
					{{"target", toJson(target)}, {"name", name}, {"minimum", 0.0}, {"maximum", 1.0}, {"default", value},
						{"unit", ""}, {"stepped", false}, {"options", Json::array()}, {"value", value},
						{"text", processors::valueToText({}, value)}},
					"MIDI");
			};
			midi(AutomationTargetType::PitchBend, 0, "Pitch Bend", 0.5);
			midi(AutomationTargetType::ChannelPressure, 0, "Channel Pressure", 0.0);
			for (int number = 0; number < 128; ++number)
				midi(AutomationTargetType::Controller, static_cast<uint8_t>(number),
					"Controller " + std::to_string(number), 0.0);
			for (int pitch = 0; pitch < 128; ++pitch)
				midi(AutomationTargetType::PolyPressure, static_cast<uint8_t>(pitch),
					"Poly Pressure " + midi::pitchName(pitch), 0.0);
			return {{"targets", std::move(targets)}};
		}

		Json getParameter(const ProjectModel& model, Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			Channel busSlots;
			const Channel& channel = parameterChannel(project, parameters, busSlots);
			SlotTexts texts(model);
			return {{"parameter",
				describe(project, channel, findParameter(project, channel, target(parameters.at("target"))), texts)}};
		}

		// Takes a value or a text for the parameter, stops at its range, sets it, announces the channel or slot it
		// changed and passes it on to linked channels, and returns the parameter.
		Json setParameter(Project& project, CommandContext& context, const ProjectModel& model)
		{
			const Json& parameters = context.parameters();
			Channel busSlots;
			Channel& channel = parameterChannel(project, parameters, busSlots);
			const ChannelParameter parameter = findParameter(project, channel, target(parameters.at("target")));
			const processors::ParameterInfo& info = parameter.info;
			SlotTexts texts(model);
			require(parameters.contains("value") != parameters.contains("text"), "give a value or text, not both");
			for (const ObjectId other : parameters.value("quickLink", std::vector<ObjectId>{}))
				require(project.channels.count(other) != 0, "no channel " + idText(other) + " in the project");
			double newValue = 0.0;
			if (parameters.contains("value"))
			{
				newValue = parameters.at("value").get<double>();
				require(std::isfinite(newValue), "value must be a finite number");
				newValue = dsp::clampParameterStep(newValue, info.minimum, info.maximum, info.stepCount, info.stepped);
			}
			else
			{
				const auto text = parameters.at("text").get<std::string>();
				const std::optional<double> parsed = parseText(parameter, text, texts);
				if (!parsed.has_value())
					throw CommandError("text \"" + text + "\" isn't a value of " + info.name);
				newValue = *parsed;
			}
			const double before = parameters.value("from", value(project, channel, parameter));
			setValue(project, channel, parameter, newValue);
			if (parameter.target.type == AutomationTargetType::Plugin &&
				project.slots.count(parameter.target.slot) != 0)
			{
				context.emit("plugin.changed", {{"slot", model.describeSlot(project, parameter.target.slot)}});
			}
			else
			{
				Json changed = {{"channel", toJson(channel)}};
				if (isHostedInstrument(channel) &&
					(parameter.target.type == AutomationTargetType::Instrument ||
						parameter.target.type == AutomationTargetType::Plugin))
					changed["instrumentParameter"] = parameter.target.parameter;
				context.emit("channel.changed", std::move(changed));
			}
			passOn(project, model, channel, parameter, before, newValue, parameters, context);
			return {{"parameter", describe(project, channel, parameter, texts)}};
		}

		// The host of an instrument that only loads a program.
		class NoHost final : public plugin::Host
		{
		public:
			void requestRestart() override {}
			void requestProcess() override {}
			void requestCallback() override {}
			void* extension(std::string_view /*id*/) override { return nullptr; }
		};

		// An instrument track's Programs (reference manual p. 194): the program its built-in instrument loads through
		// the plugin wrapper gives the channel's instrument parameters their values, those at their defaults left out.
		Json loadProgram(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			Channel& channel = findChannel(project, parameters);
			const processors::BuiltinInfo* info = processors::findBuiltin(channel.instrument);
			require(info != nullptr, "channel " + idText(channel.id) + " plays no instrument");
			const auto name = parameters.at("program").get<std::string>();
			NoHost host;
			processors::BuiltinPlugin instrument(*info, host, 2);
			auto* presets = instrument.init() ? plugin::extension<plugin::Presets>(instrument) : nullptr;
			std::vector<plugin::PresetInfo> programs;
			if (presets != nullptr)
				programs = presets->presets();
			const auto program = std::find_if(programs.begin(), programs.end(),
				[&name](const plugin::PresetInfo& each) { return each.name == name; });
			require(presets != nullptr && program != programs.end() && presets->loadPreset(*program),
				"the instrument " + info->name + " has no program " + name);
			channel.instrumentParameters.clear();
			for (const processors::ParameterInfo& parameter : info->parameters)
				if (double value = 0.0; instrument.paramValue(parameter.id, value) && value != parameter.defaultValue)
					channel.instrumentParameters[parameter.id] = value;
			context.emit("channel.changed", {{"channel", toJson(channel)}});
			return Json::object();
		}

		// Track quick controls (#195, reference manual pp. 1007-1013): the track a quickControl.* command names, which
		// must have a channel: quick controls are available for the track types that have one (audio, MIDI, instrument,
		// group, effect and VCA tracks).
		Track& quickControlTrack(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("track").get<ObjectId>();
			const auto found = project.trackById.find(id);
			require(found != project.trackById.end(), "no track " + idText(id));
			require(found->second.channel != 0 && project.channels.count(found->second.channel) != 0,
				"track " + idText(id) + " has no channel");
			return found->second;
		}

		// The slot a quickControl.* command names, 0 to 7.
		size_t quickControlSlot(const Json& parameters)
		{
			require(parameters.contains("slot") && parameters.at("slot").is_number_integer(), "slot is required");
			const int64_t slot = parameters.at("slot").get<int64_t>();
			require(slot >= 0 && slot < static_cast<int64_t>(g_maxQuickControls),
				"slot must be 0 to " + std::to_string(g_maxQuickControls - 1));
			return static_cast<size_t>(slot);
		}

		// The channel a slot's parameter is on: the track's own, or another track's (reference manual p. 1012), or none
		// when that track or its channel is gone.
		const Channel* quickControlChannel(const Project& project, const Track& track, size_t slot)
		{
			ObjectId id = track.channel;
			if (const ObjectId other = track.quickControlTracks.at(slot); other != 0)
			{
				const auto found = project.trackById.find(other);
				id = found == project.trackById.end() ? 0 : found->second.channel;
			}
			const auto channel = project.channels.find(id);
			return channel == project.channels.end() ? nullptr : &channel->second;
		}

		// What quickControl.list reports for one slot: the slot and its target, with the track of another track's
		// parameter, and for an assigned one the parameter's description as parameter.list returns it, with the slot
		// and the parameter's channel added. A target that no longer fits the channel, e.g. from a newer build's file
		// or of a track that is gone, reports no parameter.
		Json describeQuickControl(const Project& project, const Track& track, size_t slot, SlotTexts& texts)
		{
			const std::optional<AutomationTarget>& assigned = track.quickControls.at(slot);
			Json target = assigned ? toJson(assigned.value()) : Json(nullptr);
			if (assigned && track.quickControlTracks.at(slot) != 0)
				target["track"] = track.quickControlTracks.at(slot);
			Json item = {{"slot", slot}, {"target", target}};
			const Channel* channel = quickControlChannel(project, track, slot);
			if (!assigned.has_value() || channel == nullptr)
				return item;
			const std::vector<ChannelParameter> parameters = channelParameters(project, *channel);
			const auto found = std::find_if(parameters.begin(), parameters.end(),
				[&assigned](const ChannelParameter& parameter) { return parameter.target == assigned.value(); });
			if (found == parameters.end())
				return item;
			Json description = describe(project, *channel, *found, texts);
			description["slot"] = slot;
			description["channel"] = channel->id;
			description["target"] = std::move(target);
			return description;
		}

		Json quickControlSlots(const ProjectModel& model, const Project& project, const Track& track)
		{
			SlotTexts texts(model);
			Json slots = Json::array();
			for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
				slots.push_back(describeQuickControl(project, track, slot, texts));
			return {{"quickControls", std::move(slots)}};
		}

		Json listQuickControls(const ProjectModel& model, Project& project, CommandContext& context)
		{
			const Track& track = quickControlTrack(project, context.parameters());
			return quickControlSlots(model, project, track);
		}

		// Assigns a channel parameter to a slot (null clears it), checked against the channel's parameters as
		// parameter.list lists them: the track's own channel's, or with track in the target another track's (p. 1012).
		Json assignQuickControl(ProjectModel& model, Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			Track& track = quickControlTrack(project, parameters);
			const size_t slot = quickControlSlot(parameters);
			track.quickControlTracks.at(slot) = 0;
			if (parameters.contains("target") && !parameters.at("target").is_null())
			{
				Json wanted = parameters.at("target");
				const Track* owner = &track;
				if (wanted.is_object() && wanted.contains("track"))
				{
					require(wanted.at("track").is_number_integer(), "target.track must be a track id");
					owner = &quickControlTrack(project, Json{{"track", wanted.at("track")}});
					wanted.erase("track");
				}
				const AutomationTarget assigned = target(wanted);
				findParameter(project, project.channels.at(owner->channel), assigned);
				track.quickControls.at(slot) = assigned;
				if (owner != &track)
					track.quickControlTracks.at(slot) = owner->id;
			}
			else
			{
				track.quickControls.at(slot) = std::nullopt;
			}
			model.cancelDefaultQuickControls(track.id);
			context.emit("track.changed", {{"track", toJson(track)}});
			return quickControlSlots(model, project, track);
		}

		// Changes the value of the parameter assigned to a slot with parameter.set, on the channel the parameter is on.
		Json setQuickControl(Project& project, CommandContext& context, ProjectModel& model)
		{
			Json parameters = context.parameters();
			const Track& track = quickControlTrack(project, parameters);
			const size_t slot = quickControlSlot(parameters);
			const std::optional<AutomationTarget>& assigned = track.quickControls.at(slot);
			if (!assigned.has_value())
				throw CommandError("slot " + std::to_string(slot) + " has no parameter assigned");
			const Channel* on = quickControlChannel(project, track, slot);
			require(on != nullptr,
				"slot " + std::to_string(slot) + "'s track " + idText(track.quickControlTracks.at(slot)) + " is gone");
			parameters.erase("track");
			parameters.erase("slot");
			parameters["channel"] = on->id;
			parameters["target"] = toJson(*assigned);
			return model.runEdit("parameter.set", project, parameters, context);
		}

		// Remove All QC Assignments (reference manual p. 1010): clears every slot.
		Json clearQuickControls(ProjectModel& model, Project& project, CommandContext& context)
		{
			Track& track = quickControlTrack(project, context.parameters());
			bool hadAny = false;
			for (std::optional<AutomationTarget>& slot : track.quickControls)
			{
				hadAny = hadAny || slot.has_value();
				slot = std::nullopt;
			}
			track.quickControlTracks = {};
			model.cancelDefaultQuickControls(track.id);
			if (hadAny)
			{
				context.emit("track.changed", {{"track", toJson(track)}});
			}
			return quickControlSlots(model, project, track);
		}

		// A track's global (VST) quick controls (#195, reference manual pp. 243-244, 1089-1090): the instrument's own
		// up to 8 default quick controls, which the rack shows for each loaded instrument. The user doesn't assign
		// them, and they aren't saved with the project: the instrument provides them. Only the track that plays the
		// instrument has them: an instrument track's or rack return's, not a MIDI track's that plays another one.
		Track& globalQuickControlTrack(Project& project, const Json& parameters)
		{
			Track& track = quickControlTrack(project, parameters);
			require(!project.channels.at(track.channel).instrument.empty(),
				"track " + idText(track.id) + " plays no instrument");
			return track;
		}

		// A hosted instrument's global quick controls (reference manual pp. 1089-1090): its first page for the device
		// (not for a preset) that names automatable parameters, in its 8 slots, or its first 8 automatable, non-hidden,
		// writable parameters in reported order when it has no such page. GNUbase's choice where the manual leaves
		// room.
		std::vector<std::optional<AutomationTarget>> hostedInstrumentQuickControlTargets(
			const ProjectModel& model, const Project& project, const Channel& channel)
		{
			std::vector<AutomationTarget> available;
			if (const auto reported = project.pluginParameters.find(channel.id);
				reported != project.pluginParameters.end())
				for (const PluginParameter& parameter : reported->second)
					if (parameter.automatable && !parameter.hidden && !parameter.readOnly)
						available.push_back({AutomationTargetType::Instrument, parameter.id, 0, 0, 0});
			if (const auto& pages = model.slotRemoteControls())
				for (const plugin::RemoteControlsPage& page : pages(channel.id))
				{
					if (page.forPreset)
						continue;
					std::vector<std::optional<AutomationTarget>> targets(g_maxQuickControls);
					bool any = false;
					for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
					{
						const uint32_t id = page.params.at(slot);
						if (id == plugin::g_noParam)
							continue;
						const auto found = std::find_if(available.begin(), available.end(),
							[id](const AutomationTarget& target) { return target.parameter == id; });
						if (found == available.end())
							continue;
						targets.at(slot) = *found;
						any = true;
					}
					if (any)
						return targets;
				}
			std::vector<std::optional<AutomationTarget>> targets;
			for (const AutomationTarget& target : available)
			{
				targets.emplace_back(target);
				if (targets.size() == g_maxQuickControls)
					break;
			}
			return targets;
		}

		// The targets of the instrument's own default global quick controls, in slot order (reference manual pp.
		// 243-244, 1089-1090). A built-in instrument keeps its default quick controls, what
		// processors::defaultQuickControls gives: its main sound parameters, or else its first 8. A plugin instrument
		// provides its remote controls page, or its first 8 automatable parameters when it has none.
		std::vector<std::optional<AutomationTarget>> globalQuickControlTargets(
			const ProjectModel& model, const Project& project, const Channel& channel)
		{
			std::vector<std::optional<AutomationTarget>> targets;
			if (processors::findBuiltin(channel.instrument) != nullptr)
			{
				for (const uint32_t id : processors::defaultQuickControls(channel.instrument))
					targets.emplace_back(AutomationTarget{AutomationTargetType::Instrument, id, 0, 0, 0});
				return targets;
			}
			return hostedInstrumentQuickControlTargets(model, project, channel);
		}

		// What quickControl.globalList reports for one slot, as describeQuickControl does for a track's own. The
		// values change through parameter.set, with the slot's target.
		Json describeGlobalQuickControl(const Project& project, const Channel& channel,
			const std::vector<std::optional<AutomationTarget>>& targets, size_t slot, SlotTexts& texts)
		{
			if (slot >= targets.size())
				return {{"slot", slot}, {"target", nullptr}};
			const std::optional<AutomationTarget>& assigned = targets.at(slot);
			if (!assigned.has_value())
				return {{"slot", slot}, {"target", nullptr}};
			Json target = toJson(assigned.value());
			Json item = {{"slot", slot}, {"target", target}};
			const std::vector<ChannelParameter> parameters = channelParameters(project, channel);
			const auto found = std::find_if(parameters.begin(), parameters.end(),
				[&assigned](const ChannelParameter& parameter) { return parameter.target == assigned.value(); });
			if (found == parameters.end())
				return item;
			Json description = describe(project, channel, *found, texts);
			description["slot"] = slot;
			description["channel"] = channel.id;
			description["target"] = std::move(target);
			return description;
		}

		Json globalQuickControlSlots(const ProjectModel& model, const Project& project, const Channel& channel)
		{
			const std::vector<std::optional<AutomationTarget>> targets =
				globalQuickControlTargets(model, project, channel);
			SlotTexts texts(model);
			Json slots = Json::array();
			for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
				slots.push_back(describeGlobalQuickControl(project, channel, targets, slot, texts));
			return {{"quickControls", std::move(slots)}};
		}

		Json listGlobalQuickControls(const ProjectModel& model, Project& project, CommandContext& context)
		{
			const Track& track = globalQuickControlTrack(project, context.parameters());
			return globalQuickControlSlots(model, project, project.channels.at(track.channel));
		}

		// A quick control preset (reference manual pp. 1011, 243-244): the 8 slots' targets or nulls, as the user's
		// own presets keep them in the settings folder. A plugin target names its insert by position on the channel
		// (insert, 0 the top one) instead of the slot's id, which only fits the project it came from.
		struct QuickControlPreset
		{
			std::string name;
			Json rules;
		};

		const settings::Format& quickControlPresetsFormat()
		{
			static const settings::Format format{"quick-control-presets", 1,
				{{"quickControl.presets", "The user's quick control presets.", Json{{"type", "array"}}, Json::array()}},
				{}};
			return format;
		}

		// A preset's target as target() takes it: without what names its processor (a plugin target's insert and
		// plugin, an instrument target's instrument, a MIDI effect target's effect), and slot 0 for a plugin target.
		Json withoutProcessor(Json item)
		{
			if (!item.is_object() || !item.contains("type") || !item.at("type").is_string())
				return item;
			const std::string type = item.at("type").get<std::string>();
			if (type == "plugin" && item.contains("insert"))
			{
				item["slot"] = ObjectId{0}; // unsigned, as target() takes a slot id
				item.erase("insert");
				item.erase("plugin");
			}
			if (type == "instrument")
				item.erase("instrument");
			if (type == "midiEffect")
				item.erase("effect");
			return item;
		}

		// A checked preset target on a channel, if the channel has its processor: a plugin target's that insert's slot
		// if it holds that plugin, an instrument target's if the channel plays that instrument, a MIDI effect target's
		// if that MIDI slot holds that effect, since another processor's parameter ids mean other parameters.
		std::optional<AutomationTarget> presetTarget(const Json& item, const Project& project, const Channel& channel)
		{
			AutomationTarget wanted = target(withoutProcessor(item));
			switch (wanted.type)
			{
			case AutomationTargetType::Plugin:
			{
				const auto insert = item.at("insert").get<size_t>();
				if (insert >= channel.slots.size() ||
					project.slots.at(channel.slots.at(insert)).plugin != item.at("plugin").get<std::string>())
					return std::nullopt;
				wanted.slot = channel.slots.at(insert);
				break;
			}
			case AutomationTargetType::Instrument:
				if (channel.instrument != item.at("instrument").get<std::string>())
					return std::nullopt;
				break;
			case AutomationTargetType::MidiEffect:
				if (midiEffectSlot(channel, wanted.number).effect != item.at("effect").get<std::string>())
					return std::nullopt;
				break;
			default:
				break;
			}
			return wanted;
		}

		// A preset's slots as the file and quickControl.presets have them, checked: 8 entries, each null or a target
		// as quickControl.assign takes it, with insert and plugin for a plugin target's slot, an instrument target's
		// instrument and a MIDI effect target's effect.
		Json presetSlotsFromJson(const Json& slots)
		{
			if (!slots.is_array() || slots.size() != g_maxQuickControls)
				throw std::invalid_argument("quickControls must be 8 targets or nulls");
			for (const Json& item : slots)
			{
				if (item.is_null())
					continue;
				if (item.is_object() && item.contains("slot"))
					throw std::invalid_argument("a preset's plugin target names its insert, not its slot");
				const auto names = [&item](const char* key)
				{ return item.is_object() && item.contains(key) && item.at(key).is_string(); };
				const std::string type = names("type") ? item.at("type").get<std::string>() : std::string();
				if (type == "plugin" &&
					!(item.contains("insert") && item.at("insert").is_number_unsigned() && names("plugin")))
					throw std::invalid_argument("a preset's plugin target names its insert and its plugin");
				if (type == "instrument" && !names("instrument"))
					throw std::invalid_argument("a preset's instrument target names its instrument");
				if (type == "midiEffect" && !names("effect"))
					throw std::invalid_argument("a preset's MIDI effect target names its effect");
				try
				{
					target(withoutProcessor(item));
				}
				catch (const CommandError& error)
				{
					throw std::invalid_argument(error.what());
				}
			}
			return slots;
		}

		// The track's assignments as a preset has them, a target with the processor it belongs to: a plugin target
		// with its insert and plugin, an instrument target with its instrument, a MIDI effect target with its effect.
		// One whose processor is no longer on the channel, and another track's parameter (p. 1012), is saved as an
		// empty slot.
		Json presetSlots(const Project& project, const Track& track)
		{
			const Channel& channel = project.channels.at(track.channel);
			Json slots = Json::array();
			for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
			{
				const std::optional<AutomationTarget>& assigned = track.quickControls.at(slot);
				Json item;
				if (track.quickControlTracks.at(slot) != 0)
				{
					slots.push_back(std::move(item));
					continue;
				}
				if (assigned.has_value())
					item = toJson(*assigned);
				if (assigned.has_value() && assigned->type == AutomationTargetType::Plugin)
				{
					const auto insert = std::find(channel.slots.begin(), channel.slots.end(), assigned->slot);
					item.erase("slot");
					item["insert"] = static_cast<size_t>(insert - channel.slots.begin());
					if (insert == channel.slots.end())
						item = nullptr;
					else
						item["plugin"] = project.slots.at(assigned->slot).plugin;
				}
				if (assigned.has_value() && assigned->type == AutomationTargetType::Instrument)
					item["instrument"] = channel.instrument;
				if (assigned.has_value() && assigned->type == AutomationTargetType::MidiEffect)
					item["effect"] = midiEffectSlot(channel, assigned->number).effect;
				if ((item.contains("instrument") && channel.instrument.empty()) ||
					(item.contains("effect") && item.at("effect").get<std::string>().empty()))
					item = nullptr;
				slots.push_back(std::move(item));
			}
			return slots;
		}

		// Loads a preset's assignments into all 8 slots: those of the parameters the track's channel has, a plugin,
		// instrument or MIDI effect target's only if the channel has that processor there; the others are left empty.
		Json loadQuickControlPreset(ProjectModel& model, Project& project, CommandContext& context, const Json& slots)
		{
			Track& track = quickControlTrack(project, context.parameters());
			const Channel& channel = project.channels.at(track.channel);
			const std::vector<ChannelParameter> available = channelParameters(project, channel);
			track.quickControlTracks = {};
			for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
			{
				std::optional<AutomationTarget>& assigned = track.quickControls.at(slot);
				assigned = std::nullopt;
				if (slots.at(slot).is_null())
					continue;
				const std::optional<AutomationTarget> wanted = presetTarget(slots.at(slot), project, channel);
				if (!wanted.has_value())
					continue;
				const AutomationTarget& found = *wanted;
				if (std::any_of(available.begin(), available.end(),
						[&found](const ChannelParameter& parameter) { return parameter.target == found; }))
					assigned = found;
			}
			model.cancelDefaultQuickControls(track.id);
			context.emit("track.changed", {{"track", toJson(track)}});
			return quickControlSlots(model, project, track);
		}
	}

	AutomationTarget channelTarget(const Project& project, const Channel& channel, const Json& json)
	{
		return laneTarget(project, channel, findParameter(project, channel, target(json)).target);
	}

	std::map<ObjectId, std::string> automationLaneNames(const Project& project)
	{
		std::map<ObjectId, std::string> names;
		// A channel's parameters are read once, for all the lanes of its tracks.
		std::map<ObjectId, std::vector<ChannelParameter>> channels;
		const auto nameOf = [&project, &channels](ObjectId channel, const AutomationTarget& wanted)
			-> std::optional<std::string>
		{
			if (channel == 0 || project.channels.count(channel) == 0)
				return std::nullopt;
			auto parameters = channels.find(channel);
			if (parameters == channels.end())
				parameters = channels.emplace(channel, channelParameters(project, project.channels.at(channel))).first;
			for (const ChannelParameter& parameter : parameters->second)
				if (parameter.target == wanted)
					return parameter.info.name;
			return std::nullopt;
		};
		for (const auto& [id, lane] : project.automation)
		{
			const auto track = project.trackById.find(lane.track);
			if (lane.track == 0 || track == project.trackById.end())
				continue;
			// The MIDI targets have the names automationLane.targets gives them.
			switch (lane.target.type)
			{
			case AutomationTargetType::PitchBend:
				names[id] = "Pitch Bend";
				continue;
			case AutomationTargetType::ChannelPressure:
				names[id] = "Channel Pressure";
				continue;
			case AutomationTargetType::Controller:
				names[id] = "Controller " + std::to_string(lane.target.number);
				continue;
			case AutomationTargetType::PolyPressure:
				names[id] = "Poly Pressure " + midi::pitchName(lane.target.number);
				continue;
			default:
				break;
			}
			std::optional<std::string> name = nameOf(track->second.channel, lane.target);
			// A MIDI track plays the instrument of another track (#639), whose parameters are that channel's.
			if (!name.has_value() && lane.target.type == AutomationTargetType::Instrument)
				if (const Channel* played = instrumentChannelOf(project, track->second))
					name = nameOf(played->id, lane.target);
			if (name.has_value())
				names[id] = std::move(*name);
		}
		return names;
	}

	bool assignDefaultQuickControls(const ProjectModel& model, const Project& project, Track& track)
	{
		const Channel* played = instrumentChannelOf(project, track);
		std::vector<std::optional<AutomationTarget>> targets;
		ObjectId owner = 0;
		if (played != nullptr && !played->instrument.empty())
		{
			// The instrument the track plays decides.
			targets = globalQuickControlTargets(model, project, *played);
			owner = played->track == track.id ? 0 : played->track;
		}
		else
		{
			// A track that plays no instrument takes the defaults of its own hosted effect insert.
			const auto channel = project.channels.find(track.channel);
			if (channel != project.channels.end())
				for (const AutomationTarget& target : hostedEffectQuickControlTargets(project, channel->second))
					targets.emplace_back(target);
			if (targets.empty())
				return false;
		}
		track.quickControls = {};
		track.quickControlTracks = {};
		for (size_t slot = 0; slot < targets.size() && slot < g_maxQuickControls; ++slot)
		{
			const std::optional<AutomationTarget>& target = targets.at(slot);
			if (!target.has_value())
				continue;
			track.quickControls.at(slot) = target.value();
			track.quickControlTracks.at(slot) = owner;
		}
		return true;
	}

	void ProjectModel::registerParameterCommands(Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json targetSchema = objectSchema(
			{{"type",
				 {{"type", "string"},
					 {"enum",
						 {"volume", "pan", "panLeft", "panRight", "mute", "instrument", "plugin", "strip", "midiEffect",
							 "sendLevel", "sendOn", "sendPreFader", "directRoute"}}}},
				{"parameter", {{"type", "integer"}, {"minimum", 0}, {"maximum", UINT32_MAX}}},
				{"slot", {{"type", "integer"}, {"minimum", 0}}}, {"number", {{"type", "integer"}, {"minimum", 0}}}},
			{"type"});
		const Json parameterResult = {
			{"type", "object"}, {"properties", {{"parameter", {{"type", "object"}}}}}, {"required", {"parameter"}}};

		add(engine,
			{"parameter.list", 1,
				"The automatable parameters of a channel: on channels with audio the fader's volume (in dB, up to the "
				"project's maxVolume), pan, panLeft and panRight (-1 to 1, see channel.set) and mute (0 off, 1 on, the "
				"channel's mute button), audio send controls (sendLevel in dB, sendOn and sendPreFader as stepped "
				"0/1 values, number 1-16), direct routing destination switches (directRoute, stepped 0/1, number the "
				"slot 1-8; "
				"setting one switches as channel.set's directRouting does), and on instrument tracks "
				"the parameters of their instrument (processor.list for built-in instruments), then on channels "
				"with audio the channel strip's sections (targets of type strip: the "
				"pre section's gain, phase and low and high cut, the equalizer's bypass and bands and the "
				"strip's modules, the values channel.set changes in pre, eq and strip; switches are 0 or 1, "
				"cut slopes and the types of EQ bands 1 and 4 and of the modules stepped choices), then on MIDI and "
				"instrument tracks "
				"those of the MIDI effects in their MIDI insert and send slots, with targets of type midiEffect that "
				"name the slot (number: 0-3 the inserts, 4-7 the sends), then those of the built-in "
				"plugins in its slots and those they reported (plugin.parameters), top to bottom, with targets of "
				"type plugin that name the slot. Each has its target, as automationLane.add takes it, its name, its "
				"module (the group path a plugin reported for the parameter, empty otherwise), minimum, maximum, "
				"default, unit, whether it is stepped and stepCount (0 for whole-number steps or a continuous "
				"range, otherwise the number of equal steps between minimum and maximum), "
				"options (the names of a stepped parameter's values from the minimum on, if it has any), whether it is "
				"a file (its value is the hash of its path and its text the path, set through parameter.set's text), "
				"its "
				"static value and text, the value as it is displayed: for a parameter a plugin reported, the plugin's "
				"own "
				"text (Params::paramValueToText), else generic number text. Automation overrides the static value "
				"while it plays. MIDI channels have only mute, which silences their notes and controllers, and their "
				"MIDI effects: their volume and pan are MIDI controllers (channel.set midiVolume and midiPan). With "
				"the "
				"id of a top-level bus as channel, the parameters of the plugins in its slots, which have lanes as "
				"on a channel; bus.set changes the bus's other settings.",
				objectSchema({{"channel", idSchema}}, {"channel"}),
				{{"type", "object"}, {"properties", {{"parameters", {{"type", "array"}}}}},
					{"required", {"parameters"}}},
				true},
			[this](Project& project, CommandContext& context) { return listParameters(*this, project, context); });
		add(engine,
			{"parameter.get", 1,
				"One parameter of a channel, or of a plugin on a bus, named by its target, as parameter.list "
				"returns it.",
				objectSchema({{"channel", idSchema}, {"target", targetSchema}}, {"channel", "target"}), parameterResult,
				true},
			[this](Project& project, CommandContext& context) { return getParameter(*this, project, context); });
		add(engine,
			{"parameter.set", 1,
				"Sets the static value of a channel's parameter, or of one of a plugin on a bus (see "
				"parameter.list), named by its target, from "
				"either value or text: the name of one of its options, or a number, optionally followed by its unit, "
				"in any case (\"-6 dB\"); for a parameter a plugin reported, the plugin's own text conversion "
				"(Params::paramTextToValue) is tried first, then the generic number and unit text. Values beyond the "
				"range stop at its ends, and stepped parameters round to their steps. Volume and pan changes glide "
				"over 5 ms. A channel that gets another instrument "
				"starts with its parameters at their defaults. On a channel in a link group (linkGroup.add) a change "
				"of the fader's volume, pan or mute, of a send's level, of a direct routing switch (when the group "
				"links the routing) or of the strip's equalizer or dynamics goes on "
				"to its other channels as channel.set passes it on, the fader, the pan, the send levels and the "
				"section's parameters by as much as they moved, stopping at their ends (a switch as it is now), to "
				"the channels that have them, unless linked is false; a plugin's parameter in one of its slots goes on "
				"to the same slot of the others, by as much "
				"as it moved, when the group links the inserts; all in the same undo step. With absolute (Abs, "
				"reference manual p. 460) the linked channels take the value as given instead. from gives the value "
				"that they move from there in place of the static one: what the control showed when the user took it, "
				"such as what its automation played (automation.values). quickLink (Q-Link, "
				"p. 461) lists channels that take the change too, with the channels linked to them, as if one group "
				"linked everything, also while linked is false; they also take the pre section's parameters and the "
				"combined panner's sides, which no group links. While playback runs, a "
				"change of a parameter whose automation lane has write on, or whose track writes automation "
				"(track.set's writeAutomation, which adds the lane), is written as a point of the lane's write "
				"pass (see automationLane.set and automation.set). With released (default false) and no value or "
				"text, the command only says that the control was released (the mouse button up): a lane that a "
				"locate or a cycle jump punched out while its control was held writes again from the next touch, "
				"and in touch mode the release is the punch out of a running pass (reference manual p. 894). With held "
				"false (default true) the change comes from a control that can't tell when it is let go, such as a "
				"MIDI "
				"controller of the generic remote: a jump then ends its pass without blocking the lane. With automate "
				"false (default true) the change isn't written as automation. For a hosted instrument parameter, "
				"channel.changed also gives its id as instrumentParameter. Returns the parameter.",
				objectSchema(
					{{"channel", idSchema}, {"target", targetSchema}, {"value", {{"type", "number"}}},
						{"text", {{"type", "string"}}}, {"linked", {{"type", "boolean"}}},
						{"absolute", {{"type", "boolean"}}}, {"quickLink", {{"type", "array"}, {"items", idSchema}}},
						{"released", {{"type", "boolean"}}}, {"held", {{"type", "boolean"}}},
						{"automate", {{"type", "boolean"}}}, {"from", {{"type", "number"}}}},
					{"channel", "target"}),
				parameterResult, false},
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const bool released = parameters.value("released", false);
				const ObjectId channelId = parameters.at("channel").get<ObjectId>();
				const auto found = project.channels.find(channelId);
				const bool onChannel = found != project.channels.end();
				const bool onBus = !onChannel && isBus(project, channelId);
				ObjectId owner = 0;
				if (onChannel)
					owner = found->second.track;
				else if (onBus)
					owner = channelId;
				Channel busSlots;
				const Channel* changed = nullptr;
				if (onChannel || onBus)
					changed = &parameterChannel(project, parameters, busSlots);
				Json result;
				if (parameters.contains("value") || parameters.contains("text"))
				{
					// A direct routing switch switches other slots too, and other channels' with quickLink or a link
					// group: each is written, not only the target's.
					std::map<ObjectId, uint8_t> actives;
					const bool automate = parameters.value("automate", true);
					if (automate && parameters.at("target").value("type", "") == "directRoute")
						for (const auto& [id, each] : project.channels)
							actives[id] = each.directRouting.actives;
					AutomationWrite write;
					write.held = parameters.value("held", true);
					const bool writes = automate && actives.empty() && writesAutomation(project) && owner != 0;
					if (writes)
						write.before =
							value(project, *changed, findParameter(project, *changed, target(parameters.at("target"))));
					result = setParameter(project, context, *this);
					touchParameter(project, context); // the last touched parameter (automation.touched)
					// A change on a write-enabled lane while playback runs is written as a point of the lane's write
					// pass, as channel.set's are (reference manual p. 871): instrument, plugin, strip and MIDI effect
					// parameters too.
					const double newValue = result.at("parameter").at("value").get<double>();
					if (!actives.empty())
					{
						const auto slot = static_cast<uint8_t>(1u << (target(parameters.at("target")).number - 1u));
						writeDirectRouteSwitches(project, context, actives, slot, newValue != 0.0 ? slot : uint8_t{0});
					}
					else if (writes)
					{
						writeAutomationPoint(project, context, owner,
							laneTarget(project, *changed, target(parameters.at("target"))), newValue,
							context.call("transport.get"), write);
					}
				}
				else
				{
					require(released, "give a value or text, or released");
					require(changed != nullptr, "no channel " + idText(channelId));
					const ChannelParameter parameter =
						findParameter(project, *changed, target(parameters.at("target")));
					SlotTexts texts(*this);
					result = {{"parameter", describe(project, *changed, parameter, texts)}};
				}
				// The control released (released: the mouse button up): a lane a jump punched out while its
				// control was held writes again from the next touch, and in touch mode the release punches a
				// running pass out (p. 894).
				if (released && owner != 0)
					releaseAutomationLane(
						project, context, owner, laneTarget(project, *changed, target(parameters.at("target"))));
				return result;
			});
		add(engine,
			{"automation.release", 1,
				"Lets go of controls without changing them, as the end of a drag does (the mouse button up): what "
				"released does in channel.set, bus.set and parameter.set, but without a value. controls names them by "
				"the parameters of those commands: channel with volume, pan, panLeft, panRight, mute, sends, pre, eq "
				"or "
				"strip (every control of the channel with none of them), bus with pre, eq or strip, or channel with a "
				"target; the values in them are ignored, and so are channels and busses that are gone. In touch mode "
				"this punches their running write passes out at the project cursor, in latch and cross-over mode they "
				"go on without a held control, and a lane that a jump punched out while its control was held writes "
				"again from the next touch (reference manual pp. 885, 894). A waiting touch write is cancelled, "
				"and its lane plays again. In a history.transaction with the merge "
				"key "
				"of the drag's steps, it joins their undo step. No undo step when no pass ended.",
				objectSchema({{"controls", {{"type", "array"}, {"items", {{"type", "object"}}}}}}, {"controls"}),
				Json::object(), false},
			[this](Project& project, CommandContext& context)
			{
				const auto running = [this]
				{
					return std::count_if(m_automationPasses.begin(), m_automationPasses.end(),
						[](const auto& pass) { return pass.second.active; });
				};
				const auto before = running();
				for (const Json& control : context.parameters().at("controls"))
				{
					if (control.contains("bus"))
					{
						releaseChangedBusAutomation(project, context, control);
						continue;
					}
					require(control.contains("channel"), "a control needs its channel or bus");
					if (!control.contains("target"))
						releaseChangedChannelAutomation(project, context, control);
					else if (const auto channel = project.channels.find(control.at("channel").get<ObjectId>());
						channel != project.channels.end())
						releaseAutomationLane(project, context, channel->second.track,
							laneTarget(project, channel->second, target(control.at("target"))));
				}
				if (running() == before)
					context.markUnchanged(); // no pass ended: no modified project without an undo step
				return Json::object();
			});
		add(engine,
			{"instrument.loadProgram", 1,
				"Loads a program of an instrument track's built-in instrument, by name as processor.list lists them "
				"(the track list's Programs): the channel's instrument parameters get the program's values and the "
				"others their defaults, replacing those set before. One undo step.",
				objectSchema({{"channel", idSchema}, {"program", {{"type", "string"}}}}, {"channel", "program"}),
				objectSchema(Json::object()), false},
			loadProgram);
		const Json instrumentResultSchema = objectSchema({{"channel", {{"type", "object"}}}}, {"channel"});
		addEdit(engine,
			{"instrument.setActive", 1,
				"Activates or deactivates the loaded instrument's live source, keeping its parameters, "
				"A/B banks and MIDI routing. Applies to instrument tracks and rack returns. One undo step; emits "
				"channel.changed and returns the channel. The flag is saved in native project data.",
				objectSchema({{"channel", idSchema}, {"active", {{"type", "boolean"}}}}, {"channel", "active"}),
				instrumentResultSchema, false},
			"Activate instrument",
			[](Project& project, CommandContext& context)
			{
				Channel& channel = instrumentChannel(project, context, true);
				channel.instrumentActive = context.parameters().at("active").get<bool>();
				return instrumentResult(channel, context);
			});
		addEdit(engine,
			{"instrument.setBypass", 1,
				"Bypasses an external instrument (externalInstrument.add) on an instrument track or rack return, or "
				"ends its bypass (Bypass External Instrument, reference manual p. 50): all its returns are silent, "
				"while its MIDI device still gets the track's MIDI and delay compensation stays, unlike with "
				"instrument.setActive. Refused for other instruments. Another instrument starts without it. One undo "
				"step; emits channel.changed and returns the channel, whose instrumentBypass it is.",
				objectSchema({{"channel", idSchema}, {"bypass", {{"type", "boolean"}}}}, {"channel", "bypass"}),
				instrumentResultSchema, false},
			"Bypass instrument",
			[](Project& project, CommandContext& context)
			{
				Channel& channel = instrumentChannel(project, context, true);
				require(externalInstrumentName(channel.instrument).has_value(),
					"only an external instrument can be bypassed");
				channel.instrumentBypass = context.parameters().at("bypass").get<bool>();
				return instrumentResult(channel, context);
			});
		addEdit(engine,
			{"instrument.switchSettings", 1,
				"Switches the loaded built-in instrument's A/B parameter banks. B starts as a copy of A. "
				"The active bank is channel.settingsB; instrumentParameters holds its values and otherParameters "
				"the other bank. Applies to instrument tracks and rack returns, including inactive instruments. "
				"One undo step; emits channel.changed and returns the channel. Both banks persist in native data.",
				objectSchema({{"channel", idSchema}}, {"channel"}), instrumentResultSchema, false},
			"Switch instrument A/B settings",
			[](Project& project, CommandContext& context)
			{
				Channel& channel = instrumentChannel(project, context);
				auto other = channel.otherParameters.value_or(channel.instrumentParameters);
				channel.otherParameters = channel.instrumentParameters;
				channel.instrumentParameters = std::move(other);
				channel.settingsB = !channel.settingsB;
				return instrumentResult(channel, context);
			});
		addEdit(engine,
			{"instrument.copySettingsToOther", 1,
				"Applies the loaded built-in instrument's current parameter settings to its other A/B bank, "
				"creating that bank if needed, without switching banks. Copies parameter values only; samples, "
				"routing and automation stay. One undo step; emits channel.changed and returns the channel.",
				objectSchema({{"channel", idSchema}}, {"channel"}), instrumentResultSchema, false},
			"Apply instrument settings to both banks",
			[](Project& project, CommandContext& context)
			{
				Channel& channel = instrumentChannel(project, context);
				channel.otherParameters = channel.instrumentParameters;
				return instrumentResult(channel, context);
			});

		// One of automationLane.targets: a parameter as parameter.list describes it, or a MIDI target, with its group
		// and lane.
		const Json number = {{"type", "number"}};
		const Json text = {{"type", "string"}};
		const Json targetItem = objectSchema(
			{{"target", {{"type", "object"}}}, {"name", text}, {"module", text}, {"minimum", number},
				{"maximum", number}, {"default", number}, {"unit", text}, {"stepped", {{"type", "boolean"}}},
				{"stepCount", {{"type", "integer"}, {"minimum", 0}}}, {"options", {{"type", "array"}, {"items", text}}},
				{"file", {{"type", "boolean"}}}, {"value", number}, {"text", text}, {"group", text}, {"lane", idSchema},
				{"parameterGroup", {{"type", "string"}, {"enum", g_automationGroups}}},
				{"parameterSet", {{"type", "integer"}, {"minimum", 0}}}},
			{"target", "name", "minimum", "maximum", "default", "unit", "stepped", "options", "value", "text", "group",
				"lane", "parameterGroup", "parameterSet"});
		add(engine,
			{"automationLane.targets", 1,
				"What a track's automation lanes can automate, in the order automation tracks offer them: its "
				"channel's parameters as parameter.list returns them (on a MIDI track routed to an instrument track or "
				"a rack return, the instrument targets of the instrument it plays), then on MIDI and instrument "
				"tracks pitch bend, channel pressure, controllers 0 to 127 and poly pressure per pitch 0 to 127 "
				"(polyPressure, target.number the pitch; MIDI channel 0, from 0 to 1, pitch bend's default 0.5; a MIDI "
				"track whose midiChannel is set, channel.set, plays them on that channel). "
				"Each also has group (Channel, the instrument's or plugin's name, a plugin parameter's module path "
				"when it has one, Pre, Equalizer or Strip for the channel strip's sections, or MIDI) and lane, the "
				"id of the track's automation lane for it, or 0; parameterGroup, its group of automation.set's "
				"suspendRead, and parameterSet, which numbers the sets that the automation panel's Show options step "
				"through in their order: an equalizer band, a module of the channel strip, a send, the pan "
				"or its sides, eight parameters of an insert, 0 for groups without sets. "
				"Tracks without a channel have none. With bus instead "
				"of track (an input or output bus, #2339), the parameters of its pre, equalizer and strip "
				"sections, the parameters of the plugins in its slots (#3045) and a top-level output bus's direct "
				"routing switches, with the bus's lanes.",
				objectSchema({{"track", idSchema}, {"bus", idSchema}}),
				objectSchema({{"targets", {{"type", "array"}, {"items", targetItem}}}}, {"targets"}), true},
			[this](Project& project, CommandContext& context)
			{ return listAutomationTargets(*this, project, context); });
	}

	// The quick controls' remote control (#195, reference manual pp. 1088-1090): the MIDI input port and the control
	// change (MIDI channel and controller) assigned to each of the 8 slots, saved globally in the settings folder, with
	// pick-up mode. The focused track is session state, not saved. The track quick controls and the global (VST) quick
	// controls have a setup each.
	namespace
	{
		struct QuickControlRemoteBinding
		{
			int channel = 0;    // 0 to 15
			int controller = 0; // 0 to 127
			bool operator==(const QuickControlRemoteBinding& other) const
			{
				return channel == other.channel && controller == other.controller;
			}
		};

		Json remoteControlBindingSchema()
		{
			return {{"type", {"object", "null"}},
				{"properties",
					{{"channel", {{"type", "integer"}, {"minimum", 0}, {"maximum", 15}}},
						{"controller", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}}}},
				{"required", {"channel", "controller"}}, {"additionalProperties", false}};
		}

		Json remoteControlSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"input", {{"type", "string"}}}, {"output", {{"type", "string"}}},
						{"pickup", {{"type", "boolean"}}},
						{"controls",
							{{"type", "array"}, {"minItems", g_maxQuickControls}, {"maxItems", g_maxQuickControls},
								{"items", remoteControlBindingSchema()}}}}},
				// Setups saved before the MIDI output have none.
				{"required", {"input", "pickup", "controls"}}, {"additionalProperties", false}};
		}

		Json remoteControlDefault()
		{
			Json controls = Json::array();
			for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
				controls.push_back(nullptr);
			return {{"input", ""}, {"output", ""}, {"pickup", false}, {"controls", std::move(controls)}};
		}

		const settings::Format& quickControlRemoteFormat()
		{
			static const settings::Format format{"quick-control-remote", 1,
				{{"quickControl.remote",
					 "The track quick controls' remote control setup (quickControl.setRemote, reference manual pp. "
					 "1088-1089): the MIDI input and output ports, pick-up mode and the control change of each slot.",
					 remoteControlSchema(), remoteControlDefault()},
					{"quickControl.globalRemote",
						"The global (VST) quick controls' remote control setup (quickControl.setGlobalRemote, "
						"reference "
						"manual pp. 1089-1090): the MIDI input and output ports, pick-up mode and the control change "
						"of "
						"each slot.",
						remoteControlSchema(), remoteControlDefault()}},
				{}};
			return format;
		}

		struct QuickControlRemote
		{
			struct SlotState
			{
				bool tracking = false;
				int hardware = -1;
				double parameterValue = 0.0;
			};

			QuickControlRemote(const std::filesystem::path& directory, std::string settingKey)
				: store(quickControlRemoteFormat(), directory), key(std::move(settingKey))
			{
				const Json& value = store.value(key);
				input = value.at("input").get<std::string>();
				output = value.value("output", std::string());
				sent.fill(-1);
				pickup = value.at("pickup").get<bool>();
				const Json& listed = value.at("controls");
				for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
					if (listed.at(slot).is_object())
						controls.at(slot) = QuickControlRemoteBinding{
							listed.at(slot).at("channel").get<int>(), listed.at(slot).at("controller").get<int>()};
			}

			settings::Store store;
			std::string key;
			std::string input;
			std::string output; // where the feedback goes, "" for nowhere
			bool pickup = false;
			std::array<std::optional<QuickControlRemoteBinding>, g_maxQuickControls> controls{};
			int learn = -1;     // the slot waiting for a control change, -1 for none
			ObjectId track = 0; // the focused track, 0 for none
			std::array<SlotState, g_maxQuickControls> states{};
			std::array<int, g_maxQuickControls> sent{}; // what each control of the device shows, -1 when unknown
		};

		Json remoteControlsJson(
			const std::array<std::optional<QuickControlRemoteBinding>, g_maxQuickControls>& controls)
		{
			Json listed = Json::array();
			for (const std::optional<QuickControlRemoteBinding>& binding : controls)
				listed.push_back(
					binding ? Json{{"channel", binding->channel}, {"controller", binding->controller}} : Json(nullptr));
			return listed;
		}

		Json remoteToJson(const QuickControlRemote& remote)
		{
			return {{"input", remote.input}, {"output", remote.output}, {"pickup", remote.pickup},
				{"controls", remoteControlsJson(remote.controls)},
				{"learn", remote.learn >= 0 ? Json(remote.learn) : Json(nullptr)},
				{"track", remote.track != 0 ? Json(remote.track) : Json(nullptr)}};
		}

		void storeRemote(QuickControlRemote& remote, std::string input, std::string output, bool pickup,
			const std::array<std::optional<QuickControlRemoteBinding>, g_maxQuickControls>& controls)
		{
			remote.store.set(remote.key,
				{{"input", input}, {"output", output}, {"pickup", pickup}, {"controls", remoteControlsJson(controls)}});
			if (output != remote.output || controls != remote.controls)
				remote.sent.fill(-1);
			remote.input = std::move(input);
			remote.output = std::move(output);
			remote.pickup = pickup;
			remote.controls = controls;
		}

		// The parameters that a command changed so far, by channel and target.
		using ChangedParameters = std::set<std::pair<ObjectId, Json>>;

		// Applies a hardware control value to a slot's channel parameter with parameter.set, with pick-up mode when on.
		// Returns whether it set the parameter.
		bool applyRemoteHardwareValue(Project& project, CommandContext& context, ProjectModel& model,
			QuickControlRemote& remote, size_t slot, Channel& channel, const ChannelParameter& parameter, int hardware,
			ChangedParameters& changed)
		{
			const processors::ParameterInfo& info = parameter.info;
			if (!(info.maximum > info.minimum))
				return false;
			// What the control shows (#3212): what the automation plays, or what this command set already, as the
			// played values are only announced again after it.
			const Json target = toJson(parameter.target);
			const double set = value(project, channel, parameter);
			const double current =
				changed.count({channel.id, target}) != 0 ? set : model.playedValue(channel.id, target).value_or(set);
			QuickControlRemote::SlotState& state = remote.states.at(slot);
			if (remote.pickup)
			{
				const int wanted =
					static_cast<int>(std::lround((current - info.minimum) / (info.maximum - info.minimum) * 127.0));
				const bool tracking = state.tracking && state.parameterValue == current;
				if (!tracking)
				{
					const int previous = state.hardware;
					bool crossed = false;
					if (previous < 0)
						crossed = hardware == wanted;
					else if (previous < wanted)
						crossed = hardware >= wanted;
					else if (previous > wanted)
						crossed = hardware <= wanted;
					else
						crossed = true;
					if (!crossed)
					{
						state.hardware = hardware;
						state.tracking = false;
						return false;
					}
				}
			}
			const double newValue =
				info.minimum + ((static_cast<double>(hardware) / 127.0) * (info.maximum - info.minimum));
			// held false: a MIDI control has no release, so a jump must not block the lanes it writes (#2873).
			const Json result = model.runEdit("parameter.set", project,
				{{"channel", channel.id}, {"target", target}, {"value", newValue}, {"held", false}, {"from", current}},
				context);
			changed.emplace(channel.id, target);
			state.tracking = true;
			state.hardware = hardware;
			state.parameterValue = result.at("parameter").at("value").get<double>();
			remote.sent.at(slot) = hardware;
			return true;
		}

		bool applyRemoteControlValue(Project& project, CommandContext& context, ProjectModel& model,
			QuickControlRemote& remote, size_t slot, int hardware, ChangedParameters& changed)
		{
			if (remote.track == 0)
				return false;
			const auto foundTrack = project.trackById.find(remote.track);
			if (foundTrack == project.trackById.end())
				return false;
			const Track& track = foundTrack->second;
			if (track.channel == 0 || project.channels.count(track.channel) == 0)
				return false;
			const std::optional<AutomationTarget>& assigned = track.quickControls.at(slot);
			if (!assigned.has_value())
			{
				remote.states.at(slot) = {};
				return false;
			}
			const Channel* on = quickControlChannel(project, track, slot);
			if (on == nullptr)
			{
				remote.states.at(slot) = {};
				return false;
			}
			Channel& channel = project.channels.at(on->id);
			ChannelParameter parameter;
			try
			{
				parameter = findParameter(project, channel, *assigned);
			}
			catch (const CommandError&)
			{
				remote.states.at(slot) = {};
				return false; // the assigned parameter is gone
			}
			return applyRemoteHardwareValue(
				project, context, model, remote, slot, channel, parameter, hardware, changed);
		}

		bool applyGlobalRemoteControlValue(Project& project, CommandContext& context, ProjectModel& model,
			QuickControlRemote& remote, size_t slot, int hardware, ChangedParameters& changed)
		{
			if (remote.track == 0)
				return false;
			const auto foundTrack = project.trackById.find(remote.track);
			if (foundTrack == project.trackById.end())
			{
				remote.states.at(slot) = {};
				return false;
			}
			const Track& track = foundTrack->second;
			if (track.channel == 0 || project.channels.count(track.channel) == 0)
			{
				remote.states.at(slot) = {};
				return false;
			}
			Channel& channel = project.channels.at(track.channel);
			if (channel.instrument.empty())
			{
				remote.states.at(slot) = {};
				return false;
			}
			const std::vector<std::optional<AutomationTarget>> targets =
				globalQuickControlTargets(model, project, channel);
			if (slot >= targets.size())
			{
				remote.states.at(slot) = {};
				return false;
			}
			const std::optional<AutomationTarget>& target = targets.at(slot);
			if (!target.has_value())
			{
				remote.states.at(slot) = {};
				return false;
			}
			ChannelParameter parameter;
			try
			{
				parameter = findParameter(project, channel, *target);
			}
			catch (const CommandError&)
			{
				remote.states.at(slot) = {};
				return false; // the instrument parameter is gone
			}
			return applyRemoteHardwareValue(
				project, context, model, remote, slot, channel, parameter, hardware, changed);
		}

		// Sends the slots' controls the values that their parameters show, when they changed since the device last got
		// or sent them: the control change that a control sends, with the value of its parameter; 0 for an empty slot
		// (MIDI Output, pp. 1088, 1090).
		void sendQuickControlFeedback(const ProjectModel& model, const Project& project, const CommandContext& context,
			QuickControlRemote& remote, bool global)
		{
			if (remote.output.empty())
				return;
			for (const std::string& event : context.eventNames())
				if (event == "midi.changed")
					remote.sent.fill(-1); // the device may be back, without what it was sent before
			const auto track = project.trackById.find(remote.track);
			const Channel* own = nullptr;
			if (track != project.trackById.end())
				if (const auto found = project.channels.find(track->second.channel); found != project.channels.end())
					own = &found->second;
			std::vector<std::optional<AutomationTarget>> targets;
			if (global && own != nullptr && !own->instrument.empty())
				targets = globalQuickControlTargets(model, project, *own);
			else if (!global && own != nullptr)
				targets.assign(track->second.quickControls.begin(), track->second.quickControls.end());
			targets.resize(g_maxQuickControls);
			for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
			{
				const std::optional<QuickControlRemoteBinding>& binding = remote.controls.at(slot);
				if (!binding)
					continue;
				int shown = 0;
				if (const std::optional<AutomationTarget>& target = targets.at(slot))
					if (const Channel* on = global ? own : quickControlChannel(project, track->second, slot))
						shown = static_cast<int>(
							std::lround(model.controlPosition(*on, toJson(*target)).value_or(0.0) * 127.0));
				if (shown == remote.sent.at(slot))
					continue;
				audio::MidiMessage message;
				message.size = 3;
				message.bytes = {static_cast<uint8_t>(0xB0 | binding->channel),
					static_cast<uint8_t>(binding->controller), static_cast<uint8_t>(shown)};
				remote.sent.at(slot) = model.playMidiOutput(remote.output, message) ? shown : -1;
			}
		}

		void applyRemoteInput(
			ProjectModel& model, Project& project, CommandContext& context, QuickControlRemote& remote, bool global)
		{
			const uint64_t inputPort = chordPadPortHash(remote.input);
			auto controls = remote.controls;
			bool learned = false;
			bool applied = false;
			ChangedParameters changed;
			for (const Json& event : context.parameters().at("events"))
			{
				if (const auto port = event.find("port"); port != event.end() && port->get<uint64_t>() != inputPort)
					continue;
				const int channel = event.at("channel").get<int>();
				const int controller = event.at("controller").get<int>();
				const int hardware = event.at("value").get<int>();
				if (remote.learn >= 0)
				{
					const auto slot = static_cast<size_t>(remote.learn);
					const QuickControlRemoteBinding binding{channel, controller};
					if (controls.at(slot) == binding)
						continue;
					for (size_t other = 0; other < g_maxQuickControls; ++other)
						if (other != slot && controls.at(other) == binding)
							controls.at(other).reset();
					controls.at(slot) = binding;
					learned = true;
					continue;
				}
				for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
					if (const std::optional<QuickControlRemoteBinding>& binding = remote.controls.at(slot);
						binding.has_value() && binding->channel == channel && binding->controller == controller)
					{
						applied = (global ? applyGlobalRemoteControlValue(
												project, context, model, remote, slot, hardware, changed)
										  : applyRemoteControlValue(
												project, context, model, remote, slot, hardware, changed)) ||
							applied;
					}
			}
			if (!applied)
				context.markUnchanged(); // such as a controller that no slot has, which mustn't keep a movement going
			if (learned)
			{
				storeRemote(remote, remote.input, remote.output, remote.pickup, controls);
				remote.states = {};
				context.emit(
					global ? "quickControl.globalRemoteChanged" : "quickControl.remoteChanged", remoteToJson(remote));
			}
		}
	}

	std::optional<double> ProjectModel::playedValue(ObjectId channel, const Json& target) const
	{
		for (const Json& played : m_announcedValues)
			if (played.value("channel", played.value("bus", ObjectId{0})) == channel)
				for (const Json& each : played.at("values"))
					if (each.at("target") == target)
						return each.at("value").get<double>();
		return std::nullopt;
	}

	std::optional<double> ProjectModel::midiFaderPosition(const Channel& channel, const Json& named) const
	{
		const std::optional<MidiFader> midi = midiFader(m_project, channel, named);
		if (!midi)
			return std::nullopt;
		int shown = midi->of(channel);
		// What their lanes play is in shown, as channel.set names it.
		for (const Json& played : m_announcedValues)
			if (played.value("channel", ObjectId{0}) == channel.id)
				shown = played.at("shown").value(midi->key, shown);
		return static_cast<double>(shown) / g_midiFaderMaximum;
	}

	std::optional<double> ProjectModel::controlPosition(const Channel& channel, const Json& named) const
	{
		try
		{
			const ChannelParameter parameter = findParameter(m_project, channel, target(named));
			const processors::ParameterInfo& info = parameter.info;
			if (!(info.maximum > info.minimum))
				return std::nullopt;
			const double shown =
				playedValue(channel.id, toJson(parameter.target)).value_or(value(m_project, channel, parameter));
			return std::clamp((shown - info.minimum) / (info.maximum - info.minimum), 0.0, 1.0);
		}
		catch (const CommandError&)
		{
			return std::nullopt; // the channel hasn't that parameter
		}
	}

	std::vector<ControlledParameter> ProjectModel::controlledParameters(ObjectId id) const
	{
		Channel busSlots;
		const Channel* channel = controlledChannel(m_project, id, busSlots);
		if (channel == nullptr)
			return {};
		std::vector<ControlledParameter> controls;
		for (const ChannelParameter& parameter : channelParameters(m_project, *channel))
			if (const processors::ParameterInfo& info = parameter.info; info.maximum > info.minimum)
				controls.push_back({parameter.target, info.name, parameter.pluginText ? parameter.unit : info.unit,
					info.minimum, info.maximum, value(m_project, *channel, parameter)});
		for (const Json& played : m_announcedValues)
			if (played.value("channel", played.value("bus", ObjectId{0})) == id)
				for (const Json& each : played.at("values"))
				{
					const AutomationTarget named = target(each.at("target"));
					for (ControlledParameter& control : controls)
						if (control.target == named)
						{
							control.value = each.at("value").get<double>();
							control.played = true;
						}
				}
		return controls;
	}

	std::string ProjectModel::controlText(ObjectId id, const ControlledParameter& control) const
	{
		Channel busSlots;
		const Channel* channel = controlledChannel(m_project, id, busSlots);
		if (channel == nullptr)
			return {};
		SlotTexts texts(*this);
		for (const ChannelParameter& parameter : channelParameters(m_project, *channel))
			if (parameter.target == control.target)
				return displayText(parameter, control.value, texts);
		return {};
	}

	void ProjectModel::sendRemoteFeedback(CommandContext& context) const
	{
		for (const auto& send : m_remoteFeedback)
			send(context);
	}

	std::string ProjectModel::remoteMovement(const Json& parameters, bool joinsRunning)
	{
		const double time = parameters.value("time",
			std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count());
		// A call that only lets go of controls keeps the movement that ran before it: on the screen the release joins
		// the drag's step, so that one Undo takes back both, also when the control stood still for longer than the
		// pause before it was let go.
		if (!joinsRunning && std::abs(time - m_remoteTime) > g_remoteMovementPause)
			++m_remoteMovement;
		m_remoteTime = time;
		return "remote control " + std::to_string(m_remoteMovement);
	}

	void ProjectModel::registerQuickControlCommands(Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json slotSchema = {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxQuickControls - 1}};
		const Json targetSchema = objectSchema(
			{{"type",
				 {{"type", "string"},
					 {"enum",
						 {"volume", "pan", "panLeft", "panRight", "mute", "instrument", "plugin", "strip", "midiEffect",
							 "sendLevel", "sendOn", "sendPreFader", "directRoute"}}}},
				{"parameter", {{"type", "integer"}, {"minimum", 0}, {"maximum", UINT32_MAX}}},
				{"slot", {{"type", "integer"}, {"minimum", 0}}}, {"number", {{"type", "integer"}, {"minimum", 0}}}},
			{"type"});
		const Json slotsResult = {{"type", "object"},
			{"properties", {{"quickControls", {{"type", "array"}, {"items", {{"type", "object"}}}}}}},
			{"required", {"quickControls"}}};

		add(engine,
			{"quickControl.list", 1,
				"A track's 8 quick controls (reference manual pp. 1007-1013), for the track types that have a channel: "
				"audio, MIDI, instrument, group, effect and VCA tracks. Each slot has its index (slot, 0 to 7) and its "
				"target, the automation target of the channel parameter assigned to it, with track for another track's "
				"parameter (see quickControl.assign), or null for an empty slot; an "
				"assigned slot also has the parameter as parameter.list describes it (name, minimum, maximum, default, "
				"unit, stepped, options, value, text), with its slot and channel, the id of the channel the parameter "
				"is on, which parameter.set and automation.values name it by. Assignments are saved with the project.",
				objectSchema({{"track", idSchema}}, {"track"}), slotsResult, true},
			[this](Project& project, CommandContext& context) { return listQuickControls(*this, project, context); });
		add(engine,
			{"quickControl.assign", 1,
				"Assigns a channel parameter to one of a track's quick control slots (reference manual p. 1008): the "
				"target as parameter.list names it, which must be one of the track's channel's parameters, or null to "
				"remove the slot's assignment (No Parameter, p. 1010). With track in the target, the parameter of "
				"that track's channel instead (p. 1012), which quickControl.set then changes; quick control and "
				"track presets leave such a slot empty. One undo step. Emits track.changed. Returns the "
				"track's quick controls as quickControl.list does.",
				objectSchema({{"track", idSchema}, {"slot", slotSchema}, {"target", {{"type", {"object", "null"}}}}},
					{"track", "slot"}),
				slotsResult, false},
			[this](Project& project, CommandContext& context) { return assignQuickControl(*this, project, context); });
		add(engine,
			{"quickControl.set", 1,
				"Sets the static value of the parameter assigned to one of a track's quick control slots, from either "
				"value or text, exactly as parameter.set does for the track's channel (or the other track's, see "
				"quickControl.assign): values beyond the range stop at "
				"its ends, stepped parameters round to their steps, and on a channel in a link group a change of the "
				"fader's volume, pan or mute or of the strip's equalizer or dynamics goes on to its other channels "
				"unless linked is false, and absolute, quickLink and from work as parameter.set's (Abs and Q-Link, "
				"reference manual pp. 460-461). It touches the parameter (automation.touched) and writes automation "
				"on the parameter's track as parameter.set does, with its released and held: released true, with or "
				"without a value, lets go of the control, which punches out in touch mode. The slot must have a "
				"parameter assigned. One undo step. Returns the parameter.",
				objectSchema(
					{{"track", idSchema}, {"slot", slotSchema}, {"value", {{"type", "number"}}},
						{"text", {{"type", "string"}}}, {"linked", {{"type", "boolean"}}},
						{"absolute", {{"type", "boolean"}}}, {"quickLink", {{"type", "array"}, {"items", idSchema}}},
						{"released", {{"type", "boolean"}}}, {"held", {{"type", "boolean"}}},
						{"from", {{"type", "number"}}}},
					{"track", "slot"}),
				{{"type", "object"}, {"properties", {{"parameter", {{"type", "object"}}}}},
					{"required", {"parameter"}}},
				false},
			[this](Project& project, CommandContext& context) { return setQuickControl(project, context, *this); });
		add(engine,
			{"quickControl.clear", 1,
				"Removes all of a track's quick control assignments (Remove All QC Assignments, reference manual "
				"p. 1010). One undo step. Emits track.changed. Returns the track's quick controls as quickControl.list "
				"does.",
				objectSchema({{"track", idSchema}}, {"track"}), slotsResult, false},
			[this](Project& project, CommandContext& context) { return clearQuickControls(*this, project, context); });

		add(engine,
			{"quickControl.loadDefaults", 1,
				"Gives a track the default quick controls of the instrument it plays in place of its assignments (Get "
				"Default QCs from Plug-in, reference manual p. 1010), as a new track gets them (p. 1007): a built-in "
				"instrument's main parameters (the sampler's sound parameters, the drum machine's global ones, another "
				"instrument's first 8), a MIDI track's those of the instrument track it plays, with that track in the "
				"targets; a hosted instrument gives its global quick controls, its first device remote controls page's "
				"parameters or its first 8 automatable, non-hidden, writable parameters in reported order. A track "
				"that plays no instrument gets the defaults of its channel's first hosted (non-built-in) effect insert "
				"that has parameters (GNUbase's choice): that plug-in's first 8 automatable, non-hidden, writable "
				"parameters in the order it reported them, as plugin targets of the insert's slot, the slots past them "
				"empty. A new track's hosted instrument defaults arrive once its plugin reports its parameters. One "
				"undo step. Emits track.changed. Refused for a track that plays no instrument and has no such insert. "
				"Returns the track's quick controls as quickControl.list does.",
				objectSchema({{"track", idSchema}}, {"track"}), slotsResult, false},
			[this](Project& project, CommandContext& context)
			{
				Track& track = quickControlTrack(project, context.parameters());
				require(assignDefaultQuickControls(*this, project, track),
					"track " + idText(track.id) + " plays no instrument");
				context.emit("track.changed", {{"track", toJson(track)}});
				return quickControlSlots(*this, project, track);
			});

		add(engine,
			{"quickControl.globalList", 1,
				"A track's global (VST) quick controls (reference manual pp. 243-244, 1089-1090), the up to 8 the "
				"rack shows for each loaded instrument. They are the instrument's own default quick controls, which "
				"the instrument provides: a built-in instrument's defaults, or a hosted instrument's first device "
				"remote controls page (its 8 slots in order) or its first 8 automatable, non-hidden, writable "
				"parameters in reported order when it has none. The user doesn't assign them, and they aren't saved "
				"with the project. Only the track that plays the instrument has them: an instrument track or a rack "
				"return. Each slot has its index (slot, 0 to 7) and its target, the instrument parameter the "
				"instrument puts there, or null; a target also has the parameter as parameter.list describes it, with "
				"its slot and channel. Change a value with parameter.set, its channel and target the slot's.",
				objectSchema({{"track", idSchema}}, {"track"}), slotsResult, true},
			[this](Project& project, CommandContext& context)
			{ return listGlobalQuickControls(*this, project, context); });

		static const std::vector<QuickControlPreset> none;
		const auto presets = std::make_shared<RulePresets<QuickControlPreset>>(
			RulePresetKind<QuickControlPreset>{"quickControl.presets", &quickControlPresetsFormat(),
				"quick control preset", "quickControl.presetsChanged", &none, [](const Json& slots) { return slots; },
				presetSlotsFromJson, "quickControls"},
			engine.settingsDirectory());
		const Json nameSchema = {{"type", "string"}};
		const Json presetResult = objectSchema({{"preset", {{"type", "object"}}}}, {"preset"});
		engine.registerCommand(
			{"quickControl.presets", 1,
				"The user's quick control presets (reference manual pp. 1011, 243-244), each with its name, factory "
				"(false: they are all the user's) and quickControls: the 8 slots' targets as quickControl.list has "
				"them, or null, except that a plugin target names its insert by position on the channel (insert, 0 "
				"the top one) and its plugin (plugin, as plugin.list has it) instead of the slot, an instrument target "
				"its instrument (instrument, as channel.set takes it) and a MIDI effect target its effect (effect, as "
				"midiEffect.list has it). They are kept in the "
				"settings folder, not in the project, so they "
				"come back when GNUbase starts again: file is where (null if they are kept in memory only), readOnly "
				"whether changes are saved, and problems what was wrong with it, such as presets that this GNUbase "
				"can't read and skips; they stay in the file.",
				objectSchema(Json::object()),
				objectSchema({{"presets", {{"type", "array"}}}, {"file", {{"type", {"string", "null"}}}},
								 {"readOnly", {{"type", "boolean"}}}, {"problems", {{"type", "array"}}}},
					{"presets", "file", "readOnly", "problems"}),
				true},
			[presets](CommandContext&) { return presets->toJson(); });
		addControl(engine,
			{"quickControl.savePreset", 1,
				"Saves a track's quick control assignments as the quick control preset named name, replacing the one "
				"of that name (Presets > Save Preset, reference manual p. 1011). A plugin target is saved with its "
				"insert's position and its plugin, an instrument target with its instrument, a MIDI effect target with "
				"its effect, and one whose processor is gone as an empty slot. No change to the "
				"project and no undo step. "
				"quickControl.presetsChanged announces the presets' names.",
				objectSchema({{"track", idSchema}, {"name", nameSchema}}, {"track", "name"}), presetResult, false},
			[this, presets](CommandContext& context)
			{
				const Track& track = quickControlTrack(m_project, context.parameters());
				const QuickControlPreset preset{
					context.parameters().at("name").get<std::string>(), presetSlots(m_project, track)};
				presets->save(preset);
				presets->announce(context);
				return Json{{"preset", presets->presetJson(preset, false)}};
			});
		addEdit(engine,
			{"quickControl.loadPreset", 1,
				"Loads a quick control preset (quickControl.presets) into a track's 8 slots (Presets, reference manual "
				"p. 1011), replacing their assignments: a slot gets the preset's target if the track's channel has "
				"that parameter, a plugin target the slot at the preset's insert position if that insert holds "
				"the preset's plugin, an instrument target if the channel has the preset's instrument, a MIDI effect "
				"target if that MIDI slot holds the preset's effect, and is left empty otherwise. One undo step. Emits "
				"track.changed. Returns the "
				"track's quick controls as "
				"quickControl.list does.",
				objectSchema({{"track", idSchema}, {"name", nameSchema}}, {"track", "name"}), slotsResult, false},
			"Load quick control preset",
			[this, presets](Project& project, CommandContext& context)
			{
				const Json& slots = presets->rulesOf(context.parameters().at("name").get<std::string>());
				return loadQuickControlPreset(*this, project, context, slots);
			});
		engine.registerCommand(
			{"quickControl.renamePreset", 1,
				"Renames the quick control preset named name to newName, which no other preset may have (reference "
				"manual p. 244). quickControl.presetsChanged announces the presets' names.",
				objectSchema({{"name", nameSchema}, {"newName", nameSchema}}, {"name", "newName"}),
				objectSchema(Json::object()), false},
			[presets](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				presets->rename(parameters.at("name").get<std::string>(), parameters.at("newName").get<std::string>());
				presets->announce(context);
				return Json::object();
			});
		engine.registerCommand(
			{"quickControl.removePreset", 1,
				"Removes the quick control preset named name, and those of that name that this GNUbase can't read "
				"(see quickControl.presets). quickControl.presetsChanged announces the presets' names.",
				objectSchema({{"name", nameSchema}}, {"name"}), objectSchema(Json::object()), false},
			[presets](CommandContext& context)
			{
				presets->remove(context.parameters().at("name").get<std::string>());
				presets->announce(context);
				return Json::object();
			});

		// The track quick controls' and the global (VST) quick controls' remote control setups (reference manual
		// pp. 1088-1090).
		const Json remoteResult = objectSchema(
			{{"input", {{"type", "string"}}}, {"output", {{"type", "string"}}}, {"pickup", {{"type", "boolean"}}},
				{"controls",
					{{"type", "array"}, {"minItems", g_maxQuickControls}, {"maxItems", g_maxQuickControls},
						{"items", remoteControlBindingSchema()}}},
				{"learn", {{"type", {"integer", "null"}}}}, {"track", {{"type", {"integer", "null"}}}}},
			{"input", "output", "pickup", "controls", "learn", "track"});
		const Json remoteSetSchema = objectSchema(
			{{"input", {{"type", "string"}}}, {"output", {{"type", "string"}}}, {"pickup", {{"type", "boolean"}}},
				{"controls",
					{{"type", "array"}, {"minItems", g_maxQuickControls}, {"maxItems", g_maxQuickControls},
						{"items", remoteControlBindingSchema()}}}},
			{});
		const Json remoteEventsSchema = objectSchema(
			{{"events",
				 {{"type", "array"},
					 {"items",
						 objectSchema({{"channel", {{"type", "integer"}, {"minimum", 0}, {"maximum", 15}}},
										  {"controller", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
										  {"value", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
										  {"port", {{"type", "integer"}, {"minimum", 0}}}},
							 {"channel", "controller", "value"})}}},
				{"time", {{"type", "number"}}}},
			{"events"});
		const auto registerRemote = [this, &engine, remoteResult, remoteSetSchema, remoteEventsSchema](
										const std::shared_ptr<QuickControlRemote>& remote, bool global)
		{
			const std::string prefix = global ? "quickControl.globalRemote" : "quickControl.remote";
			const std::string setter = global ? "quickControl.setGlobalRemote" : "quickControl.setRemote";
			const std::string focus = global ? "quickControl.globalRemoteFocus" : "quickControl.remoteFocus";
			const std::string learn = global ? "quickControl.learnGlobalRemote" : "quickControl.learnRemote";
			const std::string input = global ? "quickControl.globalRemoteInput" : "quickControl.remoteInput";
			const std::string changed = global ? "quickControl.globalRemoteChanged" : "quickControl.remoteChanged";
			const std::string title = global ? "The global (VST) quick controls" : "The track quick controls";
			const std::string pages =
				global ? " (reference manual pp. 1089-1090)" : " (reference manual pp. 1088-1089)";
			const std::string focused = global
				? "the focused instrument track or rack return whose global quick controls the slots drive"
				: "the track the slots' parameters are on";
			const std::string slots =
				global ? "the focused instrument track's global slots" : "the focused track's slots";
			const auto setInput = [this, global](const std::string& key)
			{
				if (global)
					setQuickControlGlobalRemoteInputKey(key);
				else
					setQuickControlRemoteInputKey(key);
			};
			setInput(remote->input);
			engine.registerCommand(
				{prefix, 1,
					title + "' remote control setup" + pages +
						": input, the MIDI input port its control changes come from "
						"(an input key, backend/in/id, or empty for none); output, the MIDI output port that the "
						"controls get their parameters' values on, for motor faders and LED rings (an output key, "
						"backend/out/id, or empty for none); pickup, whether pick-up mode waits until "
						"the "
						"control reaches the parameter's value; controls, the control change (channel 0 to 15, "
						"controller 0 "
						"to 127) of each of the 8 quick control slots or null; learn, the slot waiting for a control "
						"change (" +
						learn + ") or null; and track, " + focused + " (" + focus +
						") or null. The setup is saved "
						"globally in the settings folder; the learn slot and focused track are session state.",
					objectSchema(Json::object()), remoteResult, true},
				[remote](CommandContext&) { return remoteToJson(*remote); });
			engine.registerCommand(
				{setter, 1,
					"Changes " + title + "' remote control setup (see " + prefix +
						") and keeps the members the call "
						"leaves out: input, the MIDI input port key backend/in/id (empty for none), output, the MIDI "
						"output port key backend/out/id (empty for none), pickup, whether "
						"pick-up "
						"mode is on, and controls, the 8 slots' control changes (channel 0 to 15, controller 0 to 127) "
						"or "
						"nulls. It is saved globally in the settings folder, not in the project; emits " +
						changed + " and returns the setup. One control change drives one quick control slot: " + slots +
						" take the control's value over the parameter's range, in one undo step per movement (see " +
						input + ").",
					remoteSetSchema, remoteResult, false},
				[remote, changed, setInput](CommandContext& context)
				{
					const Json& parameters = context.parameters();
					std::string port = remote->input;
					std::string output = parameters.value("output", remote->output);
					bool pickup = remote->pickup;
					auto controls = remote->controls;
					if (parameters.contains("input"))
						port = parameters.at("input").get<std::string>();
					if (parameters.contains("pickup"))
						pickup = parameters.at("pickup").get<bool>();
					if (parameters.contains("controls"))
						for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
						{
							const Json& item = parameters.at("controls").at(slot);
							controls.at(slot) = item.is_null()
								? std::nullopt
								: std::optional<QuickControlRemoteBinding>(QuickControlRemoteBinding{
									  item.at("channel").get<int>(), item.at("controller").get<int>()});
						}
					storeRemote(*remote, std::move(port), std::move(output), pickup, controls);
					remote->states = {};
					setInput(remote->input);
					const Json state = remoteToJson(*remote);
					context.emit(changed, state);
					return state;
				});
			engine.registerCommand(
				{focus, 1,
					"Sets the track whose " + std::string(global ? "global (VST) quick control" : "quick control") +
						" slots the remote control drives (" +
						(global ? "the focused instrument track or rack return, which must play an instrument"
								: "the track selected in the project window") +
						"), or none with track null or left out. Session state, not saved and no undo step. Emits " +
						changed + " and returns the setup as " + prefix + " does.",
					objectSchema({{"track", {{"type", {"integer", "null"}}}}}, {}), remoteResult, false},
				[this, remote, global, changed](CommandContext& context)
				{
					const Json& parameters = context.parameters();
					const Json& track = parameters.contains("track") ? parameters.at("track") : Json(nullptr);
					ObjectId id = 0;
					if (!track.is_null())
					{
						const int64_t given = track.get<int64_t>();
						require(given > 0, "track must be a track id or null");
						id = static_cast<ObjectId>(given);
						require(m_project.trackById.count(id) != 0, "no track " + idText(id));
						if (global)
						{
							const Track& target = m_project.trackById.at(id);
							const auto channel = m_project.channels.find(target.channel);
							require(channel != m_project.channels.end() && !channel->second.instrument.empty(),
								"track " + idText(id) + " plays no instrument");
						}
					}
					if (remote->track != id)
					{
						remote->track = id;
						remote->states = {};
					}
					const Json state = remoteToJson(*remote);
					context.emit(changed, state);
					return state;
				});
			engine.registerCommand(
				{learn, 1,
					"Makes slot (0 to 7) the slot that the next control change on the remote control's MIDI input "
					"assigns, or stops learning with slot null or left out. A control already assigned to another slot "
					"moves to this one. Emits " +
						changed + " and returns the setup as " + prefix + " does.",
					objectSchema(
						{{"slot",
							{{"type", {"integer", "null"}}, {"minimum", 0}, {"maximum", g_maxQuickControls - 1}}}},
						{}),
					remoteResult, false},
				[remote, changed](CommandContext& context)
				{
					const Json& parameters = context.parameters();
					const int slot = parameters.contains("slot") && !parameters.at("slot").is_null()
						? parameters.at("slot").get<int>()
						: -1;
					if (remote->learn != slot)
						remote->learn = slot;
					const Json state = remoteToJson(*remote);
					context.emit(changed, state);
					return state;
				});
			addEdit(
				engine,
				{input, 1,
					"The control changes that came in on the remote control's MIDI input, as the audio engine reports "
					"them (#195): each event has its MIDI channel (0 to 15), controller (0 to 127) and value (0 to "
					"127), "
					"and optionally the port it came from as the audio engine tags it; events tagged with a port other "
					"than the remote control's current input are ignored. While a slot is learning (" +
						learn +
						"), the first event assigns it there and removes that control from any other slot; "
						"otherwise " +
						slots +
						" bound to it change their parameters over their ranges, with pick-up mode "
						"waiting until the control reaches the parameter's value when it is on. " +
						g_remoteMovementText,
					remoteEventsSchema, objectSchema(Json::object()), false},
				"Remote control",
				[this, remote, global](Project& project, CommandContext& context)
				{
					applyRemoteInput(*this, project, context, *remote, global);
					return Json::object();
				},
				[this](const Json& parameters) { return remoteMovement(parameters); });
			addRemoteFeedback([this, remote, global](CommandContext& context)
				{ sendQuickControlFeedback(*this, m_project, context, *remote, global); });
		};
		registerRemote(std::make_shared<QuickControlRemote>(engine.settingsDirectory(), "quickControl.remote"), false);
		registerRemote(
			std::make_shared<QuickControlRemote>(engine.settingsDirectory(), "quickControl.globalRemote"), true);
	}
}
