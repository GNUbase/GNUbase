// SPDX-License-Identifier: GPL-3.0-or-later
// AAF import and export (#201): aafFile.tracks lists an AAF file's tracks for the import options, aafFile.import puts
// the clips of its audio tracks on new audio tracks, aafFile.export writes audio tracks into an AAF file, which the
// command shares with omfFile.export but for the file it writes (src/engine/omf/exchangeexport.h). The imported file is
// read on the command thread, like omfFile.import's, into the exchange file model that the OMF import works on
// (src/engine/omf/omf.h, docs/features/aaf.md), and the import is one undo step that adds media, clips, tracks and
// events through the same commands a client would send.
#include "engine/document/omfcommands.h"

#include "engine/aaf/aaf.h"
#include "engine/aaf/aafwriter.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/time/timecode.h"

#include <algorithm>
#include <cmath>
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
				"number of clips, for audio and video tracks. Their indexes are what aafFile.import's tracks are. Also "
				"what the dialog's AAF File Info shows: the timecode the first composition with one starts at (start, "
				"01:00:00:00, and framesPerSecond; both missing without one), and the number of audio media files "
				"(media) "
				"and of those the file contains (embeddedMedia).",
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
										 {"required", {"name", "type", "clips"}}}}}},
							{"start", {{"type", "string"}}}, {"framesPerSecond", {{"type", "number"}}},
							{"media", integer}, {"embeddedMedia", integer}}},
					{"required", {"tracks", "media", "embeddedMedia"}}},
				true},
			[](CommandContext& context)
			{
				const omf::File file = readAaf(context.parameters().at("file").get<std::string>());
				Json result = {{"tracks", Json::array()}, {"media", file.media.size()},
					{"embeddedMedia",
						std::count_if(file.media.begin(), file.media.end(),
							[](const omf::Media& media) { return media.hasEmbedded(); })}};
				for (const omf::Track& track : file.tracks)
				{
					result["tracks"].push_back(
						{{"name", track.name}, {"type", track.kind}, {"clips", track.clips.size()}});
					if (!track.start || result.contains("start"))
						continue;
					const time::FrameRate rate{track.start->fps, track.start->pullDown, track.start->drop};
					result["start"] = time::formatTimecode(time::fromFrameNumber(track.start->frame, rate), rate);
					// 23.976 and 29.97, as the rates are written.
					result["framesPerSecond"] =
						std::round(1000.0 * rate.framesPerSecond / (rate.pullDown ? 1.001 : 1.0)) / 1000.0;
				}
				return result;
			});

		ProjectModel::addControl(engine,
			{"aafFile.export", 1,
				"Exports audio tracks into an AAF file (File > Export > AAF, reference manual pp. 1545-1547): "
				"tracks (default every audio track) in track order, each with what it plays, as omfFile.export does: "
				"clips of the pool clips' media files with their names, fades, crossfades, volumes and volume curves, "
				"cut to their part, and where events overlap the one in front. A muted event is left out; with "
				"mutedEvents (default false, Export Muted Events with Volume -inf dB) it is written with no volume, "
				"where nothing else plays unless it silences what lies behind it (the user setting "
				"editing.treatMutedAudioLikeDeleted off). An empty tracks exports no track. range {start, end} in "
				"sample "
				"frames (From Left to Right Locator) exports only that, moved to the file's start. embedMedia (default "
				"true, Export All to One File) puts the media files into the AAF file: WAV and AIFF files as they are, "
				"others decoded to WAV; false (Export Media File References) refers to them by their path. copyMedia "
				"(default false, Copy Media) copies the media files the file refers to into mediaFolder (default: the "
				"folder <file's name> Media next to it), under free names, and refers to the copies. consolidate "
				"(default false, Consolidate Events) writes only the portions of the media files that the clips play, "
				"each into a WAV file of its own, with handleLength milliseconds (default 0, Handle Length) more on "
				"either side as far as the file goes; sampleSize 16 or 24 (Export Sample Size) converts media files to "
				"that many bits. The files these two make go into the AAF file, or into mediaFolder even without "
				"copyMedia. quantizeToFrames (default false, Quantize Events to Frames) moves each clip to the nearest "
				"frame of the project's frame rate from the file's start, cutting off what would overlap the clip "
				"before. A media file that can't be read or copied is refused. The file's timecode starts at the "
				"project's start time, or the range's start. Track volumes, automation, warping and video aren't "
				"exported. Returns the number of tracks and clips written.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"file", file}, {"tracks", ids}, {"mutedEvents", {{"type", "boolean"}}},
							{"embedMedia", {{"type", "boolean"}}}, {"copyMedia", {{"type", "boolean"}}},
							{"mediaFolder", file}, {"quantizeToFrames", {{"type", "boolean"}}},
							{"consolidate", {{"type", "boolean"}}},
							{"handleLength", {{"type", "number"}, {"minimum", 0}}},
							{"sampleSize", {{"type", "integer"}, {"enum", {16, 24}}}},
							{"range",
								{{"type", "object"}, {"additionalProperties", false},
									{"properties", {{"start", integer}, {"end", integer}}},
									{"required", {"start", "end"}}}}}},
					{"required", {"file"}}},
				{{"type", "object"}, {"properties", {{"tracks", integer}, {"events", integer}}},
					{"required", {"tracks", "events"}}},
				true, false, true},
			[&model](CommandContext& context)
			{
				const fs::path target = fs::u8path(context.parameters().at("file").get<std::string>());
				return exportExchangeFile(
					model.project(), context, [&target](const omf::Export& contents) { aaf::write(target, contents); });
			});

		model.addEdit(engine,
			{"aafFile.import", 1,
				"Imports the audio tracks of an AAF file (File > Import > AAF, reference manual pp. 1543-1545): "
				"each becomes a new linear audio track, named as in the file, with an audio event for each of its "
				"clips, at its time from the composition's start plus position (sample frames from the project "
				"start, default 0: Import at Relative Position, or the cursor's for Import at Cursor Position). With "
				"placement timecode (Import at Absolute Position) each clip goes to its own timecode in the project "
				"instead, also where the project's frame rate differs from the file's; with absolute the "
				"composition's start does and the clips keep their distances in time. Without a timecode "
				"in the file, both start at the project's start. A timecode that places data before the project's "
				"start moves the project's start back to the earliest imported timecode instead: everything on the "
				"timeline (events and parts, automation, markers, the tempo and signature tracks and the other "
				"timeline tracks) moves later by the same time, the length grows with it, and the transport's cursor, "
				"locators and unlocked punch points move too, all in the same undo step. The project gets longer "
				"where the events need it. tracks chooses them by their index in aafFile.tracks (default: every audio "
				"track). importAllMedia (default false, Import All Media Files) also adds the file's other audio "
				"media files, with a clip each, to the pool. Media files the AAF file contains are "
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
				exchange.movesProjectStart = true;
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
