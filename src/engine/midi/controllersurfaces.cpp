// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/controllersurfaces.h"

#include "engine/document/projectmodel.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/settings/store.h"
#include "platform/files.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::midi
{
	namespace
	{
		constexpr size_t g_maxControls = 256;
		constexpr size_t g_maxPages = 64;
		constexpr size_t g_maxUndo = 100;
		constexpr int g_maxData7 = 127;
		constexpr int g_maxData14 = 16383;
		// A control that is this close to its parameter, as a share of its way, has reached it (Pickup, Scaled).
		constexpr double g_reached = 0.5 / 127.0;

		// What a control sends (Message and CC Mode/Resolution, reference manual p. 1031).
		enum class Status : uint8_t
		{
			Note,
			Cc,
			Cc14,
			Nrpn,
			PitchBend,
			ChannelPressure,
			PolyPressure,
		};
		constexpr std::array<const char*, 7> g_statusNames = {
			"note", "cc", "cc14", "nrpn", "pitchBend", "channelPressure", "polyPressure"};

		// Value Mode of a control (p. 1031): what its values stand for.
		enum class ValueMode : uint8_t
		{
			Absolute,
			SignedBit,
			BinaryOffset,
			TwosComplement,
		};
		constexpr std::array<const char*, 4> g_valueModeNames = {
			"absolute", "relativeSignedBit", "relativeBinaryOffset", "relativeTwosComplement"};

		// The control types that the surface editor has (pp. 1029-1030), but for the X/Y pad, the joystick and the push
		// encoder, which are two controls each.
		constexpr std::array<const char*, 10> g_controlTypes = {
			"knob", "fader", "button", "pad", "pitchbend", "modulation", "encoder", "lamp", "keys", "panel"};

		// The value of an enumeration by its name, which the schema has checked.
		template <typename Enum, size_t Count>
		Enum enumOf(const std::array<const char*, Count>& names, const std::string& name)
		{
			return static_cast<Enum>(std::find(names.begin(), names.end(), name) - names.begin());
		}

		bool fourteenBits(Status status)
		{
			return status == Status::Cc14 || status == Status::Nrpn || status == Status::PitchBend;
		}

		bool numbered(Status status)
		{
			return status != Status::PitchBend && status != Status::ChannelPressure;
		}

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		Json nameSchema()
		{
			return {{"type", "string"}, {"minLength", 1}, {"maxLength", 100}};
		}

		Json shareSchema()
		{
			return {{"type", "number"}, {"minimum", 0}, {"maximum", 1}};
		}

		Json lengthSchema()
		{
			return {{"type", "number"}, {"minimum", 0}, {"maximum", 1000}};
		}

		Json messageSchema()
		{
			return objectSchema({{"status", {{"type", "string"}, {"enum", g_statusNames}}},
									{"channel", {{"type", "integer"}, {"minimum", 0}, {"maximum", 15}}},
									{"number", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxData14}}},
									{"valueMode", {{"type", "string"}, {"enum", g_valueModeNames}}},
									{"minimum", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxData14}}},
									{"maximum", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxData14}}}},
				{"status"});
		}

		Json controlSchema()
		{
			return objectSchema({{"name", nameSchema()}, {"type", {{"type", "string"}, {"enum", g_controlTypes}}},
									{"x", lengthSchema()}, {"y", lengthSchema()}, {"width", lengthSchema()},
									{"height", lengthSchema()}, {"transmit", {{"type", "boolean"}}},
									{"shape", {{"type", "string"}, {"enum", {"rectangular", "circular"}}}},
									{"firstKey", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxData7}}},
									{"lastKey", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxData7}}},
									{"message", messageSchema()}},
				{"name", "type"});
		}

		// What controllerSurface.updateControl changes on a control.
		Json controlChangeSchema()
		{
			return objectSchema({{"x", lengthSchema()}, {"y", lengthSchema()}, {"width", lengthSchema()},
				{"height", lengthSchema()}, {"transmit", {{"type", "boolean"}}},
				{"shape", {{"type", "string"}, {"enum", {"rectangular", "circular"}}}},
				{"firstKey", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxData7}}},
				{"lastKey", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxData7}}},
				{"message", messageSchema()}});
		}

		Json targetSchema()
		{
			return objectSchema(
				{{"type", {{"type", "string"}, {"enum", {"parameter", "command", "uiCommand", "page"}}}},
					{"channel", {{"type", {"integer", "null"}}, {"minimum", 0}}}, {"target", {{"type", "object"}}},
					{"command", {{"type", "string"}}}, {"parameters", {{"type", "object"}}},
					{"page", {{"type", "string"}}}, {"step", {{"type", "integer"}}}},
				{"type"});
		}

		Json mappingProperties()
		{
			return {{"target", targetSchema()},
				{"mode", {{"type", "string"}, {"enum", {"jump", "pickup", "scaled", "toggle"}}}},
				{"minimum", shareSchema()}, {"maximum", shareSchema()}};
		}

		// The mappings of a page by the control's name.
		Json mappingsSchema(Json mapping)
		{
			return {{"type", "object"}, {"additionalProperties", std::move(mapping)}};
		}

		Json pagesSchema(Json mapping)
		{
			return {{"type", "array"}, {"maxItems", g_maxPages}, {"uniqueBy", "name"},
				{"items",
					objectSchema(
						{{"name", nameSchema()}, {"mappings", mappingsSchema(std::move(mapping))}}, {"name"})}};
		}

		// A surface as controllerSurface.define takes it.
		Json definitionSchema()
		{
			return objectSchema({{"vendor", nameSchema()}, {"model", nameSchema()}, {"creator", {{"type", "string"}}},
									{"script", {{"type", "string"}}}, {"editor", {{"type", "boolean"}}},
									{"detect", objectSchema({{"input", nameSchema()}, {"output", nameSchema()}})},
									{"controls",
										{{"type", "array"}, {"maxItems", g_maxControls}, {"uniqueBy", "name"},
											{"items", controlSchema()}}},
									{"pages", pagesSchema(objectSchema(mappingProperties(), {"target"}))}},
				{"vendor", "model", "controls"});
		}

		Json portSchema()
		{
			return {{"type", {"string", "null"}}};
		}

		// What the user set for the surfaces, by surface: kept also while no script defines the surface.
		const settings::Format& surfacesFormat()
		{
			static const settings::Format format{"controller-surfaces", 1,
				{{"controllerSurface.surfaces",
					"What the user set for the controller surfaces (docs/features/controller-surfaces.md), by surface "
					"(vendor/model): the MIDI ports (null to detect them), whether it is enabled, and the pages with "
					"the user's mappings.",
					{{"type", "object"},
						{"additionalProperties",
							objectSchema(
								{{"input", portSchema()}, {"output", portSchema()}, {"enabled", {{"type", "boolean"}}},
									{"pages",
										pagesSchema(objectSchema(
											mappingProperties(), {"target", "mode", "minimum", "maximum"}))}},
								{"input", "output", "enabled", "pages"})}},
					Json::object()}},
				{}};
			return format;
		}

		struct MidiValue
		{
			Status status = Status::Cc;
			int channel = 0;
			int number = 0;
			ValueMode mode = ValueMode::Absolute;
			int minimum = 0;
			int maximum = g_maxData7;
		};

		struct Control
		{
			std::string name;
			std::string type;
			std::optional<MidiValue> message; // none for one that is only drawn, such as a blind panel
			bool momentary = false;           // a button or pad: any value above the minimum is a press
			bool transmit = true;
		};

		struct Page
		{
			std::string name;
			bool factory = false; // the script's
			Json mappings;        // by control; user tells the user's from the script's
		};

		// Where a control is, for the session.
		struct State
		{
			int high = 0;           // the high byte of a cc14 control
			bool down = false;      // pressed: a button or pad above its minimum, a knob or fader in the upper half
			double hardware = -1.0; // its position from 0 to 1; negative as long as it hasn't moved
			bool following = false; // it reached its parameter, which had value then (Pickup, Scaled)
			double value = 0.0;
		};

		// The NRPN selected on a MIDI channel, and its value so far.
		struct ParameterNumber
		{
			bool selected = false; // an NRPN, not an RPN
			int msb = -1;
			int lsb = -1;
			int dataMsb = 0;
			int dataLsb = 0;
		};

		// A control that the surface editor's MIDI Learn waits to set from the next message; create adds the control
		// when the message comes.
		struct LearnRequest
		{
			std::string control;
			bool create = false;
			Json controlJson;
		};

		struct Surface
		{
			std::string id; // vendor/model
			Json definition;
			std::vector<Control> controls;
			std::vector<Page> pages; // the script's and the user's
			size_t page = 0;
			std::string input; // the ports now, "" for none
			std::string output;
			bool connected = false; // the input is there
			bool enabled = true;
			bool stale = false;          // defined before the scripts began to run again
			bool editedSinceRun = false; // the surface editor changed it while the scripts run
			std::map<std::string, State> states;
			std::array<ParameterNumber, 16> numbers{};
			std::map<std::string, int> sent; // the value that each control of the device shows, as far as known
			Json touched;                    // the last control that moved, null for none
			std::optional<LearnRequest> learn;
			std::vector<Json> undo; // the surface editor's definitions before the edits
			std::vector<Json> redo;

			std::string script() const { return definition.at("script").get<std::string>(); }
		};

		struct Surfaces
		{
			explicit Surfaces(const std::filesystem::path& directory) : store(surfacesFormat(), directory)
			{
				if (!directory.empty())
					folder = (directory / "controllers").u8string();
			}

			settings::Store store;
			std::string folder;
			// Shared, as a command that a control runs may define or remove the surface that is moving.
			std::vector<std::shared_ptr<Surface>> surfaces;
			Json scripts = Json::array(); // of the last run
			bool running = false;         // the scripts run now
			std::vector<std::string> inputs;
			std::function<void(const std::vector<std::string>&)> setInputs;
		};

		Json setupOf(const Surfaces& all, const std::string& surface)
		{
			const Json& saved = all.store.value("controllerSurface.surfaces");
			const auto setup = saved.find(surface);
			return setup != saved.end()
				? *setup
				: Json{{"input", nullptr}, {"output", nullptr}, {"enabled", true}, {"pages", Json::array()}};
		}

		void saveSetup(Surfaces& all, const std::string& surface, const Json& setup)
		{
			all.store.modify("controllerSurface.surfaces",
				[&](const Json& saved)
				{
					Json next = saved;
					next[surface] = setup;
					return next;
				});
		}

		Surface& findSurface(Surfaces& all, const std::string& id)
		{
			const auto found = std::find_if(
				all.surfaces.begin(), all.surfaces.end(), [&id](const auto& surface) { return surface->id == id; });
			require(found != all.surfaces.end(), "no controller surface " + id);
			return **found;
		}

		const Control* findControl(const Surface& surface, const std::string& name)
		{
			const auto found = std::find_if(surface.controls.begin(), surface.controls.end(),
				[&name](const Control& control) { return control.name == name; });
			return found != surface.controls.end() ? &*found : nullptr;
		}

		size_t pageIndex(const Surface& surface, const std::string& name)
		{
			const auto found = std::find_if(
				surface.pages.begin(), surface.pages.end(), [&name](const Page& page) { return page.name == name; });
			require(found != surface.pages.end(), surface.id + " has no mapping page " + name);
			return static_cast<size_t>(found - surface.pages.begin());
		}

		// The mapping of a control on the active page, or null.
		const Json* mappingOf(const Surface& surface, const std::string& control)
		{
			const Json& mappings = surface.pages.at(surface.page).mappings;
			const auto found = mappings.find(control);
			return found != mappings.end() ? &*found : nullptr;
		}

		// Fills in what a mapping leaves out and checks that it names what its type needs.
		Json completeMapping(const Surface& surface, const std::string& control, Json mapping)
		{
			const Control* const mapped = findControl(surface, control);
			if (mapped == nullptr)
				throw CommandError(surface.id + " has no control " + control);
			if (!mapped->message.has_value())
				throw CommandError(control + " has no MIDI message, so it can't be mapped");
			const Json defaults = {{"mode", "jump"}, {"minimum", 0.0}, {"maximum", 1.0}};
			for (const auto& [key, value] : defaults.items())
				if (!mapping.contains(key))
					mapping[key] = value;
			const Json& target = mapping.at("target");
			const Json& type = target.at("type");
			if (type == "parameter")
				require(target.contains("target"), "a parameter mapping names its target");
			else if (type == "page")
				require(target.contains("page") != target.contains("step"), "a page mapping has a page or a step");
			else
				require(target.contains("command"), "a command mapping names its command");
			return mapping;
		}

		Control readControl(const Json& json)
		{
			Control control;
			control.name = json.at("name").get<std::string>();
			control.type = json.at("type").get<std::string>();
			const std::string& type = control.type;
			control.momentary = type == "button" || type == "pad";
			control.transmit = json.at("transmit").get<bool>();
			const std::string shape = json.at("shape").get<std::string>();
			require(shape == "rectangular" || shape == "circular",
				control.name + "'s shape must be rectangular or circular");
			if (type == "keys")
				require(json.at("firstKey").get<int>() <= json.at("lastKey").get<int>(),
					control.name + "'s first key must be at or below its last key");
			const auto message = json.find("message");
			if (message == json.end())
				return control;
			require(type != "keys" && type != "panel", control.name + " is only drawn, so it has no message");
			MidiValue midi;
			midi.status = enumOf<Status>(g_statusNames, message->at("status").get<std::string>());
			midi.channel = message->at("channel").get<int>();
			midi.number = message->at("number").get<int>();
			midi.mode = enumOf<ValueMode>(g_valueModeNames, message->at("valueMode").get<std::string>());
			midi.minimum = message->at("minimum").get<int>();
			midi.maximum = message->at("maximum").get<int>();
			int highest = midi.status == Status::Nrpn ? g_maxData14 : g_maxData7;
			if (midi.status == Status::Cc14)
				highest = 31;
			require(midi.number <= highest, control.name + "'s number must be at most " + std::to_string(highest));
			require(midi.minimum < midi.maximum, control.name + "'s minimum must be below its maximum");
			require(midi.maximum <= (fourteenBits(midi.status) ? g_maxData14 : g_maxData7),
				control.name + "'s maximum is more than its message can have");
			require(midi.mode == ValueMode::Absolute || midi.status == Status::Cc,
				control.name + " can only be relative as a cc");
			control.message = midi;
			return control;
		}

		// A definition with everything that a script may leave out, in a surface without the user's setup.
		Surface readDefinition(Json definition)
		{
			Surface surface;
			surface.id = definition.at("vendor").get<std::string>() + "/" + definition.at("model").get<std::string>();
			for (const char* key : {"creator", "script"})
				if (!definition.contains(key))
					definition[key] = "";
			if (!definition.contains("editor"))
				definition["editor"] = false;
			if (!definition.contains("detect"))
				definition["detect"] = Json::object();
			for (Json& control : definition.at("controls"))
			{
				if (!control.contains("transmit"))
					control["transmit"] = true;
				if (!control.contains("shape"))
					control["shape"] = "rectangular";
				if (!control.contains("firstKey"))
					control["firstKey"] = 0;
				if (!control.contains("lastKey"))
					control["lastKey"] = g_maxData7;
				if (const auto message = control.find("message"); message != control.end())
				{
					const auto status = enumOf<Status>(g_statusNames, message->at("status").get<std::string>());
					require(!numbered(status) || message->contains("number"),
						control.at("name").get<std::string>() + "'s message needs a number");
					const Json defaults = {{"channel", 0}, {"number", 0}, {"valueMode", "absolute"}, {"minimum", 0},
						{"maximum", fourteenBits(status) ? g_maxData14 : g_maxData7}};
					for (const auto& [key, value] : defaults.items())
						if (!message->contains(key))
							(*message)[key] = value;
				}
				surface.controls.push_back(readControl(control));
			}
			if (!definition.contains("pages") || definition.at("pages").empty())
				definition["pages"] = Json::array({{{"name", "Page 1"}}});
			for (Json& page : definition.at("pages"))
			{
				if (!page.contains("mappings"))
					page["mappings"] = Json::object();
				for (auto mapping = page.at("mappings").begin(); mapping != page.at("mappings").end(); ++mapping)
					*mapping = completeMapping(surface, mapping.key(), *mapping);
			}
			surface.definition = std::move(definition);
			return surface;
		}

		// The surface's pages: the script's with the user's mappings over them, then the user's own. The active page
		// stays, if it is still there.
		void updatePages(Surface& surface, const Json& setup)
		{
			const std::string active = surface.pages.empty() ? std::string() : surface.pages.at(surface.page).name;
			surface.pages.clear();
			const auto pageNamed = [&surface](const Json& page, bool factory) -> Page&
			{
				const auto name = page.at("name").get<std::string>();
				for (Page& known : surface.pages)
					if (known.name == name)
						return known;
				return surface.pages.emplace_back(Page{name, factory, Json::object()});
			};
			for (const bool factory : {true, false})
				for (const Json& saved : (factory ? surface.definition : setup).at("pages"))
				{
					Page& page = pageNamed(saved, factory);
					const Json mappings = saved.value("mappings", Json::object());
					for (const auto& [control, mapping] : mappings.items())
					{
						const Control* const mapped = findControl(surface, control);
						if (mapped == nullptr || !mapped->message)
							continue; // the user's mapping of a control that the script no longer has
						page.mappings[control] = mapping;
						page.mappings[control]["user"] = !factory;
					}
				}
			surface.page = 0;
			for (size_t index = 0; index < surface.pages.size(); ++index)
				if (surface.pages[index].name == active)
					surface.page = index;
			for (auto& [name, state] : surface.states)
				state.following = false;
		}

		std::string keyOf(const Json& port)
		{
			return port.at("backend").get<std::string>() + (port.at("input").get<bool>() ? "/in/" : "/out/") +
				port.at("id").get<std::string>();
		}

		// Gives every surface its ports: those that the user chose, or the first present ones whose names have what the
		// script looks for. Opens the inputs.
		void connectPorts(Surfaces& all, CommandContext& context)
		{
			Json ports = Json::array(); // without a surface, the ports needn't be listed
			if (!all.surfaces.empty())
				ports = context.call("midi.ports").at("ports");
			std::vector<std::string> inputs;
			for (const auto& each : all.surfaces)
			{
				Surface& surface = *each;
				const Json setup = setupOf(all, surface.id);
				const auto find = [&](const char* side)
				{
					if (setup.at(side).is_string())
						return setup.at(side).get<std::string>();
					const auto wanted = surface.definition.at("detect").value(side, std::string());
					if (!wanted.empty())
						for (const Json& port : ports)
							if (port.at("input").get<bool>() == (std::string(side) == "input") &&
								port.at("present").get<bool>() &&
								port.at("name").get<std::string>().find(wanted) != std::string::npos)
								return keyOf(port);
					return std::string();
				};
				surface.enabled = setup.at("enabled").get<bool>();
				surface.input = find("input");
				surface.output = find("output");
				surface.connected = std::any_of(ports.begin(), ports.end(), [&surface](const Json& port)
					{ return port.at("present").get<bool>() && keyOf(port) == surface.input; });
				surface.sent.clear(); // the device may be another one, or back without what it was sent before
				if (surface.enabled)
					inputs.push_back(surface.input);
			}
			if (inputs != all.inputs)
			{
				all.inputs = std::move(inputs);
				all.setInputs(all.inputs);
			}
		}

		Json stateOf(const Surface& surface, const Json& setup)
		{
			Json pages = Json::array();
			for (const Page& page : surface.pages)
				pages.push_back({{"name", page.name}, {"factory", page.factory}, {"mappings", page.mappings}});
			Json state = {{"surface", surface.id}, {"enabled", surface.enabled}, {"input", setup.at("input")},
				{"output", setup.at("output")}, {"inputPort", surface.input}, {"outputPort", surface.output},
				{"connected", surface.connected}, {"pages", std::move(pages)},
				{"page", surface.pages.at(surface.page).name}, {"touched", surface.touched},
				{"editor", surface.definition.value("editor", false)}, {"canUndo", !surface.undo.empty()},
				{"canRedo", !surface.redo.empty()},
				{"learn", surface.learn ? Json(surface.learn->control) : Json(nullptr)}};
			for (const char* key : {"vendor", "model", "creator", "script", "detect", "controls"})
				state[key] = surface.definition.at(key);
			return state;
		}

		Json listOf(const Surfaces& all)
		{
			Json surfaces = Json::array();
			for (const auto& surface : all.surfaces)
				surfaces.push_back(stateOf(*surface, setupOf(all, surface->id)));
			return {{"folder", all.folder}, {"running", all.running}, {"scripts", all.scripts},
				{"surfaces", std::move(surfaces)}};
		}

		Json scriptsSchema()
		{
			return {{"type", "array"},
				{"items",
					objectSchema({{"name", {{"type", "string"}}}, {"file", {{"type", "string"}}},
									 {"error", {{"type", "string"}}}, {"output", {{"type", "string"}}}},
						{"name", "file", "error", "output"})}};
		}

		Json surfaceSchema()
		{
			Json mapping = objectSchema(mappingProperties(), {"target", "mode", "minimum", "maximum", "user"});
			mapping.at("properties")["user"] = {{"type", "boolean"}};
			Json pages = pagesSchema(std::move(mapping));
			pages.at("items").at("properties")["factory"] = {{"type", "boolean"}};
			Json schema = definitionSchema();
			Json& properties = schema.at("properties");
			properties["pages"] = std::move(pages);
			properties["surface"] = {{"type", "string"}};
			properties["enabled"] = properties["connected"] = {{"type", "boolean"}};
			properties["input"] = properties["output"] = portSchema();
			properties["inputPort"] = properties["outputPort"] = properties["page"] = {{"type", "string"}};
			properties["touched"] = {{"type", {"object", "null"}},
				{"properties", {{"control", {{"type", "string"}}}, {"value", {{"type", {"number", "null"}}}}}},
				{"required", {"control", "value"}}};
			properties["canUndo"] = properties["canRedo"] = {{"type", "boolean"}};
			properties["learn"] = {{"type", {"string", "null"}}};
			schema["required"] = {"surface", "vendor", "model", "creator", "script", "editor", "detect", "controls",
				"pages", "page", "enabled", "input", "output", "inputPort", "outputPort", "connected", "touched",
				"canUndo", "canRedo", "learn"};
			return schema;
		}

		// Changes what the user set for a surface: change gets the setup and changes it.
		Json changeSetup(
			Surfaces& all, CommandContext& context, const std::function<void(Surface& surface, Json& setup)>& change)
		{
			Surface& surface = findSurface(all, context.parameters().at("surface").get<std::string>());
			const Json before = setupOf(all, surface.id);
			Json setup = before;
			change(surface, setup);
			if (setup != before)
			{
				saveSetup(all, surface.id, setup);
				updatePages(surface, setup);
				if (setup.at("input") != before.at("input") || setup.at("output") != before.at("output") ||
					setup.at("enabled") != before.at("enabled"))
					connectPorts(all, context);
			}
			context.emit("controllerSurface.changed", {{"surface", surface.id}});
			return stateOf(surface, setup);
		}

		// The page of a setup with this name, added if it has none yet.
		Json& savedPage(Json& setup, const std::string& name)
		{
			for (Json& page : setup.at("pages"))
				if (page.at("name") == name)
					return page;
			setup.at("pages").push_back({{"name", name}, {"mappings", Json::object()}});
			return setup.at("pages").back();
		}

		// The page that a command names, or the active one.
		size_t pageParameter(const Surface& surface, const Json& parameters)
		{
			return parameters.contains("page") ? pageIndex(surface, parameters.at("page").get<std::string>())
											   : surface.page;
		}

		// Refuses to change a page of the script (p. 1038).
		void requireUserPage(const Surface& surface, const std::string& name)
		{
			require(!surface.pages.at(pageIndex(surface, name)).factory, name + " is a page of the surface's script");
		}

		void requireNewPage(const Surface& surface, const std::string& name)
		{
			require(std::none_of(surface.pages.begin(), surface.pages.end(),
						[&name](const Page& page) { return page.name == name; }),
				surface.id + " has a mapping page " + name + " already");
		}

		void requirePlainName(const char* what, const std::string& text, bool allowEmpty)
		{
			if (text.empty())
			{
				require(allowEmpty, std::string(what) + " is needed");
				return;
			}
			require(text.size() <= 100, std::string(what) + " is too long");
			require(text.front() != ' ' && text.back() != ' ', std::string(what) + " can't start or end with a space");
			for (const unsigned char c : text)
				if (c < 0x80)
				{
					const bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
						c == ' ' || c == '-' || c == '_';
					require(plain, std::string("special characters aren't allowed in ") + what);
				}
		}

		std::string luaString(const std::string& text)
		{
			std::string out = "\"";
			for (const char c : text)
			{
				switch (c)
				{
				case '\\':
					out += "\\\\";
					break;
				case '"':
					out += "\\\"";
					break;
				case '\n':
					out += "\\n";
					break;
				case '\r':
					out += "\\r";
					break;
				case '\t':
					out += "\\t";
					break;
				default:
					out += c;
					break;
				}
			}
			return out + "\"";
		}

		std::string luaValue(const Json& value)
		{
			if (value.is_null())
				return "nil";
			if (value.is_boolean())
				return value.get<bool>() ? "true" : "false";
			if (value.is_number())
				return value.dump();
			if (value.is_string())
				return luaString(value.get<std::string>());
			std::string out = "{";
			bool first = true;
			if (value.is_array())
				for (const Json& item : value)
				{
					if (!first)
						out += ", ";
					first = false;
					out += luaValue(item);
				}
			else if (value.is_object())
				for (const auto& [key, item] : value.items())
				{
					if (!first)
						out += ", ";
					first = false;
					out += "[" + luaString(key) + "] = " + luaValue(item);
				}
			return out + "}";
		}

		std::filesystem::path scriptPath(const Surfaces& all, const std::string& script)
		{
			require(!all.folder.empty(), "controller scripts need a settings folder");
			return std::filesystem::u8path(all.folder) / (script + ".lua");
		}

		// Writes the surface of the surface editor as the script that defines it when the app starts or runs the
		// scripts again (reference manual pp. 1020-1021).
		void writeEditorScript(const Surfaces& all, const Surface& surface)
		{
			const std::string script = surface.script();
			if (script.empty())
				return;
			const Json& definition = surface.definition;
			Json body = {{"vendor", definition.at("vendor")}, {"model", definition.at("model")},
				{"creator", definition.at("creator")}, {"editor", definition.value("editor", false)}};
			if (const auto detect = definition.find("detect"); detect != definition.end() && !detect->empty())
				body["detect"] = *detect;
			body["controls"] = definition.at("controls");
			Json pages = definition.at("pages");
			for (Json& page : pages)
				if (const auto mappings = page.find("mappings"); mappings != page.end() && mappings->is_object())
					for (Json& mapping : *mappings)
						if (mapping.is_object())
							mapping.erase("user");
			body["pages"] = pages;
			try
			{
				files::writeAtomically(scriptPath(all, script),
					"-- Controller surface of the MIDI Controller Surface Editor.\nlocal surface = " + luaValue(body) +
						"\ngnubase.controllerSurface.define(surface)\n");
			}
			catch (const std::exception& error)
			{
				throw CommandError("can't save the controller script " + script + ": " + error.what());
			}
		}

		void requireEditable(const Surface& surface)
		{
			require(surface.definition.value("editor", false), surface.id + " was not made by the surface editor");
		}

		void rememberUndo(Surface& surface)
		{
			surface.undo.push_back(surface.definition);
			if (surface.undo.size() > g_maxUndo)
				surface.undo.erase(surface.undo.begin());
			surface.redo.clear();
		}

		// Gives a surface an edited definition, keeping its ports and its active mapping page, and saves its script
		// first, so that a write that fails changes nothing. rememberUndo keeps the definition before the edit for
		// undo.
		void setDefinition(Surfaces& all, Surface& surface, const Json& candidate, bool keepUndo)
		{
			Surface next = readDefinition(candidate);
			writeEditorScript(all, next);
			if (keepUndo)
				rememberUndo(surface);
			surface.definition = std::move(next.definition);
			surface.controls = std::move(next.controls);
			updatePages(surface, setupOf(all, surface.id));
			surface.states.clear();
			surface.sent.clear();
			surface.learn.reset();
			surface.editedSinceRun = true;
		}

		// Keeps the scripts list in step with a script that the editor creates or deletes without running the scripts.
		void listScript(Surfaces& all, const std::string& name, const std::filesystem::path& file)
		{
			if (!all.scripts.is_array())
				all.scripts = Json::array();
			for (Json& each : all.scripts)
				if (each.value("name", std::string()) == name)
				{
					each = {{"name", name}, {"file", file.u8string()}, {"error", ""}, {"output", ""}};
					return;
				}
			all.scripts.push_back({{"name", name}, {"file", file.u8string()}, {"error", ""}, {"output", ""}});
		}

		void unlistScript(Surfaces& all, const std::string& name)
		{
			if (!all.scripts.is_array())
				return;
			all.scripts.erase(std::remove_if(all.scripts.begin(), all.scripts.end(),
								  [&name](const Json& each) { return each.value("name", std::string()) == name; }),
				all.scripts.end());
		}

		void eraseSetup(Surfaces& all, const std::string& id)
		{
			const Json& saved = all.store.value("controllerSurface.surfaces");
			if (!saved.is_object() || !saved.contains(id))
				return;
			all.store.modify("controllerSurface.surfaces",
				[&id](const Json& current)
				{
					Json next = current;
					if (next.is_object())
						next.erase(id);
					return next;
				});
		}

		void showPage(Surface& surface, size_t page, CommandContext& context)
		{
			if (page == surface.page)
				return;
			surface.page = page;
			for (auto& [name, state] : surface.states)
				state.following = false;
			context.emit("controllerSurface.changed", {{"surface", surface.id}});
		}

		// The channel at a position among the mixer's channels: the tracks with a channel, in the track list's order.
		// Null is the focused track's; 0 for none. As the generic remote's channels are.
		ObjectId channelAt(const ProjectModel& model, const Json& position)
		{
			const Project& project = model.project();
			if (position.is_null())
			{
				const auto track = project.trackById.find(model.remoteFocus());
				return track == project.trackById.end() ? 0 : track->second.channel;
			}
			auto left = position.get<size_t>();
			for (const ObjectId id : project.trackOrder())
				if (const ObjectId channel = project.trackById.at(id).channel; channel != 0 && left-- == 0)
					return channel;
			return 0;
		}

		// A message of a surface's input.
		struct InputMessage
		{
			int status = 0;
			int channel = 0;
			int data1 = 0;
			int data2 = 0;
		};

		// Follows the NRPN that a control change selects or sets. Whether it set one.
		bool followNumber(Surface& surface, const InputMessage& event)
		{
			if (event.status != 0xB0)
				return false;
			ParameterNumber& number = surface.numbers.at(static_cast<size_t>(event.channel));
			switch (event.data1)
			{
			case 99:
			case 101:
				number = {event.data1 == 99, event.data2, -1, 0, 0};
				return false;
			case 98:
			case 100:
				number.selected = event.data1 == 98;
				number.lsb = event.data2;
				return false;
			case 6:
				number.dataMsb = event.data2;
				number.dataLsb = 0;
				break;
			case 38:
				number.dataLsb = event.data2;
				break;
			default:
				return false;
			}
			return number.selected && number.msb >= 0 && number.lsb >= 0;
		}

		// The value that a message gives a control, or nothing if it isn't the control's.
		std::optional<int> valueOf(Surface& surface, const Control& control, const InputMessage& event, bool numberSet)
		{
			if (!control.message || control.message->channel != event.channel)
				return std::nullopt;
			const MidiValue& message = *control.message;
			const bool same = message.number == event.data1;
			switch (message.status)
			{
			case Status::Note:
				if (same && event.status == 0x90)
					return event.data2;
				return same && event.status == 0x80 ? std::optional(0) : std::nullopt;
			case Status::Cc:
				return same && event.status == 0xB0 ? std::optional(event.data2) : std::nullopt;
			case Status::Cc14:
			{
				if (event.status != 0xB0 || (!same && event.data1 != message.number + 32))
					return std::nullopt;
				int& high = surface.states[control.name].high;
				if (same)
					high = event.data2;
				return (high << 7) | (same ? 0 : event.data2);
			}
			case Status::Nrpn:
			{
				const ParameterNumber& number = surface.numbers.at(static_cast<size_t>(event.channel));
				if (!numberSet || ((number.msb << 7) | number.lsb) != message.number)
					return std::nullopt;
				return (number.dataMsb << 7) | number.dataLsb;
			}
			case Status::PitchBend:
				return event.status == 0xE0 ? std::optional(event.data1 | (event.data2 << 7)) : std::nullopt;
			case Status::ChannelPressure:
				return event.status == 0xD0 ? std::optional(event.data1) : std::nullopt;
			case Status::PolyPressure:
				return same && event.status == 0xA0 ? std::optional(event.data2) : std::nullopt;
			}
			return std::nullopt;
		}

		// The turns of an endless encoder (p. 1031), to the right above 0.
		int turnsOf(ValueMode mode, int value)
		{
			if (mode == ValueMode::TwosComplement)
				return value <= 64 ? value : value - 128;
			if (mode == ValueMode::BinaryOffset)
				return value - 64;
			return value >= 64 ? value - 64 : -value;
		}

		// The message that a control learns from an input message, or null for one that no control learns.
		Json learnedMessage(const InputMessage& event)
		{
			std::string status;
			int number = 0;
			if (event.status == 0x90 && event.data2 > 0)
			{
				status = "note";
				number = event.data1;
			}
			else if (event.status == 0xB0 && event.data1 != 98 && event.data1 != 99 && event.data1 != 100 &&
				event.data1 != 101)
			{
				status = "cc";
				number = event.data1;
			}
			else if (event.status == 0xA0)
			{
				status = "polyPressure";
				number = event.data1;
			}
			else if (event.status == 0xD0)
			{
				status = "channelPressure";
			}
			else if (event.status == 0xE0)
			{
				status = "pitchBend";
			}
			else
			{
				return nullptr;
			}
			return {{"status", status}, {"channel", event.channel}, {"number", number}, {"valueMode", "absolute"},
				{"minimum", 0}, {"maximum", status == "pitchBend" ? g_maxData14 : g_maxData7}};
		}

		// A message for the control that the surface editor waits to learn; true when it took it.
		bool learnMessage(CommandContext& context, Surfaces& all, Surface& surface, const InputMessage& event)
		{
			if (!surface.learn)
				return false;
			const Json message = learnedMessage(event);
			if (message.is_null())
				return false;
			const LearnRequest request = *surface.learn;
			Json candidate = surface.definition;
			Json* target = nullptr;
			for (Json& control : candidate.at("controls"))
				if (control.at("name") == request.control)
					target = &control;
			if (target == nullptr)
			{
				if (!request.create)
				{
					surface.learn.reset();
					context.emit("controllerSurface.changed", {{"surface", surface.id}});
					return true;
				}
				candidate.at("controls").push_back(request.controlJson);
				target = &candidate.at("controls").back();
			}
			(*target)["message"] = message;
			setDefinition(all, surface, candidate, true);
			context.emit("controllerSurface.changed", {{"surface", surface.id}});
			return true;
		}

		// Lets the messages of one call of controllerSurface.remoteInput act.
		class Input
		{
		public:
			explicit Input(CommandContext& context) : m_context(context) {}

			void take(Surface& surface, const InputMessage& event)
			{
				const bool numberSet = followNumber(surface, event);
				for (const Control& control : surface.controls)
					if (const std::optional<int> value = valueOf(surface, control, event, numberSet);
						value && control.message)
						move(surface, control, *control.message, *value);
			}

			void finish()
			{
				flush();
				for (const auto& [surface, touched] : m_touched)
					m_context.emit("controllerSurface.touched",
						{{"surface", surface}, {"control", touched.at("control")}, {"value", touched.at("value")}});
			}

		private:
			void move(Surface& surface, const Control& control, const MidiValue& message, int value)
			{
				const bool relative = message.mode != ValueMode::Absolute;
				const int held = std::clamp(value, message.minimum, message.maximum);
				const double range = message.maximum - message.minimum;
				const double amount =
					relative ? turnsOf(message.mode, value) / range : (held - message.minimum) / range;
				State& state = surface.states[control.name];
				const bool down = relative || control.momentary ? amount > 0.0 : amount >= 0.5;
				// Each note or controller message of a button is a press, as some buttons send no release. The others
				// can come several times in one press: both bytes of a cc14 or nrpn, or a pad's pressure.
				const bool repeats =
					relative || (control.momentary && (message.status == Status::Note || message.status == Status::Cc));
				const bool pressed = down && (repeats || !state.down);
				state.down = down;
				surface.touched = {{"control", control.name}, {"value", relative ? Json(nullptr) : Json(amount)}};
				m_touched[surface.id] = surface.touched;

				const Json* const found = mappingOf(surface, control.name);
				const Json mapping = found != nullptr ? *found : Json(nullptr); // a command may change the pages
				if (!relative)
					surface.sent.erase(control.name); // unless it shows a parameter, it stays as it was moved
				if (mapping.is_null())
					return;
				const Json& target = mapping.at("target");
				const Json& type = target.at("type");
				if (type == "parameter")
				{
					if (!relative)
						surface.sent[control.name] = held; // what the device shows now
					const bool toggle = mapping.at("mode") == "toggle";
					if (toggle && !pressed)
						return;
					m_changes.push_back({{"surface", surface.id}, {"control", control.name},
						{"channel", target.value("channel", Json(nullptr))}, {"target", target.at("target")},
						{"mode", relative && !toggle ? Json("relative") : mapping.at("mode")}, {"amount", amount},
						{"minimum", mapping.at("minimum")}, {"maximum", mapping.at("maximum")}});
					return;
				}
				if (!pressed)
					return;
				if (type == "uiCommand")
				{
					m_context.emit("controllerSurface.uiCommand",
						{{"surface", surface.id}, {"control", control.name}, {"command", target.at("command")},
							{"parameters", target.value("parameters", Json::object())}});
					return;
				}
				flush();
				const std::string command = type == "page" ? "page" : target.at("command").get<std::string>();
				try
				{
					if (type == "page")
						turnPage(surface, target);
					else
						m_context.call(command, target.value("parameters", Json::object()));
				}
				catch (const CommandError& error)
				{
					m_context.emit("controllerSurface.failed",
						{{"surface", surface.id}, {"control", control.name}, {"command", command},
							{"error", error.what()}});
				}
			}

			void turnPage(Surface& surface, const Json& target)
			{
				if (target.contains("page"))
				{
					showPage(surface, pageIndex(surface, target.at("page").get<std::string>()), m_context);
					return;
				}
				const auto count = static_cast<int64_t>(surface.pages.size());
				const int64_t step = target.at("step").get<int64_t>() % count;
				showPage(surface, static_cast<size_t>((static_cast<int64_t>(surface.page) + step + count) % count),
					m_context);
			}

			void flush()
			{
				if (m_changes.empty())
					return;
				Json parameters = {{"changes", std::exchange(m_changes, Json::array())}};
				if (const auto time = m_context.parameters().find("time"); time != m_context.parameters().end())
					parameters["time"] = *time;
				m_context.call("controllerSurface.setParameters", parameters);
			}

			CommandContext& m_context;
			Json m_changes = Json::array();
			std::map<std::string, Json> m_touched; // by surface
		};

		// Where a control moves its parameter, from 0 to 1 of the mapping's range, or nothing while it hasn't reached
		// it. current is where the parameter is in that range.
		std::optional<double> takeOver(State& state, const std::string& mode, double amount, double current)
		{
			const double before = std::exchange(state.hardware, amount);
			if (mode == "jump" || state.following || std::abs(amount - current) <= g_reached)
				return amount;
			if (before < 0.0 || before == amount)
				return std::nullopt; // which way it moves isn't known yet
			if (mode == "pickup")
				return (before < current) == (amount < current) ? std::nullopt : std::optional(amount);
			// Scaled: both reach the end of the way that the control moves to together.
			if (amount > before)
				return current + ((1.0 - current) * (amount - before) / (1.0 - before));
			return before > 0.0 ? current * amount / before : current;
		}

		// One change of controllerSurface.setParameters. Whether it changed something.
		bool changeParameter(
			ProjectModel& model, Surfaces& all, Project& project, CommandContext& context, const Json& change)
		{
			const ObjectId channel = channelAt(model, change.at("channel"));
			if (channel == 0)
				return false;
			const Json parameters = {{"channel", channel}, {"target", change.at("target")}};
			Json parameter;
			try
			{
				parameter = context.call("parameter.get", parameters).at("parameter");
			}
			catch (const CommandError&)
			{
				return false; // the parameter is gone
			}
			const auto lowest = parameter.at("minimum").get<double>();
			const auto highest = parameter.at("maximum").get<double>();
			const auto value = parameter.at("value").get<double>();
			if (!(highest > lowest))
				return false;
			const double position = (value - lowest) / (highest - lowest);
			const auto first = change.at("minimum").get<double>();
			const auto last = change.at("maximum").get<double>();
			const auto amount = change.at("amount").get<double>();
			const auto mode = change.at("mode").get<std::string>();
			State& state = findSurface(all, change.at("surface").get<std::string>())
							   .states[change.at("control").get<std::string>()];
			double next = 0.0;
			if (mode == "toggle")
			{
				next = std::abs(position - last) <= std::abs(position - first) ? first : last;
			}
			else if (mode == "relative")
			{
				next = std::clamp(position + (amount * (last - first)), std::min(first, last), std::max(first, last));
			}
			else
			{
				const double current =
					first == last ? amount : std::clamp((position - first) / (last - first), 0.0, 1.0);
				state.following = state.following && state.value == value;
				const std::optional<double> moved = takeOver(state, mode, amount, current);
				if (!moved)
					return false;
				state.following = std::abs(*moved - amount) <= g_reached;
				next = first + (*moved * (last - first));
			}
			Json set = parameters;
			set["value"] = lowest + (next * (highest - lowest));
			set["held"] = false; // a MIDI control has no release: a jump must not block the lanes it writes (#2873)
			const Json result = model.runEdit("parameter.set", project, set, context);
			state.value = result.at("parameter").at("value").get<double>();
			return true;
		}

		// Sends a control of the device the message that it would send at this value itself. False if the output isn't
		// there.
		bool transmit(const ProjectModel& model, const std::string& output, const MidiValue& control, int value)
		{
			const auto send = [&](int status, int data1, int data2, uint8_t size = 3)
			{
				audio::MidiMessage message;
				message.size = size;
				message.bytes = {static_cast<uint8_t>(status | control.channel), static_cast<uint8_t>(data1 & 0x7F),
					static_cast<uint8_t>(size == 3 ? data2 & 0x7F : 0)};
				return model.playMidiOutput(output, message);
			};
			switch (control.status)
			{
			case Status::Note:
				return send(0x90, control.number, value);
			case Status::Cc:
				return send(0xB0, control.number, value);
			case Status::Cc14:
				return send(0xB0, control.number, value >> 7) && send(0xB0, control.number + 32, value);
			case Status::Nrpn:
				return send(0xB0, 99, control.number >> 7) && send(0xB0, 98, control.number) &&
					send(0xB0, 6, value >> 7) && send(0xB0, 38, value);
			case Status::PitchBend:
				return send(0xE0, value, value >> 7);
			case Status::ChannelPressure:
				return send(0xD0, value, 0, 2);
			case Status::PolyPressure:
				return send(0xA0, control.number, value);
			}
			return false;
		}

		// Feedback (Transmit to Hardware, p. 1032): each control gets the value that its mapping's parameter has when
		// the device shows another one, and its minimum once the page has no parameter for it.
		// ponytail: looks up the parameter of every mapped control after each command with an event, as the generic
		// remote does; index them by channel if large surfaces make automation playback busy.
		void sendFeedback(const ProjectModel& model, Surfaces& all, CommandContext& context)
		{
			if (all.surfaces.empty())
				return;
			const std::vector<std::string> events = context.eventNames();
			if (std::find(events.begin(), events.end(), "midi.changed") != events.end())
			{
				connectPorts(all, context);
				context.emit("controllerSurface.changed", {{"surface", nullptr}});
			}
			for (const auto& each : all.surfaces)
			{
				Surface& surface = *each;
				if (!surface.enabled || surface.output.empty())
					continue;
				for (const Control& control : surface.controls)
				{
					if (!control.message || !control.transmit)
						continue;
					const MidiValue& message = *control.message;
					const auto sent = surface.sent.find(control.name);
					const Json* const mapping = mappingOf(surface, control.name);
					int value = message.minimum;
					if (mapping != nullptr && mapping->at("target").at("type") == "parameter")
					{
						const Json& target = mapping->at("target");
						const auto channel =
							model.project().channels.find(channelAt(model, target.value("channel", Json(nullptr))));
						std::optional<double> position;
						if (channel != model.project().channels.end())
							position = model.controlPosition(channel->second, target.at("target"));
						const auto first = mapping->at("minimum").get<double>();
						const auto last = mapping->at("maximum").get<double>();
						if (position && first == last) // a button that sets one value: whether it has it
							position = std::abs(*position - first) <= g_reached ? 1.0 : 0.0;
						else if (position)
							position = std::clamp((*position - first) / (last - first), 0.0, 1.0);
						value +=
							static_cast<int>(std::lround(position.value_or(0.0) * (message.maximum - message.minimum)));
					}
					else if (sent == surface.sent.end())
					{
						continue; // it never showed anything
					}
					if (sent != surface.sent.end() && sent->second == value)
						continue;
					if (transmit(model, surface.output, message, value))
						surface.sent[control.name] = value;
					else
						surface.sent.erase(control.name);
				}
			}
		}
	}

	void registerControllerSurfaceCommands(
		ProjectModel& model, Engine& engine, std::function<void(const std::vector<std::string>&)> setInputs)
	{
		const auto all = std::make_shared<Surfaces>(engine.settingsDirectory());
		all->setInputs = std::move(setInputs);
		const Json surfaceName = {{"type", "string"}};
		const Json surfaceResult = surfaceSchema();
		const Json listResult = objectSchema(
			{{"folder", {{"type", "string"}}}, {"running", {{"type", "boolean"}}}, {"scripts", scriptsSchema()},
				{"surfaces", {{"type", "array"}, {"items", surfaceSchema()}}}},
			{"folder", "running", "scripts", "surfaces"});
		engine.registerCommand(
			{"controllerSurface.list", 1,
				"The controller surfaces (reference manual pp. 1014-1048, docs/features/controller-surfaces.md): MIDI "
				"controllers that Lua scripts in folder (controllers in the settings folder) define with "
				"controllerSurface.define. scripts lists the scripts that ran, each with its name, file, error (empty "
				"if it ran well) and output (what it printed); running tells that they run now. Each surface has its "
				"id (surface, vendor/model), what its script defined, enabled, input and output (the MIDI ports that "
				"the user chose, keys backend/in/id and backend/out/id, empty for none, or null to detect them by "
				"the script's detect), inputPort and outputPort (the ports it has now), connected (its input is "
				"there), pages (the mapping pages: factory for the script's, mappings by control, each with user for "
				"the user's), page (the active one), touched, the control that moved last with its value from 0 to 1 "
				"(null for an endless encoder), or null, editor (whether the surface editor made it), canUndo and "
				"canRedo (whether its edits can be undone or redone) and learn (the control that waits for a MIDI "
				"message, or null).",
				objectSchema(Json::object()), listResult, true},
			[all](CommandContext&) { return listOf(*all); });
		engine.registerCommand(
			{"controllerSurface.define", 1,
				"Defines a controller surface, as the scripts in the controllers folder do, or replaces its definition "
				"(reference manual pp. 1029-1032). vendor and model name it, detect has parts of its MIDI ports' "
				"names. editor marks a surface that the MIDI Controller Surface Editor made, whose controls and pages "
				"that editor can change. A control has a name, a type (knob, fader, button, pad, pitchbend, "
				"modulation, encoder, lamp, keys or panel), its place on the surface (x, y, width, height, in any "
				"unit), transmit (whether the device gets the control's value back; true when left out), shape "
				"(rectangular or circular) and, for keys, firstKey and lastKey (its key range), and a message: status "
				"(note, cc, cc14, a "
				"controller 0 to 31 with its low byte 32 above it, nrpn, pitchBend, channelPressure or polyPressure), "
				"channel (0 to 15), number, valueMode (absolute, or what a cc of an endless encoder sends: "
				"relativeSignedBit, where 65 to 127 increase and 1 to 63 decrease, relativeBinaryOffset, where 65 to "
				"127 increase and 63 to 0 decrease, or relativeTwosComplement, where 1 to 64 increase and 127 to 65 "
				"decrease), minimum and maximum. keys and panel are only drawn. pages are the factory mapping pages: a "
				"name and mappings, by the control's name, as controllerSurface.map takes them. The user's ports, "
				"pages and mappings for the surface apply to it. script is the script that defines it; a surface "
				"without one stays until GNUbase ends. Emits controllerSurface.changed and returns the surface.",
				definitionSchema(), surfaceResult, false},
			[all](CommandContext& context)
			{
				const auto surface = std::make_shared<Surface>(readDefinition(context.parameters()));
				const auto known = std::find_if(all->surfaces.begin(), all->surfaces.end(),
					[&surface](const auto& each) { return each->id == surface->id; });
				if (known != all->surfaces.end())
				{
					Surface& old = **known;
					require(old.stale || old.script() == surface->script(),
						surface->id + " is already defined" +
							(old.script().empty() ? std::string() : " by " + old.script()));
					// An edit that came after the scripts read this one's script stays; the script is newer only
					// where the surface wasn't edited since they began to run.
					if (old.definition.value("editor", false) && all->running && old.editedSinceRun)
					{
						old.stale = false;
						connectPorts(*all, context);
						context.emit("controllerSurface.changed", {{"surface", old.id}});
						return stateOf(old, setupOf(*all, old.id));
					}
					const bool same = old.definition == surface->definition;
					surface->pages = old.pages; // for updatePages to keep the active one
					surface->page = old.page;
					if (same)
					{
						surface->undo = old.undo;
						surface->redo = old.redo;
						surface->learn = old.learn;
					}
				}
				else
				{
					require(all->surfaces.size() < g_maxControllerSurfaces,
						"at most " + std::to_string(g_maxControllerSurfaces) + " controller surfaces");
				}
				const Json setup = setupOf(*all, surface->id);
				updatePages(*surface, setup);
				if (known != all->surfaces.end())
					*known = surface;
				else
					all->surfaces.push_back(surface);
				connectPorts(*all, context);
				context.emit("controllerSurface.changed", {{"surface", surface->id}});
				return stateOf(*surface, setup);
			});
		engine.registerCommand(
			{"controllerSurface.create", 1,
				"Adds a controller surface that the MIDI Controller Surface Editor made (reference manual pp. 1020, "
				"1024-1026): a script in the controllers folder, which defines it and runs again when GNUbase starts, "
				"with vendor, model and creator, and the MIDI ports input and output the user picked. Special "
				"characters aren't allowed in them. The surface has no controls yet, and the scripts list names its "
				"script. Emits controllerSurface.changed and returns the surface.",
				objectSchema({{"vendor", nameSchema()}, {"model", nameSchema()},
								 {"creator", {{"type", "string"}, {"maxLength", 100}}}, {"input", portSchema()},
								 {"output", portSchema()}},
					{"vendor", "model"}),
				surfaceResult, false},
			[all](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string vendor = parameters.at("vendor").get<std::string>();
				const std::string model = parameters.at("model").get<std::string>();
				const std::string creator = parameters.value("creator", std::string());
				requirePlainName("vendor", vendor, false);
				requirePlainName("model", model, false);
				requirePlainName("creator", creator, true);
				const std::string id = vendor + "/" + model;
				require(std::none_of(all->surfaces.begin(), all->surfaces.end(),
							[&id](const auto& surface) { return surface->id == id; }),
					id + " is already defined");
				const std::string script = vendor + " " + model;
				const std::filesystem::path file = scriptPath(*all, script);
				require(!std::filesystem::exists(file), "a controller script named " + script + " already exists");
				std::error_code error;
				std::filesystem::create_directories(std::filesystem::u8path(all->folder), error);
				const Json definition = {{"vendor", vendor}, {"model", model}, {"creator", creator}, {"script", script},
					{"editor", true}, {"controls", Json::array()},
					{"pages", Json::array({{{"name", "Page 1"}, {"mappings", Json::object()}}})}};
				Surface surface = readDefinition(definition);
				Json setup = setupOf(*all, id);
				for (const char* key : {"input", "output"})
					if (parameters.contains(key))
						setup[key] = parameters.at(key);
				saveSetup(*all, id, setup);
				updatePages(surface, setup);
				writeEditorScript(*all, surface);
				auto created = std::make_shared<Surface>(std::move(surface));
				created->editedSinceRun = all->running;
				all->surfaces.push_back(created);
				listScript(*all, script, file);
				connectPorts(*all, context);
				context.emit("controllerSurface.changed", {{"surface", id}});
				return stateOf(*created, setup);
			});
		engine.registerCommand(
			{"controllerSurface.addControl", 1,
				"Adds controls to a controller surface that the MIDI Controller Surface Editor made (reference manual "
				"pp. 1027-1032): control is one, or controls several in one undo step. Each has a name, type, place "
				"(x, "
				"y, width, height), transmit, shape (rectangular or circular), first and last key for piano keys, and "
				"message as controllerSurface.define takes them. The surface's script is written again. Emits "
				"controllerSurface.changed and returns the surface.",
				objectSchema(
					{{"surface", surfaceName}, {"control", controlSchema()},
						{"controls", {{"type", "array"}, {"maxItems", g_maxControls}, {"items", controlSchema()}}}},
					{"surface"}),
				surfaceResult, false},
			[all](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Surface& surface = findSurface(*all, parameters.at("surface").get<std::string>());
				requireEditable(surface);
				require(parameters.contains("control") != parameters.contains("controls"),
					"addControl takes a control or a list of controls");
				std::vector<Json> controls;
				if (parameters.contains("controls"))
				{
					for (const Json& each : parameters.at("controls"))
						controls.push_back(each);
				}
				else
				{
					controls.push_back(parameters.at("control"));
				}
				require(!controls.empty(), "at least one control is needed");
				Json candidate = surface.definition;
				for (const Json& control : controls)
				{
					const auto name = control.at("name").get<std::string>();
					const bool taken = std::any_of(surface.controls.begin(), surface.controls.end(),
						[&name](const Control& each) { return each.name == name; });
					const bool inList = std::any_of(candidate.at("controls").begin(), candidate.at("controls").end(),
						[&name](const Json& each) { return each.value("name", std::string()) == name; });
					require(!taken && !inList, surface.id + " has a control " + name + " already");
					require(candidate.at("controls").size() < g_maxControls,
						"at most " + std::to_string(g_maxControls) + " controls");
					candidate.at("controls").push_back(control);
				}
				setDefinition(*all, surface, candidate, true);
				context.emit("controllerSurface.changed", {{"surface", surface.id}});
				return stateOf(surface, setupOf(*all, surface.id));
			});
		engine.registerCommand(
			{"controllerSurface.updateControl", 1,
				"Changes a control of a controller surface that the MIDI Controller Surface Editor made (reference "
				"manual pp. 1027-1032): changes has any of x, y, width, height, transmit, shape, firstKey, lastKey or "
				"message, as controllerSurface.define takes them. The surface's script is written again. Emits "
				"controllerSurface.changed and returns the surface.",
				objectSchema({{"surface", surfaceName}, {"control", surfaceName}, {"changes", controlChangeSchema()}},
					{"surface", "control", "changes"}),
				surfaceResult, false},
			[all](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Surface& surface = findSurface(*all, parameters.at("surface").get<std::string>());
				requireEditable(surface);
				const auto name = parameters.at("control").get<std::string>();
				Json candidate = surface.definition;
				Json* target = nullptr;
				for (Json& control : candidate.at("controls"))
					if (control.at("name") == name)
						target = &control;
				require(target != nullptr, surface.id + " has no control " + name);
				for (const auto& [key, value] : parameters.at("changes").items())
					(*target)[key] = value;
				setDefinition(*all, surface, candidate, true);
				context.emit("controllerSurface.changed", {{"surface", surface.id}});
				return stateOf(surface, setupOf(*all, surface.id));
			});
		engine.registerCommand(
			{"controllerSurface.removeControl", 1,
				"Removes a control from a controller surface that the MIDI Controller Surface Editor made (reference "
				"manual p. 1028). The user's mappings of it wait for it to come back. The surface's script is written "
				"again. Emits controllerSurface.changed and returns the surface.",
				objectSchema({{"surface", surfaceName}, {"control", surfaceName}}, {"surface", "control"}),
				surfaceResult, false},
			[all](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Surface& surface = findSurface(*all, parameters.at("surface").get<std::string>());
				requireEditable(surface);
				const auto name = parameters.at("control").get<std::string>();
				Json candidate = surface.definition;
				Json& controls = candidate.at("controls");
				const auto found = std::find_if(controls.begin(), controls.end(),
					[&name](const Json& control) { return control.at("name") == name; });
				require(found != controls.end(), surface.id + " has no control " + name);
				controls.erase(found);
				for (Json& page : candidate.at("pages"))
					if (const auto mappings = page.find("mappings"); mappings != page.end() && mappings->is_object())
						mappings->erase(name);
				setDefinition(*all, surface, candidate, true);
				context.emit("controllerSurface.changed", {{"surface", surface.id}});
				return stateOf(surface, setupOf(*all, surface.id));
			});
		engine.registerCommand(
			{"controllerSurface.undo", 1,
				"Undoes the last edit of a controller surface that the MIDI Controller Surface Editor made (reference "
				"manual p. 1026). Its script is written again. Emits controllerSurface.changed and returns the "
				"surface.",
				objectSchema({{"surface", surfaceName}}, {"surface"}), surfaceResult, false},
			[all](CommandContext& context)
			{
				Surface& surface = findSurface(*all, context.parameters().at("surface").get<std::string>());
				requireEditable(surface);
				require(!surface.undo.empty(), "nothing to undo on " + surface.id);
				const Json previous = surface.undo.back();
				const Json current = surface.definition;
				setDefinition(*all, surface, previous, false);
				surface.undo.pop_back();
				surface.redo.push_back(current);
				context.emit("controllerSurface.changed", {{"surface", surface.id}});
				return stateOf(surface, setupOf(*all, surface.id));
			});
		engine.registerCommand(
			{"controllerSurface.redo", 1,
				"Redoes the edit of a controller surface that the MIDI Controller Surface Editor made that undo took "
				"back (reference manual p. 1026). Its script is written again. Emits controllerSurface.changed and "
				"returns the surface.",
				objectSchema({{"surface", surfaceName}}, {"surface"}), surfaceResult, false},
			[all](CommandContext& context)
			{
				Surface& surface = findSurface(*all, context.parameters().at("surface").get<std::string>());
				requireEditable(surface);
				require(!surface.redo.empty(), "nothing to redo on " + surface.id);
				const Json next = surface.redo.back();
				const Json current = surface.definition;
				setDefinition(*all, surface, next, false);
				surface.redo.pop_back();
				surface.undo.push_back(current);
				if (surface.undo.size() > g_maxUndo)
					surface.undo.erase(surface.undo.begin());
				context.emit("controllerSurface.changed", {{"surface", surface.id}});
				return stateOf(surface, setupOf(*all, surface.id));
			});
		engine.registerCommand(
			{"controllerSurface.learn", 1,
				"Waits for the next message on a controller surface's input to give to a control of a surface that the "
				"MIDI Controller Surface Editor made (MIDI Learn, MIDI Monitor; reference manual pp. 1028, 1031): its "
				"status, channel and number. control names an existing control, or with type, x, y, width and height "
				"the control that the message adds. Without control, learning ends. The surface's script is written "
				"again. Emits controllerSurface.changed and returns the surface.",
				objectSchema({{"surface", surfaceName}, {"control", {{"type", {"string", "null"}}}},
								 {"type", {{"type", "string"}, {"enum", g_controlTypes}}}, {"x", lengthSchema()},
								 {"y", lengthSchema()}, {"width", lengthSchema()}, {"height", lengthSchema()}},
					{"surface"}),
				surfaceResult, false},
			[all](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Surface& surface = findSurface(*all, parameters.at("surface").get<std::string>());
				requireEditable(surface);
				const auto named = parameters.find("control");
				if (named == parameters.end() || named->is_null())
				{
					surface.learn.reset();
					context.emit("controllerSurface.changed", {{"surface", surface.id}});
					return stateOf(surface, setupOf(*all, surface.id));
				}
				const auto name = named->get<std::string>();
				require(!name.empty(), "a control's name is needed");
				if (const Control* const existing = findControl(surface, name); existing != nullptr)
				{
					require(existing->type != "keys" && existing->type != "panel",
						name + " is only drawn, so it has no message to learn");
					surface.learn = LearnRequest{name, false, Json()};
				}
				else
				{
					require(parameters.contains("type"), name + " doesn't exist, so type is needed to add it");
					const auto type = parameters.at("type").get<std::string>();
					require(type != "keys" && type != "panel", name + " is only drawn, so it has no message to learn");
					require(surface.definition.at("controls").size() < g_maxControls,
						"at most " + std::to_string(g_maxControls) + " controls");
					Json control = {{"name", name}, {"type", type}};
					for (const char* key : {"x", "y", "width", "height"})
						if (parameters.contains(key))
							control[key] = parameters.at(key);
					Json candidate = surface.definition;
					candidate.at("controls").push_back(control);
					readDefinition(candidate);
					surface.learn = LearnRequest{name, true, std::move(control)};
				}
				context.emit("controllerSurface.changed", {{"surface", surface.id}});
				return stateOf(surface, setupOf(*all, surface.id));
			});
		engine.registerCommand(
			{"controllerSurface.remove", 1,
				"Removes a controller surface that is disconnected (Remove Controller Surface, reference manual pp. "
				"1032, 1043), with its saved settings; the script of a surface that the MIDI Controller Surface Editor "
				"made goes too, and the scripts list no longer has it. Emits controllerSurface.changed.",
				objectSchema({{"surface", surfaceName}}, {"surface"}), objectSchema(Json::object()), false},
			[all](CommandContext& context)
			{
				const std::string named = context.parameters().at("surface").get<std::string>();
				const Surface& surface = findSurface(*all, named);
				require(!surface.connected, surface.id + " is connected, so it can't be removed");
				const std::string id = surface.id;
				const bool edited = surface.definition.value("editor", false);
				const std::string script = surface.script();
				eraseSetup(*all, id);
				if (edited && !script.empty() && !all->folder.empty())
				{
					std::error_code error;
					const std::filesystem::path file = scriptPath(*all, script);
					if (std::filesystem::exists(file))
						std::filesystem::remove(file, error);
					if (error)
						throw CommandError("can't remove the controller script " + script + ": " + error.message());
				}
				all->surfaces.erase(std::remove_if(all->surfaces.begin(), all->surfaces.end(),
										[&id](const auto& each) { return each->id == id; }),
					all->surfaces.end());
				if (edited && !script.empty())
					unlistScript(*all, script);
				connectPorts(*all, context);
				context.emit("controllerSurface.changed", {{"surface", id}});
				return Json::object();
			});
		engine.registerCommand(
			{"controllerSurface.importScript", 1,
				"Imports a controller script from a .lua file into the controllers folder (Import Script, reference "
				"manual p. 1021), where the scripts run on controllerSurface.reload, which it announces. Returns the "
				"script's name and file.",
				objectSchema({{"path", {{"type", "string"}}}}, {"path"}),
				objectSchema({{"script", {{"type", "string"}}}, {"file", {{"type", "string"}}}}, {"script", "file"}),
				false},
			[all](CommandContext& context)
			{
				const auto path = context.parameters().at("path").get<std::string>();
				const std::filesystem::path source = std::filesystem::u8path(path);
				require(source.extension() == ".lua", "only .lua controller scripts can be imported");
				const std::optional<std::string> contents = files::readFile(source);
				require(contents.has_value(), "can't read the script file " + path);
				const std::string name = source.stem().u8string();
				require(!name.empty() && name.find_first_of("/\\") == std::string::npos &&
						name.find("..") == std::string::npos,
					"invalid controller script name " + name);
				const std::filesystem::path target = scriptPath(*all, name);
				require(!std::filesystem::exists(target), "a controller script named " + name + " already exists");
				std::error_code error;
				std::filesystem::create_directories(std::filesystem::u8path(all->folder), error);
				try
				{
					files::writeAtomically(target, *contents);
				}
				catch (const std::exception& writeError)
				{
					throw CommandError("can't import the controller script " + name + ": " + writeError.what());
				}
				context.emit("controllerSurface.reload");
				return Json{{"script", name}, {"file", target.u8string()}};
			});
		engine.registerCommand(
			{"controllerSurface.exportScript", 1,
				"Exports a controller script to a file (Export Script, reference manual p. 1045). Returns the path it "
				"wrote.",
				objectSchema({{"script", {{"type", "string"}}}, {"path", {{"type", "string"}}}}, {"script", "path"}),
				objectSchema({{"path", {{"type", "string"}}}}, {"path"}), false},
			[all](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto script = parameters.at("script").get<std::string>();
				require(!script.empty() && script.find_first_of("/\\") == std::string::npos &&
						script.find("..") == std::string::npos,
					"invalid controller script name " + script);
				const std::optional<std::string> contents = files::readFile(scriptPath(*all, script));
				require(contents.has_value(), "no controller script " + script);
				const auto path = parameters.at("path").get<std::string>();
				require(!path.empty(), "a path to export to is needed");
				const std::filesystem::path target = std::filesystem::u8path(path);
				try
				{
					files::writeAtomically(target, *contents);
				}
				catch (const std::exception& error)
				{
					throw CommandError("can't export the controller script " + script + ": " + error.what());
				}
				return Json{{"path", target.u8string()}};
			});
		engine.registerCommand(
			{"controllerSurface.deleteScript", 1,
				"Deletes a controller script from the controllers folder (Delete Script, reference manual p. 1046), "
				"removes its surfaces with their saved settings and the script from the scripts list, and announces "
				"controllerSurface.changed.",
				objectSchema({{"script", {{"type", "string"}}}}, {"script"}), objectSchema(Json::object()), false},
			[all](CommandContext& context)
			{
				const auto script = context.parameters().at("script").get<std::string>();
				require(!script.empty() && script.find_first_of("/\\") == std::string::npos &&
						script.find("..") == std::string::npos,
					"invalid controller script name " + script);
				const std::filesystem::path file = scriptPath(*all, script);
				require(std::filesystem::exists(file), "no controller script " + script);
				std::error_code error;
				std::filesystem::remove(file, error);
				if (error)
					throw CommandError("can't delete the controller script " + script + ": " + error.message());
				all->surfaces.erase(std::remove_if(all->surfaces.begin(), all->surfaces.end(),
										[&script, all](const auto& surface)
										{
											if (surface->script() != script)
												return false;
											eraseSetup(*all, surface->id);
											return true;
										}),
					all->surfaces.end());
				unlistScript(*all, script);
				connectPorts(*all, context);
				context.emit("controllerSurface.changed", {{"surface", nullptr}});
				return Json::object();
			});
		engine.registerCommand(
			{"controllerSurface.reload", 1,
				"Runs the controller scripts again (Reload Scripts, reference manual p. 1018), and those that are new. "
				"Announces controllerSurface.reload, on which GNUbase runs them outside the engine; "
				"controllerSurface.changed follows once they ran, and controllerSurface.list has their errors.",
				objectSchema(Json::object()), objectSchema(Json::object()), false},
			[](CommandContext& context)
			{
				context.emit("controllerSurface.reload");
				return Json::object();
			});
		engine.registerCommand(
			{"controllerSurface.setScripts", 1,
				"For what runs the controller scripts: with scripts null, that it begins to run them, and with the "
				"scripts, that it ran them. The surfaces of scripts that weren't defined again in between go. Emits "
				"controllerSurface.changed.",
				objectSchema(
					{{"scripts", {{"type", {"array", "null"}}, {"items", scriptsSchema().at("items")}}}}, {"scripts"}),
				objectSchema(Json::object()), false},
			[all](CommandContext& context)
			{
				const Json& scripts = context.parameters().at("scripts");
				all->running = scripts.is_null();
				if (all->running)
				{
					for (const auto& surface : all->surfaces)
					{
						surface->stale = !surface->script().empty();
						surface->editedSinceRun = false;
					}
				}
				else
				{
					all->scripts = scripts;
					all->surfaces.erase(std::remove_if(all->surfaces.begin(), all->surfaces.end(),
											[](const auto& surface) { return surface->stale; }),
						all->surfaces.end());
					connectPorts(*all, context);
				}
				context.emit("controllerSurface.changed", {{"surface", nullptr}});
				return Json::object();
			});
		engine.registerCommand(
			{"controllerSurface.set", 1,
				"Changes what is set for a controller surface: its MIDI ports, input and output (keys backend/in/id "
				"and backend/out/id, empty for none, or null to detect them by the script's detect), enabled (Disable "
				"Controller Script, reference manual p. 1046: a disabled surface doesn't take its ports) and page, "
				"the active mapping page (p. 1016), which isn't saved. The rest is saved globally in the settings "
				"folder. Emits controllerSurface.changed and returns the surface.",
				objectSchema({{"surface", surfaceName}, {"input", portSchema()}, {"output", portSchema()},
								 {"enabled", {{"type", "boolean"}}}, {"page", {{"type", "string"}}}},
					{"surface"}),
				surfaceResult, false},
			[all](CommandContext& context)
			{
				return changeSetup(*all, context,
					[&context](Surface& surface, Json& setup)
					{
						const Json& parameters = context.parameters();
						const size_t page = pageParameter(surface, parameters);
						for (const char* key : {"input", "output", "enabled"})
							if (parameters.contains(key))
								setup[key] = parameters.at(key);
						showPage(surface, page, context);
					});
			});
		Json mapProperties = mappingProperties();
		mapProperties["surface"] = mapProperties["page"] = mapProperties["control"] = surfaceName;
		engine.registerCommand(
			{"controllerSurface.map", 1,
				"Maps a control of a surface to a function (Apply Mapping, reference manual pp. 1022, 1033-1038) on a "
				"mapping page, the active one when left out, in place of the mapping it has there. target is {type: "
				"\"parameter\", channel, target}, a channel parameter as parameter.list names it, with channel the "
				"channel's position among the mixer's channels (the tracks that have a channel, in the track list's "
				"order, from 0) or null for the focused track (genericRemote.focus), {type: \"command\", command, "
				"parameters}, any engine command, {type: \"uiCommand\", command, parameters}, a command of the user "
				"interface that a key command can run, which the event controllerSurface.uiCommand hands on, or {type: "
				"\"page\"} with page, the mapping page to show, or step, how many pages to go on. mode says how the "
				"control takes a parameter over: jump at once (the default), pickup once it reaches the parameter's "
				"value, scaled moves both towards each other, and toggle switches between minimum and maximum with "
				"each press. pickup and scaled are for controls that stay where the user left them; one that follows "
				"the feedback, such as a motor fader or an encoder with an LED ring, uses jump, or transmit = false "
				"in its definition. minimum and maximum, from 0 to 1, are the part of the parameter's range that the "
				"control covers; minimum above maximum turns it around. Commands and pages run on a press: any value "
				"above the minimum of a button or pad (for messages other than note and cc only when it leaves the "
				"minimum), a knob or fader that goes into its upper half, an encoder's turn to the right. It is saved "
				"globally in the settings folder. Emits controllerSurface.changed and returns "
				"the surface.",
				objectSchema(mapProperties, {"surface", "control", "target"}), surfaceResult, false},
			[all](CommandContext& context)
			{
				return changeSetup(*all, context,
					[&context](const Surface& surface, Json& setup)
					{
						Json mapping = context.parameters();
						const std::string& page = surface.pages.at(pageParameter(surface, mapping)).name;
						const auto control = mapping.at("control").get<std::string>();
						for (const char* key : {"surface", "page", "control"})
							mapping.erase(key);
						savedPage(setup, page).at("mappings")[control] =
							completeMapping(surface, control, std::move(mapping));
					});
			});
		engine.registerCommand(
			{"controllerSurface.pick", 1,
				"Picks a parameter for a mapping (Pick for MIDI Remote Mapping, reference manual pp. 1022, 1035): the "
				"parameter of a track's channel, with target as parameter.list names it. Announces "
				"controllerSurface.picked with what it returns, on which the user interface shows the function in the "
				"MIDI Remote Mapping Assistant: target, the mapping's target as controllerSurface.map takes it, and "
				"name, the parameter's name. Changes no mapping.",
				objectSchema({{"track", {{"type", "integer"}, {"minimum", 1}}}, {"target", {{"type", "object"}}}},
					{"track", "target"}),
				objectSchema({{"target", targetSchema()}, {"name", {{"type", "string"}}}}, {"target", "name"}), false},
			[&model](CommandContext& context)
			{
				const Project& project = model.project();
				const auto track = context.parameters().at("track").get<ObjectId>();
				const auto found = project.trackById.find(track);
				if (found == project.trackById.end() || found->second.channel == 0)
					throw CommandError("no track " + std::to_string(track) + " with a channel");
				const Json& target = context.parameters().at("target");
				const Json parameter =
					context.call("parameter.get", {{"channel", found->second.channel}, {"target", target}});
				size_t position = 0; // among the mixer's channels, as channelAt counts them
				for (const ObjectId id : project.trackOrder())
				{
					if (id == track)
						break;
					position += project.trackById.at(id).channel != 0 ? 1 : 0;
				}
				Json picked = {{"target", {{"type", "parameter"}, {"channel", position}, {"target", target}}},
					{"name", parameter.at("parameter").at("name")}};
				context.emit("controllerSurface.picked", picked);
				return picked;
			});
		engine.registerCommand(
			{"controllerSurface.unmap", 1,
				"Removes the user's mapping of a control (reference manual p. 1023) from a mapping page, the active "
				"one "
				"when left out. The script's own mapping of the control, which can't be removed, applies again. Emits "
				"controllerSurface.changed and returns the surface.",
				objectSchema({{"surface", surfaceName}, {"page", surfaceName}, {"control", surfaceName}},
					{"surface", "control"}),
				surfaceResult, false},
			[all](CommandContext& context)
			{
				return changeSetup(*all, context,
					[&context](const Surface& surface, Json& setup)
					{
						const Json& parameters = context.parameters();
						const std::string& page = surface.pages.at(pageParameter(surface, parameters)).name;
						const auto control = parameters.at("control").get<std::string>();
						require(savedPage(setup, page).at("mappings").erase(control) != 0,
							control + " has no mapping of the user's on " + page);
					});
			});
		engine.registerCommand(
			{"controllerSurface.addPage", 1,
				"Adds a mapping page to a surface (reference manual p. 1036), empty or with the mappings of the page "
				"copyOf. It is saved globally in the settings folder. Emits controllerSurface.changed and returns the "
				"surface.",
				objectSchema(
					{{"surface", surfaceName}, {"page", nameSchema()}, {"copyOf", surfaceName}}, {"surface", "page"}),
				surfaceResult, false},
			[all](CommandContext& context)
			{
				return changeSetup(*all, context,
					[&context](const Surface& surface, Json& setup)
					{
						const Json& parameters = context.parameters();
						const auto name = parameters.at("page").get<std::string>();
						requireNewPage(surface, name);
						require(surface.pages.size() < g_maxPages,
							"at most " + std::to_string(g_maxPages) + " mapping pages");
						Json mappings = Json::object();
						if (parameters.contains("copyOf"))
							mappings = surface.pages.at(pageIndex(surface, parameters.at("copyOf").get<std::string>()))
										   .mappings;
						for (Json& mapping : mappings)
							mapping.erase("user");
						savedPage(setup, name)["mappings"] = std::move(mappings);
					});
			});
		engine.registerCommand(
			{"controllerSurface.renamePage", 1,
				"Renames a mapping page that the user added (reference manual p. 1036). Emits "
				"controllerSurface.changed and returns the surface.",
				objectSchema({{"surface", surfaceName}, {"page", surfaceName}, {"name", nameSchema()}},
					{"surface", "page", "name"}),
				surfaceResult, false},
			[all](CommandContext& context)
			{
				return changeSetup(*all, context,
					[&context](Surface& surface, Json& setup)
					{
						const auto page = context.parameters().at("page").get<std::string>();
						const auto name = context.parameters().at("name").get<std::string>();
						requireUserPage(surface, page);
						if (name == page)
							return;
						requireNewPage(surface, name);
						savedPage(setup, page)["name"] = name;
						surface.pages.at(pageIndex(surface, page)).name = name; // it stays the active one
					});
			});
		engine.registerCommand(
			{"controllerSurface.removePage", 1,
				"Removes a mapping page that the user added, with its mappings (reference manual p. 1036). Emits "
				"controllerSurface.changed and returns the surface.",
				objectSchema({{"surface", surfaceName}, {"page", surfaceName}}, {"surface", "page"}), surfaceResult,
				false},
			[all](CommandContext& context)
			{
				return changeSetup(*all, context,
					[&context](const Surface& surface, Json& setup)
					{
						const auto name = context.parameters().at("page").get<std::string>();
						requireUserPage(surface, name);
						Json& pages = setup.at("pages");
						pages.erase(std::find_if(
							pages.begin(), pages.end(), [&name](const Json& page) { return page.at("name") == name; }));
					});
			});
		const Json eventSchema = objectSchema({{"status", {{"type", "integer"}, {"minimum", 0x80}, {"maximum", 0xE0}}},
												  {"channel", {{"type", "integer"}, {"minimum", 0}, {"maximum", 15}}},
												  {"data1", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
												  {"data2", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
												  {"port", {{"type", "integer"}, {"minimum", 0}}}},
			{"status", "channel", "data1", "data2"});
		engine.registerCommand(
			{"controllerSurface.remoteInput", 1,
				"The channel messages that came in on the controller surfaces' MIDI inputs, as the audio engine "
				"reports "
				"them: each has its status (0x80 to 0xE0, the message type without the channel), channel (0 to 15), "
				"data1 and data2 (0 to 127; a pitch bend's low and high bytes) and the port it came from as the audio "
				"engine tags it, whose surfaces take it. With surface, that surface takes the messages without a port, "
				"e.g. to move its controls without the device. A message moves the controls that it belongs to, and "
				"their mappings on the active page act: parameter changes are undo steps of "
				"controllerSurface.setParameters, a command runs as if called, and one that fails announces "
				"controllerSurface.failed with the surface, control, command and error and leaves the rest. "
				"controllerSurface.touched announces the last control that moved on each surface. time, in ms, is when "
				"the messages came in (now when left out).",
				objectSchema({{"events", {{"type", "array"}, {"items", eventSchema}}}, {"surface", surfaceName},
								 {"time", {{"type", "number"}}}},
					{"events"}),
				objectSchema(Json::object()), false},
			[all](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto named = parameters.value("surface", std::string());
				if (!named.empty())
					findSurface(*all, named);
				Input input(context);
				for (const Json& each : parameters.at("events"))
				{
					const InputMessage message{each.at("status").get<int>(), each.at("channel").get<int>(),
						each.at("data1").get<int>(), each.at("data2").get<int>()};
					const auto port = each.value("port", uint64_t{0});
					const auto surfaces = all->surfaces; // which a command that a control runs may change
					for (const auto& surface : surfaces)
						if (surface->enabled &&
							(port != 0 ? port == chordPadPortHash(surface->input) : surface->id == named))
						{
							if (learnMessage(context, *all, *surface, message))
								continue;
							input.take(*surface, message);
						}
				}
				input.finish();
				return Json::object();
			});
		model.addEdit(
			engine,
			{"controllerSurface.setParameters", 1,
				"Changes channel parameters for the controller surfaces: each change names the surface and the control "
				"it came from, channel (the channel's position among the mixer's channels, from 0, or null for the "
				"focused track), the parameter's target as parameter.list names it, mode (jump, pickup, scaled or "
				"toggle as in controllerSurface.map, or relative, with amount the share of the way to move by), "
				"amount, the control's position from 0 to 1, and minimum and maximum, the part of the parameter's "
				"range it covers. Changes of channels and parameters that don't exist are skipped, and so are those "
				"of a control that hasn't reached its parameter yet. Each is a parameter.set. Returns how many it "
				"applied. " +
					std::string(g_remoteMovementText),
				objectSchema(
					{{"changes",
						 {{"type", "array"},
							 {"items",
								 objectSchema(
									 {{"surface", surfaceName}, {"control", surfaceName},
										 {"channel", {{"type", {"integer", "null"}}, {"minimum", 0}}},
										 {"target", {{"type", "object"}}},
										 {"mode",
											 {{"type", "string"},
												 {"enum", {"jump", "pickup", "scaled", "toggle", "relative"}}}},
										 {"amount", {{"type", "number"}}}, {"minimum", shareSchema()},
										 {"maximum", shareSchema()}},
									 {"surface", "control", "channel", "target", "mode", "amount", "minimum",
										 "maximum"})}}},
						{"time", {{"type", "number"}}}},
					{"changes"}),
				objectSchema({{"applied", {{"type", "integer"}}}}, {"applied"}), false},
			"Remote control",
			[&model, all](Project& project, CommandContext& context)
			{
				int applied = 0;
				for (const Json& change : context.parameters().at("changes"))
					applied += changeParameter(model, *all, project, context, change) ? 1 : 0;
				if (applied == 0)
					context.markUnchanged();
				return Json{{"applied", applied}};
			},
			[&model](const Json& parameters) { return model.remoteMovement(parameters); });
		model.addRemoteFeedback([&model, all](CommandContext& context) { sendFeedback(model, *all, context); });
	}
}
