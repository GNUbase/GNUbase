// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/controllernames.h"

#include "engine/engine.h"

#include <array>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::midi
{
	namespace
	{
		constexpr int g_maxCc = 127;
		constexpr int g_maxParameter = 16383;

		// The control changes that have a standard name.
		constexpr std::array<std::pair<int, const char*>, 5> g_namedControllers = {{
			{1, "Modulation"},
			{7, "Volume"},
			{10, "Pan"},
			{11, "Expression"},
			{64, "Sustain"},
		}};

		// The registered controllers MIDI defines, by number.
		constexpr std::array<const char*, 7> g_registeredNames = {"Pitch Bend Sensitivity", "Fine Tuning",
			"Coarse Tuning", "Tuning Program Change", "Tuning Bank Select", "Modulation Depth Range",
			"MPE Configuration"};

		// The custom name in one set of names, empty if it has none.
		std::string customName(const Json* names, const std::string& kind, int number)
		{
			if (names == nullptr || !names->is_object())
				return {};
			const auto of = names->find(kind);
			if (of == names->end() || !of->is_object())
				return {};
			const auto found = of->find(std::to_string(number));
			return found != of->end() && found->is_string() ? found->get<std::string>() : std::string();
		}

		std::string kindPrefix(const std::string& kind)
		{
			return kind == "registered" ? "RPN " : "NRPN ";
		}

		std::string numberText(const std::string& kind, int number)
		{
			if (kind == "controller")
				return "CC " + std::to_string(number);
			return kindPrefix(kind) + std::to_string(number / 128) + "/" + std::to_string(number % 128);
		}

		void checkNumber(const std::string& kind, int number)
		{
			if (number < 0 || number > maxControllerNumber(kind))
				throw CommandError("the number of a " + kind + " controller goes from 0 to " +
					std::to_string(maxControllerNumber(kind)));
		}

		void requireDevice(const Json& devices, const std::string& device)
		{
			if (!devices.contains(device))
				throw CommandError("there is no MIDI device " + device);
		}

		// Sets or removes one name in a set of names (an object or null); an empty set of names is null.
		Json withName(Json names, const std::string& kind, int number, const std::string& name)
		{
			if (!names.is_object())
				names = Json::object();
			const std::string key = std::to_string(number);
			if (name.empty())
			{
				if (names.contains(kind))
				{
					names[kind].erase(key);
					if (names[kind].empty())
						names.erase(kind);
				}
			}
			else
			{
				names[kind][key] = name;
			}
			return names;
		}

		std::string trimmed(const std::string& text)
		{
			const size_t first = text.find_first_not_of(" \t");
			if (first == std::string::npos)
				return {};
			return text.substr(first, text.find_last_not_of(" \t") - first + 1);
		}

		// The parameters every command takes: the kind, number and optionally the device.
		Json targetProperties()
		{
			return {{"kind",
						{{"type", "string"},
							{"enum",
								Json(std::vector<std::string>(
									g_controllerNameKinds.begin(), g_controllerNameKinds.end()))}}},
				{"number", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxParameter}}},
				{"device", {{"type", "string"}, {"minLength", 1}}}};
		}
	}

	int maxControllerNumber(const std::string& kind)
	{
		return kind == "controller" ? g_maxCc : g_maxParameter;
	}

	Json controllerNamesSchema()
	{
		const Json names = {{"type", "object"}, {"additionalProperties", {{"type", "string"}, {"minLength", 1}}}};
		return {{"type", "object"}, {"additionalProperties", false},
			{"properties", {{"controller", names}, {"registered", names}, {"assignable", names}}}};
	}

	std::string standardControllerName(const std::string& kind, int number)
	{
		if (kind == "controller")
			for (const auto& [each, name] : g_namedControllers)
				if (each == number)
					return name;
		if (kind == "registered" && number >= 0 && static_cast<size_t>(number) < g_registeredNames.size())
			return g_registeredNames.at(static_cast<size_t>(number));
		return {};
	}

	std::string controllerName(
		const Json& names, const Json* deviceNames, const std::string& kind, int number, bool standard)
	{
		if (std::string name = customName(deviceNames, kind, number); !name.empty())
			return name;
		if (std::string name = customName(&names, kind, number); !name.empty())
			return name;
		return standard ? standardControllerName(kind, number) : std::string();
	}

	std::string controllerLabel(
		const Json& names, const Json* deviceNames, const std::string& kind, int number, bool standard)
	{
		const std::string name = controllerName(names, deviceNames, kind, number, standard);
		return name.empty() ? numberText(kind, number) : name + " (" + numberText(kind, number) + ")";
	}

	const Json* deviceControllerNames(const Json& devices, const std::string& device)
	{
		const auto found = devices.find(device);
		if (found == devices.end() || !found->is_object())
			return nullptr;
		const auto names = found->find("controllerNames");
		return names == found->end() ? nullptr : &*names;
	}

	void registerControllerNameCommands(Engine& engine)
	{
		const Json targetSchema = {{"type", "object"}, {"properties", targetProperties()},
			{"required", {"kind", "number"}}, {"additionalProperties", false}};
		Json nameSchema = targetSchema;
		nameSchema["properties"]["name"] = {{"type", "string"}, {"minLength", 1}};
		nameSchema["required"].push_back("name");
		const Json namedResult = {{"type", "object"},
			{"properties",
				{{"kind", {{"type", "string"}}}, {"number", {{"type", "integer"}}}, {"name", {{"type", "string"}}},
					{"label", {{"type", "string"}}}, {"standard", {{"type", "string"}}},
					{"source", {{"type", "string"}, {"enum", {"device", "global", "standard"}}}}}},
			{"required", {"kind", "number", "name", "label", "source"}}};
		engine.registerCommand(
			{"midiController.names", 1,
				"Lists the names of the MIDI controllers (docs/features/controller-names.md): the control changes "
				"(kind controller, 0-127) and the registered (RPN) and assignable (NRPN) controllers (kinds registered "
				"and assignable, 0-16383, bank * 128 + index) that have one, as controller lanes, the controller "
				"menus, "
				"the list editor, the inspector and MIDI learn show them. A name is that which the device gives it, "
				"if device names an installed MIDI device and the device names it, else a global name from "
				"midiController.setName, else the standard name (CC 1 is Modulation); source says which. label is "
				"the name with the number, \"Vibrato (CC 1)\". standard is the standard name, left out for a "
				"controller that has none. The controllers without any name are not listed.",
				{{"type", "object"}, {"properties", {{"device", {{"type", "string"}, {"minLength", 1}}}}},
					{"additionalProperties", false}},
				{{"type", "object"}, {"properties", {{"names", {{"type", "array"}, {"items", namedResult}}}}},
					{"required", {"names"}}},
				true},
			[&engine](CommandContext& context)
			{
				const Json& devices = engine.setting("midi.devices");
				const Json* deviceNames = nullptr;
				if (context.parameters().contains("device"))
				{
					const auto device = context.parameters().at("device").get<std::string>();
					requireDevice(devices, device);
					deviceNames = deviceControllerNames(devices, device);
				}
				const Json& names = engine.setting("midi.controllerNames");
				Json listed = Json::array();
				for (const char* kindName : g_controllerNameKinds)
				{
					const std::string kind = kindName;
					for (int number = 0; number <= maxControllerNumber(kind); ++number)
					{
						// The numbers the names mention, and the standard ones.
						const std::string standard = standardControllerName(kind, number);
						std::string name = customName(deviceNames, kind, number);
						std::string source = "device";
						if (name.empty())
						{
							name = customName(&names, kind, number);
							source = "global";
						}
						if (name.empty())
						{
							name = standard;
							source = "standard";
						}
						if (name.empty())
							continue;
						Json entry = {{"kind", kind}, {"number", number}, {"name", name},
							{"label", controllerLabel(names, deviceNames, kind, number)}, {"source", source}};
						if (!standard.empty())
							entry["standard"] = standard;
						listed.push_back(std::move(entry));
					}
				}
				return Json{{"names", std::move(listed)}};
			});
		engine.registerCommand(
			{"midiController.setName", 1,
				"Gives a MIDI controller a name (docs/features/controller-names.md), the MIDI Controller Setup's "
				"name field: kind controller (CC, number 0-127), registered (RPN) or assignable (NRPN, number 0-16383, "
				"bank * 128 + index). With device, the name of an installed MIDI device (midiDevice.install) belongs "
				"to that device, so the same CC can have other names on other instruments and overrides the global "
				"name there; without it the name is global, the user setting midi.controllerNames. Leading and "
				"trailing spaces of name are dropped. Announces settings.changed, returns the controller's name as "
				"midiController.names lists it for the device.",
				nameSchema, namedResult, false},
			[&engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto kind = parameters.at("kind").get<std::string>();
				const auto number = parameters.at("number").get<int>();
				checkNumber(kind, number);
				const std::string name = trimmed(parameters.at("name").get<std::string>());
				if (name.empty())
					throw CommandError("a controller name can't be empty; midiController.resetName gives it its "
									   "standard name");
				std::string device = parameters.value("device", std::string());
				if (device.empty())
					engine.modifySetting(context, "midi.controllerNames",
						[&](const Json& value) { return withName(value, kind, number, name); });
				else
					engine.modifySetting(context, "midi.devices",
						[&](const Json& value)
						{
							requireDevice(value, device);
							Json changed = value;
							const Json* has = deviceControllerNames(value, device);
							changed[device]["controllerNames"] =
								withName(has != nullptr ? *has : Json::object(), kind, number, name);
							return changed;
						});
				const Json* deviceNames =
					device.empty() ? nullptr : deviceControllerNames(engine.setting("midi.devices"), device);
				return Json{{"kind", kind}, {"number", number}, {"name", name},
					{"label", controllerLabel(engine.setting("midi.controllerNames"), deviceNames, kind, number)},
					{"source", device.empty() ? "global" : "device"}};
			});
		engine.registerCommand(
			{"midiController.resetName", 1,
				"Takes a MIDI controller's custom name away (docs/features/controller-names.md), the MIDI Controller "
				"Setup's reset: without device its global name, so that the standard name shows again (CC 1 is "
				"Modulation, the others only their number), with device the name of that MIDI device, so that the "
				"global name or the standard one shows there. A controller without such a name stays as it is. "
				"Announces settings.changed if it changed anything.",
				targetSchema, Json::object(), false},
			[&engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto kind = parameters.at("kind").get<std::string>();
				const auto number = parameters.at("number").get<int>();
				checkNumber(kind, number);
				const std::string device = parameters.value("device", std::string());
				if (device.empty())
					engine.modifySetting(context, "midi.controllerNames",
						[&](const Json& value) { return withName(value, kind, number, ""); });
				else
					engine.modifySetting(context, "midi.devices",
						[&](const Json& value)
						{
							requireDevice(value, device);
							Json changed = value;
							if (const Json* has = deviceControllerNames(value, device))
							{
								Json names = withName(*has, kind, number, "");
								if (names.empty())
									changed[device].erase("controllerNames");
								else
									changed[device]["controllerNames"] = std::move(names);
							}
							return changed;
						});
				return Json::object();
			});
	}
}
