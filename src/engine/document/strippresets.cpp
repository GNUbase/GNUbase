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
		constexpr const char* g_folder = "Strip Presets";
		constexpr const char* g_extension = ".strippreset"; // as the media library knows them (p. 488)
		constexpr int g_version = 1;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		std::filesystem::path presetFile(const Engine& engine, const std::string& name)
		{
			const std::string problem = fileNameProblem(name);
			require(problem.empty(), problem);
			require(!engine.settingsDirectory().empty(), "there is no settings folder to keep strip presets in");
			return engine.settingsDirectory() / g_folder / std::filesystem::u8path(name + g_extension);
		}

		std::filesystem::path existingPreset(const Engine& engine, const std::string& name)
		{
			std::filesystem::path file = presetFile(engine, name);
			std::error_code error;
			require(std::filesystem::is_regular_file(file, error) && !error, "there is no strip preset " + name);
			return file;
		}

		// The strip object of a preset, with the defaults of what it leaves out, for channel.set and bus.set.
		Json readPreset(const Engine& engine, const std::string& name)
		{
			const std::optional<std::string> text = files::readFile(existingPreset(engine, name));
			require(text.has_value(), "cannot read strip preset " + name);
			const Json json = Json::parse(text.value_or(std::string()), nullptr, false);
			require(json.is_object() && json.contains("strip"), "the strip preset " + name + " isn't readable");
			require(json.value("version", Json()) == g_version, "the strip preset " + name + " has another version");
			try
			{
				return toJson(sectionsFromJson({{"strip", json.at("strip")}}, ChannelSections{}), true).at("strip");
			}
			catch (const std::exception& problem)
			{
				throw CommandError("the strip preset " + name + ": " + problem.what());
			}
		}

		Json presets(const Engine& engine)
		{
			std::vector<std::filesystem::path> files;
			std::error_code error;
			if (!engine.settingsDirectory().empty())
				for (const std::filesystem::directory_entry& entry :
					std::filesystem::directory_iterator(engine.settingsDirectory() / g_folder, error))
					if (entry.path().extension() == g_extension && entry.is_regular_file(error))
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
	}

	void registerStripPresetCommands(ProjectModel& model, Engine& engine)
	{
		const Json text = {{"type", "string"}};
		const Json preset = object({{"name", text}, {"file", text}}, {"name", "file"});
		const Json named = object({{"name", text}}, {"name"});
		const Json channelAndName = object({{"channel", {{"type", "integer"}}}, {"name", text}}, {"channel", "name"});
		engine.registerCommand({"channel.stripPresets", 1,
								   "The channel strip presets of the user (channel.saveStripPreset), sorted by name: "
								   "each has its name and "
								   "file.",
								   object(Json::object(), {}),
								   object({{"presets", {{"type", "array"}, {"items", preset}}}}, {"presets"}), true},
			[&engine](CommandContext&) { return presets(engine); });
		engine.registerCommand(
			{"channel.saveStripPreset", 1,
				"Saves the channel strip of a channel with audio or a bus (channel) as a strip preset named name (Save "
				"Strip Preset, reference manual pp. 488-489), replacing one of that name: every setting of "
				"channel.set's "
				"strip, the modules that are off included, without the pre section and the equalizer. The file is "
				"Strip "
				"Presets/<name>.strippreset in the settings folder. Changes no project or history; returns its name "
				"and file.",
				channelAndName, preset, false},
			[&model, &engine](CommandContext& context)
			{
				const std::string name = context.parameters().at("name").get<std::string>();
				const std::filesystem::path file = presetFile(engine, name);
				bool bus = false;
				const ChannelSections& sections =
					sectionsOf(model.project(), context.parameters().at("channel").get<ObjectId>(), bus);
				const Json document = {{"version", g_version}, {"strip", toJson(sections, true).at("strip")}};
				try
				{
					files::writeAtomically(file, document.dump(1, '\t'));
				}
				catch (const std::exception& problem)
				{
					throw CommandError("cannot save strip preset " + name + ": " + problem.what());
				}
				return Json{{"name", name}, {"file", file.u8string()}};
			});
		engine.registerCommand(
			{"channel.removeStripPreset", 1,
				"Removes a strip preset of the user (channel.saveStripPreset). Changes no project or history; returns "
				"its name and file.",
				named, preset, false},
			[&engine](CommandContext& context)
			{
				const std::string name = context.parameters().at("name").get<std::string>();
				const std::filesystem::path file = existingPreset(engine, name);
				std::error_code error;
				require(std::filesystem::remove(file, error) && !error, "cannot remove strip preset " + name);
				return Json{{"name", name}, {"file", file.u8string()}};
			});
		model.addEdit(engine,
			{"channel.loadStripPreset", 1,
				"Gives a channel with audio or a bus (channel) the channel strip of a strip preset "
				"(channel.saveStripPreset) in one undo step named Load strip preset (Load Strip Preset, reference "
				"manual "
				"pp. 488-489), as channel.set or bus.set with its strip does, with their events and linked channels. "
				"The "
				"pre section, the equalizer and the automation stay. Refuses a missing or unreadable preset. Returns "
				"the "
				"channel or bus.",
				channelAndName, object({{"channel", {{"type", "object"}}}, {"bus", {{"type", "object"}}}}, {}), false},
			"Load strip preset",
			[&model, &engine](Project& project, CommandContext& context)
			{
				const auto id = context.parameters().at("channel").get<ObjectId>();
				bool bus = false;
				sectionsOf(project, id, bus);
				Json strip = readPreset(engine, context.parameters().at("name").get<std::string>());
				return model.runEdit(bus ? "bus.set" : "channel.set", project,
					{{bus ? "bus" : "channel", id}, {"strip", std::move(strip)}}, context);
			});
	}
}
