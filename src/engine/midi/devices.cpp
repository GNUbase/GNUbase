// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/devices.h"

#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/midi/controllernames.h"
#include "engine/midi/devicebitmaps.h"
#include "engine/midi/deviceparameters.h"

#include <pugixml.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iomanip>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace gnubase::engine::midi
{
	namespace
	{
		// General MIDI's programs, in eight-program families.
		constexpr std::array<const char*, 16> g_gmFamilies = {"Piano", "Chromatic Percussion", "Organ", "Guitar",
			"Bass", "Strings", "Ensemble", "Brass", "Reed", "Pipe", "Synth Lead", "Synth Pad", "Synth Effects",
			"Ethnic", "Percussive", "Sound Effects"};
		constexpr std::array<const char*, 128> g_gmPrograms = {"Acoustic Grand Piano", "Bright Acoustic Piano",
			"Electric Grand Piano", "Honky-tonk Piano", "Electric Piano 1", "Electric Piano 2", "Harpsichord", "Clavi",
			"Celesta", "Glockenspiel", "Music Box", "Vibraphone", "Marimba", "Xylophone", "Tubular Bells", "Dulcimer",
			"Drawbar Organ", "Percussive Organ", "Rock Organ", "Church Organ", "Reed Organ", "Accordion", "Harmonica",
			"Tango Accordion", "Acoustic Guitar (nylon)", "Acoustic Guitar (steel)", "Electric Guitar (jazz)",
			"Electric Guitar (clean)", "Electric Guitar (muted)", "Overdriven Guitar", "Distortion Guitar",
			"Guitar Harmonics", "Acoustic Bass", "Electric Bass (finger)", "Electric Bass (pick)", "Fretless Bass",
			"Slap Bass 1", "Slap Bass 2", "Synth Bass 1", "Synth Bass 2", "Violin", "Viola", "Cello", "Contrabass",
			"Tremolo Strings", "Pizzicato Strings", "Orchestral Harp", "Timpani", "String Ensemble 1",
			"String Ensemble 2", "Synth Strings 1", "Synth Strings 2", "Choir Aahs", "Voice Oohs", "Synth Voice",
			"Orchestra Hit", "Trumpet", "Trombone", "Tuba", "Muted Trumpet", "French Horn", "Brass Section",
			"Synth Brass 1", "Synth Brass 2", "Soprano Sax", "Alto Sax", "Tenor Sax", "Baritone Sax", "Oboe",
			"English Horn", "Bassoon", "Clarinet", "Piccolo", "Flute", "Recorder", "Pan Flute", "Blown Bottle",
			"Shakuhachi", "Whistle", "Ocarina", "Lead 1 (square)", "Lead 2 (sawtooth)", "Lead 3 (calliope)",
			"Lead 4 (chiff)", "Lead 5 (charang)", "Lead 6 (voice)", "Lead 7 (fifths)", "Lead 8 (bass + lead)",
			"Pad 1 (new age)", "Pad 2 (warm)", "Pad 3 (polysynth)", "Pad 4 (choir)", "Pad 5 (bowed)",
			"Pad 6 (metallic)", "Pad 7 (halo)", "Pad 8 (sweep)", "FX 1 (rain)", "FX 2 (soundtrack)", "FX 3 (crystal)",
			"FX 4 (atmosphere)", "FX 5 (brightness)", "FX 6 (goblins)", "FX 7 (echoes)", "FX 8 (sci-fi)", "Sitar",
			"Banjo", "Shamisen", "Koto", "Kalimba", "Bag pipe", "Fiddle", "Shanai", "Tinkle Bell", "Agogo",
			"Steel Drums", "Woodblock", "Taiko Drum", "Melodic Tom", "Synth Drum", "Reverse Cymbal",
			"Guitar Fret Noise", "Breath Noise", "Seashore", "Bird Tweet", "Telephone Ring", "Helicopter", "Applause",
			"Gunshot"};

		Json gmBanks()
		{
			Json patches = Json::array();
			for (size_t program = 0; program < g_gmPrograms.size(); ++program)
				patches.push_back(
					{{"name", g_gmPrograms[program]}, {"folder", g_gmFamilies[program / 8]}, {"program", program}});
			return Json::array({{{"name", "GM"}, {"patches", std::move(patches)}}});
		}

		Json nameSchema()
		{
			return {{"type", "object"}, {"properties", {{"name", {{"type", "string"}}}}}, {"required", {"name"}},
				{"additionalProperties", false}};
		}

		Json banksSchema()
		{
			const Json patch = {{"type", "object"},
				{"properties",
					{{"name", {{"type", "string"}}}, {"folder", {{"type", "string"}}},
						{"program", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
						{"bank", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxBank}}}}},
				{"required", {"name", "program"}}};
			// folders: the folders that the bank lists even without patches (New Folder, reference manual p. 1111),
			// as paths with / between nested folders, as a patch's folder.
			const Json bank = {{"type", "object"},
				{"properties",
					{{"name", {{"type", "string"}}}, {"patches", {{"type", "array"}, {"items", patch}}},
						{"folders", {{"type", "array"}, {"items", {{"type", "string"}}}}}}},
				{"required", {"name", "patches"}}};
			return {{"type", "array"}, {"items", bank}};
		}

		// Bank Assignment (reference manual p. 1109): the bank, by its index, that MIDI channels "1" to "16" use.
		Json assignmentSchema()
		{
			Json channels = Json::object();
			for (int channel = 1; channel <= 16; ++channel)
				channels[std::to_string(channel)] = {{"type", "integer"}, {"minimum", 0}};
			return {{"type", "object"}, {"properties", std::move(channels)}, {"additionalProperties", false}};
		}

		// Device panels (reference manual pp. 1115-1117, MIDI Devices pp. 10-12): each a name, the MIDI channel it
		// sends on (1 to 16, 1 if left out), its size in dp (width and height, the general size 352 by 352 when left
		// out), the node it belongs to (node, its path; empty for the device itself), the picture that is its
		// background (MIDI Devices p. 12: bitmap, its name in the pictures' folder, with bitmapName, the name of the
		// file it came from) and its controls in their z-order, the first at the back. Each control a name, a kind
		// (knob, the
		// default, fader, dataEntry, switch, label or background), where it is on the panel (x, y, width and height
		// in dp, at the kind's own size when the size is left out; a control without a place is laid out in the
		// panel's flow of controls) and, unless it is a label, a background or a subpanel, the MIDI
		// controller it sends, with a range from min (0) to max (127) and the default value it starts at (min). A
		// switch sends only min and max, a label is only its name, and a background is its name and its color
		// (#rrggbb, the theme's when left out). Instead of a controller and a range of its own, a control can have a
		// parameter of the device (its name, and node, the path of the node that has it). A control of the kind
		// subpanel embeds the panel it names (panel), of a node below its own panel's, at its place, and has nothing
		// of its own but that: no controller, range, parameter or size.
		Json panelsSchema()
		{
			const Json value = {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}};
			const Json place = {{"type", "integer"}, {"minimum", 0}, {"maximum", 4096}};
			const Json control = {{"type", "object"},
				{"properties",
					{{"name", {{"type", "string"}}},
						{"kind",
							{{"type", "string"},
								{"enum", {"knob", "fader", "dataEntry", "switch", "label", "background", "subpanel"}}}},
						{"panel", {{"type", "string"}, {"minLength", 1}}}, {"controller", value}, {"min", value},
						{"max", value}, {"default", value}, {"parameter", {{"type", "string"}}},
						{"node", {{"type", "string"}}}, {"x", place}, {"y", place}, {"width", place}, {"height", place},
						{"color", {{"type", "string"}, {"pattern", "^#[0-9a-fA-F]{6}$"}, {"maxLength", 7}}}}},
				{"required", {"name"}}, {"additionalProperties", false}};
			// A panel's background picture (MIDI Devices p. 12): the name the picture has in their folder, which
			// midiDevice.importBitmap returns and midiDevice.bitmaps lists, and the name of the file it came from,
			// which the windows show. Neither is a path, and a picture that the folder no longer has shows as an
			// empty background.
			const Json panel = {{"type", "object"},
				{"properties",
					{{"name", {{"type", "string"}}}, {"node", {{"type", "string"}}},
						{"channel", {{"type", "integer"}, {"minimum", 1}, {"maximum", 16}}},
						{"width", {{"type", "integer"}, {"minimum", 1}, {"maximum", 4096}}},
						{"height", {{"type", "integer"}, {"minimum", 1}, {"maximum", 4096}}},
						{"bitmap", {{"type", "string"}, {"minLength", 1}, {"maxLength", 255}}},
						{"bitmapName", {{"type", "string"}, {"maxLength", 255}}},
						{"controls", {{"type", "array"}, {"items", control}}}}},
				{"required", {"name", "controls"}}, {"additionalProperties", false}};
			return {{"type", "array"}, {"items", panel}};
		}

		// Whether a node path lies below another one: not the same node, and every node below the device's own.
		bool isBelow(const std::string& path, const std::string& parent)
		{
			if (path.empty())
				return false;
			return parent.empty() || path.rfind(parent + "/", 0) == 0;
		}

		// What the schema can't say: panels and the controls of a panel have names of their own, by which
		// midiDevice.sendControl finds them, every control but a label, a background and a subpanel has a controller
		// or a parameter of the device, whose range it takes, a control's default lies within its range, and a
		// switch's default is its min or its max, the only values it sends. A subpanel embeds a panel of a node
		// below its own panel's, which assembles a panel of the panels of nodes and never lets one embed itself; it
		// shows that panel for one of the nodes that share its node's parameters, its own by default (MIDI Devices
		// pp. 19-20).
		void checkPanels(const Json& device, const std::string& deviceName)
		{
			static const Json none = Json::array();
			const auto found = device.find("panels");
			const Json& panels = found == device.end() ? none : *found;
			std::set<std::string> names;
			for (const Json& panel : panels)
			{
				const auto name = panel.at("name").get<std::string>();
				if (!names.insert(name).second)
					throw CommandError(std::string(deviceName).append(" has two panels ").append(name));
				// The picture is one of the folder's, named as midiDevice.importBitmap returns it, and its name is
				// the file it came from, which only a panel with a picture has.
				if (const auto bitmap = panel.find("bitmap");
					bitmap != panel.end() && !isBitmapFileName(bitmap->get<std::string>()))
					throw CommandError(std::string("the panel ")
							.append(name)
							.append(" of ")
							.append(deviceName)
							.append(" names a picture that isn't a plain file name: ")
							.append(bitmap->get<std::string>()));
				if (panel.contains("bitmapName") && !panel.contains("bitmap"))
					throw CommandError(std::string("the panel ")
							.append(name)
							.append(" of ")
							.append(deviceName)
							.append(" has a picture's name but no picture"));
				std::set<std::string> controls;
				for (const Json& control : panel.at("controls"))
				{
					const auto controlName = control.at("name").get<std::string>();
					if (!controls.insert(controlName).second)
						throw CommandError(std::string("the panel ")
								.append(name)
								.append(" of ")
								.append(deviceName)
								.append(" has two controls ")
								.append(controlName));
					const auto kind = control.value("kind", std::string("knob"));
					const bool graphic = kind == "label" || kind == "background";
					const bool embedded = kind == "subpanel";
					const bool assigned = control.contains("parameter");
					if (embedded)
					{
						const std::string title = std::string("the subpanel ")
													  .append(controlName)
													  .append(" of the panel ")
													  .append(name)
													  .append(" of ")
													  .append(deviceName);
						if (control.contains("controller") || control.contains("min") || control.contains("max") ||
							control.contains("default") || assigned || control.contains("color") ||
							control.contains("width") || control.contains("height"))
							throw CommandError(title + " is only the panel it embeds and its place");
						if (!control.contains("panel"))
							throw CommandError(title + " needs the panel that it embeds");
						continue; // the panel it embeds, once all of them are known
					}
					if (control.contains("panel"))
						throw CommandError(std::string("the control ")
								.append(controlName)
								.append(" of the panel ")
								.append(name)
								.append(" of ")
								.append(deviceName)
								.append(" names a panel, which only a subpanel embeds"));
					if (assigned &&
						(graphic || control.contains("controller") || control.contains("min") ||
							control.contains("max") || control.contains("default")))
						throw CommandError(std::string("the control ")
								.append(controlName)
								.append(" of ")
								.append(name)
								.append(" of ")
								.append(deviceName)
								.append(" can't have a parameter and a range of its own"));
					if (!assigned && control.contains("controller") == graphic)
						throw CommandError(std::string(graphic ? "the " : "the control ")
								.append(kind)
								.append(" ")
								.append(controlName)
								.append(" of ")
								.append(name)
								.append(" of ")
								.append(deviceName)
								.append(graphic ? " can't have a controller" : " needs a controller"));
					const int min = control.value("min", 0);
					const int max = control.value("max", 127);
					const int start = control.value("default", min);
					if (min > max || start < min || start > max)
						throw CommandError(std::string("the control ")
								.append(controlName)
								.append(" of ")
								.append(name)
								.append(" of ")
								.append(deviceName)
								.append(" needs min <= default <= max"));
					if (kind == "switch" && start != min && start != max)
						throw CommandError(std::string("the switch ")
								.append(controlName)
								.append(" of ")
								.append(name)
								.append(" of ")
								.append(deviceName)
								.append(" needs its min or its max as its default"));
				}
			}
			// The panel of each subpanel is one of them, of a node below its own panel's.
			const auto byName = [&panels](const std::string& wanted) -> const Json*
			{
				const auto found = std::find_if(
					panels.begin(), panels.end(), [&wanted](const Json& panel) { return panel.at("name") == wanted; });
				return found == panels.end() ? nullptr : &*found;
			};
			for (const Json& panel : panels)
			{
				const auto node = panel.value("node", std::string());
				for (const Json& control : panel.at("controls"))
				{
					if (control.value("kind", std::string("knob")) != "subpanel")
						continue;
					const auto embedded = control.at("panel").get<std::string>();
					const std::string title = std::string("the subpanel ")
												  .append(control.at("name").get<std::string>())
												  .append(" of the panel ")
												  .append(panel.at("name").get<std::string>())
												  .append(" of ")
												  .append(deviceName);
					const Json* target = byName(embedded);
					if (target == nullptr)
					{
						std::string problem = title;
						problem.append(" embeds the panel ")
							.append(embedded)
							.append(", which ")
							.append(deviceName)
							.append(" doesn't have");
						throw CommandError(problem);
					}
					const auto targetNode = target->value("node", std::string());
					if (!isBelow(targetNode, node))
					{
						std::string problem = title;
						problem.append(" embeds the panel ").append(embedded);
						if (targetNode.empty())
							problem.append(" of the device itself");
						else
							problem.append(" of node ").append(targetNode);
						problem.append(", which is not below the panel's node ");
						if (node.empty())
							problem.append("of the device itself");
						else
							problem.append(node);
						throw CommandError(problem);
					}
					// The node whose view of it the subpanel shows: the panel's own, or one that shares that
					// node's parameters, and below this panel's node too.
					const auto shown = control.find("node");
					if (shown == control.end())
						continue;
					const auto shownNode = shown->get<std::string>();
					if (!deviceHasNode(device, shownNode))
						throw CommandError(std::string(deviceName).append(" has no node ").append(shownNode));
					if (!panelShownFor(device, *target, shownNode))
					{
						std::string problem = title;
						problem.append(" embeds the panel ")
							.append(embedded)
							.append(", whose node ")
							.append(targetNode)
							.append(" is not shared with node ")
							.append(shownNode);
						throw CommandError(problem);
					}
					if (!isBelow(shownNode, node))
					{
						std::string problem = title;
						problem.append(" embeds the panel ").append(embedded).append(" of node ").append(shownNode);
						problem.append(", which is not below the panel's node ");
						if (node.empty())
							problem.append("of the device itself");
						else
							problem.append(node);
						throw CommandError(problem);
					}
				}
			}
		}

		// Export Setup and Import Setup (reference manual pp. 1110, 1115): MIDI devices in an XML file of GNUbase's,
		// <MidiDevices> with a <Device name> each, its <Bank name>s with their <Patch name program bank folder>s and
		// <Folder name>s, its <BankAssignment channel bank>s, its <Panel name node channel width height>s with their
		// <Control name kind panel controller min max default parameter node x y width height color>s, and its
		// <ControllerName kind number name>s. Programs and banks count from 0, as in midi.devices; the panel's size and
		// the controls' places count in dp from the panel's top left corner. Its structure (deviceparameters.h) is its
		// <Node path channel sameAs>s with their <Variable name value>s and <Parameter name controller sysex min max
		// default>s with a <Value name formula> each, its <SysexMessage name bytes checksum checksumFrom>s, bytes in
		// hexadecimal, with a <Value name byte bits bitsPerByte bitOffset lowFirst> each, and its <Snapshot name
		// folder node>s with a <ParameterValue node name value> and a <ControlValue panel name value> each.

		// The entries of an object that aren't lists or objects themselves, as attributes.
		void writeAttributes(pugi::xml_node node, const Json& object)
		{
			for (const auto& [key, value] : object.items())
				if (value.is_string())
					node.append_attribute(key.c_str()) = value.get<std::string>().c_str();
				else if (value.is_boolean())
					node.append_attribute(key.c_str()) = value.get<bool>();
				else if (value.is_number())
					node.append_attribute(key.c_str()) = value.get<int>();
		}

		// A snapshot's values, {group: {name: value}}, as elements with the group's name in the attribute key.
		void writeValues(pugi::xml_node snapshot, const char* element, const char* key, const Json& groups)
		{
			for (const auto& [group, values] : groups.items())
				for (const auto& [name, value] : values.items())
				{
					pugi::xml_node node = snapshot.append_child(element);
					node.append_attribute(key) = group.c_str();
					node.append_attribute("name") = name.c_str();
					node.append_attribute("value") = value.get<int>();
				}
		}

		void writeStructure(pugi::xml_node to, const Json& device)
		{
			for (const Json& node : device.value("nodes", Json::array()))
			{
				pugi::xml_node nodeElement = to.append_child("Node");
				writeAttributes(nodeElement, node);
				const Json variables = node.value("variables", Json::object());
				for (const auto& [name, value] : variables.items())
					writeAttributes(nodeElement.append_child("Variable"), {{"name", name}, {"value", value}});
				for (const Json& parameter : node.value("parameters", Json::array()))
				{
					pugi::xml_node parameterElement = nodeElement.append_child("Parameter");
					writeAttributes(parameterElement, parameter);
					const Json values = parameter.value("values", Json::object());
					for (const auto& [name, formula] : values.items())
						writeAttributes(parameterElement.append_child("Value"), {{"name", name}, {"formula", formula}});
				}
			}
			for (const Json& message : device.value("sysexMessages", Json::array()))
			{
				pugi::xml_node messageElement = to.append_child("SysexMessage");
				writeAttributes(messageElement, message);
				std::ostringstream bytes;
				bytes << std::hex << std::uppercase << std::setfill('0');
				for (const Json& byte : message.at("bytes"))
					bytes << (bytes.tellp() > 0 ? " " : "") << std::setw(2) << byte.get<int>();
				messageElement.append_attribute("bytes") = bytes.str().c_str();
				for (const Json& value : message.value("values", Json::array()))
					writeAttributes(messageElement.append_child("Value"), value);
			}
			for (const Json& snapshot : device.value("snapshots", Json::array()))
			{
				const pugi::xml_node snapshotElement = to.append_child("Snapshot");
				writeAttributes(snapshotElement, snapshot);
				writeValues(snapshotElement, "ParameterValue", "node", snapshot.value("parameters", Json::object()));
				writeValues(snapshotElement, "ControlValue", "panel", snapshot.value("controls", Json::object()));
			}
		}

		std::string writeSetup(const Json& devices, const std::filesystem::path& bitmapFolder)
		{
			pugi::xml_document document;
			pugi::xml_node root = document.append_child("MidiDevices");
			for (const auto& [name, device] : devices.items())
			{
				pugi::xml_node node = root.append_child("Device");
				node.append_attribute("name") = name.c_str();
				for (const Json& bank : device.at("banks"))
				{
					pugi::xml_node bankNode = node.append_child("Bank");
					bankNode.append_attribute("name") = bank.at("name").get<std::string>().c_str();
					for (const Json& patch : bank.at("patches"))
					{
						pugi::xml_node patchNode = bankNode.append_child("Patch");
						patchNode.append_attribute("name") = patch.at("name").get<std::string>().c_str();
						patchNode.append_attribute("program") = patch.at("program").get<int>();
						if (patch.contains("bank"))
							patchNode.append_attribute("bank") = patch.at("bank").get<int>();
						if (patch.contains("folder"))
							patchNode.append_attribute("folder") = patch.at("folder").get<std::string>().c_str();
					}
					for (const Json& folder : bank.value("folders", Json::array()))
						bankNode.append_child("Folder").append_attribute("name") = folder.get<std::string>().c_str();
				}
				const Json assignment = device.value("bankAssignment", Json::object());
				for (const auto& [channel, bank] : assignment.items())
				{
					pugi::xml_node assigned = node.append_child("BankAssignment");
					assigned.append_attribute("channel") = channel.c_str();
					assigned.append_attribute("bank") = bank.get<int>();
				}
				const Json controllerNames = device.value("controllerNames", Json::object());
				for (const char* kind : g_controllerNameKinds)
				{
					const Json byNumber = controllerNames.value(kind, Json::object());
					for (const auto& [number, controllerName] : byNumber.items())
					{
						pugi::xml_node named = node.append_child("ControllerName");
						named.append_attribute("kind") = kind;
						named.append_attribute("number") = number.c_str();
						named.append_attribute("name") = controllerName.get<std::string>().c_str();
					}
				}
				for (const Json& panel : device.value("panels", Json::array()))
				{
					pugi::xml_node panelNode = node.append_child("Panel");
					panelNode.append_attribute("name") = panel.at("name").get<std::string>().c_str();
					if (panel.contains("node"))
						panelNode.append_attribute("node") = panel.at("node").get<std::string>().c_str();
					if (panel.contains("channel"))
						panelNode.append_attribute("channel") = panel.at("channel").get<int>();
					for (const char* key : {"width", "height"})
						if (panel.contains(key))
							panelNode.append_attribute(key) = panel.at(key).get<int>();
					// The picture that is the panel's background (MIDI Devices p. 12), by its name in the pictures'
					// folder, and the name of the file it came from.
					for (const char* key : {"bitmap", "bitmapName"})
						if (panel.contains(key))
							panelNode.append_attribute(key) = panel.at(key).get<std::string>().c_str();
					for (const Json& control : panel.at("controls"))
						writeAttributes(panelNode.append_child("Control"), control);
				}
				writeStructure(node, device);
			}
			// The pictures that the panels use as their background (MIDI Devices p. 12), each once, as its bytes in
			// base64, so that a setup file carries them to another computer. One that the folder doesn't have is
			// left out: its panel shows an empty background there anyway.
			std::set<std::string> pictures;
			for (const auto& [name, device] : devices.items())
				for (const Json& panel : device.value("panels", Json::array()))
					if (const auto bitmap = panel.find("bitmap"); bitmap != panel.end())
						pictures.insert(bitmap->get<std::string>());
			for (const std::string& file : pictures)
			{
				const std::optional<std::vector<uint8_t>> bytes = readBitmap(bitmapFolder, file);
				if (!bytes.has_value())
					continue;
				pugi::xml_node picture = root.append_child("Bitmap");
				picture.append_attribute("file") = file.c_str();
				picture.text().set(toBase64(*bytes).c_str());
			}
			std::ostringstream text;
			document.save(text, "\t", pugi::format_default, pugi::encoding_utf8);
			return text.str();
		}

		// An attribute's whole number into to[key], if the element has it; subject names it in the error, e.g. "the
		// program of patch P of A".
		void readNumber(
			Json& to, const std::string& key, const pugi::xml_attribute& attribute, const std::string& subject)
		{
			if (!attribute)
				return;
			const std::string_view text = attribute.value();
			long long number = 0;
			const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
			if (error != std::errc() || end != text.data() + text.size())
				throw CommandError(subject + ", " + std::string(text) + ", isn't a whole number");
			to[key] = number;
		}

		// The attributes with these names, if the element has them, as strings into to.
		void readStrings(Json& to, const pugi::xml_node& node, std::initializer_list<const char*> keys)
		{
			for (const char* key : keys)
				if (const pugi::xml_attribute attribute = node.attribute(key))
					to[key] = attribute.value();
		}

		// The same as whole numbers; of names the element in errors.
		void readNumbers(
			Json& to, const pugi::xml_node& node, std::initializer_list<const char*> keys, const std::string& of)
		{
			for (const char* key : keys)
				readNumber(to, key, node.attribute(key), std::string("the ").append(key).append(of));
		}

		// What writeStructure wrote, into the device; the schema checks what is missing or out of range.
		void readStructure(const pugi::xml_node& from, const std::string& name, Json& device)
		{
			const std::string of = " of " + name;
			for (const pugi::xml_node element : from.children("Node"))
			{
				Json node = Json::object();
				readStrings(node, element, {"path", "sameAs"});
				readNumbers(node, element, {"channel"}, of);
				for (const pugi::xml_node variable : element.children("Variable"))
					readNumber(node["variables"], variable.attribute("name").value(), variable.attribute("value"),
						"a variable" + of);
				for (const pugi::xml_node each : element.children("Parameter"))
				{
					Json parameter = Json::object();
					readStrings(parameter, each, {"name", "sysex"});
					readNumbers(parameter, each, {"controller", "min", "max", "default"}, " of a parameter" + of);
					for (const pugi::xml_node value : each.children("Value"))
						parameter["values"][value.attribute("name").value()] = value.attribute("formula").value();
					node["parameters"].push_back(std::move(parameter));
				}
				device["nodes"].push_back(std::move(node));
			}
			for (const pugi::xml_node element : from.children("SysexMessage"))
			{
				Json message = {{"bytes", Json::array()}};
				readStrings(message, element, {"name", "checksum"});
				readNumbers(message, element, {"checksumFrom"}, " of a SysEx message" + of);
				std::istringstream bytes(element.attribute("bytes").value());
				bytes >> std::hex;
				for (int byte = 0; bytes >> byte;)
					message["bytes"].push_back(byte);
				if (!bytes.eof())
					throw CommandError("the bytes of a SysEx message" + of + " aren't hexadecimal numbers");
				for (const pugi::xml_node each : element.children("Value"))
				{
					Json value = Json::object();
					readStrings(value, each, {"name"});
					readNumbers(value, each, {"byte", "bits", "bitsPerByte", "bitOffset"}, " of a SysEx value" + of);
					if (const pugi::xml_attribute lowFirst = each.attribute("lowFirst"))
						value["lowFirst"] = lowFirst.as_bool();
					message["values"].push_back(std::move(value));
				}
				device["sysexMessages"].push_back(std::move(message));
			}
			for (const pugi::xml_node element : from.children("Snapshot"))
			{
				Json snapshot = Json::object();
				readStrings(snapshot, element, {"name", "folder", "node"});
				for (const pugi::xml_node each : element.children("ParameterValue"))
					readNumber(snapshot["parameters"][each.attribute("node").value()], each.attribute("name").value(),
						each.attribute("value"), "a snapshot's value" + of);
				for (const pugi::xml_node each : element.children("ControlValue"))
					readNumber(snapshot["controls"][each.attribute("panel").value()], each.attribute("name").value(),
						each.attribute("value"), "a snapshot's value" + of);
				device["snapshots"].push_back(std::move(snapshot));
			}
		}

		// A setup file's devices, as midiDevice.set takes them, and the pictures that their panels use.
		struct Setup
		{
			Json devices;
			std::map<std::string, std::vector<uint8_t>> pictures; // by their name in the pictures' folder
		};

		// The devices of a setup file, in its order, as midiDevice.set takes them: {name, banks, bankAssignment},
		// with the pictures that the panels of those devices use as their background (MIDI Devices p. 12).
		Setup readSetup(const std::string& path)
		{
			std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
			if (!in)
				throw CommandError("can't open " + path);
			const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
			pugi::xml_document document;
			const pugi::xml_node root =
				document.load_string(text.c_str()) ? document.child("MidiDevices") : pugi::xml_node();
			if (!root)
				throw CommandError(path + " isn't a MIDI device setup");
			Json devices = Json::array();
			Json byName = Json::object();
			// The pictures, each checked as midiDevice.importBitmap checks one before it copies it in.
			std::map<std::string, std::vector<uint8_t>> pictures;
			for (const pugi::xml_node picture : root.children("Bitmap"))
			{
				const std::string file = picture.attribute("file").value();
				if (!isBitmapFileName(file))
					throw CommandError("a picture of the setup isn't named by a plain file name: " + file);
				const std::optional<std::vector<uint8_t>> bytes = fromBase64(picture.text().get());
				if (!bytes.has_value())
					throw CommandError("the picture " + file + " of the setup isn't base64");
				const std::optional<Picture> read = readPicture(*bytes);
				if (!read.has_value())
					throw CommandError("the picture " + file +
						" of the setup isn't a PNG or BMP picture that "
						"Kuhbeat reads, or is too large");
				if (pictureFileName(*bytes, *read) != file)
					throw CommandError("the picture " + file +
						" of the setup doesn't have the name that its bytes "
						"give it");
				pictures.emplace(file, *bytes);
			}
			for (const pugi::xml_node node : root.children("Device"))
			{
				const std::string name = node.attribute("name").value();
				if (name.empty())
					throw CommandError("a MIDI device in the setup has no name");
				if (byName.contains(name))
					throw CommandError("the setup has the MIDI device " + name + " twice");
				Json banks = Json::array();
				for (const pugi::xml_node bankNode : node.children("Bank"))
				{
					Json patches = Json::array();
					for (const pugi::xml_node patchNode : bankNode.children("Patch"))
					{
						Json patch = {{"name", patchNode.attribute("name").value()}};
						const std::string of = " of patch " + patch.at("name").get<std::string>() + " of " + name;
						readNumber(patch, "program", patchNode.attribute("program"), "the program" + of);
						readNumber(patch, "bank", patchNode.attribute("bank"), "the bank" + of);
						if (const pugi::xml_attribute folder = patchNode.attribute("folder"))
							patch["folder"] = folder.value();
						patches.push_back(std::move(patch));
					}
					Json bank = {{"name", bankNode.attribute("name").value()}, {"patches", std::move(patches)}};
					for (const pugi::xml_node folder : bankNode.children("Folder"))
						bank["folders"].push_back(folder.attribute("name").value());
					banks.push_back(std::move(bank));
				}
				Json device = {{"banks", std::move(banks)}};
				Json assignment = Json::object();
				for (const pugi::xml_node assigned : node.children("BankAssignment"))
				{
					const std::string channel = assigned.attribute("channel").value();
					readNumber(assignment, channel, assigned.attribute("bank"),
						std::string("the bank of MIDI channel ").append(channel).append(" of ").append(name));
				}
				if (!assignment.empty())
					device["bankAssignment"] = std::move(assignment);
				for (const pugi::xml_node named : node.children("ControllerName"))
				{
					const std::string kind = named.attribute("kind").value();
					Json number;
					readNumber(
						number, "number", named.attribute("number"), "the number of a controller name of " + name);
					if (number.empty() || kind.empty() || number.at("number").get<long long>() < 0 ||
						number.at("number").get<long long>() > maxControllerNumber(kind))
						throw CommandError("a controller name of " + name + " needs a kind and a number in its range");
					device["controllerNames"][kind][std::to_string(number.at("number").get<long long>())] =
						named.attribute("name").value();
				}
				for (const pugi::xml_node panelNode : node.children("Panel"))
				{
					Json panel = {{"name", panelNode.attribute("name").value()}, {"controls", Json::array()}};
					const std::string of = " of panel " + panel.at("name").get<std::string>() + " of " + name;
					readStrings(panel, panelNode, {"node", "bitmap", "bitmapName"});
					readNumber(panel, "channel", panelNode.attribute("channel"), "the channel" + of);
					for (const char* key : {"width", "height"})
						readNumber(panel, key, panelNode.attribute(key), std::string("the ") + key + of);
					for (const pugi::xml_node controlNode : panelNode.children("Control"))
					{
						Json control = {{"name", controlNode.attribute("name").value()}};
						readStrings(control, controlNode, {"kind", "color", "panel", "parameter", "node"});
						readNumbers(control, controlNode,
							{"controller", "min", "max", "default", "x", "y", "width", "height"},
							" of control " + control.at("name").get<std::string>() + of);
						panel["controls"].push_back(std::move(control));
					}
					device["panels"].push_back(std::move(panel));
				}
				readStructure(node, name, device);
				byName[name] = device;
				device["name"] = name;
				devices.push_back(std::move(device));
			}
			if (const std::string wrong = validate(byName, devicesSchema(), "the setup's MIDI devices"); !wrong.empty())
				throw CommandError(wrong);
			for (const auto& [name, device] : byName.items())
			{
				const Json assignment = device.value("bankAssignment", Json::object());
				for (const auto& [channel, bank] : assignment.items())
					if (bank.get<size_t>() >= device.at("banks").size())
						throw CommandError(std::string("MIDI channel ")
								.append(channel)
								.append(" of ")
								.append(name)
								.append(" is assigned a bank it doesn't have"));
				checkPanels(device, name);
				checkDeviceParameters(device, name);
			}
			return {std::move(devices), std::move(pictures)};
		}
	}

	std::map<std::string, std::string> deviceOutputs(const Json& devices)
	{
		std::map<std::string, std::string> outputs;
		for (const auto& [name, device] : devices.items())
			if (std::string output = device.value("output", std::string()); !output.empty())
				outputs.emplace(name, std::move(output));
		return outputs;
	}

	Json devicesSchema()
	{
		return {{"type", "object"},
			{"additionalProperties",
				{{"type", "object"},
					{"properties",
						{{"banks", banksSchema()}, {"bankAssignment", assignmentSchema()},
							{"output", {{"type", "string"}}}, {"panels", panelsSchema()},
							{"controllerNames", controllerNamesSchema()}, {"nodes", deviceNodesSchema()},
							{"sysexMessages", sysexMessagesSchema()}, {"snapshots", deviceSnapshotsSchema()}}},
					{"required", {"banks"}}}}};
	}

	void registerDeviceCommands(Engine& engine)
	{
		// A device as commands take and return it: as in midi.devices, with its name.
		Json device = devicesSchema().at("additionalProperties");
		device["properties"]["name"] = {{"type", "string"}};
		device["required"].push_back("name");
		Json installSchema = nameSchema();
		installSchema["properties"]["template"] = {{"type", "string"}, {"enum", {"empty", "gm"}}};
		engine.registerCommand(
			{"midiDevice.install", 1,
				"Installs a MIDI device (reference manual pp. 1109-1114): a representation of an external "
				"instrument with its patches by name, which a MIDI track's channel names (channel.set device) to "
				"choose its program and bank by patch. name must be new. template gm gives it General MIDI's 128 "
				"programs in the bank GM, in folders by family; empty (the default) gives it no banks, for patches "
				"of its own. Devices are the user setting midi.devices, where settings.set edits their banks and "
				"patches. Returns the device.",
				installSchema, {{"type", "object"}, {"properties", {{"device", device}}}, {"required", {"device"}}},
				false},
			[&engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto name = parameters.at("name").get<std::string>();
				if (name.empty())
					throw CommandError("a MIDI device needs a name");
				const Json banks = parameters.value("template", "empty") == "gm" ? gmBanks() : Json::array();
				engine.modifySetting(context, "midi.devices",
					[&](const Json& value)
					{
						if (value.contains(name))
							throw CommandError("there is already a MIDI device " + name);
						Json changed = value;
						changed[name] = {{"banks", banks}};
						return changed;
					});
				return Json{{"device", {{"name", name}, {"banks", banks}}}};
			});
		Json editSchema = device;
		editSchema["additionalProperties"] = false;
		engine.registerCommand(
			{"midiDevice.set", 1,
				"Replaces an installed MIDI device's patch banks (reference manual pp. 1111-1114). Each bank has a "
				"name, patches and optional folders; each patch has a name, program (0 to 127), optional bank (0 to "
				"16383) and folder, a path with / between nested folders. folders lists folders that the bank keeps "
				"even while no patch is in them (New Folder). "
				"bankAssignment, the Bank Assignment (p. 1109), replaces the bank that MIDI channels use, by index "
				"in banks, keyed by the channel's number from \"1\" to \"16\": the program selector of a MIDI track "
				"on such a channel (Any is 1) offers only that bank's patches. Without it the device keeps its "
				"assignment by index and drops indices past the last bank, so a caller that removes a bank passes the "
				"shifted assignment. output is the MIDI output port the device is connected to (p. 1113), its key as "
				"channel.set midiPort takes it (backend/out/id), empty for none, kept when left out: a MIDI track that "
				"names the device and plays to neither an instrument nor a port of its own plays there. "
				"panels, the device panels (pp. 1115-1117), replaces them, kept when left out: each a unique name, "
				"the MIDI channel it sends on (1 to 16, 1 if left out), its size in dp (width and height, 352 by 352 "
				"when left out), the node it belongs to (node, the path of a node of the device; empty for the "
				"device itself) and its controls in their z-order, the first at the back; each a unique name, a kind "
				"(knob, the default, fader, dataEntry, switch, label, background or subpanel), where it is on the "
				"panel (x, y, "
				"width and height in dp from its top left corner, at the kind's own size when the size is left out; "
				"a control without a place is laid out in the panel's flow of controls), the "
				"MIDI controller it sends (0 to 127) unless it is a label, a background or a subpanel, a range from "
				"min (0) to "
				"max (127) and a default (min) within it, a switch's its min or its max; a label is only its name, "
				"and a background is its name and its color (#rrggbb, the theme's when left out). "
				"A subpanel is the panel it embeds (panel), at its place and that panel's size, and has no "
				"controller, range, parameter or size of its own: it embeds a panel of a node below its own "
				"panel's, which assembles a panel of the panels of nodes. node, the node whose view of that panel "
				"it shows, is the panel's own or one that shares that node's parameters, so that a panel of one "
				"identical channel is embedded once per channel; below the panel's node too. "
				"Instead of a controller and a range, a control can have a parameter of the device: its name, and "
				"node, "
				"the path of its node; controls with the same one move together. "
				"midiDevice.sendControl sends a control's value and "
				"midiDevice.panelValues returns the values. "
				"nodes, the device's structure, replaces it, kept when left out as sysexMessages and snapshots are: "
				"each node has a path (/ between nested nodes, whose parents are nodes too; empty for the device "
				"itself), a MIDI channel (1 to 16, its parent's or 1 if left out), variables (whole numbers by name, "
				"which count for the nodes below it too) and parameters, or sameAs, the path of the node whose "
				"parameters it shares, with variables of its own. A parameter has a name, a range from min (0) to max "
				"(127), a default (min), and either the controller it sends or sysex, the name of a SysEx message, "
				"with values, a formula for each of the message's values: whole numbers, variables, channel, "
				"parameters of the node by name and x, the parameter's own value, with +, -, * and parentheses. "
				"Without a formula the last value is x and the others are 0. "
				"sysexMessages: each a unique name, its bytes from 240 (F0) to 247 (F7), at most 32, checksum roland "
				"for Roland's, in the last byte before F7, over the bytes from checksumFrom (5) on, and values, the "
				"bits that parameters set: each a name, the byte with its lowest bits, how many bits it has (7) and "
				"how many of them go into a byte (bitsPerByte, 7), the higher ones into the bytes before, or after "
				"with lowFirst, and bitOffset, the lowest bit it uses in each byte (0). "
				"midiDevice.setParameter sends a parameter's value. "
				"snapshots: values of the device's parameters and controls by name, as midiDevice.storeSnapshot keeps "
				"them, each with a name, an optional folder (a path with / between nested folders, as a patch's "
				"folder; without it the top level), and an optional node, its parameters and controls; a folder and "
				"name together are unique, so the same name can be in different folders. "
				"controllerNames replaces the device's names of MIDI controllers (docs/features/controller-names.md, "
				"midiController.setName), kept when left out. "
				"Edits only this device in the user setting midi.devices, "
				"announces settings.changed, and returns the device. Tracks keep their selected program and bank.",
				editSchema, {{"type", "object"}, {"properties", {{"device", device}}}, {"required", {"device"}}},
				false},
			[&engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto name = parameters.at("name").get<std::string>();
				const Json& banks = parameters.at("banks");
				if (parameters.contains("bankAssignment"))
					for (const auto& [channel, bank] : parameters.at("bankAssignment").items())
						if (bank.get<size_t>() >= banks.size())
							throw CommandError(
								"MIDI channel " + channel + " is assigned a bank the device doesn't have");
				Json device;
				engine.modifySetting(context, "midi.devices",
					[&](const Json& value)
					{
						if (!value.contains(name))
							throw CommandError("there is no MIDI device " + name);
						Json changed = value;
						device = value.at(name);
						device["banks"] = banks;
						Json assignment =
							parameters.value("bankAssignment", device.value("bankAssignment", Json::object()));
						for (auto channel = assignment.begin(); channel != assignment.end();)
							channel =
								channel->get<size_t>() < banks.size() ? std::next(channel) : assignment.erase(channel);
						device.erase("bankAssignment");
						if (!assignment.empty())
							device["bankAssignment"] = std::move(assignment);
						if (parameters.contains("output"))
							device["output"] = parameters.at("output");
						if (device.value("output", std::string()).empty())
							device.erase("output");
						bool changedParts = false;
						for (const char* part : {"panels", "nodes", "sysexMessages", "snapshots"})
						{
							if (parameters.contains(part))
							{
								device[part] = parameters.at(part);
								changedParts = true;
							}
							if (device.value(part, Json::array()).empty())
								device.erase(part);
						}
						if (changedParts) // else they are as they were, which other changes needn't mend
						{
							checkPanels(device, name);
							checkDeviceParameters(device, name);
						}
						if (parameters.contains("controllerNames"))
							device["controllerNames"] = parameters.at("controllerNames");
						if (device.value("controllerNames", Json::object()).empty())
							device.erase("controllerNames");
						changed[name] = device;
						return changed;
					});
				device["name"] = name;
				return Json{{"device", std::move(device)}};
			});
		const Json pathSchema = {{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}}},
			{"required", {"path"}}, {"additionalProperties", false}};
		const Json devicesResult = {{"type", "object"},
			{"properties", {{"devices", {{"type", "array"}, {"items", device}}}}}, {"required", {"devices"}}};
		engine.registerCommand(
			{"midiDevice.export", 1,
				"Export Setup (reference manual p. 1110): writes every installed MIDI device, with its banks, patches, "
				"Bank Assignment, panels, structure and snapshots, into a MIDI device setup file at path, XML that "
				"midiDevice.readSetup and "
				"midiDevice.import read. The pictures that the panels use as their background go into it too, each "
				"once, "
				"as its bytes in base64 (MIDI Devices p. 12).",
				pathSchema, Json::object(), true, false, true},
			[&engine](CommandContext& context)
			{
				const std::string path = context.parameters().at("path").get<std::string>();
				const std::filesystem::path folder = bitmapsDirectory(engine.settingsDirectory());
				std::ofstream out(std::filesystem::u8path(path), std::ios::binary | std::ios::trunc);
				out << writeSetup(context.call("settings.get", {{"key", "midi.devices"}}).at("value"), folder);
				out.close();
				if (!out)
					throw CommandError("can't write " + path);
				return Json::object();
			});
		engine.registerCommand(
			{"midiDevice.readSetup", 1,
				"Reads a MIDI device setup file (midiDevice.export) at path and returns its devices in the file's "
				"order, as midiDevice.set takes them, without installing any: for the choice of devices that Import "
				"Setup offers (reference manual p. 1115). Its pictures are read and checked too, but nothing is "
				"written.",
				pathSchema, devicesResult, true},
			[](CommandContext& context)
			{ return Json{{"devices", readSetup(context.parameters().at("path").get<std::string>()).devices}}; });
		Json importSchema = pathSchema;
		importSchema["properties"]["devices"] = {{"type", "array"}, {"items", {{"type", "string"}}}};
		engine.registerCommand(
			{"midiDevice.import", 1,
				"Import Setup (reference manual p. 1115): installs MIDI devices from a setup file at path "
				"(midiDevice.export), those named in devices or else all of them. A name that is already installed "
				"or that the file doesn't have installs none. The pictures that the panels of the devices it "
				"installs use as their background go into the pictures' folder, after those checks, each under the "
				"name that its bytes have (MIDI Devices p. 12), and the pictures of the devices that it doesn't "
				"install stay out. Returns the devices installed.",
				importSchema, devicesResult, false},
			[&engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Setup read = readSetup(parameters.at("path").get<std::string>());
				Json chosen = parameters.contains("devices") ? Json::array() : read.devices;
				for (const Json& name : parameters.value("devices", Json::array()))
				{
					const auto found = std::find_if(read.devices.begin(), read.devices.end(),
						[&name](const Json& each) { return each.at("name") == name; });
					if (found == read.devices.end())
						throw CommandError("the setup has no MIDI device " + name.get<std::string>());
					chosen.push_back(*found);
				}
				// The pictures that the panels of the chosen devices use, of those that the setup brings.
				std::set<std::string> used;
				for (const Json& each : chosen)
					for (const Json& panel : each.value("panels", Json::array()))
						if (const auto bitmap = panel.find("bitmap"); bitmap != panel.end())
							used.insert(bitmap->get<std::string>());
				// Their pictures go into the pictures' folder, each under the name that its bytes have, unless the
				// folder has it already (MIDI Devices p. 12). The folder is asked for before any device is
				// installed, so that a setup whose pictures can't be kept installs none of its devices.
				const std::filesystem::path folder = bitmapsDirectory(engine.settingsDirectory());
				const bool storesPictures = std::any_of(used.begin(), used.end(),
					[&read](const std::string& file) { return read.pictures.count(file) > 0; });
				if (storesPictures && (folder.empty() || engine.settingsDirectory().empty()))
					throw CommandError("there is no settings folder to keep the pictures of the setup in");
				engine.modifySetting(context, "midi.devices",
					[&chosen](const Json& value)
					{
						Json changed = value;
						for (Json each : chosen)
						{
							const auto name = each.at("name").get<std::string>();
							if (changed.contains(name))
								throw CommandError("there is already a MIDI device " + name);
							each.erase("name");
							changed[name] = std::move(each);
						}
						return changed;
					});
				for (const std::string& file : used)
				{
					const auto picture = read.pictures.find(file);
					if (picture == read.pictures.end())
						continue; // the folder keeps it already, or the setup never had it
					storeBitmap(folder, file, picture->second);
				}
				return Json{{"devices", std::move(chosen)}};
			});
		engine.registerCommand({"midiDevice.remove", 1,
								   "Removes an installed MIDI device (midiDevice.install) by name. Tracks that name it "
								   "keep their program and bank.",
								   nameSchema(), Json::object(), false},
			[&engine](CommandContext& context)
			{
				const auto name = context.parameters().at("name").get<std::string>();
				engine.modifySetting(context, "midi.devices",
					[&](const Json& value)
					{
						if (!value.contains(name))
							throw CommandError("there is no MIDI device " + name);
						Json changed = value;
						changed.erase(name);
						return changed;
					});
				return Json::object();
			});
		// The pictures that the panels use as their background (MIDI Devices p. 12): they live in a folder beside the
		// user settings, each under the name that its bytes have, so that a panel points at a name and not at a file
		// where the user had it.
		const Json pictureResult = {{"type", "object"},
			{"properties", {{"file", {{"type", "string"}}}, {"name", {{"type", "string"}}}}},
			{"required", {"file", "name"}}};
		engine.registerCommand(
			{"midiDevice.importBitmap", 1,
				"Imports a picture for the background of a device panel (MIDI Devices p. 12): copies the PNG or BMP at "
				"path into the pictures' folder beside the user settings, under the name that its bytes have, and "
				"returns file, that name, which the panel's bitmap takes, and name, the file's own name, which its "
				"bitmapName takes. The same picture is kept once, and no picture overwrites another. A file that "
				"Kuhbeat doesn't read as a picture, that is larger than 4 MiB or whose side is beyond 8192 pixels is "
				"refused, and nothing is copied.",
				pathSchema, pictureResult, false},
			[&engine](CommandContext& context)
			{
				const std::string path = context.parameters().at("path").get<std::string>();
				if (engine.settingsDirectory().empty())
					throw CommandError("there is no settings folder to keep the pictures of the MIDI device panels in");
				std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
				if (!in)
					throw CommandError("can't read " + path);
				const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
				if (bytes.size() > g_maxBitmapBytes)
					throw CommandError(path + " is larger than a panel's picture may be, 4 MiB");
				const std::optional<Picture> picture = readPicture(bytes);
				if (!picture.has_value())
					throw CommandError(path +
						" isn't a PNG or BMP picture that Kuhbeat reads, or has a side beyond "
						"8192 pixels");
				const std::string file = pictureFileName(bytes, *picture);
				storeBitmap(bitmapsDirectory(engine.settingsDirectory()), file, bytes);
				return Json{{"file", file}, {"name", std::filesystem::u8path(path).filename().u8string()}};
			});
		const Json bitmapsResult = {{"type", "object"},
			{"properties",
				{{"folder", {{"type", "string"}}}, {"bitmaps", {{"type", "array"}, {"items", pictureResult}}}}},
			{"required", {"folder", "bitmaps"}}};
		engine.registerCommand(
			{"midiDevice.bitmaps", 1,
				"The pictures that device panels use as their background (MIDI Devices p. 12): folder, the folder "
				"they are in, and bitmaps, sorted by name, each a picture's file, its name in that folder, and name, "
				"the name that a panel of device shows it by (of any device when device is left out), which is the "
				"file's own name for a picture that no panel uses. A picture that the folder no longer has isn't "
				"listed, and its panel shows an empty background. So isn't a file of another name, which "
				"midiDevice.importBitmap didn't put there.",
				{{"type", "object"}, {"properties", {{"device", {{"type", "string"}}}}},
					{"additionalProperties", false}},
				bitmapsResult, true},
			[&engine](CommandContext& context)
			{
				if (engine.settingsDirectory().empty())
					return Json{{"folder", ""}, {"bitmaps", Json::array()}};
				const std::filesystem::path folder = bitmapsDirectory(engine.settingsDirectory());
				// The names that the panels show their pictures by: of the first panel that uses one.
				std::map<std::string, std::string> shown;
				const Json devices = context.call("settings.get", {{"key", "midi.devices"}}).at("value");
				const auto wanted = context.parameters().value("device", std::string());
				for (const auto& [device, each] : devices.items())
				{
					if (!wanted.empty() && device != wanted)
						continue;
					for (const Json& panel : each.value("panels", Json::array()))
					{
						const auto bitmap = panel.find("bitmap");
						if (bitmap == panel.end())
							continue;
						const std::string name = panel.value("bitmapName", std::string());
						if (!name.empty())
							shown.emplace(bitmap->get<std::string>(), name);
					}
				}
				Json bitmaps = Json::array();
				std::error_code error;
				for (std::filesystem::directory_iterator each(folder, error), end; !error && each != end;
					each.increment(error))
				{
					const std::string file = each->path().filename().u8string();
					// By their names: midiDevice.importBitmap and midiDevice.import checked the pictures that they
					// wrote, and a file that the user put there is left out without being read.
					if (!isPictureFileName(file))
						continue;
					const auto name = shown.find(file);
					bitmaps.push_back({{"file", file}, {"name", name == shown.end() ? file : name->second}});
				}
				std::sort(bitmaps.begin(), bitmaps.end(), [](const Json& first, const Json& second)
					{ return first.at("file").get<std::string>() < second.at("file").get<std::string>(); });
				// The folder with / between its parts, which every client joins a picture's name to.
				return Json{{"folder", folder.generic_u8string()}, {"bitmaps", std::move(bitmaps)}};
			});
	}
}
