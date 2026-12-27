// SPDX-License-Identifier: GPL-3.0-or-later
// AAF import (#201): aafFile.tracks lists an AAF file's tracks for the import options, aafFile.import puts the clips
// of its audio tracks on new audio tracks. The file is read on the command thread, like omfFile.import's, into the
// exchange file model that the OMF import works on (src/engine/omf/omf.h, docs/features/aaf.md), and the import is one
// undo step that adds media, clips, tracks and events through the same commands a client would send.
#include "engine/document/omfcommands.h"

#include "engine/aaf/aaf.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		namespace fs = std::filesystem;

		omf::File readAaf(const std::string& path)
		{
			try
			{
				return aaf::read(fs::u8path(path));
			}
			catch (const aaf::Error& error)
			{
				throw CommandError(error.what());
			}
		}
	}

	void registerAafCommands(ProjectModel& model, Engine& engine, std::function<fs::path()> mediaFolder)
	{
		const Json integer = {{"type", "integer"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		const Json file = {{"type", "string"}};

		ProjectModel::addControl(engine,
			{"aafFile.tracks", 1,
				"Lists the tracks of an AAF file's compositions but their timecode tracks (the AAF Import Options "
				"dialog, reference manual p. 1544): name (empty without one), type (audio, video or other) and the "
				"number of clips, for audio and video tracks. Their indexes are what aafFile.import's tracks are.",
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
				for (const omf::Track& track : readAaf(context.parameters().at("file").get<std::string>()).tracks)
					tracks.push_back({{"name", track.name}, {"type", track.kind}, {"clips", track.clips.size()}});
				return Json{{"tracks", std::move(tracks)}};
			});

		model.addEdit(engine,
			{"aafFile.import", 1,
				"Imports the audio tracks of an AAF file (File > Import > AAF, reference manual pp. 1543-1545): "
				"each becomes a new linear audio track, named as in the file, with an audio event for each of its "
				"clips, at its time from the composition's start plus position (sample frames from the project "
				"start, default 0, Import at Cursor Position). With placement timecode (Import at Absolute Position) "
				"each clip goes to its own timecode in the project instead, also where the project's frame rate "
				"differs from the file's; with absolute (Import at Relative Position) the composition's start "
				"timecode goes to the project's start and the clips keep their distances in time. Without a timecode "
				"in the file, both start at the project's start; a timecode before that is refused. The project gets "
				"longer where the events need it. tracks chooses them by their index in aafFile.tracks (default: "
				"every audio track). importAllMedia (default false, Import All Media Files) also adds the file's "
				"other audio media files, with a clip each, to the pool. Media files the AAF file contains are "
				"written into the project's media folder (in a project without a file, into the folder its "
				"recordings go to); the others are taken from where the AAF file says or, failing that, from its "
				"folder or its folder <name> Media. The clips' fades become the events' (of the power: equalPower, "
				"else linear), transitions crossfades, and the clips' volumes the events' volumes and volume curves, "
				"or with clipGainAsAutomation (default false, Import Clip Gain as Automation) volume automation on "
				"the tracks. videoMarkers (default false) adds a marker track with a marker where each clip of the "
				"file's video tracks starts; video isn't imported. One undo step. Returns the new tracks, media "
				"files, events and markers.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"file", file}, {"position", {{"type", "integer"}, {"minimum", 0}}},
							{"placement", {{"type", "string"}, {"enum", {"position", "timecode", "absolute"}}}},
							{"importAllMedia", {{"type", "boolean"}}}, {"videoMarkers", {{"type", "boolean"}}},
							{"clipGainAsAutomation", {{"type", "boolean"}}},
							{"tracks", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}}}}}},
					{"required", {"file"}}},
				{{"type", "object"},
					{"properties", {{"tracks", ids}, {"media", ids}, {"events", ids}, {"markers", ids}}},
					{"required", {"tracks", "media", "events", "markers"}}},
				false},
			"Import AAF file",
			[&model, mediaFolder = std::move(mediaFolder)](Project& project, CommandContext& context)
			{
				const std::string path = context.parameters().at("file").get<std::string>();
				ExchangeFile exchange;
				exchange.model = readAaf(path);
				exchange.copyEmbedded = [path](const omf::Media& media, const fs::path& target)
				{
					try
					{
						aaf::copyMedia(fs::u8path(path), media, target);
					}
					catch (const aaf::Error& error)
					{
						throw CommandError(error.what());
					}
				};
				return importExchangeFile(model, project, context, mediaFolder(), exchange);
			});
	}
}
