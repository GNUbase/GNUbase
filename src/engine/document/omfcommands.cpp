// SPDX-License-Identifier: GPL-3.0-or-later
// OMF import and export (#202): omfFile.tracks lists an OMF file's tracks for the import options, omfFile.import puts
// the clips of its audio tracks on new audio tracks, omfFile.export writes audio tracks into an OMF file. Files are
// read and written on the command thread, like audioFile.import's; the import is one undo step that adds media, clips,
// tracks and events through the same commands a client would send.
#include "engine/document/omfcommands.h"

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/resampler.h"
#include "engine/document/channelformat.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/media/backup.h"
#include "engine/omf/omf.h"
#include "engine/omf/omfwriter.h"
#include "engine/time/timecode.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <string>
#include <tuple>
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

		// Where a media file that isn't embedded is: where the OMF file says, or else next to the OMF file or in the
		// folder "<its name> Media" next to it, where the export's Copy Media puts them, by the name of its path or of
		// the media.
		std::string locate(const omf::Media& media, const fs::path& omfFile)
		{
			std::vector<fs::path> candidates;
			candidates.reserve((media.paths.size() * 3) + 2);
			for (const std::string& path : media.paths)
				candidates.push_back(fs::u8path(path));
			const fs::path folder = omfFile.parent_path();
			for (const fs::path& each : {folder, folder / fs::u8path(omfFile.stem().u8string() + " Media")})
			{
				for (const std::string& path : media.paths)
					candidates.push_back(each / fs::u8path(fileNameOf(path)));
				if (!media.name.empty())
					candidates.push_back(each / fs::u8path(fileNameOf(media.name)));
			}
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
							noteWrittenFile(fs::u8path(mediaPath));
						}
						catch (const std::exception& problem)
						{
							throw CommandError(problem.what());
						}
					}
					else
					{
						mediaPath = locate(media, fs::u8path(path));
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
						const Json event = run("audioEvent.add",
							{{"track", trackId}, {"clip", media.at("clip")}, {"position", at}, {"offset", offset},
								{"length", length}})
											   .at("event")
											   .at("id");
						events.push_back(event);
						// The clip's fades in frames of the media, the fade in first where they don't both fit.
						const int64_t fadeIn = std::clamp<int64_t>(frames(clip.fadeIn, rate), 0, length);
						const int64_t fadeOut = std::clamp<int64_t>(frames(clip.fadeOut, rate), 0, length - fadeIn);
						const auto fade = [](int64_t fadeLength, bool power)
						{ return Json{{"length", fadeLength}, {"shape", power ? "equalPower" : "linear"}}; };
						if (fadeIn > 0 || fadeOut > 0)
							run("audioEvent.setFades",
								{{"event", event}, {"fadeIn", fade(fadeIn, clip.fadeInPower)},
									{"fadeOut", fade(fadeOut, clip.fadeOutPower)}});
					}
				}
				// Import All Media Files: also those no imported clip plays, into the pool.
				if (parameters.value("importAllMedia", false))
					for (size_t index = 0; index < file.media.size(); ++index)
						mediaFor(index);
			}
			catch (...)
			{
				removeFiles(written);
				throw;
			}
			return {{"tracks", std::move(tracks)}, {"media", std::move(mediaIds)}, {"events", std::move(events)}};
		}

		// A media file's header for its media descriptor's Summary: a WAV or RF64 file's chunks up to the samples of
		// its data chunk, an AIFF file's up to those of its SSND chunk. Empty if it isn't such a file or can't be read.
		std::vector<uint8_t> headerOf(const fs::path& path, bool aiff)
		{
			std::ifstream in(path, std::ios::binary);
			std::vector<uint8_t> header;
			const auto read = [&in, &header](size_t size)
			{
				const size_t at = header.size();
				header.resize(at + size);
				return static_cast<bool>(
					in.read(reinterpret_cast<char*>(header.data() + at), static_cast<std::streamsize>(size)));
			};
			if (!read(12))
				return {};
			const std::string form(header.begin(), header.begin() + 4);
			if (aiff ? form != "FORM" : form != "RIFF" && form != "RF64")
				return {};
			const std::string samples = aiff ? "SSND" : "data";
			constexpr size_t limit = size_t{1} << 20;
			while (header.size() < limit && read(8))
			{
				const size_t chunk = header.size() - 8;
				if (std::equal(samples.begin(), samples.end(), header.begin() + static_cast<std::ptrdiff_t>(chunk)))
					return header;
				uint32_t size = 0; // big-endian in AIFF, little-endian in WAV
				for (size_t i = 0; i < 4; ++i)
					size |= uint32_t{header[chunk + (aiff ? 4 + i : 7 - i)]} << (8 * (3 - i));
				if (size >= limit || !read(size + (size & 1U))) // chunks are padded to an even size
					return {};
			}
			return {};
		}

		// The header of a WAV file of a media file's sample rate, channels and sample format, for the Summary of media
		// in another format. Throws CommandError when the media file can't be read.
		std::vector<uint8_t> waveHeaderOf(const MediaFile& media)
		{
			AudioFileInfo info;
			try
			{
				info = AudioFileReader::open(media.path)->info();
			}
			catch (const AudioFileError& error)
			{
				throw CommandError("can't read the media file " + media.path + ": " + error.what());
			}
			const bool floats =
				info.sampleFormat == SampleFormat::Float32 || info.sampleFormat == SampleFormat::Float64;
			const auto bits = static_cast<uint32_t>(bitsOf(info.sampleFormat));
			const auto channels = static_cast<uint32_t>(info.channels);
			const auto rate = static_cast<uint32_t>(std::lround(info.sampleRate));
			std::vector<uint8_t> header;
			const auto id = [&header](const char* text) { header.insert(header.end(), text, text + 4); };
			const auto number = [&header](uint32_t value, size_t size)
			{
				for (size_t i = 0; i < size; ++i)
					header.push_back(static_cast<uint8_t>(value >> (8 * i)));
			};
			id("RIFF");
			number(36, 4); // the size of what follows, without samples
			id("WAVE");
			id("fmt ");
			number(16, 4);
			number(floats ? 3 : 1, 2); // IEEE float or PCM
			number(channels, 2);
			number(rate, 4);
			number(rate * channels * bits / 8, 4); // bytes per second
			number(channels * bits / 8, 2);        // bytes per frame
			number(bits, 2);
			id("data");
			number(0, 4);
			return header;
		}

		// Writes the audio tracks of the project into an OMF 2.0 file: a composition with a track for each, whose
		// clips refer to a master mob for each pool clip, which plays the source mob of its media file. Media are
		// embedded or referenced by their path. mutedLikeDeleted is editing.treatMutedAudioLikeDeleted. The copies
		// of media files that copyMedia makes go into copied, for the caller to remove if the export fails.
		Json exportFile(
			const Project& project, const Json& parameters, bool mutedLikeDeleted, std::vector<std::string>& copied)
		{
			const bool all = !parameters.contains("tracks");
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
			const bool fades = parameters.value("fades", true);
			const bool quantize = parameters.value("quantizeToFrames", false);
			const fs::path file = fs::u8path(parameters.at("file").get<std::string>());
			// Copy Media: the media files the OMF file refers to are copied, by default into a folder next to it.
			fs::path copyFolder;
			if (parameters.value("copyMedia", false))
				copyFolder = parameters.contains("mediaFolder")
					? fs::u8path(parameters.at("mediaFolder").get<std::string>())
					: file.parent_path() / fs::u8path(file.stem().u8string() + " Media");
			std::set<std::string> taken;
			// A frame of the project's frame rate in sample frames, for quantizeToFrames.
			const time::FrameRate frameRate = project.setup.frameRate;
			const double frame = project.sampleRate * (frameRate.pullDown ? 1.001 : 1.0) /
				static_cast<double>(frameRate.framesPerSecond);
			// A mob ID names a mob across files, so each export's are its own: a random major and the mob's number.
			const uint32_t major = std::random_device{}();
			const auto now = static_cast<uint32_t>(std::time(nullptr));

			omf::Writer omf;
			// Media files converted to WAV for embedding, removed when the export ends, whether it succeeds or not.
			struct TemporaryFiles
			{
				std::vector<std::string> paths;
				~TemporaryFiles() { removeFiles(paths); }
			} temporary;
			const fs::path outputFolder = file.parent_path();
			std::set<std::string> convertedNames;
			const uint32_t sound = omf.add("DDEF");
			omf.text(sound, "OMFI:DDEF:DataKindID", "omfi:data:Sound");
			const auto component = [&](const char* type, int64_t length)
			{
				const uint32_t object = omf.add(type);
				omf.reference(object, "OMFI:CPNT:DataKind", sound);
				omf.integer(object, "OMFI:CPNT:Length", length, "omfi:Length32");
				return object;
			};
			// fadeIn and fadeOut count in clip frames, ratio project samples per clip frame.
			const auto clip = [&](uint32_t mob, int64_t offset, int64_t length, const Fade* fadeIn = nullptr,
								  const Fade* fadeOut = nullptr, double ratio = 1.0)
			{
				const uint32_t object = component("SCLP", length);
				omf.uid(object, "OMFI:SCLP:SourceID", major, mob);
				omf.integer(object, "OMFI:SCLP:SourceTrackID", 1);
				omf.integer(object, "OMFI:SCLP:StartTime", offset, "omfi:Position32");
				// Use Fade Curves: OMF knows fades of the amplitude (FadeLinearAmp, 1), which linear, S-curve (-6 dB
				// half way) and exponential fades come closest to, and of the power (FadeLinearPower, 2, -3 dB half
				// way), which logarithmic and equal power fades come closest to. The length counts in the track's edit
				// rate, the project's sample rate.
				const auto fade = [&](const Fade* each, const char* name)
				{
					if (each == nullptr || each->length <= 0)
						return;
					const std::string prefix = std::string("OMFI:SCLP:Fade") + name;
					const bool power = each->shape == FadeShape::Logarithmic || each->shape == FadeShape::EqualPower;
					omf.integer(object, prefix + "Length",
						std::llround(std::min(static_cast<double>(each->length) * ratio, static_cast<double>(length))),
						"omfi:Length32");
					omf.integer(object, prefix + "Type", power ? 2 : 1, "omfi:FadeType", 2);
				};
				fade(fadeIn, "In");
				fade(fadeOut, "Out");
				return object;
			};
			const auto slot = [&](double rate, int64_t track, const std::string& name, uint32_t segment)
			{
				const uint32_t object = omf.add("MSLT");
				const uint32_t description = omf.add("TRKD");
				omf.integer(description, "OMFI:TRKD:Origin", 0, "omfi:Position32");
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
				omf.uid(object, "OMFI:MOBJ:MobID", major, id);
				omf.text(object, "OMFI:MOBJ:Name", name);
				omf.references(object, "OMFI:MOBJ:Slots", slots);
				omf.timeStamp(object, "OMFI:MOBJ:CreationTime", now);
				omf.timeStamp(object, "OMFI:MOBJ:LastModified", now);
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
				// The descriptor's Summary is the media file's own header. Media in other formats than WAV and AIFF
				// can't be embedded as they are: embedded, they are decoded to a WAV file at their sample rate and
				// channels; only referenced, a WAV header of their format describes them.
				std::vector<uint8_t> summary = wave || aiff ? headerOf(path, aiff) : std::vector<uint8_t>{};
				const bool own = !summary.empty();
				const bool asAiff = aiff && own;
				bool embeddable = own;
				fs::path dataPath = path;
				if (!own && embed)
				{
					try
					{
						if (convertedNames.empty())
							convertedNames = takenNames(outputFolder);
						dataPath = createFreeFile(
							outputFolder, fs::u8path(path.filename().u8string() + ".wav"), convertedNames);
						temporary.paths.push_back(dataPath.u8string());
						convertSampleRate(media.path, {dataPath.u8string()}, media.sampleRate);
						summary = headerOf(dataPath, false);
						embeddable = !summary.empty();
					}
					catch (const std::exception& error)
					{
						throw CommandError("can't read the media file " + media.path + ": " + error.what());
					}
				}
				if (!embeddable)
					summary = waveHeaderOf(media);
				const auto [source, id] = mob(
					"SMOB", path.stem().u8string(), {slot(media.sampleRate, 1, "", component("FILL", media.length))});
				const uint32_t description = omf.add(asAiff ? "AIFD" : "WAVD");
				omf.rate(description, "OMFI:MDFL:SampleRate", static_cast<uint32_t>(std::lround(media.sampleRate)));
				omf.integer(description, "OMFI:MDFL:Length", media.length, "omfi:Length32");
				omf.set(description, asAiff ? "OMFI:AIFD:Summary" : "OMFI:WAVD:Summary", "omfi:DataValue",
					std::move(summary));
				omf.reference(source, "OMFI:SMOB:MediaDescription", description);
				const bool embedded = embed && embeddable;
				std::string locatorPath = media.path;
				if (!embedded && !copyFolder.empty())
				{
					try
					{
						fs::create_directories(copyFolder);
						if (taken.empty())
							taken = takenNames(copyFolder);
						const fs::path copy = createFreeFile(copyFolder, path.filename(), taken);
						copied.push_back(copy.u8string());
						fs::copy_file(path, copy, fs::copy_options::overwrite_existing);
						locatorPath = copy.u8string();
					}
					catch (const std::exception& error)
					{
						throw CommandError("can't copy the media file " + media.path + ": " + error.what());
					}
				}
				// Whether the samples are in the OMF file or behind the locator.
				omf.set(description, "OMFI:MDFL:IsOMFI", "omfi:Boolean", {static_cast<uint8_t>(embedded ? 1 : 0)});
				if (embedded)
				{
					const uint32_t data = omf.add(asAiff ? "AIFC" : "WAVE");
					omf.uid(data, "OMFI:MDAT:MobID", major, id);
					omf.setFile(data, asAiff ? "OMFI:AIFC:Data" : "OMFI:WAVE:Data", "omfi:DataValue", dataPath);
					mediaData.push_back(data);
				}
				else
				{
					const bool windows = fs::path::preferred_separator == '\\';
					const uint32_t locator = omf.add(windows ? "DOSL" : "UNXL");
					omf.text(locator, windows ? "OMFI:DOSL:PathName" : "OMFI:UNXL:PathName", locatorPath);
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

			// What each track plays, cut to the range: its events, inside their part if they are in one, which isn't
			// muted. Where events overlap, the one in front (stackKey) plays, as in playback (makePlaylist). A muted
			// event plays nothing: treated as deleted it hides nothing, else it silences what lies behind it.
			struct Piece
			{
				const AudioEvent* event = nullptr;
				time::Samples eventStart = 0; // where the whole event starts
				time::Samples eventEnd = 0;
				double ratio = 1.0; // project samples per clip frame
				time::Samples from = 0;
				time::Samples to = 0;
			};
			struct Plays
			{
				const Piece* piece = nullptr;
				time::Samples from = 0;
				time::Samples to = 0;
			};
			// Where a crossfade plays, it replaces the later event's fade in and the earlier one's fade out
			// (playback.cpp, crossfades), so those aren't written.
			std::set<ObjectId> crossfadedOut;
			for (const auto& [eventId, event] : project.audioEvents)
				if (crossfadeApplies(project, event))
					crossfadedOut.insert(event.crossfade.from);
			std::vector<uint32_t> tracks;
			size_t events = 0;
			for (const ObjectId id : project.trackOrder())
			{
				const Track& track = project.trackById.at(id);
				if (track.type != TrackType::Audio ||
					(!all && std::find(chosen.begin(), chosen.end(), id) == chosen.end()))
					continue;
				std::vector<Piece> pieces;
				for (const auto& [eventId, event] : project.audioEvents)
				{
					if (event.track != id || (event.mute && mutedLikeDeleted))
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
						pieces.push_back({&event, span.start, span.end, span.ratio, from, to});
				}
				// From edge to edge of the pieces, the one in front of those there plays.
				std::sort(pieces.begin(), pieces.end(), [](const Piece& a, const Piece& b) { return a.from < b.from; });
				std::vector<time::Samples> edges;
				for (const Piece& piece : pieces)
				{
					edges.push_back(piece.from);
					edges.push_back(piece.to);
				}
				std::sort(edges.begin(), edges.end());
				edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
				std::set<std::pair<std::tuple<ObjectId, int64_t, ObjectId>, size_t>> there; // by stackKey
				std::vector<Plays> plays;
				size_t next = 0;
				for (size_t e = 0; e + 1 < edges.size(); ++e)
				{
					const time::Samples at = edges[e];
					for (; next < pieces.size() && pieces[next].from == at; ++next)
						there.emplace(stackKey(*pieces[next].event), next);
					// A piece that has ended leaves once it would be in front.
					while (!there.empty() && pieces[std::prev(there.end())->second].to <= at)
						there.erase(std::prev(there.end()));
					if (there.empty())
						continue;
					const Piece& front = pieces[std::prev(there.end())->second];
					if (front.event->mute)
						continue;
					if (!plays.empty() && plays.back().piece == &front && plays.back().to == at)
						plays.back().to = edges[e + 1];
					else
						plays.push_back({&front, at, edges[e + 1]});
				}
				std::vector<uint32_t> components;
				time::Samples at = 0;
				for (const Plays& each : plays)
				{
					const AudioEvent& event = *each.piece->event;
					// Quantize Events to Frames moves the clip to the nearest frame, and cuts off what would then
					// overlap the clip before.
					time::Samples from = each.from;
					time::Samples position = from - start;
					if (quantize)
						position = std::llround(std::round(static_cast<double>(position) / frame) * frame);
					if (position < at)
					{
						from += at - position;
						position = at;
					}
					const time::Samples length = each.to - from;
					if (length <= 0)
						continue;
					if (position > at)
						components.push_back(component("FILL", position - at));
					const int64_t offset = event.offset +
						std::llround(eventFrames(project, event, static_cast<double>(from - each.piece->eventStart)));
					const bool fadeIn = fades && from == each.piece->eventStart && !crossfadeApplies(project, event);
					const bool fadeOut = fades && each.to == each.piece->eventEnd && crossfadedOut.count(event.id) == 0;
					components.push_back(clip(masterOf(project.clips.at(event.clip)), offset, length,
						fadeIn ? &event.fadeIn : nullptr, fadeOut ? &event.fadeOut : nullptr, each.piece->ratio));
					at = position + length;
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
			omf.timeStamp(head, "OMFI:HEAD:LastModified", now);
			omf.set(head, "OMFI:HEAD:Version", "omfi:VersionType", {2, 0});
			omf.references(head, "OMFI:HEAD:Mobs", mobs);
			omf.references(head, "OMFI:HEAD:PrimaryMobs", {composition});
			omf.references(head, "OMFI:HEAD:MediaData", mediaData);
			omf.references(head, "OMFI:HEAD:DefinitionObjects", {sound});
			try
			{
				omf.save(file);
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
				"clips' media files, as playback plays it: what their audio part doesn't play is left out, and where "
				"events overlap the one in front (event.toFront) plays. A muted event plays nothing; with the user "
				"setting editing.treatMutedAudioLikeDeleted off it also silences what lies behind it. An empty tracks "
				"exports no track. range {start, end} in sample frames (From Left to Right "
				"Locator) exports only that, moved to the file's start. embedMedia (default true, Export All to One "
				"File) puts the media files into the OMF file: WAV and AIFF files as they are, media files in other "
				"formats decoded to WAV at their sample rate and channels; false (Export Media File References) "
				"refers to them by their path. copyMedia (default false, Copy Media) "
				"copies the media files the file refers to into mediaFolder (default: the folder <file's name> Media "
				"next to it), under free names, and refers to the copies. fades (default true, Use Fade Curves) "
				"writes the events' fades: linear, S-curve and exponential ones as fades of the amplitude, "
				"logarithmic and equal power ones of the power; an end the export cuts or a crossfade plays has none. "
				"quantizeToFrames (default false) moves each clip to the nearest frame of "
				"the project's frame rate from the file's start, cutting off what would overlap the clip before. A "
				"media file that can't be read or copied is refused. Volume, warping and video aren't exported. "
				"Returns the number of tracks and clips written.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"file", file}, {"tracks", ids}, {"embedMedia", {{"type", "boolean"}}},
							{"copyMedia", {{"type", "boolean"}}}, {"mediaFolder", file},
							{"fades", {{"type", "boolean"}}}, {"quantizeToFrames", {{"type", "boolean"}}},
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
				const bool mutedLikeDeleted =
					context.call("settings.get", {{"key", "editing.treatMutedAudioLikeDeleted"}})
						.at("value")
						.get<bool>();
				std::vector<std::string> copied;
				try
				{
					return exportFile(model.project(), context.parameters(), mutedLikeDeleted, copied);
				}
				catch (...)
				{
					removeFiles(copied);
					throw;
				}
			});

		model.addEdit(engine,
			{"omfFile.import", 1,
				"Imports the audio tracks of an OMF 2.0 file (File > Import > OMF, reference manual pp. 1549-1551): "
				"each becomes a new linear audio track, named as in the file, with an audio event for each of its "
				"clips, at its time from the composition's start plus position (sample frames from the project "
				"start, default 0). tracks chooses them by their index in omfFile.tracks (default: every audio "
				"track). importAllMedia (default false, Import All Media Files) also adds the file's other audio "
				"media files, with a clip each, to the pool. Media files the OMF file contains are written into the "
				"project's media folder (in a "
				"project without a file, into the folder its recordings go to); the others are taken from where the "
				"OMF file says or, failing that, from its folder or its folder <name> Media. The clips' fades become "
				"the events' (of the power: equalPower, else linear). Transitions, volume and video tracks aren't "
				"imported. One undo step. Returns the new tracks, media files and events.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"file", file}, {"position", {{"type", "integer"}, {"minimum", 0}}},
							{"importAllMedia", {{"type", "boolean"}}},
							{"tracks", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}}}}}},
					{"required", {"file"}}},
				{{"type", "object"}, {"properties", {{"tracks", ids}, {"media", ids}, {"events", ids}}},
					{"required", {"tracks", "media", "events"}}},
				false},
			"Import OMF file", [&model, mediaFolder = std::move(mediaFolder)](Project& project, CommandContext& context)
			{ return importFile(model, project, context, mediaFolder()); });
	}
}
