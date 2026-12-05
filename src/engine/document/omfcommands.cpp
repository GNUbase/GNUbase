// SPDX-License-Identifier: GPL-3.0-or-later
// OMF import and export (#202): omfFile.tracks lists an OMF file's tracks for the import options, omfFile.import puts
// the clips of its audio tracks on new audio tracks, omfFile.export writes audio tracks into an OMF file. Files are
// read and written on the command thread, like audioFile.import's; the import is one undo step that adds media, clips,
// tracks and events through the same commands a client would send.
#include "engine/document/omfcommands.h"

#include "engine/document/channelformat.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/media/backup.h"
#include "engine/omf/omf.h"
#include "engine/omf/omfwriter.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <exception>
#include <limits>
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

		// Writes the audio tracks of the project into an OMF 2.0 file: a composition with a track for each, whose
		// clips refer to a master mob for each pool clip, which plays the source mob of its media file. Media are
		// embedded or referenced by their path.
		Json exportFile(const Project& project, const Json& parameters)
		{
			const auto chosen = parameters.value("tracks", std::vector<ObjectId>{});
			for (const ObjectId id : chosen)
			{
				const auto track = project.trackById.find(id);
				require(track != project.trackById.end(), "no track " + std::to_string(id));
				require(
					track->second.type == TrackType::Audio, "track " + std::to_string(id) + " isn't an audio track");
			}
			time::Samples start = 0;
			time::Samples end = std::numeric_limits<time::Samples>::max();
			if (parameters.contains("range"))
			{
				start = parameters.at("range").at("start").get<time::Samples>();
				end = parameters.at("range").at("end").get<time::Samples>();
				require(start >= 0 && end > start, "range must start at 0 or later and end after its start");
			}
			const bool embed = parameters.value("embedMedia", true);

			omf::Writer omf;
			const uint32_t sound = omf.add("DDEF");
			omf.text(sound, "OMFI:DDEF:DataKindID", "omfi:data:Sound");
			const auto component = [&](const char* type, int64_t length)
			{
				const uint32_t object = omf.add(type);
				omf.reference(object, "OMFI:CPNT:DataKind", sound);
				omf.integer(object, "OMFI:CPNT:Length", length, "omfi:Length32");
				return object;
			};
			const auto clip = [&](uint32_t mob, int64_t offset, int64_t length)
			{
				const uint32_t object = component("SCLP", length);
				omf.uid(object, "OMFI:SCLP:SourceID", mob);
				omf.integer(object, "OMFI:SCLP:SourceTrackID", 1);
				omf.integer(object, "OMFI:SCLP:StartTime", offset, "omfi:Position32");
				return object;
			};
			const auto slot = [&](double rate, int64_t track, const std::string& name, uint32_t segment)
			{
				const uint32_t object = omf.add("MSLT");
				const uint32_t description = omf.add("TRKD");
				omf.integer(description, "OMFI:TRKD:TrackID", track);
				if (!name.empty())
					omf.text(description, "OMFI:TRKD:TrackName", name);
				omf.rate(object, "OMFI:MSLT:EditRate", static_cast<uint32_t>(std::lround(rate)));
				omf.reference(object, "OMFI:MSLT:TrackDesc", description);
				omf.reference(object, "OMFI:MSLT:Segment", segment);
				return object;
			};
			std::vector<uint32_t> mobs;
			std::vector<uint32_t> mediaData;
			const auto mob = [&](const char* type, const std::string& name, const std::vector<uint32_t>& slots)
			{
				const uint32_t object = omf.add(type);
				const auto id = static_cast<uint32_t>(mobs.size() + 1);
				omf.uid(object, "OMFI:MOBJ:MobID", id);
				omf.text(object, "OMFI:MOBJ:Name", name);
				omf.references(object, "OMFI:MOBJ:Slots", slots);
				mobs.push_back(object);
				return std::pair{object, id};
			};

			std::map<ObjectId, uint32_t> sources; // by media file: its source mob's ID
			const auto sourceOf = [&](const MediaFile& media)
			{
				if (const auto known = sources.find(media.id); known != sources.end())
					return known->second;
				const fs::path path = fs::u8path(media.path);
				std::string extension = path.extension().u8string();
				std::transform(extension.begin(), extension.end(), extension.begin(),
					[](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
				const bool wave = extension == ".wav" || extension == ".wave";
				const bool aiff = extension == ".aif" || extension == ".aiff" || extension == ".aifc";
				const auto [source, id] = mob(
					"SMOB", path.stem().u8string(), {slot(media.sampleRate, 1, "", component("FILL", media.length))});
				const uint32_t description = omf.add(aiff ? "AIFD" : "WAVD");
				omf.rate(description, "OMFI:MDFL:SampleRate", static_cast<uint32_t>(std::lround(media.sampleRate)));
				omf.integer(description, "OMFI:MDFL:Length", media.length, "omfi:Length32");
				omf.reference(source, "OMFI:SMOB:MediaDescription", description);
				if (embed && (wave || aiff))
				{
					const uint32_t data = omf.add(wave ? "WAVE" : "AIFC");
					omf.uid(data, "OMFI:MDAT:MobID", id);
					omf.setFile(data, wave ? "OMFI:WAVE:Data" : "OMFI:AIFC:Data", "omfi:DataValue", path);
					mediaData.push_back(data);
				}
				else
				{
					// Other formats than WAV and AIFF can't be embedded: they are referenced as with embedMedia false.
					const bool windows = fs::path::preferred_separator == '\\';
					const uint32_t locator = omf.add(windows ? "DOSL" : "UNXL");
					omf.text(locator, windows ? "OMFI:DOSL:PathName" : "OMFI:UNXL:PathName", media.path);
					omf.references(description, "OMFI:MDES:Locator", {locator});
				}
				return sources.emplace(media.id, id).first->second;
			};
			std::map<ObjectId, uint32_t> masters; // by pool clip: its master mob's ID
			const auto masterOf = [&](const Clip& poolClip)
			{
				if (const auto known = masters.find(poolClip.id); known != masters.end())
					return known->second;
				const MediaFile& media = project.media.at(poolClip.media);
				const uint32_t source = sourceOf(media);
				const uint32_t master =
					mob("MMOB", poolClip.name, {slot(media.sampleRate, 1, "", clip(source, 0, media.length))}).second;
				return masters.emplace(poolClip.id, master).first->second;
			};

			// What each track plays, cut to the range: events that aren't muted, inside their part if they are in one.
			// Where events overlap, the one that starts later plays.
			// ponytail: an event that an earlier one ends inside of hides that one's rest even when it is behind it.
			struct Piece
			{
				time::Samples start = 0;
				time::Samples end = 0;
				int64_t offset = 0; // into the clip
				ObjectId clip = 0;
			};
			std::vector<uint32_t> tracks;
			size_t events = 0;
			for (const ObjectId id : project.trackOrder())
			{
				const Track& track = project.trackById.at(id);
				if (track.type != TrackType::Audio ||
					(!chosen.empty() && std::find(chosen.begin(), chosen.end(), id) == chosen.end()))
					continue;
				std::vector<Piece> pieces;
				for (const auto& [eventId, event] : project.audioEvents)
				{
					if (event.track != id || event.mute)
						continue;
					const EventSpan span = eventSpan(project, event);
					time::Samples from = std::max(span.start, start);
					time::Samples to = std::min(span.end, end);
					if (event.part != 0)
					{
						const AudioPart& part = project.audioParts.at(event.part);
						if (part.mute)
							continue;
						const time::Samples partStart =
							time::toSamples(part.position, project.tempo, project.sampleRate);
						from = std::max(from, partStart);
						to = std::min(to,
							time::toSamples({part.position.base, part.position.value + part.length}, project.tempo,
								project.sampleRate));
					}
					if (to > from)
						pieces.push_back({from - start, to - start,
							event.offset +
								std::llround(eventFrames(project, event, static_cast<double>(from - span.start))),
							event.clip});
				}
				std::sort(
					pieces.begin(), pieces.end(), [](const Piece& a, const Piece& b) { return a.start < b.start; });
				std::vector<uint32_t> components;
				time::Samples at = 0;
				for (size_t i = 0; i < pieces.size(); ++i)
				{
					const Piece& piece = pieces[i];
					const time::Samples pieceEnd =
						i + 1 < pieces.size() ? std::min(piece.end, pieces[i + 1].start) : piece.end;
					if (pieceEnd <= piece.start)
						continue;
					if (piece.start > at)
						components.push_back(component("FILL", piece.start - at));
					components.push_back(
						clip(masterOf(project.clips.at(piece.clip)), piece.offset, pieceEnd - piece.start));
					at = pieceEnd;
					++events;
				}
				const uint32_t sequence = component("SEQU", at);
				omf.references(sequence, "OMFI:SEQU:Components", components);
				tracks.push_back(
					slot(project.sampleRate, static_cast<int64_t>(tracks.size() + 1), track.name, sequence));
			}
			const uint32_t composition = mob("CMOB", project.name, tracks).first;

			// The header lists the mobs and the media data, as other applications expect.
			const uint32_t head = omf.add("HEAD");
			omf.set(head, "OMFI:HEAD:ByteOrder", "omfi:Int16", {'I', 'I'});
			omf.set(head, "OMFI:HEAD:Version", "omfi:VersionType", {2, 0});
			omf.references(head, "OMFI:HEAD:Mobs", mobs);
			omf.references(head, "OMFI:HEAD:PrimaryMobs", {composition});
			omf.references(head, "OMFI:HEAD:MediaData", mediaData);
			omf.references(head, "OMFI:HEAD:DefinitionObjects", {sound});
			try
			{
				omf.save(fs::u8path(parameters.at("file").get<std::string>()));
			}
			catch (const omf::Error& error)
			{
				throw CommandError(error.what());
			}
			return {{"tracks", tracks.size()}, {"events", events}};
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

		ProjectModel::addControl(engine,
			{"omfFile.export", 1,
				"Exports audio tracks into an OMF 2.0 file (File > Export > OMF, reference manual pp. 1551-1553): "
				"tracks (default every audio track) in track order, each with what it plays, as clips of the pool "
				"clips' media files. Muted events and what their part doesn't play are left out; where events "
				"overlap, the one that starts later plays. range {start, end} in sample frames (From Left to Right "
				"Locator) exports only that, moved to the file's start. embedMedia (default true, Export All to One "
				"File) puts the WAV and AIFF media files into the OMF file; false (Export Media File References), and "
				"for other formats, the file refers to them by their path. Fades, volume, warping and video aren't "
				"exported. Returns the number of tracks and clips written.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"file", file}, {"tracks", ids}, {"embedMedia", {{"type", "boolean"}}},
							{"range",
								{{"type", "object"}, {"additionalProperties", false},
									{"properties", {{"start", integer}, {"end", integer}}},
									{"required", {"start", "end"}}}}}},
					{"required", {"file"}}},
				{{"type", "object"}, {"properties", {{"tracks", integer}, {"events", integer}}},
					{"required", {"tracks", "events"}}},
				true, false, true},
			[&model](CommandContext& context) { return exportFile(model.project(), context.parameters()); });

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
