// SPDX-License-Identifier: GPL-3.0-or-later
// The System Component Information window's engine side (#117, reference manual pp. 572-574): what GNUbase has besides
// its audio plugins: the MIDI effects, the audio codecs and the project import and export formats. All of them are
// built in, so there is nothing to scan. A MIDI effect that is deactivated stays out of the selectors.
#include "engine/plugins/systemcomponents.h"

#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/processors/midieffects.h"
#include "platform/files.h"

#include <pugixml.hpp>

#include <algorithm>
#include <array>
#include <exception>
#include <filesystem>
#include <sstream>
#include <string>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr const char* g_inactiveKey = "plugins.inactiveMidiEffects";

		struct Format
		{
			const char* id;
			const char* type;
			const char* name;
			const char* category;
		};

		constexpr std::array g_formats = {
			Format{"codec:wav", "codec", "WAV and RF64", "readWrite"},
			Format{"codec:w64", "codec", "Wave64", "read"},
			Format{"codec:aiff", "codec", "AIFF", "readWrite"},
			Format{"codec:flac", "codec", "FLAC", "readWrite"},
			Format{"codec:mp3", "codec", "MP3", "readWrite"},
			Format{"codec:ogg", "codec", "Ogg Vorbis", "readWrite"},
			Format{"codec:aac", "codec", "AAC", "read"},
			Format{"project:dawproject", "project", "DAWproject", "importExport"},
			Format{"project:midi", "project", "Standard MIDI File", "importExport"},
		};

		// The names of the tracks that have the MIDI effect in an insert or send, once per slot.
		Json tracksWith(const Project& project, const std::string& effect)
		{
			Json names = Json::array();
			for (const ObjectId id : project.trackOrder())
			{
				const Track& track = project.trackById.at(id);
				const auto channel = project.channels.find(track.channel);
				if (channel == project.channels.end())
					continue;
				for (const midi::EffectRack* rack : {&channel->second.midiInserts, &channel->second.midiSends})
					for (const midi::EffectSlot& slot : rack->slots)
						if (slot.effect == effect)
							names.push_back(track.name);
			}
			return names;
		}

		Json components(CommandContext& context, const Project& project)
		{
			const Json inactive = context.call("settings.get", {{"key", g_inactiveKey}}).at("value");
			Json list = Json::array();
			for (const processors::BuiltinInfo& info : processors::midiEffects())
			{
				Json tracks = tracksWith(project, info.id);
				list.push_back({{"id", "midi:" + info.id}, {"type", "midi"}, {"name", info.name},
					{"category", "midiEffect"}, {"vendor", "GNUbase"}, {"version", version()},
					{"active", std::find(inactive.begin(), inactive.end(), info.id) == inactive.end()},
					{"instances", tracks.size()}, {"tracks", std::move(tracks)}});
			}
			for (const Format& format : g_formats)
				list.push_back({{"id", format.id}, {"type", format.type}, {"name", format.name},
					{"category", format.category}, {"vendor", "GNUbase"}, {"version", version()}, {"active", true},
					{"instances", 0}, {"tracks", Json::array()}});
			return list;
		}

		Json componentsSchema()
		{
			return Json::parse(R"({"type": "object", "required": ["components"], "additionalProperties": false,
				"properties": {"components": {"type": "array", "items": {"type": "object",
					"required": ["id", "type", "name", "category", "vendor", "version", "active", "instances", "tracks"],
					"additionalProperties": false, "properties": {
					"id": {"type": "string"}, "type": {"type": "string", "enum": ["midi", "codec", "project"]},
					"name": {"type": "string"}, "vendor": {"type": "string"},
					"category": {"type": "string", "enum": ["midiEffect", "readWrite", "read", "importExport"]},
					"version": {"type": "string"}, "active": {"type": "boolean"},
					"instances": {"type": "integer", "minimum": 0},
					"tracks": {"type": "array", "items": {"type": "string"}}}}}}})");
		}
	}

	void registerSystemComponentCommands(Engine& engine, const ProjectModel& model)
	{
		engine.registerCommand(
			{"system.components", 1,
				"The System Component Information (reference manual pp. 572-574): the MIDI effects (type midi), audio "
				"codecs "
				"(codec) and project import and export formats (project) that GNUbase has, each with its id, name, "
				"category (a MIDI effect, or what GNUbase does with the format: readWrite, read or importExport), "
				"vendor "
				"and version, whether it is active, how many instances of it the project has in MIDI "
				"inserts and sends, and the tracks they are on. All of them are built in.",
				CommandInfo{}.parameters, componentsSchema(), true},
			[&model](CommandContext& context) { return Json{{"components", components(context, model.project())}}; });

		engine.registerCommand(
			{"system.setComponentActive", 1,
				"Activates or deactivates a MIDI effect by its system.components id (reference manual pp. 573-574): "
				"the "
				"selectors of the MIDI inserts and sends offer only active ones (midiEffect.list's active). Slots that "
				"have the effect keep playing it. It changes the user setting plugins.inactiveMidiEffects. The other "
				"components are always active.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["id", "active"],
					"properties": {"id": {"type": "string"}, "active": {"type": "boolean"}}})"),
				componentsSchema(), false},
			[&engine, &model](CommandContext& context)
			{
				const std::string& id = context.parameters().at("id").get<std::string>();
				const bool active = context.parameters().at("active").get<bool>();
				const std::string prefix = "midi:";
				const std::string effect = id.rfind(prefix, 0) == 0 ? id.substr(prefix.size()) : std::string();
				if (processors::findMidiEffect(effect) == nullptr)
					throw CommandError("no MIDI effect " + id);
				engine.modifySetting(context, g_inactiveKey,
					[&effect, active](const Json& current)
					{
						Json list = current.is_array() ? current : Json::array();
						list.erase(std::remove(list.begin(), list.end(), effect), list.end());
						if (!active)
							list.push_back(effect);
						return list;
					});
				return Json{{"components", components(context, model.project())}};
			});

		engine.registerCommand(
			{"system.exportComponents", 1,
				"Exports the system component information (reference manual p. 574) into an XML file at path, for "
				"archiving or troubleshooting: every component of system.components with its id, type, name, category, "
				"vendor, version, whether it is active and its instances.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["path"],
					"properties": {"path": {"type": "string", "minLength": 1}}})"),
				Json::object(), true, false, true},
			[&model](CommandContext& context)
			{
				pugi::xml_document document;
				pugi::xml_node root = document.append_child("SystemComponents");
				root.append_attribute("gnubase") = version();
				const Json list = components(context, model.project());
				for (const Json& component : list)
				{
					pugi::xml_node node = root.append_child("Component");
					for (const char* key : {"id", "type", "name", "category", "vendor", "version"})
						node.append_attribute(key) = component.at(key).get<std::string>().c_str();
					node.append_attribute("active") = component.at("active").get<bool>();
					node.append_attribute("instances") = component.at("instances").get<unsigned int>();
				}
				std::ostringstream text;
				document.save(text, "\t");
				try
				{
					files::writeAtomically(
						std::filesystem::u8path(context.parameters().at("path").get<std::string>()), text.str());
				}
				catch (const std::exception& error)
				{
					throw CommandError(error.what());
				}
				return Json::object();
			});
	}
}
