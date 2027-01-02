// SPDX-License-Identifier: GPL-3.0-or-later
// Hitpoints and slices (#143, reference manual pp. 636-647): the hitpoints are in the clip, so each command is one undo
// step and changes nothing if it fails (ProjectModel::addEdit). Detecting them reads the clip's whole file, so it runs
// as a job (analysis::OnsetDetector) that sets them with clip.setHitpoints; inserting or moving one measures the
// sound where it goes from a short read of the file on the command thread. What is made of them is made by the
// commands that make such things, run as part of event.fromHitpoints (ProjectModel::runEdit), so that it is one undo
// step with their events.
#include "engine/document/hitpoints.h"

#include "engine/analysis/onsets.h"
#include "engine/audio/playback.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/audioquantize.h"
#include "engine/document/chordtrack.h"
#include "engine/document/document.h"
#include "engine/document/lanes.h"
#include "engine/document/pitchsegments.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/warp.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	const std::vector<std::string>& hitpointBeatsNames()
	{
		static const std::vector<std::string> names = {
			"off", "1/1", "1/2", "1/4", "1/8", "1/16", "1/32", "1/4T", "1/8T", "1/16T"};
		return names;
	}

	std::string hitpointBeatsText(const std::optional<midi::NoteValue>& beats)
	{
		return beats ? midi::toString(*beats) : std::string("off");
	}

	bool parseHitpointBeats(const std::string& text, std::optional<midi::NoteValue>& beats)
	{
		beats.reset();
		if (text == "off")
			return true;
		const std::vector<std::string>& names = hitpointBeatsNames();
		if (std::find(names.begin() + 1, names.end(), text) == names.end())
			return false;
		beats = midi::noteValueFromString(text);
		return beats.has_value();
	}

	namespace
	{
		double warpedFrameAtMarkers(const Clip& clip, time::Samples length, double frame)
		{
			if (clip.warp.markers.empty())
				return frame;
			std::vector<dsp::WarpPoint> map{{0.0, 0.0}};
			for (const WarpMarker& marker : clip.warp.markers)
				if (static_cast<double>(marker.position) < static_cast<double>(length) &&
					static_cast<double>(marker.target) < static_cast<double>(length))
					map.push_back({static_cast<double>(marker.position), static_cast<double>(marker.target)});
			map.push_back({static_cast<double>(length), static_cast<double>(length)});
			return dsp::warpTarget(map, frame);
		}

		const AudioEvent* clipAnchorEvent(const Project& project, const Clip& clip)
		{
			const AudioEvent* playing = nullptr;
			const AudioEvent* inactive = nullptr;
			time::Ticks playingAt = 0;
			time::Ticks inactiveAt = 0;
			forEveryEventAndPart(
				project,
				[&](const AudioEvent& event, bool plays)
				{
					if (event.clip != clip.id)
						return;
					const time::Ticks at = time::toTicks(event.position, project.tempo, project.sampleRate);
					const AudioEvent*& chosen = plays ? playing : inactive;
					time::Ticks& chosenAt = plays ? playingAt : inactiveAt;
					if (chosen == nullptr || at < chosenAt)
					{
						chosen = &event;
						chosenAt = at;
					}
				},
				[](const AudioPart&, bool) {}, [](const MidiPart&, bool) {});
			return playing != nullptr ? playing : inactive;
		}

		// The distance in ticks from tick to the nearest grid line of step ticks that starts again at every bar.
		double distanceToGrid(const time::SignatureMap& signatures, double tick, double step)
		{
			if (!(step > 0.0))
				return std::numeric_limits<double>::infinity();
			const auto floored = static_cast<time::Ticks>(std::floor(tick));
			const int64_t bar = signatures.toBarsBeats(floored).bar;
			double best = std::numeric_limits<double>::infinity();
			for (int64_t b = bar - 1; b <= bar + 1; ++b)
			{
				const auto start = static_cast<double>(signatures.barStart(b));
				const double length = static_cast<double>(signatures.barStart(b + 1)) - start;
				if (!(length > 0.0))
					continue;
				const double index = std::floor((tick - start) / step);
				for (const double k : {index, index + 1.0})
				{
					if (k < 0.0)
						continue;
					const double offset = k * step;
					if (offset >= length)
						continue;
					best = std::min(best, std::abs(tick - (start + offset)));
				}
			}
			return best;
		}
	}

	std::vector<bool> activeHitpoints(const Project& project, const Clip& clip)
	{
		const HitpointFilter& filter = clip.hitpointFilter;
		std::vector<bool> active(clip.hitpoints.size(), false);
		std::optional<time::Samples> last; // the one before that counts
		std::optional<time::SignatureMap> clipSignatures;
		const time::SignatureMap* signatures = &project.signatures;
		if (filter.beats && clip.warp.musical)
		{
			clipSignatures.emplace(time::TimeSignature{std::clamp(clip.warp.beatsPerBar, 1, 64), 4});
			signatures = &*clipSignatures;
		}
		const double step = filter.beats ? static_cast<double>(filter.beats->ticks()) : 0.0;
		const double tolerance = filter.beatsTolerance / 100.0 * step;
		const AudioEvent* anchor = filter.beats && !clip.warp.musical ? clipAnchorEvent(project, clip) : nullptr;
		const auto onBeats = [&](time::Samples frame)
		{
			if (!filter.beats)
				return true;
			double tick = 0.0;
			if (clip.warp.musical)
			{
				tick = definitionBeatAt(project, clip, static_cast<double>(frame)) *
					static_cast<double>(time::g_ticksPerQuarter);
			}
			else if (anchor != nullptr)
			{
				const double samples = static_cast<double>(eventSpan(project, *anchor).start) +
					eventSamples(project, *anchor, static_cast<double>(frame - anchor->offset));
				tick = project.tempo.toTicksExact(samples / project.sampleRate);
			}
			else
			{
				const MediaFile& media = project.media.at(clip.media);
				const double warped = warpedFrameAtMarkers(clip, media.length, static_cast<double>(frame));
				tick = project.tempo.toTicksExact(warped * clip.warp.stretch / media.sampleRate);
			}
			return distanceToGrid(*signatures, tick, step) <= tolerance + (1e-9 * step);
		};
		for (size_t i = 0; i < clip.hitpoints.size(); ++i)
		{
			const Hitpoint& hitpoint = clip.hitpoints[i];
			if (hitpoint.disabled)
				continue;
			if (!hitpoint.locked &&
				(hitpoint.peak < filter.threshold || hitpoint.intensity < filter.intensity ||
					(last && hitpoint.position - *last < filter.minimumLength) || !onBeats(hitpoint.position)))
				continue;
			active[i] = true;
			last = hitpoint.position;
		}
		return active;
	}

	std::map<ObjectId, std::vector<bool>> beatFilterStates(const Project& project)
	{
		std::map<ObjectId, std::vector<bool>> states;
		for (const auto& [id, clip] : project.clips)
			if (clip.hitpointFilter.beats)
				states.emplace(id, activeHitpoints(project, clip));
		return states;
	}

	void announceBeatFilterChanges(const std::map<ObjectId, std::vector<bool>>& before,
		const std::map<ObjectId, Clip>& beforeClips, const Project& project, CommandContext& context)
	{
		for (const auto& [id, active] : before)
		{
			const auto found = project.clips.find(id);
			if (found == project.clips.end() || !found->second.hitpointFilter.beats)
				continue;
			const auto old = beforeClips.find(id);
			if (old == beforeClips.end() || !(old->second == found->second))
				continue; // the edit itself announces the clip, with its new active flags
			if (activeHitpoints(project, found->second) == active)
				continue;
			context.emit("clip.changed", {{"clip", toJson(project, found->second)}});
		}
	}

	namespace
	{
		constexpr size_t g_readFrames = 65536;
		constexpr double g_defaultVelocity = 100.0 / 127.0;
		constexpr int g_defaultPitch = 36; // C1
		constexpr time::Ticks g_defaultNoteLength = time::g_ticksPerQuarter / 4;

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

		Clip& clipOf(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("clip").get<ObjectId>();
			const auto found = project.clips.find(id);
			require(found != project.clips.end(), "no clip " + std::to_string(id));
			return found->second;
		}

		time::Samples clipLength(const Project& project, const Clip& clip)
		{
			return project.media.at(clip.media).length;
		}

		Hitpoint& hitpointAt(Clip& clip, time::Samples position)
		{
			const auto found = std::find_if(clip.hitpoints.begin(), clip.hitpoints.end(),
				[position](const Hitpoint& hitpoint) { return hitpoint.position == position; });
			require(found != clip.hitpoints.end(),
				"clip " + std::to_string(clip.id) + " has no hitpoint at " + std::to_string(position));
			return *found;
		}

		// Checks where a hitpoint goes and keeps them by position.
		void settle(const Project& project, Clip& clip, time::Samples position)
		{
			const time::Samples length = clipLength(project, clip);
			require(position >= 0 && position < length,
				"a hitpoint must be within the clip (0 to " + std::to_string(length - 1) + ")");
			std::stable_sort(clip.hitpoints.begin(), clip.hitpoints.end(),
				[](const Hitpoint& a, const Hitpoint& b) { return a.position < b.position; });
			const auto twice = std::adjacent_find(clip.hitpoints.begin(), clip.hitpoints.end(),
				[](const Hitpoint& a, const Hitpoint& b) { return a.position == b.position; });
			require(twice == clip.hitpoints.end(),
				"clip " + std::to_string(clip.id) + " has a hitpoint at " + std::to_string(position) + " already");
		}

		Json hitpointsResult(const Project& project, const Clip& clip, CommandContext& context)
		{
			Json json = toJson(project, clip);
			Json hitpoints = json.at("hitpoints");
			context.emit("clip.changed", {{"clip", std::move(json)}});
			return {{"clip", clip.id}, {"hitpoints", std::move(hitpoints)}};
		}

		// Hitpoints as clip.setHitpoints takes them, without active, which the filter changes.
		Json settableJson(const std::vector<Hitpoint>& hitpoints)
		{
			Json json = Json::array();
			for (const Hitpoint& hitpoint : hitpoints)
				json.push_back({{"position", hitpoint.position}, {"peak", hitpoint.peak},
					{"intensity", hitpoint.intensity}, {"locked", hitpoint.locked}, {"disabled", hitpoint.disabled}});
			return json;
		}

		// The hitpoints clip.setHitpoints is given, unchecked.
		std::vector<Hitpoint> givenHitpoints(const Json& json)
		{
			std::vector<Hitpoint> hitpoints;
			hitpoints.reserve(json.size());
			for (const Json& given : json)
				hitpoints.push_back({given.at("position").get<time::Samples>(), given.at("peak").get<double>(),
					given.at("intensity").get<double>(), given.value("locked", false), given.value("disabled", false)});
			return hitpoints;
		}

		// The sound at a frame of a media file, as the detection measures the onsets it finds.
		analysis::Onset measure(const MediaFile& media, time::Samples position)
		{
			try
			{
				const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(media.path);
				const auto channels = static_cast<size_t>(std::max(reader->info().channels, 1));
				const time::Samples from =
					std::max<time::Samples>(0, position - analysis::OnsetDetector::lead(media.sampleRate));
				// Through the frame after the window, as the detection measures an onset.
				const auto count =
					static_cast<size_t>(position - from + analysis::OnsetDetector::window(media.sampleRate) + 1);
				std::vector<float> buffer(count * channels);
				reader->seek(from);
				const size_t read = reader->read(buffer.data(), count);
				return analysis::OnsetDetector::measure(media.sampleRate, reader->info().channels, buffer.data(), read,
					static_cast<size_t>(position - from));
			}
			catch (const AudioFileError& error)
			{
				throw CommandError("can't read " + media.path + ": " + error.what());
			}
		}

		// Gives a hitpoint inserted or moved by hand the peak and intensity of the sound where it is, so that the
		// filters and MIDI notes' velocities treat it as if detected there (#753). The intensity is relative to the
		// sharpest the detection found: the rise at the clip's other hitpoint of the highest intensity, preferring
		// detected (unlocked) ones, whose intensity isn't capped at 1, divided by that intensity; without one, the
		// hitpoint is the sharpest if its level rises at all.
		void measureHitpoint(const Project& project, const Clip& clip, Hitpoint& hitpoint)
		{
			const MediaFile& media = project.media.at(clip.media);
			const analysis::Onset sound = measure(media, hitpoint.position);
			const auto better = [](const Hitpoint& other, const Hitpoint* than)
			{
				if (than == nullptr || other.locked != than->locked)
					return than == nullptr || !other.locked;
				return other.intensity > than->intensity;
			};
			const Hitpoint* reference = nullptr;
			for (const Hitpoint& other : clip.hitpoints)
				if (&other != &hitpoint && other.intensity > 0.0 && better(other, reference))
					reference = &other;
			double sharpest = 0.0;
			if (reference != nullptr)
				sharpest = measure(media, reference->position).rise / reference->intensity;
			const double rise = std::max(sound.rise, 0.0);
			hitpoint.peak = sound.peak;
			if (sharpest > 0.0)
				hitpoint.intensity = std::min(rise / sharpest, 1.0);
			else
				hitpoint.intensity = rise > 0.0 ? 1.0 : 0.0;
		}

		// The hitpoints that count from frame from to before to, by position.
		std::vector<const Hitpoint*> counting(
			const Project& project, const Clip& clip, time::Samples from, time::Samples to)
		{
			const std::vector<bool> active = activeHitpoints(project, clip);
			std::vector<const Hitpoint*> found;
			for (size_t i = 0; i < clip.hitpoints.size(); ++i)
				if (active[i] && clip.hitpoints[i].position >= from && clip.hitpoints[i].position < to)
					found.push_back(&clip.hitpoints[i]);
			return found;
		}

		// Where a clip frame of an event plays, in project samples.
		time::Samples sampleOf(const Project& project, const AudioEvent& event, time::Samples frame)
		{
			const EventSpan span = eventSpan(project, event);
			return span.start + std::llround(eventSamples(project, event, static_cast<double>(frame - event.offset)));
		}

		time::Ticks ticksOf(const Project& project, time::Samples sample)
		{
			return project.tempo.toTicks(sample, project.sampleRate);
		}

		// A project sample in a track's time base.
		int64_t inTrack(const Project& project, ObjectId track, time::Samples sample)
		{
			return time::rebase({time::TimeBase::Linear, sample}, project.trackById.at(track).timeBase, project.tempo,
				project.sampleRate)
				.value;
		}
	}

	namespace
	{
		// The job owns its files until the completion command succeeds, including its render-lock checks.
		struct SliceFiles
		{
			std::vector<std::filesystem::path> paths;
			bool keep = false;
			~SliceFiles()
			{
				if (!keep)
					for (const auto& path : paths)
					{
						std::error_code ignored;
						std::filesystem::remove(path, ignored);
					}
			}
		};

		void stretchSlice(Project& project, AudioEvent& event, time::Samples duration,
			const std::filesystem::path& folder, SliceFiles& files, CommandContext& context, JobContext& job)
		{
			const auto map = playedMap(project, event);
			const Clip source = playedClip(project, event, ChordFollower(project, event.track), map);
			const MediaFile& media = project.media.at(source.media);
			const bool processed = warped(source) || playsPitchEdits(source, event);
			const auto edges = warpedClipEdges(source, media.length, map);
			const GainRamp fadeIn{edges.start, edges.fadeInEnd, source.fadeIn, false};
			const GainRamp fadeOut{edges.fadeOutStart, edges.end, source.fadeOut, true};
			auto reader = AudioFileReader::open(media.path);
			const dsp::StretchAlgorithm algorithm = playedAlgorithm(source, event, stretchAlgorithm(source.warp));
			if (processed)
				reader = std::make_unique<dsp::WarpReader>(std::move(reader), map, algorithm,
					withPitchEdits(source, map, {}), 0, withFormantEdits(source, map),
					withGainEdits(source, map, media.sampleRate));
			else
				reader->seek(event.offset);
			const auto inputFrames = processed ? reader->info().frames : event.length;
			const auto outputFrames =
				std::llround(static_cast<double>(duration) * media.sampleRate / project.sampleRate);
			dsp::StretchSettings settings;
			settings.ratio = static_cast<double>(outputFrames) / static_cast<double>(inputFrames);
			settings.sampleRate = media.sampleRate;
			settings.preset = algorithm.preset;
			settings.spectral = algorithm.spectral;
			// Without the clip's formant shift: what a warped clip plays has it already, and others play without.
			const dsp::StretchLimits limits = dsp::stretchLimits(settings.preset, settings.mode);
			require(settings.ratio >= limits.minRatio && settings.ratio <= limits.maxRatio,
				"the stretch ratio must be between 0.1 and " + std::to_string(std::lround(limits.maxRatio)));
			const auto channels = static_cast<size_t>(reader->info().channels);
			std::vector<std::vector<float>> input(channels, std::vector<float>(static_cast<size_t>(inputFrames)));
			constexpr size_t block = 4096;
			std::vector<float> buffer(block * channels);
			for (time::Samples at = 0; at < inputFrames;)
			{
				job.checkCancelled();
				const size_t got =
					reader->read(buffer.data(), static_cast<size_t>(std::min<time::Samples>(block, inputFrames - at)));
				require(got != 0, "file ends before the slice");
				for (size_t i = 0; i < got; ++i)
				{
					const auto frame = at + static_cast<time::Samples>(i);
					const double gain = (edges.fadeInEnd > edges.start ? fadeIn.gainAt(frame) : 1.0) *
						(edges.end > edges.fadeOutStart ? fadeOut.gainAt(frame) : 1.0);
					for (size_t c = 0; c < channels; ++c)
						input[c][static_cast<size_t>(frame)] = buffer[(i * channels) + c] * static_cast<float>(gain);
				}
				at += static_cast<time::Samples>(got);
			}
			const auto output = dsp::stretch(input, settings, [&job] { job.checkCancelled(); });
			std::filesystem::create_directories(folder);
			const auto path = createFreeFile(folder, "Closed Gap.wav");
			files.paths.push_back(path);
			WriteOptions options;
			options.sampleFormat = SampleFormat::Float32;
			options.sampleRate = media.sampleRate;
			options.channels = static_cast<int>(channels);
			const auto writer = AudioFileWriter::create(path.u8string(), options);
			for (size_t at = 0; at < output.front().size(); at += block)
			{
				job.checkCancelled();
				const size_t count = std::min(block, output.front().size() - at);
				for (size_t i = 0; i < count; ++i)
					for (size_t c = 0; c < channels; ++c)
						buffer[(i * channels) + c] = output[c][at + i];
				writer->write(buffer.data(), count);
			}
			writer->close();
			const MediaFile rendered{project.newId(), path.u8string(), media.sampleRate, static_cast<int>(channels),
				outputFrames, std::nullopt};
			project.media[rendered.id] = rendered;
			context.emit("media.added", {{"media", toJson(rendered)}});
			Clip clip;
			clip.id = project.newId();
			clip.media = rendered.id;
			clip.name = source.name + " Flattened";
			clip.folder = source.folder;
			project.clips[clip.id] = clip;
			context.emit("clip.added", {{"clip", toJson(project, clip)}});
			const auto moved = [&map, &settings](time::Samples frame)
			{ return std::llround(dsp::warpTarget(map, static_cast<double>(frame)) * settings.ratio); };
			for (auto& point : event.volumeCurve)
				point.position = moved(point.position);
			if (event.snapPoint)
				event.snapPoint = moved(*event.snapPoint);
			event.clip = clip.id;
			event.offset = 0;
			event.length = outputFrames;
			event.quantizeOrigin.reset();
			event.sliceOrigin.reset();
			event.slicedFrom = 0;
			context.emit("audioEvent.changed", {{"event", toJson(event)}});
		}

		Json stretchGaps(Project project, const std::vector<ObjectId>& events, const std::filesystem::path& folder,
			uint64_t revision, JobContext& job)
		{
			SliceFiles files;
			Json renders = Json::array();
			const Json empty = Json::object();
			CommandContext context(empty); // Only the captured project changes on this thread.
			job.progress(0.0, "Closing gaps");
			for (size_t i = 1; i < events.size(); ++i)
			{
				job.checkCancelled();
				AudioEvent& a = project.audioEvents.at(events[i - 1]);
				const AudioEvent& b = project.audioEvents.at(events[i]);
				const EventSpan first = eventSpan(project, a);
				const EventSpan next = eventSpan(project, b);
				if (a.track == b.track && a.part == b.part && a.lane == b.lane && first.end < next.start)
				{
					stretchSlice(project, a, next.start - first.start, folder, files, context, job);
					renders.push_back(
						{{"event", a.id}, {"media", toJson(project.media.at(project.clips.at(a.clip).media))},
							{"volumeCurve", toJson(a.volumeCurve)},
							{"snapPoint", a.snapPoint ? Json(*a.snapPoint) : Json(nullptr)}});
				}
				job.progress(static_cast<double>(i) / static_cast<double>(events.size()), "Closing gaps");
			}
			job.checkCancelled();
			Json result =
				job.command("event.applyClosedGaps", {{"revision", revision}, {"renders", std::move(renders)}});
			files.keep = true;
			return result;
		}

		void registerSliceEdits(ProjectModel& model, Engine& engine)
		{
			const Json ids = {{"type", "array"}, {"items", {{"type", "integer"}}}};
			const Json integer = {{"type", "integer"}};
			const Json number = {{"type", "number"}};
			const Json media = objectSchema({{"id", integer}, {"path", {{"type", "string"}}}, {"sampleRate", number},
												{"channels", integer}, {"length", integer}},
				{"path", "sampleRate", "channels", "length"});
			const Json points = {{"type", "array"},
				{"items",
					objectSchema({{"position", integer}, {"volume", number}, {"curve", number}},
						{"position", "volume", "curve"})}};
			const Json render = objectSchema({{"event", integer}, {"media", media}, {"volumeCurve", points},
												 {"snapPoint", {{"type", {"integer", "null"}}}}},
				{"event", "media", "volumeCurve", "snapPoint"});
			model.addEdit(engine,
				{"event.applyClosedGaps", 1,
					"Internal completion for Close Gaps (Time Stretch). Applies renders only at the captured project "
					"revision, as one undo step; engine-posted work only. Each render identifies an event, its new "
					"media, volumeCurve and nullable snapPoint. Emits media.added, clip.added and audioEvent.changed; "
					"returns the changed events. Clients use event.closeGaps with mode timeStretch.",
					objectSchema({{"revision", integer}, {"renders", {{"type", "array"}, {"items", render}}}},
						{"revision", "renders"}),
					objectSchema({{"events", ids}}, {"events"}), false},
				"Close gaps",
				[](Project& project, CommandContext& context)
				{
					require(context.internal(), "only a Close Gaps job can apply its result");
					require(context.call("project.revision").at("revision") == context.parameters().at("revision"),
						"project changed meanwhile; close gaps again");
					Json changed = Json::array();
					for (const Json& item : context.parameters().at("renders"))
					{
						AudioEvent& event = project.audioEvents.at(item.at("event").get<ObjectId>());
						Clip clip;
						const Clip& source = project.clips.at(event.clip);
						clip.name = source.name + " Flattened";
						clip.folder = source.folder;
						const Json& file = item.at("media");
						const MediaFile rendered{project.newId(), file.at("path").get<std::string>(),
							file.at("sampleRate").get<double>(), file.at("channels").get<int>(),
							file.at("length").get<time::Samples>(), std::nullopt};
						project.media[rendered.id] = rendered;
						clip.id = project.newId();
						clip.media = rendered.id;
						project.clips[clip.id] = clip;
						event.clip = clip.id;
						event.offset = 0;
						event.length = rendered.length;
						event.volumeCurve = volumeCurveFromJson(item.at("volumeCurve"));
						event.snapPoint = item.at("snapPoint").is_null()
							? std::nullopt
							: std::optional<time::Samples>(item.at("snapPoint").get<time::Samples>());
						event.quantizeOrigin.reset();
						event.sliceOrigin.reset();
						event.slicedFrom = 0;
						context.emit("media.added", {{"media", toJson(rendered)}});
						context.emit("clip.added", {{"clip", toJson(project, clip)}});
						context.emit("audioEvent.changed", {{"event", toJson(event)}});
						changed.push_back(event.id);
					}
					return Json{{"events", std::move(changed)}};
				});
			model.addEdit(engine,
				{"event.closeGaps", 2,
					"Close Gaps (Crossfade), reference manual p. 643: extends each selected audio slice's end "
					"through a gap into the next selected slice in the same track, part and lane, then crossfades "
					"them. Starts and clip offsets stay in place. length is the crossfade in milliseconds (default "
					"10, from 0.1 to 500), limited to half the next slice's played length. Touching slices are "
					"crossfaded too; existing overlaps and the last slice stay. Fails atomically for locked events "
					"or parts, frozen tracks, or insufficient source audio. One undo step; returns changed events. "
					"mode timeStretch instead renders each gapped slice's current audio, preserving pitch, into a "
					"new clip up to the next start (offline stretch ratio 0.1 to 10); no crossfade. Other events of "
					"the source clip stay unchanged. Undo before changing tempo again. timeStretch returns a "
					"cancellable "
					"job with progress; its result contains the changed events. Rendering runs off the command thread "
					"and fails if the project changed meanwhile. timeStretch cannot be part of a transaction. Failed "
					"or cancelled jobs remove their files; undo retains successful files for redo. Discards slice and "
					"quantize "
					"origins that belonged to the old clip. mode defaults to crossfade.",
					objectSchema({{"events", ids}, {"length", {{"type", "number"}, {"minimum", 0.1}, {"maximum", 500}}},
									 {"mode", {{"type", "string"}, {"enum", {"crossfade", "timeStretch"}}}}},
						{"events"}),
					objectSchema({{"events", ids}, {"job", Jobs::schema()}}), false},
				"Close gaps",
				[&model, &engine](Project& project, CommandContext& context)
				{
					std::vector<ObjectId> events;
					std::set<ObjectId> seen;
					for (const Json& item : context.parameters().at("events"))
					{
						const ObjectId id = item.get<ObjectId>();
						const auto found = project.audioEvents.find(id);
						require(found != project.audioEvents.end(), "no audio event " + std::to_string(id));
						require(seen.insert(id).second, "duplicate audio event");
						const AudioEvent& event = found->second;
						require(
							!isLocked(project, event) && (event.part == 0 || !project.audioParts.at(event.part).lock),
							"audio event or part is locked");
						require(!project.trackById.at(event.track).frozen, "audio track is frozen");
						events.push_back(id);
					}
					require(!events.empty(), "events must not be empty");
					const auto key = [&project](ObjectId id)
					{
						const AudioEvent& event = project.audioEvents.at(id);
						return std::make_tuple(
							event.track, event.part, event.lane, eventSpan(project, event).start, id);
					};
					std::sort(events.begin(), events.end(), [&](ObjectId a, ObjectId b) { return key(a) < key(b); });
					std::set<ObjectId> changed;
					if (context.parameters().value("mode", std::string("crossfade")) == "timeStretch")
					{
						require(!context.nested(), "timeStretch cannot be part of a transaction");
						const std::filesystem::path folder = model.writeFolder();
						require(!folder.empty(), "there is no folder to render into: save the project first");
						const auto revision = context.call("project.revision").at("revision").get<uint64_t>();
						context.markUnchanged();
						return engine.startJob("event.closeGaps",
							[snapshot = std::make_shared<Project>(project), events, folder = folder, revision](
								JobContext& job)
							{ return stretchGaps(std::move(*snapshot), events, folder, revision, job); });
					}
					const auto length = std::max<time::Samples>(
						1, std::llround(context.parameters().value("length", 10.0) * project.sampleRate / 1000.0));
					for (size_t i = 1; i < events.size(); ++i)
					{
						AudioEvent& a = project.audioEvents.at(events[i - 1]);
						const AudioEvent& b = project.audioEvents.at(events[i]);
						if (a.track != b.track || a.part != b.part || a.lane != b.lane)
							continue;
						const EventSpan first = eventSpan(project, a);
						const EventSpan next = eventSpan(project, b);
						if (first.end > next.start || first.start >= next.start)
							continue;
						const auto overlap = std::min(length, (next.end - next.start) / 2);
						require(overlap > 0, "not enough audio for a crossfade");
						const auto end = next.start + overlap;
						const auto frames =
							std::llround(eventFrames(project, a, static_cast<double>(end - first.start)));
						const Clip& clip = project.clips.at(a.clip);
						require(frames <= project.media.at(clip.media).length - a.offset,
							"not enough source audio to close the gap with a crossfade");
						model.runEdit("event.resize", project,
							{{"events", {a.id}}, {"edge", "end"}, {"delta", end - first.end}}, context);
						require(eventSpan(project, a).end > next.start,
							"not enough audio for a crossfade after frame rounding");
						model.runEdit("crossfade.set", project,
							{{"from", a.id}, {"to", b.id}, {"length", 0}, {"outLength", 0}}, context);
						changed.insert(a.id);
						changed.insert(b.id);
					}
					return Json{{"events", changed}};
				});
			model.addEdit(engine,
				{"event.deleteOverlaps", 1,
					"Deletes overlaps between selected audio slices (reference manual p. 643). Within each track, "
					"part and lane, trims each event's end to the next selected event's start, preserving its offset "
					"and using event.resize's fade and warp handling. Equal starts keep the highest id and remove "
					"the others. Unselected events and the last event stay as they are. Fails for locked events or "
					"parts. One undo step; returns trimmed events and removed ids. Does not generate crossfades; "
					"the track's automatic fades still apply. Of selected events on several lanes of a track or an "
					"audio part, such as comped takes (p. 227), what others of them in front hide is removed instead, "
					"and the rest goes onto the first of their lanes, which then plays what they played together; "
					"crossfades between them stay. Returns those events too, with the new pieces of cut ones.",
					objectSchema({{"events", ids}}, {"events"}),
					objectSchema({{"events", ids}, {"removed", ids}}, {"events", "removed"}), false},
				"Delete overlaps",
				[&model](Project& project, CommandContext& context)
				{
					std::vector<AudioEvent> events;
					std::set<ObjectId> seen;
					for (const Json& item : context.parameters().at("events"))
					{
						const ObjectId id = item.get<ObjectId>();
						const auto found = project.audioEvents.find(id);
						require(found != project.audioEvents.end(), "no audio event " + std::to_string(id));
						require(seen.insert(id).second, "duplicate audio event");
						const AudioEvent& event = found->second;
						require(
							!isLocked(project, event) && (event.part == 0 || !project.audioParts.at(event.part).lock),
							"audio event or part is locked");
						events.push_back(event);
					}
					require(!events.empty(), "events must not be empty");
					const auto key = [&project](const AudioEvent& event)
					{
						return std::make_tuple(
							event.track, event.part, event.lane, eventSpan(project, event).start, event.id);
					};
					std::sort(events.begin(), events.end(),
						[&](const AudioEvent& a, const AudioEvent& b) { return key(a) < key(b); });
					Json trimmed = Json::array();
					Json removed = Json::array();
					// Takes on several lanes come onto one.
					for (auto first = events.begin(); first != events.end();)
					{
						const auto last = std::find_if(first, events.end(), [&first](const AudioEvent& event)
							{ return event.track != first->track || event.part != first->part; });
						if (std::prev(last)->lane == first->lane)
						{
							first = last;
							continue;
						}
						std::vector<ObjectId> takes;
						std::transform(
							first, last, std::back_inserter(takes), [](const AudioEvent& event) { return event.id; });
						const Json merged = mergeLanes(model, project, takes, context);
						trimmed.insert(trimmed.end(), merged.at("events").begin(), merged.at("events").end());
						removed.insert(removed.end(), merged.at("removed").begin(), merged.at("removed").end());
						first = events.erase(first, last);
					}
					for (size_t i = 1; i < events.size(); ++i)
					{
						const AudioEvent& previous = events[i - 1];
						const AudioEvent& next = events[i];
						if (previous.track != next.track || previous.part != next.part || previous.lane != next.lane)
							continue;
						const EventSpan span = eventSpan(project, previous);
						const auto start = eventSpan(project, next).start;
						if (start >= span.end)
							continue;
						if (start == span.start)
						{
							model.runEdit("event.remove", project, {{"events", {previous.id}}}, context);
							removed.push_back(previous.id);
						}
						else
						{
							model.runEdit("event.resize", project,
								{{"events", {previous.id}}, {"edge", "end"}, {"delta", start - span.end}}, context);
							trimmed.push_back(previous.id);
						}
					}
					return Json{{"events", trimmed}, {"removed", removed}};
				});
		}
	}

	HitpointGroove hitpointGroove(const Project& project, const AudioEvent& event)
	{
		const Clip& clip = project.clips.at(event.clip);
		const std::vector<const Hitpoint*> points = counting(project, clip, event.offset, event.offset + event.length);
		require(!points.empty(),
			"audio event " + std::to_string(event.id) + " has no hitpoints that count: detect them first");
		const EventSpan span = eventSpan(project, event);
		HitpointGroove made;
		made.origin = ticksOf(project, span.start);
		made.groove.length = std::max<time::Ticks>(1, ticksOf(project, span.end) - made.origin);
		for (const Hitpoint* point : points)
		{
			const time::Ticks position = std::clamp<time::Ticks>(
				ticksOf(project, sampleOf(project, event, point->position)) - made.origin, 0, made.groove.length - 1);
			if (made.groove.points.empty() || position > made.groove.points.back().position)
				made.groove.points.push_back({position, std::nullopt, std::nullopt});
		}
		return made;
	}

	std::vector<Hitpoint> detectHitpoints(const MediaFile& media, JobContext* job)
	{
		std::vector<analysis::Onset> onsets;
		try
		{
			const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(media.path);
			const int channels = reader->info().channels;
			const auto frames = static_cast<double>(std::max<time::Samples>(1, reader->info().frames));
			analysis::OnsetDetector detector(media.sampleRate, channels);
			std::vector<float> buffer(g_readFrames * static_cast<size_t>(std::max(channels, 1)));
			size_t done = 0;
			for (size_t read = g_readFrames; read == g_readFrames;)
			{
				if (job != nullptr)
					job->checkCancelled();
				read = reader->read(buffer.data(), g_readFrames);
				detector.feed(buffer.data(), read);
				done += read;
				if (job != nullptr)
					job->progress(std::min(1.0, static_cast<double>(done) / frames), media.path);
			}
			onsets = detector.finish();
		}
		catch (const AudioFileError& error)
		{
			throw CommandError("can't read " + media.path + ": " + error.what());
		}
		double sharpest = 0.0;
		for (const analysis::Onset& onset : onsets)
			sharpest = std::max(sharpest, onset.rise);
		std::vector<Hitpoint> hitpoints;
		for (const analysis::Onset& onset : onsets)
			if (onset.frame < media.length)
				hitpoints.push_back(
					{onset.frame, onset.peak, sharpest > 0.0 ? onset.rise / sharpest : 0.0, false, false});
		return hitpoints;
	}

	bool automaticHitpointDetection(CommandContext& context)
	{
		return context.call("settings.get", {{"key", "editing.automaticHitpointDetection"}}).at("value").get<bool>();
	}

	Json startDetectHitpointsJob(ProjectModel& model, Jobs& jobs, ObjectId clip, bool step)
	{
		const Project& project = model.project();
		const auto found = project.clips.find(clip);
		require(found != project.clips.end(), "no clip " + std::to_string(clip));
		const char* const kind = "clip.detectHitpoints";
		const MediaFile& media = project.media.at(found->second.media);
		// What the job reads and replaces, as clip.setHitpoints checks it: while one that still can set what it finds
		// runs, it is the only one.
		const Json subject = {{"clip", clip}, {"project", model.openedRevision()}, {"path", media.path},
			{"replaces", settableJson(found->second.hitpoints)}};
		if (std::optional<Json> running = jobs.running(kind, subject))
			return std::move(*running);
		return jobs.start(
			kind,
			[subject = subject, step, media = media](JobContext& job)
			{
				Json parameters = subject;
				parameters["hitpoints"] = settableJson(detectHitpoints(media, &job));
				job.checkCancelled(); // the last time
				if (!step)
				{
					parameters["step"] = false;
					return job.command("clip.setHitpoints", std::move(parameters));
				}
				const Json set = {{"command", "clip.setHitpoints"}, {"parameters", std::move(parameters)}};
				const Json result = job.command(
					"history.transaction", {{"description", "Detect hitpoints"}, {"commands", Json::array({set})}});
				return result.at("results").at(0);
			},
			{}, subject, clip);
	}

	void registerHitpointCommands(ProjectModel& model, Engine& engine, Jobs& jobs)
	{
		registerSliceEdits(model, engine);
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		const Json boolean = {{"type", "boolean"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		model.addEdit(engine,
			{"track.divideAtHitpoints", 1,
				"Divides the audio events inside a folder with Group Editing enabled, including nested folders "
				"(reference manual p. 642). Uses quantize.slice with its default equal track priorities, 20 ms "
				"merge range and zero offset, cutting all enclosed audio tracks at the same project positions. "
				"MIDI parts and tracks outside the folder stay unchanged; locked events stay whole. Returns the "
				"events including their slices, and the cutting positions in project samples, as one undo step.",
				objectSchema({{"track", integer}}, {"track"}),
				objectSchema({{"events", ids}, {"positions", ids}}, {"events", "positions"}), false},
			"Divide folder at hitpoints",
			[&model](Project& project, CommandContext& context)
			{
				const auto id = context.parameters().at("track").get<ObjectId>();
				const auto folder = project.trackById.find(id);
				require(folder != project.trackById.end() && folder->second.type == TrackType::Folder,
					"track isn't a folder");
				require(folder->second.groupEditing, "enable Group Editing on the folder first");
				std::set<ObjectId> tracks;
				std::vector<ObjectId> pending{id};
				while (!pending.empty())
				{
					const ObjectId track = pending.back();
					pending.pop_back();
					if (!tracks.insert(track).second)
						continue;
					const auto& children = project.trackById.at(track).children;
					pending.insert(pending.end(), children.begin(), children.end());
				}
				Json events = Json::array();
				for (const auto& [event, audio] : project.audioEvents)
					if (tracks.count(audio.track) != 0)
						events.push_back(event);
				return model.runEdit("quantize.slice", project, {{"events", events}}, context);
			});
		const Json hitpointSchema = objectSchema({{"position", integer}, {"peak", number}, {"intensity", number},
													 {"locked", boolean}, {"disabled", boolean}, {"active", boolean}},
			{"position", "peak", "intensity", "locked", "disabled", "active"});
		const Json resultSchema = objectSchema(
			{{"clip", integer}, {"hitpoints", {{"type", "array"}, {"items", hitpointSchema}}}}, {"clip", "hitpoints"});
		const std::string hitpointsText =
			"A clip's hitpoints are in its hitpoints, by position: each with its position in the clip's sample "
			"frames, its peak (dBFS, the loudest sample in the 20 ms from there) and intensity (0-1, how sharply the "
			"level rises there, 1 for the sharpest the detection found), whether it is locked and disabled, and "
			"active, whether it counts: not disabled, and locked or let through by the clip's hitpointFilter "
			"(clip.setHitpointFilter). Emits clip.changed. Returns the clip's id and its hitpoints.";

		engine.registerCommand(
			{"clip.detectHitpoints", 1,
				"Finds where sounds start in a clip (calculating hitpoints, reference manual p. 637) and makes them "
				"its hitpoints, in place of those it has then: where the level, or that of the high frequencies, "
				"rises by 6 dB or more within 5 ms from at least -60 dBFS, 20 ms apart at least. Edit Hitpoints "
				"restores the hitpoints found this way after Remove All. It reads the clip's whole file, so it runs "
				"as a job and can't be part of a history.transaction: this returns at once, job.progress events say "
				"how much of the file it read, job.cancel stops it, and once it is done it sets them with "
				"clip.setHitpoints, one undo step, whose result is the job's result. A clip removed meanwhile, another "
				"project opened, the clip's media file relinked or its hitpoints edited fails the job, which leaves "
				"them as they are; the filter isn't part of them. While a detection of the clip runs that none of "
				"these happened to and that isn't cancelled, this returns its job and starts no other one; one that "
				"importing or recording the clip started (editing.automaticHitpointDetection) still records no undo "
				"step.",
				objectSchema({{"clip", integer}}, {"clip"}), objectSchema({{"job", Jobs::schema()}}, {"job"}), false},
			[&model, &jobs](CommandContext& context)
			{
				const auto id = context.parameters().at("clip").get<ObjectId>();
				return Json{{"job", startDetectHitpointsJob(model, jobs, id)}};
			});

		const Json givenSchema = {{"type", "array"},
			{"items",
				objectSchema({{"position", integer}, {"peak", number}, {"intensity", number}, {"locked", boolean},
								 {"disabled", boolean}, {"active", boolean}},
					{"position", "peak", "intensity"})}};
		model.addEdit(engine,
			{"clip.setHitpoints", 1,
				"Makes hitpoints a clip's hitpoints, in place of those it had: what clip.detectHitpoints found, or "
				"hitpoints from elsewhere. Each has its position (a clip frame, each one once), peak (dBFS) and "
				"intensity (0-1), and may say whether it is locked and disabled (default false); active is ignored, "
				"so that a clip's hitpoints can be given as they come. With project (project.revision's), it fails if "
				"another project was opened since; with path, if the clip's media file has another path now (it was "
				"relinked), so that a job's hitpoints never go to another clip or file; with replaces, if the clip's "
				"hitpoints aren't these now (by position, whatever their active), so that a job's hitpoints never "
				"replace ones edited while it ran. With step false, only for a "
				"command the engine posted itself, such as the automatic hitpoint detection's job: the hitpoints are "
				"set, announced and published as usual, but no undo step is recorded and the redo history stays — the "
				"detected hitpoints are analysis of the clip, which goes with the clip when the step that added it is "
				"undone. " +
					hitpointsText,
				objectSchema({{"clip", integer}, {"project", integer}, {"path", {{"type", "string"}}},
								 {"replaces", givenSchema}, {"step", boolean}, {"hitpoints", givenSchema}},
					{"clip", "hitpoints"}),
				resultSchema, false},
			"Set hitpoints",
			[&model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const bool step = parameters.value("step", true);
				require(step || context.internal(), "step can be false only for a command the engine posted itself");
				if (!step)
					context.markUnrecorded();
				require(!parameters.contains("project") ||
						parameters.at("project").get<uint64_t>() == model.openedRevision(),
					"another project was opened meanwhile");
				Clip& clip = clipOf(project, parameters);
				require(!parameters.contains("path") ||
						parameters.at("path").get<std::string>() == project.media.at(clip.media).path,
					"clip " + std::to_string(clip.id) + "'s media file was relinked meanwhile");
				require(!parameters.contains("replaces") ||
						settableJson(givenHitpoints(parameters.at("replaces"))) == settableJson(clip.hitpoints),
					"clip " + std::to_string(clip.id) + "'s hitpoints were edited meanwhile");
				const time::Samples length = clipLength(project, clip);
				std::vector<Hitpoint> hitpoints = givenHitpoints(parameters.at("hitpoints"));
				for (const Hitpoint& hitpoint : hitpoints)
				{
					require(hitpoint.position >= 0 && hitpoint.position < length,
						"a hitpoint must be within the clip (0 to " + std::to_string(length - 1) + ")");
					require(std::isfinite(hitpoint.peak), "a hitpoint's peak must be a number of dBFS");
					require(hitpoint.intensity >= 0.0 && hitpoint.intensity <= 1.0,
						"a hitpoint's intensity must be from 0 to 1");
				}
				std::stable_sort(hitpoints.begin(), hitpoints.end(),
					[](const Hitpoint& a, const Hitpoint& b) { return a.position < b.position; });
				const auto twice = std::adjacent_find(hitpoints.begin(), hitpoints.end(),
					[](const Hitpoint& a, const Hitpoint& b) { return a.position == b.position; });
				if (twice != hitpoints.end())
					throw CommandError("two hitpoints at " + std::to_string(twice->position));
				clip.hitpoints = std::move(hitpoints);
				return hitpointsResult(project, clip, context);
			});

		model.addEdit(engine,
			{"clip.setHitpointFilter", 1,
				"Changes which of a clip's hitpoints count (the Hitpoints section's filters, reference manual p. 638): "
				"threshold, the peak in dBFS they need (-60 to 0, -60 lets every one through); intensity, the "
				"intensity they need (0-1); minimumLength, the clip frames they must start after the one before that "
				"counts; beats, the beat value of the Beats filter that discards hitpoints off its grid (off, the "
				"default, or 1/1, 1/2, 1/4, 1/8, 1/16, 1/32 and the triplets 1/4T, 1/8T, 1/16T); and beatsTolerance, "
				"the range in percent of that beat value (1 to 50, default 25), within which a hitpoint's musical "
				"position keeps it. The grid is the clip's musical position: in musical mode its definition grid "
				"through its warp markers, otherwise the project's tempo and signature at where its first event plays "
				"it at the clip's sample rate. Locked (manual) hitpoints always count, disabled ones never, and Remove "
				"All removes them regardless. What isn't given stays. " +
					hitpointsText,
				objectSchema(
					{{"clip", integer}, {"threshold", number}, {"intensity", number}, {"minimumLength", integer},
						{"beats", {{"type", "string"}, {"enum", hitpointBeatsNames()}}},
						{"beatsTolerance", {{"type", "number"}, {"minimum", 1.0}, {"maximum", 50.0}}}},
					{"clip"}),
				resultSchema, false},
			"Filter hitpoints",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = clipOf(project, parameters);
				HitpointFilter& filter = clip.hitpointFilter;
				filter.threshold = parameters.value("threshold", filter.threshold);
				filter.intensity = parameters.value("intensity", filter.intensity);
				filter.minimumLength = parameters.value("minimumLength", filter.minimumLength);
				filter.beatsTolerance = parameters.value("beatsTolerance", filter.beatsTolerance);
				if (parameters.contains("beats"))
				{
					const std::string text = parameters.at("beats").get<std::string>();
					std::optional<midi::NoteValue> beats;
					require(parseHitpointBeats(text, beats), "beats must be off or one of the offered note values");
					filter.beats = beats;
				}
				require(filter.threshold >= g_minHitpointThreshold && filter.threshold <= 0.0,
					"threshold must be from -60 to 0 dBFS");
				require(filter.intensity >= 0.0 && filter.intensity <= 1.0, "intensity must be from 0 to 1");
				require(filter.minimumLength >= 0, "minimumLength must not be negative");
				require(filter.beatsTolerance >= 1.0 && filter.beatsTolerance <= 50.0,
					"beatsTolerance must be from 1 to 50 %");
				return hitpointsResult(project, clip, context);
			});

		model.addEdit(engine,
			{"clip.addHitpoint", 1,
				"Inserts a hitpoint into a clip at position, a clip frame (Alt-click with Edit Hitpoints, reference "
				"manual p. 640). It is locked, so that it counts whatever the filters, and gets the peak and "
				"intensity of the sound there, measured from the clip's file as the detection measures those it "
				"finds, the intensity relative to the sharpest the detection found (the rise at the hitpoint of the "
				"highest intensity, detected ones first, measured again). Fails if the clip's file can't be read. " +
					hitpointsText,
				objectSchema({{"clip", integer}, {"position", integer}}, {"clip", "position"}), resultSchema, false},
			"Insert hitpoint",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = clipOf(project, parameters);
				const auto position = parameters.at("position").get<time::Samples>();
				clip.hitpoints.push_back({position, g_minHitpointThreshold, 0.0, true, false});
				settle(project, clip, position);
				measureHitpoint(project, clip, hitpointAt(clip, position));
				return hitpointsResult(project, clip, context);
			});

		model.addEdit(engine,
			{"clip.setHitpoint", 1,
				"Edits the hitpoint of a clip at position (reference manual p. 640): moveTo moves it to that clip "
				"frame, which locks it unless locked is given and measures its peak and intensity there as "
				"clip.addHitpoint does (failing if the file can't be read); locked locks or unlocks it (Lock "
				"Hitpoint), disabled disables or enables it (Disable Hitpoint); both false reset it (Enable/Unlock "
				"Hitpoints). What isn't given stays. " +
					hitpointsText,
				objectSchema({{"clip", integer}, {"position", integer}, {"moveTo", integer}, {"locked", boolean},
								 {"disabled", boolean}},
					{"clip", "position"}),
				resultSchema, false},
			"Change hitpoint",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = clipOf(project, parameters);
				Hitpoint& hitpoint = hitpointAt(clip, parameters.at("position").get<time::Samples>());
				if (parameters.contains("moveTo"))
				{
					hitpoint.position = parameters.at("moveTo").get<time::Samples>();
					hitpoint.locked = true;
				}
				hitpoint.locked = parameters.value("locked", hitpoint.locked);
				hitpoint.disabled = parameters.value("disabled", hitpoint.disabled);
				const time::Samples position = hitpoint.position;
				settle(project, clip, position);
				if (parameters.contains("moveTo"))
					measureHitpoint(project, clip, hitpointAt(clip, position));
				return hitpointsResult(project, clip, context);
			});

		model.addEdit(engine,
			{"clip.removeHitpoints", 1,
				"Removes all of a clip's hitpoints, detected and inserted (Remove All, reference manual p. 638); "
				"clip.detectHitpoints finds them again. " +
					hitpointsText,
				objectSchema({{"clip", integer}}, {"clip"}), resultSchema, false},
			"Remove hitpoints",
			[](Project& project, CommandContext& context)
			{
				Clip& clip = clipOf(project, context.parameters());
				clip.hitpoints.clear();
				return hitpointsResult(project, clip, context);
			});

		model.addEdit(engine,
			{"event.fromHitpoints", 1,
				"Makes something of the hitpoints of an audio event's clip that count and are inside the section it "
				"plays (the Hitpoints section's Create section, reference manual pp. 638-647). create: slices cuts "
				"every unlocked event that plays the clip at its hitpoints and puts the slices into an audio part "
				"in its place (slices of an event in a part stay in it), returning the parts, or those slices, in "
				"events; events cuts this event at them, returning it and the new events in events; regions makes a "
				"region of the clip from the event's start to the first hitpoint, from each to the next and from the "
				"last to the event's end, returning them in regions; markers adds a position marker at each to the "
				"active marker track (adding one without), returning them in markers; groove makes the project's "
				"quantize settings a groove of them, as long as the event and starting where it does "
				"(quantize.set), returning those settings in quantize; warpMarkers adds a warp marker to the clip at "
				"each, where it changes nothing yet, for quantizing the audio or Free Warp (p. 645), except where "
				"there is one or it wouldn't fit between its neighbors, and fails if it adds none, returning their "
				"clip "
				"frames in warpMarkers; "
				"midiNotes adds a MIDI part as long as the "
				"event with a note at each, to track (a MIDI or instrument track, such as the first selected one), "
				"where it removes the unlocked parts earlier midiNotes made (p. 647), or to a new MIDI track named "
				"after the clip, returning track and part, or with clipboard (Project Clipboard) to the range "
				"clipboard on no track for range.paste onto one, leaving the project as it is with no undo step, "
				"announcing rangeClipboard.changed as range.copy does and returning nothing. The notes "
				"have pitch (default "
				"36, C1) and length (ticks, default a sixteenth); velocityMode dynamic (the default) gives the "
				"loudest hitpoint velocity 1 and the others less as their peaks are quieter, fixed gives every note "
				"velocity (0-1, default 100/127).",
				objectSchema(
					{{"event", integer},
						{"create",
							{{"type", "string"},
								{"enum",
									{"slices", "events", "regions", "markers", "groove", "warpMarkers", "midiNotes"}}}},
						{"velocityMode", {{"type", "string"}, {"enum", {"dynamic", "fixed"}}}}, {"velocity", number},
						{"pitch", integer}, {"length", integer}, {"track", integer},
						{"clipboard", {{"type", "boolean"}}}},
					{"event", "create"}),
				objectSchema({{"events", ids}, {"regions", ids}, {"markers", ids}, {"quantize", {{"type", "object"}}},
					{"warpMarkers", ids}, {"track", integer}, {"part", integer}}),
				false},
			"Create from hitpoints",
			[&model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto id = parameters.at("event").get<ObjectId>();
				const auto found = project.audioEvents.find(id);
				require(found != project.audioEvents.end(), "no audio event " + std::to_string(id));
				const AudioEvent event = found->second;
				const Clip clip = project.clips.at(event.clip);
				const time::Samples end = event.offset + event.length;
				const std::vector<const Hitpoint*> points = counting(project, clip, event.offset, end);
				require(!points.empty(),
					"audio event " + std::to_string(id) + " has no hitpoints that count: detect them first");
				const std::string create = parameters.at("create").get<std::string>();
				const auto run = [&](const char* command, const Json& commandParameters)
				{ return model.runEdit(command, project, commandParameters, context); };

				if (create == "slices" || create == "events")
				{
					require(!isLocked(project, event), "audio event " + std::to_string(id) + " is locked");
					require(points.size() > 1 || points.front()->position > event.offset,
						"audio event " + std::to_string(id) + " has no hitpoints inside it to cut it at");
					std::vector<ObjectId> cut = {id};
					if (create == "slices")
						for (const auto& [other, each] : project.audioEvents)
							if (other != id && each.clip == clip.id && !isLocked(project, each))
								cut.push_back(other);
					Json made = Json::array();
					for (const ObjectId each : cut)
					{
						const AudioEvent& audio = project.audioEvents.at(each);
						Json positions = Json::array();
						for (const Hitpoint* point :
							counting(project, clip, audio.offset + 1, audio.offset + audio.length))
							positions.push_back(sampleOf(project, audio, point->position));
						if (positions.empty())
							continue;
						const bool inPart = audio.part != 0;
						Json pieces = run("event.split", {{"events", {each}}, {"positions", positions}}).at("events");
						pieces.insert(pieces.begin(), each);
						if (create == "events" || inPart)
							made.insert(made.end(), pieces.begin(), pieces.end());
						else
							made.push_back(run("event.toPart", {{"events", pieces}}).at("events").at(0));
					}
					return Json{{"events", made}};
				}
				if (create == "regions")
				{
					std::vector<time::Samples> edges = {event.offset};
					for (const Hitpoint* point : points)
						if (point->position > event.offset)
							edges.push_back(point->position);
					edges.push_back(end);
					Json regions = Json::array();
					for (size_t i = 1; i < edges.size(); ++i)
						regions.push_back(
							run("clip.addRegion", {{"clip", clip.id}, {"start", edges[i - 1]}, {"end", edges[i]}})
								.at("region")
								.at("id"));
					return Json{{"regions", regions}};
				}
				if (create == "markers")
				{
					if (project.trackById.count(project.activeMarkerTrack) == 0)
						run("track.add", {{"type", "marker"}});
					const ObjectId track = project.activeMarkerTrack;
					Json markers = Json::array();
					for (const Hitpoint* point : points)
						markers.push_back(run("marker.add",
							{{"track", track},
								{"position", inTrack(project, track, sampleOf(project, event, point->position))}})
								.at("marker")
								.at("id"));
					return Json{{"markers", markers}};
				}
				if (create == "warpMarkers")
				{
					Clip& warped = project.clips.at(clip.id);
					const time::Samples length = project.media.at(warped.media).length;
					Json added = Json::array();
					for (const Hitpoint* point : points)
						if (addNeutralMarker(warped, length, point->position))
							added.push_back(point->position);
					require(!added.empty(),
						"clip " + std::to_string(clip.id) +
							" has a warp marker at each hitpoint already, or none fits");
					context.emit("clip.changed", {{"clip", toJson(project, warped)}});
					return Json{{"warpMarkers", added}};
				}
				const EventSpan span = eventSpan(project, event);
				const time::Ticks start = ticksOf(project, span.start);
				const time::Ticks length = std::max<time::Ticks>(1, ticksOf(project, span.end) - start);
				const auto at = [&](const Hitpoint* point)
				{
					return std::clamp<time::Ticks>(
						ticksOf(project, sampleOf(project, event, point->position)) - start, 0, length - 1);
				};
				if (create == "groove")
				{
					const HitpointGroove groove = hitpointGroove(project, event);
					const Json settings = {{"groove", midi::toJson(groove.groove)}, {"origin", groove.origin}};
					return Json{{"quantize", run("quantize.set", {{"settings", settings}})}};
				}
				// midiNotes
				const bool dynamic = parameters.value("velocityMode", std::string("dynamic")) == "dynamic";
				const double velocity = parameters.value("velocity", g_defaultVelocity);
				const int pitch = parameters.value("pitch", g_defaultPitch);
				const time::Ticks noteLength = parameters.value("length", g_defaultNoteLength);
				require(velocity >= 0.0 && velocity <= 1.0, "velocity must be from 0 to 1");
				require(pitch >= 0 && pitch <= 127, "pitch must be from 0 to 127");
				require(noteLength > 0, "length must be positive");
				double loudest = points.front()->peak;
				for (const Hitpoint* point : points)
					loudest = std::max(loudest, point->peak);
				Json notes = Json::array();
				for (const Hitpoint* point : points)
					notes.push_back({{"position", at(point)}, {"length", noteLength}, {"pitch", pitch},
						{"velocity",
							dynamic ? std::clamp(std::pow(10.0, (point->peak - loudest) / 20.0), 1.0 / 127.0, 1.0)
									: velocity}});
				ObjectId track = parameters.value("track", ObjectId{0});
				if (parameters.value("clipboard", false))
				{
					// Project Clipboard (p. 647): the part goes to the range clipboard on no track, for range.paste
					// onto a MIDI or instrument track, and the project stays as it is.
					require(track == 0, "give track or clipboard, not both");
					MidiPart part;
					part.id = 1; // range.paste gives it and its notes new ids
					part.name = clip.name;
					part.position = {time::TimeBase::Musical, start};
					part.length = length;
					part.fromHitpoints = true;
					for (const Json& each : notes)
					{
						Note note;
						note.id = static_cast<ObjectId>(part.notes.size()) + 1;
						note.position = each.at("position").get<time::Ticks>();
						note.length = noteLength;
						note.pitch = static_cast<uint8_t>(pitch);
						note.velocity =
							static_cast<uint16_t>(std::lround(each.at("velocity").get<double>() * g_maxVelocity));
						part.notes[note.id] = note;
					}
					RangeClipboard copied;
					copied.start = span.start;
					copied.end = span.end;
					copied.startTicks = start;
					copied.endTicks = ticksOf(project, span.end);
					copied.sampleRate = project.sampleRate;
					copied.tracks = {0};
					copied.events = true;
					copied.midiParts = {part};
					copied.lanes = {{0, 0}};
					model.setRangeClipboard(std::move(copied), context);
					context.markUnchanged();
					return Json::object();
				}
				if (track != 0)
				{
					const auto target = project.trackById.find(track);
					require(target != project.trackById.end() &&
							(target->second.type == TrackType::Midi || target->second.type == TrackType::Instrument),
						"track " + std::to_string(track) + " isn't a MIDI or instrument track");
					// First Selected Track: the parts of earlier conversions there go (p. 647).
					Json earlier = Json::array();
					for (const auto& [each, item] : project.midiParts)
						if (item.track == track && item.fromHitpoints && !item.lock)
							earlier.push_back(each);
					if (!earlier.empty())
						run("event.remove", {{"events", earlier}});
				}
				else
				{
					track =
						run("track.add", {{"type", "midi"}, {"name", clip.name}}).at("track").at("id").get<ObjectId>();
				}
				const int64_t partStart = inTrack(project, track, span.start);
				const ObjectId part = run("midiPart.add",
					{{"track", track}, {"position", partStart},
						{"length", std::max<int64_t>(1, inTrack(project, track, span.end) - partStart)},
						{"name", clip.name}})
										  .at("part")
										  .at("id")
										  .get<ObjectId>();
				run("note.add", {{"part", part}, {"notes", notes}});
				MidiPart& converted = project.midiParts.at(part);
				converted.fromHitpoints = true;
				context.emit("midiPart.changed", {{"part", toJson(converted)}});
				return Json{{"track", track}, {"part", part}};
			});

		// Locating to hitpoints in the project window (reference manual p. 641): through those that count in the
		// sections a track's audio events play.
		for (const bool next : {true, false})
			engine.registerCommand(
				{next ? "track.locateNextHitpoint" : "track.locatePreviousHitpoint", 1,
					next
						? "Moves the project cursor to the next hitpoint after it of an audio event on a track (Alt+N, "
						  "reference manual p. 641): the hitpoints that count, inside the section each event plays. "
						  "Without one the cursor stays and event is null. Returns the event and the cursor in "
						  "samples."
						: "Moves the project cursor to the previous hitpoint before it of an audio event on a track "
						  "(Alt+B, reference manual p. 641), like track.locateNextHitpoint.",
					objectSchema({{"track", integer}}, {"track"}),
					objectSchema(
						{{"event", {{"type", {"integer", "null"}}}}, {"position", integer}}, {"event", "position"}),
					false},
				[&model, next](CommandContext& context)
				{
					const Project& project = model.project();
					const auto track = context.parameters().at("track").get<ObjectId>();
					require(project.trackById.count(track) != 0, "no track " + std::to_string(track));
					const auto cursor = context.call("transport.get").at("position").get<time::Samples>();
					std::optional<std::pair<time::Samples, ObjectId>> target;
					for (const auto& [id, event] : project.audioEvents)
					{
						if (event.track != track)
							continue;
						for (const Hitpoint* point :
							counting(project, project.clips.at(event.clip), event.offset, event.offset + event.length))
						{
							const time::Samples at = sampleOf(project, event, point->position);
							if (next ? at > cursor && (!target || at < target->first)
									 : at < cursor && (!target || at > target->first))
								target = std::make_pair(at, id);
						}
					}
					if (!target)
						return Json{{"event", nullptr}, {"position", cursor}};
					context.call("transport.locate", {{"position", target->first}});
					return Json{{"event", target->second}, {"position", target->first}};
				});
	}
}
