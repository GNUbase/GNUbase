// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/settings/usersettings.h"

#include "engine/audio/controlroom.h"
#include "engine/audio/externaleffects.h"
#include "engine/audio/externalinstruments.h"
#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/media/video.h"
#include "engine/midi/controllerlanes.h"
#include "engine/midi/controllernames.h"
#include "engine/midi/devices.h"
#include "engine/midi/mpeinput.h"
#include "engine/midi/mpeoutput.h"
#include "platform/files.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::settings
{
	namespace
	{
		Json pathOrNull(const std::filesystem::path& path)
		{
			return path.empty() ? Json(nullptr) : Json(path.u8string());
		}

		// midi.portSettings' mpe and mpeOutput, from midi.setPort's schema: every member it takes, by its type only, so
		// that a later GNUbase's values stay.
		Json mpeSettingSchema(const Json& mpe)
		{
			Json properties = Json::object();
			for (const auto& member : mpe.at("properties").items())
				properties[member.key()] = {{"type", member.value().at("type")}};
			return {{"type", "object"}, {"properties", std::move(properties)}};
		}

		// meter.colorHandles: each scale's color handles (reference manual pp. 467-468), a level and the colors below
		// it and above it, "#rrggbb".
		Json colorHandlesSchema()
		{
			const Json color = {{"type", "string"}, {"pattern", "^#[0-9A-Fa-f]{6}$"}, {"maxLength", 7}};
			const Json handle = {{"type", "object"},
				{"properties",
					{{"level", {{"type", "number"}, {"minimum", -120}, {"maximum", 24}}}, {"lower", color},
						{"upper", color}}},
				{"required", Json::array({"level", "lower", "upper"})}, {"additionalProperties", false}};
			return {
				{"type", "object"}, {"additionalProperties", {{"type", "array"}, {"maxItems", 64}, {"items", handle}}}};
		}

		// plugins.collections' entries: a plug-in, a folder of plug-ins or a separator
		// (docs/features/plugin-manager.md).
		Json collectionEntrySchema()
		{
			const Json strings = {{"type", "array"}, {"items", {{"type", "string"}}}};
			return {{"type", "object"},
				{"properties",
					{{"type", {{"type", "string"}, {"enum", Json::array({"plugin", "folder", "separator"})}}},
						{"id", {{"type", "string"}, {"minLength", 1}}},
						{"name", {{"type", "string"}, {"minLength", 1}}}, {"plugins", strings}}},
				{"required", Json::array({"type"})}, {"additionalProperties", false}};
		}

		// One kind's part of plugins.collections (docs/features/plugin-manager.md): the active collection's name,
		// and the collections by name, each an ordered list of entries.
		Json kindCollectionsSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"active", {{"type", "string"}, {"minLength", 1}}},
						{"collections",
							{{"type", "object"},
								{"additionalProperties", {{"type", "array"}, {"items", collectionEntrySchema()}}}}}}},
				{"required", Json::array({"active", "collections"})}, {"additionalProperties", false}};
		}

		// The setting as text for command descriptions: "`ui.scale` (number, 0.5 to 4, default 1.0): The UI scale".
		std::string summary(const Definition& definition)
		{
			const Json& schema = definition.schema;
			std::string text = "`" + definition.key + "` (";
			if (const auto choices = schema.find("enum"); choices != schema.end())
				text += "one of " + choices->dump();
			else
				text += schema.value("type", "any");
			if (schema.contains("minimum") || schema.contains("maximum"))
				text +=
					", " + schema.value("minimum", Json("")).dump() + " to " + schema.value("maximum", Json("")).dump();
			std::string description = definition.description;
			if (!description.empty() && description.back() == '.')
				description.pop_back(); // the settings are separated by semicolons
			return text + ", default " + definition.defaultValue.dump() + "): " + description;
		}

		// ui.autoScroll and ui.editorAutoScroll.
		Json autoScrollSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"on", {{"type", "boolean"}}}, {"mode", {{"type", "string"}, {"enum", {"page", "stationary"}}}},
						{"suspendWhenEditing", {{"type", "boolean"}}}}}};
		}

		// ui.layout: the windows' zones, strips, sections and the sizes of other elements that splitters size, and the
		// panels in windows of their own (docs/features/docking.md).
		Json layoutSchema()
		{
			const Json strings = {{"type", "array"}, {"items", {{"type", "string"}}}};
			const Json zone = {{"type", "object"},
				{"properties",
					{{"visible", {{"type", "boolean"}}}, {"size", {{"type", "number"}, {"minimum", 0}}},
						{"active", {{"type", "string"}}}, {"tabs", strings}, {"hidden", strings}}}};
			const Json sections = {
				{"type", "object"}, {"properties", {{"order", strings}, {"hidden", strings}, {"default", strings}}}};
			const Json integer = {{"type", "integer"}};
			const Json size = {{"type", "integer"}, {"minimum", 1}};
			const Json bounds = {{"type", "object"},
				{"properties", {{"x", integer}, {"y", integer}, {"width", size}, {"height", size}}},
				{"required", Json::array({"x", "y", "width", "height"})}};
			const Json text = {{"type", "string"}};
			// A strip is whether it is shown, or what it says and where a movable one is: docked at the window's
			// top or bottom, or floating in a window of its own, with that window's bounds and monitor.
			const Json strip = {{"type", Json::array({"boolean", "object"})},
				{"properties",
					{{"visible", {{"type", "boolean"}}},
						{"place", {{"type", "string"}, {"enum", Json::array({"top", "bottom", "floating"})}}},
						{"bounds", bounds}, {"monitor", text}}}};
			const Json window = {{"type", "object"},
				{"properties",
					{{"zones", {{"type", "object"}, {"additionalProperties", zone}}},
						{"strips", {{"type", "object"}, {"additionalProperties", strip}}},
						{"sections", {{"type", "object"}, {"additionalProperties", sections}}},
						{"sizes", {{"type", "object"}, {"additionalProperties", {{"type", "number"}, {"minimum", 0}}}}},
						{"open", {{"type", "boolean"}}}, {"maximized", {{"type", "boolean"}}}, {"bounds", bounds},
						{"monitor", text}, {"fittedWidth", size}, {"page", text},
						{"uiScale", {{"type", "number"}, {"exclusiveMinimum", 0}}}}}};
			const Json panel = {{"type", "object"},
				{"properties",
					{{"floating", {{"type", "boolean"}}}, {"tabShown", {{"type", "boolean"}}}, {"bounds", bounds},
						{"monitor", text}}}};
			return {{"type", "object"},
				{"properties",
					{{"windows", {{"type", "object"}, {"additionalProperties", window}}},
						{"panels", {{"type", "object"}, {"additionalProperties", panel}}}}}};
		}

		// ui.toolModifiers: by action, the modifier keys (docs/features/tools.md).
		Json toolModifiersSchema()
		{
			const Json keys = {{"type", "string"},
				{"enum", {"", "ctrl", "alt", "shift", "ctrl+alt", "ctrl+shift", "alt+shift", "ctrl+alt+shift"}}};
			Json properties = Json::object();
			for (const char* action : {"dragDrop.constraintDirection", "dragDrop.copy", "dragDrop.sharedCopy",
					 "erase.deleteLaterEvents", "glue.glueAllFollowing", "range.audioSegmentEditing",
					 "range.selectFullVertical", "select.setCursorPosition", "select.slipContent", "select.splitEvent",
					 "sizeObjects.disableSnapping", "split.splitRepeated"})
				properties[action] = keys;
			return {{"type", "object"}, {"properties", properties}, {"additionalProperties", false}};
		}

		// ui.keyCommands: the commands whose keys the user changed, each with all its keys
		// (docs/features/key-commands.md).
		Json keyCommandsSchema()
		{
			return {{"type", "array"},
				{"items",
					{{"type", "object"},
						{"properties",
							{{"command", {{"type", "string"}, {"minLength", 1}}}, {"parameters", {{"type", "object"}}},
								{"keys", {{"type", "array"}, {"items", {{"type", "string"}, {"minLength", 1}}}}}}},
						{"required", Json::array({"command"})}, {"additionalProperties", false}}}};
		}

		// ui.macros: each a name and the commands it runs, in order.
		Json macrosSchema()
		{
			const Json command = {{"type", "object"},
				{"properties",
					{{"command", {{"type", "string"}, {"minLength", 1}}}, {"parameters", {{"type", "object"}}}}},
				{"required", Json::array({"command"})}, {"additionalProperties", false}};
			return {{"type", "array"},
				{"items",
					{{"type", "object"},
						{"properties",
							{{"name", {{"type", "string"}, {"minLength", 1}}},
								{"commands", {{"type", "array"}, {"items", command}}}}},
						{"required", Json::array({"name"})}, {"additionalProperties", false}}}};
		}

		// A key commands preset or file: the key commands and macros.
		Json keyCommandsPresetSchema()
		{
			return {{"type", "object"},
				{"properties", {{"keyCommands", keyCommandsSchema()}, {"macros", macrosSchema()}}},
				{"required", Json::array({"keyCommands", "macros"})}};
		}

		// ui.eventColors: a fixed number of #rrggbb colors per scheme.
		Json eventColorsSchema()
		{
			const auto colors = [](int count)
			{
				return Json{{"type", "array"}, {"minItems", count}, {"maxItems", count},
					{"items", {{"type", "string"}, {"pattern", "^#[0-9A-Fa-f]{6}$"}, {"maxLength", 7}}}};
			};
			return {{"type", "object"},
				{"properties",
					{{"velocity", colors(8)}, {"pitch", colors(12)}, {"channel", colors(16)}, {"gridMatch", colors(17)},
						{"voice", colors(4)}, {"scaleChords", colors(4)}}},
				{"required", {"velocity", "pitch", "channel", "gridMatch", "voice", "scaleChords"}},
				{"additionalProperties", false}};
		}

		// The gridMatch palette's default: 16 colors for the grid positions in a bar, then one for notes off the
		// grid (p. 1133). The migration from version 1 adds it to an older ui.eventColors (#553).
		Json defaultGridMatch()
		{
			return {"#e63838", "#e67638", "#e6a038", "#d6d638", "#a8e638", "#6ee638", "#38e660", "#38e6a0", "#38e6d6",
				"#38a8e6", "#3860e6", "#5a38e6", "#8c38e6", "#c038e6", "#e638a8", "#e63860", "#808080"};
		}

		// The voice palette's default: one color per voice, soprano (the highest) to bass (p. 1133). The migration
		// from version 2 adds it and the scaleChords one to an older ui.eventColors (#553).
		Json defaultVoice()
		{
			return {"#e64545", "#45e6a9", "#45a9e6", "#c045e6"};
		}

		// The scaleChords palette's default: a note in the current chord and scale, in the chord only, in the scale
		// only, in neither (pp. 1133-1136).
		Json defaultScaleChords()
		{
			return {"#38e638", "#38a8e6", "#e6a038", "#808080"};
		}

		Json markerColumnsSchema()
		{
			const Json column = {
				{"type", "string"}, {"enum", {"number", "type", "position", "end", "length", "description"}}};
			// The columns but the position, which can't be hidden.
			const Json hideable = {{"type", "string"}, {"enum", {"number", "type", "end", "length", "description"}}};
			const Json width = {{"type", "number"}, {"minimum", 16}, {"maximum", 2000}};
			Json widths = {{"type", "object"}, {"properties", Json::object()}, {"additionalProperties", false}};
			for (const char* name : {"number", "type", "position", "end", "length", "description"})
				widths["properties"][name] = width;
			return {{"type", "object"},
				{"properties",
					{{"order", {{"type", "array"}, {"items", column}}},
						{"hidden", {{"type", "array"}, {"items", hideable}}}, {"widths", widths}, {"sort", column},
						{"descending", {{"type", "boolean"}}}}},
				{"additionalProperties", false}};
		}
	}

	namespace
	{
		// The meter display's thresholds (reference manual p. 539), which its measurement presets hold.
		constexpr std::array<const char*, 8> g_meterThresholds = {"meter.momentaryMaxReference",
			"meter.momentaryMaxTolerance", "meter.shortTermReference", "meter.shortTermTolerance",
			"meter.integratedReference", "meter.integratedTolerance", "meter.truePeakReference",
			"meter.truePeakTolerance"};

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// Emits settings.changed with the new values of the settings that changed, and then what follows from them.
		void emitChanged(
			CommandContext& context, const Store& store, const std::vector<std::string>& keys, const Changed& changed)
		{
			if (keys.empty())
				return;
			Json values = Json::object();
			for (const std::string& key : keys)
				values[key] = store.value(key);
			context.emit("settings.changed", {{"values", std::move(values)}});
			changed(context, keys);
		}

		// Changes a setting of presets, such as preferences.presets, from its value in the settings file, so that
		// presets another GNUbase process saved meanwhile stay.
		void changePresets(CommandContext& context, Store& store, const Changed& changed,
			const std::function<void(Json& presets)>& change, const std::string& setting = "preferences.presets")
		{
			const Json before = store.value(setting);
			const Json after = store.modify(setting,
				[&change](const Json& value)
				{
					Json presets = value;
					change(presets);
					return presets;
				});
			if (after != before)
				emitChanged(context, store, {setting}, changed);
		}

		void registerPresetCommands(Engine& engine, Store& store, const Changed& changed)
		{
			const Json name = {{"type", "string"}, {"description", "The preset's name."}};
			const Json noResult = {{"type", "object"}};
			engine.registerCommand(
				{"preferences.savePreset", 1,
					"Saves a preferences preset (the user setting preferences.presets, reference manual p. 1594): "
					"values, by setting, of all the preferences or only some, as the preferences dialog shows them. "
					"Each must be a preference (settings.list preference) and fit its setting. Replaces a preset of "
					"the same name. Changes no preference; settings.set with its values applies it.",
					{{"type", "object"},
						{"properties",
							{{"name", name},
								{"values",
									{{"type", "object"},
										{"description", "The values by setting; each must be a preference."}}}}},
						{"required", Json::array({"name", "values"})}, {"additionalProperties", false}},
					noResult, false},
				[&store, changed](CommandContext& context)
				{
					const auto preset = context.parameters().at("name").get<std::string>();
					require(!preset.empty(), "name must not be empty");
					const Json& values = context.parameters().at("values");
					const auto& definitions = store.format().definitions;
					for (const auto& item : values.items())
					{
						const std::string& setting = item.key();
						const Json& value = item.value();
						const auto found = std::find_if(definitions.begin(), definitions.end(),
							[&setting](const Definition& definition) { return definition.key == setting; });
						require(found != definitions.end() && found->preference, setting + " is no preference");
						if (const std::string problem = validate(value, found->schema, setting); !problem.empty())
							throw CommandError(problem);
					}
					changePresets(context, store, changed, [&](Json& presets) { presets[preset] = values; });
					return Json::object();
				});
			engine.registerCommand(
				{"preferences.renamePreset", 1, "Renames one of the preferences presets.",
					{{"type", "object"}, {"properties", {{"name", name}, {"newName", name}}},
						{"required", Json::array({"name", "newName"})}, {"additionalProperties", false}},
					noResult, false},
				[&store, changed](CommandContext& context)
				{
					const auto preset = context.parameters().at("name").get<std::string>();
					const auto newName = context.parameters().at("newName").get<std::string>();
					require(!newName.empty(), "newName must not be empty");
					changePresets(context, store, changed,
						[&](Json& presets)
						{
							require(presets.contains(preset), "no preferences preset " + preset);
							if (newName == preset)
								return;
							require(!presets.contains(newName), "a preferences preset " + newName + " exists already");
							presets[newName] = presets.at(preset);
							presets.erase(preset);
						});
					return Json::object();
				});
			engine.registerCommand({"preferences.removePreset", 1, "Removes one of the preferences presets.",
									   {{"type", "object"}, {"properties", {{"name", name}}},
										   {"required", Json::array({"name"})}, {"additionalProperties", false}},
									   noResult, false},
				[&store, changed](CommandContext& context)
				{
					const auto preset = context.parameters().at("name").get<std::string>();
					changePresets(context, store, changed, [&preset](Json& presets)
						{ require(presets.erase(preset) == 1, "no preferences preset " + preset); });
					return Json::object();
				});
		}
	}

	namespace
	{
		// meter.savePreset and meter.removePreset: the meter display's measurement presets of its thresholds
		// (docs/features/metering.md, reference manual p. 539).
		void registerMeterPresetCommands(Engine& engine, Store& store, const Changed& changed)
		{
			const Json name = {{"type", "string"}, {"description", "The preset's name."}};
			const std::string presets = "meter.presets";
			engine.registerCommand(
				{"meter.savePreset", 1,
					"Saves a measurement preset of the meter display's thresholds (the user setting meter.presets, "
					"reference manual p. 539): the values of the settings meter.momentaryMaxReference, "
					"meter.momentaryMaxTolerance and so on for shortTerm, integrated and truePeak, those not given "
					"their current ones. Each must fit its setting. Replaces a preset of the same name. Loading one "
					"is settings.set with its values.",
					{{"type", "object"},
						{"properties",
							{{"name", name},
								{"values",
									{{"type", "object"},
										{"description",
											"Thresholds' values by setting, by default the current ones."}}}}},
						{"required", Json::array({"name"})}, {"additionalProperties", false}},
					{{"type", "object"}}, false},
				[&store, changed, presets](CommandContext& context)
				{
					const Json& parameters = context.parameters();
					const auto preset = parameters.at("name").get<std::string>();
					require(!preset.empty(), "name must not be empty");
					const Json given = parameters.value("values", Json::object());
					for (const auto& item : given.items())
						require(std::find(g_meterThresholds.begin(), g_meterThresholds.end(), item.key()) !=
								g_meterThresholds.end(),
							item.key() + " is no threshold of the meter display");
					Json saved = Json::object();
					for (const char* setting : g_meterThresholds)
						saved[setting] = given.value(setting, store.value(setting));
					for (const Definition& definition : store.format().definitions)
						if (saved.contains(definition.key))
							if (const std::string problem =
									validate(saved.at(definition.key), definition.schema, definition.key);
								!problem.empty())
								throw CommandError(problem);
					changePresets(context, store, changed, [&](Json& all) { all[preset] = saved; }, presets);
					return Json::object();
				});
			engine.registerCommand({"meter.removePreset", 1, "Removes one of the meter display's measurement presets.",
									   {{"type", "object"}, {"properties", {{"name", name}}},
										   {"required", Json::array({"name"})}, {"additionalProperties", false}},
									   {{"type", "object"}}, false},
				[&store, changed, presets](CommandContext& context)
				{
					const auto preset = context.parameters().at("name").get<std::string>();
					changePresets(
						context, store, changed, [&preset](Json& all)
						{ require(all.erase(preset) == 1, "no measurement preset " + preset); }, presets);
					return Json::object();
				});
		}

		// keyCommands.*: the key commands presets and files (docs/features/key-commands.md, reference manual p. 1559).
		void registerKeyCommandCommands(Engine& engine, Store& store, const Changed& changed)
		{
			const Json name = {{"type", "string"}, {"description", "The preset's name."}};
			const Json path = {{"type", "string"}, {"description", "The file's path."}};
			const std::string presets = "ui.keyCommandPresets";
			engine.registerCommand(
				{"keyCommands.savePreset", 1,
					"Saves a key commands preset (the user setting ui.keyCommandPresets): the key commands and macros "
					"given, by default those of the user settings ui.keyCommands and ui.macros. Replaces a preset of "
					"the same name. Loading one is settings.set with values ui.keyCommands and ui.macros from it.",
					{{"type", "object"},
						{"properties",
							{{"name", name},
								{"keyCommands",
									{{"type", "array"},
										{"description", "As the user setting ui.keyCommands takes them."}}},
								{"macros",
									{{"type", "array"},
										{"description", "As the user setting ui.macros takes them."}}}}},
						{"required", Json::array({"name"})}, {"additionalProperties", false}},
					{{"type", "object"}}, false},
				[&store, changed, presets](CommandContext& context)
				{
					const Json& parameters = context.parameters();
					const auto preset = parameters.at("name").get<std::string>();
					require(!preset.empty(), "name must not be empty");
					const Json saved = {{"keyCommands", parameters.value("keyCommands", store.value("ui.keyCommands"))},
						{"macros", parameters.value("macros", store.value("ui.macros"))}};
					if (const std::string problem = validate(saved, keyCommandsPresetSchema(), "preset");
						!problem.empty())
						throw CommandError(problem);
					changePresets(context, store, changed, [&](Json& all) { all[preset] = saved; }, presets);
					return Json::object();
				});
			engine.registerCommand({"keyCommands.removePreset", 1, "Removes one of the key commands presets.",
									   {{"type", "object"}, {"properties", {{"name", name}}},
										   {"required", Json::array({"name"})}, {"additionalProperties", false}},
									   {{"type", "object"}}, false},
				[&store, changed, presets](CommandContext& context)
				{
					const auto preset = context.parameters().at("name").get<std::string>();
					changePresets(
						context, store, changed, [&preset](Json& all)
						{ require(all.erase(preset) == 1, "no key commands preset " + preset); }, presets);
					return Json::object();
				});
			engine.registerCommand(
				{"keyCommands.export", 1,
					"Writes the key commands and macros of the user settings ui.keyCommands and ui.macros into a key "
					"commands file (JSON), which keyCommands.import reads, e.g. on another computer.",
					{{"type", "object"}, {"properties", {{"path", path}}}, {"required", Json::array({"path"})},
						{"additionalProperties", false}},
					{{"type", "object"}}, false},
				[&store](CommandContext& context)
				{
					const auto file = std::filesystem::u8path(context.parameters().at("path").get<std::string>());
					const Json contents = {{"format", "gnubase.keyCommands"}, {"version", 1},
						{"keyCommands", store.value("ui.keyCommands")}, {"macros", store.value("ui.macros")}};
					try
					{
						files::writeAtomically(file, contents.dump(1, '\t') + "\n");
					}
					catch (const std::exception& error)
					{
						throw CommandError(std::string("can't write the key commands file: ") + error.what());
					}
					return Json::object();
				});
			engine.registerCommand(
				{"keyCommands.import", 1,
					"Reads a key commands file that keyCommands.export wrote into a key commands preset of the name "
					"given, replacing a preset of that name.",
					{{"type", "object"}, {"properties", {{"path", path}, {"name", name}}},
						{"required", Json::array({"path", "name"})}, {"additionalProperties", false}},
					{{"type", "object"}}, false},
				[&store, changed, presets](CommandContext& context)
				{
					const auto preset = context.parameters().at("name").get<std::string>();
					require(!preset.empty(), "name must not be empty");
					const auto file = std::filesystem::u8path(context.parameters().at("path").get<std::string>());
					const std::optional<std::string> text = files::readFile(file);
					require(text.has_value(), "can't read the key commands file " + file.u8string());
					const Json contents = Json::parse(text.value_or(std::string()), nullptr, false);
					// Compared as Json, so a format or version of another type is a readable error, not the JSON
					// library's type error (Json::value throws on a type mismatch).
					require(contents.is_object() && contents.value("format", Json()) == Json("gnubase.keyCommands"),
						file.u8string() + " is no key commands file");
					require(contents.value("version", Json()) == Json(1),
						file.u8string() + " is a key commands file of another version");
					const Json saved = {{"keyCommands", contents.value("keyCommands", Json::array())},
						{"macros", contents.value("macros", Json::array())}};
					if (const std::string problem = validate(saved, keyCommandsPresetSchema(), "file");
						!problem.empty())
						throw CommandError(problem);
					changePresets(context, store, changed, [&](Json& all) { all[preset] = saved; }, presets);
					return Json::object();
				});
		}

		// zoom.*: one preset of the horizontal zoom presets (ui.zoomPresets) that the event display and the audio part
		// editor share, at a time, changed from the settings file as it is now, so that presets another GNUbase process
		// added meanwhile stay (#526).
		void registerZoomPresetCommands(Engine& engine, Store& store)
		{
			const Json name = {{"type", "string"}, {"description", "The preset's name."}};
			const Json newName = {{"type", "string"}, {"description", "The preset's new name."}};
			const Json seconds = {{"type", "number"}, {"minimum", 0}, {"description", "The seconds the view shows."}};
			const Json noResult = {{"type", "object"}};
			const std::string key = "ui.zoomPresets";
			// The index of the preset of that name in a list of them, or the list's size.
			const auto indexOf = [](const Json& presets, const std::string& presetName)
			{
				const auto found = std::find_if(presets.begin(), presets.end(), [&presetName](const Json& preset)
					{ return preset.is_object() && preset.value("name", Json()) == Json(presetName); });
				return static_cast<size_t>(std::distance(presets.begin(), found));
			};
			const auto listed = [&store, indexOf, key](const std::string& presetName)
			{
				const Json& presets = store.value(key);
				return presets.is_array() && indexOf(presets, presetName) < presets.size();
			};
			engine.registerCommand(
				{"zoom.savePreset", 1,
					"Saves a horizontal zoom preset of the event display or the audio part editor (the user setting "
					"ui.zoomPresets), replacing one of the same name: name, and seconds, the length of time the view "
					"shows. Changes the setting from the settings file, so presets another GNUbase process saved stay.",
					{{"type", "object"}, {"properties", {{"name", name}, {"seconds", seconds}}},
						{"required", Json::array({"name", "seconds"})}, {"additionalProperties", false}},
					noResult, false},
				[&engine, indexOf, key](CommandContext& context)
				{
					const Json& parameters = context.parameters();
					const auto presetName = parameters.at("name").get<std::string>();
					require(!presetName.empty(), "name must not be empty");
					const Json& presetSeconds = parameters.at("seconds");
					require(presetSeconds.is_number() && presetSeconds.get<double>() >= 0.0,
						"seconds must not be negative");
					engine.modifySetting(context, key,
						[indexOf, &presetName, &presetSeconds](const Json& value)
						{
							Json presets = value.is_array() ? value : Json::array();
							const size_t existing = indexOf(presets, presetName);
							if (existing < presets.size())
								presets.erase(presets.begin() + static_cast<std::ptrdiff_t>(existing));
							presets.push_back({{"name", presetName}, {"seconds", presetSeconds}});
							return presets;
						});
					return Json::object();
				});
			engine.registerCommand(
				{"zoom.renamePreset", 1,
					"Renames one of the horizontal zoom presets of the event display or the audio part editor (the "
					"user "
					"setting ui.zoomPresets). Changes the setting from the settings file, so presets another GNUbase "
					"process saved stay.",
					{{"type", "object"}, {"properties", {{"name", name}, {"newName", name}}},
						{"required", Json::array({"name", "newName"})}, {"additionalProperties", false}},
					noResult, false},
				[&engine, indexOf, key](CommandContext& context)
				{
					const auto presetName = context.parameters().at("name").get<std::string>();
					const auto newName = context.parameters().at("newName").get<std::string>();
					require(!newName.empty(), "newName must not be empty");
					engine.modifySetting(context, key,
						[indexOf, &presetName, &newName](const Json& value)
						{
							Json presets = value.is_array() ? value : Json::array();
							const size_t existing = indexOf(presets, presetName);
							require(existing < presets.size(), "no zoom preset " + presetName);
							if (newName == presetName)
								return presets;
							require(
								indexOf(presets, newName) == presets.size(), "a zoom preset " + newName + " exists");
							presets.at(existing)["name"] = newName;
							return presets;
						});
					return Json::object();
				});
			engine.registerCommand(
				{"zoom.removePreset", 1,
					"Removes one of the horizontal zoom presets of the event display or the audio part editor (the "
					"user "
					"setting ui.zoomPresets), also one that another GNUbase process removed already: then this one "
					"takes "
					"the presets of the settings file. Changes the setting from the settings file, so presets another "
					"GNUbase process saved stay.",
					{{"type", "object"}, {"properties", {{"name", name}}}, {"required", Json::array({"name"})},
						{"additionalProperties", false}},
					noResult, false},
				[&engine, indexOf, listed, key](CommandContext& context)
				{
					const auto presetName = context.parameters().at("name").get<std::string>();
					const bool wasListed = listed(presetName);
					engine.modifySetting(context, key,
						[indexOf, &presetName, wasListed](const Json& value)
						{
							Json presets = value.is_array() ? value : Json::array();
							const size_t existing = indexOf(presets, presetName);
							if (existing < presets.size())
							{
								presets.erase(presets.begin() + static_cast<std::ptrdiff_t>(existing));
								return presets;
							}
							require(wasListed, "no zoom preset " + presetName);
							return value;
						});
					return Json::object();
				});
			engine.registerCommand(
				{"zoom.applyPresets", 1,
					"Organizes the horizontal zoom presets of the event display and the audio part editor (the user "
					"setting ui.zoomPresets): removes the presets named in remove and renames those in rename, old "
					"name "
					"to new name, together and all or nothing. A swap or a chain of renames applies at once. Changes "
					"the setting from the settings file, so presets another GNUbase process saved stay; a refusal "
					"changes nothing.",
					{{"type", "object"},
						{"properties",
							{{"remove",
								 {{"type", "array"}, {"items", name},
									 {"description", "The names of the presets to remove."}}},
								{"rename",
									{{"type", "object"}, {"additionalProperties", newName},
										{"description",
											"The presets to rename: each old name, with its new name as the "
											"value."}}}}},
						{"additionalProperties", false}},
					noResult, false},
				[&engine, indexOf, key](CommandContext& context)
				{
					const Json& parameters = context.parameters();
					const Json removeValues = parameters.value("remove", Json::array());
					const Json renameValues = parameters.value("rename", Json::object());
					std::vector<std::string> removed;
					for (const Json& item : removeValues)
					{
						const auto presetName = item.get<std::string>();
						require(!presetName.empty(), "a removed preset's name must not be empty");
						removed.push_back(presetName);
					}
					std::map<std::string, std::string> renamed;
					for (const auto& [from, to] : renameValues.items())
					{
						require(!from.empty(), "a renamed preset's name must not be empty");
						require(to.is_string() && !to.get<std::string>().empty(),
							"a renamed preset's new name must not be empty");
						renamed[from] = to.get<std::string>();
					}
					engine.modifySetting(context, key,
						[indexOf, &removed, &renamed](const Json& value)
						{
							const Json presets = value.is_array() ? value : Json::array();
							const auto isRemoved = [&removed](const std::string& presetName)
							{ return std::find(removed.begin(), removed.end(), presetName) != removed.end(); };
							// Every renamed preset is there, and its new name is free among the presets that stay.
							std::set<std::string> targets;
							for (const auto& [from, to] : renamed)
							{
								require(!isRemoved(from), "cannot rename and remove zoom preset " + from);
								require(indexOf(presets, from) < presets.size(), "no zoom preset " + from);
								if (to == from)
									continue;
								require(targets.insert(to).second, "a zoom preset " + to + " exists");
								for (const Json& preset : presets)
								{
									if (!preset.is_object() || preset.value("name", Json()) != Json(to))
										continue;
									const auto other = preset.at("name").get<std::string>();
									require(isRemoved(other) || renamed.find(other) != renamed.end(),
										"a zoom preset " + to + " exists");
								}
							}
							Json result = Json::array();
							for (const Json& preset : presets)
							{
								if (!preset.is_object() || !preset.contains("name") || !preset.at("name").is_string())
								{
									result.push_back(preset);
									continue;
								}
								const std::string oldName = preset.at("name").get<std::string>();
								if (isRemoved(oldName))
									continue;
								Json updated = preset;
								if (const auto found = renamed.find(oldName); found != renamed.end())
									updated["name"] = found->second;
								result.push_back(std::move(updated));
							}
							return result;
						});
					return Json::object();
				});
		}
	}

	const Format& userFormat()
	{
		static const Format format = []
		{
			// A curve drawn with points, as audioEvent.setFades takes it.
			const Json fadePoints = {{"type", "array"}, {"maxItems", g_maxFadePoints},
				{"items",
					{{"type", "object"},
						{"properties", {{"position", {{"type", "number"}}}, {"gain", {{"type", "number"}}}}},
						{"required", {"position", "gain"}}, {"additionalProperties", false}}}};
			const Json interpolation = {{"type", "string"}, {"enum", fadeInterpolationNames()}};
			const Json defaultFade = {{"type", "object"},
				{"properties",
					{{"shape", {{"type", "string"}, {"enum", fadeShapeNames()}}},
						{"length", {{"type", "number"}, {"minimum", 0}}}, {"points", fadePoints},
						{"interpolation", interpolation}}},
				{"required", {"shape", "length"}}, {"additionalProperties", false}};
			const Json gridMatchColors = defaultGridMatch();
			const Json voiceColors = defaultVoice();
			const Json scaleChordsColors = defaultScaleChords();
			const Json parameterNumbers = {
				{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxParameterNumber}}}};
			const Json ccDestination = {{"type", "string"}, {"enum", Json::array({"midiPart", "automationTrack"})}};
			const Json ccController = {{"type", "object"},
				{"properties",
					{{"controller", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
						{"recordDestination", ccDestination},
						{"mergeMode", {{"type", "string"}, {"enum", Json(ccControllerMergeModeNames())}}}}},
				{"required", Json::array({"controller", "recordDestination", "mergeMode"})},
				{"additionalProperties", false}};
			const Json ccAutomationDefault = {{"type", "object"},
				{"properties",
					{{"recordDestinationOnConflict", ccDestination},
						{"globalMergeMode", {{"type", "string"}, {"enum", Json(ccGlobalMergeModeNames())}}},
						{"controllers", {{"type", "array"}, {"items", ccController}, {"uniqueBy", "controller"}}}}},
				{"required", Json::array({"recordDestinationOnConflict", "globalMergeMode", "controllers"})},
				{"additionalProperties", false}};
			const Json favoriteProcess = {{"type", "object"},
				{"properties",
					{{"type", {{"type", "string"}, {"minLength", 1}}}, {"settings", {{"type", "object"}}},
						{"sampleRate", {{"type", "number"}, {"exclusiveMinimum", 0}}}}},
				{"required", Json::array({"type", "settings"})}, {"additionalProperties", false}};
			const Json offlineFavorite = {{"type", "object"},
				{"properties",
					{{"id", {{"type", "integer"}, {"minimum", 1}}},
						{"bank", {{"type", "integer"}, {"minimum", 0}, {"maximum", 3}}},
						{"name", {{"type", "string"}, {"minLength", 1}}},
						{"processes", {{"type", "array"}, {"minItems", 1}, {"items", favoriteProcess}}}}},
				{"required", Json::array({"id", "bank", "name", "processes"})}, {"additionalProperties", false}};
			Format result;
			result.name = "settings";
			result.version = 4;
			result.definitions = {
				{"audio.autoMonitoring",
					"When record-enabled audio tracks monitor their input, besides the monitor button: manual never, "
					"whileRecordEnabled always, whileRecording while the transport records, tapeMachine while it "
					"stands or records.",
					Json{{"type", "string"},
						{"enum", {"manual", "whileRecordEnabled", "whileRecording", "tapeMachine"}}},
					"tapeMachine", true},
				{"audio.backend",
					"The backend of the audio device that the windowed app opens when it starts, such as asio, wasapi "
					"or "
					"coreaudio, or empty for the platform's default backend (see audio.setDevice). audio.setDevice "
					"with remember saves it, as Studio Setup does; a backend this build doesn't have opens the dummy "
					"device instead.",
					Json{{"type", "string"}}, ""},
				{"audio.blockSize",
					"The block size in frames that audio.set last set, which the windowed app opens its audio device "
					"with when it starts; 0 for none, so the device uses the driver's preferred size.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 8192}}, 0},
				{"audio.busPresets",
					"The user's own bus presets, per direction (input, output) by name: each a list of busses with "
					"their name, format, ports and child busses (bus.savePreset).",
					Json{{"type", "object"}}, Json{{"input", Json::object()}, {"output", Json::object()}}},
				{"audio.constrainLatency",
					"Constrain Delay Compensation (reference manual p. 994): while on, the insert plugins of channels "
					"on a live path (instrument channels, record-enabled audio tracks, group and output channels; "
					"plugins on effect channels are disregarded) whose latency is above "
					"audio.constrainLatencyThreshold are turned off, and those with a "
					"low-latency mode get it turned on, so that they don't delay playing live or recording. "
					"channel.latency reports which slots it applies to.",
					Json{{"type", "boolean"}}, false, true},
				{"audio.constrainLatencyThreshold",
					"Delay Compensation Threshold (for Recording, reference manual p. 1622): the latency in "
					"milliseconds above which Constrain Delay Compensation (audio.constrainLatency) affects a plug-in; "
					"0 affects all of them.",
					Json{{"type", "number"}, {"minimum", 0}, {"maximum", 1000}}, 0.0, true},
				{"audio.defaultSendLevel",
					"The level of the sends that track.add sends to a new effect channel, and the one Ctrl-click "
					"gives a send in the mixer, in dB from -144 to 12 (reference manual p. 1623).",
					Json{{"type", "number"}, {"minimum", -144}, {"maximum", 12}}, 0.0, true},
				{"audio.device",
					"The id of the audio device that the windowed app opens when it starts (see audio.backend), or "
					"empty "
					"for the backend's default device. If it can't be opened, the app starts on the dummy device and "
					"Studio Setup says why.",
					Json{{"type", "string"}}, ""},
				{"audio.eqTransition",
					"EQ/Filter Transition (reference manual pp. 461-462): soft, the channel and bus strips' low and "
					"high cut filters and equalizers glide to a changed setting as they play; quick, each change "
					"applies at once.",
					Json{{"type", "string"}, {"enum", {"soft", "quick"}}}, "soft"},
				{"audio.groupMuteSources",
					"Group Channels: Mute Sources as well (reference manual p. 1623): muting a group channel also "
					"mutes "
					"the channels directly routed to it, and unmuting it unmutes them, including those muted before. "
					"Mute automation and writing it are unaffected.",
					Json{{"type", "boolean"}}, false, true},
				{"audio.lastBusConfiguration",
					"The bus configuration that was used last, per direction (input, output): each a list of busses "
					"with their name, format, ports and child busses, and for an output bus whether it is the main "
					"mix. project.new keeps the configuration of the project it replaces, and a new empty project "
					"gets it unless the user's bus presets named Default say otherwise (reference manual p. 44).",
					Json{{"type", "object"}}, Json::object()},
				{"audio.controlRoom",
					"The control room (docs/features/control-room.md, reference manual pp. 520-532), which the "
					"controlRoom commands change: whether it is enabled, its channels with their device ports, and "
					"what "
					"each of them plays at which level.",
					controlRoomSchema(), Json::object()},
				{"audio.controlRoomExclusiveMonitorPorts",
					"Exclusive Device Ports for Monitor Channels (reference manual pp. 521, 1625): while on, monitor "
					"channels cannot share their device ports with each other, as they otherwise can; setting a port "
					"takes it from the other control room channels, monitors included.",
					Json{{"type", "boolean"}}, false, true},
				{"audio.controlRoomPhonesPreview",
					"Use Phones Channel as Preview Channel (reference manual pp. 522, 1625): while on and the control "
					"room is enabled with a phones channel, auditions and previews play on the phones channel instead "
					"of the control room channel's monitors.",
					Json{{"type", "boolean"}}, false, true},
				{"audio.controlRoomPresets",
					"The user's own control room presets, by name (controlRoom.savePreset): each the monitors, "
					"phones, external inputs and talkbacks of the control room with their names, formats, device "
					"ports, input gains, phases and downmix presets, and the state of Exclusive Device Ports for "
					"Monitor Channels that it brings back (reference manual pp. 40, 521, 528-530).",
					Json{{"type", "object"}}, Json::object()},
				{"audio.controlRoomShowVolume",
					"Show Control Room Volume in Transport Panel (reference manual p. 1624): while on and the control "
					"room is enabled, the transport bar and panel show its volume, which controlRoom.set changes.",
					Json{{"type", "boolean"}}, true, true},
				{"audio.listenDim",
					"How far the main mix is turned down on the monitoring bus while channels listen (channel.set "
					"listen), in dB from -144 (silence: only the listening channels are heard) to 0.",
					Json{{"type", "number"}, {"minimum", -144}, {"maximum", 0}}, -144.0},
				{"audio.listenLevel",
					"The level at which listening channels play on the monitoring bus, in dB from -144 to 12.",
					Json{{"type", "number"}, {"minimum", -144}, {"maximum", 12}}, 0.0},
				{"audio.linkSendPanners",
					"Activate Link Panners for New Tracks (reference manual p. 1622): new audio channels' sends "
					"follow the channel panner. Existing tracks are unchanged.",
					Json{{"type", "boolean"}}, false, true},
				{"audio.mutePreSends",
					"Mute Pre-Send when Mute: muting a channel, with its mute button or its mute automation, also "
					"mutes its pre-fader sends (reference manual p. 1623); off, they play on while it is muted.",
					Json{{"type", "boolean"}}, false, true},
				{"audio.portSettings",
					"How the audio devices' ports are shown (audio.setPort), by backend/device id/in or out/system "
					"name, also for devices that aren't connected: the name shown (showAs) and whether it is "
					"visible. Ports without an entry show their system name and are visible. Members of an entry that "
					"this GNUbase doesn't know, from a later one, stay.",
					Json{{"type", "object"},
						{"additionalProperties",
							{{"type", "object"},
								{"properties",
									{{"showAs", {{"type", "string"}}}, {"visible", {{"type", "boolean"}}}}}}}},
					Json::object()},
				{"audio.externalEffects",
					"The external effects (reference manual pp. 45-47, docs/features/external-hardware.md), hardware "
					"effects used in insert slots, by name: each has sendPorts and returnPorts, one device port name "
					"per "
					"channel or empty for none, its delay in milliseconds on top of the device's latency, its "
					"sendGain and returnGain in dB, and midiDevice, the installed MIDI device it is associated with "
					"(empty for none). externalEffect.add, externalEffect.set and externalEffect.remove change them.",
					externalEffectsSchema(), Json::object()},
				{"audio.externalEffectFavorites",
					"The favorites of the external effects (reference manual pp. 50-51), by the effect's name: "
					"settings as "
					"in audio.externalEffects, which externalEffect.saveFavorite keeps and "
					"externalEffect.applyFavorite "
					"sets up again.",
					externalEffectsSchema(), Json::object()},
				{"audio.externalInstruments",
					"The external instruments (reference manual pp. 48-50, docs/features/external-hardware.md), "
					"hardware instruments that instrument tracks play, by name: each has returnPorts, one device input "
					"port name per return channel or empty for none, furtherReturns, the ports of each of its other "
					"returns, its delay in milliseconds on top of the device's "
					"latency, its returnGain in dB, and midiDevice, the installed MIDI device whose output port plays "
					"the track's MIDI (empty for none). externalInstrument.add, externalInstrument.set and "
					"externalInstrument.remove change them.",
					externalInstrumentsSchema(), Json::object()},
				{"audio.externalInstrumentFavorites",
					"The favorites of the external instruments (reference manual pp. 50-51), by the instrument's name: "
					"settings as in audio.externalInstruments, which externalInstrument.saveFavorite keeps and "
					"externalInstrument.applyFavorite sets up again.",
					externalInstrumentsSchema(), Json::object()},
				{"audio.fallbackDevice",
					"The device that plays while the chosen audio device is lost, until it returns: none, default (the "
					"lost device's backend's default device, or the dummy device if that doesn't open), or dummy (the "
					"dummy device: no sound, but the transport moves and the project plays on). The engine switches "
					"back once the lost device returns. With default, a device that the windowed app can't open when "
					"it starts gives way to its backend's default device too, instead of the dummy device.",
					Json{{"type", "string"}, {"enum", {"none", "default", "dummy"}}}, "none"},
				{"audio.prefetch",
					"Anticipative processing (reference manual pp. 1591-1592): off, or how far ahead of the device "
					"the inserts of audio tracks that aren't monitored or record-enabled are processed, on threads of "
					"their own. The higher the level, the fewer dropouts, but the later a changed parameter is heard: "
					"by 2, 4, 8 and 16 blocks of 512 frames at 48 kHz (audio.get's prefetch has the latencies). "
					"extra is for big projects with many heavy plugins. A new level applies while playing.",
					Json{{"type", "string"}, {"enum", {"off", "low", "normal", "high", "extra"}}}, "off"},
				{"audio.preRecordSeconds",
					"Audio pre-record: how many seconds of input from before recording starts go into the files of "
					"record-enabled audio tracks, 0 to 60 (0: none). The events start where recording started; "
					"resizing an event's start to the left brings out what was played before.",
					Json{{"type", "number"}, {"minimum", 0}, {"maximum", 60}}, 0.0, true},
				{"audio.stopAfterPunchOut",
					"Stop after automatic punch out: playback stops when recording punches out at the punch out "
					"position, after the post-roll if it's on (see transport.set), unless it cycles.",
					Json{{"type", "boolean"}}, false, true},
				{"audio.broadcastDescription",
					"The description in the Broadcast Wave chunk of recorded Broadcast Wave files, cut to 256 bytes, "
					"and in the text of recorded Wave and AIFF files; empty for the track's name.",
					Json{{"type", "string"}}, "", true},
				{"audio.broadcastAuthor",
					"The author (originator) in the Broadcast Wave chunk of recorded Broadcast Wave files, cut to 32 "
					"bytes, and in the text of recorded Wave and AIFF files.",
					Json{{"type", "string"}}, "GNUbase", true},
				{"audio.broadcastReference",
					"The reference (originator reference) in the Broadcast Wave chunk of recorded Broadcast Wave "
					"files, cut to 32 bytes, and in the text of recorded Wave and AIFF files.",
					Json{{"type", "string"}}, "", true},
				{"audio.waveOver4GB",
					"When recording Wave files larger than 4 GB: rf64 (the default) makes such a file RF64, which "
					"only applications that support RF64 open; split goes on in a new file, as file systems such as "
					"FAT32 need. AIFF files are always split at 4 GB.",
					Json{{"type", "string"}, {"enum", {"rf64", "split"}}}, "rf64", true},
				{"audio.sampleRate",
					"The sample rate in Hz that audio.set last set, which the windowed app opens its audio device with "
					"when it starts; 0 for none, so the device uses the project's rate where it can, otherwise the "
					"driver's.",
					Json{{"type", "number"}, {"minimum", 0}, {"maximum", g_highestSampleRate}}, 0.0},
				{"chordPads.presets",
					"The user's own chord pads presets by name (chordPads.savePreset): each with pads (chord, voicings "
					"and adaptive of each pad), rootKey, scale, players (without their tracks), player, mode and "
					"pattern.",
					Json{{"type", "object"}}, Json::object()},
				{"editing.applyFolderColor",
					"Folder tracks give their color to the tracks inside them: when the folder's color changes and "
					"when tracks are added or moved into it.",
					Json{{"type", "boolean"}}, false, true},
				{"editing.automaticHitpointDetection",
					"Enable Automatic Hitpoint Detection (reference manual pp. 636-637, 1598): when an audio file is "
					"added to the project by importing (audioFile.import) or recording (recording.add), its clip's "
					"hitpoints are detected automatically, as clip.detectHitpoints does, in a job of its own.",
					Json{{"type", "boolean"}}, true, true},
				{"editing.automationFollowsEvents",
					"Automation Follows Events (reference manual p. 874): the automation of moved events and parts "
					"moves "
					"along. automation.set's followsEvents, which sets it.",
					Json{{"type", "boolean"}}, false},
				{"editing.automationWriteMode",
					"The global automation write mode (reference manual pp. 885-887): touch, latch or crossover. "
					"automation.set's writeMode, which sets it.",
					Json{{"type", "string"}, {"enum", {"touch", "latch", "crossover"}}}, "latch"},
				{"editing.autoTrackColor",
					"The color new tracks get when none is given (reference manual p. 1621): default (the default "
					"color), previous (the color of the track above), previousPlusOne (the color after that one in "
					"the project's color set, or its first color), lastApplied (the color last given to events or "
					"parts) or random (a color of the set). With editing.applyFolderColor, a folder's color wins "
					"inside it.",
					Json{{"type", "string"},
						{"enum", {"default", "previous", "previousPlusOne", "lastApplied", "random"}}},
					"default", true},
				{"editing.defaultColors",
					"The color set of new projects (project.new without a template), which the project colors "
					"setup's Save Color Set as Default sets (reference manual p. 118): {name, color} entries as in "
					"project.set colors; empty for the factory set (project.factoryColors).",
					Json{{"type", "array"},
						{"items",
							{{"type", "object"},
								{"properties",
									{{"name", {{"type", "string"}}},
										{"color",
											{{"type", "string"}, {"pattern", "^#[0-9A-Fa-f]{6}$"}, {"maxLength", 7}}}}},
								{"required", Json::array({"name", "color"})}, {"additionalProperties", false}}}},
					Json::array()},
				{"editing.defaultCcAutomation",
					"The CC Automation Setup settings (reference manual pp. 1183-1185) that new empty projects get, as "
					"ccAutomation.get has them: recordDestinationOnConflict, globalMergeMode and the individual "
					"controllers. The dialog's Save As Default sets it and Load Default loads it into the project.",
					ccAutomationDefault, toJson(CcAutomationSettings{})},
				{"editing.defaultCrossfade",
					"The default crossfade (reference manual pp. 388, 391): its mode and the curves of its fade in and "
					"fade out, a shape each, plus the points and interpolation of a curve drawn with points as "
					"crossfade.set takes them (equal gain "
					"mirrors the fade in's, equal power has none), and its splice points (splicePoint and "
					"outSplicePoint, where the curves are halfway; the middle, 0.5, without), which new crossfades get "
					"(event.crossfade, and crossfade.set without a mode, as audio quantize and closing gaps use it), "
					"and its length in seconds, by which event.crossfade makes events overlap whose clips overlap; "
					"the crossfade editor's As Default sets it.",
					Json{{"type", "object"},
						{"properties",
							{{"mode", {{"type", "string"}, {"enum", crossfadeModeNames()}}},
								{"shape", {{"type", "string"}, {"enum", fadeShapeNames()}}},
								{"outShape", {{"type", "string"}, {"enum", fadeShapeNames()}}}, {"points", fadePoints},
								{"interpolation", interpolation}, {"outPoints", fadePoints},
								{"outInterpolation", interpolation}, {"length", {{"type", "number"}, {"minimum", 0}}},
								{"splicePoint", {{"type", "number"}, {"exclusiveMinimum", 0}, {"exclusiveMaximum", 1}}},
								{"outSplicePoint",
									{{"type", "number"}, {"exclusiveMinimum", 0}, {"exclusiveMaximum", 1}}}}},
						{"required", {"mode", "shape", "outShape"}}, {"additionalProperties", false}},
					Json{{"mode", "equalGain"}, {"shape", "linear"}, {"outShape", "linear"}, {"length", 0.01}}},
				{"editing.defaultFadeIn",
					"The default fade in (reference manual p. 385): its shape, plus the points and interpolation of a "
					"curve drawn with points as audioEvent.setFades takes them, and length in seconds, which Apply "
					"Standard Fade In gives the selected audio events; the fade dialog's As Default sets it.",
					defaultFade, Json{{"shape", "linear"}, {"length", 0.01}}},
				{"editing.defaultFadeOut",
					"The default fade out (reference manual p. 385): its shape, plus the points and interpolation of a "
					"curve drawn with points as audioEvent.setFades takes them, and length in seconds, which Apply "
					"Standard Fade Out gives the selected audio events; the fade dialog's As Default sets it.",
					defaultFade, Json{{"shape", "linear"}, {"length", 0.01}}},
				{"editing.defaultTimeBase",
					"The time base of new tracks when track.add gives none (Default Track Time Type, reference manual "
					"pp. 230, 1595): musical (bars and beats, so their events follow tempo changes), linear (time, so "
					"they stay), or followTimeFormat: musical while the project's primary time format (project.set "
					"timeFormat) is barsBeats, linear with any other. Folder, ruler, tempo and signature tracks, "
					"which hold no events of their own, are musical.",
					Json{{"type", "string"}, {"enum", {"musical", "linear", "followTimeFormat"}}}, "musical", true},
				{"editing.dragDelay",
					"Drag Delay (reference manual p. 256): how long a press on events and parts in the project window "
					"is held before dragging them moves them, in milliseconds, 0 to 1000; 0 moves them at once.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 1000}}, 200, true},
				{"editing.maxUndoSteps",
					"Maximum Undo Steps (reference manual p. 112): how many undo steps the history keeps, 0 to 100000; "
					"the oldest steps beyond it are dropped, and 0 keeps them all.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 100000}}, 0, true},
				{"editing.importAudioConvert",
					"Use Settings imports audio files with Convert to Project Sample Rate (audioFile.import convert; "
					"see editing.onImportAudio).",
					Json{{"type", "boolean"}}, true, true},
				{"editing.importAudioCopy",
					"Use Settings imports audio files with Copy Files to Project Folder (audioFile.import copy).",
					Json{{"type", "boolean"}}, true, true},
				{"editing.importAudioNameFormat",
					"The names of the files Split Channels writes (audioFile.import nameFormat): dash (take-L.wav), "
					"underscore (take_L.wav), dot (take.L.wav) or space (take L.wav).",
					Json{{"type", "string"}, {"enum", {"dash", "underscore", "dot", "space"}}}, "dash", true},
				{"editing.importAudioOneTrack",
					"Use Settings imports several audio files one after another on one track (audioFile.import "
					"oneTrack).",
					Json{{"type", "boolean"}}, false},
				{"editing.importAudioSplitChannels",
					"Use Settings imports audio files with Split Channels (audioFile.import splitChannels).",
					Json{{"type", "boolean"}}, false, true},
				{"editing.legatoBetweenSelected",
					"Legato Mode: Between Selected Notes Only (reference manual p. 1599): MIDI > Functions > Legato "
					"extends the selected notes to the next selected note, not to the next note.",
					Json{{"type", "boolean"}}, false, true},
				{"editing.legatoOverlap",
					"Legato Overlap (reference manual p. 1599): how far MIDI > Functions > Legato extends notes past "
					"the start of the next note, in ticks of 480 per quarter note, -1920 to 1920; negative values "
					"leave a gap.",
					Json{{"type", "integer"}, {"minimum", -1920}, {"maximum", 1920}}, 0, true},
				{"editing.strumSpacing",
					"Strum (MIDI > Functions > Strum, #1856): the time between successive notes of a chord, in "
					"ticks of 480 per quarter note, 1 to 1920.",
					Json{{"type", "integer"}, {"minimum", 1}, {"maximum", 1920}}, 30, true},
				{"editing.strumDirection",
					"Strum's direction (MIDI > Functions > Strum, #1856): up from the lowest note of each chord, "
					"down from the highest, or alternating one chord up and the next down.",
					Json{{"type", "string"}, {"enum", {"up", "down", "alternating"}}}, "up", true},
				{"editing.strumRandom",
					"Strum's random variation (MIDI > Functions > Strum, #1856): up to this part of the spacing "
					"added to each note's offset, 0 to 1.",
					Json{{"type", "number"}, {"minimum", 0}, {"maximum", 1}}, 0.0, true},
				{"editing.stretchFactor",
					"Stretch's factor (MIDI > Functions > Stretch, #1856): how many times as long the selected notes' "
					"span gets, from its start, 0.1 to 10.",
					Json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 10}}, 2.0, true},
				{"editing.stretchCurve",
					"Stretch Curve (#1856): bends MIDI > Functions > Stretch and the key editor's Sizing Applies Time "
					"Stretch, -1 to 1: 0 is linear, above 0 a ritardando, the notes coming gradually further apart, "
					"below 0 an accelerando.",
					Json{{"type", "number"}, {"minimum", -1}, {"maximum", 1}}, 0.0, true},
				{"editing.offlineProcessingFavorites",
					"The favorites of the offline processing window (reference manual pp. 578, 583-585), saved "
					"globally: up to 36 single processes or process batches on 4 banks (0 to 3), each with its name, "
					"the settings it keeps and, for an envelope's points, the sample rate they are relative to. "
					"clip.favorites, clip.saveFavorite, clip.renameFavorite and clip.removeFavorite change them.",
					Json{{"type", "array"}, {"maxItems", 36}, {"items", offlineFavorite}}, Json::array()},
				{"editing.onProcessingSharedClips",
					"On Processing Shared Clips (reference manual pp. 1597-1598): what applying offline processing to "
					"an audio event whose clip another event, sampler track or drum pad uses does. openOptionsDialog "
					"asks whether the selected events get new versions of the clip or all its users change; "
					"createNewVersion and processExistingClip choose without asking. The dialogs pass the choice as "
					"sharedCopies newVersion or all.",
					Json{
						{"type", "string"}, {"enum", {"openOptionsDialog", "createNewVersion", "processExistingClip"}}},
					"openOptionsDialog", true},
				{"editing.onImportAudio",
					"What importing audio files in the project window does (reference manual p. 357): "
					"openOptionsDialog opens the Import Options dialog, useSettings imports at once with the "
					"editing.importAudio* settings. The dialog's Do not ask again switches to useSettings.",
					Json{{"type", "string"}, {"enum", {"openOptionsDialog", "useSettings"}}}, "openOptionsDialog",
					true},
				{"editing.soloRecordFollowFocus",
					"'Edit Solo'/'Record in MIDI Editors' Follow Focus (reference manual p. 1595): while the project "
					"window has the keyboard focus outside its lower zone and the in-place editors, Solo Editor and "
					"Record in Editor of the MIDI editors are suspended (editor.suspend). Off, the editors keep them "
					"while they are open.",
					Json{{"type", "boolean"}}, false, true},
				{"editing.rangeToolSplitsPartlySelectedEvents",
					"Range Tool Splits Partly Selected Events (reference manual pp. 276-277, 293, 1595): Mute, Unmute, "
					"Invert Phase On/Off, and Range Start and Range End to Cursor on a selection range work on "
					"what "
					"lies in it, cutting the events and parts it reaches into at its edges (range.set, range.move). "
					"Off, "
					"they work on the selected events. Mute Source Events of a range render (track.renderInPlace, p. "
					"1476) follows it too: on, it mutes what lies in the range, cut at its edges; off, every event and "
					"part the range reaches into, whole (range.set's whole).",
					Json{{"type", "boolean"}}, false, true},
				{"editing.tempoType",
					"The type of new tempo events (reference manual p. 1448): ramp changes the tempo gradually from "
					"the event before, step jumps, auto takes the type of the event before (tempo.add, tempo.tap).",
					Json{{"type", "string"}, {"enum", {"ramp", "step", "auto"}}}, "auto"},
				{"editing.treatMutedAudioLikeDeleted",
					"Treat Muted Audio Events like Deleted (reference manual p. 1597): a muted audio event plays "
					"nothing and hides nothing, so where it lies in front of another, that one plays. Off, a muted "
					"event keeps its place in the stack and silences what lies behind it, which p. 228 advises when "
					"assembling stacked takes.",
					Json{{"type", "boolean"}}, true, true},
				{"editing.wheelEventVolumeAndFades",
					"Use Mouse Wheel for Event Volume and Fades (reference manual p. 1597): the mouse wheel over an "
					"audio event in the project window changes its volume, and with Shift its fade in (in the "
					"event's left half) or fade out (in its right half), instead of scrolling.",
					Json{{"type", "boolean"}}, false, true},
				{"editing.doubleClickOpensEditorIn",
					"Double-click opens Editor in a Window/in Lower Zone (reference manual p. 1603): where a double "
					"click on a MIDI part or an audio part in the project window and Open/Close Editor "
					"(editor.openClose, Return) open the editor, the editor window or the project window's lower "
					"zone, whose editor then takes the keyboard focus (p. 100).",
					Json{{"type", "string"}, {"enum", {"window", "lowerZone"}}}, "lowerZone", true},
				{"editing.useDrumEditor",
					"Use Drum Editor when Drum Map is assigned (reference manual p. 1603): a closed editor opens the "
					"parts of a track with a drum map in the drum editor (editor.open), and the event display shows "
					"their notes as drum symbols whatever ui.partDataMode says.",
					Json{{"type", "boolean"}}, true, true},
				{"meter.alignmentLevel",
					"Alignment level (reference manual p. 534): where the meter display's broadcast scales "
					"(meter.scale din, ebu, british and nordic) put their alignment level: -9, -12, -14, -15, -18, "
					"-20 or -22 dBFS.",
					Json{{"type", "number"}, {"enum", {-9, -12, -14, -15, -18, -20, -22}}}, -18.0},
				{"meter.colorHandleColors",
					"The colors a new meter color handle gets (reference manual p. 468), in turn as handles are "
					"added, each \"#rrggbb\": the colors are the user's, not a theme's.",
					Json{{"type", "array"}, {"minItems", 1},
						{"items", Json{{"type", "string"}, {"pattern", "^#[0-9A-Fa-f]{6}$"}, {"maxLength", 7}}}},
					Json::array({"#3fae4f", "#9fbf2f", "#e0c020", "#e08020", "#d03030"})},
				{"meter.colorHandles",
					"The level meters' color handles (reference manual pp. 467-468), by scale (meter.scale's names): "
					"each a level in dB, where the meter changes its color, with the colors below it (lower) and "
					"above it (upper), \"#rrggbb\". A meter whose scale has handles draws them as solid slices, "
					"blending between neighboring handles and stepping at its level where a handle's colors differ; a "
					"scale without handles, and every scale until the user edits one, draws the theme's meter fill. "
					"The channel meters draw the +3 dB digital scale's (digital3).",
					colorHandlesSchema(), Json::object(), true},
				{"meter.fallback",
					"Meters' Fallback (reference manual p. 1614): how fast the channel meters' and the master meter's "
					"bars fall after a "
					"peak, 1 to 100 dB per second.",
					Json{{"type", "number"}, {"minimum", 1}, {"maximum", 100}}, 20.0, true},
				{"meter.holdForever",
					"Meter Peak - Hold Forever (reference manual p. 467): the channel meters' peak marks hold the "
					"highest level until the meters are reset (meter.reset); off, for meter.peakHoldTime.",
					Json{{"type", "boolean"}}, false},
				{"meter.holdOnStop",
					"Hold on Stop (reference manual p. 540): the loudness measurement (meter.get's integrated, range, "
					"seconds, the maxima and the main mix's truePeakMax) stays when playback stops; off, it starts "
					"over there.",
					Json{{"type", "boolean"}}, true},
				{"meter.holdPeaks",
					"Meter Peak - Hold Peaks (reference manual p. 467): the channel meters show the highest levels "
					"as peak marks.",
					Json{{"type", "boolean"}}, true},
				{"meter.integratedReference",
					"Integrated threshold (reference manual p. 539): the meter display's Integrated readout turns red "
					"above "
					"this reference plus meter.integratedTolerance, in LUFS.",
					Json{{"type", "number"}, {"minimum", -70}, {"maximum", 0}}, -23.0},
				{"meter.integratedTolerance",
					"Integrated threshold's tolerance (reference manual p. 539), 0 to 10, in LU.",
					Json{{"type", "number"}, {"minimum", 0}, {"maximum", 10}}, 1.0},
				{"meter.loudnessScale",
					"EBU Scale (reference manual p. 539): the meter display's loudness bars on the EBU +9 scale, -41 "
					"to -14 LUFS, or on the EBU +18 scale, -59 to -5 LUFS.",
					Json{{"type", "string"}, {"enum", {"ebu9", "ebu18"}}}, "ebu9"},
				{"meter.loudnessUnit",
					"Unit (reference manual p. 539): the meter display shows loudness in LUFS, or in LU relative to "
					"-23 LUFS.",
					Json{{"type", "string"}, {"enum", {"lufs", "lu"}}}, "lufs"},
				{"meter.measureLoudness",
					"Measure Loudness (reference manual p. 537): playback measures the loudness (see meter.get); off, "
					"it measures nothing, and the momentary and short-term loudness and the true peak still follow "
					"the signal.",
					Json{{"type", "boolean"}}, true},
				{"meter.momentaryMaxReference",
					"Momentary Max. threshold (reference manual p. 539): the meter display's Momentary Max. readout "
					"turns red above "
					"this reference plus meter.momentaryMaxTolerance, in LUFS.",
					Json{{"type", "number"}, {"minimum", -70}, {"maximum", 0}}, -15.0},
				{"meter.momentaryMaxTolerance",
					"Momentary Max. threshold's tolerance (reference manual p. 539), 0 to 10, in LU.",
					Json{{"type", "number"}, {"minimum", 0}, {"maximum", 10}}, 0.0},
				{"meter.peakHoldTime",
					"Meters' Peak Hold Time (reference manual p. 1614): how long the channel meters' peak marks hold "
					"a peak, 500 to 30000 ms, unless meter.holdForever is on.",
					Json{{"type", "integer"}, {"minimum", 500}, {"maximum", 30000}}, 2000, true},
				{"meter.position",
					"Meter Position (reference manual p. 467): where the channel meters measure (see meter.get): "
					"input, after the pre section (its input gain and low and high cut); postFader, after the fader "
					"and muting, without the "
					"panner; postPanner, after the panner too, both sides of a mono channel's panner.",
					Json{{"type", "string"}, {"enum", {"input", "postFader", "postPanner"}}}, "postPanner"},
				{"meter.presets",
					"The measurement presets of the meter display's thresholds (reference manual p. 539), by name: "
					"each the values of the settings meter.momentaryMaxReference, meter.momentaryMaxTolerance and so "
					"on for shortTerm, integrated and truePeak (meter.savePreset). Loading one is settings.set with "
					"its "
					"values.",
					Json{{"type", "object"}}, Json::object()},
				{"link.enabled",
					"Ableton Link: this project, other applications and other devices on the local network play at one "
					"tempo with their bars aligned (see link.set).",
					Json{{"type", "boolean"}}, false},
				{"link.startStopSync",
					"Start Stop Sync: with Ableton Link on, starting and stopping playback here starts and stops the "
					"peers that share it too, and the other way round (see link.set).",
					Json{{"type", "boolean"}}, false},
				{"headTracking.device",
					"The device that sends the head's orientation (reference manual pp. 862-866, "
					"docs/features/head-tracking.md): none, or osc for an OSC server whose messages head tracking "
					"receives on 127.0.0.1 at headTracking.port.",
					Json{{"type", "string"}, {"enum", {"none", "osc"}}}, "none"},
				{"headTracking.port",
					"The UDP port on which head tracking's OSC server listens when headTracking.device is osc "
					"(reference manual p. 863).",
					Json{{"type", "integer"}, {"minimum", 1}, {"maximum", 65535}}, 7000},
				{"meter.resetOnStart",
					"Reset on Start: the loudness meter, and the main mix's peak and RMS maxima, start over when "
					"playback starts (see meter.get).",
					Json{{"type", "boolean"}}, false},
				{"meter.rmsAes17",
					"AES 17 (reference manual p. 540): the master meter's RMS level is 3 dB higher, so that a sine's "
					"RMS level is its peak level (see meter.get).",
					Json{{"type", "boolean"}}, false},
				{"meter.rmsResolution",
					"Resolution (reference manual p. 540): how much of the signal the master meter's RMS level "
					"averages, 1 to 1000 ms (see meter.get).",
					Json{{"type", "integer"}, {"minimum", 1}, {"maximum", 1000}}, 300},
				{"meter.scale",
					"The master meter's Peak Program Meter scale (reference manual p. 534): digital (-60 to 0 dBFS), "
					"din, ebu, british and nordic (the broadcast scales, at meter.alignmentLevel), k20, k14 and k12 "
					"(the K-System), or digital3, digital6 and digital12 (up to +3, +6 and +12 dBFS). Its headroom is "
					"a red line.",
					Json{{"type", "string"},
						{"enum",
							{"digital", "din", "ebu", "british", "nordic", "k20", "k14", "k12", "digital3", "digital6",
								"digital12"}}},
					"digital"},
				{"meter.shortTermReference",
					"Short-Term threshold (reference manual p. 539): the meter display's Short-Term readout turns red "
					"above "
					"this reference plus meter.shortTermTolerance, in LUFS.",
					Json{{"type", "number"}, {"minimum", -70}, {"maximum", 0}}, -18.0},
				{"meter.shortTermTolerance",
					"Short-Term threshold's tolerance (reference manual p. 539), 0 to 10, in LU.",
					Json{{"type", "number"}, {"minimum", 0}, {"maximum", 10}}, 0.0},
				{"meter.truePeakReference",
					"True Peak threshold (reference manual p. 539): the meter display's True Peak readout turns red "
					"above "
					"this reference plus meter.truePeakTolerance, in dBTP.",
					Json{{"type", "number"}, {"minimum", -20}, {"maximum", 3}}, -1.0},
				{"meter.truePeakTolerance",
					"True Peak threshold's tolerance (reference manual p. 539), 0 to 10, in dB.",
					Json{{"type", "number"}, {"minimum", 0}, {"maximum", 10}}, 0.0},
				{"mixer.showTrimAutomation",
					"Whether the mixer's channel strips show the Trim Automation button beside Read and Write "
					"Automation "
					"(docs/features/automation.md): off by default, so the strips keep their Read and Write buttons "
					"alone until Set up Window Layout shows it. The button switches track.set's trimAutomation.",
					Json{{"type", "boolean"}}, false},
				{"mixer.snapshotRecall",
					"The mixer snapshots' recall settings (the Mixer Snapshot Recall Settings dialog, reference manual "
					"pp. 453-454), which every mixer of the app shares and which last across projects and restarts: "
					"pre "
					"(the filters, the gain and the phase), inserts, eq, strip (the channel strip modules), sends, pan "
					"and volume recall those settings of a snapshot, selectedOnly recalls only the mixer's selected "
					"channels, and warnBeforeDeletingPluginAutomation opens a warning when a recall goes to a channel "
					"that has automation data, whose plug-in automation the recall may delete (pp. 452-453).",
					Json{{"type", "object"},
						{"properties",
							{{"pre", {{"type", "boolean"}}}, {"inserts", {{"type", "boolean"}}},
								{"eq", {{"type", "boolean"}}}, {"strip", {{"type", "boolean"}}},
								{"sends", {{"type", "boolean"}}}, {"pan", {{"type", "boolean"}}},
								{"volume", {{"type", "boolean"}}}, {"selectedOnly", {{"type", "boolean"}}},
								{"warnBeforeDeletingPluginAutomation", {{"type", "boolean"}}}}},
						{"additionalProperties", false}},
					Json{{"pre", true}, {"inserts", true}, {"eq", true}, {"strip", true}, {"sends", true},
						{"pan", true}, {"volume", true}, {"selectedOnly", false},
						{"warnBeforeDeletingPluginAutomation", true}}},
				{"mixer.scrollToSelectedChannel",
					"Scroll to Selected Channel (the mixer's Functions menu, reference manual p. 461): while on, "
					"selecting a channel in a mixer scrolls the fader section to show its strip.",
					Json{{"type", "boolean"}}, false},
				{"midi.chaseBeyondParts",
					"Chases controller events from the whole track; off, only from the MIDI parts under the "
					"position, so none outside parts.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.chaseControllers",
					"Where playback starts or jumps, or the cursor moves while stopped, MIDI tracks send each control "
					"change's last value before that position.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.chaseNotes",
					"Where playback starts or jumps, MIDI tracks start the notes that sound at that position, after "
					"the "
					"last key switch of each pitch before it that an articulation map's sound slots played, for a "
					"sample, so that the instrument plays the articulation it had there.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.chasePitchBend",
					"Where playback starts or jumps, or the cursor moves while stopped, MIDI tracks send each "
					"channel's last pitch bend before that position.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.chasePrograms",
					"Where playback starts or jumps, or the cursor moves while stopped, MIDI tracks send each "
					"channel's last program change before that position.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.controllerNames",
					"The names of MIDI controllers (#1870, docs/features/controller-names.md), which controller lanes, "
					"the controller menus, the list editor, the inspector and MIDI learn show instead of the "
					"standard ones: for each kind, controller (CC, 0 to 127), registered (RPN) or assignable (NRPN, "
					"0 to 16383, bank * 128 + index), the names by number as a decimal string. A MIDI device's own "
					"controllerNames (midi.devices) go before these. midiController.setName and "
					"midiController.resetName change them.",
					midi::controllerNamesSchema(), Json::object()},
				{"midi.devices",
					"The installed MIDI devices (midiDevice.install), by name: each has banks, an optional "
					"bankAssignment and an optional output, the MIDI output port it is connected to. Each bank has a "
					"name and patches, each patch a name, a program (0 to 127), an "
					"optional bank (0 to 16383, sent as bank select MSB and LSB) and an optional folder it is listed "
					"in, a path with / between nested folders; a bank's optional folders are folders it keeps even "
					"while they are empty. bankAssignment gives MIDI channels \"1\" to \"16\" a bank by its index "
					"(midiDevice.set). A "
					"MIDI track that names a device (channel.set device) chooses its program and bank by patch, and "
					"plays to the device's output when it plays to neither an instrument nor a port of its own. A "
					"device's optional controllerNames are the names it gives MIDI controllers, as "
					"midi.controllerNames "
					"has them (midiController.setName).",
					midi::devicesSchema(), Json::object()},
				{"midi.exportAutomation",
					"Export Automation (reference manual p. 1611): File > Export > MIDI File includes automation as "
					"MIDI controller events.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.exportDelay",
					"Export includes Delay (reference manual p. 1612): File > Export > MIDI File writes the events "
					"where the tracks' delays play them.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.exportInspectorPatch",
					"Export Inspector Patch (reference manual p. 1611): File > Export > MIDI File includes each "
					"track's Inspector patch as bank select and program change events.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.exportInspectorVolumePan",
					"Export Inspector Volume/Pan (reference manual p. 1611): File > Export > MIDI File includes each "
					"track's Inspector MIDI volume and pan as CC 7 and CC 10 events.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.exportInserts",
					"Export Inserts (reference manual p. 1611): File > Export > MIDI File includes MIDI modifiers and "
					"MIDI inserts.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.exportLocatorRange",
					"Export Locator Range (reference manual p. 1612): File > Export > MIDI File exports only the range "
					"between the left and right locators, moved to the file's start.",
					Json{{"type", "boolean"}}, false, true},
				{"midi.exportMarkers",
					"Export Markers (reference manual p. 1611): File > Export > MIDI File includes markers as standard "
					"MIDI file marker events.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.exportResolution",
					"Export Resolution (reference manual pp. 1611-1612): the exported MIDI file's ticks per quarter "
					"note, 24 to 960 (midiFile.export ppq).",
					Json{{"type", "integer"}, {"minimum", 24}, {"maximum", 960}}, 480, true},
				{"midi.exportSends",
					"Export Sends (reference manual p. 1611): File > Export > MIDI File includes MIDI sends.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.exportType0",
					"Export as Type 0 (reference manual p. 1611): File > Export > MIDI File writes all data to one "
					"track, on different MIDI channels, instead of a type 1 file with a track per track.",
					Json{{"type", "boolean"}}, false, true},
				{"midi.importAutomation",
					"Import Controller as Automation Tracks (reference manual p. 365): importing a MIDI file in the "
					"project window moves its continuous controllers into automation lanes (midiFile.import "
					"automation).",
					Json{{"type", "boolean"}}, false, true},
				{"midi.importDestination",
					"Destination (reference manual p. 365): importing a MIDI file in the project window makes midi "
					"or instrument tracks (midiFile.import trackType).",
					Json{{"type", "string"}, {"enum", {"midi", "instrument"}}}, "midi", true},
				{"midi.importDissolveFormat0",
					"Auto Dissolve Format 0 (reference manual p. 365): a type 0 MIDI file imported in the project "
					"window gets a track per MIDI channel; off, one track (midiFile.import dissolve).",
					Json{{"type", "boolean"}}, true, true},
				{"midi.importExtractPatch",
					"Extract First Patch (reference manual p. 364): a MIDI file imported in the project window gives "
					"each MIDI track's first program change and bank select to the track's program and bank "
					"(midiFile.import extractPatch).",
					Json{{"type", "boolean"}}, true, true},
				{"midi.importExtractVolumePan",
					"Extract First Volume/Pan (reference manual p. 364): a MIDI file imported in the project window "
					"gives each MIDI track's first MIDI volume and pan to the track's (midiFile.import "
					"extractVolumePan).",
					Json{{"type", "boolean"}}, true, true},
				{"midi.importIgnoreTempo",
					"Ignore Master Track Events on Merge (reference manual p. 365): a MIDI file imported into the "
					"open project leaves its tempo and time signatures as they are (midiFile.import tempo false); a "
					"MIDI file imported into a new project always brings its own.",
					Json{{"type", "boolean"}}, false, true},
				{"midi.importMarkers",
					"Import Markers (reference manual p. 365): importing a MIDI file in the project window adds its "
					"markers (midiFile.import markers).",
					Json{{"type", "boolean"}}, true, true},
				{"midi.importSinglePart",
					"Import Dropped File as Single Part (reference manual p. 365): a MIDI file dropped on the project "
					"window goes into one part, on the MIDI or instrument track it is dropped on or a new one "
					"(midiFile.import singlePart).",
					Json{{"type", "boolean"}}, false, true},
				{"midi.importToLeftLocator",
					"Import to Left Locator (reference manual p. 365): File > Import > MIDI File places the file at "
					"the left locator instead of the project start (midiFile.import position).",
					Json{{"type", "boolean"}}, false, true},
				{"midi.neverResetChasedControllers",
					"Never Reset Chased Controllers (reference manual p. 1610): when playback stops or jumps to a new "
					"position, the pedals that hold notes (sustain, sostenuto, hold 2), modulation and pitch bend stay "
					"where playback left them. Off, those that nothing sets at the new position go back to rest, "
					"except "
					"the ones held on a MIDI input.",
					Json{{"type", "boolean"}}, false, true},
				{"midi.newControllerEvents",
					"Type of New Controller Events (reference manual p. 1159): how new MIDI controller events change "
					"from the previous event of their lane, step or ramp (reference manual pp. 1181-1182). Recorded "
					"control changes 0, 32, 64, 98 to 101 and 120 to 122 stay steps.",
					Json{{"type", "string"}, {"enum", {"step", "ramp"}}}, "step"},
				{"midi.portSettings",
					"The MIDI ports' settings (midi.setPort), by backend/in or out/port id, also for ports that aren't "
					"connected: the name shown (showAs), whether it is visible, and for inputs whether it belongs to "
					"all MIDI inputs (inAllInputs) and its MPE input (mpe: the whole setup once a member differs from "
					"the defaults or the detected device's preset), and for outputs their MPE zone (mpeOutput). Ports "
					"without an entry show their system name, are visible, belong to all MIDI inputs and have no MPE "
					"input, but for a detected MPE device's input (mpeDevice in midi.ports), which has the device's "
					"preset. Members of an entry that this GNUbase doesn't know, from a later one, stay.",
					Json{{"type", "object"},
						{"additionalProperties",
							{{"type", "object"},
								{"properties",
									{{"showAs", {{"type", "string"}}}, {"visible", {{"type", "boolean"}}},
										{"inAllInputs", {{"type", "boolean"}}},
										{"mpe", mpeSettingSchema(midi::mpeSchema())},
										{"mpeOutput", mpeSettingSchema(midi::mpeOutputSchema())}}}}}},
					Json::object()},
				{"midi.insertResetEvents",
					"Insert Reset Events after Record (reference manual p. 1610): each recorded MIDI part gets a Reset "
					"All Controllers (CC 121) at its end, on each MIDI channel that was recorded, so that no sustain "
					"pedal, bend or modulation stays when a recording stops before its release.",
					Json{{"type", "boolean"}}, false, true},
				{"midi.lengthAdjustment",
					"Length Adjustment (reference manual p. 1610), in ticks of 120 per sixteenth note: the shortest "
					"gap "
					"between the end of a recorded note and the start of the next one played with the same pitch and "
					"MIDI channel, which the recording shortens the note for; 0 leaves the notes as they were played.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 480}}, 0, true},
				{"midi.latencyCompensationDefault",
					"ASIO Latency Compensation Active by Default (reference manual p. 1616): the initial state of the "
					"latency compensation switch of new MIDI and instrument tracks. On by default; changing it leaves "
					"the "
					"existing tracks as they are.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.recordCatchRange",
					"MIDI record catch range in ms, 0 to 1000: MIDI input that comes this long before a recording "
					"starts is recorded at its start, so that the very start isn't lost.",
					Json{{"type", "number"}, {"minimum", 0}, {"maximum", 1000}}, 0.0, true},
				{"midi.recordEnableThru",
					"Record-Enable allows MIDI Thru (reference manual p. 1615): record-enabled MIDI and instrument "
					"tracks play what comes from their MIDI input. Off, they only record it, and play it while they "
					"monitor.",
					Json{{"type", "boolean"}}, true, true},
				{"midi.scales",
					"The musical scales (Musical Scale Setup, reference manual p. 1332), which midi.scales lists: "
					"unused, the factory scales that the lists of scales leave out, by name; removed, those that the "
					"Musical Scale Setup doesn't show either; changed, the factory scales that the user changed, each "
					"with its own name as scale and its new name and pitches, or one of them; and own, the user's own "
					"scales, each with a name, its pitches as semitones above its root (0 to 11; the root, 0, always "
					"belongs to it) and whether the lists offer it (use, true without). A name that a factory scale or "
					"a scale before it has names that one. What names a factory scale, such as a saved project, finds "
					"it by its own name, also once it is renamed or removed.",
					Json{{"type", "object"},
						{"properties",
							{{"unused", {{"type", "array"}, {"items", {{"type", "string"}}}}},
								{"removed", {{"type", "array"}, {"items", {{"type", "string"}}}}},
								{"changed",
									{{"type", "array"},
										{"items",
											{{"type", "object"},
												{"properties",
													{{"scale", {{"type", "string"}}}, {"name", {{"type", "string"}}},
														{"pitches",
															{{"type", "array"},
																{"items",
																	{{"type", "integer"}, {"minimum", 0},
																		{"maximum", 11}}}}}}},
												{"required", Json::array({"scale"})}}}}},
								{"own",
									{{"type", "array"}, {"maxItems", 128},
										{"items",
											{{"type", "object"},
												{"properties",
													{{"name", {{"type", "string"}, {"minLength", 1}}},
														{"pitches",
															{{"type", "array"},
																{"items",
																	{{"type", "integer"}, {"minimum", 0},
																		{"maximum", 11}}}}},
														{"use", {{"type", "boolean"}}}}},
												{"required", Json::array({"name", "pitches"})}}}}}}}},
					Json{{"unused", Json::array()}, {"own", Json::array()}}},
				{"midi.recordFilter",
					"The MIDI filter (reference manual p. 1613). What MIDI recording leaves out: types, of notes, "
					"controllers, pitchBend, channelPressure, polyPressure, programs and sysEx, which still play "
					"(unless "
					"midi.thruFilter has them); channels, MIDI channels 1 to 16, and controllers, controller numbers 0 "
					"to 127, which MIDI thru leaves out too.",
					Json{{"type", "object"},
						{"properties",
							{{"types",
								 {{"type", "array"},
									 {"items",
										 {{"type", "string"},
											 {"enum",
												 {"notes", "controllers", "pitchBend", "channelPressure",
													 "polyPressure", "programs", "sysEx"}}}}}},
								{"channels",
									{{"type", "array"},
										{"items", {{"type", "integer"}, {"minimum", 1}, {"maximum", 16}}}}},
								{"controllers",
									{{"type", "array"},
										{"items", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}}}}}}},
					Json::object(), true},
				{"midi.replaceInEditors",
					"Replace Recording in Editors (reference manual p. 1616): what a recording into a MIDI editor's "
					"part (editor.set recordInEditor) replaces there with the MIDI record mode replace: none, "
					"controllers or all, controllers and notes.",
					Json{{"type", "string"}, {"enum", {"none", "controllers", "all"}}}, "none", true},
				{"midi.resetOnStop",
					"Reset on Stop (reference manual pp. 352, 1610): when playback stops, ends held instrument "
					"notes and resets controllers on every MIDI channel of instruments and open MIDI output ports, "
					"as MIDI > Reset does. Off by default; activate it on the Preferences MIDI page.",
					Json{{"type", "boolean"}}, false, true},
				{"midi.retrospectiveEvents",
					"How many MIDI events each MIDI or instrument track's retrospective buffer keeps of what came "
					"from its MIDI input while it didn't record (midi.insertRetrospective); 0 keeps none, only the "
					"catch "
					"range's input (midi.recordCatchRange). Of SysEx a buffer keeps at most 4 MiB: the oldest events "
					"go first.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 100000}}, 10000, true},
				{"midi.thruFilter",
					"The MIDI filter's Thru section (reference manual p. 1613): what MIDI thru leaves out, which is "
					"still recorded: types, of notes, controllers, pitchBend, channelPressure, polyPressure, "
					"programs and sysEx, by default sysEx, as a dump echoed to its device confuses it (p. 1256). MIDI "
					"thru also leaves out midi.recordFilter's channels and controllers.",
					Json{{"type", "object"}, {"additionalProperties", false},
						{"properties",
							{{"types",
								{{"type", "array"},
									{"items",
										{{"type", "string"},
											{"enum",
												{"notes", "controllers", "pitchBend", "channelPressure", "polyPressure",
													"programs", "sysEx"}}}}}}}}},
					Json{{"types", Json::array({"sysEx"})}}, true},
				{"midi.snapPartsToBars", "Recorded MIDI parts start and end at whole bars.", Json{{"type", "boolean"}},
					true, true},
				{"midi.windowsMidiServices",
					"Use Windows MIDI Services (the MIDI backend wms) instead of WinMM where Windows has it: MIDI 2.0 "
					"devices keep their full resolution and per-note controllers. The ports get other ids, so their "
					"settings and the tracks' MIDI inputs and outputs have to be chosen again. Experimental, so off "
					"by default. midi.ports tells which of the two is used. Windows only.",
					Json{{"type", "boolean"}}, false},
				{"modulators.defaultPresets",
					"The default preset of each modulator type (Save as Default Preset, reference manual p. 1075), by "
					"modulator type: the preset's name in Modulator Presets. modulator.add applies it to every new "
					"modulator of the type; modulator.setDefaultPreset and modulator.clearDefaultPreset change it.",
					Json{{"type", "object"}, {"additionalProperties", {{"type", "string"}}}}, Json::object()},
				{"preferences.presets",
					"The preferences dialog's presets (reference manual pp. 1593-1595), by name: each the values of "
					"the user settings it sets, all of them or only some (preferences.savePreset). Applying one is "
					"settings.set with its values.",
					Json{{"type", "object"}, {"additionalProperties", {{"type", "object"}}}}, Json::object()},
				// The plugin manager window's settings (docs/features/plugin-manager.md, #117).
				{"plugins.folders",
					"Folders to scan for CLAP and VST3 plug-ins in addition to the standard folders and CLAP_PATH: "
					"plugins.scan without paths scans them, and a scan runs at startup "
					"(docs/features/plugin-manager.md).",
					Json{{"type", "array"}, {"items", {{"type", "string"}, {"minLength", 1}}}}, Json::array()},
				{"plugins.fstFolders",
					"Folders to scan for VST2-compatible (FST) plug-ins in addition to the standard folders and "
					"VST_PATH "
					"(the VST 2 plug-in paths, reference manual p. 1003): .dll files on Windows, .so files on Linux, "
					".vst bundles on macOS (docs/features/plugin-manager.md).",
					Json{{"type", "array"}, {"items", {{"type", "string"}, {"minLength", 1}}}}, Json::array()},
				{"plugins.hostingMode",
					"How plugins are grouped into plugin host processes (pluginhost.get, pluginhost.setMode): shared, "
					"perVendor, perPlugin or perInstance. A plugin can have an override of its own in "
					"plugins.hostingOverrides. Restored when GNUbase starts; the default is perVendor "
					"(docs/features/plugin-hosting.md).",
					Json{
						{"type", "string"}, {"enum", Json::array({"shared", "perVendor", "perPlugin", "perInstance"})}},
					"perVendor"},
				{"plugins.hostingOverrides",
					"Hosting modes of individual plugins, by plugin id, that differ from plugins.hostingMode "
					"(pluginhost.setOverride): each shared, perVendor, perPlugin or perInstance. Restored when GNUbase "
					"starts.",
					Json{{"type", "object"},
						{"additionalProperties",
							{{"type", "string"},
								{"enum", Json::array({"shared", "perVendor", "perPlugin", "perInstance"})}}}},
					Json::object()},
				{"plugins.blocklist",
					"The blocklist (reference manual pp. 1000, 1005-1006): the plug-ins that are installed but not "
					"loaded, because they can lead to stability problems or even crash GNUbase, each with its id, "
					"the path of its file and why it is on the list (the plugin scan, #66, adds them, and so does a "
					"plugin that fails twice in its host process, #65; plugins.reactivate takes them off).",
					Json{{"type", "array"},
						{"items",
							{{"type", "object"},
								{"properties",
									{{"id", {{"type", "string"}, {"minLength", 1}}}, {"path", {{"type", "string"}}},
										{"reason", {{"type", "string"}}}}},
								{"required", Json::array({"id"})}, {"additionalProperties", false}}}},
					Json::array()},
				{"plugins.scanCache",
					"What the plugin scan (#66) found in each plugin file, by path: the file's modification time, "
					"size, format, plugins and the version of the scan, plus bridged for a file that needs a bridge. "
					"A file is scanned again when its modification time, size or scan version changes, or its "
					"entry has no scan version or sample precision result (docs/features/plugin-manager.md).",
					Json{{"type", "array"},
						{"items",
							{{"type", "object"},
								{"properties",
									{{"path", {{"type", "string"}, {"minLength", 1}}},
										{"modified", {{"type", "integer"}}},
										{"size", {{"type", "integer"}, {"minimum", 0}}},
										{"version", {{"type", "integer"}}}, {"format", {{"type", "string"}}},
										{"bridged", {{"type", "boolean"}}},
										{"plugins", {{"type", "array"}, {"items", {{"type", "object"}}}}}}},
								{"required", Json::array({"path", "modified", "format", "plugins"})},
								{"additionalProperties", false}}}},
					Json::array()},
				{"plugins.scanFailures",
					"The plugin files that failed the plugin scan (#66), by path, with the modification time and "
					"size they had: while a file is on plugins.blocklist and unchanged, the scan at startup leaves it "
					"out (docs/features/plugin-manager.md).",
					Json{{"type", "array"},
						{"items",
							{{"type", "object"},
								{"properties",
									{{"path", {{"type", "string"}, {"minLength", 1}}},
										{"modified", {{"type", "integer"}}},
										{"size", {{"type", "integer"}, {"minimum", 0}}}}},
								{"required", Json::array({"path", "modified", "size"})},
								{"additionalProperties", false}}}},
					Json::array()},
				{"plugins.collections",
					"The plug-in collections of the plugin manager window (reference manual pp. 999-1004), per kind "
					"of plug-in (effect, instrument, note-effect, other): each kind has its own active collection and "
					"its own collections, by name, each an ordered list of entries, a plug-in "
					"({\"type\": \"plugin\", \"id\": ...}), a folder of plug-ins ({\"type\": \"folder\", \"name\": "
					"..., \"plugins\": [...]}) or a separator ({\"type\": \"separator\"}). active is the collection "
					"whose plug-ins the selectors show; the Default collection is always there and also takes every "
					"plug-in found later (p. 999).",
					Json{{"type", "object"},
						{"properties",
							{{"effect", kindCollectionsSchema()}, {"instrument", kindCollectionsSchema()},
								{"note-effect", kindCollectionsSchema()}, {"other", kindCollectionsSchema()}}},
						{"required", Json::array({"effect", "instrument", "note-effect", "other"})},
						{"additionalProperties", false}},
					Json{{"effect", Json{{"active", "Default"}, {"collections", Json::object()}}},
						{"instrument", Json{{"active", "Default"}, {"collections", Json::object()}}},
						{"note-effect", Json{{"active", "Default"}, {"collections", Json::object()}}},
						{"other", Json{{"active", "Default"}, {"collections", Json::object()}}}}},
				{"plugins.defaultPresets",
					"The default preset of each plugin that has one (Default Preset, reference manual p. 569), by "
					"plugin id: the name of a GNUbase user preset saved with plugin.savePreset. plugin.insert gives "
					"each "
					"new slot of the plugin the preset's state in the same undo step; plugin.setDefaultPreset, "
					"plugin.clearDefaultPreset and plugin.defaultPresets change and list them.",
					Json{{"type", "object"}, {"additionalProperties", {{"type", "string"}, {"minLength", 1}}}},
					Json::object()},
				{"plugins.presetFavorites",
					"The plugin presets marked as favorites (plugin.setPresetFavorite), by plugin id: each preset's "
					"source (plugin or user), name, location and key identify it, and favorite is true to list it "
					"under Favorites or false to unmark one the plugin itself reports as a favorite. plugin.presets "
					"reports the mark in each preset's favorite flag.",
					Json{{"type", "object"},
						{"additionalProperties",
							{{"type", "array"},
								{"items",
									{{"type", "object"}, {"additionalProperties", false},
										{"required", Json::array({"source", "favorite"})},
										{"properties",
											{{"source", {{"type", "string"}, {"enum", {"plugin", "user"}}}},
												{"name", {{"type", "string"}}}, {"location", {{"type", "string"}}},
												{"key", {{"type", "string"}}},
												{"favorite", {{"type", "boolean"}}}}}}}}}},
					Json::object()},
				{"plugins.allowWindowResize",
					"The plugins whose editors the host process runs without per-monitor DPI awareness, so that the "
					"OS scales their window as a whole, also when the editor would take a scale, by plugin id "
					"(plugin.setAllowWindowResize, the reference manual's Allow Window to be Resized, pp. 565, 988). "
					"Restored when GNUbase starts.",
					Json{{"type", "object"}, {"additionalProperties", {{"type", "boolean"}}}}, Json::object()},
				{"plugins.editorScale",
					"The User Interface Scaling of the plugins' editors (reference manual p. 565), by plugin id: the "
					"factor on top of ui.scale that plugin.setEditorScale sets. A plugin it leaves out has 1.",
					Json{{"type", "object"},
						{"additionalProperties", {{"type", "number"}, {"minimum", 0.5}, {"maximum", 4}}}},
					Json::object()},
				{"plugins.hidden",
					"The plug-ins the plugin manager window hides from all collections (reference manual p. 1005), "
					"by id: they stay out of the selectors (plugins.setHidden).",
					Json{{"type", "array"}, {"items", {{"type", "string"}, {"minLength", 1}}}}, Json::array()},
				{"plugins.inactiveMidiEffects",
					"The built-in MIDI effects that the System Component Information window deactivated (reference "
					"manual pp. 573-574), by id: the selectors of the MIDI inserts and sends leave them out "
					"(system.setComponentActive).",
					Json{{"type", "array"}, {"items", {{"type", "string"}, {"minLength", 1}}}}, Json::array()},
				// The hub's settings (docs/features/project-files.md, reference manual pp. 122-125).
				{"hub.useDefaultLocation",
					"Use Default Location: the projects that the start screen creates go into hub.projectFolderName "
					"in hub.defaultLocation instead of a folder that creating them asks for (project.new ignores it).",
					Json{{"type", "boolean"}}, false},
				{"hub.defaultLocation",
					"Default Location: the folder that the folders of the projects the start screen creates go into.",
					Json{{"type", "string"}}, ""},
				{"hub.projectFolderName",
					"Project Folder Name: the folder in hub.defaultLocation that the projects the start screen "
					"creates go into; empty for Untitled.",
					Json{{"type", "string"}}, ""},
				{"hub.showFilePaths",
					"Display File Paths and Template Descriptions: the start screen shows the files of the recent "
					"projects and of the user locations' projects, and the templates' descriptions.",
					Json{{"type", "boolean"}}, false},
				{"hub.showProjectLocation",
					"Show Project Location on Projects' Page: the start screen shows hub.useDefaultLocation, "
					"hub.defaultLocation and hub.projectFolderName.",
					Json{{"type", "boolean"}}, false},
				{"hub.openWhenClosingProjects",
					"Open Hub When Closing Projects (reference manual p. 125): Close Project opens the start screen. "
					"Without it, it leaves the empty project that stands for no project open.",
					Json{{"type", "boolean"}}, true},
				{"hub.userLocations",
					"The user locations: folders where the user keeps projects, whose projects the start screen lists "
					"in a list of their own each (project.inLocations).",
					Json{{"type", "array"}, {"items", {{"type", "string"}}}}, Json::array()},
				{"hub.projectsPageOrder",
					"The lists of the Projects page (the start screen) in the order they show: \"templates\", "
					"\"recent\" and each user location of hub.userLocations by its path. The Hub Settings' Move Up "
					"and Move Down. Lists that aren't in it show after them, the two fixed ones first, then the user "
					"locations in hub.userLocations.",
					Json{{"type", "array"}, {"items", {{"type", "string"}}}}, Json::array({"templates", "recent"})},
				{"hub.sorting",
					"The Sorting Options of the Projects page's lists (reference manual pp. 122-123), by the keys of "
					"hub.projectsPageOrder: \"name\" sorts a list by name, \"date\" the recent projects by when they "
					"were opened and the other lists by when their files were written, the newest first each. Without "
					"an entry, the recent projects go by date and the other lists by name.",
					Json{
						{"type", "object"}, {"additionalProperties", {{"type", "string"}, {"enum", {"name", "date"}}}}},
					Json::object()},
				{"hub.templateCategory",
					"The template category the Projects page's templates are filtered for (a category of "
					"project.saveTemplate), or empty for all templates.",
					Json{{"type", "string"}, {"enum", {"", "recording", "production", "scoring", "mastering", "more"}}},
					""},
				{"project.autoSave",
					"Saves a copy of a project with unsaved changes every project.autoSaveInterval minutes into the "
					"folder Auto Saves of its project folder (see project.autoSave).",
					Json{{"type", "boolean"}}, true, true},
				{"project.autoSaveFiles", "How many auto saves a project keeps; the next one overwrites the oldest.",
					Json{{"type", "integer"}, {"minimum", 1}, {"maximum", 100}}, 5, true},
				{"project.autoSaveInterval", "Minutes between auto saves.",
					Json{{"type", "integer"}, {"minimum", 1}, {"maximum", 120}}, 15, true},
				{"project.createPreviewWhenClosing",
					"Create when Closing Projects (reference manual pp. 132-133): Close Project (project.close) "
					"creates a "
					"preview and saves it with the project file, if the project has a file and no unsaved changes. "
					"Opening another project, New Project and Quit make none.",
					Json{{"type", "boolean"}}, false},
				{"project.embedMedia",
					"Copy Audio into Project Files: the File menu's Save, Save As and Save New Version write the media "
					"files, freeze files and track pictures into the project file too, so that the one file has the "
					"whole project, as for another application; off, the file refers to them (project.save's "
					"embedMedia).",
					Json{{"type", "boolean"}}, false, true},
				{"project.openLastProjectOnStartup",
					"Open Last Project on Startup (reference manual p. 1609): opens the most recent project of "
					"project.recent when GNUbase starts without a project on the command line, if its file is still "
					"there; otherwise the start screen shows.",
					Json{{"type", "boolean"}}, false, true},
				{"project.runSetupOnCreateNewProject",
					"Run Setup on Create New Project (reference manual p. 128): opens the Project Setup dialog after "
					"the user creates a new project.",
					Json{{"type", "boolean"}}, false, true},
				// Render in place and freeze (docs/features/render-in-place.md).
				{"render.freezeTail",
					"The Freeze Channel Options dialog's Tail Size in seconds (reference manual p. 992), which Freeze "
					"Selected Tracks (with Current Settings) freezes with too: track.freeze's tail.",
					Json{{"type", "number"}, {"minimum", 0}, {"maximum", 60}}, 30},
				{"render.freezeInserts",
					"The Freeze Channel Options dialog's Include Inserts for Instrument Tracks (reference manual "
					"p. 992), which Freeze Selected Tracks (with Current Settings) freezes with too: track.freeze's "
					"includeInserts.",
					Json{{"type", "boolean"}}, true},
				{"render.deleteFreezeFiles",
					"The Unfreeze Channel Options dialog's Delete Freeze Files (reference manual p. 993), which "
					"Unfreeze Selected Tracks (with Current Settings) unfreezes with too: track.unfreeze's "
					"deleteFiles. Off, Keep Freeze Files.",
					Json{{"type", "boolean"}}, false},
				{"render.options",
					"The Render Tracks and Render Selection dialogs' options (reference manual pp. 1471-1477), which "
					"Render (with Current Settings) renders with too: track.renderInPlace's mode, processing, tail "
					"(Tail Mode Seconds) or tailBars (Bars & Beats; neither is Off), sampleFormat, sourceTracks, "
					"hideSourceTracks, sourceEvents, name, folder (File Path) and mixdown (Mix down to One Audio "
					"File, for several tracks that don't render dry).",
					Json{{"type", "object"}, {"additionalProperties", false},
						{"properties",
							{{"mode", {{"type", "string"}, {"enum", {"oneEvent", "separateEvents", "blockEvents"}}}},
								{"processing",
									{{"type", "string"},
										{"enum",
											{"dry", "channelSettings", "completeSignalPath",
												"completeSignalPathMasterFx"}}}},
								{"tail", {{"type", "number"}, {"minimum", 0}, {"maximum", 60}}},
								{"sampleFormat",
									{{"type", "string"}, {"enum", {"int16", "int24", "int32", "float32", "float64"}}}},
								{"sourceTracks", {{"type", "string"}, {"enum", {"keep", "mute", "disable", "remove"}}}},
								{"hideSourceTracks", {{"type", "boolean"}}},
								{"sourceEvents", {{"type", "string"}, {"enum", {"keep", "mute"}}}},
								{"name", {{"type", "string"}, {"minLength", 1}}},
								{"tailBars", {{"type", "number"}, {"minimum", 0}, {"maximum", 16}}},
								{"folder", {{"type", "string"}, {"minLength", 1}}},
								{"mixdown", {{"type", "boolean"}}}}}},
					Json::object()},
				{"sync.setup",
					"The project synchronization setup (reference manual pp. 1507-1511): the values changed with "
					"sync.set, as "
					"sync.get returns them without the status.",
					Json{{"type", "object"}}, Json::object()},
				{"transport.audioRecordMode",
					"The audio record mode, which transport.set audioRecordMode changes, so that it is there again "
					"after a "
					"restart, as the transport's other modes here.",
					Json{{"type", "string"}, {"enum", {"keepHistory", "cycleHistoryReplace", "replace"}}},
					"keepHistory"},
				{"transport.midiRecordMode", "The MIDI record mode (transport.set midiRecordMode).",
					Json{{"type", "string"}, {"enum", {"newParts", "merge", "replace"}}}, "newParts"},
				{"transport.midiCycleRecordMode", "The MIDI cycle record mode (transport.set midiCycleRecordMode).",
					Json{{"type", "string"}, {"enum", {"mix", "overwrite", "keepLast", "stacked", "mixStacked"}}},
					"mix"},
				{"transport.returnToStart",
					"Whether the cursor returns to where playback started on stop (transport.set returnToStart).",
					Json{{"type", "boolean"}}, false},
				{"transport.videoFollowsEditing",
					"Whether Video Follows Editing is on (transport.set videoFollowsEditing, reference manual p. "
					"1534): the "
					"project cursor and the video follow each edit.",
					Json{{"type", "boolean"}}, false},
				{"video.settings",
					"The video output and player settings (video.get and video.set, reference manual pp. 1531-1533), "
					"the "
					"same in every project: the active video output device, the video offset in milliseconds, the "
					"color spaces "
					"of the output device and of the project's video files, whether the video player window shows the "
					"timecode "
					"and where, and the window's size and aspect ratio mode.",
					videoSettingsSchema(), toJson(VideoSettings{})},
				{"transport.startMode", "Where playback starts (transport.set startMode).",
					Json{{"type", "string"}, {"enum", {"cursor", "cycleStart", "selection", "selectionOrCycleStart"}}},
					"cursor"},
				{"transport.cycleFollowsMarkers",
					"Locating to a marker sets the left and right locators to it (marker.locate, marker.locateNext, "
					"marker.locatePrevious): a cycle marker's range, or from a position marker to the next marker.",
					Json{{"type", "boolean"}}, false},
				{"transport.tapTempoMode",
					"Where a tapped tempo goes (Tap Tempo Mode, reference manual p. 1458; see tempo.tap): auto, "
					"selection, playbackStart, cursor, project or display.",
					Json{{"type", "string"},
						{"enum", {"auto", "selection", "playbackStart", "cursor", "project", "display"}}},
					"auto"},
				{"transport.playbackToggleLocalPreview",
					"Playback Toggle Triggers Local Preview (reference manual p. 1616): while on, Space with an audio "
					"clip selected in the pool, or an audio file in the media rack, starts or stops its local preview "
					"instead of toggling transport playback.",
					Json{{"type", "boolean"}}, true, true},
				{"transport.userFramesPerSecond",
					"The frame rate of the user frames time format, fps (User) (reference manual pp. 69-70, 1616): "
					"frames per second from 1 to 1000, 30 by default. The event display, the editors and their info "
					"lines, the markers window, the transport's time displays and snap.position read it.",
					Json{{"type", "integer"}, {"minimum", 1}, {"maximum", 1000}}, 30, true},
				{"ui.eventColors",
					"The colors of the MIDI editors' Event Colors schemes, which their setup dialogs set (reference "
					"manual pp. 1133-1136): velocity, 8 colors for the velocities 0-15 up to 112-127; pitch, 12 for "
					"the "
					"pitch classes from C; channel, 16 for the MIDI channels from 1; gridMatch, 17 for the quantize "
					"grid's positions in a bar (16, around at the end) and, last, notes off the grid (p. 1133); voice, "
					"4 for the note voices, soprano (the highest) to bass; scaleChords, 4 for a note in the current "
					"chord and scale, in the chord only, in the scale only and in neither. "
					"Colors are #rrggbb.",
					eventColorsSchema(),
					Json{{"velocity",
							 {"#22c3e6", "#38a5f5", "#5b8cff", "#7f6bff", "#a45cff", "#c84cf5", "#e63fd6", "#ff3fa4"}},
						{"pitch",
							{"#e03838", "#e08c38", "#e0e038", "#8ce038", "#38e038", "#38e08c", "#38e0e0", "#388ce0",
								"#3838e0", "#8c38e0", "#e038e0", "#e0388c"}},
						{"channel",
							{"#e64545", "#e68145", "#e6bd45", "#d1e645", "#95e645", "#59e645", "#45e66d", "#45e6a9",
								"#45e6e6", "#45a9e6", "#456de6", "#5945e6", "#9545e6", "#d145e6", "#e645bd",
								"#e64581"}},
						{"gridMatch", gridMatchColors}, {"voice", voiceColors}, {"scaleChords", scaleChordsColors}}},
				{"ui.folderData",
					"When folder tracks show the events and parts of the tracks inside them as data blocks in the "
					"event display: always, never, or hideWhenExpanded (only while the folder is folded).",
					Json{{"type", "string"}, {"enum", {"always", "never", "hideWhenExpanded"}}}, "always", true},
				// The event display's preferences (reference manual pp. 1603-1604, 1607; #1313).
				{"ui.showEventNames", "Whether the event display shows the names of events and parts on them.",
					Json{{"type", "boolean"}}, true, true},
				{"ui.hideTruncatedEventNames",
					"Whether the event display leaves out the names that don't fit their event, instead of cutting "
					"them short.",
					Json{{"type", "boolean"}}, false, true},
				{"ui.highlightSelectedEventBorders",
					"Whether the event display outlines selected events and parts in red.", Json{{"type", "boolean"}},
					false, true},
				{"ui.eventOpacity", "How opaque the bodies of events and parts are in the event display, in percent.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 100}}, 100, true},
				{"ui.smallestTrackHeightForData",
					"The lowest track lane, in dp, that shows what its events and parts hold: waveforms and MIDI "
					"part contents.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 400}}, 20, true},
				{"ui.smallestTrackHeightForName",
					"The lowest track lane, in dp, that shows the names of its events and parts.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 400}}, 28, true},
				{"ui.appendClipName",
					"Whether audio events with a name of their own show their clip's name after it, in brackets.",
					Json{{"type", "boolean"}}, false, true},
				{"ui.waveformBrightness",
					"The brightness of audio events' waveforms in the event display, in percent: 50 as the theme "
					"draws them, less dims them, more lightens them.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 100}}, 50, true},
				{"ui.partDataMode",
					"How MIDI parts in the event display show their notes: as lines (lines), as notation on a staff "
					"(scores), or not at all (off).",
					Json{{"type", "string"}, {"enum", {"off", "lines", "scores"}}}, "lines", true},
				{"ui.showControllers",
					"Whether MIDI parts in the event display show their controllers and other events that aren't "
					"notes, as bars from their bottom edge.",
					Json{{"type", "boolean"}}, true, true},
				{"ui.noteBrightness",
					"The brightness of the notes MIDI parts show in the event display, in percent: 50 as the theme "
					"draws them, less dims them, more lightens them.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 100}}, 50, true},
				{"ui.controllerBrightness",
					"The brightness of the controllers and other events that aren't notes which MIDI parts show in "
					"the event display, in percent: 50 as the theme draws them, less dims them, more lightens them.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 100}}, 50, true},
				// Colorize Tracks and Channels (reference manual pp. 1621-1622, docs/features/colors.md).
				{"ui.colorizeTracks",
					"Whether the track list's rows of tracks that aren't folders are tinted in their tracks' colors.",
					Json{{"type", "boolean"}}, false, true},
				{"ui.colorizeFolderTracks",
					"Whether the track list's rows of folder tracks are tinted in their folders' colors.",
					Json{{"type", "boolean"}}, false, true},
				{"ui.colorizeMixerChannels", "Whether the mixer's channel strips are tinted in their tracks' colors.",
					Json{{"type", "boolean"}}, false, true},
				{"ui.colorStrength",
					"How strong the tint of colorized track rows and channel strips is, in percent: 0 shows none, 100 "
					"the color itself.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 100}}, 50, true},
				{"ui.showSelectedChannelColor",
					"Whether a selected, colorized channel strip shows its color, stronger by "
					"ui.selectionBrightness; otherwise it shows the theme's selected look.",
					Json{{"type", "boolean"}}, false, true},
				{"ui.selectionBrightness",
					"How much stronger a selected channel strip's color is with ui.showSelectedChannelColor, in "
					"percent of the way from the color strength to the color itself.",
					Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 100}}, 50, true},
				{"ui.keyCommandPresets",
					"The key commands presets (reference manual p. 1559), by name: each the key commands and macros "
					"as ui.keyCommands and ui.macros take them (keyCommands.savePreset). Loading one is settings.set "
					"with those two values.",
					Json{{"type", "object"}, {"additionalProperties", keyCommandsPresetSchema()}}, Json::object()},
				{"ui.keyCommands",
					"The key commands the user changed (docs/features/key-commands.md): each a command, the "
					"parameters it runs with (none for an empty object), and all its keys, which replace its default "
					"keys; without keys it has none. "
					"Keys are written as in the default key map, Mod for Ctrl (Cmd on macOS), e.g. Mod+Shift+K. A "
					"macro is the command macro.<name>.",
					keyCommandsSchema(), Json::array()},
				{"ui.macros",
					"The key command macros (reference manual p. 1558): each a name and the commands it runs one "
					"after the other, with their parameters (none for an empty object). A macro runs as the key "
					"command macro.<name>.",
					macrosSchema(), Json::array()},
				{"ui.layout",
					"The layout of the windows with zones: under windows, by window (project, editorWindow), its zones "
					"(channel, left, right, lower) with whether each is visible, its size in dp, the order of its "
					"tabs, the "
					"tabs hidden and the active one, and its strips (menuBar, toolbar, infoLine, overviewLine, "
					"statusLine, transportBar) with whether each is shown, and where a movable one is: docked at the "
					"window's top or bottom, or floating in a window of its own with that window's bounds and monitor, "
					"and its sets of sections (such as a mixer channel's) with the order of their sections, those "
					"hidden and as default those the window doesn't know yet, which keep their default visibility, "
					"and the sizes in dp of other elements "
					"that splitters size (trackList: the track list's width), and for the app's windows (project, "
					"mixer1 to mixer4, markers, onScreenKeyboard, tempoTrack, arranger, transportPanel, "
					"timeDisplay, scriptConsole) whether "
					"it is open, its bounds and the name of its monitor, and maximized if it is (its bounds the normal "
					"ones); under panels, by panel, whether it is in a "
					"window of its own and that window's bounds and monitor. What it leaves out has its default: a "
					"window is closed. A window whose monitor isn't connected goes onto the primary one, fully "
					"visible.",
					layoutSchema(), Json::object()},
				{"ui.markerLines",
					"Which markers the event display shows as lines across every track: the active marker track's "
					"(active), every marker track's (all), or none (off).",
					Json{{"type", "string"}, {"enum", Json::array({"active", "all", "off"})}}, "active", true},
				{"ui.markerColumns",
					"The markers window's columns: order, the columns after the locate column in order (number, "
					"type, position, end, length, description); hidden, those left out (all but the position); "
					"widths, each one's width in dp; sort, the column the list is sorted by, and descending. What "
					"it leaves out has its default.",
					markerColumnsSchema(), Json::object()},
				{"ui.markerIds", "Whether marker events on the marker tracks show their marker ids.",
					Json{{"type", "boolean"}}, true},
				{"ui.markersAutoScroll",
					"Whether the markers window scrolls to keep the marker at the project cursor (its locate arrow) "
					"in view.",
					Json{{"type", "boolean"}}, true},
				{"ui.markersSyncSelection",
					"Whether the markers window and the project window select the same markers. It pauses while "
					"recording.",
					Json{{"type", "boolean"}}, true},
				{"ui.mediaColumns",
					"The columns of the media browser's results (reference manual p. 778), by media type (audio, midi "
					"and so on), or all for every type: for each, the attributes that show as columns and whether "
					"each does. The name has a column always, and what a set leaves out has its default: the length "
					"and the tempo.",
					Json{{"type", "object"},
						{"additionalProperties",
							Json{{"type", "object"}, {"additionalProperties", Json{{"type", "boolean"}}}}}},
					Json::object()},
				{"ui.mediaSettings",
					"How the media browser shows and scans its files (reference manual p. 807): showExtensions, "
					"whether the results show the files' name extensions; allowEditing, whether the user can change "
					"the attributes of a file there; hideUnscannedFolders, whether the File Browser leaves out the "
					"folders that aren't scanned; scanUnknownTypes, whether a scan tries the files whose extension "
					"names no media type. What it leaves out has its default, which shows them, doesn't let the "
					"results list edit, shows every folder and scans by extension only.",
					Json{{"type", "object"},
						{"properties",
							Json{{"allowEditing", Json{{"type", "boolean"}}},
								{"showExtensions", Json{{"type", "boolean"}}},
								{"hideUnscannedFolders", Json{{"type", "boolean"}}},
								{"scanUnknownTypes", Json{{"type", "boolean"}}}}},
						{"additionalProperties", false}},
					Json::object()},
				{"ui.mediaPreview",
					"The media rack's previewer (reference manual pp. 783-785): loop, whether it repeats the file; "
					"autoPlay, whether it plays a file once it is selected; waitForPlay, whether the transport's "
					"play starts the preview and its stop ends it; linkTempo, whether the file plays stretched from "
					"its own tempo to the project's; speed, its tape-style speed from 0.25 to 4; transpose, its pitch "
					"shift in semitones from -24 to 24; and level, its linear gain.",
					Json{{"type", "object"},
						{"properties",
							{{"loop", {{"type", "boolean"}}}, {"autoPlay", {{"type", "boolean"}}},
								{"waitForPlay", {{"type", "boolean"}}}, {"linkTempo", {{"type", "boolean"}}},
								{"speed", {{"type", "number"}, {"minimum", 0.25}, {"maximum", 4}}},
								{"transpose", {{"type", "number"}, {"minimum", -24}, {"maximum", 24}}},
								{"level", {{"type", "number"}, {"minimum", 0}, {"maximum", 1}}}}}},
					Json::object()},
				{"ui.noWorkspaceLayout",
					"The window layout without a workspace (workspace.activate, docs/features/workspaces.md): a copy "
					"of ui.layout as it was when a workspace last became active while none was, which No Workspace "
					"brings back. Empty for none.",
					layoutSchema(), Json::object()},
				{"ui.poolColumns",
					"The pool's columns that its View/Attributes menu shows or hides (reference manual pp. 417, 741): "
					"used, status, key (Root Key), info and path, each whether it shows. What it leaves out has its "
					"default: the Key column hidden, the others shown.",
					Json{{"type", "object"},
						{"properties",
							{{"used", {{"type", "boolean"}}}, {"status", {{"type", "boolean"}}},
								{"key", {{"type", "boolean"}}}, {"info", {{"type", "boolean"}}},
								{"path", {{"type", "boolean"}}}}}},
					Json::object()},
				{"ui.removeTracksWarning",
					"Whether Remove Selected Tracks asks before it removes tracks that aren't empty: that hold events, "
					"parts, markers or automation, or are folders with such tracks inside (reference manual p. 213).",
					Json{{"type", "boolean"}}, true, true},
				{"ui.selectOnSolo",
					"Select Channel/Track on Solo (reference manual p. 1600): whether a click on a channel's or "
					"track's "
					"Solo button selects that channel in the mixer or that track in the track list. Off by default.",
					Json{{"type", "boolean"}}, false, true},
				{"ui.syncSelection",
					"Sync Selection in Project Window and Mixer (reference manual p. 1600): whether selecting tracks "
					"in the project window selects their channels in the lower zone's mixer and the mixer windows, "
					"and selecting channels there selects their tracks. On by default.",
					Json{{"type", "boolean"}}, true, true},
				{"ui.trackSelectionFollowsEvents",
					"Track Selection Follows Event Selection (reference manual p. 1596): whether selecting events or "
					"parts in the project window selects their tracks. Off by default.",
					Json{{"type", "boolean"}}, false, true},
				{"ui.mixdownRecentPaths",
					"Recently browsed mixdown folders, most recent first; excludes the default Mixdown folder.",
					Json{{"type", "array"}, {"items", {{"type", "string"}, {"minLength", 1}}}}, Json::array()},
				{"ui.scale", "The UI scale, applied on top of each monitor's own scale.",
					Json{{"type", "number"}, {"minimum", 0.5}, {"maximum", 4}}, 1.0, true},
				{"ui.selectColorsByName",
					"Whether the panes that pick a color of the project's color set (Colorize Selected Tracks, Choose "
					"Track Color, Choose Event Color) list the colors by name; otherwise they show them as swatches. "
					"The project colors setup's Options tab sets it (Select Colors by Name, reference manual p. 118).",
					Json{{"type", "boolean"}}, false},
				{"ui.autoScroll",
					"The project window's auto-scroll (reference manual pp. 316-317): on, whether it follows the "
					"project "
					"cursor while playing; mode, page (Page Scroll, the default) or stationary (Stationary Cursor); "
					"suspendWhenEditing, Suspend Auto-Scroll when Editing. What it leaves out is off.",
					autoScrollSchema(), Json::object()},
				{"ui.editorAutoScroll",
					"The key, drum, audio part and tempo track editors' auto-scroll (pp. 316, 1192, 1224, 1448), as "
					"ui.autoScroll.",
					autoScrollSchema(), Json::object()},
				{"ui.automationPanel",
					"The automation panel's own state (reference manual pp. 882-883, "
					"docs/features/automation-panel.md): "
					"view, horizontal (default) or the more compact vertical, page, operations (default) or "
					"settings, and usedOnly (default false), whether the Show options (p. 893) open only automation "
					"tracks with automation. What it leaves out has its default.",
					Json{{"type", "object"},
						{"properties",
							{{"view", {{"type", "string"}, {"enum", {"horizontal", "vertical"}}}},
								{"page", {{"type", "string"}, {"enum", {"operations", "settings"}}}},
								{"usedOnly", {{"type", "boolean"}}}}}},
					Json{{"view", "horizontal"}, {"page", "operations"}}},
				{"ui.chordPads",
					"The chord pads zone's display settings (reference manual pp. 1390-1391): primary and secondary, "
					"the chord symbols' types (noteName, roman, nashville; the secondary also none), layout keyboard "
					"with startNote (Start Note, the first pad's key: 0 to 127; the pads' remote range stays as it is) "
					"or grid with columns (1 to 16), listColors (the List assistant's colors on the pads), "
					"voicingIndicators and patternProgress (Show Pattern Play Progress). What it leaves out has its "
					"default: note names over roman numerals, the keyboard layout from C1 (36), six columns, no "
					"colors and voicing indicators.",
					Json{{"type", "object"},
						{"properties",
							{{"primary", {{"type", "string"}, {"enum", {"noteName", "roman", "nashville"}}}},
								{"secondary",
									{{"type", "string"}, {"enum", {"none", "noteName", "roman", "nashville"}}}},
								{"layout", {{"type", "string"}, {"enum", {"keyboard", "grid"}}}},
								{"startNote", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
								{"columns", {{"type", "integer"}, {"minimum", 1}, {"maximum", 16}}},
								{"listColors", {{"type", "boolean"}}}, {"voicingIndicators", {{"type", "boolean"}}},
								{"patternProgress", {{"type", "boolean"}}}}}},
					Json::object()},
				{"ui.showVersionName",
					"Whether the track list shows the active version's name after the name of a track with more than "
					"one version: Show Version Name in Track List in the Track Versions pop-up menu (reference manual "
					"p. 231).",
					Json{{"type", "boolean"}}, true},
				{"ui.language",
					"The language of the UI: a file name in resources/strings without .json, such as en or de. A "
					"change takes effect the next time GNUbase starts.",
					Json{{"type", "string"}}, "en", true},
				{"ui.theme", "The theme's folder name in resources/themes.", Json{{"type", "string"}}, "gnubase", true},
				{"ui.timeDisplay",
					"The time display window's options: beatCountOnly shows only the beat in its bar, size is the "
					"window's and its digits' size from 0 (smallest) to 4.",
					Json{{"type", "object"},
						{"properties",
							{{"beatCountOnly", {{"type", "boolean"}}},
								{"size", {{"type", "integer"}, {"minimum", 0}, {"maximum", 4}}}}}},
					Json{{"beatCountOnly", false}, {"size", 1}}},
				{"ui.timeFormats",
					"The time formats of the transport controls' displays: secondary in the transport bar and panel, "
					"timeDisplay in the time display window; each barsBeats, seconds, timecode, samples or userFrames. "
					"The primary format is the project's timeFormat (project.set).",
					Json{{"type", "object"},
						{"additionalProperties",
							{{"type", "string"},
								{"enum", {"barsBeats", "seconds", "timecode", "samples", "userFrames"}}}}},
					Json{{"secondary", "timecode"}, {"timeDisplay", "barsBeats"}}},
				{"ui.toolModifiers",
					"The modifier keys of the project window's tools, by action (docs/features/tools.md), each ctrl "
					"(Cmd on macOS), alt and shift joined with +, or empty for none: dragDrop.constraintDirection "
					"(default ctrl), dragDrop.copy (alt), dragDrop.sharedCopy (alt+shift), erase.deleteLaterEvents "
					"(alt), glue.glueAllFollowing (alt), range.audioSegmentEditing (ctrl+shift), "
					"range.selectFullVertical (alt+shift), select.setCursorPosition (alt+shift), select.slipContent "
					"(ctrl+alt), select.splitEvent "
					"(alt), sizeObjects.disableSnapping (ctrl) and split.splitRepeated (alt). What it leaves out has "
					"its default.",
					toolModifiersSchema(), Json::object(), true},
				{"ui.toolSwitchNotification",
					"Whether choosing a project window tool with a key command shows the tool's name for a moment in "
					"the event display (docs/features/tools.md).",
					Json{{"type", "boolean"}}, true, true},
				{"ui.toolboxOnRightClick",
					"Whether a right click in the event display opens the toolbox, the toolbar's tools at the mouse, "
					"and a right click with a modifier key the context menu; when off, the other way round "
					"(docs/features/tools.md).",
					Json{{"type", "boolean"}}, false, true},
				{"ui.trackControls",
					"The controls the track list shows, by track type (audio, instrument, midi, group, effect, "
					"folder, marker, ruler, tempo, signature, transpose, chord, arranger, video), in order: mute, "
					"solo, record, monitor "
					"(audio, instrument "
					"and MIDI tracks), read, write and trim (automation), volume (the channel's fader in dB, or a MIDI "
					"channel's midiVolume), pan (the channel's panner, or a MIDI channel's midiPan), timeBase, lock "
					"(Lock, which protects the track's events from editing: track.set lock), "
					"midiChannel (MIDI tracks: their "
					"channel.set "
					"midiChannel, Any or "
					"1 to 16), output (MIDI tracks: Output Routing to an instrument, output port or installed device), "
					"program (Programs: on MIDI tracks their channel.set program and bank, by their device's "
					"patches with one; on instrument tracks their instrument's programs, instrument.loadProgram), "
					"editInstrument and instrument (instrument tracks: Edit Instrument, which opens the instrument's "
					"panel, and Instrument, which chooses the channel's instrument), "
					"editInPlace (MIDI and instrument tracks: Edit In-Place, which opens and closes "
					"the track's in-place editor), latencyCompensation (MIDI and instrument tracks: ASIO Latency "
					"Compensation, which moves recorded notes and controllers by the current latency), "
					"showLanes (audio, instrument and MIDI tracks: Show Lanes, which shows the track's lanes below "
					"it), "
					"channelConfiguration (audio, group and effect tracks: Channel "
					"Configuration, which switches the channel between mono and stereo, "
					"channel.switchMonoStereo), on the tempo track tempoTrack (Activate Tempo "
					"Track), tempoLock (Lock), currentTempo (Current Tempo), tempoType (Type of New Tempo Points), "
					"tempoLowerLimit and tempoUpperLimit (Visible Tempo Lower and Upper Limit, p. 162), "
					"for marker tracks "
					"addPositionMarker (Add Position Marker), addCycleMarker (Add Cycle Marker), activateMarkerTrack "
					"(Activate Track) and the menus markerLocate (Locate), markerCycle (Cycle) and markerZoom (Zoom), "
					"for ruler tracks "
					"timeFormat, timeOffsetOn, timeOffset and setTimeOffset (Set Time Offset "
					"to Project Cursor Position), and for the transpose track transposeMute (Mute Transpose Events), "
					"keepInOctave (Keep Transpose in Octave Range) and transposeLock (Lock), for the chord track "
					"chordRecord (Record Enable), chordMute (Mute Chord Track), chordAudition (Select Track for "
					"Auditioning), resolveDisplayConflicts (Resolve Display Conflicts) and showScales (Show Scales), "
					"for video tracks showThumbnails (Show Thumbnails) and "
					"showFrameNumbers (Show "
					"Frame Numbers, reference manual p. 166), and for the arranger track arrangerChain (Select Active "
					"Arranger Chain), arrangerItem (Current Item), arrangerRepeat (Current Repeat, such as 2/4), "
					"arrangerMode (Activate Arranger Mode) and arrangerEditor (Open Arranger Editor), for the "
					"signature "
					"track signatureLock (Lock) and "
					"signatureOptions (Signature Track Options), and for "
					"folders groupEditing (Group Editing). Mute and solo always show on tracks with a channel, Mute on "
					"folders and video tracks; a type left out shows none.",
					Json{{"type", "object"},
						{"additionalProperties",
							{{"type", "array"},
								{"items",
									{{"type", "string"},
										{"enum",
											{"mute", "solo", "record", "monitor", "read", "write", "trim", "volume",
												"pan", "timeBase", "lock", "midiChannel", "output", "tempoTrack",
												"tempoLock", "currentTempo", "tempoType", "tempoLowerLimit",
												"tempoUpperLimit", "timeFormat", "timeOffsetOn", "timeOffset",
												"setTimeOffset", "transposeMute", "keepInOctave", "transposeLock",
												"chordRecord", "chordMute", "chordAudition", "resolveDisplayConflicts",
												"showScales", "addPositionMarker", "addCycleMarker",
												"activateMarkerTrack", "markerLocate", "markerCycle", "markerZoom",
												"groupEditing", "signatureLock", "signatureOptions", "arrangerChain",
												"arrangerItem", "arrangerRepeat", "arrangerMode", "arrangerEditor",
												"editInPlace", "latencyCompensation", "program", "channelConfiguration",
												"editInstrument", "instrument", "showThumbnails", "showFrameNumbers",
												"showLanes"}}}}}}},
					Json{{"audio",
							 {"mute", "solo", "record", "monitor", "read", "write", "channelConfiguration",
								 "showLanes"}},
						{"instrument",
							{"mute", "solo", "record", "monitor", "read", "write", "editInstrument",
								"latencyCompensation", "showLanes"}},
						{"midi",
							{"mute", "solo", "record", "monitor", "read", "write", "latencyCompensation", "showLanes"}},
						{"group", {"mute", "solo", "read", "write", "channelConfiguration"}},
						{"effect", {"mute", "solo", "read", "write", "channelConfiguration"}},
						{"folder", {"mute", "solo", "read", "groupEditing"}},
						{"marker",
							{"addPositionMarker", "addCycleMarker", "activateMarkerTrack", "markerLocate",
								"markerCycle", "markerZoom"}},
						{"ruler", {"timeFormat", "timeOffsetOn", "timeOffset", "setTimeOffset"}},
						{"tempo", {"tempoTrack", "tempoLock", "currentTempo", "tempoType"}},
						{"signature", {"signatureLock", "signatureOptions"}},
						{"transpose", {"transposeMute", "keepInOctave", "timeBase", "transposeLock"}},
						{"chord",
							{"chordRecord", "chordMute", "resolveDisplayConflicts", "showScales", "timeBase",
								"chordAudition"}},
						{"arranger",
							{"arrangerMode", "timeBase", "arrangerChain", "arrangerItem", "arrangerRepeat",
								"arrangerEditor"}},
						{"video", {"mute", "lock", "showThumbnails", "showFrameNumbers"}}}},
				{"ui.trackWidths",
					"The widths in the track list's rows, in dp: name, the track name's for every track type (20 to "
					"400), and controls, by track type, the width of its controls area (0 to 800), whose controls go "
					"onto more lines when they don't fit. A width left out uses the type's default: 120, except marker "
					"and ruler tracks' 140, the tempo track's 168 and the chord, arranger and video tracks' 160. "
					"output is the width of the MIDI tracks' Output Group and Channel (60 to 400, default 142): the "
					"output control's, and with the channel control beside it the two together (reference manual p. "
					"191). A width outside those limits, such as one a later GNUbase widened them for, is held at the "
					"limit when the file is read.",
					Json{{"type", "object"},
						{"properties",
							{{"name", {{"type", "number"}, {"minimum", 20}, {"maximum", 400}}},
								{"output", {{"type", "number"}, {"minimum", 60}, {"maximum", 400}}},
								{"controls",
									{{"type", "object"},
										{"additionalProperties",
											{{"type", "number"}, {"minimum", 0}, {"maximum", 800}}}}}}}},
					Json{{"name", 120}, {"output", 142},
						{"controls",
							{{"audio", 120}, {"instrument", 120}, {"rackInstrument", 120}, {"midi", 120},
								{"group", 120}, {"effect", 120}, {"vca", 120}, {"folder", 120}, {"marker", 140},
								{"ruler", 140}, {"tempo", 168}, {"signature", 120}, {"transpose", 120}, {"chord", 160},
								{"arranger", 160}, {"video", 160}}}}},
				{"ui.trackControlGroups",
					"The track list's controls that stay side by side, by track type: each a list of two or more "
					"controls that are next to each other in ui.trackControls (the track controls settings dialog's "
					"Group and Ungroup, reference manual p. 190). The dialog keeps each group's controls adjacent. "
					"The track list keeps a group's controls side by side when its controls area wraps them onto "
					"more lines.",
					Json{{"type", "object"},
						{"additionalProperties",
							{{"type", "array"},
								{"items", {{"type", "array"}, {"minItems", 2}, {"items", {{"type", "string"}}}}}}}},
					Json::object()},
				{"ui.trackControlPresets",
					"The track controls settings dialog's presets (reference manual p. 191), by name: each the "
					"controls (ui.trackControls), groups (ui.trackControlGroups) and widths (ui.trackWidths) it "
					"sets. Switch Presets in the track list recalls one of them.",
					Json{{"type", "object"}, {"additionalProperties", {{"type", "object"}}}}, Json::object()},
				{"editing.recordSelectedMidi",
					"Enable Record on Selected MIDI Track (reference manual p. 1600): whether a MIDI or instrument "
					"track is record-enabled while it is selected, so that it plays its MIDI input at once "
					"(recording.followSelection). On by default.",
					Json{{"type", "boolean"}}, true, true},
				{"editing.recordSelectedAudio",
					"Enable Record on Selected Audio Track (reference manual p. 1600): whether an audio track is "
					"record-enabled while it is selected (recording.followSelection). Off by default.",
					Json{{"type", "boolean"}}, false, true},
				{"ui.upDownSelectsTracksOnly",
					"Whether Up and Down (track.selectPrevious, track.selectNext) only select tracks; when off, while "
					"an event or part is selected they also select the first one on the newly selected track "
					"(reference manual p. 218).",
					Json{{"type", "boolean"}}, false, true},
				{"ui.controllerLanePresets",
					"The controller lane presets of the MIDI editors (#128, reference manual p. 1166): each a name and "
					"the lanes it shows, as editor.set takes them.",
					Json{{"type", "array"},
						{"items",
							{{"type", "object"},
								{"properties",
									{{"name", {{"type", "string"}}},
										{"lanes",
											{{"type", "array"},
												{"items",
													{{"type", "object"}, {"additionalProperties", false},
														{"required", Json::array({"type"})},
														{"properties",
															{{"type",
																 {{"type", "string"},
																	 {"enum",
																		 std::vector<std::string>(
																			 midi::g_laneTypes.begin(),
																			 midi::g_laneTypes.end())}}},
																{"number",
																	{{"type", "integer"}, {"minimum", 0},
																		{"maximum", g_maxParameterNumber}}}}}}}}}}},
								{"required", Json::array({"name", "lanes"})}}}},
					Json::array()},
				{"ui.effectFavorites",
					"The effect plugins the insert slots' effect selector lists under Favorites (#113, reference "
					"manual "
					"pp. 544, 563): each a plugin id, \"builtin:<id>\" for a built-in effect or one of another format, "
					"that a star in the selector marked. The selector lists them above all the others.",
					Json{{"type", "array"}, {"items", {{"type", "string"}}}}, Json::array()},
				{"ui.hiddenControllers",
					"The MIDI controllers, 0 to 127, that the MIDI Controller Setup dialog hides (#737, reference "
					"manual pp. 1165, 1302): the controller lane menus and the Note Expression section's Input don't "
					"list them.",
					Json{{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}}},
					Json::array()},
				{"ui.parameterControllers",
					"The registered (RPN) and assignable (NRPN) controllers, 0 to 16383 (bank * 128 + index), that the "
					"MIDI Controller Setup dialog shows (#177, reference manual p. 1165): the controller lane menus "
					"list them. None by default.",
					Json{{"type", "object"}, {"additionalProperties", false},
						{"properties", {{"registered", parameterNumbers}, {"assignable", parameterNumbers}}}},
					Json{{"registered", Json::array()}, {"assignable", Json::array()}}},
				{"ui.samplerPanel",
					"The sampler panel's toolbar (#1122, reference manual pp. 712, 735): lockParameters, Lock "
					"Parameter Settings, whether a sample loaded into the sampler keeps its settings, and "
					"normalizeLevel, the Normalization Level in dBFS that Normalize Sample brings the peak to, and "
					"snapToZero, Snap to Zero Crossing (p. 713), whether a drag of a marker of the sample's start, end "
					"or loop ends where the sample crosses zero. Other properties, from later versions, are kept.",
					Json{{"type", "object"},
						{"properties",
							{{"lockParameters", {{"type", "boolean"}}},
								{"normalizeLevel", {{"type", "number"}, {"minimum", -96}, {"maximum", 0}}},
								{"snapToZero", {{"type", "boolean"}}}}}},
					Json{{"lockParameters", false}, {"normalizeLevel", 0}, {"snapToZero", false}}},
				{"ui.setupPresets",
					"The setup panes' presets (reference manual p. 1575, docs/features/docking.md), by set of "
					"sections (transport, inspector, channel): each a name, the order of the set's sections and those "
					"hidden.",
					Json{{"type", "object"},
						{"additionalProperties",
							{{"type", "array"},
								{"items",
									{{"type", "object"}, {"additionalProperties", false},
										{"required", Json::array({"name", "order", "hidden"})},
										{"properties",
											{{"name", {{"type", "string"}, {"minLength", 1}}},
												{"order", {{"type", "array"}, {"items", {{"type", "string"}}}}},
												{"hidden", {{"type", "array"}, {"items", {{"type", "string"}}}}}}}}}}}},
					Json::object()},
				{"ui.onScreenKeyboard",
					"The on-screen keyboard's octave, 0 to 6 (the lowest key is C0 to C6), the velocity of its notes, "
					"1 "
					"to 127, and its display mode, the piano or the computer keyboard "
					"(docs/features/onscreen-keyboard.md). Other properties, from later versions, are kept.",
					Json{{"type", "object"},
						{"properties",
							{{"octave", {{"type", "integer"}, {"minimum", 0}, {"maximum", 6}}},
								{"velocity", {{"type", "integer"}, {"minimum", 1}, {"maximum", 127}}},
								{"display", {{"type", "string"}, {"enum", Json::array({"piano", "computer"})}}}}}},
					Json{{"octave", 3}, {"velocity", 100}, {"display", "piano"}}},
				{"ui.devicePanels",
					"The panel that the Device Panel sections of the inspector and the mixer show for a MIDI device "
					"(reference manual p. 1116, docs/features/midi-devices.md), by the device's name.",
					Json{{"type", "object"}, {"additionalProperties", {{"type", "string"}}}}, Json::object()},
				{"ui.talkHold",
					"How long the Talk button of the Control Room window must be held down for momentary talkback, in "
					"seconds; a shorter click latches the talkback on or off (reference manual p. 528, "
					"docs/features/control-room.md).",
					Json{{"type", "number"}, {"minimum", 0}}, 1.0},
				{"ui.workspaces",
					"The global workspaces, for every project (workspace.* commands, docs/features/workspaces.md): "
					"each a name and its layout, a copy of ui.layout.",
					Json{{"type", "array"},
						{"items",
							{{"type", "object"},
								{"properties",
									{{"name", {{"type", "string"}, {"minLength", 1}}}, {"layout", layoutSchema()}}},
								{"required", Json::array({"name", "layout"})}}}},
					Json::array()},
				{"ui.zoomPresets",
					"The horizontal zoom presets of the event display and the audio part editor, for every project: "
					"each "
					"a name and the seconds the view shows (zoom.savePreset, zoom.renamePreset, zoom.removePreset, "
					"zoom.applyPresets).",
					Json{{"type", "array"},
						{"items",
							{{"type", "object"},
								{"properties",
									{{"name", {{"type", "string"}}},
										{"seconds", {{"type", "number"}, {"minimum", 0}}}}},
								{"required", Json::array({"name", "seconds"})}}}},
					Json::array()},
				{"ui.zoomToolHorizontalOnly",
					"Zoom Tool Standard Mode: Horizontal Zooming Only: whether the zoom tool's rectangle zooms the "
					"event display or the audio part editor across only; when off, it zooms the track heights or the "
					"lanes' heights too (docs/features/tools.md).",
					Json{{"type", "boolean"}}, true, true},
			};
			// A measurement preset holds only the meter display's thresholds, each as its setting takes it.
			Json thresholds = Json::object();
			for (const Definition& definition : result.definitions)
				if (std::find(g_meterThresholds.begin(), g_meterThresholds.end(), definition.key) !=
					g_meterThresholds.end())
					thresholds[definition.key] = definition.schema;
			// A track controls preset holds the three settings' values, each as its setting takes it.
			Json presetMembers = Json::object();
			for (const Definition& definition : result.definitions)
			{
				if (definition.key == "ui.trackControls")
					presetMembers["controls"] = definition.schema;
				else if (definition.key == "ui.trackControlGroups")
					presetMembers["groups"] = definition.schema;
				else if (definition.key == "ui.trackWidths")
					presetMembers["widths"] = definition.schema;
			}
			for (Definition& definition : result.definitions)
				if (definition.key == "ui.trackControlPresets")
					definition.schema["additionalProperties"] = {{"type", "object"}, {"properties", presetMembers}};
				else if (definition.key == "meter.presets")
					definition.schema["additionalProperties"] = {
						{"type", "object"}, {"properties", thresholds}, {"additionalProperties", false}};
				else if (definition.key == "ui.trackWidths")
					definition.normalize = [](const Json& value)
					{
						Json accepted = value;
						if (!accepted.is_object())
							return accepted;
						if (const auto name = accepted.find("name"); name != accepted.end() && name->is_number())
						{
							const double width = name->get<double>();
							if (width < 20.0)
								*name = 20.0;
							else if (width > 400.0)
								*name = 400.0;
						}
						if (const auto output = accepted.find("output");
							output != accepted.end() && output->is_number())
							*output = std::clamp(output->get<double>(), 60.0, 400.0);
						if (const auto controls = accepted.find("controls");
							controls != accepted.end() && controls->is_object())
							for (auto width = controls->begin(); width != controls->end(); ++width)
								if (width.value().is_number())
								{
									const double dp = width.value().get<double>();
									if (dp < 0.0)
										width.value() = 0.0;
									else if (dp > 800.0)
										width.value() = 800.0;
								}
						return accepted;
					};
			// From version 1 on, ui.eventColors has the gridMatch palette; an older file's value gets the default
			// one, keeping the colors the user chose for the other schemes (#553). From version 2 on, it also has
			// the voice and scaleChords palettes, added the same way. Version 4 drops hub.templateOrder, which the
			// Hub Settings' Move Up and Move Down replaced with the order of the Projects page's lists
			// (hub.projectsPageOrder, #200).
			result.migrations = {
				{1,
					[gridMatchColors](Json& values)
					{
						if (const auto colors = values.find("ui.eventColors");
							colors != values.end() && colors->is_object() && !colors->contains("gridMatch"))
							(*colors)["gridMatch"] = gridMatchColors;
					}},
				{2,
					[voiceColors, scaleChordsColors](Json& values)
					{
						if (const auto colors = values.find("ui.eventColors");
							colors != values.end() && colors->is_object())
						{
							if (!colors->contains("voice"))
								(*colors)["voice"] = voiceColors;
							if (!colors->contains("scaleChords"))
								(*colors)["scaleChords"] = scaleChordsColors;
						}
					}},
				{3, [](Json& values) { values.erase("hub.templateOrder"); }}};
			return result;
		}();
		return format;
	}

	Json changeEntry(Json map, const std::string& key, const Json& changes, const Json& defaults)
	{
		Json& entry = map[key];
		if (entry.is_null())
			entry = Json::object();
		for (const auto& [name, value] : changes.items())
		{
			if (value == defaults.at(name))
				entry.erase(name);
			else
				entry[name] = value;
		}
		if (entry.empty())
			map.erase(key);
		return map;
	}

	void registerCommands(Engine& engine, Store& store, Changed changed)
	{
		Json keys = Json::array();
		std::string list;
		for (const Definition& definition : store.format().definitions)
		{
			keys.push_back(definition.key);
			list += (list.empty() ? "" : "; ") + summary(definition);
		}
		const Json key = {{"type", "string"}, {"enum", keys}, {"description", "The setting."}};
		// The engine emits these events (Engine::settingsChanged).
		const std::string portEvents =
			"A change of audio.portSettings also sends audio.ports as the event audio.portsChanged, one of "
			"midi.portSettings or midi.windowsMidiServices midi.ports as midi.changed, once the MIDI ports are "
			"listed.";
		const Json keyAndValue = {{"type", "object"},
			{"properties", {{"key", {{"type", "string"}}}, {"value", {{"description", "The setting's value."}}}}},
			{"required", Json::array({"key", "value"})}};

		engine.registerCommand({"settings.get", 1, "The value of a user setting; settings.list describes them all.",
								   {{"type", "object"}, {"properties", {{"key", key}}},
									   {"required", Json::array({"key"})}, {"additionalProperties", false}},
								   keyAndValue, true},
			[&store](CommandContext& context)
			{
				const std::string name = context.parameters().at("key").get<std::string>();
				return Json{{"key", name}, {"value", store.value(name)}};
			});

		engine.registerCommand(
			{"settings.set", 1,
				"Changes a user setting, key to value, or several at once, values by key: all of them or, if one "
				"doesn't fit, none. Saves the settings file, unless settings.list reports it read-only. User "
				"settings belong to the user, not to a project. Emits settings.changed with the changed values, "
				"unless they had them already. " +
					portEvents + " The settings: " + list + ".",
				{{"type", "object"},
					{"properties",
						{{"key", key}, {"value", {{"description", "The new value; it must fit the setting's schema."}}},
							{"values",
								{{"type", "object"},
									{"description", "Instead of key and value: the new values, by setting."}}}}},
					{"additionalProperties", false}},
				{{"type", "object"},
					{"properties",
						{{"key", {{"type", "string"}}}, {"value", {{"description", "The setting's value."}}},
							{"values", {{"type", "object"}, {"description", "With values: the settings' values."}}}}}},
				false},
			[&store, changed](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				if (const auto values = parameters.find("values"); values != parameters.end())
				{
					require(!parameters.contains("key") && !parameters.contains("value"),
						"give either key and value or values");
					emitChanged(context, store, store.set(*values), changed);
					Json result = Json::object();
					for (const auto& entry : values->items())
						result[entry.key()] = store.value(entry.key());
					return Json{{"values", std::move(result)}};
				}
				require(
					parameters.contains("key") && parameters.contains("value"), "give either key and value or values");
				const std::string name = parameters.at("key").get<std::string>();
				const Json& value = parameters.at("value");
				if (store.set(name, value))
				{
					context.emit("settings.changed", {{"values", {{name, value}}}});
					changed(context, {name});
				}
				return Json{{"key", name}, {"value", store.value(name)}};
			});

		registerPresetCommands(engine, store, changed);
		registerKeyCommandCommands(engine, store, changed);
		registerMeterPresetCommands(engine, store, changed);
		registerZoomPresetCommands(engine, store);

		engine.registerCommand(
			{"settings.reset", 1,
				"Puts a user setting back to its default, or every one without key, and saves the settings file. "
				"Returns the settings that were reset with their values; emits settings.changed with those that "
				"changed. " +
					portEvents,
				{{"type", "object"}, {"properties", {{"key", key}}}, {"additionalProperties", false}},
				{{"type", "object"}, {"properties", {{"values", {{"type", "object"}}}}},
					{"required", Json::array({"values"})}},
				false},
			[&store, changed = std::move(changed)](CommandContext& context)
			{
				Json reset = Json::object();
				Json values = Json::object();
				if (const auto name = context.parameters().find("key"); name != context.parameters().end())
				{
					const std::string setting = name->get<std::string>();
					if (store.reset(setting))
						reset[setting] = store.value(setting);
					values[setting] = store.value(setting);
				}
				else
				{
					for (const std::string& setting : store.reset())
						reset[setting] = store.value(setting);
					values = store.values();
				}
				if (!reset.empty())
				{
					std::vector<std::string> keys;
					keys.reserve(reset.size());
					for (const auto& entry : reset.items())
						keys.push_back(entry.key());
					context.emit("settings.changed", {{"values", std::move(reset)}});
					changed(context, keys);
				}
				return Json{{"values", std::move(values)}};
			});

		engine.registerCommand(
			{"settings.list", 1,
				"Every user setting with its key, description, JSON schema, default, value, and whether it is a "
				"preference: one of the settings the preferences dialog shows and preference presets can set. Also "
				"the settings file, null when settings are kept in memory only; its version; and what happened when "
				"it was loaded: the status (inMemory, missing, loaded, migrated, reset or newer), the version the "
				"file had, the problems found, where the original file was kept, and whether the file is read-only "
				"for this session, so that changes apply but aren't saved (a newer GNUbase's file, or one that "
				"couldn't be backed up or locked).",
				CommandInfo{}.parameters,
				{{"type", "object"},
					{"properties",
						{{"file", {{"type", Json::array({"string", "null"})}}}, {"version", {{"type", "integer"}}},
							{"load", {{"type", "object"}}}, {"settings", {{"type", "array"}}}}},
					{"required", Json::array({"file", "version", "load", "settings"})}},
				true},
			[&store](CommandContext&)
			{
				Json settings = Json::array();
				for (const Definition& definition : store.format().definitions)
					settings.push_back({{"key", definition.key}, {"description", definition.description},
						{"schema", definition.schema}, {"default", definition.defaultValue},
						{"value", store.value(definition.key)}, {"preference", definition.preference}});
				const LoadReport& report = store.loadReport();
				return Json{{"file", pathOrNull(store.file())}, {"version", store.format().version},
					{"load",
						{{"status", toString(report.status)}, {"fileVersion", report.fileVersion},
							{"problems", report.problems}, {"backup", pathOrNull(report.backup)},
							{"readOnly", report.readOnly}}},
					{"settings", std::move(settings)}};
			});
	}
}
