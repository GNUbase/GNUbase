// SPDX-License-Identifier: GPL-3.0-or-later
// Saved export definitions (#115, reference manual pp. 1490-1494), whose execution is in audio/exportqueue.cpp, and the
// settings of the last export (#2927).
#include "engine/document/exportqueue.h"

#include "engine/audio/mixdown.h"
#include "engine/document/projectmodel.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"

#include <algorithm>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr size_t g_maxEntries = 20;

		void require(bool condition, const std::string& problem)
		{
			if (!condition)
				throw CommandError(problem);
		}

		Json settingsSchema()
		{
			Json schema = mixdownParameters();
			schema["required"] = {"folder", "name", "channels"}; // and start and end without other ranges
			auto& properties = schema["properties"];
			properties["folder"]["minLength"] = 1;
			properties["channels"]["minItems"] = 1;
			properties["channels"]["items"]["minimum"] = 1;
			for (const char* key : {"start", "end"})
				properties[key]["maximum"] = time::g_maxPosition;
			return schema;
		}

		Json rateSchema()
		{
			return {{"type", "number"}, {"minimum", g_lowestSampleRate}, {"maximum", g_highestSampleRate}};
		}

		Json object(Json properties, Json required)
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", std::move(required)},
				{"additionalProperties", false}};
		}

		void checkChannels(const Json& settings, const RenderSnapshot& snapshot)
		{
			const std::string processing = settings.value("processing", std::string());
			const auto point = processing == "dry" ? std::string("source") : settings.at("point").get<std::string>();
			const bool complete = processing.rfind("completeSignalPath", 0) == 0; // the format is the output bus's
			for (const Json& value : settings.at("channels"))
			{
				const auto id = value.get<ObjectId>();
				const auto bus = std::find_if(snapshot.busses.begin(), snapshot.busses.end(),
					[id](const RenderBus& item) { return item.id == id; });
				ChannelFormat format = ChannelFormat::None;
				if (bus != snapshot.busses.end())
				{
					require(bus->direction == BusDirection::Output, "only output busses have audio to export");
					require(point == "output", "a bus only exports from output, not a channel render point");
					format = bus->format;
				}
				else
				{
					const auto channel = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
						[id](const RenderChannel& item) { return item.id == id; });
					require(channel != snapshot.channels.end(), "there is no audio channel " + std::to_string(id));
					format = channel->format;
					const auto panned = pannerOutput(channel->panner);
					if ((point == "output" || point == "panner") && panned != ChannelFormat::None)
						format = panned;
				}
				require(channelCount(format) > 0, "channel has no audio");
				require(settings.at("format") != "mp3" || settings.at("channelMode") != "interleaved" ||
						channelCount(format) <= 2 || complete,
					"MP3 files have at most two channels; choose another channelMode");
				if (settings.at("channelMode") == "leftRight" && !complete)
				{
					const auto& layout = speakers(format);
					require(layout.size() >= 2 && layout[0] == Speaker::L && layout[1] == Speaker::R,
						"channel has no left and right speakers");
				}
			}
		}

		Json checkedSettings(Json settings, double projectRate, const RenderSnapshot* snapshot)
		{
			require(validate(settings, settingsSchema()).empty(), "invalid export queue settings");
			if (settings.contains("cycleMarkers") || settings.contains("arrangerChains"))
			{
				settings.erase("start");
				settings.erase("end");
			}
			else
			{
				require(settings.contains("start") && settings.contains("end"),
					"an export queue entry needs start and end, cycleMarkers or arrangerChains");
				require(
					settings.at("end").get<int64_t>() > settings.at("start").get<int64_t>(), "export range is empty");
			}
			const auto channels = settings.at("channels").get<std::vector<ObjectId>>();
			require(std::set<ObjectId>(channels.begin(), channels.end()).size() == channels.size(),
				"export channels names a channel twice");
			settings.emplace("format", "wav");
			settings.emplace("sampleFormat", "int24");
			settings.emplace("sampleRate", projectRate);
			settings.emplace("channelMode", "interleaved");
			settings.emplace("conflicts", "unique");
			settings.emplace("dither", false);
			settings.emplace("point", "output");
			settings.emplace("tail", 0);
			if (settings.at("format") == "wav")
			{
				settings.emplace("waveExtensible", true);
				settings.emplace("rf64", true);
			}
			else if (settings.at("format") == "flac")
			{
				settings.emplace("flacCompression", 5);
			}
			else if (settings.at("format") == "mp3")
			{
				settings.emplace("mp3BitRate", 128);
				settings.emplace("mp3HighQuality", false);
			}
			else if (settings.at("format") == "ogg")
			{
				settings.emplace("oggQuality", 3);
			}
			checkMixdownFormat(settings, projectRate);
			if (snapshot != nullptr)
				checkChannels(settings, *snapshot);
			settings["folder"] =
				std::filesystem::absolute(std::filesystem::u8path(settings.at("folder").get<std::string>()))
					.lexically_normal()
					.u8string();
			return settings;
		}

		// The next export starts with the locators again, so its range isn't one of the settings.
		void eraseRange(Json& settings)
		{
			for (const char* key : {"start", "end", "cycleMarkers", "arrangerChains"})
				settings.erase(key);
		}

		// Checked as a queue entry, which has a range.
		std::string lastExportText(Json settings, double projectRate)
		{
			eraseRange(settings);
			settings["start"] = 0;
			settings["end"] = 1;
			settings = checkedSettings(std::move(settings), projectRate, nullptr);
			eraseRange(settings);
			return settings.dump();
		}

		// The last export's settings without what the project no longer has, or null.
		Json lastExportJson(const Project& project)
		{
			if (project.lastExport.empty())
				return nullptr;
			Json settings = Json::parse(project.lastExport);
			const auto keep = [&settings](const char* key, const auto& exists)
			{
				Json kept = Json::array();
				for (const Json& id : settings.at(key))
					if (exists(id.get<ObjectId>()))
						kept.push_back(id);
				settings[key] = std::move(kept);
			};
			keep("channels",
				[&project](ObjectId id)
				{
					return project.channels.count(id) != 0 ||
						std::any_of(project.busses.begin(), project.busses.end(),
							[id](const Bus& bus) { return bus.id == id; });
				});
			if (settings.contains("markerChunk"))
			{
				keep("markerChunk", [&project](ObjectId id) { return project.trackById.count(id) != 0; });
				if (settings.at("markerChunk").empty())
					settings.erase("markerChunk");
			}
			if (settings.contains("poolFolder") &&
				project.poolFolders.count(settings.at("poolFolder").get<ObjectId>()) == 0)
				settings.erase("poolFolder");
			return settings;
		}
	}

	std::string lastExportFromJson(const Json& json, double projectRate)
	{
		if (!json.is_object())
			return {};
		try
		{
			return lastExportText(json, projectRate);
		}
		catch (const std::exception&)
		{
			return {}; // as a malformed queue entry
		}
	}

	Json exportQueueJson(const std::vector<std::string>& entries)
	{
		Json json = Json::array();
		for (const auto& entry : entries)
			json.push_back(Json::parse(entry));
		return json;
	}

	std::vector<std::string> exportQueueFromJson(const Json& json)
	{
		std::vector<std::string> entries;
		if (!json.is_array())
			return entries;
		for (const Json& entry : json)
		{
			if (entries.size() == g_maxEntries)
				break;
			try
			{
				if (!entry.is_object() || !entry.contains("settings") || !entry.contains("projectSampleRate") ||
					!validate(entry.at("projectSampleRate"), rateSchema()).empty())
					continue;
				const auto rate = entry.at("projectSampleRate").get<double>();
				// Removed channels stay in the saved definition for repair; actual rendering must revalidate them.
				entries.push_back(Json{
					{"settings", checkedSettings(entry.at("settings"), rate, nullptr)}, {"projectSampleRate", rate}}
						.dump());
			}
			catch (const std::exception&)
			{
				// Malformed queue metadata must not discard the project's musical data.
				continue;
			}
		}
		return entries;
	}

	void registerExportQueueCommands(ProjectModel& model, Engine& engine)
	{
		const Json entry = object(
			{{"settings", settingsSchema()}, {"projectSampleRate", rateSchema()}}, {"settings", "projectSampleRate"});
		const Json result =
			object({{"entries", {{"type", "array"}, {"items", entry}, {"maxItems", g_maxEntries}}}}, {"entries"});
		const auto current = [&model] { return Json{{"entries", exportQueueJson(model.project().exportQueue)}}; };
		engine.registerCommand(
			{"mixdown.queueGet", 1,
				"The project's saved export queue (reference manual pp. 1490-1494), at most 20 entries in order. Each "
				"has mixdown.export settings and projectSampleRate, the rate in which its start/end samples were set. "
				"Missing channel references stay for repair. This reads only queue settings, not the whole project.",
				CommandInfo{}.parameters, result, true},
			[current](CommandContext&) { return current(); });
		Json lastSchema = settingsSchema();
		eraseRange(lastSchema["properties"]);
		Json reportedSchema = lastSchema;
		reportedSchema["type"] = {"object", "null"};
		reportedSchema["properties"]["channels"].erase("minItems");
		engine.registerCommand(
			{"mixdown.lastExport", 1,
				"The settings that mixdown.setLastExport kept with the project, which the Export Audio Mixdown dialog "
				"opens with: settings, as mixdown.export's parameters without a range (start and end, cycleMarkers or "
				"arrangerChains), or null if there are none. Channels, marker tracks and a pool folder that the "
				"project "
				"no longer has are left out, so channels can be empty.",
				CommandInfo{}.parameters, object({{"settings", reportedSchema}}, {"settings"}), true},
			[&model](CommandContext&) { return Json{{"settings", lastExportJson(model.project())}}; });
		engine.registerCommand(
			{"mixdown.setLastExport", 1,
				"Keeps settings with the project as those of its last export, for mixdown.lastExport. The export "
				"dialog "
				"does so for every export it starts; mixdown.export itself doesn't. settings uses mixdown.export's "
				"parameters with explicit channels; a range in them is left out, and defaults are captured now, "
				"including the output sample rate. Marks the project modified if they changed, without an undo step. "
				"Not allowed in history.transaction.",
				object({{"settings", settingsSchema()}}, {"settings"}), object(Json::object(), Json::array()), false},
			[&model](CommandContext& context)
			{
				model.setLastExport(lastExportText(context.parameters().at("settings"), model.project().sampleRate));
				return Json::object();
			});
		const Json index = {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxEntries - 1}};
		for (const std::string action : {"Add", "Update", "Remove", "Clear"})
		{
			Json properties = Json::object();
			Json required = Json::array();
			if (action == "Add" || action == "Update")
			{
				properties["settings"] = settingsSchema();
				required.push_back("settings");
			}
			if (action == "Update" || action == "Remove")
			{
				properties["index"] = index;
				required.push_back("index");
			}
			engine.registerCommand({"mixdown.queue" + action, 1,
									   "Changes the project-saved export queue: " + action +
										   ". add appends, update replaces, remove erases "
										   "the zero-based index, clear empties the queue. settings uses "
										   "mixdown.export parameters, with explicit "
										   "channels, and start and end unless it has cycleMarkers or arrangerChains. "
										   "Defaults are captured now, including the output "
										   "sample rate. Checks settings "
										   "and audio targets without requiring a device or writing files. Changes "
										   "mark the project modified and "
										   "emit mixdown.queueChanged with the returned entries, without undo steps "
										   "or audio graph rebuilds. "
										   "Not allowed in history.transaction. This manages definitions only; it does "
										   "not start rendering.",
									   object(std::move(properties), std::move(required)), result, false},
				[&model, action = action, current](CommandContext& context)
				{
					auto entries = model.project().exportQueue;
					const auto at = context.parameters().value("index", size_t{0});
					if (action == "Add")
						require(entries.size() < g_maxEntries, "the export queue already has 20 entries");
					if (action == "Update" || action == "Remove")
						require(at < entries.size(), "there is no export queue index " + std::to_string(at));
					if (action == "Add" || action == "Update")
					{
						const double rate = model.project().sampleRate;
						Json settings =
							checkedSettings(context.parameters().at("settings"), rate, &model.snapshots().latest());
						if (const auto chunk = settings.find("broadcastWave"); chunk != settings.end())
						{
							const Json keys = {{"description", "audio.broadcastDescription"},
								{"author", "audio.broadcastAuthor"}, {"reference", "audio.broadcastReference"}};
							for (const auto& [field, key] : keys.items())
								if (!chunk->contains(field))
									(*chunk)[field] = context.call("settings.get", {{"key", key}}).at("value");
						}
						const std::string saved =
							Json{{"settings", std::move(settings)}, {"projectSampleRate", rate}}.dump();
						if (action == "Add")
							entries.push_back(saved);
						else
							entries.at(at) = saved;
					}
					else if (action == "Remove")
					{
						entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(at));
					}
					else
					{
						entries.clear();
					}
					if (entries == model.project().exportQueue)
						return current();
					model.setExportQueue(std::move(entries));
					Json value = current();
					context.emit("mixdown.queueChanged", value);
					return value;
				});
		}
	}
}
