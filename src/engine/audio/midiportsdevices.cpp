// SPDX-License-Identifier: GPL-3.0-or-later
// The part of MidiPorts that plays MIDI devices (#877, docs/features/midi-devices.md): the values of their panels'
// controls and of their parameters since the start, sent to the device's output, and snapshots of them.
#include "engine/audio/midiports.h"
#include "engine/engine.h"
#include "engine/midi/deviceparameters.h"
#include "engine/settings/usersettings.h"

#include <algorithm>
#include <string>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		// The element of list with the name, whose kind of names the error, e.g. "Rack has no panel Filter".
		Json named(const Json& list, const std::string& name, const char* kind, const std::string& of)
		{
			const auto found =
				std::find_if(list.begin(), list.end(), [&name](const Json& each) { return each.at("name") == name; });
			if (found == list.end())
				throw CommandError(of + " has no " + kind + " " + name);
			return *found;
		}

		// The snapshot of the folder (empty for the top level) and name, which identify it together like files in
		// folders; null if there is none.
		const Json* snapshotIn(const Json& snapshots, const std::string& folder, const std::string& name)
		{
			const auto found = std::find_if(snapshots.begin(), snapshots.end(), [&](const Json& each)
				{ return each.value("folder", std::string()) == folder && each.at("name") == name; });
			return found == snapshots.end() ? nullptr : &*found;
		}

		bool inRange(const Json& ranged, int value)
		{
			return value >= ranged.value("min", 0) && value <= ranged.value("max", 127);
		}

		// Whether the control (or its parameter's) range has the value: a switch sends its min or its max only.
		bool canSend(const Json& control, int value)
		{
			if (control.value("kind", std::string()) == "switch")
				return value == control.value("min", 0) || value == control.value("max", 127);
			return inRange(control, value);
		}

		// The value kept, or the default if there is none or the range has changed since.
		int valueOf(const Json& ranged, const Json& kept, bool (*fits)(const Json&, int))
		{
			const int start = ranged.value("default", ranged.value("min", 0));
			const int value = kept.value(ranged.at("name").get<std::string>(), start);
			return fits(ranged, value) ? value : start;
		}

		// The values of a node's parameters by name; kept are the device's kept ones by node.
		Json nodeValues(const Json& device, const std::string& node, const Json& kept)
		{
			Json values = Json::object();
			const Json ofNode = kept.value(node, Json::object());
			for (const Json& parameter : midi::deviceParameters(device, node))
				values[parameter.at("name").get<std::string>()] = valueOf(parameter, ofNode, inRange);
			return values;
		}

		// The nodes' values: what is kept, else their defaults.
		Json deviceValues(const Json& device, const Json& kept)
		{
			Json nodes = Json::object();
			for (const Json& node : device.value("nodes", Json::array()))
			{
				const auto path = node.at("path").get<std::string>();
				nodes[path] = nodeValues(device, path, kept);
			}
			return nodes;
		}

		// The values of one panel's controls as the node shownFor sees the panel, which is one that shares the
		// panel's node's parameters: those of their parameters, or what is kept of controls without one, else their
		// defaults.
		Json panelControlValues(const Json& device, const Json& panel, const Json& keptPanel, const Json& parameters,
			const std::string& shownFor)
		{
			const auto own = panel.value("node", std::string());
			const bool shared = !shownFor.empty() && shownFor != own && midi::panelShownFor(device, panel, shownFor);
			const Json kept = keptPanel.value(shared ? shownFor : std::string(), Json::object());
			Json values = Json::object();
			for (const Json& control : panel.at("controls"))
			{
				const auto controlName = control.at("name").get<std::string>();
				if (control.contains("parameter"))
				{
					// The node whose parameter it is, whose values aren't copied for each control.
					const auto node = parameters.find(midi::controlNode(panel, control, shared ? shownFor : own));
					if (node != parameters.end())
						if (const auto value = node->find(control.at("parameter").get<std::string>());
							value != node->end())
							values[controlName] = *value;
				}
				else if (control.contains("controller")) // else a label, a background or a subpanel
				{
					values[controlName] = valueOf(control, kept, canSend);
				}
			}
			return values;
		}

		// The controls' values of every panel, as the node shownFor sees them; without one, each as its own node does.
		Json controlValues(
			const Json& device, const Json& keptControls, const Json& keptParameters, const std::string& shownFor)
		{
			const Json parameters = deviceValues(device, keptParameters);
			Json panels = Json::object();
			for (const Json& panel : device.value("panels", Json::array()))
			{
				const auto name = panel.at("name").get<std::string>();
				panels[name] =
					panelControlValues(device, panel, keptControls.value(name, Json::object()), parameters, shownFor);
			}
			return panels;
		}

		// The values of every view of a device's panels: those of their own nodes under "", and for each node that
		// shares a panel's node's parameters, that panel as the node sees it.
		Json allViews(const Json& device, const Json& keptControls, const Json& keptParameters)
		{
			const Json parameters = deviceValues(device, keptParameters);
			Json views = Json::object();
			views[std::string()] = Json::object();
			for (const Json& panel : device.value("panels", Json::array()))
			{
				const auto name = panel.at("name").get<std::string>();
				const Json kept = keptControls.value(name, Json::object());
				views[std::string()][name] = panelControlValues(device, panel, kept, parameters, std::string());
				const auto own = panel.value("node", std::string());
				for (const std::string& node : midi::nodeGroup(device, own))
				{
					if (node == own)
						continue;
					if (!views.contains(node))
						views[node] = Json::object();
					views[node][name] = panelControlValues(device, panel, kept, parameters, node);
				}
			}
			return views;
		}

		// The controller message of a control that the node shownFor moves: on the panel's channel, or on the
		// channel of the node whose view it is, which a panel's own channel has nothing to do with.
		std::vector<uint8_t> controllerMessage(
			const Json& device, const Json& panel, const Json& control, const std::string& shownFor, int value)
		{
			const int channel = shownFor == panel.value("node", std::string()) ? panel.value("channel", 1)
																			   : midi::nodeChannel(device, shownFor);
			return {static_cast<uint8_t>(0xB0 | (channel - 1)), control.at("controller").get<uint8_t>(),
				static_cast<uint8_t>(value)};
		}

		const Json& parameterOf(const Json& device, const std::string& node, const std::string& name)
		{
			const Json* parameter = midi::deviceParameter(device, node, name);
			if (parameter == nullptr)
				throw CommandError((node.empty() ? std::string("the device") : node) + " has no parameter " + name);
			return *parameter;
		}
	}

	Json MidiPorts::device(const std::string& name) const
	{
		const Json devices = m_settings.value("midi.devices");
		if (!devices.contains(name))
			throw CommandError("there is no MIDI device " + name);
		return devices.at(name);
	}

	Json MidiPorts::panelValues(const std::string& name, const std::string& shownFor) const
	{
		return controlValues(device(name), m_panelValues.value(name, Json::object()),
			m_parameterValues.value(name, Json::object()), shownFor);
	}

	bool MidiPorts::sendToDevice(const Json& device, const std::vector<std::vector<uint8_t>>& messages)
	{
		const auto output = device.value("output", std::string());
		if (output.empty())
			return false;
		const int slot = outputSlot(output);
		const std::scoped_lock lock(m_outputMutex);
		for (const std::vector<uint8_t>& bytes : messages)
		{
			audio::MidiMessage message;
			message.size = static_cast<uint8_t>(std::min(bytes.size(), message.bytes.size()));
			std::copy_n(bytes.begin(), message.size, message.bytes.begin());
			sendTo(m_outputs.at(static_cast<size_t>(slot)), message, hostTime());
		}
		return true;
	}

	bool MidiPorts::setParameter(
		const std::string& name, const Json& device, const std::string& node, const std::string& parameter, int value)
	{
		const Json& definition = parameterOf(device, node, parameter);
		if (!inRange(definition, value))
			throw CommandError("the value is outside the parameter's range");
		Json kept = m_parameterValues.value(name, Json::object());
		kept[node][parameter] = value;
		// Before the value is kept, as a formula may fail.
		const auto message = midi::parameterMessage(device, node, definition, value, nodeValues(device, node, kept));
		m_parameterValues[name] = std::move(kept);
		return sendToDevice(device, {message});
	}

	bool MidiPorts::sendControl(const Json& parameters, std::string& view)
	{
		const auto name = parameters.at("device").get<std::string>();
		const auto panelName = parameters.at("panel").get<std::string>();
		const auto controlName = parameters.at("control").get<std::string>();
		const Json device = this->device(name);
		const Json shown = named(device.value("panels", Json::array()), panelName, "panel", name);
		// The node whose view of the panel is moved: the panel's own, or one that shares its parameters.
		const auto own = shown.value("node", std::string());
		const auto shownFor = parameters.value("node", own);
		// The device itself is no node, and a device without a structure has panels of it alone.
		if (!shownFor.empty() && !midi::deviceHasNode(device, shownFor))
			throw CommandError(name + " has no node " + shownFor);
		if (!midi::panelShownFor(device, shown, shownFor))
			throw CommandError("the panel " + panelName + " of " + name + " is not shown for node " + shownFor);
		const Json panel = midi::resolvedPanel(device, shown, shownFor);
		const Json control = named(panel.at("controls"), controlName, "control", "the panel");
		const bool assigned = control.contains("parameter");
		if (!assigned && !control.contains("controller"))
			throw CommandError("a label, a background or a subpanel sends nothing");
		const int value = parameters.at("value").get<int>();
		if (!canSend(control, value))
			throw CommandError(control.value("kind", std::string()) == "switch"
					? "a switch sends its min or its max"
					: "the value is outside the control's range");
		// The view that the values of this move belong to, and that its event names: empty for the panel's own node.
		view = shownFor == own ? std::string() : shownFor;
		if (assigned)
			return setParameter(name, device, midi::controlNode(shown, control, shownFor),
				control.at("parameter").get<std::string>(), value);
		m_panelValues[name][panelName][view][controlName] = value;
		return sendToDevice(device, {controllerMessage(device, panel, control, shownFor, value)});
	}

	Json MidiPorts::snapshot(const std::string& name, const std::string& node) const
	{
		const Json device = this->device(name);
		const Json all = deviceValues(device, m_parameterValues.value(name, Json::object()));
		if (!node.empty() && !all.contains(node))
			throw CommandError(name + " has no node " + node);
		Json parameters = Json::object();
		for (const auto& [path, values] : all.items())
			if (node.empty() || path == node || path.rfind(node + "/", 0) == 0)
				parameters[path] = values;
		if (!node.empty())
			return {{"node", node}, {"parameters", std::move(parameters)}};
		// The controls that send a controller of their own; the others' values are their parameters'.
		Json controls = panelValues(name);
		for (const Json& panel : device.value("panels", Json::array()))
			for (const Json& control : panel.at("controls"))
				if (control.contains("parameter"))
					controls[panel.at("name").get<std::string>()].erase(control.at("name").get<std::string>());
		return {{"parameters", std::move(parameters)}, {"controls", std::move(controls)}};
	}

	bool MidiPorts::recall(const std::string& name, const std::string& folder, const std::string& snapshotName)
	{
		const Json device = this->device(name);
		const Json snapshots = device.value("snapshots", Json::array());
		const Json* found = snapshotIn(snapshots, folder, snapshotName);
		if (found == nullptr)
		{
			std::string problem = name + " has no snapshot " + snapshotName;
			if (!folder.empty())
				problem += " in " + folder;
			std::vector<std::string> placements;
			for (const Json& each : snapshots)
				if (each.at("name") == snapshotName)
					placements.push_back(each.value("folder", std::string()));
			if (!placements.empty())
			{
				if (folder.empty())
					problem += " at the top level";
				problem += "; it is in ";
				for (size_t i = 0; i < placements.size(); ++i)
				{
					if (i > 0)
						problem += ", ";
					problem += placements[i].empty() ? "the top level" : placements[i];
				}
			}
			throw CommandError(problem);
		}
		const Json snapshot = *found;
		const Json parameters = snapshot.value("parameters", Json::object());
		const Json controls = snapshot.value("controls", Json::object());
		Json keptParameters = m_parameterValues.value(name, Json::object());
		Json keptControls = m_panelValues.value(name, Json::object());
		// In the device's order, of what it still has: a value that no longer fits is left out, and the old one stays.
		std::vector<std::vector<uint8_t>> messages;
		for (const Json& node : device.value("nodes", Json::array()))
		{
			const auto path = node.at("path").get<std::string>();
			const Json restored = parameters.value(path, Json::object());
			std::vector<std::pair<const Json*, int>> sent;
			for (const Json& parameter : midi::deviceParameters(device, path))
			{
				const auto parameterName = parameter.at("name").get<std::string>();
				const auto value = restored.find(parameterName);
				if (value == restored.end() || !inRange(parameter, value->get<int>()))
					continue;
				keptParameters[path][parameterName] = *value;
				sent.emplace_back(&parameter, value->get<int>());
			}
			// Once all are there, as a formula may name another parameter.
			const Json values = nodeValues(device, path, keptParameters);
			for (const auto& [parameter, value] : sent)
				messages.push_back(midi::parameterMessage(device, path, *parameter, value, values));
		}
		for (const Json& panel : device.value("panels", Json::array()))
		{
			const auto panelName = panel.at("name").get<std::string>();
			const Json restored = controls.value(panelName, Json::object());
			for (const Json& control : panel.at("controls"))
			{
				const auto controlName = control.at("name").get<std::string>();
				const auto value = restored.find(controlName);
				if (value == restored.end() || !control.contains("controller") || !canSend(control, value->get<int>()))
					continue;
				keptControls[panelName][std::string()][controlName] = *value;
				messages.push_back(
					controllerMessage(device, panel, control, panel.value("node", std::string()), value->get<int>()));
			}
		}
		m_parameterValues[name] = std::move(keptParameters);
		m_panelValues[name] = std::move(keptControls);
		return sendToDevice(device, messages);
	}

	void MidiPorts::registerDeviceCommands(Engine& engine)
	{
		const Json sentSchema =
			Json::parse(R"({"type": "object", "properties": {"sent": {"type": "boolean"}}, "required": ["sent"]})");
		const Json valueSchema = {
			{"type", "integer"}, {"minimum", -midi::g_maxParameterValue}, {"maximum", midi::g_maxParameterValue}};
		// The values of every view of a device's panels now, as the events of a change name them.
		const auto views = [this](const std::string& device)
		{
			return allViews(this->device(device), m_panelValues.value(device, Json::object()),
				m_parameterValues.value(device, Json::object()));
		};
		// Announces the values that changed since before (views), one event for each control, with the node whose
		// view changed when it isn't the panel's own node.
		const auto announce = [views](CommandContext& context, const std::string& device, const Json& before)
		{
			// The values of every view, which the iteration holds on to.
			const Json now = views(device);
			for (const auto& [view, panels] : now.items())
				for (const auto& [panel, values] : panels.items())
					for (const auto& [control, value] : values.items())
						if (before.at(view).at(panel).at(control) != value)
						{
							Json event = {{"device", device}, {"panel", panel}, {"control", control}, {"value", value}};
							if (!view.empty())
								event["node"] = view;
							context.emit("midiDevice.controlChanged", std::move(event));
						}
		};

		Json controlSchema = Json::parse(R"({"type": "object", "additionalProperties": false,
			"required": ["device", "panel", "control", "value"], "properties": {"device": {"type": "string"},
			"panel": {"type": "string"}, "control": {"type": "string"}}})");
		controlSchema["properties"]["value"] = valueSchema;
		// The node whose view of a shared panel is moved (the separate document MIDI Devices pp. 19-20).
		controlSchema["properties"]["node"] = {{"type", "string"}};
		engine.registerCommand(
			{"midiDevice.sendControl", 1,
				"Moves a control of a MIDI device's panel (reference manual pp. 1115-1117, midiDevice.set panels): "
				"sends value, within the control's range (a switch's min or max), as the control's MIDI controller "
				"on the panel's MIDI channel, or as its parameter's message (midiDevice.setParameter), to the device's "
				"output port, now. sent is false, and nothing goes out, "
				"for a device without an output; a port that isn't connected drops it. Either way the panel keeps the "
				"value (midiDevice.panelValues), and the event midiDevice.controlChanged has the device, the panel, "
				"the control and its value, also for each other control with the same parameter. node is the node "
				"whose view of the panel is moved: the panel's own or one whose parameters it shares, on whose MIDI "
				"channel a controller goes, with that node's parameter values. Without it the panel's own node is "
				"meant; another node is refused.",
				controlSchema, sentSchema, false},
			[this, announce, views](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto device = parameters.at("device").get<std::string>();
				const Json before = views(device);
				std::string view;
				const bool sent = sendControl(parameters, view);
				// This control's event comes also when it had the value.
				Json forced = before;
				forced[view][parameters.at("panel").get<std::string>()][parameters.at("control").get<std::string>()] =
					nullptr;
				announce(context, device, forced);
				return Json{{"sent", sent}};
			});
		const Json deviceSchema = Json::parse(R"({"type": "object", "additionalProperties": false,
			"required": ["device"], "properties": {"device": {"type": "string"}}})");
		const auto valuesResult = [](const char* key)
		{
			const Json values = {{"type", "object"}, {"additionalProperties", {{"type", "integer"}}}};
			return Json{{"type", "object"}, {"required", {key}},
				{"properties", {{key, {{"type", "object"}, {"additionalProperties", values}}}}}};
		};
		Json shownSchema = deviceSchema;
		shownSchema["properties"]["node"] = {{"type", "string"}};
		engine.registerCommand(
			{"midiDevice.panelValues", 1,
				"The values that the controls of a MIDI device's panels have (reference manual pp. 1115-1117), by "
				"panel and control: the last one midiDevice.sendControl sent since the start, their parameter's "
				"(midiDevice.parameterValues), or the control's default. Labels and backgrounds have none. node is "
				"the node whose view of the panels is wanted: a panel that it has, its own or one whose parameters "
				"its node shares, shows the values of that node, and the others as their own nodes show them. "
				"Without it, every panel as its own node shows it.",
				shownSchema, valuesResult("panels"), true},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto name = parameters.at("device").get<std::string>();
				const auto node = parameters.value("node", std::string());
				const Json device = this->device(name);
				if (!node.empty() && !midi::deviceHasNode(device, node))
					throw CommandError(name + " has no node " + node);
				return Json{{"panels", panelValues(name, node)}};
			});
		engine.registerCommand(
			{"midiDevice.parameterValues", 1,
				"The values that the parameters of a MIDI device have (midiDevice.set nodes), by the node's path and "
				"the parameter's name: the last one sent since the start or recalled with a snapshot, or the "
				"parameter's default.",
				deviceSchema, valuesResult("nodes"), true},
			[this](CommandContext& context)
			{
				const auto name = context.parameters().at("device").get<std::string>();
				return Json{{"nodes", deviceValues(device(name), m_parameterValues.value(name, Json::object()))}};
			});

		Json parameterSchema = Json::parse(R"({"type": "object", "additionalProperties": false,
			"required": ["device", "parameter"], "properties": {"device": {"type": "string"},
			"node": {"type": "string"}, "parameter": {"type": "string"}}})");
		parameterSchema["properties"]["value"] = valueSchema;
		engine.registerCommand(
			{"midiDevice.parameterMessage", 1,
				"The MIDI message, as bytes, that a parameter of a MIDI device sends at value, or at the value it has: "
				"to check its formulas (the separate document MIDI Devices, p. 25). node is the path of its node, "
				"empty, as when left out, for the device itself. Sends nothing. Fails as midiDevice.setParameter "
				"would.",
				parameterSchema, Json::parse(R"({"type": "object", "required": ["bytes"],
					"properties": {"bytes": {"type": "array", "items": {"type": "integer"}}}})"),
				true},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto name = parameters.at("device").get<std::string>();
				const auto node = parameters.value("node", std::string());
				const auto parameter = parameters.at("parameter").get<std::string>();
				const Json device = this->device(name);
				const Json& definition = parameterOf(device, node, parameter);
				Json values = nodeValues(device, node, m_parameterValues.value(name, Json::object()));
				const int value = parameters.value("value", values.at(parameter).get<int>());
				if (!inRange(definition, value))
					throw CommandError("the value is outside the parameter's range");
				values[parameter] = value;
				return Json{{"bytes", midi::parameterMessage(device, node, definition, value, values)}};
			});
		parameterSchema["required"].push_back("value");
		engine.registerCommand(
			{"midiDevice.setParameter", 1,
				"Sets a parameter of a MIDI device (midiDevice.set nodes; the separate document MIDI Devices, pp. 8, "
				"23-32) to value, within its range, and sends its message, a controller on its node's MIDI channel or "
				"a SysEx message, to the device's output port, now. node is the path of its node, empty, as when left "
				"out, for the device itself. sent is false, and nothing goes out, for a device without an output. "
				"Either way the parameter keeps the value until GNUbase quits (midiDevice.parameterValues), and the "
				"event midiDevice.controlChanged follows for each control assigned to it. Fails, and keeps the old "
				"value, if a formula names what isn't there or gives a value that doesn't fit into the message.",
				parameterSchema, sentSchema, false},
			[this, announce, views](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto name = parameters.at("device").get<std::string>();
				const Json before = views(name);
				const bool sent = setParameter(name, device(name), parameters.value("node", std::string()),
					parameters.at("parameter").get<std::string>(), parameters.at("value").get<int>());
				announce(context, name, before);
				return Json{{"sent", sent}};
			});

		Json snapshotSchema = Json::parse(R"({"type": "object", "additionalProperties": false,
			"required": ["device", "name"], "properties": {"device": {"type": "string"},
			"name": {"type": "string", "minLength": 1}, "folder": {"type": "string"}}})");
		engine.registerCommand(
			{"midiDevice.recallSnapshot", 1,
				"Recalls a snapshot of a MIDI device (midiDevice.storeSnapshot; the separate document MIDI Devices, "
				"p. 22): its parameters and controls get the snapshot's values and send them all to the device's "
				"output, in the device's order; the event midiDevice.controlChanged follows for each control that "
				"changes. folder, a path with / between nested folders, chooses the snapshot in that folder; without "
				"it "
				"the top level is meant, and a name that only other folders have names them in the error. Values of "
				"what the device no longer has, or whose range they left, are left out: a parameter or control keeps "
				"the value it has then. sent is false, and nothing goes out, for a device without an output. Fails, "
				"and "
				"neither sends nor keeps any of the values, if a parameter's formula fails as with "
				"midiDevice.setParameter.",
				snapshotSchema, sentSchema, false},
			[this, announce, views](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto name = parameters.at("device").get<std::string>();
				const Json before = views(name);
				const bool sent =
					recall(name, parameters.value("folder", std::string()), parameters.at("name").get<std::string>());
				announce(context, name, before);
				return Json{{"sent", sent}};
			});
		snapshotSchema["properties"]["node"] = {{"type", "string"}};
		engine.registerCommand(
			{"midiDevice.storeSnapshot", 1,
				"Keeps the values that a MIDI device's parameters and controls have now as a snapshot of that name "
				"in that folder (the separate document MIDI Devices, pp. 21-22, 35) with the device in the user "
				"setting midi.devices, in place of one with the same folder and name. folder, a path with / between "
				"nested folders, as a patch's folder, groups the snapshot under that folder; without it the top level "
				"is meant. Snapshots in different folders can have the same name. With node, the path of a node such "
				"as a channel's, only the parameters of it and of the nodes below it. midiDevice.recallSnapshot sends "
				"them again; midiDevice.set snapshots removes and renames them.",
				snapshotSchema, Json::object(), false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto name = parameters.at("device").get<std::string>();
				const auto folder = parameters.value("folder", std::string());
				Json stored = snapshot(name, parameters.value("node", std::string()));
				stored["name"] = parameters.at("name");
				if (!folder.empty())
					stored["folder"] = folder;
				engine.modifySetting(context, "midi.devices",
					[&](const Json& value)
					{
						Json changed = value;
						Json& list = changed.at(name)["snapshots"];
						for (Json& each : list)
							if (each.at("name") == stored.at("name") && each.value("folder", std::string()) == folder)
							{
								each = stored;
								return changed;
							}
						list.push_back(stored);
						return changed;
					});
				return Json::object();
			});
	}
}
