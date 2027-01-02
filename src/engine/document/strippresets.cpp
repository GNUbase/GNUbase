// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/strippresets.h"

#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/media/backup.h"
#include "platform/files.h"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		// The presets of a part of a channel's sections: its strip or its equalizer.
		struct PresetKind
		{
			const char* folder;
			const char* extension; // as the media library knows them
			const char* section;   // the key of channel.set that a preset has
			const char* name;
			const char* command; // in the names of its commands
		};
		constexpr PresetKind g_strip = {
			"Strip Presets", ".strippreset", "strip", "strip preset", "StripPreset"};                  // p. 488
		constexpr PresetKind g_eq = {"EQ Presets", ".eqpreset", "eq", "equalizer preset", "EqPreset"}; // p. 481
		constexpr int g_version = 1;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		std::filesystem::path presetFile(const Engine& engine, const PresetKind& kind, const std::string& name)
		{
			const std::string problem = fileNameProblem(name);
			require(problem.empty(), problem);
			require(!engine.settingsDirectory().empty(),
				std::string("there is no settings folder to keep ") + kind.name + "s in");
			return engine.settingsDirectory() / kind.folder / std::filesystem::u8path(name + kind.extension);
		}

		std::filesystem::path existingPreset(const Engine& engine, const PresetKind& kind, const std::string& name)
		{
			std::filesystem::path file = presetFile(engine, kind, name);
			std::error_code error;
			require(std::filesystem::is_regular_file(file, error) && !error,
				std::string("there is no ") + kind.name + " " + name);
			return file;
		}

		// What a preset of sections has. Where the strip is among the inserts belongs to the channel.
		Json presetSection(const ChannelSections& sections, const PresetKind& kind)
		{
			Json section = toJson(sections, true).at(kind.section);
			section.erase("preInserts");
			return section;
		}

		// The section of a preset in a file, with the defaults of what it leaves out, for channel.set and bus.set.
		Json readPreset(const std::filesystem::path& file, const PresetKind& kind)
		{
			const std::string title = std::string(kind.name) + " " + file.stem().u8string();
			const std::optional<std::string> text = files::readFile(file);
			require(text.has_value(), "cannot read " + title);
			const Json json = Json::parse(text.value_or(std::string()), nullptr, false);
			require(json.is_object() && json.contains(kind.section), "the " + title + " isn't readable");
			require(json.value("version", Json()) == g_version, "the " + title + " has another version");
			try
			{
				return presetSection(
					sectionsFromJson({{kind.section, json.at(kind.section)}}, ChannelSections{}), kind);
			}
			catch (const std::exception& problem)
			{
				throw CommandError("the " + title + ": " + problem.what());
			}
		}

		Json presets(const Engine& engine, const PresetKind& kind)
		{
			std::vector<std::filesystem::path> files;
			std::error_code error;
			if (!engine.settingsDirectory().empty())
				for (const std::filesystem::directory_entry& entry :
					std::filesystem::directory_iterator(engine.settingsDirectory() / kind.folder, error))
					if (entry.path().extension() == kind.extension && entry.is_regular_file(error))
						files.push_back(entry.path());
			std::sort(files.begin(), files.end());
			Json list = Json::array();
			for (const std::filesystem::path& file : files)
				list.push_back({{"name", file.stem().u8string()}, {"file", file.u8string()}});
			return {{"presets", std::move(list)}};
		}

		// The sections of a channel with audio or a bus; which of the two it is, is in bus.
		const ChannelSections& sectionsOf(const Project& project, ObjectId id, bool& bus)
		{
			const auto found = std::find_if(
				project.busses.begin(), project.busses.end(), [id](const Bus& each) { return each.id == id; });
			bus = found != project.busses.end();
			if (bus)
				return found->sections;
			const auto channel = project.channels.find(id);
			require(channel != project.channels.end(), "no channel or bus " + std::to_string(id));
			require(channel->second.format != ChannelFormat::None,
				"channel " + std::to_string(id) + " has no audio and so no channel strip");
			return channel->second.sections;
		}

		Json object(Json properties, const std::vector<std::string>& required)
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		// kind's commands; of says whose settings a preset has, kept what stays when one is loaded.
		void registerPresets(ProjectModel& model, Engine& engine, const PresetKind& kind, const std::string& pages,
			const std::string& of, const std::string& kept)
		{
			const Json text = {{"type", "string"}};
			const Json preset = object({{"name", text}, {"file", text}}, {"name", "file"});
			const Json named = object({{"name", text}}, {"name"});
			const Json channel = {{"type", "integer"}};
			const std::string name = kind.name;
			const std::string command = kind.command;
			const std::string save = "channel.save" + command;
			engine.registerCommand(
				{std::string("channel.") + kind.section + "Presets", 1,
					"The " + name + "s of the user (" + save + "), sorted by name: each has its name and file.",
					object(Json::object(), {}),
					object({{"presets", {{"type", "array"}, {"items", preset}}}}, {"presets"}), true},
				[&engine, &kind](CommandContext&) { return presets(engine, kind); });
			engine.registerCommand(
				{save, 1,
					"Saves " + of +
						" of a channel with audio or a bus (channel) as a preset named name (reference "
						"manual " +
						pages + "), replacing one of that name: every setting of channel.set's " + kind.section +
						". The file is " + kind.folder + "/<name>" + kind.extension +
						" in the settings folder. Changes no project or history; returns its name and file.",
					object({{"channel", channel}, {"name", text}}, {"channel", "name"}), preset, false},
				[&model, &engine, &kind](CommandContext& context)
				{
					const std::string name = context.parameters().at("name").get<std::string>();
					const std::filesystem::path file = presetFile(engine, kind, name);
					bool bus = false;
					const ChannelSections& sections =
						sectionsOf(model.project(), context.parameters().at("channel").get<ObjectId>(), bus);
					const Json document = {{"version", g_version}, {kind.section, presetSection(sections, kind)}};
					try
					{
						files::writeAtomically(file, document.dump(1, '\t'));
					}
					catch (const std::exception& problem)
					{
						throw CommandError(
							std::string("cannot save ") + kind.name + " " + name + ": " + problem.what());
					}
					return Json{{"name", name}, {"file", file.u8string()}};
				});
			engine.registerCommand({"channel.remove" + command, 1,
									   "Removes one of the user's " + name + "s (" + save +
										   "). Changes no project or history; returns its name and file.",
									   named, preset, false},
				[&engine, &kind](CommandContext& context)
				{
					const std::string name = context.parameters().at("name").get<std::string>();
					const std::filesystem::path file = existingPreset(engine, kind, name);
					std::error_code error;
					require(std::filesystem::remove(file, error) && !error,
						std::string("cannot remove ") + kind.name + " " + name);
					return Json{{"name", name}, {"file", file.u8string()}};
				});
			model.addEdit(engine,
				{"channel.load" + command, 1,
					"Gives a channel with audio or a bus (channel) " + of + " in a preset: the user's named name (" +
						save + "), or the one in the file path, as a media browser finds them (reference manual " +
						pages + ", 803). One undo step named Load " + name + ", as channel.set or bus.set with its " +
						kind.section + " does, with their events and linked channels. " + kept +
						" stay. Refuses a missing or unreadable preset. Returns the channel or bus.",
					object({{"channel", channel}, {"name", text}, {"path", text}}, {"channel"}),
					object({{"channel", {{"type", "object"}}}, {"bus", {{"type", "object"}}}}, {}), false},
				"Load " + name,
				[&model, &engine, &kind](Project& project, CommandContext& context)
				{
					const Json& parameters = context.parameters();
					const auto id = parameters.at("channel").get<ObjectId>();
					bool bus = false;
					sectionsOf(project, id, bus);
					require(parameters.contains("name") != parameters.contains("path"), "give either name or path");
					const std::filesystem::path file = parameters.contains("name")
						? existingPreset(engine, kind, parameters.at("name").get<std::string>())
						: std::filesystem::u8path(parameters.at("path").get<std::string>());
					return model.runEdit(bus ? "bus.set" : "channel.set", project,
						{{bus ? "bus" : "channel", id}, {kind.section, readPreset(file, kind)}}, context);
				});
		}
	}

	void registerStripPresetCommands(ProjectModel& model, Engine& engine)
	{
		registerPresets(model, engine, g_strip, "pp. 488-489", "the channel strip, the modules that are off included,",
			"The pre section, the equalizer's settings, the strip's place among the inserts and the automation");
		registerPresets(
			model, engine, g_eq, "p. 481", "the equalizer", "The pre section, the strip and the automation");
	}
}
