// SPDX-License-Identifier: GPL-3.0-or-later
// The modulators of the tracks (#187, reference manual pp. 1049-1077): their types and parameters, the commands that
// change them, each one undo step that changes nothing if it fails (ProjectModel::addEdit), and their JSON. The audio
// thread plays them (engine/audio/modulation.h).
#include "engine/document/modulators.h"

#include "engine/audio/modulation.h"

#include "engine/document/automationgain.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/media/backup.h"
#include "platform/files.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <exception>
#include <filesystem>
#include <iterator>
#include <map>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		using Parameters = std::vector<processors::ParameterInfo>;
		using P = ModulatorParameter;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// The key commands and files name a parameter by: "retriggerMode" for Retrigger Mode.
		std::string parameterKey(const processors::ParameterInfo& parameter)
		{
			std::string key;
			bool upper = false;
			for (const char letter : parameter.name)
			{
				const auto code = static_cast<unsigned char>(letter);
				if (std::isalnum(code) != 0)
					key += upper ? static_cast<char>(std::toupper(code)) : letter;
				upper = std::isalnum(code) == 0;
			}
			if (!key.empty())
				key.front() = static_cast<char>(std::tolower(static_cast<unsigned char>(key.front())));
			return key;
		}

		processors::ParameterInfo amount(uint32_t id, const std::string& name, double value = 0.0, double minimum = 0.0)
		{
			return {id, name, minimum, 1.0, value, "", false, 0, {}};
		}

		processors::ParameterInfo button(uint32_t id, const std::string& name, bool on = false)
		{
			return {id, name, 0.0, 1.0, on ? 1.0 : 0.0, "", true, 0, {"Off", "On"}};
		}

		processors::ParameterInfo choice(
			uint32_t id, const std::string& name, std::vector<std::string> options, double value = 0.0)
		{
			const auto last = static_cast<double>(options.size() - 1);
			return {id, name, 0.0, last, value, "", true, 0, std::move(options)};
		}

		processors::ParameterInfo note(uint32_t id, const std::string& name)
		{
			std::vector<std::string> options;
			for (const char* length : {"4/1", "2/1", "1/1", "1/2", "1/4", "1/8", "1/16", "1/32"})
				for (const char* variant : {"", " T", " D"})
					options.push_back(std::string(length) + variant);
			return choice(id, name, std::move(options), 12.0); // 1/4
		}

		Parameters retriggered(bool midi, Parameters more)
		{
			Parameters list = {button(P::Hold, "Hold"),
				choice(P::Retriggering, "Retrigger Mode",
					midi ? std::vector<std::string>{"Free", "Sync to Project Start", "MIDI"}
						 : std::vector<std::string>{"Free", "Sync to Project Start"}),
				button(P::Retrigger, "Retrigger")};
			list.insert(list.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
			return list;
		}

		// Its speed by frequency or note.
		Parameters timed(bool midi, Parameters more)
		{
			Parameters list = {choice(P::SyncMode, "Sync Mode", {"Freq", "Note"}),
				{P::Frequency, "Frequency", 0.01, 50.0, 1.0, "Hz", false, 0, {}}, note(P::Note, "Note")};
			list.insert(list.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
			return retriggered(midi, std::move(list));
		}

		std::vector<processors::BuiltinInfo> makeTypes()
		{
			const auto phase = amount(P::Phase, "Phase");
			const auto randomPhase = button(P::RandomPhase, "Random Phase");
			const std::vector<std::string> curves = {"Sine", "Triangle", "Saw", "Ramp", "Square", "Pulse"};
			Parameters steps = {phase, {P::StepCount, "Number of Steps", 1.0, 32.0, 16.0, "", true, 0, {}},
				choice(P::StepSlopes, "Slope", {"None", "Rising Edges", "Falling Edges", "All Edges"}),
				amount(P::StepSlopeAmount, "Slope Amount", 0.5)};
			for (uint32_t step = 0; step < 32; ++step)
				steps.push_back(amount(P::StepLevels + step, "Step " + std::to_string(step + 1)));
			return {
				{"lfo", "LFO", "A low frequency oscillator.", false,
					timed(true,
						{phase, randomPhase,
							choice(P::LfoWave, "Waveform",
								{"Sine", "Triangle", "Saw", "Pulse", "Ramp", "Log", "S & H 1", "S & H 2"}),
							amount(P::LfoShape, "Shape")})},
				{"step", "Step Modulator", "A sequence of up to 32 levels, a step per cycle of its speed.", false,
					timed(true, std::move(steps))},
				{"random", "Random", "Random values: steps, a smooth line between them, or a drift.", false,
					{choice(P::RandomModels, "Model", {"Steps", "Smooth", "Drift"}),
						{P::Frequency, "Speed", 0.01, 50.0, 1.0, "Hz", false, 0, {}}}},
				{"shaper", "Shaper", "A free-form envelope (nodes), looped or played once per retrigger.", false,
					timed(true, {phase, randomPhase, button(P::ShaperLoop, "Loop", true)})},
				{"attackDecay", "Attack Decay", "An envelope that rises and falls once per note length.", false,
					retriggered(false,
						{note(P::Note, "Note"), amount(P::AttackDecayCurve, "Curve", 0.0, -1.0),
							amount(P::AttackDecaySkew, "Skew", 0.5)})},
				{"morphLfo", "Morph LFO", "Blends two LFOs.", false,
					retriggered(false,
						{amount(P::MorphAmount, "Morph"), choice(P::MorphCurve1, "Curve 1", curves), phase,
							note(P::Note, "Note"), choice(P::MorphCurve2, "Curve 2", curves, 1.0),
							amount(P::MorphPhase2, "Phase 2"), note(P::MorphNote2, "Note 2"),
							button(P::MorphSyncNote, "Sync Note")})},
				{"wavefoldLfo", "Wavefold LFO", "A sine wave that folds back where it gets too high.", false,
					retriggered(false,
						{note(P::Note, "Note"), amount(P::FoldAmount, "Fold"), amount(P::FoldShape, "Shape"), phase})},
				{"macro", "Macro Knob", "A knob that moves all parameters it is connected to.", false,
					{amount(P::MacroValue, "Value")}},
				{"crossfader", "Crossfader", "Blends two inputs, which other modulators move.", false,
					{amount(P::CrossfaderFade, "Fade", 0.5), amount(P::CrossfaderInput1, "Input 1"),
						amount(P::CrossfaderInput2, "Input 2")}},
				{"sampleHold", "Sample & Hold", "Takes its input once per cycle and holds it.", false,
					timed(false, {amount(P::SampleHoldInput, "Input")})},
				{"envelopeFollower", "Envelope Follower",
					"A control signal from the envelope of the audio input: the track's own audio, or a side-chain "
					"source's (reference manual pp. 1051-1052, 1075-1076).",
					false,
					{{P::EnvelopeAttack, "Attack", 0.01, 2000.0, 10.0, "ms", false, 0, {}},
						{P::EnvelopeRelease, "Release", 0.01, 10000.0, 300.0, "ms", false, 0, {}},
						{P::EnvelopeThreshold, "Threshold", -120.0, 0.0, -120.0, "dB", false, 0, {}},
						{P::EnvelopeGain, "Gain", 0.0, 2.0, 1.0, "", false, 0, {}}}},
			};
		}

		// Whether a modulator type has a side-chain input (reference manual pp. 1075-1076): the Envelope Follower and
		// Sample & Hold take one.
		bool hasSideChainInput(const std::string& type)
		{
			return type == "envelopeFollower" || type == "sampleHold";
		}

		const processors::BuiltinInfo& infoOf(const Modulator& modulator)
		{
			return modulatorTypes().at(static_cast<size_t>(modulatorType(modulator.type).value_or(ModulatorType::Lfo)));
		}

		const processors::ParameterInfo* findParameter(const processors::BuiltinInfo& info, const std::string& key)
		{
			const auto found = std::find_if(info.parameters.begin(), info.parameters.end(),
				[&key](const processors::ParameterInfo& each) { return parameterKey(each) == key; });
			return found == info.parameters.end() ? nullptr : &*found;
		}

		std::string keyOf(const processors::BuiltinInfo& info, uint32_t parameter)
		{
			const processors::ParameterInfo* found = processors::findParameter(info, parameter);
			return found == nullptr ? std::string() : parameterKey(*found);
		}

		// The modulator's side-chain sources (reference manual pp. 1075-1076), as plugin.set takes them for a slot,
		// without input: a modulator has one side-chain input, at the port of its place among the track's modulators.
		// While loading, a source that doesn't fit is left out and a level above the project's maximum comes down to
		// it, instead of throwing and taking the whole modulator with it.
		std::vector<SideChainSource> sideChainOf(
			const Project& project, const Modulator& modulator, const Json& json, bool loading = false)
		{
			std::vector<SideChainSource> sources;
			if (json.is_null())
				return sources;
			require(json.is_array(), "sideChain must be an array or null");
			require(
				hasSideChainInput(modulator.type), "only an Envelope Follower or Sample & Hold has a side-chain input");
			require(loading || json.size() <= g_maxSideChainSources,
				"at most " + std::to_string(g_maxSideChainSources) + " side-chain sources");
			const ObjectId own = project.trackById.at(modulator.track).channel;
			for (const Json& item : json)
			{
				if (loading && sources.size() >= g_maxSideChainSources)
					break; // while loading, the ones past the limit go, not the whole modulator
				SideChainSource source;
				source.channel = item.at("channel").get<ObjectId>();
				source.level = item.value("level", 0.0);
				source.preFader = item.value("preFader", false);
				const auto channel = project.channels.find(source.channel);
				if (loading)
				{
					if (channel == project.channels.end() || channel->second.format == ChannelFormat::None ||
						routingLoops(project, source.channel, own))
						continue; // only this source goes
					source.level = std::clamp(source.level, g_minChannelVolume, project.maxVolume);
					sources.push_back(source);
					continue;
				}
				require(channel != project.channels.end(),
					"no channel " + std::to_string(source.channel) + " for a side-chain source");
				require(channel->second.format != ChannelFormat::None, "a MIDI channel cannot be a side-chain source");
				require(source.level >= g_minChannelVolume && source.level <= project.maxVolume,
					"a side-chain level must be from " + std::to_string(g_minChannelVolume) + " to " +
						std::to_string(project.maxVolume) + " dB");
				require(!routingLoops(project, source.channel, own),
					"a side-chain from channel " + std::to_string(source.channel) + " would make a loop");
				sources.push_back(source);
			}
			return sources;
		}

		// Every side-chain source of a modulator that is on must not lead back to its track's channel: switching the
		// bypass off checks them again, as setting them does (sideChainOf).
		void checkSideChainLoops(const Project& project, const Modulator& modulator)
		{
			const ObjectId own = project.trackById.at(modulator.track).channel;
			for (const SideChainSource& source : modulator.sideChain)
				require(!routingLoops(project, source.channel, own),
					"a side-chain from channel " + std::to_string(source.channel) + " would make a loop");
		}

		Json sideChainJson(const Modulator& modulator)
		{
			Json sources = Json::array();
			for (const SideChainSource& source : modulator.sideChain)
				sources.push_back(
					{{"channel", source.channel}, {"level", source.level}, {"preFader", source.preFader}});
			return sources;
		}

		Json toJson(const Project& project, const ModulatorConnection& connection)
		{
			Json target = connection.modulator == 0 ? toJson(connection.target) : Json{{"type", "modulator"}};
			if (connection.modulator != 0)
			{
				target["modulator"] = connection.modulator;
				for (const Modulator& each : project.modulators)
					if (each.id == connection.modulator)
						target["parameter"] = keyOf(infoOf(each), connection.target.parameter);
			}
			return {{"id", connection.id}, {"target", std::move(target)}, {"depth", connection.depth},
				{"bipolar", connection.bipolar}, {"bypass", connection.bypass}};
		}

		Json parametersJson(const Modulator& modulator, const std::map<uint32_t, double>& values)
		{
			Json parameters = Json::object();
			for (const processors::ParameterInfo& each : infoOf(modulator).parameters)
			{
				const auto set = values.find(each.id);
				parameters[parameterKey(each)] = set == values.end() ? each.defaultValue : set->second;
			}
			return parameters;
		}

		Json nodesJson(const std::vector<ModulatorNode>& list)
		{
			Json nodes = Json::array();
			for (const ModulatorNode& node : list)
				nodes.push_back({{"position", node.position}, {"value", node.value}, {"curve", node.curve}});
			return nodes;
		}

		Json toJson(const Project& project, const Modulator& modulator)
		{
			Json connections = Json::array();
			for (const ModulatorConnection& each : modulator.connections)
				connections.push_back(toJson(project, each));
			Json json = {{"id", modulator.id}, {"track", modulator.track}, {"type", modulator.type},
				{"name", modulator.name}, {"bypass", modulator.bypass},
				{"parameters", parametersJson(modulator, modulator.parameters)}, {"trigger", modulator.trigger},
				{"sideChain", sideChainJson(modulator)}, {"connections", std::move(connections)},
				{"settingsB", modulator.settingsB}};
			if (modulator.type == "shaper")
				json["nodes"] = nodesJson(modulator.nodes);
			if (modulator.otherParameters)
			{
				json["otherParameters"] = parametersJson(modulator, *modulator.otherParameters);
				if (modulator.type == "shaper")
					json["otherNodes"] = nodesJson(modulator.otherNodes);
			}
			return json;
		}

		// What a connection can move its destination to (#187, reference manual p. 1067): the lowest and the highest
		// value that its depth and polarity reach from the destination's own value, kept in its range, and that value
		// itself, as parameter.get returns it, which they were calculated from. A destination that plays as a linear
		// gain (automationgain.h: the fader's volume, a send's level and the strip's pre gain) has the depth move the
		// gain, and both ends come back in decibels, as the engine plays it; none for a parameter that went, as a
		// plugin's does.
		struct ConnectionRange
		{
			double value = 0.0; // the destination's own value: what the range was calculated from
			double lowest = 0.0;
			double highest = 0.0;
		};

		std::optional<ConnectionRange> movedRange(
			const Project& project, const Modulator& modulator, const ModulatorConnection& connection)
		{
			ConnectionParameter parameter;
			bool gain = false;
			if (connection.modulator != 0)
			{
				// Another modulator's parameter, in that modulator's own range.
				const auto other = std::find_if(project.modulators.begin(), project.modulators.end(),
					[&connection](const Modulator& each) { return each.id == connection.modulator; });
				if (other == project.modulators.end())
					return std::nullopt;
				const processors::ParameterInfo* found = nullptr;
				for (const processors::ParameterInfo& each : infoOf(*other).parameters)
					if (each.id == connection.target.parameter)
						found = &each;
				if (found == nullptr)
					return std::nullopt;
				const auto set = other->parameters.find(found->id);
				parameter = {
					set == other->parameters.end() ? found->defaultValue : set->second, found->minimum, found->maximum};
			}
			else
			{
				const Track& track = project.trackById.at(modulator.track);
				if (!connectionParameter(project, project.channels.at(track.channel), connection.target, parameter))
					return std::nullopt;
				gain = playsAsGain(connection.target);
			}
			const double own = parameter.value; // the destination's own value, which the range follows
			double played = own;
			double minimum = parameter.minimum;
			double maximum = parameter.maximum;
			if (gain)
			{
				played = playedValue(connection.target, own);
				const std::pair<double, double> range = playedRange(connection.target, minimum, maximum);
				minimum = range.first;
				maximum = range.second;
			}
			const double added = connection.depth * (maximum - minimum);
			// A unipolar connection only adds, a bipolar one moves the value either way.
			const double lowest =
				std::clamp(played + (connection.bipolar ? -std::abs(added) : std::min(0.0, added)), minimum, maximum);
			const double highest =
				std::clamp(played + (connection.bipolar ? std::abs(added) : std::max(0.0, added)), minimum, maximum);
			if (!gain)
				return ConnectionRange{own, lowest, highest};
			return ConnectionRange{
				own, storedValue(connection.target, lowest), storedValue(connection.target, highest)};
		}

		// A connection with the range it can move its destination over: what modulator.list and the commands that
		// connect and change one describe of it.
		Json describedConnection(
			const Project& project, const Modulator& modulator, const ModulatorConnection& connection)
		{
			Json json = toJson(project, connection);
			if (const std::optional<ConnectionRange> range = movedRange(project, modulator, connection))
			{
				json["value"] = range->value;
				json["lowest"] = range->lowest;
				json["highest"] = range->highest;
			}
			return json;
		}

		// toJson with what the modulator plays over one cycle of its speed, which the waveform displays draw (pp.
		// 1053-1054). Only the commands that describe a modulator have it, not the project file and the events.
		Json describedJson(const Project& project, const Modulator& modulator)
		{
			Json json = toJson(project, modulator);
			Json connections = Json::array();
			for (const ModulatorConnection& each : modulator.connections)
				connections.push_back(describedConnection(project, modulator, each));
			json["connections"] = std::move(connections);
			const std::vector<double> waveform = modulatorWaveform(modulator);
			if (!waveform.empty())
				json["waveform"] = waveform;
			return json;
		}

		void setParameters(Modulator& modulator, const Json& values)
		{
			const processors::BuiltinInfo& info = infoOf(modulator);
			for (const auto& [key, value] : values.items())
			{
				const processors::ParameterInfo* parameter = findParameter(info, key);
				require(parameter != nullptr, info.name + " has no parameter " + key + " (see modulator.types)");
				require(value.is_number(), key + " must be a number");
				const auto number = value.get<double>();
				require(number >= parameter->minimum && number <= parameter->maximum,
					key + " must be " + Json(parameter->minimum).dump() + " to " + Json(parameter->maximum).dump());
				modulator.parameters[parameter->id] = parameter->stepped ? std::round(number) : number;
			}
		}

		void setNodes(Modulator& modulator, const Json& list)
		{
			require(modulator.type == "shaper", "only a shaper has nodes");
			require(list.size() >= 2 && list.size() <= g_maxModulatorNodes, "a shaper has 2 to 32 nodes");
			std::vector<ModulatorNode> nodes;
			for (const Json& each : list)
				nodes.push_back({std::clamp(each.at("position").get<double>(), 0.0, 1.0),
					std::clamp(each.at("value").get<double>(), 0.0, 1.0),
					std::clamp(each.value("curve", 0.0), -1.0, 1.0)});
			for (size_t i = 1; i < nodes.size(); ++i)
				require(nodes[i - 1].position < nodes[i].position, "each node must be later than the one before");
			require(nodes.front().position == 0.0 && nodes.back().position == 1.0,
				"the first node is at 0 and the last one at 1");
			// The start and end levels are linked, for a seamless cycle (reference manual p. 1055).
			nodes.back().value = nodes.front().value;
			modulator.nodes = std::move(nodes);
		}

		const Track& audioTrack(const Project& project, ObjectId id)
		{
			const auto track = project.trackById.find(id);
			require(track != project.trackById.end(), "no track " + std::to_string(id));
			const auto channel = project.channels.find(track->second.channel);
			require(channel != project.channels.end() && channel->second.format != ChannelFormat::None,
				"only tracks with an audio channel have modulators (reference manual p. 1069)");
			return track->second;
		}

		Modulator& modulatorOf(Project& project, ObjectId id)
		{
			const auto found = std::find_if(project.modulators.begin(), project.modulators.end(),
				[id](const Modulator& each) { return each.id == id; });
			require(found != project.modulators.end(), "no modulator " + std::to_string(id));
			return *found;
		}

		std::pair<Modulator*, ModulatorConnection*> connectionOf(Project& project, ObjectId id)
		{
			for (Modulator& modulator : project.modulators)
				for (ModulatorConnection& connection : modulator.connections)
					if (connection.id == id)
						return {&modulator, &connection};
			throw CommandError("no modulation connection " + std::to_string(id));
		}

		void setTrigger(const Project& project, Modulator& modulator, ObjectId trigger)
		{
			const auto track = project.trackById.find(trigger);
			require(trigger == 0 ||
					(track != project.trackById.end() &&
						(track->second.type == TrackType::Midi || track->second.type == TrackType::Instrument)),
				"trigger must be a MIDI or instrument track, or 0 for the modulator's own track");
			modulator.trigger = trigger;
		}

		void setTarget(
			const Project& project, const Modulator& modulator, ModulatorConnection& connection, const Json& json)
		{
			require(json.contains("type") && json.at("type").is_string(), "target.type is required");
			if (json.at("type") == "modulator")
			{
				const auto id = json.value("modulator", ObjectId{0});
				const auto other = std::find_if(project.modulators.begin(), project.modulators.end(),
					[id](const Modulator& each) { return each.id == id; });
				require(other != project.modulators.end() && other->track == modulator.track,
					"target.modulator must be a modulator of the same track");
				require(id != modulator.id, "a modulator can't modulate itself");
				const processors::ParameterInfo* parameter =
					findParameter(infoOf(*other), json.value("parameter", std::string()));
				require(parameter != nullptr, "target.parameter must be one of the modulator's (see modulator.types)");
				connection.modulator = id;
				connection.target = {};
				connection.target.parameter = parameter->id;
				return;
			}
			const Channel& channel = project.channels.at(project.trackById.at(modulator.track).channel);
			const AutomationTarget target = channelTarget(project, channel, json);
			require(target.type != AutomationTargetType::Strip || modulates(target),
				"the strip's switches, slopes and band types aren't modulated");
			require(modulates(target),
				"target.type must be volume, pan, panLeft, panRight, sendLevel, strip, instrument, plugin or "
				"modulator");
			connection.modulator = 0;
			connection.target = target;
		}

		void change(ModulatorConnection& connection, const Json& parameters)
		{
			connection.depth = parameters.value("depth", connection.depth);
			connection.bipolar = parameters.value("bipolar", connection.bipolar);
			connection.bypass = parameters.value("bypass", connection.bypass);
		}

		// A new connection of the modulator, from modulator.connect's parameters.
		ModulatorConnection& connect(Project& project, ObjectId id, const Json& parameters)
		{
			Modulator& modulator = modulatorOf(project, id);
			size_t count = 0;
			for (const Modulator& each : project.modulators)
				count += each.track == modulator.track ? each.connections.size() : 0;
			require(count < g_maxModulatorConnections, "a track's modulators have at most 32 connections");
			ModulatorConnection connection;
			setTarget(project, modulator, connection, parameters.at("target"));
			change(connection, parameters);
			connection.id = project.newId();
			return modulator.connections.emplace_back(connection);
		}

		// Moves a modulator to index among its track's (the list's order between tracks means nothing).
		void place(Project& project, ObjectId id, int64_t index)
		{
			const auto found = std::find_if(project.modulators.begin(), project.modulators.end(),
				[id](const Modulator& each) { return each.id == id; });
			Modulator moved = std::move(*found);
			project.modulators.erase(found);
			auto at = project.modulators.begin();
			for (; at != project.modulators.end(); ++at)
				if (at->track == moved.track && index-- <= 0)
					break;
			project.modulators.insert(at, std::move(moved));
		}

		void disconnectModulator(Project& project, ObjectId id)
		{
			for (Modulator& modulator : project.modulators)
				modulator.connections.erase(std::remove_if(modulator.connections.begin(), modulator.connections.end(),
												[id](const ModulatorConnection& each) { return each.modulator == id; }),
					modulator.connections.end());
		}

		Json announce(const Project& project, CommandContext& context, Json result = Json::object())
		{
			context.emit("modulators.changed", {{"modulators", modulatorsJson(project)}});
			return result;
		}

		Json resultOf(const Project& project, CommandContext& context, const Modulator& modulator)
		{
			return announce(project, context, {{"modulator", describedJson(project, modulator)}});
		}
		// Modulator presets (reference manual pp. 1066, 1074-1075): files named name.modpreset in "Modulator
		// Presets/<type>" in the settings folder, each with the modulator type and its settings (parameters by their
		// keys, a shaper's nodes), not its connections. The default preset of a type is the user setting
		// modulators.defaultPresets, which modulator.add applies (Save as Default Preset, p. 1075).
		constexpr const char* g_presetsFolder = "Modulator Presets";
		constexpr const char* g_presetExtension = ".modpreset";
		constexpr const char* g_defaultPresetsKey = "modulators.defaultPresets";

		std::filesystem::path presetFolder(const Engine& engine, const std::string& type)
		{
			return engine.settingsDirectory() / g_presetsFolder / std::filesystem::u8path(safeFileName(type));
		}

		std::filesystem::path presetFile(const Engine& engine, const std::string& type, const std::string& name)
		{
			const std::string problem = fileNameProblem(name);
			require(problem.empty(), problem);
			require(!engine.settingsDirectory().empty(), "there is no settings folder to keep modulator presets in");
			return presetFolder(engine, type) / std::filesystem::u8path(name + g_presetExtension);
		}

		// A preset file's contents: the type and the settings, without what is only the modulator's.
		Json presetContents(const Project& project, const Modulator& modulator)
		{
			Json json = toJson(project, modulator);
			for (const char* own : {"id", "track", "name", "bypass", "trigger", "sideChain", "connections", "settingsB",
					 "otherParameters", "otherNodes"})
				json.erase(own);
			return json;
		}

		// Applies a preset's settings to a modulator of the same type.
		void applyPreset(Modulator& modulator, const Json& preset)
		{
			require(preset.is_object() && preset.value("type", std::string()) == modulator.type,
				"the preset is of another modulator type");
			setParameters(modulator, preset.value("parameters", Json::object()));
			if (preset.contains("nodes"))
				setNodes(modulator, preset.at("nodes"));
		}

		// The default preset of a type, from the user setting modulators.defaultPresets: its file's contents, or none.
		std::optional<Json> defaultPreset(const Engine& engine, const std::string& type)
		{
			if (engine.settingsDirectory().empty())
				return std::nullopt;
			const Json& defaults = engine.setting(g_defaultPresetsKey);
			if (!defaults.is_object())
				return std::nullopt;
			const auto found = defaults.find(type);
			if (found == defaults.end() || !found.value().is_string())
				return std::nullopt;
			const std::string name = found.value().get<std::string>();
			if (name.empty() || !fileNameProblem(name).empty())
				return std::nullopt;
			const auto text =
				files::readFile(presetFolder(engine, type) / std::filesystem::u8path(name + g_presetExtension));
			if (!text)
				return std::nullopt;
			Json preset = Json::parse(*text, nullptr, false);
			if (!preset.is_object() || preset.value("type", std::string()) != type)
				return std::nullopt;
			return preset;
		}

		// The user presets of a type, as files in its folder: each with name, file and whether it is the default.
		Json presetsOf(const Engine& engine, const std::string& type)
		{
			Json presets = Json::array();
			const Json& defaults = engine.setting(g_defaultPresetsKey);
			const std::string defaultName = defaults.is_object() ? defaults.value(type, std::string()) : std::string();
			std::error_code error;
			if (engine.settingsDirectory().empty() || !std::filesystem::is_directory(presetFolder(engine, type), error))
				return presets;
			for (const auto& entry : std::filesystem::directory_iterator(presetFolder(engine, type), error))
			{
				if (!entry.is_regular_file(error) || entry.path().extension() != g_presetExtension)
					continue;
				const std::string name = entry.path().stem().u8string();
				if (!fileNameProblem(name).empty())
					continue;
				presets.push_back(
					{{"name", name}, {"file", entry.path().u8string()}, {"default", name == defaultName}});
			}
			std::sort(presets.begin(), presets.end(), [](const Json& a, const Json& b)
				{ return a.at("name").get<std::string>() < b.at("name").get<std::string>(); });
			return presets;
		}

	}

	const std::vector<processors::BuiltinInfo>& modulatorTypes()
	{
		static const std::vector<processors::BuiltinInfo> types = makeTypes();
		return types;
	}

	std::optional<ModulatorType> modulatorType(const std::string& id)
	{
		const std::vector<processors::BuiltinInfo>& types = modulatorTypes();
		const auto found = std::find_if(
			types.begin(), types.end(), [&id](const processors::BuiltinInfo& info) { return info.id == id; });
		if (found == types.end())
			return std::nullopt;
		return static_cast<ModulatorType>(found - types.begin());
	}

	bool modulates(const AutomationTarget& target)
	{
		switch (target.type)
		{
		case AutomationTargetType::Strip:
		{
			const processors::ParameterInfo* parameter = findStripParameter(target.parameter);
			return parameter != nullptr && !parameter->stepped;
		}
		case AutomationTargetType::Volume:
		case AutomationTargetType::Pan:
		case AutomationTargetType::PanLeft:
		case AutomationTargetType::PanRight:
		case AutomationTargetType::SendLevel:
		case AutomationTargetType::Instrument:
		case AutomationTargetType::Plugin:
			return true;
		default:
			return false;
		}
	}

	bool retriggeredByNotes(const Modulator& modulator)
	{
		const auto mode = modulator.parameters.find(ModulatorParameter::Retriggering);
		return !modulator.bypass && mode != modulator.parameters.end() &&
			mode->second == static_cast<double>(RetriggerMode::Midi);
	}

	Json modulatorsJson(const Project& project)
	{
		Json json = Json::array();
		for (const Modulator& modulator : project.modulators)
			json.push_back(toJson(project, modulator));
		return json;
	}

	void modulatorsFromJson(Project& project, const Json& json)
	{
		project.modulators.clear();
		std::map<ObjectId, size_t> counts;
		for (const Json& item : json)
			try
			{
				Modulator modulator;
				modulator.id = item.at("id").get<ObjectId>();
				modulator.track = audioTrack(project, item.at("track").get<ObjectId>()).id;
				modulator.type = item.at("type").get<std::string>();
				if (!modulatorType(modulator.type) || counts[modulator.track]++ >= g_maxModulators)
					continue;
				modulator.name = item.value("name", std::string());
				modulator.bypass = item.value("bypass", false);
				setParameters(modulator, item.value("parameters", Json::object()));
				if (item.contains("nodes"))
					setNodes(modulator, item.at("nodes"));
				if (item.contains("otherParameters"))
				{
					try
					{
						Modulator bank = modulator;
						bank.parameters.clear();
						setParameters(bank, item.at("otherParameters"));
						if (modulator.type == "shaper" && item.contains("otherNodes"))
							setNodes(bank, item.at("otherNodes"));
						modulator.otherParameters = std::move(bank.parameters);
						modulator.otherNodes = std::move(bank.nodes);
						modulator.settingsB = item.value("settingsB", false);
					}
					catch (const std::exception&)
					{
						// A bank that doesn't fit is left out; the modulator and its active settings stay.
						modulator.otherParameters.reset();
						modulator.otherNodes.clear();
						modulator.settingsB = false;
					}
				}
				setTrigger(project, modulator, item.value("trigger", ObjectId{0}));
				if (item.contains("sideChain") && hasSideChainInput(modulator.type))
					modulator.sideChain = sideChainOf(project, modulator, item.at("sideChain"), true);
				project.modulators.push_back(std::move(modulator));
			}
			catch (const std::exception&)
			{
				continue; // from a newer version, or changed by hand
			}
		// The connections once every modulator is there, whose parameters they may move.
		for (const Json& item : json)
			for (const Json& each : item.value("connections", Json::array()))
				try
				{
					Modulator& modulator = modulatorOf(project, item.at("id").get<ObjectId>());
					ModulatorConnection connection;
					connection.id = each.at("id").get<ObjectId>();
					change(connection, each);
					const Json& target = each.at("target");
					if (target.at("type") == "modulator")
					{
						setTarget(project, modulator, connection, target);
					}
					else
					{
						// A hosted plugin reports its parameters once it runs, so they aren't checked here.
						const auto type = automationTargetTypeFromName(target.at("type").get<std::string>());
						if (!type)
							continue;
						connection.target.type = *type;
						connection.target.parameter = target.value("parameter", uint32_t{0});
						connection.target.number = target.value("number", uint8_t{0});
						connection.target.slot = target.value("slot", ObjectId{0});
						if (!modulates(connection.target))
							continue;
					}
					modulator.connections.push_back(connection);
				}
				catch (const std::exception&)
				{
					continue;
				}
	}

	bool modulatorTrackRemoved(Project& project, ObjectId track)
	{
		bool changed = false;
		// The removed track's channel can't be a side-chain source any more.
		ObjectId channel = 0;
		if (const auto found = project.trackById.find(track); found != project.trackById.end())
			channel = found->second.channel;
		for (auto modulator = project.modulators.begin(); modulator != project.modulators.end();)
		{
			if (modulator->track == track)
			{
				modulator = project.modulators.erase(modulator);
				changed = true;
				continue;
			}
			if (modulator->trigger == track)
			{
				modulator->trigger = 0;
				changed = true;
			}
			if (channel != 0)
			{
				const auto gone = std::remove_if(modulator->sideChain.begin(), modulator->sideChain.end(),
					[channel](const SideChainSource& source) { return source.channel == channel; });
				changed = changed || gone != modulator->sideChain.end();
				modulator->sideChain.erase(gone, modulator->sideChain.end());
			}
			++modulator;
		}
		return changed;
	}

	bool modulatorSlotRemoved(Project& project, ObjectId slot)
	{
		bool changed = false;
		for (Modulator& modulator : project.modulators)
		{
			const auto gone = std::remove_if(modulator.connections.begin(), modulator.connections.end(),
				[slot](const ModulatorConnection& each)
				{
					return each.modulator == 0 && each.target.type == AutomationTargetType::Plugin &&
						each.target.slot == slot;
				});
			changed = changed || gone != modulator.connections.end();
			modulator.connections.erase(gone, modulator.connections.end());
		}
		return changed;
	}

	bool copyModulators(const Project& from, Project& to, const std::function<ObjectId(ObjectId)>& trackCopy,
		const std::function<ObjectId(ObjectId)>& slotCopy)
	{
		std::vector<Modulator> copies;
		std::map<ObjectId, ObjectId> ids;
		// A side-chain source's channel of the copied project: the copy of the track that has it, or none.
		const auto channelCopy = [&from, &to, &trackCopy](ObjectId channel) -> ObjectId
		{
			for (const auto& [id, track] : from.trackById)
				if (track.channel == channel)
				{
					const ObjectId copied = trackCopy(id);
					if (copied == 0)
						return &from == &to ? channel : 0; // within one project the source track stays
					const auto newTrack = to.trackById.find(copied);
					return newTrack == to.trackById.end() ? 0 : newTrack->second.channel;
				}
			return channel; // no track of the project has it: keep it, for a copy within one project
		};
		for (const Modulator& modulator : from.modulators)
			if (const ObjectId track = trackCopy(modulator.track); track != 0)
			{
				Modulator copy = modulator;
				copy.id = to.newId();
				copy.track = track;
				const ObjectId trigger = modulator.trigger == 0 ? 0 : trackCopy(modulator.trigger);
				if (trigger != 0 || &from != &to)
					copy.trigger = trigger;
				std::vector<SideChainSource> sideChain;
				for (const SideChainSource& source : modulator.sideChain)
				{
					SideChainSource moved = source;
					moved.channel = channelCopy(source.channel);
					if (moved.channel == 0 && &from != &to)
						continue; // the source's track wasn't copied
					sideChain.push_back(moved);
				}
				copy.sideChain = std::move(sideChain);
				ids[modulator.id] = copy.id;
				copies.push_back(std::move(copy));
			}
		for (Modulator& copy : copies)
		{
			std::vector<ModulatorConnection> connections;
			for (ModulatorConnection connection : copy.connections)
			{
				if (connection.modulator != 0)
					connection.modulator = ids.at(connection.modulator); // of the same track
				else if (connection.target.type == AutomationTargetType::Plugin)
					connection.target.slot = slotCopy(connection.target.slot);
				if (connection.modulator == 0 && connection.target.type == AutomationTargetType::Plugin &&
					connection.target.slot == 0)
					continue;
				connection.id = to.newId();
				connections.push_back(connection);
			}
			copy.connections = std::move(connections);
			const auto copied = to.trackById.find(copy.track);
			const ObjectId own = copied == to.trackById.end() ? 0 : copied->second.channel;
			const auto looping =
				std::remove_if(copy.sideChain.begin(), copy.sideChain.end(), [&to, own](const SideChainSource& source)
					{ return source.channel != 0 && own != 0 && routingLoops(to, source.channel, own); });
			copy.sideChain.erase(looping, copy.sideChain.end());
			to.modulators.push_back(copy);
		}
		return !copies.empty();
	}

	void registerModulatorCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json boolean = {{"type", "boolean"}};
		const Json text = {{"type", "string"}};
		const Json object = {{"type", "object"}};
		const auto schema = [](Json properties, const std::vector<std::string>& required = {})
		{
			return Json{{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		};
		const Json number = {{"type", "number"}};
		const Json nodes = {{"type", "array"},
			{"items", schema({{"position", number}, {"value", number}, {"curve", number}}, {"position", "value"})}};
		const Json modulatorResult = schema({{"modulator", object}}, {"modulator"});
		const Json depth = {{"type", "number"}, {"minimum", -1}, {"maximum", 1}};
		// A connection as modulator.list describes it: value is the destination's own value that lowest and highest,
		// the range its depth and polarity move it over, are calculated from; a parameter that went has none.
		const Json connectionJson =
			schema({{"id", integer}, {"target", object}, {"depth", depth}, {"bipolar", boolean}, {"bypass", boolean},
					   {"value", number}, {"lowest", number}, {"highest", number}},
				{"id", "target", "depth", "bipolar", "bypass"});
		const Json connectionResult = schema({{"connection", connectionJson}}, {"connection"});
		const Json modulatorJson =
			schema({{"id", integer}, {"track", integer}, {"type", text}, {"name", text}, {"bypass", boolean},
					   {"parameters", object}, {"trigger", integer}, {"sideChain", {{"type", "array"}}},
					   {"connections", {{"type", "array"}, {"items", connectionJson}}}, {"settingsB", boolean},
					   {"nodes", nodes}, {"otherParameters", object}, {"otherNodes", nodes},
					   {"waveform", {{"type", "array"}}}},
				{"id", "track", "type", "name", "bypass", "parameters", "trigger", "sideChain", "connections",
					"settingsB"});
		const std::string targets =
			"target is a parameter of the modulator's track, as parameter.list has it, of the types volume, pan, "
			"panLeft, panRight, sendLevel, strip (but its switches, slopes and band types), instrument and plugin, or "
			"{type: modulator, modulator, parameter} a parameter of another modulator of the track by its key. depth "
			"(-1 to 1) is how far the signal moves it, as a part of the parameter's range: up from its value by up to "
			"depth, or with bipolar (default false) up and "
			"down. The value it moves around is the parameter's own, set or automated, and it stays in its range. "
			"bypass switches the connection off. ";
		const Json sideChainSchema = {{"type", {"array", "null"}},
			{"items",
				{{"type", "object"},
					{"properties",
						{{"channel", {{"type", "integer"}}}, {"level", {{"type", "number"}}},
							{"preFader", {{"type", "boolean"}}}}},
					{"required", {"channel"}}, {"additionalProperties", false}}}};

		ProjectModel::addControl(engine,
			{"modulator.savePreset", 1,
				"Saves a modulator's type and settings as a user preset named name in \"Modulator Presets/<type>\" in "
				"the settings folder, replacing one of that name; the modulation connections are not saved "
				"(reference manual pp. 1066, 1074). default true also makes it the type's default preset, as "
				"modulator.setDefaultPreset does (Save as Default Preset, p. 1075), which modulator.add then applies. "
				"Emits modulator.presetsChanged with the type and name. Changes no project or history. Returns name "
				"and file.",
				schema({{"modulator", integer}, {"name", text}, {"default", boolean}}, {"modulator", "name"}),
				schema({{"name", text}, {"file", text}}, {"name", "file"}), false},
			[&engine, &model](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Modulator& modulator = modulatorOf(model.project(), parameters.at("modulator").get<ObjectId>());
				const std::string name = parameters.at("name").get<std::string>();
				const std::filesystem::path file = presetFile(engine, modulator.type, name);
				std::filesystem::create_directories(file.parent_path());
				files::writeAtomically(file, presetContents(model.project(), modulator).dump(1, '\t'));
				if (parameters.value("default", false))
					engine.modifySetting(context, g_defaultPresetsKey,
						[&modulator, &name](const Json& current)
						{
							Json defaults = current.is_object() ? current : Json::object();
							defaults[modulator.type] = name;
							return defaults;
						});
				context.emit("modulator.presetsChanged", {{"type", modulator.type}, {"name", name}});
				return Json{{"name", name}, {"file", file.u8string()}};
			});

		ProjectModel::addControl(engine,
			{"modulator.presets", 1,
				"The user presets of a modulator type (modulator.savePreset), each with name, file and whether it "
				"is the type's default preset.",
				schema({{"type", text}}, {"type"}),
				schema({{"presets", {{"type", "array"}, {"items", object}}}}, {"presets"}), true},
			[&engine](CommandContext& context)
			{
				const std::string type = context.parameters().at("type").get<std::string>();
				require(modulatorType(type).has_value(), "there is no modulator type " + type);
				return Json{{"presets", presetsOf(engine, type)}};
			});

		// Where each modulator stands in its type's presets (Load previous/next Program, p. 1069): the name of the
		// preset that modulator.loadPreset or modulator.stepPreset loaded last for it. Not part of the project or its
		// history, and the model drops it when a project is made or loaded, whose modulators have the same ids.
		std::map<ObjectId, std::string>& presetSteps = model.modulatorPresetSteps();

		model.addEdit(engine,
			{"modulator.loadPreset", 1,
				"Applies a user preset of the modulator's type (modulator.savePreset) to it: its settings, not its "
				"connections (Load Preset, reference manual pp. 1066, 1074). One undo step. Emits modulators.changed "
				"and modulator.presetsChanged. Returns the modulator.",
				schema({{"modulator", integer}, {"name", text}}, {"modulator", "name"}), modulatorResult, false},
			"Load modulator preset",
			[&engine, &presetSteps](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Modulator& modulator = modulatorOf(project, parameters.at("modulator").get<ObjectId>());
				const std::string name = parameters.at("name").get<std::string>();
				const auto text = files::readFile(presetFile(engine, modulator.type, name));
				if (!text.has_value())
				{
					// A preset that another type has is refused as such, not as missing.
					for (const processors::BuiltinInfo& each : modulatorTypes())
						if (each.id != modulator.type)
						{
							std::error_code error;
							if (std::filesystem::is_regular_file(presetFile(engine, each.id, name), error))
								throw CommandError("preset " + name + " is of another modulator type");
						}
					require(false, "there is no " + modulator.type + " preset " + name);
				}
				applyPreset(modulator, Json::parse(*text, nullptr, false));
				presetSteps[modulator.id] = name;
				context.emit("modulator.presetsChanged", {{"type", modulator.type}, {"name", name}});
				return resultOf(project, context, modulator);
			});

		model.addEdit(engine,
			{"modulator.stepPreset", 1,
				"Loads the user preset that follows the one the modulator loaded last in its type's list "
				"(modulator.presets), or the one before it with direction -1 (Load previous Program and Load next "
				"Program, reference manual p. 1069); the first one, or the last with -1, while it loaded none yet, and "
				"around from the end of the list to its start. One undo step, as modulator.loadPreset. Emits "
				"modulators.changed and modulator.presetsChanged. Returns the modulator and the name of the preset it "
				"loaded.",
				schema({{"modulator", integer}, {"direction", integer}}, {"modulator", "direction"}),
				schema({{"modulator", object}, {"name", text}}, {"modulator", "name"}), false},
			"Load the next or previous modulator preset",
			[&engine, &presetSteps](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Modulator& modulator = modulatorOf(project, parameters.at("modulator").get<ObjectId>());
				const int64_t direction = parameters.at("direction").get<int64_t>();
				require(direction == 1 || direction == -1,
					"direction is 1 for the next preset and -1 for the previous one");
				const Json presets = presetsOf(engine, modulator.type);
				require(!presets.empty(), "there is no " + modulator.type + " preset to load");
				int64_t current = -1;
				if (const auto last = presetSteps.find(modulator.id); last != presetSteps.end())
					for (size_t index = 0; index < presets.size(); ++index)
						if (presets.at(index).at("name") == last->second)
							current = static_cast<int64_t>(index);
				const auto count = static_cast<int64_t>(presets.size());
				int64_t next = 0;
				if (current < 0)
					next = direction > 0 ? 0 : count - 1;
				else
					next = (((current + direction) % count) + count) % count;
				const std::string name = presets.at(static_cast<size_t>(next)).at("name").get<std::string>();
				const auto text = files::readFile(presetFile(engine, modulator.type, name));
				require(text.has_value(), "there is no " + modulator.type + " preset " + name);
				applyPreset(modulator, Json::parse(*text, nullptr, false));
				presetSteps[modulator.id] = name;
				context.emit("modulator.presetsChanged", {{"type", modulator.type}, {"name", name}});
				Json result = resultOf(project, context, modulator);
				result["name"] = name;
				return result;
			});

		ProjectModel::addControl(engine,
			{"modulator.removePreset", 1,
				"Removes a user preset of a modulator type (modulator.savePreset), and clears it as the type's "
				"default preset if it was one. Emits modulator.presetsChanged. Changes no project or history.",
				schema({{"type", text}, {"name", text}}, {"type", "name"}),
				schema({{"name", text}, {"file", text}}, {"name", "file"}), false},
			[&engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string type = parameters.at("type").get<std::string>();
				require(modulatorType(type).has_value(), "there is no modulator type " + type);
				const std::string name = parameters.at("name").get<std::string>();
				const std::filesystem::path file = presetFile(engine, type, name);
				std::error_code error;
				require(std::filesystem::is_regular_file(file, error) && !error, "there is no preset " + name);
				require(std::filesystem::remove(file, error) && !error, "cannot remove preset " + name);
				engine.modifySetting(context, g_defaultPresetsKey,
					[&type, &name](const Json& current)
					{
						Json defaults = current.is_object() ? current : Json::object();
						if (defaults.value(type, std::string()) == name)
							defaults.erase(type);
						return defaults;
					});
				context.emit("modulator.presetsChanged", {{"type", type}, {"name", name}});
				return Json{{"name", name}, {"file", file.u8string()}};
			});

		ProjectModel::addControl(engine,
			{"modulator.setDefaultPreset", 1,
				"Makes the user preset name of a modulator type (modulator.savePreset) its default preset (Default "
				"Preset > Save as Default Preset, reference manual p. 1075): modulator.add applies it to every new "
				"modulator of the type. The defaults are the user setting modulators.defaultPresets, not the project. "
				"Refuses a missing preset. Emits modulator.presetsChanged. Changes no project or history.",
				schema({{"type", text}, {"name", text}}, {"type", "name"}),
				schema({{"type", text}, {"name", text}, {"file", text}}, {"type", "name", "file"}), false},
			[&engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string type = parameters.at("type").get<std::string>();
				require(modulatorType(type).has_value(), "there is no modulator type " + type);
				const std::string name = parameters.at("name").get<std::string>();
				const std::filesystem::path file = presetFile(engine, type, name);
				std::error_code error;
				require(std::filesystem::is_regular_file(file, error) && !error, "there is no preset " + name);
				engine.modifySetting(context, g_defaultPresetsKey,
					[&type, &name](const Json& current)
					{
						Json defaults = current.is_object() ? current : Json::object();
						defaults[type] = name;
						return defaults;
					});
				context.emit("modulator.presetsChanged", {{"type", type}, {"name", name}});
				return Json{{"type", type}, {"name", name}, {"file", file.u8string()}};
			});

		ProjectModel::addControl(engine,
			{"modulator.clearDefaultPreset", 1,
				"Clears the default preset of a modulator type (modulator.setDefaultPreset, Remove Default Preset, "
				"reference manual p. 1066): new modulators of the type start with their defaults again. Emits "
				"modulator.presetsChanged. Changes no project or history.",
				schema({{"type", text}}, {"type"}), schema({{"type", text}}, {"type"}), false},
			[&engine](CommandContext& context)
			{
				const std::string type = context.parameters().at("type").get<std::string>();
				require(modulatorType(type).has_value(), "there is no modulator type " + type);
				engine.modifySetting(context, g_defaultPresetsKey,
					[&type](const Json& current)
					{
						Json defaults = current.is_object() ? current : Json::object();
						defaults.erase(type);
						return defaults;
					});
				context.emit("modulator.presetsChanged", {{"type", type}});
				return Json{{"type", type}};
			});

		ProjectModel::addControl(engine,
			{"modulator.defaultPresets", 1,
				"The default preset of each modulator type that has one (modulator.setDefaultPreset): each entry "
				"with the type, the preset name and its file. The defaults are the user setting "
				"modulators.defaultPresets.",
				schema(Json::object()), schema({{"defaults", {{"type", "array"}, {"items", object}}}}, {"defaults"}),
				true},
			[&engine](CommandContext&)
			{
				Json defaults = Json::array();
				const Json& setting = engine.setting(g_defaultPresetsKey);
				if (setting.is_object())
					for (const auto& entry : setting.items())
					{
						if (!modulatorType(entry.key()) || !entry.value().is_string())
							continue;
						const std::string name = entry.value().get<std::string>();
						if (name.empty() || !fileNameProblem(name).empty())
							continue;
						const std::filesystem::path file =
							presetFolder(engine, entry.key()) / std::filesystem::u8path(name + g_presetExtension);
						defaults.push_back({{"type", entry.key()}, {"name", name}, {"file", file.u8string()}});
					}
				return Json{{"defaults", std::move(defaults)}};
			});

		engine.registerCommand(
			{"modulator.types", 1,
				"The types of modulators (reference manual pp. 1049-1062) that modulator.add takes: each with its id, "
				"name, description and parameters, with their key (what modulator.set parameters names them by), name, "
				"range, default, unit and, for a choice, the names of its values from 0 on (options).",
				schema(Json::object()), schema({{"types", {{"type", "array"}, {"items", object}}}}, {"types"}), true},
			[](CommandContext&)
			{
				Json types = Json::array();
				for (const processors::BuiltinInfo& info : modulatorTypes())
				{
					Json parameters = Json::array();
					for (const processors::ParameterInfo& each : info.parameters)
						parameters.push_back({{"key", parameterKey(each)}, {"name", each.name},
							{"minimum", each.minimum}, {"maximum", each.maximum}, {"default", each.defaultValue},
							{"unit", each.unit}, {"stepped", each.stepped}, {"options", each.options}});
					types.push_back({{"id", info.id}, {"name", info.name}, {"description", info.description},
						{"parameters", std::move(parameters)}});
				}
				return Json{{"types", std::move(types)}};
			});

		model.addEdit(engine,
			{"modulator.list", 1,
				"The modulators of a track in the order they run, or of all tracks: each with its id, track, type, "
				"name, "
				"bypass, parameters by key, trigger, a shaper's nodes, its connections with id, target, depth, "
				"bipolar and bypass, and settingsB (true while setting B is active); each connection also has "
				"value, its destination's own value, and lowest and highest, the range its depth and polarity "
				"can move that value over, in the "
				"destination's unit, where a destination that plays as a linear gain (the fader's volume, a send's "
				"level and the strip's pre gain) has the depth move the gain and the two ends in decibels, silence "
				"at -144 dB, and neither key where the parameter went; once it has two A/B settings, "
				"otherParameters and, for a shaper, otherNodes hold the other bank. waveform is what it plays over "
				"one cycle of its speed, 64 values from 0 to 1 for the waveform displays (reference manual pp. "
				"1053-1054): a Step Modulator's whole sequence, four cycles of Random's speed, and none for an "
				"Envelope Follower, whose output the audio it hears decides.",
				schema({{"track", integer}}),
				schema({{"modulators", {{"type", "array"}, {"items", modulatorJson}}}}, {"modulators"}), true},
			"List modulators",
			[](Project& project, CommandContext& context)
			{
				const auto track = context.parameters().value("track", ObjectId{0});
				Json modulators = Json::array();
				for (const Modulator& modulator : project.modulators)
					if (track == 0 || modulator.track == track)
						modulators.push_back(describedJson(project, modulator));
				return Json{{"modulators", std::move(modulators)}};
			});

		model.addEdit(engine,
			{"modulator.add", 1,
				"Adds a modulator (reference manual p. 1069) to a track with an audio channel, which has at most 8: of "
				"type (an id from modulator.types), named name (default: the type's name), at index among the track's "
				"(default: last), with the changes that modulator.set takes. copy instead of track and type duplicates "
				"a modulator of that id behind it, without its connections (Duplicate, p. 1066). connections connects "
				"it to parameters in the same undo step (Assign to Modulator > Add Modulator, p. 1072), each as "
				"modulator.connect takes it; without, it changes nothing until modulator.connect connects it. Emits "
				"modulators.changed. Returns the modulator.",
				schema({{"track", integer}, {"type", text}, {"copy", integer}, {"name", text}, {"index", integer},
					{"parameters", object}, {"nodes", nodes}, {"trigger", integer}, {"sideChain", sideChainSchema},
					{"connections",
						{{"type", "array"},
							{"items",
								schema(
									{{"target", object}, {"depth", depth}, {"bipolar", boolean}, {"bypass", boolean}},
									{"target"})}}}}),
				modulatorResult, false},
			"Add modulator",
			[&engine](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Modulator modulator;
				int64_t index = g_maxModulators;
				if (parameters.contains("copy"))
				{
					require(!parameters.contains("track") && !parameters.contains("type"),
						"give either copy or track and type");
					modulator = modulatorOf(project, parameters.at("copy").get<ObjectId>());
					modulator.connections.clear();
					index = 1;
					for (const Modulator& each : project.modulators)
					{
						if (each.id == modulator.id)
							break;
						index += each.track == modulator.track ? 1 : 0;
					}
				}
				else
				{
					require(parameters.contains("track") && parameters.contains("type"),
						"track and type are required without copy");
					modulator.track = audioTrack(project, parameters.at("track").get<ObjectId>()).id;
					modulator.type = parameters.at("type").get<std::string>();
					require(modulatorType(modulator.type).has_value(),
						"there is no modulator type " + modulator.type + " (see modulator.types)");
					modulator.name = infoOf(modulator).name;
					if (modulator.type == "shaper")
						modulator.nodes = {{0.0, 0.0, 0.0}, {0.5, 1.0, 0.0}, {1.0, 0.0, 0.0}};
					// The type's default preset, if it has one (reference manual p. 1075), before the given parameters.
					if (const std::optional<Json> preset = defaultPreset(engine, modulator.type); preset)
						applyPreset(modulator, *preset);
				}
				require(std::count_if(project.modulators.begin(), project.modulators.end(),
							[&modulator](const Modulator& each)
							{ return each.track == modulator.track; }) < static_cast<std::ptrdiff_t>(g_maxModulators),
					"a track has at most 8 modulators");
				modulator.id = project.newId();
				modulator.name = parameters.value("name", modulator.name);
				setParameters(modulator, parameters.value("parameters", Json::object()));
				if (parameters.contains("nodes"))
					setNodes(modulator, parameters.at("nodes"));
				if (parameters.contains("trigger"))
					setTrigger(project, modulator, parameters.at("trigger").get<ObjectId>());
				if (parameters.contains("sideChain"))
					modulator.sideChain = sideChainOf(project, modulator, parameters.at("sideChain"));
				project.modulators.push_back(modulator);
				place(project, modulator.id, parameters.value("index", index));
				for (const Json& connection : parameters.value("connections", Json::array()))
					connect(project, modulator.id, connection);
				return resultOf(project, context, modulatorOf(project, modulator.id));
			});

		model.addEdit(engine,
			{"modulator.set", 1,
				"Changes what is given of a modulator: name, bypass, which leaves its connections without effect, "
				"index, "
				"its place among the track's, which run in that order, parameters by their keys (modulator.types), and "
				"a "
				"shaper's nodes: 2 to 32 with position (from 0, the first, to 1, the last), value (0 to 1; the last "
				"node takes the first one's) and curve (-1 to 1), which bends the segment after the node. trigger is "
				"the MIDI or instrument track whose parts' notes restart it while its retriggerMode is 2 (MIDI, p. "
				"1077), or 0, the default, for the modulator's own track. sideChain gives the sources of an Envelope "
				"Follower's or Sample & Hold's side-chain input (pp. 1075-1076): each a send from a channel, at a "
				"level "
				"in dB, before or after that channel's fader; null or an empty array turns side-chaining off. "
				"parameters and nodes change the active A/B settings bank (modulator.compare). Emits "
				"modulators.changed. Returns the modulator.",
				schema(
					{{"modulator", integer}, {"name", text}, {"bypass", boolean}, {"index", integer},
						{"parameters", object}, {"nodes", nodes}, {"trigger", integer}, {"sideChain", sideChainSchema}},
					{"modulator"}),
				modulatorResult, false},
			"Change modulator",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto id = parameters.at("modulator").get<ObjectId>();
				Modulator& modulator = modulatorOf(project, id);
				modulator.name = parameters.value("name", modulator.name);
				modulator.bypass = parameters.value("bypass", modulator.bypass);
				// Switching the bypass off checks the side-chain sources again: a loop that came in while the
				// modulator was bypassed must not reach the graph.
				if (parameters.contains("bypass") && !modulator.bypass)
					checkSideChainLoops(project, modulator);
				setParameters(modulator, parameters.value("parameters", Json::object()));
				if (parameters.contains("nodes"))
					setNodes(modulator, parameters.at("nodes"));
				if (parameters.contains("trigger"))
					setTrigger(project, modulator, parameters.at("trigger").get<ObjectId>());
				if (parameters.contains("sideChain"))
					modulator.sideChain = sideChainOf(project, modulator, parameters.at("sideChain"));
				if (parameters.contains("index"))
					place(project, id, parameters.at("index").get<int64_t>());
				return resultOf(project, context, modulatorOf(project, id));
			});

		model.addEdit(engine,
			{"modulator.compare", 1,
				"Switches a modulator between its A and B settings (Switch to A Setting/Switch to B Setting, reference "
				"manual pp. 1066, 1069). On the first switch B starts as a copy of A and becomes active, so its "
				"settings stay the same; each later switch saves the active bank and makes the other one active. "
				"settingsB says which bank is active; parameters and nodes are the active bank's, otherParameters and "
				"a shaper's otherNodes the other's. Emits modulators.changed and returns the modulator.",
				schema({{"modulator", integer}}, {"modulator"}), modulatorResult, false},
			"Switch modulator A/B settings",
			[](Project& project, CommandContext& context)
			{
				Modulator& modulator = modulatorOf(project, context.parameters().at("modulator").get<ObjectId>());
				if (!modulator.otherParameters)
				{
					modulator.otherParameters = modulator.parameters;
					modulator.otherNodes = modulator.nodes;
					modulator.settingsB = true;
				}
				else
				{
					std::swap(modulator.parameters, *modulator.otherParameters);
					std::swap(modulator.nodes, modulator.otherNodes);
					modulator.settingsB = !modulator.settingsB;
				}
				return resultOf(project, context, modulator);
			});

		model.addEdit(engine,
			{"modulator.applyCompare", 1,
				"Applies a modulator's current settings to both of its A and B settings (Apply Current Settings to A "
				"and B, reference manual pp. 1066, 1069): copies the active bank's parameters and a shaper's nodes to "
				"the other bank, creating it if the modulator has none yet, and keeps the active bank active. Emits "
				"modulators.changed and returns the modulator.",
				schema({{"modulator", integer}}, {"modulator"}), modulatorResult, false},
			"Apply modulator settings to A and B",
			[](Project& project, CommandContext& context)
			{
				Modulator& modulator = modulatorOf(project, context.parameters().at("modulator").get<ObjectId>());
				modulator.otherParameters = modulator.parameters;
				modulator.otherNodes = modulator.nodes;
				return resultOf(project, context, modulator);
			});

		model.addEdit(engine,
			{"modulator.remove", 1,
				"Removes a modulator with its connections and those to its parameters, or all modulators of a track "
				"(Remove All Modulators of Track, p. 1065). Emits modulators.changed.",
				schema({{"modulator", integer}, {"track", integer}}), schema(Json::object()), false},
			"Remove modulator",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				require(
					parameters.contains("modulator") != parameters.contains("track"), "give either modulator or track");
				const auto track = parameters.value("track", ObjectId{0});
				const ObjectId id =
					track == 0 ? modulatorOf(project, parameters.at("modulator").get<ObjectId>()).id : 0;
				if (track != 0)
					audioTrack(project, track);
				project.modulators.erase(std::remove_if(project.modulators.begin(), project.modulators.end(),
											 [id, track](const Modulator& each)
											 { return track != 0 ? each.track == track : each.id == id; }),
					project.modulators.end());
				if (id != 0)
					disconnectModulator(project, id);
				return announce(project, context);
			});

		model.addEdit(engine,
			{"modulator.connect", 1,
				"Connects a modulator to a parameter that it moves (Add Connection, reference manual pp. 1066, "
				"1071). " +
					targets +
					"The signal is computed every 64 samples; the fader, the pan, a send's level and the pre gain "
					"glide "
					"from one value to the next. A track's modulators have at most 32 connections. Emits "
					"modulators.changed. Returns the connection.",
				schema({{"modulator", integer}, {"target", object}, {"depth", depth}, {"bipolar", boolean},
						   {"bypass", boolean}},
					{"modulator", "target"}),
				connectionResult, false},
			"Connect modulator",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ObjectId id = parameters.at("modulator").get<ObjectId>();
				const ModulatorConnection& connection = connect(project, id, parameters);
				return announce(project, context,
					{{"connection", describedConnection(project, modulatorOf(project, id), connection)}});
			});

		model.addEdit(engine,
			{"modulator.setConnection", 1,
				"Changes what is given of a connection (modulator.connect). " + targets +
					"Emits modulators.changed. Returns the connection.",
				schema({{"connection", integer}, {"target", object}, {"depth", depth}, {"bipolar", boolean},
						   {"bypass", boolean}},
					{"connection"}),
				connectionResult, false},
			"Change modulation connection",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto [modulator, connection] = connectionOf(project, parameters.at("connection").get<ObjectId>());
				if (parameters.contains("target"))
					setTarget(project, *modulator, *connection, parameters.at("target"));
				change(*connection, parameters);
				return announce(
					project, context, {{"connection", describedConnection(project, *modulator, *connection)}});
			});

		model.addEdit(engine,
			{"modulator.disconnect", 1,
				"Removes a connection (Remove Connection, reference manual p. 1067): the parameter returns to its own "
				"value. Emits modulators.changed.",
				schema({{"connection", integer}}, {"connection"}), schema(Json::object()), false},
			"Remove modulation connection",
			[](Project& project, CommandContext& context)
			{
				const auto [modulator, connection] =
					connectionOf(project, context.parameters().at("connection").get<ObjectId>());
				modulator->connections.erase(
					modulator->connections.begin() + (connection - modulator->connections.data()));
				return announce(project, context);
			});
	}
}
