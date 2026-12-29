// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/remotecontroleditor.h"

#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/processors/builtin.h"
#include "engine/settings/store.h"
#include "plugin/extensions.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::midi
{
	namespace
	{
		constexpr size_t g_maxPages = 32;
		constexpr size_t g_maxCells = 8;
		constexpr size_t g_maxSwitches = 8;
		constexpr size_t g_maxLabelLong = 128;

		// The hardware controller types that the editor offers (p. 1083, "Add New Hardware Layout").
		struct Hardware
		{
			const char* id;
			const char* name;
		};
		constexpr std::array<Hardware, 1> g_hardware = {{{"mackieControl", "Mackie Control"}}};

		// The control styles of knobs and switches (pp. 1085-1086).
		constexpr std::array<const char*, 7> g_knobTypes = {"standard", "toggleSwitch", "ledRing",
			"ledRingCounterClockwise", "centerWidth", "centerNeutral", "singleDot"};
		constexpr std::array<const char*, 6> g_switchTypes = {"momentary", "increasingStepwise", "decreasingStepwise",
			"increasingStepwiseCycle", "decreasingStepwiseCycle", "smartSwitch"};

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

		Json idSchema()
		{
			return {{"type", "integer"}, {"minimum", 1}};
		}

		Json hardwareIds()
		{
			Json ids = Json::array();
			for (const Hardware& hardware : g_hardware)
				ids.push_back(hardware.id);
			return ids;
		}

		Json labelSchema()
		{
			return objectSchema({{"long", {{"type", "string"}, {"maxLength", g_maxLabelLong}}},
									{"short", {{"type", "string"}, {"maxLength", 8}}},
									{"tiny", {{"type", "string"}, {"maxLength", 4}}}},
				{"long", "short", "tiny"});
		}

		Json controlSchema(const Json& types)
		{
			return objectSchema(
				{{"parameter", {{"type", {"integer", "null"}}, {"minimum", 0}, {"maximum", 4294967295}}},
					{"type", {{"type", "string"}, {"enum", types}}}, {"invert", {{"type", "boolean"}}},
					{"hideWhenInactive", {{"type", "boolean"}}}},
				{"parameter", "type", "invert", "hideWhenInactive"});
		}

		Json cellSchema()
		{
			return objectSchema(
				{{"label", labelSchema()}, {"knob", controlSchema(g_knobTypes)},
					{"switches",
						{{"type", "array"}, {"maxItems", g_maxSwitches}, {"items", controlSchema(g_switchTypes)}}}},
				{"label", "knob", "switches"});
		}

		Json pageSchema()
		{
			return objectSchema(
				{{"cells", {{"type", "array"}, {"minItems", 1}, {"maxItems", g_maxCells}, {"items", cellSchema()}}}},
				{"cells"});
		}

		Json layoutSchema()
		{
			return objectSchema(
				{{"hardware", {{"type", "string"}, {"enum", hardwareIds()}}},
					{"pages", {{"type", "array"}, {"minItems", 1}, {"maxItems", g_maxPages}, {"items", pageSchema()}}}},
				{"hardware", "pages"});
		}

		Json layoutsSchema()
		{
			return {{"type", "array"}, {"maxItems", g_hardware.size()}, {"uniqueBy", "hardware"},
				{"items", layoutSchema()}};
		}

		Json parameterSchema()
		{
			return objectSchema(
				{{"id", {{"type", "integer"}, {"minimum", 0}}}, {"name", {{"type", "string"}}}}, {"id", "name"});
		}

		Json hardwareSchema()
		{
			return objectSchema({{"id", {{"type", "string"}}}, {"name", {{"type", "string"}}}}, {"id", "name"});
		}

		Json stateSchema()
		{
			return objectSchema({{"plugin", {{"type", "string"}}}, {"name", {{"type", "string"}}},
									{"parameters", {{"type", "array"}, {"items", parameterSchema()}}},
									{"hardware", {{"type", "array"}, {"items", hardwareSchema()}}},
									{"layouts", layoutsSchema()}, {"factory", layoutsSchema()}},
				{"plugin", "name", "parameters", "hardware", "layouts", "factory"});
		}

		// The saved layouts, by the plugin id that the slots store ("<format>:<id>"), in the settings folder.
		const settings::Format& editorFormat()
		{
			static const settings::Format format{"remote-control-editor", 1,
				{{"remoteControlEditor.layouts",
					"The Remote Control Editor's layouts (remoteControlEditor.set, "
					"docs/features/remote-control-editor.md), "
					"by the plugin id that the slots store (<format>:<id>): for each hardware controller type, the "
					"pages "
					"of cells that map its controls to the plugin's parameters.",
					{{"type", "object"}, {"additionalProperties", layoutsSchema()}}, Json::object()}},
				{}};
			return format;
		}

		// A plugin in a slot that the editor can show: an insert slot, or a hosted instrument (whose slot is its
		// channel's id, #73).
		struct EditorSlot
		{
			ObjectId id = 0;
			std::string plugin;
			std::string name;
		};

		EditorSlot findEditorSlot(const ProjectModel& model, const Json& parameters)
		{
			const Project& project = model.project();
			const auto id = parameters.at("slot").get<ObjectId>();
			if (const auto slot = project.slots.find(id); slot != project.slots.end())
				return {id, slot->second.plugin, slot->second.name.empty() ? slot->second.plugin : slot->second.name};
			const auto channel = project.channels.find(id);
			require(channel != project.channels.end(), "no slot " + std::to_string(id));
			const auto track = project.trackById.find(channel->second.track);
			require(track != project.trackById.end() && hostsInstrument(track->second.type) &&
					!channel->second.instrument.empty() &&
					processors::findBuiltin(channel->second.instrument) == nullptr &&
					isPluginId(channel->second.instrument),
				"channel " + std::to_string(id) + " has no hosted instrument");
			return {id, channel->second.instrument, model.instrumentName(channel->second.instrument)};
		}

		struct Parameter
		{
			uint32_t id = 0;
			std::string name;
		};

		// The plugin's parameters that a layout can assign, as parameter.list names them for an insert slot or a hosted
		// instrument.
		std::vector<Parameter> assignableParameters(const Project& project, const EditorSlot& slot)
		{
			std::vector<Parameter> parameters;
			std::set<uint32_t> listed;
			if (const processors::BuiltinInfo* builtin = processors::findBuiltinPlugin(slot.plugin))
				for (const processors::ParameterInfo& parameter : builtin->parameters)
				{
					listed.insert(parameter.id);
					parameters.push_back({parameter.id, parameter.name});
				}
			if (const auto reported = project.pluginParameters.find(slot.id);
				reported != project.pluginParameters.end())
				for (const PluginParameter& parameter : reported->second)
				{
					if (listed.count(parameter.id) != 0 || !parameter.automatable || parameter.hidden ||
						parameter.readOnly)
						continue;
					parameters.push_back({parameter.id, parameter.name});
				}
			return parameters;
		}

		// The long label a cell schema allows: at most 128 characters, cut as JSON Schema counts them.
		std::string clipLabel(const std::string& text)
		{
			size_t characters = 0;
			for (size_t at = 0; at < text.size(); ++at)
			{
				if ((static_cast<unsigned char>(text.at(at)) & 0xC0U) == 0x80U)
					continue;
				if (characters == g_maxLabelLong)
					return text.substr(0, at);
				++characters;
			}
			return text;
		}

		Json cellOf(const Json& parameter, const std::string& name, const char* type)
		{
			return {{"label", {{"long", clipLabel(name)}, {"short", ""}, {"tiny", ""}}},
				{"knob", {{"parameter", parameter}, {"type", type}, {"invert", false}, {"hideWhenInactive", false}}},
				{"switches", Json::array()}};
		}

		// The default factory layout of a hardware type: the plugin's remote control pages for the device, one cell
		// per control with the page's parameter, or else pages of 8 of its assignable parameters; a cell without a
		// parameter stays empty. At most 32 pages, as the layout schema allows.
		Json factoryPages(const ProjectModel& model, const EditorSlot& slot, const std::vector<Parameter>& parameters)
		{
			std::map<uint32_t, std::string> names;
			for (const Parameter& parameter : parameters)
				names.emplace(parameter.id, parameter.name);
			Json pages = Json::array();
			if (const auto& remote = model.slotRemoteControls())
				for (const plugin::RemoteControlsPage& page : remote(slot.id))
				{
					if (page.forPreset)
						continue;
					if (pages.size() == g_maxPages)
						break;
					Json cells = Json::array();
					for (size_t index = 0; index < g_maxCells; ++index)
					{
						const uint32_t id = page.params.at(index);
						const auto name = names.find(id);
						if (id == plugin::g_noParam || name == names.end())
							cells.push_back(cellOf(Json(nullptr), std::string(), "standard"));
						else
							cells.push_back(cellOf(id, name->second, "standard"));
					}
					pages.push_back({{"cells", std::move(cells)}});
				}
			if (pages.empty())
				for (size_t first = 0; first < parameters.size() && pages.size() < g_maxPages; first += g_maxCells)
				{
					Json cells = Json::array();
					for (size_t index = 0; index < g_maxCells; ++index)
					{
						const size_t at = first + index;
						if (at < parameters.size())
							cells.push_back(cellOf(parameters.at(at).id, parameters.at(at).name, "standard"));
						else
							cells.push_back(cellOf(Json(nullptr), std::string(), "standard"));
					}
					pages.push_back({{"cells", std::move(cells)}});
				}
			if (pages.empty())
			{
				Json cells = Json::array();
				for (size_t index = 0; index < g_maxCells; ++index)
					cells.push_back(cellOf(Json(nullptr), std::string(), "standard"));
				pages.push_back({{"cells", std::move(cells)}});
			}
			return pages;
		}

		Json factoryLayouts(const ProjectModel& model, const EditorSlot& slot, const std::vector<Parameter>& parameters)
		{
			Json factory = Json::array();
			for (const Hardware& hardware : g_hardware)
				factory.push_back({{"hardware", hardware.id}, {"pages", factoryPages(model, slot, parameters)}});
			return factory;
		}

		Json layoutsOf(const settings::Store& store, const std::string& plugin)
		{
			const Json& saved = store.value("remoteControlEditor.layouts");
			const auto found = saved.find(plugin);
			return found != saved.end() ? *found : Json::array();
		}

		Json stateOf(const ProjectModel& model, const settings::Store& store, const EditorSlot& slot)
		{
			const std::vector<Parameter> parameters = assignableParameters(model.project(), slot);
			Json listed = Json::array();
			for (const Parameter& parameter : parameters)
				listed.push_back({{"id", parameter.id}, {"name", parameter.name}});
			Json hardware = Json::array();
			for (const Hardware& type : g_hardware)
				hardware.push_back({{"id", type.id}, {"name", type.name}});
			return {{"plugin", slot.plugin}, {"name", slot.name}, {"parameters", std::move(listed)},
				{"hardware", std::move(hardware)}, {"layouts", layoutsOf(store, slot.plugin)},
				{"factory", factoryLayouts(model, slot, parameters)}};
		}

		// Checks that every parameter the layouts assign is one of the plugin's assignable parameters, or one that
		// the plugin's saved layouts already have: hidden, dropped or unloaded plugins keep their assignments.
		void checkAssignments(const Json& layouts, const Json& saved, const std::vector<Parameter>& parameters)
		{
			std::set<uint32_t> available;
			for (const Parameter& parameter : parameters)
				available.insert(parameter.id);
			std::set<uint32_t> kept;
			for (const Json& layout : saved)
				for (const Json& page : layout.at("pages"))
					for (const Json& cell : page.at("cells"))
					{
						if (!cell.at("knob").at("parameter").is_null())
							kept.insert(cell.at("knob").at("parameter").get<uint32_t>());
						for (const Json& each : cell.at("switches"))
							if (!each.at("parameter").is_null())
								kept.insert(each.at("parameter").get<uint32_t>());
					}
			const auto check = [&](const Json& control)
			{
				if (control.at("parameter").is_null())
					return;
				const uint32_t id = control.at("parameter").get<uint32_t>();
				require(available.count(id) != 0 || kept.count(id) != 0,
					"parameter " + std::to_string(id) + " is not one of the plugin's assignable parameters");
			};
			for (const Json& layout : layouts)
				for (const Json& page : layout.at("pages"))
					for (const Json& cell : page.at("cells"))
					{
						check(cell.at("knob"));
						for (const Json& each : cell.at("switches"))
							check(each);
					}
		}
	}

	void registerRemoteControlEditorCommands(ProjectModel& model, Engine& engine)
	{
		const auto editor = std::make_shared<settings::Store>(editorFormat(), engine.settingsDirectory());
		const Json result = stateSchema();
		engine.registerCommand(
			{"remoteControlEditor.get", 1,
				"Reads the Remote Control Editor's layouts for a plugin in a slot (reference manual pp. 1083-1087, "
				"docs/features/remote-control-editor.md): slot is an insert slot or a hosted instrument's channel. "
				"Returns plugin and name, parameters (the plugin's assignable parameters, each with id and name), "
				"hardware (the hardware types the editor offers, each with id and name), layouts (the saved layouts of "
				"the plugin, empty when it has none) and factory (the default factory layouts, one per hardware type: "
				"the plugin's remote control pages for the device, or else its assignable parameters in pages of 8, "
				"at most 32 pages, with long labels cut at 128 characters). A layout has a hardware type and pages of "
				"cells; a cell has a label (long, short of at most 8 characters and tiny of at most 4), a knob and "
				"switches, each control a parameter id or null for none, its type (knob: standard, toggleSwitch, "
				"ledRing, ledRingCounterClockwise, centerWidth, centerNeutral or singleDot; switch: momentary, "
				"increasingStepwise, decreasingStepwise, increasingStepwiseCycle, decreasingStepwiseCycle or "
				"smartSwitch), invert and hideWhenInactive. A page has at most 8 cells and a cell at most 8 switches. "
				"The layouts are saved globally in the settings folder, by plugin id, not in the project. No "
				"controller reads the layouts yet.",
				objectSchema({{"slot", idSchema()}}, {"slot"}), result, true},
			[editor, &model](CommandContext& context)
			{ return stateOf(model, *editor, findEditorSlot(model, context.parameters())); });
		engine.registerCommand(
			{"remoteControlEditor.set", 1,
				"Saves the plugin's Remote Control Editor layouts (see remoteControlEditor.get; Apply Current Layout, "
				"reference manual p. 1084) and replaces the layouts saved for the plugin; an empty layouts list "
				"removes them, so that remoteControlEditor.get returns the factory layouts again. Each assigned "
				"parameter must be one of the plugin's assignable parameters or one that the plugin's saved layouts "
				"already have, which keeps hidden or dropped parameters assigned. No controller reads the layouts "
				"yet. Emits remoteControlEditor.changed with plugin and layouts, and returns the state as "
				"remoteControlEditor.get does.",
				objectSchema({{"slot", idSchema()}, {"layouts", layoutsSchema()}}, {"slot", "layouts"}), result, false},
			[editor, &model](CommandContext& context)
			{
				const EditorSlot slot = findEditorSlot(model, context.parameters());
				const Json& layouts = context.parameters().at("layouts");
				checkAssignments(layouts, layoutsOf(*editor, slot.plugin), assignableParameters(model.project(), slot));
				editor->modify("remoteControlEditor.layouts",
					[&](const Json& saved)
					{
						Json next = saved;
						if (layouts.empty())
							next.erase(slot.plugin);
						else
							next[slot.plugin] = layouts;
						return next;
					});
				const Json state = stateOf(model, *editor, slot);
				context.emit(
					"remoteControlEditor.changed", {{"plugin", slot.plugin}, {"layouts", state.at("layouts")}});
				return state;
			});
		engine.registerCommand(
			{"remoteControlEditor.reset", 1,
				"Goes back to the default factory layouts (Get Default Factory Layout, reference manual p. 1084): "
				"removes the plugin's saved layouts, or with hardware only the saved layout for that hardware type, so "
				"that remoteControlEditor.get returns the factory layouts again. No controller reads the layouts yet. "
				"Emits remoteControlEditor.changed with plugin and layouts when the saved layouts changed, and returns "
				"the state as remoteControlEditor.get does.",
				objectSchema(
					{{"slot", idSchema()}, {"hardware", {{"type", "string"}, {"enum", hardwareIds()}}}}, {"slot"}),
				result, false},
			[editor, &model](CommandContext& context)
			{
				const EditorSlot slot = findEditorSlot(model, context.parameters());
				const std::string hardware = context.parameters().value("hardware", std::string());
				const Json before = layoutsOf(*editor, slot.plugin);
				editor->modify("remoteControlEditor.layouts",
					[&](const Json& saved)
					{
						Json next = saved;
						const auto found = next.find(slot.plugin);
						if (found == next.end())
							return next;
						if (hardware.empty())
						{
							next.erase(slot.plugin);
							return next;
						}
						Json kept = Json::array();
						for (const Json& layout : *found)
							if (layout.at("hardware") != hardware)
								kept.push_back(layout);
						if (kept.empty())
							next.erase(slot.plugin);
						else
							next[slot.plugin] = std::move(kept);
						return next;
					});
				const Json layouts = layoutsOf(*editor, slot.plugin);
				if (layouts != before)
					context.emit("remoteControlEditor.changed", {{"plugin", slot.plugin}, {"layouts", layouts}});
				return stateOf(model, *editor, slot);
			});
	}
}
