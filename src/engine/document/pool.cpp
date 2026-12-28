// SPDX-License-Identifier: GPL-3.0-or-later
// The pool (#93, docs/features/pool.md): every clip and media file of the project, the folders that organize them,
// and media management. pool.get is a query; the others change the project, so each is one undo step and changes
// nothing if it fails (ProjectModel::add). media.locate and media.conform look through folders and convert files, so
// they run as jobs (#498), which change the project at the end with one command on the command thread, for the
// project that was open when they started only. Steps that consist of other commands run them through m_edits, so
// they emit their events.
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/resampler.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/channelformat.h"
#include "engine/document/document.h"
#include "engine/document/offlineprocessing.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/warp.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "platform/files.h"
#include "platform/text.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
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

		std::string idText(ObjectId id)
		{
			return std::to_string(id);
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		template <typename Map> auto& find(Map& objects, ObjectId id, const char* what)
		{
			const auto found = objects.find(id);
			if (found == objects.end())
				throw CommandError(std::string("no ") + what + " " + idText(id));
			return found->second;
		}

		bool missing(const MediaFile& media)
		{
			std::error_code error;
			return !fs::is_regular_file(fs::u8path(media.path), error);
		}

		// The media files the media parameter names, each once, by id; every one without it.
		std::vector<ObjectId> mediaIds(const Project& project, const Json& parameters)
		{
			std::vector<ObjectId> ids;
			if (!parameters.contains("media"))
			{
				for (const auto& [id, media] : project.media)
					ids.push_back(id);
				return ids;
			}
			for (const Json& id : parameters.at("media"))
				ids.push_back(find(project.media, id.get<ObjectId>(), "media file").id);
			std::sort(ids.begin(), ids.end());
			ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
			return ids;
		}

		void requireFolder(const Project& project, ObjectId folder)
		{
			require(folder == 0 || project.poolFolders.count(folder) != 0, "no pool folder " + idText(folder));
		}

		std::string folderName(const Json& parameters, const std::string& fallback)
		{
			std::string name = parameters.value("name", fallback);
			require(!name.empty(), "name must not be empty");
			return name;
		}

		std::map<ObjectId, int> clipUses(const Project& project)
		{
			std::map<ObjectId, int> uses;
			forEveryAudioEvent(project, [&uses](const AudioEvent& event) { ++uses[event.clip]; });
			forEverySamplerClip(project, [&uses](ObjectId clip) { ++uses[clip]; });
			return uses;
		}

		// Refuses to remove a clip that a sampler track or a drum pad plays.
		void requireNoInstrument(const Project& project, ObjectId id)
		{
			const std::string name = "clip \"" + find(project.clips, id, "clip").name + "\"";
			for (const auto& entry : project.channels)
			{
				const Channel& channel = entry.second; // C++17 lambdas can't capture structured bindings
				forEveryInstrumentClip(channel,
					[&](ObjectId clip)
					{
						require(clip != id,
							name + " is played by " + (channel.sample == id ? "sampler" : "drum") + " track \"" +
								project.trackById.at(channel.track).name + "\"");
					});
			}
		}

		// Refuses to remove a clip that a locked event (or one in a locked part) plays, and without withEvents one that
		// any audio event plays.
		void requireRemovableEvents(const Project& project, ObjectId id, bool withEvents)
		{
			const std::string name = "clip \"" + find(project.clips, id, "clip").name + "\"";
			std::set<ObjectId> lockedParts;
			forEveryEventAndPart(
				project, [](const AudioEvent&, bool) {},
				[&lockedParts](const AudioPart& part, bool)
				{
					if (part.lock)
						lockedParts.insert(part.id);
				},
				[](const MidiPart&, bool) {});
			forEveryAudioEvent(project,
				[&](const AudioEvent& event)
				{
					if (event.clip != id)
						return;
					require(withEvents, name + " is used by events; withEvents removes them too");
					require(!isLocked(project, event) && lockedParts.count(event.part) == 0,
						name + " is used by the locked event " + idText(event.id));
				});
		}

		// Positions in a file's sample frames at the rate a media file had, in frames at the rate it has now.
		struct Rescale
		{
			double ratio = 1.0;
			time::Samples length = 0; // the file's new length

			time::Samples operator()(time::Samples frames) const
			{
				return std::llround(static_cast<double>(frames) * ratio);
			}
		};

		// A fade in and out within length, rescaled.
		void rescaleFades(Fade& in, Fade& out, const Rescale& rescale, time::Samples length)
		{
			in.length = std::min(rescale(in.length), length);
			out.length = std::min(rescale(out.length), length - in.length);
		}

		// Rounding to fewer frames can merge anchors; retain only strictly increasing positions and targets.
		void rescaleMarkers(std::vector<WarpMarker>& markers, const Rescale& rescale)
		{
			WarpMarker before;
			markers.erase(std::remove_if(markers.begin(), markers.end(),
							  [&](WarpMarker& marker)
							  {
								  marker.position = rescale(marker.position);
								  marker.target = rescale(marker.target);
								  if (marker.position <= before.position || marker.target <= before.target ||
									  marker.position >= rescale.length || marker.target >= rescale.length)
									  return true;
								  before = marker;
								  return false;
							  }),
				markers.end());
		}

		void rescaleClip(Clip& clip, const Rescale& rescale)
		{
			rescaleFades(clip.fadeIn, clip.fadeOut, rescale, rescale.length);
			if (clip.snapPoint)
				clip.snapPoint = std::min(rescale(*clip.snapPoint), std::max<time::Samples>(0, rescale.length - 1));
			ClipWarp& warp = clip.warp;
			warp.gridStart = std::min(rescale(warp.gridStart), rescale.length - 1);
			time::Samples before = warp.gridStart;
			warp.beats.erase(std::remove_if(warp.beats.begin(), warp.beats.end(),
								 [&](BeatEdit& beat)
								 {
									 beat.frame = rescale(beat.frame);
									 if (beat.frame <= before || beat.frame >= rescale.length)
										 return true;
									 before = beat.frame;
									 return false;
								 }),
				warp.beats.end());
			rescaleMarkers(warp.markers, rescale);
			if (warp.quantizeOrigin)
			{
				rescaleMarkers(warp.quantizeOrigin->original, rescale);
				rescaleMarkers(warp.quantizeOrigin->quantized, rescale);
			}
			for (time::Samples& frame : warp.created)
				frame = rescale(frame);
			std::sort(warp.created.begin(), warp.created.end());
			warp.created.erase(std::remove_if(warp.created.begin(), warp.created.end(),
								   [&](time::Samples frame) { return frame <= 0 || frame >= rescale.length; }),
				warp.created.end());
			warp.created.erase(std::unique(warp.created.begin(), warp.created.end()), warp.created.end());
			before = -1;
			clip.hitpoints.erase(std::remove_if(clip.hitpoints.begin(), clip.hitpoints.end(),
									 [&](Hitpoint& hitpoint)
									 {
										 hitpoint.position = rescale(hitpoint.position);
										 if (hitpoint.position <= before || hitpoint.position >= rescale.length)
											 return true;
										 before = hitpoint.position;
										 return false;
									 }),
				clip.hitpoints.end());
			clip.hitpointFilter.minimumLength = rescale(clip.hitpointFilter.minimumLength);
			for (ClipPitchSegment& segment : clip.pitchSegments)
			{
				segment.start = rescale(segment.start);
				segment.end = std::min(rescale(segment.end), rescale.length);
			}
			clip.pitchSegments.erase(std::remove_if(clip.pitchSegments.begin(), clip.pitchSegments.end(),
										 [](const ClipPitchSegment& segment) { return segment.start >= segment.end; }),
				clip.pitchSegments.end());
			clip.regions.erase(std::remove_if(clip.regions.begin(), clip.regions.end(),
								   [&](ClipRegion& region)
								   {
									   region.start = rescale(region.start);
									   region.end = std::min(rescale(region.end), rescale.length);
									   return region.start >= region.end;
								   }),
				clip.regions.end());
			std::sort(clip.regions.begin(), clip.regions.end(), [](const ClipRegion& a, const ClipRegion& b)
				{ return a.start != b.start ? a.start < b.start : a.id < b.id; });
		}

		// The processes of a clip whose source file changed: their sections and envelope points are in its frames,
		// scaled without rounding so that a position between two frames stays there.
		void rescaleProcesses(Clip& clip, const Rescale& rescale)
		{
			const auto moved = [&rescale](double frame) { return frame * rescale.ratio; };
			const auto length = static_cast<double>(rescale.length);
			const auto position = [&](OfflinePosition& at)
			{
				at.frame = std::clamp(moved(at.frame), 0.0, length);
				if (at.silence != 0)
					at.offset = std::max(0.0, moved(at.offset));
			};
			for (OfflineProcess& process : clip.processes)
			{
				position(process.start);
				if (process.type == "insertSilence")
					process.end = process.start;
				else
					position(process.end);
				if (process.type == "envelope")
				{
					Json settings = Json::parse(process.settings);
					for (Json& point : settings.at("points"))
					{
						point["position"] =
							frameJson(std::clamp(moved(point.at("position").get<double>()), 0.0, length));
						if (const auto silence = point.find("positionSilence");
							silence != point.end() && silence->is_object() && silence->contains("offset"))
							silence->at("offset") =
								frameJson(std::max(0.0, moved(silence->at("offset").get<double>())));
					}
					process.settings = settings.dump();
				}
			}
		}

		void rescaleRange(time::Samples& offset, time::Samples& length, const Rescale& rescale)
		{
			const time::Samples end = std::min(rescale(offset + length), rescale.length);
			offset = std::min(rescale(offset), rescale.length - 1);
			// A split piece with none of the quantize original must still be removed by Reset Quantize.
			if (length != 0)
				length = std::max<time::Samples>(end - offset, 1);
		}

		// Each saved crossfade can come from a different event than the live one, including in an unchanged file.
		bool rescaleCrossfade(Crossfade& crossfade, const Rescale* rescale, time::Samples length,
			const std::map<ObjectId, const Rescale*>& eventRescales)
		{
			if (rescale != nullptr)
				crossfade.length = std::min((*rescale)(crossfade.length), length);
			const auto from = eventRescales.find(crossfade.from);
			const Rescale* fromRescale = from == eventRescales.end() ? nullptr : from->second;
			if (fromRescale != nullptr)
				crossfade.outLength = std::min((*fromRescale)(crossfade.outLength), fromRescale->length);
			return rescale != nullptr || fromRescale != nullptr;
		}

		bool rescaleTiming(
			EventTiming& timing, const Rescale* rescale, const std::map<ObjectId, const Rescale*>& eventRescales)
		{
			if (rescale != nullptr)
				rescaleRange(timing.offset, timing.length, *rescale);
			return rescaleCrossfade(timing.crossfade, rescale, timing.length, eventRescales);
		}

		void rescaleSliceOrigin(
			SliceOrigin& origin, const AudioEvent& event, const Project& project, const Rescale& rescale)
		{
			if (origin.snapPoint)
				origin.snapPoint = std::min(rescale(*origin.snapPoint), rescale.length - 1);
			// The restored whole event can have more fade room than the first slice that keeps its origin.
			AudioEvent restored;
			restored.clip = event.clip;
			restored.position = origin.timing.position;
			restored.offset = origin.timing.offset;
			restored.length = origin.timing.length;
			const time::Samples room = fadeRoom(project, restored);
			origin.fadeOut.length =
				std::min(rescale(origin.fadeOut.length), room - std::min(event.fadeIn.length, room));
		}

		// After a conform or relink, move clip data and the events that play it to the new file frames and bounds.
		void rescaleUses(Project& project, CommandContext& context, const std::map<ObjectId, Rescale>& rescales)
		{
			const auto rescaleOf = [&project, &rescales](ObjectId clip) -> const Rescale*
			{
				const auto media = rescales.find(project.clips.at(clip).media);
				return media == rescales.end() ? nullptr : &media->second;
			};
			for (auto& [id, clip] : project.clips)
			{
				const Rescale* rescale = rescaleOf(id);
				const auto source = rescales.find(clip.sourceMedia);
				if (rescale != nullptr)
					rescaleClip(clip, *rescale);
				if (source != rescales.end())
					rescaleProcesses(clip, source->second);
				if (rescale != nullptr || source != rescales.end())
					context.emit("clip.changed", {{"clip", toJson(project, clip)}});
			}
			// Crossfades' outLength is in the frames of the event they come from, so read those before changing.
			// Inactive track versions' events play the media too.
			std::map<ObjectId, const Rescale*> eventRescales;
			forEveryAudioEvent(
				project, [&](const AudioEvent& event) { eventRescales[event.id] = rescaleOf(event.clip); });
			forEveryAudioEvent(project,
				[&](AudioEvent& event)
				{
					const Rescale* rescale = eventRescales.at(event.id);
					if (rescale != nullptr)
					{
						rescaleRange(event.offset, event.length, *rescale);
						rescaleFades(event.fadeIn, event.fadeOut, *rescale, fadeRoom(project, event));
						if (event.snapPoint)
							event.snapPoint = (*rescale)(*event.snapPoint);
						for (VolumePoint& point : event.volumeCurve)
							point.position = std::min((*rescale)(point.position), rescale->length);
					}
					bool changed = rescaleCrossfade(event.crossfade, rescale, event.length, eventRescales);
					if (event.quantizeOrigin)
					{
						changed = rescaleTiming(event.quantizeOrigin->original, rescale, eventRescales) || changed;
						changed = rescaleTiming(event.quantizeOrigin->quantized, rescale, eventRescales) || changed;
					}
					if (event.sliceOrigin)
					{
						changed = rescaleTiming(event.sliceOrigin->timing, rescale, eventRescales) || changed;
						if (rescale != nullptr)
							rescaleSliceOrigin(*event.sliceOrigin, event, project, *rescale);
					}
					if (!changed)
						return;
					// Only the active versions' events are the project's.
					const auto inProject = project.audioEvents.find(event.id);
					if (inProject != project.audioEvents.end() && &inProject->second == &event)
						context.emit("audioEvent.changed", {{"event", toJson(event)}});
				});
		}

		// Lets a job announce its progress at most every 50 ms, so that walking a folder with many small folders in
		// it doesn't send an event for each.
		class Throttle
		{
		public:
			// Whether it is time to announce again; the first time it is.
			bool due()
			{
				const auto now = std::chrono::steady_clock::now();
				if (m_started && now - m_last < std::chrono::milliseconds(50))
					return false;
				m_started = true;
				m_last = now;
				return true;
			}

		private:
			bool m_started = false;
			std::chrono::steady_clock::time_point m_last;
		};

		// A missing media file that media.locate looks for, as its job needs it.
		struct Sought
		{
			ObjectId id = 0;
			std::string path;
			double sampleRate = 0.0;
			int channels = 0;
			time::Samples length = 0;
		};

		// The share of media.locate's progress that walking the folder takes; checking the files found takes the rest.
		constexpr double g_walkShare = 0.9;

		// The files in folder and the folders inside it with one of names, by their names with ASCII letters in lower
		// case (names are in lower case too), so that a whole drive doesn't fill the memory. Stops between entries when
		// the job is cancelled. Its progress is measured in the folder's own entries, and it says which folder it looks
		// in.
		std::multimap<std::string, fs::path> filesInside(
			const fs::path& folder, const std::set<std::string>& names, JobContext& job)
		{
			constexpr auto options = fs::directory_options::skip_permission_denied;
			std::error_code error;
			size_t entries = 0;
			for (auto entry = fs::directory_iterator(folder, options, error);
				!error && entry != fs::directory_iterator(); entry.increment(error))
				++entries;
			std::multimap<std::string, fs::path> files;
			size_t begun = 0; // of the folder's own entries
			Throttle throttle;
			for (auto entry = fs::recursive_directory_iterator(folder, options, error);
				!error && entry != fs::recursive_directory_iterator(); entry.increment(error))
			{
				job.checkCancelled();
				if (entry.depth() == 0)
					++begun;
				std::error_code ignored; // a file that can't be looked at isn't one to relink
				if (std::string name = text::asciiLower(entry->path().filename().u8string());
					names.count(name) != 0 && entry->is_regular_file(ignored))
					files.emplace(std::move(name), entry->path());
				if (throttle.due())
				{
					const auto done = static_cast<double>(std::max<size_t>(begun, 1) - 1);
					job.progress(g_walkShare * std::min(1.0, done / static_cast<double>(std::max<size_t>(entries, 1))),
						entry->path().parent_path().u8string());
				}
			}
			return files;
		}

		// media.locate's job: looks for the media files in folder, then relinks the ones found with media.relink in a
		// transaction, one undo step for project, the project open when it started. It skips media files relinked or
		// removed meanwhile, and files found that changed or went since.
		Json locateFiles(const std::vector<Sought>& sought, const fs::path& folder, uint64_t project, JobContext& job)
		{
			std::set<std::string> names;
			for (const Sought& media : sought)
				names.insert(text::asciiLower(fs::u8path(media.path).filename().u8string()));
			const std::multimap<std::string, fs::path> files =
				sought.empty() ? std::multimap<std::string, fs::path>() : filesInside(folder, names, job);
			Json relink = Json::array();
			Json missing = Json::array();
			std::vector<ObjectId> found;
			for (size_t i = 0; i < sought.size(); ++i)
			{
				job.checkCancelled();
				const Sought& media = sought[i];
				const std::string name = fs::u8path(media.path).filename().u8string();
				job.progress(
					g_walkShare + ((1.0 - g_walkShare) * static_cast<double>(i) / static_cast<double>(sought.size())),
					name);
				const auto [first, last] = files.equal_range(text::asciiLower(name));
				std::vector<fs::path> candidates;
				for (auto file = first; file != last; ++file)
					candidates.push_back(file->second);
				// The same spelling first, so it wins between files equally close in length.
				std::stable_partition(candidates.begin(), candidates.end(),
					[&name](const fs::path& path) { return path.filename().u8string() == name; });
				// A file of another length would leave events pointing past its end. But a length that another
				// application's project.xml gave for a file missing at load is its duration times the sample rate,
				// off by the duration's rounding: a file within a millisecond fits, the closest one first.
				const auto slack = static_cast<time::Samples>(std::ceil(media.sampleRate / 1000.0));
				const fs::path* fits = nullptr;
				time::Samples frames = 0;
				for (const fs::path& candidate : candidates)
				{
					AudioFileInfo info;
					try
					{
						info = AudioFileReader::open(candidate.u8string())->info();
					}
					catch (const AudioFileError&)
					{
						continue; // a file that can't be read doesn't fit
					}
					const time::Samples off = std::abs(info.frames - media.length);
					if (info.sampleRate == media.sampleRate && info.channels == media.channels && off <= slack &&
						(fits == nullptr || off < std::abs(frames - media.length)))
					{
						fits = &candidate;
						frames = info.frames;
					}
					if (off == 0 && fits == &candidate)
						break;
				}
				if (fits == nullptr)
				{
					missing.push_back(media.id);
					continue;
				}
				// Used where it is: an export made before the last save is no new file.
				forgetOlderWrittenFile(*fits);
				relink.push_back(
					{{"media", media.id}, {"path", fits->u8string()}, {"from", media.path}, {"length", frames}});
				found.push_back(media.id);
			}

			job.checkCancelled();
			std::set<ObjectId> skipped;
			if (!relink.empty() && !projectStillOpen(job, project))
			{
				skipped.insert(found.begin(), found.end());
			}
			else if (!relink.empty())
			{
				const Json command = {
					{"command", "media.relink"}, {"parameters", {{"files", relink}, {"project", project}}}};
				const Json result = job.command("history.transaction",
					{{"description", "Locate missing files"}, {"commands", Json::array({command})}});
				for (const Json& media : result.at("results").at(0).at("skipped"))
					skipped.insert(media.get<ObjectId>());
			}
			Json relinked = Json::array();
			Json changed = Json::array();
			for (const ObjectId id : found)
				(skipped.count(id) != 0 ? changed : relinked).push_back(id);
			return Json{
				{"relinked", std::move(relinked)}, {"missing", std::move(missing)}, {"changed", std::move(changed)}};
		}

		// A media file that media.conform converts, as its job needs it.
		struct Conversion
		{
			ObjectId id = 0;
			std::string path;
			double sampleRate = 0.0;
			time::Samples length = 0;
		};

		// The media files that media.conform converts: the ones the media parameter names, each once, or every one
		// that isn't missing; those at the project's sample rate, silent video files and files that a video event
		// plays (whose picture a WAV file would lose) are left out. A media file given that is missing is refused.
		std::vector<Conversion> conversionsOf(const Project& project, const Json& parameters)
		{
			// Each media file once: a second pass would convert the converted file and lose the first ratio.
			const bool given = parameters.contains("media");
			std::vector<Conversion> files;
			for (const ObjectId id : mediaIds(project, parameters))
			{
				const MediaFile& media = project.media.at(id);
				const bool playsVideo = std::any_of(project.videoEvents.begin(), project.videoEvents.end(),
					[id](const auto& entry) { return entry.second.media == id; });
				if (media.sampleRate == project.sampleRate || media.channels == 0 || playsVideo)
					continue;
				if (missing(media))
				{
					require(!given, "media file " + idText(id) + " is missing: " + media.path);
					continue;
				}
				files.push_back({id, media.path, media.sampleRate, media.length});
			}
			return files;
		}

		// media.relinkResampled; openedProject is the open project's ProjectModel::openedRevision.
		Json relinkResampled(Project& project, CommandContext& context, uint64_t openedProject)
		{
			const Json& parameters = context.parameters();
			// Each media file once, whether its entry applies or not: a second one would rescale what the first did.
			std::set<ObjectId> given;
			for (const Json& entry : parameters.at("files"))
			{
				const auto id = entry.at("media").get<ObjectId>();
				require(given.insert(id).second, "media file " + idText(id) + " is given twice");
			}
			// Files conformed for another project, or to another project sample rate than the project's now, don't
			// conform it.
			const bool otherProject =
				parameters.contains("project") && parameters.at("project").get<uint64_t>() != openedProject;
			const bool rateChanged = parameters.contains("projectSampleRate") &&
				parameters.at("projectSampleRate").get<double>() != project.sampleRate;
			std::map<ObjectId, Rescale> rescales;
			Json relinked = Json::array();
			Json skipped = Json::array();
			for (const Json& entry : parameters.at("files"))
			{
				const auto id = entry.at("media").get<ObjectId>();
				const auto path = entry.at("path").get<std::string>();
				const auto found = project.media.find(id);
				if (otherProject || rateChanged)
				{
					skipped.push_back(id);
					continue;
				}
				if (entry.contains("from") &&
					(found == project.media.end() || found->second.path != entry.at("from").get<std::string>()))
				{
					skipped.push_back(id);
					continue;
				}
				MediaFile& media = find(project.media, id, "media file");
				if (entry.contains("fromSampleRate") && media.sampleRate != entry.at("fromSampleRate").get<double>())
				{
					skipped.push_back(id);
					continue;
				}
				AudioFileInfo info;
				try
				{
					info = AudioFileReader::open(path)->info();
				}
				catch (const AudioFileError& error)
				{
					throw CommandError(error.what());
				}
				require(info.channels == media.channels,
					path + " has " + std::to_string(info.channels) + " channels, media file " + idText(id) + " " +
						std::to_string(media.channels));
				require(info.frames > 0, path + " has no sample frames");
				rescales[id] = {info.sampleRate / media.sampleRate, info.frames};
				media.path = path;
				media.sampleRate = info.sampleRate;
				media.length = info.frames;
				context.emit("media.changed", {{"media", toJson(media)}});
				relinked.push_back(id);
			}
			rescaleUses(project, context, rescales);
			requireProcessedSourcesMatch(project);
			return Json{{"relinked", std::move(relinked)}, {"skipped", std::move(skipped)}};
		}

		// Where media.conform's job writes and how it changes the project.
		struct ConformTarget
		{
			fs::path folder;
			double sampleRate = 0.0; // the project's when it started
			uint64_t project = 0;    // the project open when it started (ProjectModel::openedRevision)
			std::string merge;       // the merge key of its undo step, or empty
		};

		// media.conform's job: writes each file at the target's sample rate into its folder, then points the media at
		// the new files with media.relinkResampled in a transaction, one undo step for the target's project that skips
		// media files changed meanwhile, and all of them if the project's sample rate changed. Removes the files it
		// wrote if it fails or is cancelled before, and afterwards the ones of media files skipped. The media folder
		// stays, since other writers may use it too.
		Json conformFiles(const std::vector<Conversion>& files, const ConformTarget& target, JobContext& job)
		{
			const fs::path& folder = target.folder;
			const double sampleRate = target.sampleRate;
			if (files.empty())
				return Json{{"media", Json::array()}, {"changed", Json::array()}};
			std::vector<std::string> written;
			Json result;
			try
			{
				std::error_code error;
				fs::create_directories(folder, error);
				if (error)
					throw std::runtime_error("can't create " + folder.u8string() + ": " + error.message());
				// Progress in sample frames read.
				double total = 0.0;
				for (const Conversion& file : files)
					total += static_cast<double>(std::max<time::Samples>(file.length, 1));
				double done = 0.0;
				Json relink = Json::array();
				std::set<std::string> taken = takenNames(folder);
				for (const Conversion& file : files)
				{
					job.checkCancelled();
					const fs::path source = fs::u8path(file.path);
					const std::string detail = source.filename().u8string();
					const auto frames = static_cast<double>(std::max<time::Samples>(file.length, 1));
					job.progress(done / total, detail);
					const std::string path =
						createFreeFile(folder, fs::u8path(source.stem().u8string() + ".wav"), taken).u8string();
					written.push_back(path);
					convertSampleRate(file.path, {path}, sampleRate,
						[&job, &detail, done, frames, total](double fraction)
						{
							job.checkCancelled();
							job.progress((done + (fraction * frames)) / total, detail);
						});
					done += frames;
					relink.push_back(
						{{"media", file.id}, {"path", path}, {"from", file.path}, {"fromSampleRate", file.sampleRate}});
				}
				job.checkCancelled();
				if (projectStillOpen(job, target.project))
				{
					Json transaction = {{"description", "Conform files"},
						{"commands",
							Json::array({{{"command", "media.relinkResampled"},
								{"parameters",
									{{"files", std::move(relink)}, {"projectSampleRate", sampleRate},
										{"project", target.project}}}}})}};
					if (!target.merge.empty())
						transaction["merge"] = target.merge;
					result = job.command("history.transaction", transaction).at("results").at(0);
				}
				else
				{
					Json ids = Json::array();
					for (const Conversion& file : files)
						ids.push_back(file.id);
					result = Json{{"relinked", Json::array()}, {"skipped", std::move(ids)}};
				}
			}
			catch (...)
			{
				removeFiles(written);
				throw;
			}

			std::set<ObjectId> skipped;
			for (const Json& media : result.at("skipped"))
				skipped.insert(media.get<ObjectId>());
			Json conformed = Json::array();
			Json changed = Json::array();
			std::vector<std::string> unused;
			for (size_t i = 0; i < files.size(); ++i)
			{
				if (skipped.count(files[i].id) == 0)
				{
					conformed.push_back(files[i].id);
					continue;
				}
				changed.push_back(files[i].id);
				unused.push_back(written[i]);
			}
			removeFiles(unused);
			return Json{{"media", std::move(conformed)}, {"changed", std::move(changed)}};
		}

		// The files of the folders that loads extract media files into that neither the project, nor a step of its
		// undo history, nor its project file uses (media.cleanup, #1827): the project's media folder next to its file
		// and the track presets' in the settings folder. A peak file goes with its audio file; temporary ones are the
		// peak worker's. Each file comes with its audio file: itself, or the audio file of a peak file.
		std::vector<std::pair<fs::path, fs::path>> unusedFiles(const Project& project, const History& history,
			const std::string& projectFile, const fs::path& settingsDirectory)
		{
			std::set<files::FileIdentity> used;
			// The project's paths may be relative to the working folder, as media.add and loads take them.
			const auto use = [&used](const std::string& path)
			{
				if (const auto identity = files::fileIdentity(fs::u8path(path)))
					used.insert(*identity);
			};
			const auto useTrack = [&use](const Track& track)
			{
				if (track.frozen)
					use(track.frozen->path);
				if (!track.picture.empty())
					use(track.picture);
			};
			for (const auto& [id, media] : project.media)
				use(media.path);
			for (const auto& [id, track] : project.trackById)
				useTrack(track);
			for (const HistoryStep& step : history.steps())
			{
				for (const ObjectChange<MediaFile>& change : step.change.media)
					for (const std::optional<MediaFile>* media : {&change.before, &change.after})
						if (media->has_value())
							use((*media)->path);
				for (const ObjectChange<Track>& change : step.change.tracks)
					for (const std::optional<Track>* track : {&change.before, &change.after})
						if (track->has_value())
							useTrack(**track);
			}
			// The project file, its other versions and the templates may refer to files they don't embed
			// (project.saveTemplate never embeds). One that can't be read keeps every file.
			std::vector<fs::path> projectFiles;
			const auto endsWith = [](const std::string& name, const std::string& end)
			{ return name.size() > end.size() && name.compare(name.size() - end.size(), end.size(), end) == 0; };
			std::vector<fs::path> folders;
			std::error_code error;
			if (!projectFile.empty())
			{
				const fs::path file = fs::u8path(projectFile);
				folders.push_back(extractedMediaFolderFor(file));
				projectFiles = projectFilesIn(file.parent_path());
				if (fs::exists(file, error) || error)
					projectFiles.push_back(file); // whatever its extension is
			}
			if (!settingsDirectory.empty())
			{
				for (const fs::directory_entry& entry :
					fs::directory_iterator(settingsDirectory / "Project Templates", error))
				{
					if (entry.path().extension() == ".dawproject" && entry.is_regular_file(error))
						projectFiles.push_back(entry.path());
				}
				for (const fs::directory_entry& entry :
					fs::directory_iterator(settingsDirectory / "Track Presets", error))
				{
					if (entry.is_directory(error) && endsWith(entry.path().filename().u8string(), " media"))
						folders.push_back(entry.path());
				}
			}
			for (const files::FileIdentity& file : filesReferredBy(projectFiles))
				used.insert(file);
			std::vector<std::pair<fs::path, fs::path>> unused;
			for (const fs::path& folder : folders)
				for (const fs::directory_entry& entry : fs::recursive_directory_iterator(folder, error))
				{
					if (!entry.is_regular_file(error))
						continue;
					std::string name = entry.path().filename().u8string();
					if (name.find(".gbpeaks.") != std::string::npos)
						continue;
					if (endsWith(name, ".gbpeaks"))
						name.resize(name.size() - std::string(".gbpeaks").size());
					fs::path audio = entry.path().parent_path() / fs::u8path(name);
					const auto identity = files::fileIdentity(audio);
					if (!identity || used.count(*identity) == 0)
						unused.emplace_back(entry.path(), std::move(audio));
				}
			std::sort(unused.begin(), unused.end());
			return unused;
		}
	}

	std::set<files::FileIdentity> filesReferredBy(const std::vector<fs::path>& projectFiles)
	{
		std::set<files::FileIdentity> referred;
		const auto use = [&referred](const std::string& path)
		{
			// Read without extracting, an embedded file is its entry's name inside the project file, a relative path.
			const fs::path file = fs::u8path(path);
			if (file.empty() || file.is_relative())
				return;
			if (const auto identity = files::fileIdentity(file))
				referred.insert(*identity);
		};
		for (const fs::path& file : projectFiles)
		{
			try
			{
				const Project project = loadDawProject(file.u8string(), {}, false);
				for (const auto& [id, media] : project.media)
					use(media.path);
				for (const auto& [id, track] : project.trackById)
				{
					if (track.frozen)
						use(track.frozen->path);
					use(track.picture);
				}
			}
			catch (const std::exception& failure)
			{
				throw CommandError("can't tell which files " + file.u8string() + " uses: " + failure.what());
			}
		}
		return referred;
	}

	std::vector<fs::path> projectFilesIn(const fs::path& folder)
	{
		std::vector<fs::path> projectFiles;
		std::error_code error;
		for (const auto& [in, extension] : {std::pair{folder, ".dawproject"}, std::pair{folder / "Auto Saves", ".bak"}})
			for (const fs::directory_entry& entry : fs::directory_iterator(in, error))
				if (foldedName(entry.path().extension()) == extension && entry.is_regular_file(error))
					projectFiles.push_back(entry.path());
		return projectFiles;
	}

	void trimUsesToMedia(Project& project, CommandContext& context, const std::set<ObjectId>& media)
	{
		std::map<ObjectId, Rescale> rescales;
		for (const ObjectId id : media)
			rescales[id] = {1.0, project.media.at(id).length};
		if (!rescales.empty())
			rescaleUses(project, context, rescales);
	}

	void requireProcessedSourcesMatch(const Project& project)
	{
		for (const auto& [id, clip] : project.clips)
		{
			if (clip.processes.empty() || clip.sourceMedia == 0)
				continue;
			const auto source = project.media.find(clip.sourceMedia);
			const auto media = project.media.find(clip.media);
			require(source != project.media.end() && media != project.media.end(),
				"clip " + idText(id) + " has offline processing without its source and rendered media files");
			const OfflineMediaMap referenced = offlineMedia(project, clip.processes);
			require(OfflineFrames(clip.processes, source->second.length, source->second.sampleRate, &referenced)
						.fits(media->second.length),
				"media file " + idText(clip.sourceMedia) + " is the source of processed clip " + idText(id) +
					" and must be as long as before, as its rendered media file " + idText(clip.media) + " is");
			require(source->second.sampleRate == media->second.sampleRate,
				"media file " + idText(clip.sourceMedia) + " is the source of processed clip " + idText(id) +
					" and must have the same sample rate as its rendered media file " + idText(clip.media));
		}
	}

	Json ProjectModel::insertClips(Project& project, CommandContext& context)
	{
		const Json& parameters = context.parameters();
		const auto clips = parameters.at("clips").get<std::vector<ObjectId>>();
		require(!clips.empty(), "clips must not be empty");
		const ObjectId givenTrack = parameters.value("track", ObjectId{0});
		if (givenTrack != 0)
		{
			const Track& track = find(project.trackById, givenTrack, "track");
			require(track.type == TrackType::Audio, "track " + std::to_string(givenTrack) + " isn't an audio track");
		}
		const int lane = parameters.value("lane", 0);
		require(givenTrack != 0 || lane == 0, "lane needs a track");
		const time::Samples position = parameters.contains("position")
			? parameters.at("position").get<time::Samples>()
			: context.call("transport.get").at("position").get<time::Samples>();
		require(position >= 0, "position must not be negative");
		const auto run = [this, &project, &context](const char* command, const Json& commandParameters)
		{ return runEdit(command, project, commandParameters, context); };

		Json tracks = Json::array();
		Json events = Json::array();
		if (parameters.contains("replace"))
		{
			require(clips.size() == 1, "replace needs one clip");
			const ObjectId eventId = parameters.at("replace").get<ObjectId>();
			const AudioEvent& existing = find(project.audioEvents, eventId, "audio event");
			const Clip& clip = find(project.clips, clips.front(), "clip");
			const MediaFile& media = project.media.at(clip.media);
			require(media.length > 0, "clip " + std::to_string(clip.id) + " has no sample frames");
			const time::Samples offset = existing.offset < media.length ? existing.offset : 0;
			const time::Samples length = std::min(existing.length, media.length - offset);
			require(length > 0, "the new clip is too short for the event");
			run("audioEvent.set", {{"event", eventId}, {"clip", clip.id}, {"offset", offset}, {"length", length}});
			events.push_back(eventId);
			return {{"tracks", std::move(tracks)}, {"events", std::move(events)}};
		}

		const bool oneTrack = parameters.value("oneTrack", false);
		const auto newAudioTrack = [&](const Clip& clip, const MediaFile& media)
		{
			Json trackParameters = {{"type", "audio"}, {"name", clip.name}};
			if (media.channels > 0 && media.channels <= g_maxFormatChannels)
				trackParameters["channels"] = media.channels;
			const ObjectId id = run("track.add", trackParameters).at("track").at("id").get<ObjectId>();
			tracks.push_back(id);
			return id;
		};
		const auto alignedPosition = [&](const Clip& clip, const MediaFile& media, const Track& track)
		{
			if (!clip.snapPoint || *clip.snapPoint == 0)
				return time::rebase(
					{time::TimeBase::Linear, position}, track.timeBase, project.tempo, project.sampleRate);
			if (warped(clip) && clip.warp.musical)
			{
				const time::Ticks insertTicks = project.tempo.toTicks(position, project.sampleRate);
				const double deltaBeats = clip.warp.stretch *
					(definitionBeatAt(project, clip, static_cast<double>(*clip.snapPoint)) -
						definitionBeatAt(project, clip, 0.0));
				const time::Ticks startTicks = std::max<time::Ticks>(
					0, insertTicks - std::llround(deltaBeats * static_cast<double>(time::g_ticksPerQuarter)));
				if (track.timeBase == time::TimeBase::Musical)
					return time::Position{time::TimeBase::Musical, startTicks};
				return time::Position{time::TimeBase::Linear, project.tempo.toSamples(startTicks, project.sampleRate)};
			}
			double offset = static_cast<double>(*clip.snapPoint) * project.sampleRate / media.sampleRate;
			if (warped(clip))
			{
				AudioEvent sample;
				sample.clip = clip.id;
				sample.offset = 0;
				sample.length = media.length;
				sample.position = {time::TimeBase::Linear, 0};
				offset = eventSamples(project, sample, static_cast<double>(*clip.snapPoint)) -
					eventSamples(project, sample, 0.0);
			}
			const time::Samples start = std::max<time::Samples>(0, position - std::llround(offset));
			return time::rebase({time::TimeBase::Linear, start}, track.timeBase, project.tempo, project.sampleRate);
		};

		ObjectId sharedTrack = givenTrack;
		// Where the clip before ended in project samples, as audioFile.import places files on one track.
		std::optional<time::Samples> next;
		for (size_t i = 0; i < clips.size(); ++i)
		{
			const Clip& clip = find(project.clips, clips[i], "clip");
			const MediaFile& media = project.media.at(clip.media);
			require(media.length > 0, "clip " + std::to_string(clip.id) + " has no sample frames");
			ObjectId target = 0;
			bool onGiven = false;
			if (oneTrack)
			{
				if (sharedTrack == 0)
					sharedTrack = newAudioTrack(clip, media);
				target = sharedTrack;
				onGiven = givenTrack != 0;
			}
			else if (i == 0 && givenTrack != 0)
			{
				target = givenTrack;
				onGiven = true;
			}
			else
			{
				target = newAudioTrack(clip, media);
			}
			const Track& targetTrack = project.trackById.at(target);
			// Only the first clip's snap point lands on position; the next ones follow on the same track.
			const time::Position at = oneTrack && next
				? time::rebase({time::TimeBase::Linear, *next}, targetTrack.timeBase, project.tempo, project.sampleRate)
				: alignedPosition(clip, media, targetTrack);
			Json eventParameters = {{"track", target}, {"clip", clip.id}, {"position", at.value}};
			if (onGiven && lane > 0)
				eventParameters["lane"] = lane;
			if (clip.snapPoint)
				eventParameters["snapPoint"] = *clip.snapPoint;
			const Json added = run("audioEvent.add", eventParameters).at("event");
			events.push_back(added.at("id"));
			if (oneTrack)
				next = eventSpan(project, project.audioEvents.at(added.at("id").get<ObjectId>())).end;
		}
		return {{"tracks", std::move(tracks)}, {"events", std::move(events)}};
	}

	void ProjectModel::registerPoolCommands(Engine& engine, Jobs& jobs)
	{
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		const Json boolean = {{"type", "boolean"}};
		const Json string = {{"type", "string"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		const Json strings = {{"type", "array"}, {"items", string}};
		const auto result = [](const std::vector<std::string>& names)
		{
			Json properties = Json::object();
			for (const std::string& name : names)
				properties[name] = {{"type", "object"}};
			return Json{{"type", "object"}, {"properties", properties}, {"required", names}};
		};

		const Json folderSchema = objectSchema({{"id", integer}, {"name", string}, {"parent", integer}});
		const Json nullableInteger = {{"type", {"integer", "null"}}};
		const Json clipSchema = objectSchema({{"id", integer}, {"name", string}, {"folder", integer},
			{"media", integer}, {"used", integer}, {"path", string}, {"sampleRate", number}, {"channels", integer},
			{"length", integer}, {"missing", boolean}, {"external", boolean}, {"trash", boolean}, {"rootKey", string},
			{"audioEvents", integer}, {"rootKeysDiffer", boolean}, {"snapPoint", nullableInteger}});
		add(engine,
			{"pool.get", 1,
				"The pool (reference manual pp. 739-744): its folders, and every clip with the folder it is in, the "
				"number of audio events and sampler tracks that use it (used), its media file's path, sample rate, "
				"channel count and length in sample frames, whether the file is missing and whether it is external, "
				"outside the project folder (every file of a project that has none yet), and whether it is in the "
				"pool's Trash folder (trash, see pool.trash). The totals of the info "
				"line: audioFiles, usedFiles (media files that an event plays), missingFiles, externalFiles and "
				"totalSize, the bytes of the files on disk; and missingExternalFiles, how many of the external files "
				"are missing, which Prepare Archive can't copy. missingMedia has the ids of the media files that are "
				"missing, also those no clip uses. A clip's rootKey is the root key its audio events "
				"share (the Key column, p. 417), \"\" when they have none or differ, which rootKeysDiffer tells "
				"apart; audioEvents counts the audio events that play it, those of inactive track versions too, "
				"which clip.set rootKey sets. snapPoint is where in the clip (its sample frames) it snaps when "
				"inserted (reference manual p. 627), or null for its start.",
				objectSchema({}),
				objectSchema({{"folders", {{"type", "array"}, {"items", folderSchema}}},
								 {"clips", {{"type", "array"}, {"items", clipSchema}}}, {"audioFiles", integer},
								 {"usedFiles", integer}, {"missingFiles", integer}, {"externalFiles", integer},
								 {"totalSize", integer}, {"missingExternalFiles", integer}, {"missingMedia", ids}},
					{"folders", "clips", "audioFiles", "usedFiles", "missingFiles", "externalFiles", "totalSize",
						"missingExternalFiles", "missingMedia"}),
				true},
			[this](Project& project, CommandContext&)
			{
				const fs::path projectFolder = this->projectFolder();
				const auto external = [&projectFolder](const MediaFile& media)
				{ return projectFolder.empty() || !isInside(media.path, projectFolder); };
				// Each media file is looked at on disk once, for whether it is there and its size, not once per clip
				// and again per file: the panel asks after every edit.
				std::set<ObjectId> missingMedia;
				int externalFiles = 0;
				int missingExternalFiles = 0;
				std::uintmax_t totalSize = 0;
				for (const auto& [id, media] : project.media)
				{
					std::error_code error;
					const fs::directory_entry entry(fs::u8path(media.path), error);
					if (error || !entry.is_regular_file(error))
						missingMedia.insert(id);
					else if (const std::uintmax_t size = entry.file_size(error); !error)
						totalSize += size;
					if (external(media))
					{
						++externalFiles;
						if (missingMedia.count(id) != 0)
							++missingExternalFiles;
					}
				}
				const std::map<ObjectId, int> uses = clipUses(project);
				// The root key a clip's audio events share, whether they differ, and how many there are.
				struct Keys
				{
					int key = -1;
					bool differ = false;
					int events = 0;
				};
				std::map<ObjectId, Keys> keys;
				forEveryAudioEvent(project,
					[&keys](const AudioEvent& event)
					{
						Keys& clip = keys[event.clip];
						if (clip.events++ == 0)
							clip.key = event.rootKey;
						else if (clip.key != event.rootKey)
							clip.differ = true;
					});
				std::set<ObjectId> usedMedia;
				Json clips = Json::array();
				for (const auto& [id, clip] : project.clips)
				{
					const MediaFile& media = project.media.at(clip.media);
					const auto used = uses.find(id);
					const int count = used == uses.end() ? 0 : used->second;
					const auto keyed = keys.find(id);
					const Keys found = keyed == keys.end() ? Keys{} : keyed->second;
					if (count > 0)
					{
						usedMedia.insert(clip.media);
						if (clip.sourceMedia != 0)
							usedMedia.insert(clip.sourceMedia);
						for (const ObjectId mediaId : offlineMediaIds(clip.processes))
							usedMedia.insert(mediaId);
					}
					clips.push_back({{"id", id}, {"name", clip.name}, {"folder", clip.folder}, {"media", clip.media},
						{"used", count}, {"path", media.path}, {"sampleRate", media.sampleRate},
						{"channels", media.channels}, {"length", media.length},
						{"missing", missingMedia.count(clip.media) != 0}, {"external", external(media)},
						{"trash", clip.trash}, {"rootKey", rootKeyName(found.differ ? -1 : found.key)},
						{"audioEvents", found.events}, {"rootKeysDiffer", found.differ},
						{"snapPoint", clip.snapPoint ? Json(*clip.snapPoint) : Json(nullptr)}});
				}
				for (const auto& [id, event] : project.videoEvents)
					usedMedia.insert(event.media);
				Json folders = Json::array();
				for (const auto& [id, folder] : project.poolFolders)
					folders.push_back(toJson(folder));
				return Json{{"folders", std::move(folders)}, {"clips", std::move(clips)},
					{"audioFiles", project.media.size()}, {"usedFiles", usedMedia.size()},
					{"missingFiles", missingMedia.size()}, {"externalFiles", externalFiles}, {"totalSize", totalSize},
					{"missingExternalFiles", missingExternalFiles}, {"missingMedia", missingMedia}};
			});

		add(engine,
			{"poolFolder.add", 1,
				"Adds a pool folder (reference manual p. 757), named name (default New Folder), in the folder parent "
				"(default 0, the pool's Audio folder). Folders only organize the pool; files stay where they are.",
				objectSchema({{"name", string}, {"parent", integer}}), result({"folder"}), false},
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				PoolFolder folder;
				folder.name = folderName(parameters, "New Folder");
				folder.parent = parameters.value("parent", ObjectId{0});
				requireFolder(project, folder.parent);
				folder.id = project.newId();
				project.poolFolders[folder.id] = folder;
				Json added = {{"folder", toJson(folder)}};
				context.emit("poolFolder.added", added);
				return added;
			});
		add(engine,
			{"poolFolder.set", 1,
				"Renames a pool folder or moves it into another one (parent; 0 is the pool's Audio folder), but not "
				"into itself or a folder inside it.",
				objectSchema({{"folder", integer}, {"name", string}, {"parent", integer}}, {"folder"}),
				result({"folder"}), false},
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto id = parameters.at("folder").get<ObjectId>();
				PoolFolder& folder = find(project.poolFolders, id, "pool folder");
				folder.name = folderName(parameters, folder.name);
				const ObjectId parent = parameters.value("parent", folder.parent);
				requireFolder(project, parent);
				require(
					poolFolderOutside(project, parent, id), "can't move pool folder " + idText(id) + " inside itself");
				folder.parent = parent;
				Json changed = {{"folder", toJson(folder)}};
				context.emit("poolFolder.changed", changed);
				return changed;
			});
		add(engine,
			{"poolFolder.remove", 1, "Removes a pool folder; the clips and folders in it go into its parent folder.",
				objectSchema({{"folder", integer}}, {"folder"}), objectSchema({}), false},
			[](Project& project, CommandContext& context)
			{
				const auto id = context.parameters().at("folder").get<ObjectId>();
				const ObjectId parent = find(project.poolFolders, id, "pool folder").parent;
				for (auto& [otherId, folder] : project.poolFolders)
					if (folder.parent == id)
					{
						folder.parent = parent;
						context.emit("poolFolder.changed", {{"folder", toJson(folder)}});
					}
				for (auto& [clipId, clip] : project.clips)
					if (clip.folder == id)
					{
						clip.folder = parent;
						context.emit("clip.changed", {{"clip", toJson(project, clip)}});
					}
				project.poolFolders.erase(id);
				context.emit("poolFolder.removed", {{"folder", id}});
				return Json::object();
			});
		add(engine,
			{"clip.set", 1,
				"Renames a clip or moves it into a pool folder (0: the pool's Audio folder). A new name renames the "
				"clip's media file too (reference manual p. 745), with its peak file, if the file is in the project "
				"folder and nothing else in the project uses it; other files keep their names. The file takes a free "
				"name (Kick-2.wav) if another has this one, without characters that file names can't have. A missing "
				"file, or one that can't be renamed, refuses the name. Undo renames the file back, unless another "
				"file took its name meanwhile: then the file keeps the new one. Closing the project without saving "
				"renames it back too. trash false takes the clip out of the Trash folder into its folder, and true "
				"moves a clip that nothing uses there (see pool.trash). "
				"rootKey (\"\" for none, C, C# and so on to B) is the pool's Key column (reference manual p. 417): "
				"every audio event that plays the clip gets it as its root key (audioEvent.set rootKey), also those "
				"that inactive track versions hold; the audio file stays as it is. Refused for a clip that no audio "
				"event plays, which has nowhere to keep a root key (pool.get audioEvents 0). snapPoint is where in "
				"the clip (its sample frames, within it) it snaps when inserted into the project (reference manual "
				"p. 627); null for its start.",
				objectSchema({{"clip", integer}, {"name", string}, {"folder", integer},
								 {"rootKey", Json{{"type", "string"}, {"enum", rootKeyNames()}}},
								 {"snapPoint", nullableInteger}, {"trash", boolean}},
					{"clip"}),
				result({"clip"}), false},
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = find(project.clips, parameters.at("clip").get<ObjectId>(), "clip");
				const std::string oldName = clip.name;
				clip.name = folderName(parameters, clip.name);
				clip.folder = parameters.value("folder", clip.folder);
				requireFolder(project, clip.folder);
				clip.trash = parameters.value("trash", clip.trash);
				require(!parameters.value("trash", false) || clipUsers(project, clip.id) == 0,
					"clip \"" + clip.name + "\" is in use; pool.trash with withEvents removes its events");
				if (parameters.contains("snapPoint"))
				{
					if (parameters.at("snapPoint").is_null())
					{
						clip.snapPoint.reset();
					}
					else
					{
						const time::Samples point = parameters.at("snapPoint").get<time::Samples>();
						const time::Samples length = project.media.at(clip.media).length;
						require(point >= 0 && point < length,
							"snapPoint must be within the clip (0 to " +
								std::to_string(std::max<time::Samples>(0, length - 1)) + ")");
						clip.snapPoint = point;
					}
				}
				if (parameters.contains("rootKey"))
				{
					const std::string name = parameters.at("rootKey").get<std::string>();
					const std::optional<int> found = rootKeyFromName(name);
					require(found.has_value(), "unknown root key " + name);
					const int key = found.value_or(-1);
					bool played = false;
					forEveryAudioEvent(
						project, [&](const AudioEvent& event) { played = played || event.clip == clip.id; });
					require(played, "no audio event plays clip " + std::to_string(clip.id) + ", so it has no root key");
					// Those of inactive track versions lie inside their track, which is announced as changed.
					std::set<ObjectId> tracks;
					forEveryAudioEvent(project,
						[&](AudioEvent& event)
						{
							if (event.clip != clip.id || event.rootKey == key)
								return;
							event.rootKey = key;
							if (project.audioEvents.count(event.id) != 0)
								context.emit("audioEvent.changed", {{"event", toJson(event)}});
							else
								tracks.insert(event.track);
						});
					for (const ObjectId track : tracks)
						context.emit("track.changed", {{"track", toJson(project.trackById.at(track))}});
				}
				if (clip.name != oldName)
					renameClipFile(project, clip, context); // last, as nothing may fail after it
				Json changed = {{"clip", toJson(project, clip)}};
				context.emit("clip.changed", changed);
				return changed;
			});

		registerPoolFileCommands(engine, jobs);

		addEdit(engine,
			{"pool.insert", 1,
				"Inserts pool clips into the project as audio events that play them, without copying media, as one "
				"undo step (reference manual pp. 745-746). Each clip's event is positioned so the clip's snap point "
				"(if it has one) aligns with position, in project samples (default the project cursor). With track, "
				"an audio track, the clips go on it; with oneTrack true all clips share one track, the first aligned "
				"at position and each next one starting where the one before ends, else every clip "
				"after the first goes on a new audio track (without track each clip gets one). New audio tracks go "
				"at the end of the project, named after their clips, with the clips' channels. lane puts events that "
				"go on track on that lane of it. With replace, an audio event, the first (only) clip replaces the "
				"clip its event plays, keeping the event's edits and trimming its offset and length if the new clip "
				"is shorter (reference manual p. 247). Returns the new tracks and the events added or replaced.",
				objectSchema(
					{{"clips", ids}, {"position", integer}, {"track", integer}, {"oneTrack", boolean},
						{"lane", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000}}}, {"replace", integer}},
					{"clips"}),
				objectSchema({{"tracks", ids}, {"events", ids}}, {"tracks", "events"}), false},
			"Insert clips into project",
			[this](Project& project, CommandContext& context) { return insertClips(project, context); });

		add(engine,
			{"pool.removeUnused", 1,
				"Removes the clips that no audio event or sampler track uses, then the media files that no clip or "
				"video event uses, from the pool (reference manual p. 747), as one undo step. Clips in the Trash "
				"folder "
				"stay there. The files stay on disk. Returns the ids removed.",
				objectSchema({}), objectSchema({{"clips", ids}, {"media", ids}}, {"clips", "media"}), false},
			[](Project& project, CommandContext& context)
			{
				const std::map<ObjectId, int> uses = clipUses(project);
				Json clips = Json::array();
				for (auto clip = project.clips.begin(); clip != project.clips.end();)
				{
					if (uses.count(clip->first) != 0 || clip->second.trash)
					{
						++clip;
						continue;
					}
					clips.push_back(clip->first);
					context.emit("clip.removed", {{"clip", clip->first}});
					clip = project.clips.erase(clip);
				}
				std::set<ObjectId> used;
				for (const auto& [id, clip] : project.clips)
				{
					used.insert(clip.media);
					if (clip.sourceMedia != 0)
						used.insert(clip.sourceMedia);
					for (const ObjectId mediaId : offlineMediaIds(clip.processes))
						used.insert(mediaId);
				}
				for (const auto& [id, event] : project.videoEvents)
					used.insert(event.media);
				Json media = Json::array();
				for (auto file = project.media.begin(); file != project.media.end();)
				{
					if (used.count(file->first) != 0)
					{
						++file;
						continue;
					}
					media.push_back(file->first);
					context.emit("media.removed", {{"media", file->first}});
					file = project.media.erase(file);
				}
				return Json{{"clips", std::move(clips)}, {"media", std::move(media)}};
			});

		addControl(engine,
			{"media.cleanup", 1,
				"Lists the files that loads extracted and nothing uses: the files in the project's media folder "
				"(<name> media next to its project file) and in the track presets' (Track Presets/<name> media in the "
				"settings folder) that neither the project, nor a step of its undo history, nor its project file, nor "
				"another project file or an auto save in its folder, nor "
				"a project template has as a media or freeze file or a track picture, such as the numbered ones "
				"(2-kick.wav) that a load "
				"puts beside a file with other content. A peak file goes with its audio file. With files, removes "
				"those of them that are among these from the disk, which undo can't bring back. A project or track "
				"preset that loads again extracts what it needs. A file that a project elsewhere, or an auto save "
				"of one, refers to without embedding it, which project.save with embedMedia false and track.export "
				"with copyMedia false write, counts as unused. Returns files, the files unused or, with files, "
				"removed; sizes, the "
				"bytes of each of them; size, their sum; and failed, the files that couldn't be removed.",
				objectSchema({{"files", strings}}),
				objectSchema({{"files", strings}, {"sizes", {{"type", "array"}, {"items", integer}}}, {"size", integer},
								 {"failed", strings}},
					{"files", "sizes", "size", "failed"}),
				false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				// A peak file goes with its audio file, and the paths are compared as listed.
				std::set<std::string> chosen;
				for (const Json& path : parameters.value("files", Json::array()))
					chosen.insert(path.get<std::string>());
				Json listed = Json::array();
				Json sizes = Json::array();
				Json failed = Json::array();
				std::uintmax_t size = 0;
				for (const auto& [file, audio] : unusedFiles(m_project, m_history, m_file, m_settingsDirectory))
				{
					std::error_code error;
					const std::uintmax_t bytes = fs::file_size(file, error);
					const std::uintmax_t known = error ? 0 : bytes;
					if (parameters.contains("files"))
					{
						if (chosen.count(file.u8string()) == 0 && chosen.count(audio.u8string()) == 0)
							continue;
						if (!fs::remove(file, error))
						{
							failed.push_back(file.u8string());
							continue;
						}
					}
					listed.push_back(file.u8string());
					sizes.push_back(known);
					size += known;
				}
				return Json{{"files", std::move(listed)}, {"sizes", std::move(sizes)}, {"size", size},
					{"failed", std::move(failed)}};
			});

		addControl(engine,
			{"media.locate", 1,
				"Looks for missing media files in folder and the folders inside it (the Resolve Missing Files "
				"dialog's Browse Folder, reference manual pp. 750-752): a file with the same name, ASCII letters in "
				"any case (other letters must match exactly), and the media file's sample rate, channel count and "
				"length, within a millisecond's frames for the rounding of a duration in another application's "
				"project.xml. Of those it takes the closest length, and of equally close ones the same spelling. "
				"media limits it to those media files (default: every missing one). It runs as a job, so it can't be "
				"part of a history.transaction: this returns at once, "
				"job.progress events say which folder it looks in and then which media file it checks, job.cancel "
				"stops it, and once it is done the files found are relinked as one undo step, which skips media "
				"files relinked or removed meanwhile, files found that changed or went since, and every one if "
				"another project was opened meanwhile. The job's result is {relinked, missing, changed}: the media "
				"files relinked, the ones it didn't find, and the ones it found but that changed meanwhile and keep "
				"what they have now.",
				objectSchema({{"folder", string}, {"media", ids}}, {"folder"}),
				objectSchema({{"job", Jobs::schema()}}, {"job"}), false},
			[this, &jobs](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				fs::path folder = fs::u8path(parameters.at("folder").get<std::string>());
				std::error_code error;
				require(fs::is_directory(folder, error), "no folder " + folder.u8string());
				std::vector<Sought> sought;
				for (const ObjectId id : mediaIds(m_project, parameters))
					if (const MediaFile& media = m_project.media.at(id); missing(media))
						sought.push_back({id, media.path, media.sampleRate, media.channels, media.length});
				return Json{{"job",
					jobs.start("media.locate",
						[sought = std::move(sought), folder = std::move(folder), project = m_openedRevision](
							JobContext& job) { return locateFiles(sought, folder, project, job); })}};
			});

		// Removes every audio event that plays the clip, and those that inactive track versions hold, with the
		// crossfades from them; adds their ids to events.
		const auto removeEventsOf = [this](Project& project, ObjectId clipId, CommandContext& context, Json& events)
		{
			std::vector<ObjectId> eventIds;
			for (const auto& [id, event] : project.audioEvents)
				if (event.clip == clipId)
					eventIds.push_back(id);
			for (const ObjectId eventId : eventIds)
			{
				const Json removeParameters = {{"event", eventId}};
				CommandContext inner(removeParameters, &context);
				m_edits.at("audioEvent.remove").handler(project, inner);
				events.push_back(eventId);
			}
			for (auto& [trackId, track] : project.trackById)
			{
				std::set<ObjectId> gone;
				for (TrackVersion& version : track.versions)
				{
					for (const AudioEvent& event : version.audioEvents)
						if (event.clip == clipId)
							gone.insert(event.id);
					version.audioEvents.erase(std::remove_if(version.audioEvents.begin(), version.audioEvents.end(),
												  [clipId](const AudioEvent& event) { return event.clip == clipId; }),
						version.audioEvents.end());
					for (AudioEvent& event : version.audioEvents)
						if (gone.count(event.crossfade.from) != 0)
							event.crossfade = Crossfade();
				}
				if (gone.empty())
					continue;
				for (const ObjectId eventId : gone)
					events.push_back(eventId);
				context.emit("track.changed", {{"track", toJson(track)}});
			}
		};

		const auto removeClips = [this, removeEventsOf](Project& project, CommandContext& context, bool trash)
		{
			const Json& parameters = context.parameters();
			Json clips = Json::array();
			Json folders = Json::array();
			Json events = Json::array();
			std::set<ObjectId> files;
			const auto given = parameters.value("clips", std::set<ObjectId>());
			// For all clips first: withEvents, which the error for events names, doesn't help with these.
			for (const ObjectId id : given)
				requireNoInstrument(project, id);
			for (const ObjectId id : given)
			{
				requireRemovableEvents(project, id, parameters.value("withEvents", false));
				removeEventsOf(project, id, context, events);
				clips.push_back(id);
				Clip& clip = project.clips.at(id);
				if (trash)
				{
					clip.trash = true;
					context.emit("clip.changed", {{"clip", toJson(project, clip)}});
					continue;
				}
				files.insert({clip.media, clip.sourceMedia});
				for (const ObjectId mediaId : offlineMediaIds(clip.processes))
					files.insert(mediaId);
				project.clips.erase(id);
				context.emit("clip.removed", {{"clip", id}});
			}
			for (const auto& [id, clip] : project.clips)
			{
				files.erase(clip.media);
				files.erase(clip.sourceMedia);
				for (const ObjectId mediaId : offlineMediaIds(clip.processes))
					files.erase(mediaId);
			}
			for (const auto& [id, event] : project.videoEvents)
				files.erase(event.media);
			files.erase(0); // no source file
			Json media = Json::array();
			for (const ObjectId file : files)
			{
				project.media.erase(file);
				context.emit("media.removed", {{"media", file}});
				media.push_back(file);
			}
			for (const ObjectId id : parameters.value("folders", std::set<ObjectId>()))
			{
				const Json removeParameters = {{"folder", id}};
				CommandContext inner(removeParameters, &context);
				m_edits.at("poolFolder.remove").handler(project, inner);
				folders.push_back(id);
			}
			return Json{{"clips", std::move(clips)}, {"media", std::move(media)}, {"folders", std::move(folders)},
				{"events", std::move(events)}};
		};

		addEdit(engine,
			{"pool.trash", 1,
				"Moves clips into the pool's Trash folder (reference manual p. 747), as one undo step, and removes the "
				"given pool folders as pool.remove does. Their media files stay in the pool and on the disk until "
				"media.emptyTrash deletes them; clip.set with trash false takes a clip out again. A clip that events, "
				"a sampler track or a drum pad play is refused, or with withEvents goes with its events, as in "
				"pool.remove. Returns the clips moved and the ids of the folders and events removed.",
				objectSchema({{"clips", ids}, {"folders", ids}, {"withEvents", boolean}}),
				objectSchema({{"clips", ids}, {"media", ids}, {"folders", ids}, {"events", ids}},
					{"clips", "media", "folders", "events"}),
				false},
			"Move to Trash",
			[removeClips](Project& project, CommandContext& context) { return removeClips(project, context, true); });
		addEdit(engine,
			{"pool.remove", 1,
				"Removes clips and pool folders from the pool (Delete in the pool, reference manual pp. 746-747), as "
				"one undo step: the clips, the media files of theirs that no other clip uses, and the folders, whose "
				"clips and folders go into their parent folder. The files stay on disk. A clip that audio events "
				"play, those of inactive track versions too, is refused unless withEvents is true, which removes them "
				"with it; one that a locked event, a sampler track or a drum pad plays always is. Returns the ids "
				"removed.",
				objectSchema({{"clips", ids}, {"folders", ids}, {"withEvents", boolean}}),
				objectSchema({{"clips", ids}, {"media", ids}, {"folders", ids}, {"events", ids}},
					{"clips", "media", "folders", "events"}),
				false},
			"Remove from pool",
			[removeClips](Project& project, CommandContext& context) { return removeClips(project, context, false); });

		add(engine,
			{"media.removeMissing", 1,
				"Removes the media files that are missing from the pool with their clips, the audio events that play "
				"them and their video events (reference manual p. 752), as one undo step; sampler tracks that play "
				"them are left without a sample. Returns the ids removed.",
				objectSchema({}),
				objectSchema({{"media", ids}, {"clips", ids}, {"events", ids}}, {"media", "clips", "events"}), false},
			[removeEventsOf](Project& project, CommandContext& context)
			{
				Json media = Json::array();
				Json clips = Json::array();
				Json events = Json::array();
				std::vector<ObjectId> gone;
				for (const auto& [id, file] : project.media)
					if (missing(file))
						gone.push_back(id);
				for (const ObjectId mediaId : gone)
				{
					std::vector<ObjectId> clipIds;
					for (const auto& [id, clip] : project.clips)
					{
						const std::vector<ObjectId> pasted = offlineMediaIds(clip.processes);
						if (clip.media == mediaId || clip.sourceMedia == mediaId ||
							std::find(pasted.begin(), pasted.end(), mediaId) != pasted.end())
							clipIds.push_back(id);
					}
					for (const ObjectId clipId : clipIds)
					{
						removeEventsOf(project, clipId, context, events);
						// Sampler tracks and drum pads play nothing (#180, #182).
						for (auto& [channelId, channel] : project.channels)
						{
							bool played = false;
							forEveryInstrumentClip(channel,
								[clipId, &played](ObjectId& clip)
								{
									if (clip == clipId)
									{
										clip = 0;
										played = true;
									}
								});
							if (played)
								context.emit("channel.changed", {{"channel", toJson(channel)}});
						}
						project.clips.erase(clipId);
						context.emit("clip.removed", {{"clip", clipId}});
						clips.push_back(clipId);
					}
					std::vector<ObjectId> videoEvents;
					for (const auto& [id, event] : project.videoEvents)
						if (event.media == mediaId)
							videoEvents.push_back(id);
					for (const ObjectId eventId : videoEvents)
					{
						project.videoEvents.erase(eventId);
						context.emit("videoEvent.removed", {{"event", eventId}});
						events.push_back(eventId);
					}
					project.media.erase(mediaId);
					context.emit("media.removed", {{"media", mediaId}});
					media.push_back(mediaId);
				}
				return Json{{"media", std::move(media)}, {"clips", std::move(clips)}, {"events", std::move(events)}};
			});

		addControl(engine,
			{"media.conform", 1,
				"Conforms media files to the project's sample rate (Convert Files with New + Replace in Pool, "
				"reference manual pp. 759-760): writes each one at another sample rate into the media folder as a "
				"32-bit float WAV file at the project's sample rate and points the media file at it with "
				"media.relinkResampled, as one undo step. Media files that a video event plays, and silent video "
				"files, are left out, since converting them would lose the picture. Clip fades, warp data, hitpoints "
				"and regions, and the event "
				"offsets, lengths, fades, crossfades, snap "
				"points and volume curves of what plays it move with the new sample frames, so events play the same "
				"section. Slice origins and both quantize reset timings move too, in every track version. "
				"The original files stay on disk. media limits it to those media files, which must not be "
				"missing (default: every one that isn't missing). The project must have been saved. It runs as a "
				"job, so it can't be part of a history.transaction: this returns at once, job.progress events say "
				"which file it converts, and job.cancel stops it and removes the files it wrote. Media files whose "
				"path or sample rate changed meanwhile, or that were removed, keep what they have, and their new "
				"files are removed; so do all of them if the project's sample rate changed or another project was "
				"opened meanwhile. With merge, the undo step is a history.transaction with that merge key: it joins "
				"the last step if that one has the key and nothing was undone since, as the project setup dialog's "
				"new sample rate does. The job's result is {media, changed}: the media files conformed and the ones "
				"that changed meanwhile.",
				objectSchema({{"media", ids}, {"merge", string}}), objectSchema({{"job", Jobs::schema()}}, {"job"}),
				false},
			[this, &jobs](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				std::vector<Conversion> files = conversionsOf(m_project, parameters);
				ConformTarget target;
				if (!files.empty())
				{
					target.folder = mediaFolder();
					require(
						!target.folder.empty(), "save the project first: files are conformed into its project folder");
				}
				target.sampleRate = m_project.sampleRate;
				target.project = m_openedRevision;
				target.merge = parameters.value("merge", std::string());
				const fs::path folder = target.folder;
				return Json{{"job",
					jobs.start(
						"media.conform", [files = std::move(files), target = std::move(target)](JobContext& job)
						{ return conformFiles(files, target, job); }, folder)}};
			});

		const Json relinkEntry = objectSchema(
			{{"media", integer}, {"path", string}, {"from", string}, {"fromSampleRate", number}}, {"media", "path"});
		addEdit(engine,
			{"media.relinkResampled", 1,
				"Points media files at files of theirs at another sample rate, such as the ones media.conform writes, "
				"as one undo step: each media file takes its new file's sample rate and length, and the clip fades, "
				"warp data, hitpoints, their minimum separation and regions, and the event "
				"offsets, lengths, fades, crossfades, snap points and volume curves of what plays it move with the new "
				"sample frames, so events play the same section. Out-of-file anchors and hitpoints and empty regions "
				"are dropped; region ends and grid starts are trimmed. Slice origins and both quantize reset timings "
				"move too, in every track version, and their sections and crossfades fit the new file bounds. "
				"Saved snap points fit the file, and saved fade outs fit the restored event's fadeRoom. "
				"Event fades fit their played fadeRoom. "
				"Each new file must be an audio file with the media "
				"file's "
				"channel count and at least one sample frame, and each media file can be given once, whether its entry "
				"applies or not. An entry with from applies only if the media file is still there and still points at "
				"from, one with fromSampleRate only if the media file is still at that sample rate; otherwise it is "
				"skipped. With projectSampleRate, every entry is skipped unless the project is still at that sample "
				"rate, and with project unless that project is still open (project.revision's project). Returns the "
				"media files relinked and the ones skipped.",
				objectSchema({{"files", {{"type", "array"}, {"items", relinkEntry}}}, {"projectSampleRate", number},
								 {"project", integer}},
					{"files"}),
				objectSchema({{"relinked", ids}, {"skipped", ids}}, {"relinked", "skipped"}), false},
			"Conform files", [this](Project& project, CommandContext& context)
			{ return relinkResampled(project, context, m_openedRevision); });
	}
}
