// SPDX-License-Identifier: GPL-3.0-or-later
// OMF import (#202): omfFile.tracks lists an OMF file's tracks for the import options, omfFile.import puts the clips
// of its audio tracks on new audio tracks. The file is read on the command thread, like audioFile.import's; the import
// is one undo step that adds media, clips, tracks and events through the same commands a client would send.
#include "engine/document/omfcommands.h"

#include "engine/document/channelformat.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/media/backup.h"
#include "engine/omf/omf.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		namespace fs = std::filesystem;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		omf::File readFile(const std::string& path)
		{
			try
			{
				return omf::read(fs::u8path(path));
			}
			catch (const omf::Error& error)
			{
				throw CommandError(error.what());
			}
		}

		// The last part of a path written on any system: after the last slash, backslash or colon (old macOS).
		std::string fileNameOf(const std::string& path)
		{
			const size_t slash = path.find_last_of("/\\:");
			return slash == std::string::npos ? path : path.substr(slash + 1);
		}

		// Where a media file that isn't embedded is: where the OMF file says, or else next to the OMF file, by the
		// name of its path or of the media.
		std::string locate(const omf::Media& media, const fs::path& folder)
		{
			std::vector<fs::path> candidates;
			candidates.reserve((media.paths.size() * 2) + 1);
			for (const std::string& path : media.paths)
				candidates.push_back(fs::u8path(path));
			for (const std::string& path : media.paths)
				candidates.push_back(folder / fs::u8path(fileNameOf(path)));
			if (!media.name.empty())
				candidates.push_back(folder / fs::u8path(fileNameOf(media.name)));
			std::error_code error;
			for (const fs::path& candidate : candidates)
				if (fs::is_regular_file(candidate, error))
					return candidate.u8string();
			std::string paths;
			for (const std::string& path : media.paths)
				paths += " " + path;
			throw CommandError("can't find the media file " + media.name + (paths.empty() ? "" : ":" + paths) +
				" (nor next to the OMF file)");
		}

		int64_t frames(double seconds, double sampleRate)
		{
			return std::llround(seconds * sampleRate);
		}

		Json importFile(ProjectModel& model, Project& project, CommandContext& context, const fs::path& mediaFolder)
		{
			const Json& parameters = context.parameters();
			const std::string path = parameters.at("file").get<std::string>();
			const omf::File file = readFile(path);
			const auto position = parameters.value("position", int64_t{0});
			require(position >= 0, "position must not be negative");
			std::vector<size_t> chosen;
			if (parameters.contains("tracks"))
				chosen = parameters.at("tracks").get<std::vector<size_t>>();
			else
				for (size_t i = 0; i < file.tracks.size(); ++i)
					if (file.tracks[i].kind == "audio")
						chosen.push_back(i);
			for (const size_t index : chosen)
			{
				require(index < file.tracks.size(), "the OMF file has no track " + std::to_string(index));
				require(file.tracks[index].kind == "audio",
					"track " + std::to_string(index) + " is a " + file.tracks[index].kind +
						" track: only audio tracks are imported");
			}

			const auto run = [&model, &project, &context](const char* command, const Json& commandParameters)
			{ return model.runEdit(command, project, commandParameters, context); };
			const fs::path folder = fs::u8path(path).parent_path();
			Json tracks = Json::array();
			Json mediaIds = Json::array();
			Json events = Json::array();
			std::vector<std::string> written; // the embedded media files, removed if the import fails
			try
			{
				std::map<size_t, Json> added; // by omf::File::media: the media file's media.add result and clip
				std::set<std::string> taken;
				const auto mediaFor = [&](size_t index) -> const Json&
				{
					if (const auto known = added.find(index); known != added.end())
						return known->second;
					const omf::Media& media = file.media.at(index);
					std::string mediaPath;
					if (!media.embedded.empty())
					{
						require(!mediaFolder.empty(),
							"there is no folder to write the media files of " + path + " into: save the project first");
						std::error_code error;
						fs::create_directories(mediaFolder, error);
						require(!error, "can't create " + mediaFolder.u8string() + ": " + error.message());
						if (taken.empty())
							taken = takenNames(mediaFolder);
						const std::string stem = media.name.empty() ? fs::u8path(path).stem().u8string() : media.name;
						try
						{
							mediaPath =
								createFreeFile(mediaFolder, fs::u8path(fileNameOf(stem) + media.extension), taken)
									.u8string();
							written.push_back(mediaPath);
							omf::copyMedia(fs::u8path(path), media, fs::u8path(mediaPath));
						}
						catch (const std::exception& problem)
						{
							throw CommandError(problem.what());
						}
					}
					else
					{
						mediaPath = locate(media, folder);
					}
					Json result = run("media.add", {{"path", mediaPath}}).at("media");
					mediaIds.push_back(result.at("id"));
					Json clipParameters = {{"media", result.at("id")}};
					if (!media.name.empty())
						clipParameters["name"] = media.name;
					result["clip"] = run("clip.add", clipParameters).at("clip").at("id");
					return added.emplace(index, std::move(result)).first->second;
				};

				for (const size_t index : chosen)
				{
					const omf::Track& track = file.tracks[index];
					Json trackParameters = {{"type", "audio"}, {"timeBase", "linear"}};
					if (!track.name.empty())
						trackParameters["name"] = track.name;
					if (!track.clips.empty())
						if (const int channels = mediaFor(track.clips.front().media).at("channels").get<int>();
							channels <= g_maxFormatChannels)
							trackParameters["channels"] = channels;
					const ObjectId trackId = run("track.add", trackParameters).at("track").at("id").get<ObjectId>();
					tracks.push_back(trackId);
					for (const omf::Clip& clip : track.clips)
					{
						const Json& media = mediaFor(clip.media);
						const auto rate = media.at("sampleRate").get<double>();
						const auto mediaLength = media.at("length").get<int64_t>();
						const int64_t offset = std::clamp<int64_t>(frames(clip.offset, rate), 0, mediaLength);
						const int64_t length = std::min(frames(clip.length, rate), mediaLength - offset);
						if (length <= 0)
							continue; // nothing of the media file left to play
						const int64_t at = position + std::max<int64_t>(frames(clip.position, project.sampleRate), 0);
						events.push_back(run("audioEvent.add",
							{{"track", trackId}, {"clip", media.at("clip")}, {"position", at}, {"offset", offset},
								{"length", length}})
								.at("event")
								.at("id"));
					}
				}
			}
			catch (...)
			{
				removeFiles(written);
				throw;
			}
			return {{"tracks", std::move(tracks)}, {"media", std::move(mediaIds)}, {"events", std::move(events)}};
		}
	}

	void registerOmfCommands(ProjectModel& model, Engine& engine, std::function<fs::path()> mediaFolder)
	{
		const Json integer = {{"type", "integer"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		const Json file = {{"type", "string"}};

		ProjectModel::addControl(engine,
			{"omfFile.tracks", 1,
				"Lists the tracks of an OMF 2.0 file's compositions (the OMF Import Options dialog, reference manual "
				"p. 1550): name (empty without one), type (audio, video or other) and the number of clips, for "
				"audio tracks. Their indexes are what omfFile.import's tracks are.",
				{{"type", "object"}, {"additionalProperties", false}, {"properties", {{"file", file}}},
					{"required", {"file"}}},
				{{"type", "object"},
					{"properties",
						{{"tracks",
							{{"type", "array"},
								{"items",
									{{"type", "object"},
										{"properties",
											{{"name", {{"type", "string"}}}, {"type", {{"type", "string"}}},
												{"clips", integer}}},
										{"required", {"name", "type", "clips"}}}}}}}},
					{"required", {"tracks"}}},
				true},
			[](CommandContext& context)
			{
				Json tracks = Json::array();
				for (const omf::Track& track : readFile(context.parameters().at("file").get<std::string>()).tracks)
					tracks.push_back({{"name", track.name}, {"type", track.kind}, {"clips", track.clips.size()}});
				return Json{{"tracks", std::move(tracks)}};
			});

		model.addEdit(engine,
			{"omfFile.import", 1,
				"Imports the audio tracks of an OMF 2.0 file (File > Import > OMF, reference manual pp. 1549-1551): "
				"each becomes a new linear audio track, named as in the file, with an audio event for each of its "
				"clips, at its time from the composition's start plus position (sample frames from the project "
				"start, default 0). tracks chooses them by their index in omfFile.tracks (default: every audio "
				"track). Media files the OMF file contains are written into the project's media folder (in a "
				"project without a file, into the folder its recordings go to); the others are taken from where the "
				"OMF file says or, failing that, from its folder. Fades, volume and video tracks aren't imported. "
				"One undo step. Returns the new tracks, media files and events.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"file", file}, {"position", {{"type", "integer"}, {"minimum", 0}}},
							{"tracks", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}}}}}},
					{"required", {"file"}}},
				{{"type", "object"}, {"properties", {{"tracks", ids}, {"media", ids}, {"events", ids}}},
					{"required", {"tracks", "media", "events"}}},
				false},
			"Import OMF file", [&model, mediaFolder = std::move(mediaFolder)](Project& project, CommandContext& context)
			{ return importFile(model, project, context, mediaFolder()); });
	}
}
