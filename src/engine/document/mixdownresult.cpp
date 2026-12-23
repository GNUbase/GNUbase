// SPDX-License-Identifier: GPL-3.0-or-later
// What an audio mixdown does with its files once they are written (After Export, reference manual p. 1485,
// docs/features/mixdown.md).
#include "engine/document/mixdownresult.h"

#include "engine/dawproject/dawproject.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/media/backup.h"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <utility>

namespace gnubase::engine
{
	namespace fs = std::filesystem;

	Json mixdownProject(const Json& project)
	{
		const Project from = projectFromJson(project);
		Project result = newProject();
		result.sampleRate = from.sampleRate;
		result.tempo = from.tempo;
		result.tempoTrackActive = from.tempoTrackActive;
		result.otherTempo = from.otherTempo;
		result.signatures = from.signatures;
		result.panLaw = from.panLaw;
		result.maxVolume = from.maxVolume;
		result.colors = from.colors;
		result.setup = from.setup;
		return toJson(result);
	}

	void registerMixdownResultCommand(ProjectModel& model, Engine& engine)
	{
		model.addEdit(engine,
			{"mixdown.finishExport", 1,
				"Internal export job edit: takes the files an audio mixdown wrote into the project (After Export, "
				"reference manual p. 1485) as one undo step, into the pool or also as events on new audio tracks, or "
				"into a new project's file. Engine-posted work only; clients use mixdown.export with afterExport.",
				Json::parse(R"({"type": "object", "additionalProperties": false,
					"required": ["files", "afterExport", "sampleRate", "opened"],
					"properties": {"files": {"type": "array", "items": {"type": "object"}},
						"afterExport": {"type": "string"}, "sampleRate": {"type": "number"},
						"opened": {"type": "integer"}, "poolFolder": {"type": "integer"},
						"project": {"type": "object"}, "name": {"type": "string"}}})"),
				Json::parse(R"({"type": "object"})"), false},
			"Insert audio mixdown",
			[&model](Project& project, CommandContext& context)
			{
				if (!context.internal())
					throw CommandError("only an export job can insert its files");
				const Json& parameters = context.parameters();
				const std::string action = parameters.at("afterExport").get<std::string>();
				const bool newProject = action == "createNewProject";
				if (!newProject && parameters.at("opened").get<uint64_t>() != model.openedRevision())
					throw CommandError("another project was opened meanwhile");
				Project created;
				if (newProject)
					created = projectFromJson(parameters.at("project"));
				Project& into = newProject ? created : project;
				const auto run = [&](const char* command, const Json& commandParameters)
				{ return model.runEdit(command, into, commandParameters, context); };

				Json result = {{"media", Json::array()}, {"clips", Json::array()}};
				if (action != "insertToPool")
					result.update({{"tracks", Json::array()}, {"events", Json::array()}});
				// A track per exported channel, or per speaker of a split one, with the files of its ranges.
				std::map<std::pair<ObjectId, std::string>, ObjectId> tracks;
				const ObjectId folder = parameters.value("poolFolder", ObjectId{0});
				for (const Json& file : parameters.at("files"))
				{
					const Json media = run("media.add", {{"path", file.at("path")}}).at("media");
					result["media"].push_back(media.at("id"));
					const Json clip = run("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
					result["clips"].push_back(clip);
					if (into.poolFolders.count(folder) != 0) // else at the top: it was removed meanwhile
						run("clip.set", {{"clip", clip}, {"folder", folder}});
					if (action == "insertToPool")
						continue;
					const std::string speaker = file.value("speaker", std::string());
					ObjectId& track = tracks[{file.at("channel").get<ObjectId>(), speaker}];
					if (track == 0)
					{
						Json added = {{"type", "audio"},
							{"name", file.at("name").get<std::string>() + (speaker.empty() ? "" : "-" + speaker)}};
						if (media.at("channels").get<int>() <= g_maxFormatChannels)
							added["channels"] = media.at("channels");
						track = run("track.add", added).at("track").at("id").get<ObjectId>();
						result["tracks"].push_back(track);
					}
					// In the project's samples, whose rate can have changed during the export.
					const time::Samples start = std::llround(
						file.at("start").get<double>() * into.sampleRate / parameters.at("sampleRate").get<double>());
					const time::Position at = time::rebase({time::TimeBase::Linear, start},
						into.trackById.at(track).timeBase, into.tempo, into.sampleRate);
					result["events"].push_back(
						run("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", at.value}})
							.at("event")
							.at("id"));
				}
				if (!newProject)
					return result;

				for (const std::string& name : context.eventNames()) // they say nothing about the open project
					context.discardEvents(name);
				const fs::path directory =
					fs::u8path(parameters.at("files").at(0).at("path").get<std::string>()).parent_path();
				const fs::path path = createFreeFile(
					directory, fs::u8path(safeFileName(parameters.at("name").get<std::string>()) + ".dawproject"));
				try
				{
					created.name = path.stem().u8string();
					DawProjectSaveOptions options;
					options.embedMedia = false; // the exported files next to it
					saveDawProject(created, path.u8string(), options);
				}
				catch (const std::exception& problem)
				{
					std::error_code error;
					fs::remove(path, error);
					throw CommandError(problem.what());
				}
				context.markUnchanged(); // the open project stays as it is, saved or not
				return Json{{"project", path.u8string()}};
			});
	}
}
