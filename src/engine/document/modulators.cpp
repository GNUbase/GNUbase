// SPDX-License-Identifier: GPL-3.0-or-later
// The modulators of the tracks (#187, reference manual pp. 1049-1077): their types and parameters, the commands that
// change them, each one undo step that changes nothing if it fails (ProjectModel::addEdit), and their JSON. The audio
// thread plays them (engine/audio/modulation.h).
#include "engine/document/modulators.h"

#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <exception>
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
			};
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

		Json toJson(const Project& project, const Modulator& modulator)
		{
			Json parameters = Json::object();
			for (const processors::ParameterInfo& each : infoOf(modulator).parameters)
			{
				const auto set = modulator.parameters.find(each.id);
				parameters[parameterKey(each)] = set == modulator.parameters.end() ? each.defaultValue : set->second;
			}
			Json connections = Json::array();
			for (const ModulatorConnection& each : modulator.connections)
				connections.push_back(toJson(project, each));
			Json json = {{"id", modulator.id}, {"track", modulator.track}, {"type", modulator.type},
				{"name", modulator.name}, {"bypass", modulator.bypass}, {"parameters", std::move(parameters)},
				{"trigger", modulator.trigger}, {"connections", std::move(connections)}};
			if (modulator.type == "shaper")
			{
				Json nodes = Json::array();
				for (const ModulatorNode& node : modulator.nodes)
					nodes.push_back({{"position", node.position}, {"value", node.value}, {"curve", node.curve}});
				json["nodes"] = std::move(nodes);
			}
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
			return announce(project, context, {{"modulator", toJson(project, modulator)}});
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
				setTrigger(project, modulator, item.value("trigger", ObjectId{0}));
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
		for (const Modulator& modulator : from.modulators)
			if (const ObjectId track = trackCopy(modulator.track); track != 0)
			{
				Modulator copy = modulator;
				copy.id = to.newId();
				copy.track = track;
				const ObjectId trigger = modulator.trigger == 0 ? 0 : trackCopy(modulator.trigger);
				if (trigger != 0 || &from != &to)
					copy.trigger = trigger;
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
		const Json connectionResult = schema({{"connection", object}}, {"connection"});
		const Json depth = {{"type", "number"}, {"minimum", -1}, {"maximum", 1}};
		const std::string targets =
			"target is a parameter of the modulator's track, as parameter.list has it, of the types volume, pan, "
			"panLeft, panRight, sendLevel, strip (but its switches, slopes and band types), instrument and plugin, or "
			"{type: modulator, modulator, parameter} a parameter of another modulator of the track by its key. depth "
			"(-1 to 1) is how far the signal moves it, as a part of the parameter's range: up from its value by up to "
			"depth, or with bipolar (default false) up and "
			"down. The value it moves around is the parameter's own, set or automated, and it stays in its range. "
			"bypass switches the connection off. ";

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
				"bypass, parameters by key, trigger, a shaper's nodes, and its connections with id, target, depth, "
				"bipolar and bypass.",
				schema({{"track", integer}}), schema({{"modulators", {{"type", "array"}}}}, {"modulators"}), true},
			"List modulators",
			[](Project& project, CommandContext& context)
			{
				const auto track = context.parameters().value("track", ObjectId{0});
				Json modulators = Json::array();
				for (const Modulator& modulator : project.modulators)
					if (track == 0 || modulator.track == track)
						modulators.push_back(toJson(project, modulator));
				return Json{{"modulators", std::move(modulators)}};
			});

		model.addEdit(engine,
			{"modulator.add", 1,
				"Adds a modulator (reference manual p. 1069) to a track with an audio channel, which has at most 8: of "
				"type (an id from modulator.types), named name (default: the type's name), at index among the track's "
				"(default: last), with the changes that modulator.set takes. copy instead of track and type duplicates "
				"a modulator of that id behind it, without its connections (Duplicate, p. 1066). It changes nothing "
				"until modulator.connect connects it. Emits modulators.changed. Returns the modulator.",
				schema({{"track", integer}, {"type", text}, {"copy", integer}, {"name", text}, {"index", integer},
					{"parameters", object}, {"nodes", nodes}, {"trigger", integer}}),
				modulatorResult, false},
			"Add modulator",
			[](Project& project, CommandContext& context)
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
				project.modulators.push_back(modulator);
				place(project, modulator.id, parameters.value("index", index));
				return resultOf(project, context, modulator);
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
				"1077), or 0, the default, for the modulator's own track. Emits modulators.changed. Returns the "
				"modulator.",
				schema({{"modulator", integer}, {"name", text}, {"bypass", boolean}, {"index", integer},
						   {"parameters", object}, {"nodes", nodes}, {"trigger", integer}},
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
				setParameters(modulator, parameters.value("parameters", Json::object()));
				if (parameters.contains("nodes"))
					setNodes(modulator, parameters.at("nodes"));
				if (parameters.contains("trigger"))
					setTrigger(project, modulator, parameters.at("trigger").get<ObjectId>());
				if (parameters.contains("index"))
					place(project, id, parameters.at("index").get<int64_t>());
				return resultOf(project, context, modulatorOf(project, id));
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
				Modulator& modulator = modulatorOf(project, parameters.at("modulator").get<ObjectId>());
				size_t count = 0;
				for (const Modulator& each : project.modulators)
					count += each.track == modulator.track ? each.connections.size() : 0;
				require(count < g_maxModulatorConnections, "a track's modulators have at most 32 connections");
				ModulatorConnection connection;
				setTarget(project, modulator, connection, parameters.at("target"));
				change(connection, parameters);
				connection.id = project.newId();
				modulator.connections.push_back(connection);
				return announce(project, context, {{"connection", toJson(project, connection)}});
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
				return announce(project, context, {{"connection", toJson(project, *connection)}});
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
