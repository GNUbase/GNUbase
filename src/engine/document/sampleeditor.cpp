// SPDX-License-Identifier: GPL-3.0-or-later
// The sample editor (#140, reference manual pp. 613-635): the audio event it shows and its selection range, kept on the
// command thread outside the project like the MIDI editors' views (editors.cpp), so they are no undo steps and don't
// make the project modified; and the regions of clips (pp. 624-626), which are in the project, so each region command
// is one undo step and changes nothing if it fails (ProjectModel::addEdit).
#include "engine/document/sampleeditor.h"

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/resampler.h"
#include "engine/document/clipframes.h"
#include "engine/document/document.h"
#include "engine/document/extensions.h"
#include "engine/document/offlineprocessing.h"
#include "engine/document/projectmodel.h"
#include "engine/document/scaleassistant.h"
#include "engine/document/serialize.h"
#include "engine/document/snap.h"
#include "engine/document/warp.h"
#include "engine/engine.h"
#include "engine/media/backup.h"
#include "engine/midi/functions.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		struct SampleView
		{
			bool open = false;
			uint64_t project = 0;             // the project it belongs to (ProjectModel::openedRevision)
			ObjectId event = 0;               // kept while the event is gone, so that it comes back with an undo
			time::Samples selectionStart = 0; // clip frames; no selection while start and end are the same
			time::Samples selectionEnd = 0;
		};

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		const AudioEvent* eventOf(const Project& project, ObjectId id)
		{
			const auto found = project.audioEvents.find(id);
			return found != project.audioEvents.end() ? &found->second : nullptr;
		}

		time::Samples clipLength(const Project& project, const AudioEvent& event)
		{
			return project.media.at(project.clips.at(event.clip).media).length;
		}

		// The view now: closed once another project is open; without a selection while its event is gone.
		SampleView current(const SampleView& stored, const ProjectModel& model)
		{
			SampleView view = stored.project == model.openedRevision() ? stored : SampleView();
			const AudioEvent* event = eventOf(model.project(), view.event);
			if (event == nullptr)
			{
				view.selectionStart = view.selectionEnd = 0;
				return view;
			}
			const time::Samples length = clipLength(model.project(), *event);
			view.selectionStart = std::min(view.selectionStart, length);
			view.selectionEnd = std::clamp(view.selectionEnd, view.selectionStart, length);
			return view;
		}

		Json viewJson(const ProjectModel& model, const SampleView& view)
		{
			const Project& project = model.project();
			const ScaleAssistantState state = currentScaleAssistant(model.scaleAssistant(), model.openedRevision());
			Json json = {{"open", view.open}, {"event", 0}, {"clip", 0}, {"track", 0}, {"media", 0}, {"length", 0},
				{"offset", 0}, {"eventLength", 0}, {"clipStart", 0}, {"ratio", 1.0},
				{"selectionStart", view.selectionStart}, {"selectionEnd", view.selectionEnd},
				{"scaleGuides", Json::array()}};
			json.update(scaleAssistantJson(state));
			const AudioEvent* event = eventOf(project, view.event);
			if (event == nullptr)
				return json;
			const EventSpan span = eventSpan(project, *event);
			json["event"] = event->id;
			json["clip"] = event->clip;
			json["track"] = event->track;
			json["media"] = project.clips.at(event->clip).media;
			json["length"] = clipLength(project, *event);
			json["offset"] = event->offset;
			json["eventLength"] = event->length;
			json["clipStart"] = span.start - std::llround(static_cast<double>(event->offset) * span.ratio);
			json["ratio"] = span.ratio;
			Json guides = Json::array();
			for (const ScaleGuideSpan& guide :
				scaleGuideSpans(project, *event, state, event->offset, event->offset + event->length))
			{
				Json notes = Json::array();
				for (const int pitchClass : guide.notes)
					notes.push_back(pitchClass);
				guides.push_back({{"start", guide.start}, {"end", guide.end}, {"notes", std::move(notes)}});
			}
			json["scaleGuides"] = std::move(guides);
			return json;
		}

		Clip& clipOf(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("clip").get<ObjectId>();
			const auto found = project.clips.find(id);
			require(found != project.clips.end(), "no clip " + std::to_string(id));
			return found->second;
		}

		ClipRegion& regionOf(Clip& clip, const Json& parameters)
		{
			const auto id = parameters.at("region").get<ObjectId>();
			const auto found = std::find_if(
				clip.regions.begin(), clip.regions.end(), [id](const ClipRegion& region) { return region.id == id; });
			require(found != clip.regions.end(),
				"clip " + std::to_string(clip.id) + " has no region " + std::to_string(id));
			return *found;
		}

		// Checks a region's section against its clip and keeps the regions by start.
		void settle(const Project& project, Clip& clip, const ClipRegion& region)
		{
			const time::Samples length = project.media.at(clip.media).length;
			require(region.start >= 0 && region.start < region.end && region.end <= length,
				"a region must start before it ends, within the clip (0 to " + std::to_string(length) +
					" sample frames)");
			std::sort(clip.regions.begin(), clip.regions.end(), [](const ClipRegion& a, const ClipRegion& b)
				{ return std::tie(a.start, a.id) < std::tie(b.start, b.id); });
		}

		// Region and a number that no region of the clip has in its name, from the count of regions on.
		std::string newRegionName(const Clip& clip)
		{
			for (size_t number = clip.regions.size() + 1;; ++number)
			{
				std::string name = "Region " + std::to_string(number);
				if (std::none_of(clip.regions.begin(), clip.regions.end(),
						[&name](const ClipRegion& region) { return region.name == name; }))
					return name;
			}
		}

		Json regionResult(const Project& project, const Clip& clip, ObjectId region, CommandContext& context)
		{
			context.emit("clip.changed", {{"clip", toJson(project, clip)}});
			for (const ClipRegion& each : clip.regions)
				if (each.id == region)
					return {{"clip", clip.id}, {"region", toJson(each)}};
			return {{"clip", clip.id}};
		}

		struct ProcessRange
		{
			time::Samples start = 0;
			time::Samples end = 0;
			time::Samples inserted = 0;

			bool contains(time::Samples frame) const { return frame >= start && frame < end; }

			time::Samples move(time::Samples frame) const
			{
				if (frame <= start)
					return frame;
				return frame < end ? start : frame - (end - start) + inserted;
			}

			// An anchor at an insertion belongs to the audio moved right; a range edge stays on the left.
			time::Samples moveAnchor(time::Samples frame) const
			{
				return frame == start ? start + inserted : move(frame);
			}
		};

		// How many frames the clip's warp plays a frame of audio for at a clip frame: the slope of map up to it.
		double localSlope(const std::vector<dsp::WarpPoint>& map, double frame)
		{
			const auto next = std::lower_bound(map.begin(), map.end(), frame,
				[](const dsp::WarpPoint& point, double value) { return point.source < value; });
			size_t index = static_cast<size_t>(next - map.begin());
			if (index > 0)
				--index;
			index = std::min(index, map.size() - 2);
			const dsp::WarpPoint& a = map[index];
			const dsp::WarpPoint& b = map[index + 1];
			return (b.target - a.target) / (b.source - a.source);
		}

		// How many frames the clip's warp plays a frame of audio for just after a clip frame: the slope of map at it.
		double localSlopeAfter(const std::vector<dsp::WarpPoint>& map, double frame)
		{
			const auto next = std::upper_bound(map.begin(), map.end(), frame,
				[](double value, const dsp::WarpPoint& point) { return value < point.source; });
			size_t index = static_cast<size_t>(next - map.begin());
			if (index > 0)
				--index;
			index = std::min(index, map.size() - 2);
			const dsp::WarpPoint& a = map[index];
			const dsp::WarpPoint& b = map[index + 1];
			return (b.target - a.target) / (b.source - a.source);
		}

		// Markers sorted by position, with those outside the clip or not after the one before removed.
		std::vector<WarpMarker> settledMarkers(std::vector<WarpMarker> markers, time::Samples length)
		{
			std::sort(markers.begin(), markers.end(), [](const WarpMarker& a, const WarpMarker& b)
				{ return std::tie(a.position, a.target) < std::tie(b.position, b.target); });
			std::vector<WarpMarker> kept;
			WarpMarker before;
			for (const WarpMarker& marker : markers)
			{
				if (marker.position <= 0 || marker.target <= 0 || marker.position >= length ||
					marker.target >= length || marker.position <= before.position || marker.target <= before.target)
					continue;
				kept.push_back(marker);
				before = marker;
			}
			return kept;
		}

		// Moves the definition grid's start and edited beats with the audio: in front of the edit they stay, behind it
		// they move by the clip's change in length, and those inside replaced audio go, the grid start collapsing to
		// the splice. Grid anchors are frames of what the clip's warp plays, not of the audio.
		void moveGridAnchors(
			ClipWarp& warp, double heardStart, double heardEnd, double delta, bool insertion, time::Samples length)
		{
			const auto moved = [&](double frame)
			{
				if (insertion)
					return frame < heardStart ? frame : frame + delta;
				if (frame < heardStart)
					return frame;
				if (frame < heardEnd)
					return heardStart;
				return frame + delta;
			};
			warp.gridStart = std::min<time::Samples>(
				static_cast<time::Samples>(std::llround(moved(static_cast<double>(warp.gridStart)))),
				std::max<time::Samples>(0, length - 1));
			std::vector<BeatEdit> beats;
			beats.reserve(warp.beats.size());
			time::Samples previous = warp.gridStart;
			for (const BeatEdit& edit : warp.beats)
			{
				const auto frame = static_cast<double>(edit.frame);
				if (!insertion && frame >= heardStart && frame < heardEnd)
					continue;
				const auto next = static_cast<time::Samples>(std::llround(moved(frame)));
				if (next > previous && next < length)
				{
					beats.push_back({edit.beat, next});
					previous = next;
				}
			}
			warp.beats = std::move(beats);
		}

		void processWarp(ClipWarp& warp, const ProcessRange& range, time::Samples oldLength, time::Samples length)
		{
			const std::vector<dsp::WarpPoint> old = clipWarpMap(warp, oldLength);
			if (range.end == range.start)
			{
				// Insert Silence: markers at its start and end, as many frames apart in both, so the silence plays its
				// own length and everything behind it moves by exactly that.
				const auto start = static_cast<double>(range.start);
				const double heardStart = dsp::warpTarget(old, start);
				std::vector<WarpMarker> markers;
				markers.reserve(warp.markers.size() + 2);
				bool markerAtStart = false;
				for (const WarpMarker& marker : warp.markers)
				{
					WarpMarker next = marker;
					if (marker.position >= range.start)
					{
						next.position += range.inserted;
						next.target += range.inserted;
						markerAtStart = markerAtStart || marker.position == range.start;
					}
					markers.push_back(next);
				}
				const auto startTarget = static_cast<time::Samples>(std::llround(heardStart));
				if (range.start > 0 && localSlope(old, start) != 1.0)
					markers.push_back({range.start, startTarget});
				if (localSlopeAfter(old, start) != 1.0 && !markerAtStart)
					markers.push_back({range.start + range.inserted,
						static_cast<time::Samples>(std::llround(heardStart + static_cast<double>(range.inserted)))});
				warp.markers = settledMarkers(std::move(markers), length);
				moveGridAnchors(warp, heardStart, heardStart, static_cast<double>(range.inserted), true, length);
				warp.quantizeOrigin.reset();
				warp.created.clear();
				return;
			}
			const auto start = static_cast<double>(range.start);
			const auto end = static_cast<double>(range.end);
			const double heardStart = dsp::warpTarget(old, start);
			const double heardEnd = dsp::warpTarget(old, end);
			const time::Samples change = range.inserted - (range.end - range.start);
			if (range.inserted == 0)
			{
				// Cut and Delete: markers in front stay, while markers behind move by the clip's change in length and
				// keep their sections' stretch. Only the section between the splice and the first marker behind kept
				// takes up the difference; if it would leave the real-time range, that marker goes and the next one,
				// or the clip's end, is used. A marker at the splice keeps the audio in front playing as it did.
				std::vector<WarpMarker> front;
				std::vector<WarpMarker> behind;
				bool markerAtStart = false;
				for (const WarpMarker& marker : warp.markers)
				{
					if (marker.position <= range.start)
					{
						front.push_back(marker);
						markerAtStart = markerAtStart || marker.position == range.start;
					}
					else if (marker.position >= range.end)
					{
						behind.push_back({static_cast<time::Samples>(marker.position + change),
							static_cast<time::Samples>(marker.target + change)});
					}
				}
				const dsp::StretchLimits limits = realtimeLimits(warp);
				const double stretch = warp.stretch > 0.0 ? warp.stretch : 1.0;
				std::vector<WarpMarker> keptBehind;
				double tailSlope = 0.0;
				bool hasTail = false;
				if (range.start < length)
				{
					for (size_t i = 0; i < behind.size(); ++i)
					{
						const WarpMarker& marker = behind[i];
						if (marker.position <= range.start || static_cast<double>(marker.target) <= heardStart ||
							marker.position >= length || marker.target >= length)
							continue;
						const double slope = (static_cast<double>(marker.target) - heardStart) /
							static_cast<double>(marker.position - range.start);
						if (slope * stretch < limits.minRatio || slope * stretch > limits.maxRatio)
							continue;
						keptBehind.push_back(marker);
						tailSlope = slope;
						hasTail = true;
						for (size_t j = i + 1; j < behind.size(); ++j)
							if (behind[j].position > keptBehind.back().position &&
								behind[j].target > keptBehind.back().target && behind[j].position < length &&
								behind[j].target < length)
								keptBehind.push_back(behind[j]);
						break;
					}
					if (!hasTail)
					{
						// Even the clip's end would leave the range: the last section takes the difference.
						tailSlope = (static_cast<double>(length) - heardStart) /
							(static_cast<double>(length) - static_cast<double>(range.start));
						hasTail = true;
					}
				}
				std::vector<WarpMarker> markers = std::move(front);
				if (!markerAtStart && range.start > 0 && hasTail && range.start < length && heardStart > 0.0 &&
					heardStart < static_cast<double>(length) && std::abs(tailSlope - localSlope(old, start)) > 1e-12)
					markers.push_back({range.start, static_cast<time::Samples>(std::llround(heardStart))});
				markers.insert(markers.end(), keptBehind.begin(), keptBehind.end());
				warp.markers = settledMarkers(std::move(markers), length);
				moveGridAnchors(warp, heardStart, heardEnd, static_cast<double>(change), false, length);
			}
			else
			{
				// Paste: the pasted audio plays between two markers at the splice, and everything outside the splice
				// keeps its timing unless the pasted section would leave the real-time range.
				const double removedHeard = heardEnd - heardStart;
				const auto delta = static_cast<double>(change);
				const auto inserted = static_cast<double>(range.inserted);
				const dsp::StretchLimits limits = realtimeLimits(warp);
				const double stretch = warp.stretch > 0.0 ? warp.stretch : 1.0;
				const double pastedHeard = std::clamp(
					removedHeard + delta, limits.minRatio / stretch * inserted, limits.maxRatio / stretch * inserted);
				const double slope = pastedHeard / inserted;
				const double targetShift = pastedHeard - removedHeard;
				const std::vector<WarpMarker> original = warp.markers;
				std::vector<WarpMarker> markers;
				markers.reserve(original.size() + 2);
				WarpMarker before;
				bool hasAtEnd = false;
				for (const WarpMarker& marker : original)
				{
					const auto target = static_cast<double>(marker.target);
					if (range.contains(marker.position) || (target >= heardStart && target < heardEnd))
						continue;
					WarpMarker next = marker;
					if (marker.position >= range.end)
					{
						next.position += static_cast<time::Samples>(delta);
						next.target = static_cast<time::Samples>(std::llround(target + targetShift));
					}
					if (next.position <= before.position || next.target <= before.target || next.position <= 0 ||
						next.target <= 0 || next.position >= length || next.target >= length)
						continue;
					hasAtEnd = hasAtEnd || next.position == range.start + range.inserted;
					markers.push_back(next);
					before = next;
				}
				if (range.start > 0 && std::abs(localSlope(old, start) - slope) > 1e-12)
					markers.push_back({range.start, static_cast<time::Samples>(std::llround(heardStart))});
				if (range.start + range.inserted < length && !hasAtEnd &&
					std::abs(localSlopeAfter(old, end) - slope) > 1e-12)
					markers.push_back({range.start + range.inserted,
						static_cast<time::Samples>(std::llround(heardStart + pastedHeard))});
				warp.markers = settledMarkers(std::move(markers), length);
				moveGridAnchors(warp, heardStart, heardEnd, delta, false, length);
			}
			warp.quantizeOrigin.reset();
			warp.created.clear();
		}

		struct ProcessClipboard
		{
			MediaFile media;
			std::filesystem::path path; // prepared before committing, so cleanup cannot allocate
			~ProcessClipboard()
			{
				std::error_code ignored;
				std::filesystem::remove(path, ignored);
			}
		};

		struct ProcessProgress
		{
			time::Samples done = 0;
			time::Samples total = 0;
			double base = 0.0;
			double span = 0.95;
		};

		// Writes frames start to end of source into a new float WAV file in folder, for the audio clipboard.
		MediaFile writeCopyFile(const MediaFile& source, time::Samples start, time::Samples end,
			const std::filesystem::path& folder, JobContext& job, std::vector<std::string>& written,
			ProcessProgress& progress)
		{
			std::filesystem::create_directories(folder);
			MediaFile output = source;
			output.path = createFreeFile(folder, "Sample Edit.wav").u8string();
			written.push_back(output.path);
			WriteOptions options;
			options.sampleFormat = SampleFormat::Float32;
			options.sampleRate = source.sampleRate;
			options.channels = source.channels;
			const auto writer = AudioFileWriter::create(output.path, options);
			const auto reader = AudioFileReader::open(source.path);
			require(reader->info().channels == source.channels && reader->info().sampleRate == source.sampleRate,
				"the audio file's format changed");
			reader->seek(start);
			constexpr size_t block = 65536;
			std::vector<float> buffer(block * static_cast<size_t>(source.channels), 0.0F);
			for (time::Samples at = start; at < end;)
			{
				job.checkCancelled();
				const auto count = static_cast<size_t>(std::min<time::Samples>(block, end - at));
				const size_t read = reader->read(buffer.data(), count);
				require(read != 0, "file ends before the requested range");
				writer->write(buffer.data(), read);
				at += static_cast<time::Samples>(read);
				progress.done += static_cast<time::Samples>(read);
				const double fraction =
					static_cast<double>(progress.done) / static_cast<double>(std::max<int64_t>(1, progress.total));
				job.progress(progress.base + (progress.span * fraction), source.path);
			}
			output.length = end - start;
			writer->close();
			return output;
		}

		// All checks also cover copies in inactive track versions. Their event/part ids remain project-wide ids.
		void checkProcess(const Project& project, const AudioEvent& event, bool all)
		{
			const auto affected = [&](const AudioEvent& each)
			{ return all ? each.clip == event.clip : each.id == event.id; };
			forEveryAudioEvent(project,
				[&](const AudioEvent& each)
				{
					if (affected(each))
					{
						require(!isLocked(project, each), "an affected audio event is locked");
						require(!project.trackById.at(each.track).frozen, "an affected track is frozen");
					}
				});
			forEveryEventAndPart(
				project, [](const auto&, bool) {},
				[&](const AudioPart& part, bool)
				{
					if (part.lock)
						forEveryAudioEvent(project, [&](const AudioEvent& each)
							{ require(!affected(each) || each.part != part.id, "an affected audio part is locked"); });
				},
				[](const auto&, bool) {});
		}

		Json applyProcess(Project& project, ProjectModel& model, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			require(context.internal(), "only a Process job can apply its result");
			require(context.call("project.revision").at("revision") == parameters.at("revision"),
				"project changed meanwhile; process again");
			const AudioEvent& selected = project.audioEvents.at(parameters.at("event").get<ObjectId>());
			const ObjectId original = selected.clip;
			const bool all = parameters.value("sharedCopies", std::string("all")) == "all";
			checkProcess(project, selected, all);
			const Clip old = project.clips.at(original);
			const ObjectId sourceId = old.sourceMedia != 0 ? old.sourceMedia : old.media;
			const MediaFile source = project.media.at(sourceId);
			const time::Samples oldLength = project.media.at(old.media).length;
			const Json& file = parameters.at("media");
			MediaFile media{project.newId(), file.at("path").get<std::string>(), file.at("sampleRate").get<double>(),
				file.at("channels").get<int>(), file.at("length").get<time::Samples>(), std::nullopt};
			project.media[media.id] = media;
			context.emit("media.added", {{"media", toJson(media)}});
			ObjectId pasteMedia = 0;
			if (parameters.contains("pasteMedia"))
			{
				const Json& pasted = parameters.at("pasteMedia");
				const MediaFile added{project.newId(), pasted.at("path").get<std::string>(),
					pasted.at("sampleRate").get<double>(), pasted.at("channels").get<int>(),
					pasted.at("length").get<time::Samples>(), std::nullopt};
				project.media[added.id] = added;
				pasteMedia = added.id;
				context.emit("media.added", {{"media", toJson(added)}});
			}
			std::vector<OfflineProcess> stack;
			std::map<ObjectId, ObjectId> changedIds;
			for (const Json& item : parameters.at("processes"))
			{
				OfflineProcess process = offlineProcessFromJson(item, 0);
				if (pasteMedia != 0 && process.type == "paste")
				{
					Json settings = Json::parse(process.settings);
					if (settings.value("media", ObjectId{0}) == 0)
					{
						settings["media"] = pasteMedia;
						process.settings = settings.dump();
					}
				}
				const ObjectId oldId = process.id;
				if (!all || process.id == 0)
					process.id = project.newId();
				if (oldId != 0)
					changedIds[oldId] = process.id;
				stack.push_back(std::move(process));
			}
			require(!stack.empty(), "a sample editor edit needs its process");
			const std::vector<ObjectId> oldMedia = offlineMediaIds(old.processes);
			const std::vector<ObjectId> newMedia = offlineMediaIds(stack);
			for (const ObjectId id : newMedia)
				project.replacedMedia.erase(id);
			for (const ObjectId id : oldMedia)
				if (std::find(newMedia.begin(), newMedia.end(), id) == newMedia.end())
					project.replacedMedia.insert(id);
			OfflineMediaMap refs;
			addOfflineMedia(refs, project, old.processes);
			addOfflineMedia(refs, project, stack);
			const OfflineFrames before(old.processes, source.length, source.sampleRate, &refs);
			const bool draw = stack.back().type == "draw";
			const OfflineProcess& edit = stack.back();
			ProcessRange range;
			const std::optional<double> editStart = before.resolve(edit.start);
			const std::optional<double> editEnd = before.resolve(edit.end);
			if (!editStart)
				throw CommandError("the edited section is not in the clip anymore");
			range.start = std::clamp<time::Samples>(std::llround(editStart.value()), 0, oldLength);
			if (edit.type == "insertSilence")
			{
				range.end = range.start;
				range.inserted = media.length - oldLength;
			}
			else
			{
				if (!editEnd)
					throw CommandError("the edited section is not in the clip anymore");
				range.end = std::clamp<time::Samples>(std::llround(editEnd.value()), range.start, oldLength);
				if (edit.type == "paste")
					range.inserted = media.length - oldLength + (range.end - range.start);
				else if (draw)
					range.inserted = range.end - range.start;
				else
					range.inserted = 0;
			}
			for (OfflineProcess& process : stack)
				remapOfflinePositions(process, changedIds);
			const FrameMove move{[range](time::Samples frame) { return range.move(frame); },
				[range](time::Samples frame) { return range.moveAnchor(frame); },
				[range](time::Samples frame) { return range.contains(frame); }};
			const ObjectId clip = replaceClipMedia(project, model, context,
				{original, all ? 0 : selected.id, media.id, draw ? nullptr : &move},
				[&](Clip& changed)
				{
					if (!draw)
						processWarp(changed.warp, range, oldLength, media.length);
					// A new start or end of the file doesn't have the bounced one's fade.
					if (range.start == 0)
						changed.fadedIn = false;
					if (range.end == oldLength)
						changed.fadedOut = false;
					changed.sourceMedia = sourceId;
					changed.processes = stack;
				});
			return {{"clip", clip}, {"media", media.id}, {"length", media.length}};
		}

		void registerProcessCommands(ProjectModel& model, Engine& engine)
		{
			const Json integer = {{"type", "integer"}, {"minimum", 0}, {"maximum", time::g_maxPosition}};
			const Json operation = {
				{"type", "string"}, {"enum", {"cut", "copy", "paste", "delete", "insertSilence", "draw"}}};
			const Json properties = {{"event", integer}, {"operation", operation}, {"start", integer}, {"end", integer},
				{"channel", integer},
				{"samples",
					{{"type", "array"}, {"minItems", 1}, {"maxItems", 65536},
						{"items", {{"type", "number"}, {"minimum", -1}, {"maximum", 1}}}}},
				{"sharedCopies", {{"type", "string"}, {"enum", {"newVersion", "all"}}}}};
			const Json mediaSchema =
				objectSchema({{"id", integer}, {"path", {{"type", "string"}}}, {"sampleRate", {{"type", "number"}}},
								 {"channels", integer}, {"length", integer}},
					{"path", "sampleRate", "channels", "length"});
			Json completion = properties;
			completion.update({{"revision", integer}, {"inserted", integer}, {"media", mediaSchema},
				{"clipboard", mediaSchema}, {"pasteMedia", mediaSchema}, {"processes", {{"type", "array"}}}});
			const Json completionSchema =
				objectSchema(completion, {"event", "operation", "start", "end", "revision", "inserted"});
			const Json resultSchema =
				objectSchema({{"clip", integer}, {"media", integer}, {"length", integer}, {"copied", integer}});
			auto clipboard = std::make_shared<std::shared_ptr<ProcessClipboard>>();
			model.addEdit(engine,
				{"sampleEditor.applyProcess", 1,
					"Internal Process job edit: applies the rendered media at revision as one undo step. Moves clip "
					"ranges "
					"and event references with the replacement from start to end and inserted frames. Engine-posted "
					"work only. "
					"Emits media.added, clip.added or clip.changed, audioEvent.changed/removed and track.changed; "
					"returns clip, media, length.",
					completionSchema, resultSchema, false},
				"Process clip range",
				[&model](Project& project, CommandContext& context) { return applyProcess(project, model, context); });
			engine.registerCommand({"sampleEditor.finishProcess", 1,
									   "Internal Process job completion. Applies an edit, then replaces the clipboard "
									   "for Cut or Copy only after "
									   "success. Engine-posted work only; clients use sampleEditor.process. Returns "
									   "clip, media, length or copied frames.",
									   completionSchema, resultSchema, false},
				[clipboard](CommandContext& context)
				{
					require(context.internal(), "only a Process job can finish its result");
					const Json& parameters = context.parameters();
					std::shared_ptr<ProcessClipboard> copied;
					if (parameters.contains("clipboard"))
					{
						copied = std::make_shared<ProcessClipboard>();
						const Json& file = parameters.at("clipboard");
						copied->media = {0, file.at("path").get<std::string>(), file.at("sampleRate").get<double>(),
							file.at("channels").get<int>(), file.at("length").get<time::Samples>(), std::nullopt};
						copied->path = std::filesystem::u8path(copied->media.path);
					}
					Json result = parameters.at("operation") == "copy"
						? Json{{"copied", copied->media.length}}
						: context.call("sampleEditor.applyProcess", parameters);
					if (copied)
						*clipboard = std::move(copied);
					return result;
				});
			engine.registerCommand(
				{"sampleEditor.process", 3,
					"Basic Commands on a clip range (reference manual pp. 619-620). event "
					"identifies the clip; start/end are "
					"clip frames, start before end. operation: cut copies then closes the gap, copy "
					"replaces the engine audio "
					"clipboard without undo, paste replaces the range, delete closes the gap, "
					"insertSilence inserts the range's "
					"length at its start. draw replaces start..end with samples in one zero-based channel, "
					"one sample per frame (at most 65536, -1 to 1), preserving timing and the other channels. "
					"Drawing corresponds to the Draw tool (reference manual p. 634) and preserves warped clips' "
					"definition grids and warp anchors. sharedCopies is required "
					"for shared clips: newVersion "
					"edits only this event, all edits "
					"all copies, including inactive track versions. Sampler tracks and drum pads count as users too. "
					"Without another user, omitting sharedCopies edits the clip in place and keeps its region ids. "
					"Locked events/parts and frozen "
					"tracks refuse edits. Warp markers in front of the edit stay; a marker goes at the splice, at the "
					"target where the edit's start is heard, when the stretch changes there. Markers behind move by "
					"the clip's change in length in position and target and keep their sections' stretch; the section "
					"between the splice and the next marker takes up the difference, and if that would leave the "
					"real-time range, that marker is dropped for the next one or the clip's end, or the last section "
					"takes the difference. The tempo stays; the grid start and edited beats in front of the edit "
					"stay, those behind move by the change in length, and those inside replaced audio are removed, "
					"the grid start collapsing to the splice. Insert Silence adds a marker at its start and one at "
					"its end, as many frames apart in both, so the silence plays its own length and everything behind "
					"it moves by that. Paste plays the pasted audio between markers at the splice, spanning the "
					"replaced audio's heard length plus the clip's change in length, clamped to the real-time range, "
					"with the last section taking the difference. Event fades follow played time through the old and "
					"new warp. Paste converts to the "
					"target's "
					"sample rate and default speaker arrangement, using engine downmix gains and unity mono "
					"duplication. "
					"Unknown channel counts map by index with silent extra channels. Each edit other than Copy adds a "
					"process to the clip's offline processing stack (offline-processing.md) and renders the stack from "
					"its source into new float WAV files in the media folder (for a project without a file, the folder "
					"its recordings go to, refused without that folder) as a cancellable job; returns job (its result: "
					"clip, media, length or copied frames). One undo step per edit; original files stay intact, and "
					"removing the process brings the original audio back. A clip with an extension refuses the edits. "
					"Fails if the project changes during an edit. Clipboard survives undo and project changes. Not "
					"usable inside history.transaction.",
					objectSchema(properties, {"event", "operation", "start", "end"}),
					objectSchema({{"job", Jobs::schema()}}, {"job"}), false},
				[&model, &engine, clipboard](CommandContext& context)
				{
					Json parameters = context.parameters();
					const Project& project = model.project();
					const AudioEvent* event = eventOf(project, parameters.at("event").get<ObjectId>());
					require(event != nullptr, "no audio event");
					const Clip& clip = project.clips.at(event->clip);
					const MediaFile played = project.media.at(clip.media);
					const std::string operation = parameters.at("operation").get<std::string>();
					const bool copy = operation == "copy";
					ProcessRange range{
						parameters.at("start").get<time::Samples>(), parameters.at("end").get<time::Samples>(), 0};
					require(range.start < range.end && range.end <= played.length,
						"range must lie within the clip, start before end");
					if (operation == "draw")
					{
						require(
							parameters.contains("channel") && parameters.at("channel").get<int64_t>() < played.channels,
							"draw requires a channel in the clip");
						require(parameters.contains("samples") &&
								parameters.at("samples").size() == static_cast<size_t>(range.end - range.start),
							"draw sample count must match the range");
					}
					else
					{
						require(!parameters.contains("samples") && !parameters.contains("channel"),
							"samples and channel require draw");
					}
					parameters["revision"] = context.call("project.revision").at("revision");
					if (copy)
					{
						parameters["inserted"] = 0;
						const std::filesystem::path folder = model.writeFolder();
						require(!folder.empty(), "there is no folder for the processed audio: save the project first");
						return engine.startJob("sampleEditor.process",
							[source = played, range, folder = folder, parameters = std::move(parameters)](
								JobContext& job) mutable
							{
								std::vector<std::string> written;
								ProcessProgress progress{0, range.end - range.start};
								try
								{
									job.progress(0.0, source.path);
									job.checkCancelled();
									parameters["clipboard"] = toJson(
										writeCopyFile(source, range.start, range.end, folder, job, written, progress));
									job.checkCancelled();
									return job.command("sampleEditor.finishProcess", parameters);
								}
								catch (...)
								{
									removeFiles(written);
									throw;
								}
							});
					}
					require(extensionOf(clip) == nullptr,
						"the clip has an extension: remove it first (extension.remove) or make it permanent");
					require(clipUsers(project, clip.id) <= 1 || parameters.contains("sharedCopies"),
						"choose sharedCopies: newVersion or all");
					checkProcess(project, *event, parameters.value("sharedCopies", std::string("all")) == "all");
					const std::shared_ptr<ProcessClipboard> paste = operation == "paste" ? *clipboard : nullptr;
					require(operation != "paste" || paste != nullptr, "the audio clipboard is empty");
					const MediaFile& source = project.media.at(clip.sourceMedia != 0 ? clip.sourceMedia : clip.media);
					const OfflineMediaMap refs = offlineMedia(project, clip.processes);
					const OfflineFrames frames(clip.processes, source.length, source.sampleRate, &refs);
					OfflineProcess process;
					process.type = operation;
					if (operation == "insertSilence")
					{
						process.start = frames.toPosition(static_cast<double>(range.start));
						process.end = process.start;
						process.settings =
							Json{{"length", range.end - range.start}, {"sampleRate", source.sampleRate}}.dump();
						range.inserted = range.end - range.start;
						range.end = range.start;
					}
					else
					{
						process.start = frames.toPosition(static_cast<double>(range.start));
						process.end = frames.toPosition(static_cast<double>(range.end));
						if (operation == "draw")
						{
							std::vector<float> samples;
							samples.reserve(static_cast<size_t>(range.end - range.start));
							for (const Json& sample : parameters.at("samples"))
								samples.push_back(sample.get<float>());
							process.settings = Json{{"channel", parameters.at("channel").get<int64_t>()},
								{"sampleRate", source.sampleRate}, {"length", static_cast<int64_t>(samples.size())},
								{"samples",
									encodeSampleData(
										samples)}}.dump();
						}
						else if (operation == "paste")
						{
							process.settings = Json{{"media", 0}}.dump();
							range.inserted = Resampler::outputLength(
								paste->media.length, paste->media.sampleRate, source.sampleRate);
						}
						else
						{
							process.settings = "{}";
						}
					}
					std::vector<OfflineProcess> stack = clip.processes;
					stack.push_back(process);
					OfflineMediaMap renderMedia = refs;
					if (operation == "paste")
						renderMedia[0] = paste->media;
					require(OfflineFrames(stack, source.length, source.sampleRate, &renderMedia).length <=
							time::g_maxPosition,
						"the edited clip exceeds the maximum length");
					parameters["start"] = range.start;
					parameters["end"] = range.end;
					parameters["inserted"] = range.inserted;
					const std::filesystem::path folder = model.writeFolder();
					require(!folder.empty(), "there is no folder for the processed audio: save the project first");
					std::optional<OfflineRenderPrefix> prefix =
						renderedPrefix(project, clip, stack, source, renderMedia);
					return engine.startJob("sampleEditor.process",
						[&engine, source, played, stack = std::move(stack), folder = folder,
							parameters = std::move(parameters), operation, range, paste,
							renderMedia = std::move(renderMedia), prefix = std::move(prefix)](JobContext& job) mutable
						{
							std::vector<std::string> owned;
							std::vector<std::string> rendered;
							try
							{
								job.progress(0.0, source.path);
								job.checkCancelled();
								if (operation == "cut")
								{
									ProcessProgress progress{0, range.end - range.start};
									progress.base = 0.0;
									progress.span = 0.4;
									parameters["clipboard"] = toJson(
										writeCopyFile(played, range.start, range.end, folder, job, owned, progress));
								}
								if (operation == "paste")
								{
									std::filesystem::create_directories(folder);
									const std::filesystem::path target = createFreeFile(folder, "Pasted Audio.wav");
									std::error_code error;
									std::filesystem::copy_file(paste->media.path, target,
										std::filesystem::copy_options::overwrite_existing, error);
									require(!error, "can't write the pasted audio: " + error.message());
									owned.push_back(target.u8string());
									MediaFile pasted = paste->media;
									pasted.path = target.u8string();
									renderMedia[0] = pasted;
									parameters["pasteMedia"] =
										Json{{"path", pasted.path}, {"sampleRate", pasted.sampleRate},
											{"channels", pasted.channels}, {"length", pasted.length}};
								}
								const double base = operation == "cut" ? 0.4 : 0.0;
								const double span = operation == "cut" ? 0.55 : 0.95;
								const MediaFile output = renderProcesses(engine, job, source, stack, folder, rendered,
									renderMedia, base, span, prefix ? &*prefix : nullptr);
								parameters["media"] = toJson(output);
								Json processes = Json::array();
								for (const OfflineProcess& each : stack)
									processes.push_back(toJson(each));
								parameters["processes"] = std::move(processes);
								return job.command("sampleEditor.finishProcess", parameters);
							}
							catch (...)
							{
								removeFiles(owned);
								removeFiles(rendered);
								throw;
							}
						});
				});
		}

	}

	void registerSampleEditorCommands(ProjectModel& model, Engine& engine)
	{
		registerProcessCommands(model, engine);
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		const Json string = {{"type", "string"}};
		const Json boolean = {{"type", "boolean"}};
		const Json guideSchema =
			objectSchema({{"start", integer}, {"end", integer}, {"notes", {{"type", "array"}, {"items", integer}}}},
				{"start", "end", "notes"});
		Json properties = {{"open", boolean}, {"event", integer}, {"clip", integer}, {"track", integer},
			{"media", integer}, {"length", integer}, {"offset", integer}, {"eventLength", integer},
			{"clipStart", integer}, {"ratio", number}, {"selectionStart", integer}, {"selectionEnd", integer},
			{"scaleGuides", {{"type", "array"}, {"items", guideSchema}}}};
		properties.update(scaleAssistantProperties());
		std::vector<std::string> required = {"open", "event", "clip", "track", "media", "length", "offset",
			"eventLength", "clipStart", "ratio", "selectionStart", "selectionEnd", "scaleGuides"};
		const std::vector<std::string> scaleRequired = scaleAssistantRequired();
		required.insert(required.end(), scaleRequired.begin(), scaleRequired.end());
		const Json viewSchema = objectSchema(std::move(properties), required);
		const std::string viewText =
			"The view: open; event, the audio event it shows, with its clip, track and media file (0 while it shows "
			"none, or its event is gone: an undo brings it back); length, the clip's length in sample frames; offset "
			"and eventLength, the section of the clip the event plays (clip frames); clipStart, the project sample "
			"where the clip's frame 0 would play, and ratio, project samples per clip frame, so frame f plays at "
			"clipStart + f * ratio; selectionStart and selectionEnd, the selection range in clip frames, none while "
			"they are the same. The Scale Assistant's settings, shared with the MIDI editors (reference manual pp. "
			"661, 671-673, 677-679): useEditorScale and scale, the editor scale (root 0 is C, type as "
			"midi.transpose's); "
			"useChordTrack and chordTrackMode, chords, scales or chordsAndScales (both); showScaleNoteGuides; and "
			"snapPitchEditing. scaleGuides are the pitch classes the active scale or the chord track allows over "
			"clip frames, each {start, end, notes}: the editor scale throughout, or the chord track's events at "
			"their places. View state: no undo steps, not saved, and a new or loaded project closes it.";
		auto views = std::make_shared<SampleView>();
		const auto store = [views, &model](const SampleView& view, CommandContext& context)
		{
			*views = view;
			views->project = model.openedRevision();
			Json result = viewJson(model, *views);
			context.emit("sampleEditor.changed", result);
			return result;
		};

		engine.registerCommand(
			{"sampleEditor.get", 1, "What the sample editor shows. " + viewText, objectSchema({}), viewSchema, true},
			[views, &model](CommandContext&) { return viewJson(model, current(*views, model)); });

		engine.registerCommand(
			{"sampleEditor.open", 1,
				"Opens the sample editor (reference manual p. 613) with an audio event, such as the one double-clicked "
				"or selected in the project window, or shows that event in it if it is open; the selection range goes. "
				"Emits sampleEditor.changed. " +
					viewText,
				objectSchema({{"event", integer}}, {"event"}), viewSchema, false},
			[views, &model, store](CommandContext& context)
			{
				const auto id = context.parameters().at("event").get<ObjectId>();
				require(eventOf(model.project(), id) != nullptr, "no audio event " + std::to_string(id));
				SampleView view = current(*views, model);
				view.open = true;
				if (view.event != id)
					view.selectionStart = view.selectionEnd = 0;
				view.event = id;
				return store(view, context);
			});

		engine.registerCommand(
			{"sampleEditor.set", 1,
				"Changes the open sample editor's selection range (reference manual pp. 618, 635). select: all (the "
				"whole clip), none, event (the section the event plays) or loop (between the locators, within the "
				"clip; none if they are outside it). Or selectionStart and selectionEnd, in clip frames, from 0 to the "
				"clip's length; one of them alone keeps the other. With zeroCrossing (Snap to Zero Crossing), both "
				"ends move to the nearest frame within 50 ms where the audio crosses zero. It also sets the Scale "
				"Assistant's settings shared with the MIDI editors: useEditorScale, scale, useChordTrack, "
				"chordTrackMode, showScaleNoteGuides and snapPitchEditing; useEditorScale and useChordTrack exclude "
				"each other, and turning one on turns the other off. Emits scaleAssistant.changed when they change, "
				"and "
				"sampleEditor.changed. " +
					viewText,
				objectSchema({{"select", {{"type", "string"}, {"enum", {"all", "none", "event", "loop"}}}},
					{"selectionStart", integer}, {"selectionEnd", integer}, {"zeroCrossing", boolean},
					{"useEditorScale", {{"type", "boolean"}}},
					{"scale",
						{{"type", "object"},
							{"properties",
								{{"root", {{"type", "integer"}, {"minimum", 0}, {"maximum", 11}}},
									{"type", {{"type", "string"}, {"enum", midi::scaleTypeNames()}}}}},
							{"required", {"root", "type"}}, {"additionalProperties", false}}},
					{"useChordTrack", {{"type", "boolean"}}},
					{"chordTrackMode", {{"type", "string"}, {"enum", {"chords", "scales", "chordsAndScales"}}}},
					{"showScaleNoteGuides", {{"type", "boolean"}}}, {"snapPitchEditing", {{"type", "boolean"}}}}),
				viewSchema, false},
			[views, &model, store](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Project& project = model.project();
				SampleView view = current(*views, model);
				require(view.open, "the sample editor isn't open");
				const AudioEvent* event = eventOf(project, view.event);
				require(event != nullptr, "the sample editor shows no audio event");
				ScaleAssistantState scale = currentScaleAssistant(model.scaleAssistant(), model.openedRevision());
				bool scaleChanged = false;
				applyScaleAssistant(parameters, scale, scaleChanged);
				const time::Samples length = clipLength(project, *event);
				time::Samples start = parameters.value("selectionStart", view.selectionStart);
				time::Samples end = parameters.value("selectionEnd", view.selectionEnd);
				const std::string select = parameters.value("select", std::string());
				if (select == "all")
				{
					std::tie(start, end) = std::make_pair(time::Samples{0}, length);
				}
				else if (select == "none")
				{
					start = end = 0;
				}
				else if (select == "event")
				{
					std::tie(start, end) = std::make_pair(event->offset, event->offset + event->length);
				}
				else if (select == "loop")
				{
					const Json transport = context.call("transport.get", Json::object());
					const EventSpan span = eventSpan(project, *event);
					const auto frame = [&](const char* locator)
					{
						const auto at = transport.at(locator).get<time::Samples>();
						return event->offset +
							std::llround(eventFrames(project, *event, static_cast<double>(at - span.start)));
					};
					start = std::clamp<time::Samples>(frame("left"), 0, length);
					end = std::clamp<time::Samples>(frame("right"), 0, length);
					if (end <= start)
						start = end = 0;
				}
				require(start >= 0 && start <= end && end <= length,
					"the selection range must start before it ends, within the clip (0 to " + std::to_string(length) +
						" sample frames)");
				if (parameters.value("zeroCrossing", false) && start < end)
				{
					const MediaFile& media = project.media.at(project.clips.at(event->clip).media);
					start = zeroCrossingFrame(media, start, 0, length - 1);
					end = std::max(start, zeroCrossingFrame(media, end, 0, length - 1));
				}
				view.selectionStart = start;
				view.selectionEnd = end;
				if (scaleChanged)
				{
					scale.project = model.openedRevision();
					model.scaleAssistant() = scale;
					context.emit("scaleAssistant.changed", scaleAssistantJson(scale));
				}
				return store(view, context);
			});

		engine.registerCommand(
			{"sampleEditor.close", 1, "Closes the sample editor. Emits sampleEditor.changed. " + viewText,
				objectSchema({}), viewSchema, false},
			[store](CommandContext& context) { return store(SampleView(), context); });

		const Json regionSchema = objectSchema(
			{{"id", integer}, {"name", string}, {"start", integer}, {"end", integer}}, {"id", "name", "start", "end"});
		const Json regionResultSchema = objectSchema({{"clip", integer}, {"region", regionSchema}}, {"clip", "region"});
		model.addEdit(engine,
			{"clip.addRegion", 1,
				"Adds a region to a clip (Add Region, Event or Range as Region, reference manual pp. 620, 624-625): a "
				"named section of its audio, from start to end in the clip's sample frames, start before end; name "
				"defaults to Region and a number that no other region of the clip has in its name. A clip's regions "
				"are in its regions, by start. Emits clip.changed. Returns the clip's id and the region.",
				objectSchema({{"clip", integer}, {"start", integer}, {"end", integer}, {"name", string}},
					{"clip", "start", "end"}),
				regionResultSchema, false},
			"Add region",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = clipOf(project, parameters);
				const ClipRegion region{project.newId(), parameters.value("name", newRegionName(clip)),
					parameters.at("start").get<time::Samples>(), parameters.at("end").get<time::Samples>()};
				clip.regions.push_back(region);
				settle(project, clip, region);
				return regionResult(project, clip, region.id, context);
			});

		model.addEdit(engine,
			{"clip.setRegion", 1,
				"Renames a clip's region or moves its start or end (clip frames; reference manual p. 625); what isn't "
				"given stays. Emits clip.changed. Returns the clip's id and the region.",
				objectSchema(
					{{"clip", integer}, {"region", integer}, {"name", string}, {"start", integer}, {"end", integer}},
					{"clip", "region"}),
				regionResultSchema, false},
			"Change region",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = clipOf(project, parameters);
				ClipRegion& region = regionOf(clip, parameters);
				region.name = parameters.value("name", region.name);
				region.start = parameters.value("start", region.start);
				region.end = parameters.value("end", region.end);
				const ClipRegion changed = region;
				settle(project, clip, changed);
				return regionResult(project, clip, changed.id, context);
			});

		model.addEdit(engine,
			{"clip.removeRegion", 1,
				"Removes a region from a clip (Remove Region, reference manual p. 626). Emits clip.changed.",
				objectSchema({{"clip", integer}, {"region", integer}}, {"clip", "region"}),
				objectSchema({{"clip", integer}}, {"clip"}), false},
			"Remove region",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = clipOf(project, parameters);
				const ObjectId id = regionOf(clip, parameters).id;
				clip.regions.erase(std::remove_if(clip.regions.begin(), clip.regions.end(),
									   [id](const ClipRegion& region) { return region.id == id; }),
					clip.regions.end());
				return regionResult(project, clip, id, context);
			});
	}
}
