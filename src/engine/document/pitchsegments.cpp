// SPDX-License-Identifier: GPL-3.0-or-later
// Audio pitch editing (#183): docs/features/pitch-editing.md. A job finds the notes of a clip's audio, the commands
// change how far each plays from its pitch, and the render snapshot turns that into the pitch map of dsp::WarpReader.
#include "engine/document/pitchsegments.h"

#include "engine/analysis/pitch.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/chordtrack.h"
#include "engine/document/offlineprocessing.h"
#include "engine/document/projectmodel.h"
#include "engine/document/scaleassistant.h"
#include "engine/document/serialize.h"
#include "engine/document/warp.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/midi/functions.h"
#include "engine/midi/midivalues.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr double g_curveSeconds = 0.01; // between two values of a segment's curve
		// Semitones from its middle that a note's pitch can be: a slide from another note is cut in its middle, and
		// what is further off is a harmonic that the detection took for the pitch.
		constexpr double g_mostDeviation = 7.0;
		constexpr double g_glideStep = 0.01; // semitones between two points of a straightened segment's pitch map
		constexpr double g_mostShift = dsp::g_maxRealtimePitchSemitones;
		constexpr double g_mostFormant = 100.0; // percent: 100 shifts the formants an octave
		constexpr double g_mostVolume = 24.0;   // dB either way
		constexpr double g_gainRampSeconds = 0.005;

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

		// A curve as text, its values with spaces between them: a clip can have ten thousands of them, and each
		// project.get and saved file has them all.
		std::string curveText(const std::vector<int>& curve)
		{
			std::string text;
			for (const int value : curve)
				text += (text.empty() ? "" : " ") + std::to_string(value);
			return text;
		}

		// None for text that isn't a curve.
		std::optional<std::vector<int>> curveFromText(const std::string& text)
		{
			std::vector<int> curve;
			const char* const end = text.data() + text.size();
			for (const char* at = text.data(); at != end;)
			{
				int value = 0;
				const auto [next, error] = std::from_chars(at, end, value);
				if (error != std::errc() || (next != end && *next != ' '))
					return std::nullopt;
				curve.push_back(value);
				at = next != end ? next + 1 : next;
			}
			return curve;
		}

		// How far the audio's pitch is from the segment's at a clip frame, in semitones.
		double deviation(const ClipPitchSegment& segment, double frame)
		{
			if (segment.curve.empty())
				return 0.0;
			const auto last = static_cast<double>(segment.curve.size() - 1);
			const double position = std::clamp(
				(frame - static_cast<double>(segment.start)) * last / static_cast<double>(segment.end - segment.start),
				0.0, last);
			const auto index = static_cast<size_t>(position);
			const double before = segment.curve[index];
			const double after = segment.curve[std::min(index + 1, segment.curve.size() - 1)];
			return (before + ((after - before) * (position - static_cast<double>(index)))) / 100.0;
		}

		std::vector<int> curveOf(const analysis::PitchCurve& pitch, const analysis::PitchSegment& note, double rate)
		{
			const auto length = static_cast<double>(note.end - note.start);
			const auto steps = static_cast<size_t>(std::max(1L, std::lround(length / rate / g_curveSeconds)));
			std::vector<std::optional<int>> found;
			for (size_t i = 0; i <= steps; ++i)
			{
				const double at =
					static_cast<double>(note.start) + (length * static_cast<double>(i) / static_cast<double>(steps));
				const double value = pitch.at(at);
				const bool there = value != 0.0 && std::abs(value - note.pitch) <= g_mostDeviation;
				found.push_back(
					there ? std::optional(static_cast<int>(std::lround((value - note.pitch) * 100.0))) : std::nullopt);
			}
			// Where the audio has no pitch, the curve goes on as it was, and before the first pitch as that starts.
			const auto first =
				std::find_if(found.begin(), found.end(), [](const auto& value) { return value.has_value(); });
			int last = first != found.end() ? first->value_or(0) : 0;
			std::vector<int> curve;
			curve.reserve(found.size());
			for (const std::optional<int>& value : found)
			{
				last = value.value_or(last);
				curve.push_back(last);
			}
			return curve;
		}

		// Whether the segment's curve plays other than its audio does: straightened, tilted or rotated.
		bool curveEdited(const ClipPitchSegment& segment)
		{
			return segment.straighten != 0.0 || segment.tiltStart != 0.0 || segment.tiltEnd != 0.0;
		}

		// Whether a segment changes the stretcher's pitch or formants, so that its start and end restart the reader.
		bool pitchPlayed(const ClipPitchSegment& segment)
		{
			return segment.shift != 0.0 || curveEdited(segment) || segment.formant != 0.0;
		}

		// The linear gain a segment plays at: zero when muted, else its volume in dB.
		double segmentGain(const ClipPitchSegment& segment)
		{
			return segment.muted ? 0.0 : std::pow(10.0, segment.volume / 20.0);
		}

		// The frames from start to end of a media file, mixed to mono. Short files read silence for frames past the
		// end.
		std::vector<float> readMonoFrames(const MediaFile& media, time::Samples start, time::Samples end)
		{
			const auto frames = static_cast<size_t>(std::max<time::Samples>(0, end - start));
			std::vector<float> mono;
			mono.reserve(frames);
			try
			{
				const auto reader = AudioFileReader::open(media.path);
				const auto channels = static_cast<size_t>(std::max(reader->info().channels, 1));
				reader->seek(start);
				constexpr size_t block = 65536;
				std::vector<float> buffer(block * channels);
				while (mono.size() < frames)
				{
					const size_t got = reader->read(buffer.data(), std::min(block, frames - mono.size()));
					if (got == 0)
						break;
					for (size_t i = 0; i < got; ++i)
					{
						float sum = 0.0F;
						for (size_t c = 0; c < channels; ++c)
							sum += buffer[(i * channels) + c];
						mono.push_back(sum);
					}
				}
			}
			catch (const AudioFileError& error)
			{
				throw CommandError("can't read " + media.path + ": " + error.what());
			}
			mono.resize(frames, 0.0F);
			return mono;
		}

		// A project sample in a track's time base.
		int64_t inTrackBase(const Project& project, ObjectId track, time::Samples sample)
		{
			return time::rebase({time::TimeBase::Linear, sample}, project.trackById.at(track).timeBase, project.tempo,
				project.sampleRate)
				.value;
		}

		// What the segment's tilt adds to its played pitch at a fraction of its length, in semitones.
		double tiltAt(const ClipPitchSegment& segment, double position)
		{
			const double anchor = std::clamp(segment.anchor, 0.0, 1.0);
			if (position <= anchor)
				return anchor > 0.0 ? segment.tiltStart * (anchor - position) / anchor : 0.0;
			return anchor < 1.0 ? segment.tiltEnd * (position - anchor) / (1.0 - anchor) : 0.0;
		}

		// What tilting, rotating and straightening add to the segment's played pitch at a clip frame, in semitones.
		double curveOffset(const ClipPitchSegment& segment, double frame)
		{
			const auto span = static_cast<double>(segment.end - segment.start);
			const double position =
				span > 0.0 ? std::clamp((frame - static_cast<double>(segment.start)) / span, 0.0, 1.0) : 0.0;
			double offset = tiltAt(segment, position);
			if (segment.straighten != 0.0 && position >= segment.straightenFrom && position <= segment.straightenTo)
				offset -= segment.straighten * deviation(segment, frame);
			return offset;
		}

		// Divides a segment's curve edits between its two halves at a fraction of its length, so that they play as it
		// did. A note without a tilt keeps its anchor.
		void splitEdits(const ClipPitchSegment& source, double f, ClipPitchSegment& left, ClipPitchSegment& right)
		{
			if (source.tiltStart != 0.0 || source.tiltEnd != 0.0)
			{
				const double anchor = std::clamp(source.anchor, 0.0, 1.0);
				const double offset = tiltAt(source, f);
				if (f <= anchor)
				{
					left.shift = std::clamp(source.shift + offset, -g_mostShift, g_mostShift);
					left.tiltStart = source.tiltStart - offset;
					left.tiltEnd = 0.0;
					left.anchor = 1.0;
					right.tiltStart = offset;
					right.anchor = f < 1.0 ? (anchor - f) / (1.0 - f) : 0.0;
				}
				else
				{
					left.tiltEnd = offset;
					left.anchor = f > 0.0 ? anchor / f : 0.0;
					right.shift = std::clamp(source.shift + offset, -g_mostShift, g_mostShift);
					right.tiltStart = 0.0;
					right.tiltEnd = source.tiltEnd - offset;
					right.anchor = 0.0;
				}
			}
			if (source.straightenFrom > f)
			{
				left.straighten = 0.0;
				left.straightenFrom = 0.0;
				left.straightenTo = 1.0;
			}
			else
			{
				left.straightenFrom = source.straightenFrom / f;
				left.straightenTo = std::min(source.straightenTo / f, 1.0);
			}
			if (source.straightenTo < f)
			{
				right.straighten = 0.0;
				right.straightenFrom = 0.0;
				right.straightenTo = 1.0;
			}
			else
			{
				right.straightenFrom = std::max((source.straightenFrom - f) / (1.0 - f), 0.0);
				right.straightenTo = (source.straightenTo - f) / (1.0 - f);
			}
		}

		// The audio's pitch at a clip frame, as a MIDI note with fractions.
		double absolutePitch(const ClipPitchSegment& segment, double frame)
		{
			return segment.pitch + deviation(segment, frame);
		}

		// The audio's pitch at a clip frame of the original pieces, carrying the value before across gaps and beyond
		// their ends.
		double piecePitch(const std::vector<const ClipPitchSegment*>& pieces, double frame)
		{
			const ClipPitchSegment* before = nullptr;
			for (const ClipPitchSegment* piece : pieces)
			{
				if (frame < static_cast<double>(piece->start))
				{
					const ClipPitchSegment& kept = before != nullptr ? *before : *piece;
					return absolutePitch(
						kept, before != nullptr ? static_cast<double>(kept.end) : static_cast<double>(kept.start));
				}
				if (frame <= static_cast<double>(piece->end))
					return absolutePitch(*piece, frame);
				before = piece;
			}
			return absolutePitch(*pieces.back(), static_cast<double>(pieces.back()->end));
		}

		// Recalculates a segment's pitch and curve over its start and end from the original pieces it is made of.
		void recalculate(ClipPitchSegment& segment, const std::vector<const ClipPitchSegment*>& pieces, double rate)
		{
			const auto length = static_cast<double>(segment.end - segment.start);
			const auto steps = static_cast<size_t>(std::max(1L, std::lround(length / rate / g_curveSeconds)));
			std::vector<double> values;
			values.reserve(steps + 1);
			for (size_t i = 0; i <= steps; ++i)
			{
				const double frame =
					static_cast<double>(segment.start) + (length * static_cast<double>(i) / static_cast<double>(steps));
				values.push_back(piecePitch(pieces, frame));
			}
			std::vector<double> sorted = values;
			const size_t middle = sorted.size() / 2;
			std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(middle), sorted.end());
			double median = sorted[middle];
			if (sorted.size() % 2 == 0)
			{
				const auto below = static_cast<std::ptrdiff_t>(middle - 1);
				std::nth_element(
					sorted.begin(), sorted.begin() + below, sorted.begin() + static_cast<std::ptrdiff_t>(middle));
				median = (sorted[static_cast<size_t>(below)] + median) / 2.0;
			}
			segment.pitch = std::clamp(median, 0.0, 127.0);
			constexpr int most = static_cast<int>(g_mostDeviation * 100.0);
			segment.curve.clear();
			segment.curve.reserve(values.size());
			for (const double value : values)
				segment.curve.push_back(
					std::clamp(static_cast<int>(std::lround((value - segment.pitch) * 100.0)), -most, most));
		}

		// Whether a segment fits a clip of length frames, behind a frame.
		bool valid(const ClipPitchSegment& segment, time::Samples after, time::Samples length)
		{
			constexpr int most = static_cast<int>(g_mostDeviation * 100.0);
			return segment.start >= after && segment.start < segment.end && segment.end <= length &&
				segment.pitch >= 0.0 && segment.pitch <= 127.0 && std::abs(segment.shift) <= g_mostShift &&
				segment.straighten >= 0.0 && segment.straighten <= 1.0 && std::abs(segment.tiltStart) <= g_mostShift &&
				std::abs(segment.tiltEnd) <= g_mostShift && segment.anchor >= 0.0 && segment.anchor <= 1.0 &&
				segment.straightenFrom >= 0.0 && segment.straightenFrom <= segment.straightenTo &&
				segment.straightenTo <= 1.0 && std::abs(segment.formant) <= g_mostFormant &&
				std::abs(segment.volume) <= g_mostVolume &&
				std::all_of(
					segment.curve.begin(), segment.curve.end(),
					[](int cents) { return cents >= -most && cents <= most; });
		}

		const char* const g_kind = "clip.detectPitch";

		// The segments of the clip frames from start to end, which the job's subject names.
		Json detect(const MediaFile& media, const Json& subject, JobContext& job)
		{
			const auto start = subject.at("start").get<time::Samples>();
			const auto end = subject.at("end").get<time::Samples>();
			const std::vector<DetectedNote> found = detectNotes(media, start, end, job);
			Json segments = Json::array();
			for (const DetectedNote& detected : found)
				segments.push_back(toJson(detected.segment));
			require(!segments.empty(), "no notes found: pitch editing needs monophonic audio");
			job.checkCancelled(); // the last time
			Json parameters = subject;
			parameters["segments"] = std::move(segments);
			return job.command("clip.setPitchSegments", std::move(parameters));
		}

		Clip& changeable(Project& project, const Json& parameters)
		{
			return project.clips.at(clipOf(project, parameters).id);
		}

		// The segments a command works on: those that start at its segments, or all.
		std::vector<ClipPitchSegment*> chosen(Clip& clip, const Json& parameters)
		{
			require(!clip.pitchSegments.empty(),
				"clip " + std::to_string(clip.id) + " has no pitch segments: detect them first (clip.detectPitch)");
			std::vector<ClipPitchSegment*> segments;
			if (!parameters.contains("segments"))
			{
				for (ClipPitchSegment& segment : clip.pitchSegments)
					segments.push_back(&segment);
				return segments;
			}
			for (const Json& start : parameters.at("segments"))
			{
				const auto found = std::find_if(clip.pitchSegments.begin(), clip.pitchSegments.end(),
					[at = start.get<time::Samples>()](const ClipPitchSegment& segment) { return segment.start == at; });
				require(found != clip.pitchSegments.end(),
					"clip " + std::to_string(clip.id) + " has no pitch segment at " + start.dump());
				if (std::find(segments.begin(), segments.end(), &*found) == segments.end())
					segments.push_back(&*found);
			}
			return segments;
		}

		// Moves a segment to a pitch, as far as the stretcher can shift it and MIDI has notes.
		void moveTo(ClipPitchSegment& segment, double pitch)
		{
			segment.shift = std::clamp(std::clamp(pitch, 0.0, 127.0) - segment.pitch, -g_mostShift, g_mostShift);
		}

		// What a move or quantize snaps to besides a semitone: a scale, or the chord track's notes at each segment's
		// place, mapped through the event the command names (reference manual pp. 677-679).
		struct PitchSnapTarget
		{
			std::optional<midi::Scale> scale;
			std::string chordTrackMode;
			const AudioEvent* event = nullptr;

			bool requested() const { return scale.has_value() || !chordTrackMode.empty(); }
		};

		PitchSnapTarget snapTargetOf(const Project& project, const Json& parameters)
		{
			PitchSnapTarget target;
			require(!(parameters.contains("scale") && parameters.contains("chordTrackMode")),
				"give scale or chordTrackMode, not both");
			if (parameters.contains("scale"))
				target.scale = readScale(parameters.at("scale"));
			if (parameters.contains("chordTrackMode"))
			{
				target.chordTrackMode = parameters.at("chordTrackMode").get<std::string>();
				require(target.chordTrackMode == "chords" || target.chordTrackMode == "scales" ||
						target.chordTrackMode == "chordsAndScales",
					"chordTrackMode must be chords, scales or chordsAndScales");
				require(parameters.contains("event"),
					"chordTrackMode needs event, the audio event that places the clip in the project");
				const auto id = parameters.at("event").get<ObjectId>();
				const auto found = project.audioEvents.find(id);
				require(found != project.audioEvents.end(), "no audio event " + std::to_string(id));
				target.event = &found->second;
			}
			return target;
		}

		std::vector<int> targetClasses(
			const Project& project, const ClipPitchSegment& segment, const PitchSnapTarget& target)
		{
			if (target.scale)
				return scalePitchClasses(target.scale->root, midi::scaleTypeName(target.scale->type));
			if (target.event == nullptr || target.chordTrackMode.empty())
				return {};
			const time::Samples frame = std::max(segment.start, target.event->offset);
			const time::Samples sample = sampleOfEvent(project, *target.event, frame);
			return chordTrackPitchClasses(project, ticksOfSample(project, sample), target.chordTrackMode);
		}

		// Where a key press of semitones takes a segment that snaps to classes: the next pitch of the scale or chord
		// track in the key's direction, keeping the cents in relative mode. A drag keeps the nearest pitch.
		double nextScalePitch(
			double start, double moved, double semitones, bool relative, const std::vector<int>& classes)
		{
			const double snapped = snappedPitch(moved, classes, relative);
			if (semitones == 0.0 || (semitones > 0.0 ? snapped > start : snapped < start))
				return snapped;
			const double base = relative ? std::round(moved) : moved;
			const double cents = relative ? moved - base : 0.0;
			const int step = semitones > 0.0 ? 1 : -1;
			int candidate = step > 0 ? static_cast<int>(std::floor(base)) + 1 : static_cast<int>(std::ceil(base)) - 1;
			const auto holds = [&classes](int pitch)
			{ return std::find(classes.begin(), classes.end(), ((pitch % 12) + 12) % 12) != classes.end(); };
			while (!holds(candidate))
				candidate += step;
			return candidate + cents;
		}

		Json segmentsResult(const Clip& clip)
		{
			Json segments = Json::array();
			for (const ClipPitchSegment& segment : clip.pitchSegments)
				segments.push_back(toJson(segment));
			return {{"clip", clip.id}, {"segments", std::move(segments)}};
		}

		Json changed(const Project& project, const Clip& clip, CommandContext& context)
		{
			context.emit("clip.changed", {{"clip", toJson(project, clip)}});
			return segmentsResult(clip);
		}

		// Reset Warp Changes (reference manual p. 686): removes the warp markers that warp the chosen segments (a
		// marker whose target is its position warps nothing), and those on the map at segment boundaries, which no
		// longer bend it.
		void resetSegmentWarps(const Project& project, Clip& clip, const std::vector<ClipPitchSegment*>& picked)
		{
			const time::Samples length = project.media.at(clip.media).length;
			std::set<time::Samples> boundaries;
			for (const ClipPitchSegment& segment : clip.pitchSegments)
			{
				boundaries.insert(segment.start);
				boundaries.insert(segment.end);
			}
			const auto inside = [&picked](time::Samples position)
			{
				return std::any_of(picked.begin(), picked.end(), [position](const ClipPitchSegment* segment)
					{ return position >= segment->start && position <= segment->end; });
			};
			const auto warped = [&inside](const WarpMarker& marker)
			{ return marker.target != marker.position && inside(marker.position); };
			std::vector<WarpMarker>& markers = clip.warp.markers;
			const auto forget = [&clip](time::Samples position)
			{
				clip.warp.created.erase(
					std::remove(clip.warp.created.begin(), clip.warp.created.end(), position), clip.warp.created.end());
			};
			for (const WarpMarker& marker : markers)
				if (warped(marker))
					forget(marker.position);
			markers.erase(std::remove_if(markers.begin(), markers.end(), warped), markers.end());
			bool pruned = true;
			while (pruned)
			{
				pruned = false;
				for (size_t i = 0; i < markers.size(); ++i)
				{
					if (boundaries.count(markers[i].position) == 0)
						continue;
					const dsp::WarpPoint before = i == 0 ? dsp::WarpPoint{0.0, 0.0}
														 : dsp::WarpPoint{static_cast<double>(markers[i - 1].position),
															   static_cast<double>(markers[i - 1].target)};
					const dsp::WarpPoint after = i + 1 == markers.size()
						? dsp::WarpPoint{static_cast<double>(length), static_cast<double>(length)}
						: dsp::WarpPoint{
							  static_cast<double>(markers[i + 1].position), static_cast<double>(markers[i + 1].target)};
					const double expected = dsp::warpTarget({before, after}, static_cast<double>(markers[i].position));
					if (std::abs(static_cast<double>(markers[i].target) - expected) <= 0.5)
					{
						forget(markers[i].position);
						markers.erase(markers.begin() + static_cast<std::ptrdiff_t>(i));
						pruned = true;
						break;
					}
				}
			}
		}
	}

	std::vector<DetectedNote> detectNotes(
		const MediaFile& media, time::Samples start, time::Samples end, JobContext& job)
	{
		const auto frames = static_cast<size_t>(end - start);
		job.progress(0.0, media.path);
		// ponytail: the whole section in memory, 11 MB a minute; the editor asks for an event's section only.
		std::vector<float> mono;
		mono.reserve(frames);
		try
		{
			const auto reader = AudioFileReader::open(media.path);
			const auto channels = static_cast<size_t>(std::max(reader->info().channels, 1));
			reader->seek(start);
			constexpr size_t block = 65536;
			std::vector<float> buffer(block * channels);
			while (mono.size() < frames)
			{
				job.checkCancelled();
				const size_t got = reader->read(buffer.data(), std::min(block, frames - mono.size()));
				if (got == 0)
					break;
				for (size_t i = 0; i < got; ++i)
				{
					float sum = 0.0F;
					for (size_t c = 0; c < channels; ++c)
						sum += buffer[(i * channels) + c];
					mono.push_back(sum);
				}
			}
		}
		catch (const AudioFileError& error)
		{
			throw CommandError("can't read " + media.path + ": " + error.what());
		}
		const analysis::PitchCurve curve = analysis::pitchCurve(
			mono, media.sampleRate, [&job] { job.checkCancelled(); },
			[&](double part) { job.progress(part, media.path); });
		std::vector<DetectedNote> found;
		for (const analysis::PitchSegment& note : analysis::pitchSegments(curve, static_cast<int64_t>(mono.size())))
		{
			ClipPitchSegment segment;
			segment.start = start + note.start;
			segment.end = start + note.end;
			segment.pitch = note.pitch;
			segment.curve = curveOf(curve, note, media.sampleRate);
			found.push_back(DetectedNote{note, std::move(segment)});
		}
		return found;
	}

	midi::Scale readScale(const Json& given)
	{
		const std::optional<midi::ScaleType> type = midi::scaleTypeFromName(given.at("type").get<std::string>());
		require(type.has_value(), "scale.type is not a scale type");
		const int root = given.at("root").get<int>();
		require(root >= 0 && root <= 11, "scale.root must be 0 to 11");
		return midi::Scale{root, type.value_or(midi::ScaleType::Major)};
	}

	bool edited(const ClipPitchSegment& segment)
	{
		return pitchPlayed(segment) || segment.volume != 0.0 || segment.muted;
	}

	bool playsPitchEdits(const Clip& clip, const AudioEvent& event)
	{
		if (clip.pitchBypass)
			return false;
		return std::any_of(clip.pitchSegments.begin(), clip.pitchSegments.end(),
			[&event](const ClipPitchSegment& segment)
			{ return edited(segment) && segment.start < event.offset + event.length && segment.end > event.offset; });
	}

	time::Samples segmentChordFrame(const ClipPitchSegment& segment, double sampleRate)
	{
		auto steady = static_cast<double>(segment.start);
		if (!segment.curve.empty() && segment.curve.size() > 1)
		{
			const auto within = std::find_if(
				segment.curve.begin(), segment.curve.end(), [](int cents) { return std::abs(cents) <= 50; });
			if (within != segment.curve.end())
			{
				const auto index = static_cast<double>(within - segment.curve.begin());
				const auto last = static_cast<double>(segment.curve.size() - 1);
				steady += static_cast<double>(segment.end - segment.start) * index / last;
			}
		}
		const double left = static_cast<double>(segment.end) - steady;
		return static_cast<time::Samples>(
			std::llround(steady + std::min(sampleRate * 0.05, std::max(0.0, left) / 2.0)));
	}

	double movedPitch(double pitch, double semitones, const std::string& snap)
	{
		if (snap == "absolute")
			return std::round(pitch + semitones);
		return pitch + (snap == "relative" ? std::round(semitones) : semitones);
	}

	double playedPitch(const ClipPitchSegment& segment, double frame)
	{
		return segment.pitch + deviation(segment, frame) + segment.shift + curveOffset(segment, frame);
	}

	std::vector<dsp::PitchPoint> withPitchEdits(
		const Clip& clip, const std::vector<dsp::WarpPoint>& map, const std::vector<dsp::PitchPoint>& pitch)
	{
		if (clip.pitchBypass)
			return pitch;
		// What the segments add, from each point on.
		std::vector<dsp::PitchPoint> edits;
		const ClipPitchSegment* previous = nullptr;
		for (const ClipPitchSegment& segment : clip.pitchSegments)
		{
			const auto start = static_cast<double>(segment.start);
			const auto end = static_cast<double>(segment.end);
			if (!pitchPlayed(segment) || start >= map.back().source || end <= map.front().source)
				continue;
			const bool joined = previous != nullptr && previous->end == segment.start;
			if (joined)
				edits.pop_back(); // the end of the one before, which this one's start stands for
			const auto shiftAt = [&segment](double frame) { return segment.shift + curveOffset(segment, frame); };
			// Notes that move alike play on without a seam between them, unless their formants differ.
			if (!joined || curveEdited(*previous) || curveEdited(segment) || previous->shift != segment.shift ||
				previous->formant != segment.formant)
				edits.push_back({dsp::warpTarget(map, start), shiftAt(start), false});
			previous = &segment;
			if (curveEdited(segment) && end > start)
			{
				const size_t steps = segment.curve.size() > 1
					? 2 * (segment.curve.size() - 1) // two between two values of the curve
					: std::max<size_t>(1, static_cast<size_t>((segment.end - segment.start) / 240));
				for (size_t i = 1; i < steps; ++i)
				{
					const double frame = start + ((end - start) * static_cast<double>(i) / static_cast<double>(steps));
					if (const double shift = shiftAt(frame); std::abs(shift - edits.back().semitones) >= g_glideStep)
						edits.push_back({dsp::warpTarget(map, frame), shift, true});
				}
			}
			edits.push_back({dsp::warpTarget(map, end), 0.0, false});
		}
		if (edits.empty() || pitch.empty())
			return edits.empty() ? pitch : edits;

		std::vector<dsp::PitchPoint> both;
		both.reserve(edits.size() + pitch.size());
		double added = 0.0;
		double own = 0.0;
		for (size_t e = 0, p = 0; e < edits.size() || p < pitch.size();)
		{
			const bool ownNext = p < pitch.size() && (e == edits.size() || pitch[p].target <= edits[e].target);
			const dsp::PitchPoint& next = ownNext ? pitch[p++] : edits[e++];
			(ownNext ? own : added) = next.semitones;
			both.push_back({next.target, own + added, next.glide});
		}
		return both;
	}

	std::vector<dsp::FormantPoint> withFormantEdits(const Clip& clip, const std::vector<dsp::WarpPoint>& map)
	{
		if (clip.pitchBypass)
			return {};
		std::vector<std::pair<double, double>> changes; // target frame, semitones
		for (size_t i = 0; i < clip.pitchSegments.size(); ++i)
		{
			const ClipPitchSegment& segment = clip.pitchSegments[i];
			if (segment.formant == 0.0 || static_cast<double>(segment.start) >= map.back().source ||
				static_cast<double>(segment.end) <= map.front().source)
				continue;
			changes.emplace_back(dsp::warpTarget(map, static_cast<double>(segment.start)), segment.formant * 0.12);
			double after = 0.0;
			if (i + 1 < clip.pitchSegments.size() && clip.pitchSegments[i + 1].start == segment.end &&
				clip.pitchSegments[i + 1].formant != 0.0)
				after = clip.pitchSegments[i + 1].formant * 0.12;
			changes.emplace_back(dsp::warpTarget(map, static_cast<double>(segment.end)), after);
		}
		std::stable_sort(
			changes.begin(), changes.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		std::vector<dsp::FormantPoint> points;
		for (const auto& [target, semitones] : changes)
		{
			if (!points.empty() && points.back().target == target)
				points.back().semitones = semitones;
			else
				points.push_back({target, semitones});
		}
		return points;
	}

	std::vector<dsp::GainPoint> withGainEdits(
		const Clip& clip, const std::vector<dsp::WarpPoint>& map, double sampleRate)
	{
		if (clip.pitchBypass)
			return {};
		struct Change
		{
			double source = 0.0;
			double before = 1.0;
			double after = 1.0;
		};
		std::vector<Change> changes;
		const std::vector<ClipPitchSegment>& segments = clip.pitchSegments;
		for (size_t i = 0; i < segments.size(); ++i)
		{
			const ClipPitchSegment& segment = segments[i];
			if (static_cast<double>(segment.end) <= map.front().source ||
				static_cast<double>(segment.start) >= map.back().source)
				continue;
			const double gain = segmentGain(segment);
			const bool joinedBefore = i > 0 && segments[i - 1].end == segment.start;
			const double before = joinedBefore ? segmentGain(segments[i - 1]) : 1.0;
			if (before != gain)
				changes.push_back({static_cast<double>(segment.start), before, gain});
			const bool joinedAfter = i + 1 < segments.size() && segments[i + 1].start == segment.end;
			if (!joinedAfter)
			{
				const double after = 1.0;
				if (gain != after)
					changes.push_back({static_cast<double>(segment.end), gain, after});
			}
		}
		if (changes.empty())
			return {};
		struct Transition
		{
			double target = 0.0;
			double before = 1.0;
			double after = 1.0;
		};
		std::vector<Transition> transitions;
		for (const Change& change : changes)
		{
			const double target = dsp::warpTarget(map, change.source);
			if (target > map.back().target)
				continue;
			transitions.push_back({std::max(0.0, target), change.before, change.after});
		}
		if (transitions.empty())
			return {};
		std::sort(transitions.begin(), transitions.end(),
			[](const Transition& a, const Transition& b) { return a.target < b.target; });
		const double half = std::max(0.5, g_gainRampSeconds * sampleRate / 2.0);
		std::vector<dsp::GainPoint> points;
		for (size_t i = 0; i < transitions.size(); ++i)
		{
			const Transition& transition = transitions[i];
			if (transition.target <= 0.0)
			{
				points.push_back({0.0, transition.after});
				continue;
			}
			double ramp = half;
			if (i > 0)
				ramp = std::min(ramp, (transition.target - transitions[i - 1].target) / 2.0);
			if (i + 1 < transitions.size())
				ramp = std::min(ramp, (transitions[i + 1].target - transition.target) / 2.0);
			ramp = std::max(0.0, ramp);
			if (ramp == 0.0)
			{
				points.push_back({transition.target, transition.after});
				continue;
			}
			points.push_back({transition.target - ramp, transition.before});
			points.push_back({transition.target + ramp, transition.after});
		}
		return points;
	}

	dsp::StretchAlgorithm playedAlgorithm(const Clip& clip, const AudioEvent& event, dsp::StretchAlgorithm algorithm)
	{
		const bool pitches = playsPitchEdits(clip, event);
		algorithm.preserveFormants = algorithm.preserveFormants || pitches;
		const auto shiftsFormants = [](dsp::StretchPreset preset)
		{
			return preset == dsp::StretchPreset::Quality || preset == dsp::StretchPreset::Efficient ||
				preset == dsp::StretchPreset::Spectral || preset == dsp::StretchPreset::Smear;
		};
		if (pitches && !shiftsFormants(algorithm.preset) &&
			std::any_of(clip.pitchSegments.begin(), clip.pitchSegments.end(),
				[&event](const ClipPitchSegment& segment)
				{
					return segment.formant != 0.0 && segment.start < event.offset + event.length &&
						segment.end > event.offset;
				}))
			algorithm.preset = dsp::StretchPreset::Quality;
		return algorithm;
	}

	Json toJson(const ClipPitchSegment& segment)
	{
		return {{"start", segment.start}, {"end", segment.end}, {"pitch", segment.pitch},
			{"curve", curveText(segment.curve)}, {"shift", segment.shift}, {"straighten", segment.straighten},
			{"tiltStart", segment.tiltStart}, {"tiltEnd", segment.tiltEnd}, {"anchor", segment.anchor},
			{"straightenFrom", segment.straightenFrom}, {"straightenTo", segment.straightenTo},
			{"formant", segment.formant}, {"volume", segment.volume}, {"muted", segment.muted}};
	}

	std::vector<ClipPitchSegment> pitchSegmentsFromJson(const Json& json, time::Samples length)
	{
		std::vector<ClipPitchSegment> read;
		for (const Json& item : json)
			if (std::optional<std::vector<int>> curve = curveFromText(item.value("curve", std::string())))
			{
				ClipPitchSegment segment;
				segment.start = item.at("start").get<time::Samples>();
				segment.end = item.at("end").get<time::Samples>();
				segment.pitch = item.at("pitch").get<double>();
				segment.curve = std::move(*curve);
				segment.shift = item.value("shift", 0.0);
				segment.straighten = item.value("straighten", 0.0);
				segment.tiltStart = item.value("tiltStart", 0.0);
				segment.tiltEnd = item.value("tiltEnd", 0.0);
				segment.anchor = item.value("anchor", 0.5);
				segment.straightenFrom = item.value("straightenFrom", 0.0);
				segment.straightenTo = item.value("straightenTo", 1.0);
				segment.formant = item.value("formant", 0.0);
				segment.volume = item.value("volume", 0.0);
				segment.muted = item.value("muted", false);
				read.push_back(std::move(segment));
			}
		std::sort(read.begin(), read.end(),
			[](const ClipPitchSegment& a, const ClipPitchSegment& b) { return a.start < b.start; });
		std::vector<ClipPitchSegment> segments;
		for (ClipPitchSegment& segment : read)
			if (valid(segment, segments.empty() ? 0 : segments.back().end, length))
				segments.push_back(std::move(segment));
		return segments;
	}

	namespace
	{
		// Extract MIDI (reference manual pp. 687-689): makes a MIDI part from an audio event's pitch segments, with
		// pitch bends or note expression curves and a velocity or volume from the audio. One undo step, or the range
		// clipboard without one.
		Json extractMidi(ProjectModel& model, Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const auto id = parameters.at("event").get<ObjectId>();
			const auto found = project.audioEvents.find(id);
			require(found != project.audioEvents.end(), "no audio event " + std::to_string(id));
			const AudioEvent event = found->second;
			const Clip& clip = project.clips.at(event.clip);
			const std::string clipName = clip.name;
			require(!clip.pitchSegments.empty(),
				"clip " + std::to_string(clip.id) + " has no pitch segments: detect them first (clip.detectPitch)");
			const std::string pitchMode = parameters.value("pitchMode", std::string("notes"));
			const std::string volumeMode = parameters.value("volumeMode", std::string("fixed"));
			const double bendRange = parameters.value("pitchBendRange", 2.0);
			require(bendRange >= 1.0 && bendRange <= 24.0, "pitchBendRange must be from 1 to 24 semitones");
			const double fixedVelocity = parameters.value("velocity", 100.0 / 127.0);
			require(fixedVelocity >= 0.0 && fixedVelocity <= 1.0, "velocity must be from 0 to 1");
			const int controllerNumber = parameters.value("controller", 7);
			require(controllerNumber >= 0 && controllerNumber <= 127, "controller must be from 0 to 127");

			const time::Samples eventFrom = event.offset;
			const time::Samples eventTo = event.offset + event.length;
			const EventSpan span = eventSpan(project, event);
			const time::Ticks baseTick = ticksOfSample(project, span.start);
			const time::Ticks partTicks = std::max<time::Ticks>(1, ticksOfSample(project, span.end) - baseTick);
			const auto frameTick = [&](time::Samples frame)
			{ return ticksOfSample(project, sampleOfEvent(project, event, frame)) - baseTick; };

			struct Part
			{
				const ClipPitchSegment* segment = nullptr;
				time::Samples from = 0;
				time::Samples to = 0;
				time::Ticks start = 0;
				time::Ticks end = 0;
				int pitch = 0;
				double centre = 0.0;
			};
			std::vector<Part> parts;
			for (const ClipPitchSegment& segment : clip.pitchSegments)
			{
				const time::Samples from = std::max(segment.start, eventFrom);
				const time::Samples to = std::min(segment.end, eventTo);
				if (to <= from)
					continue;
				const time::Ticks start = std::clamp<time::Ticks>(frameTick(from), 0, partTicks - 1);
				const time::Ticks end = std::clamp<time::Ticks>(frameTick(to), start + 1, partTicks);
				const double centre = segment.pitch + segment.shift;
				parts.push_back({&segment, from, to, start, end,
					static_cast<int>(std::clamp<long>(std::lround(centre), 0, 127)), centre});
			}
			require(!parts.empty(),
				"clip " + std::to_string(clip.id) + " has no pitch segments in the event: detect them first");

			const MediaFile& media = project.media.at(clip.media);
			const double rate = media.sampleRate;
			const bool needsAudio = volumeMode != "fixed";
			std::vector<float> mono;
			if (needsAudio)
				mono = readMonoFrames(media, std::max<time::Samples>(0, eventFrom), std::min(media.length, eventTo));
			const auto segmentAt = [&clip](time::Samples frame) -> const ClipPitchSegment*
			{
				const auto next = std::upper_bound(clip.pitchSegments.begin(), clip.pitchSegments.end(), frame,
					[](time::Samples at, const ClipPitchSegment& segment) { return at < segment.start; });
				if (next == clip.pitchSegments.begin())
					return nullptr;
				const ClipPitchSegment& segment = *std::prev(next);
				return frame < segment.end ? &segment : nullptr;
			};
			const auto gainAt = [&](time::Samples frame)
			{
				const ClipPitchSegment* segment = segmentAt(frame);
				return segment != nullptr ? segmentGain(*segment) : 1.0;
			};
			const auto rmsAt = [&](time::Samples frame) -> double
			{
				if (mono.empty())
					return 0.0;
				const auto window = std::max<time::Samples>(1, std::llround(0.01 * rate));
				const time::Samples center = frame - eventFrom;
				const auto size = static_cast<time::Samples>(mono.size());
				const auto begin = static_cast<size_t>(std::clamp<time::Samples>(center - (window / 2), 0, size));
				const auto end = static_cast<size_t>(std::clamp<time::Samples>(center + (window / 2), 0, size));
				if (end <= begin)
					return 0.0;
				double sum = 0.0;
				for (size_t i = begin; i < end; ++i)
					sum += static_cast<double>(mono[i]) * static_cast<double>(mono[i]);
				return std::sqrt(sum / static_cast<double>(end - begin)) * gainAt(frame);
			};
			double loudest = 0.0;
			if (needsAudio)
			{
				const auto step = std::max<time::Samples>(1, std::llround(0.01 * rate));
				for (time::Samples frame = eventFrom; frame < eventTo; frame += step)
					loudest = std::max(loudest, rmsAt(frame));
			}
			if (loudest <= 0.0)
				loudest = 1.0;
			const auto noteLevel = [&](const Part& part)
			{
				if (mono.empty())
					return 0.0;
				const auto size = static_cast<time::Samples>(mono.size());
				const auto begin = static_cast<size_t>(std::clamp<time::Samples>(part.from - eventFrom, 0, size));
				const auto end = static_cast<size_t>(
					std::clamp<time::Samples>(part.to - eventFrom, static_cast<time::Samples>(begin), size));
				if (end <= begin)
					return 0.0;
				double sum = 0.0;
				for (size_t i = begin; i < end; ++i)
					sum += static_cast<double>(mono[i]) * static_cast<double>(mono[i]);
				return std::sqrt(sum / static_cast<double>(end - begin)) * segmentGain(*part.segment);
			};
			const auto sampleFrames = [&](const Part& part, bool useCurve)
			{
				std::vector<time::Samples> frames{part.from};
				const ClipPitchSegment& segment = *part.segment;
				const time::Samples spanFrames = segment.end - segment.start;
				if (useCurve && segment.curve.size() > 1 && spanFrames > 0)
				{
					for (size_t c = 0; c < segment.curve.size(); ++c)
					{
						const time::Samples at = segment.start +
							static_cast<time::Samples>(std::llround(
								static_cast<double>(spanFrames * c) / static_cast<double>(segment.curve.size() - 1)));
						if (at > part.from && at < part.to)
							frames.push_back(at);
					}
				}
				else
				{
					const auto step = std::max<time::Samples>(1, std::llround(0.01 * rate));
					for (time::Samples at = part.from + step; at < part.to; at += step)
						frames.push_back(at);
				}
				if (part.to > frames.back())
					frames.push_back(part.to);
				std::sort(frames.begin(), frames.end());
				frames.erase(std::unique(frames.begin(), frames.end()), frames.end());
				return frames;
			};
			const auto bendValue = [bendRange](double semitones)
			{ return std::clamp(0.5 + (semitones / (2.0 * bendRange)), 0.0, 1.0); };

			double loudestNote = 0.0;
			if (volumeMode == "dynamic")
				for (const Part& part : parts)
					loudestNote = std::max(loudestNote, noteLevel(part));

			std::vector<Note> notes;
			std::vector<Controller> controllers;
			std::map<time::Ticks, double> bendCurve;
			for (const Part& part : parts)
			{
				const ClipPitchSegment& segment = *part.segment;
				Note note;
				note.position = part.start;
				note.length = part.end - part.start;
				note.pitch = static_cast<uint8_t>(part.pitch);
				double velocity = fixedVelocity;
				if (volumeMode == "dynamic")
				{
					const double level = noteLevel(part);
					velocity = loudestNote > 0.0 ? std::clamp(level / loudestNote, 1.0 / 127.0, 1.0) : 1.0 / 127.0;
				}
				note.velocity = static_cast<uint16_t>(std::lround(std::clamp(velocity, 0.0, 1.0) * g_maxVelocity));
				std::map<std::pair<uint32_t, time::Ticks>, double> points;
				const auto addPoint = [&](const std::string& typeName, time::Ticks position, double value)
				{
					const std::optional<uint32_t> type = expressionFromName(typeName);
					require(type.has_value(), "no expression type " + typeName);
					const uint32_t expression = type.value_or(0);
					const auto [minimum, maximum] = expressionRange(expression);
					points[{expression, std::clamp<time::Ticks>(position, 0, note.length)}] =
						std::clamp(value, minimum, maximum);
				};
				if (pitchMode == "staticPitchBend")
				{
					Controller bend;
					bend.position = part.start;
					bend.type = ControllerType::PitchBend;
					bend.value = midi::controllerFromUnit(bendValue(part.centre - part.pitch));
					bend.curve = ControllerCurve::Step;
					controllers.push_back(std::move(bend));
				}
				else if (pitchMode == "continuousPitchBend")
				{
					for (const time::Samples frame : sampleFrames(part, true))
					{
						const time::Ticks tick = std::clamp<time::Ticks>(frameTick(frame), 0, partTicks - 1);
						bendCurve[tick] = bendValue(playedPitch(segment, static_cast<double>(frame)) - part.pitch);
					}
				}
				else if (pitchMode == "noteExpressionPitchBend" || pitchMode == "noteExpressionTuning")
				{
					const bool tuning = pitchMode == "noteExpressionTuning";
					const char* const type = tuning ? "tuning" : "pitchBend";
					for (const time::Samples frame : sampleFrames(part, true))
					{
						const double semitones = playedPitch(segment, static_cast<double>(frame)) - part.pitch;
						const double value = tuning ? std::clamp(semitones, -120.0, 120.0) : bendValue(semitones);
						addPoint(type, frameTick(frame) - part.start, value);
					}
				}
				if (volumeMode == "noteExpressionController" || volumeMode == "noteExpressionVolume")
				{
					const bool gain = volumeMode == "noteExpressionVolume";
					const std::string type = gain ? "volume" : "cc" + std::to_string(controllerNumber);
					for (const time::Samples frame : sampleFrames(part, false))
						addPoint(type, frameTick(frame) - part.start, rmsAt(frame) / loudest);
				}
				for (const auto& [key, value] : points)
					note.expressions.push_back({key.first, key.second, value});
				std::stable_sort(note.expressions.begin(), note.expressions.end(),
					[](const ExpressionPoint& a, const ExpressionPoint& b) { return a.position < b.position; });
				notes.push_back(std::move(note));
			}
			if (pitchMode == "continuousPitchBend")
				for (const auto& [tick, value] : bendCurve)
				{
					Controller bend;
					bend.position = tick;
					bend.type = ControllerType::PitchBend;
					bend.value = midi::controllerFromUnit(value);
					bend.curve = ControllerCurve::Ramp;
					controllers.push_back(std::move(bend));
				}
			if (volumeMode == "controller")
			{
				std::map<time::Ticks, double> volumeCurve;
				const auto step = std::max<time::Samples>(1, std::llround(0.01 * rate));
				for (time::Samples frame = eventFrom; frame < eventTo; frame += step)
				{
					const time::Ticks tick = std::clamp<time::Ticks>(frameTick(frame), 0, partTicks - 1);
					volumeCurve[tick] = std::clamp(rmsAt(frame) / loudest, 0.0, 1.0);
				}
				for (const auto& [tick, value] : volumeCurve)
				{
					Controller control;
					control.position = tick;
					control.type = ControllerType::Control;
					control.number = static_cast<uint16_t>(controllerNumber);
					control.value = midi::controllerFromUnit(value);
					control.curve = ControllerCurve::Ramp;
					controllers.push_back(std::move(control));
				}
			}
			std::stable_sort(controllers.begin(), controllers.end(), [](const Controller& a, const Controller& b)
				{ return std::tie(a.position, a.type) < std::tie(b.position, b.type); });

			Json notesJson = Json::array();
			for (const Note& note : notes)
			{
				Json item = {{"position", note.position}, {"length", note.length}, {"pitch", note.pitch},
					{"velocity", note.velocity / g_maxVelocity}, {"channel", note.channel}};
				if (!note.expressions.empty())
				{
					Json expressions = Json::array();
					for (const ExpressionPoint& point : note.expressions)
						expressions.push_back({{"type", expressionTypeName(point.type)}, {"position", point.position},
							{"value", point.value}});
					item["expressions"] = std::move(expressions);
				}
				notesJson.push_back(std::move(item));
			}
			Json controllersJson = Json::array();
			for (const Controller& control : controllers)
			{
				Json item = {{"position", control.position}, {"type", controllerTypeName(control.type)},
					{"channel", control.channel}, {"value", midi::controllerToUnit(control.value)}};
				if (control.type == ControllerType::Control)
					item["number"] = control.number;
				if (control.curve != ControllerCurve::Step)
					item["curve"] = controllerCurveName(control.curve);
				controllersJson.push_back(std::move(item));
			}

			ObjectId track = parameters.value("track", ObjectId{0});
			if (parameters.value("clipboard", false))
			{
				require(track == 0, "give track or clipboard, not both");
				MidiPart part;
				part.id = 1;
				part.name = clipName;
				part.position = {time::TimeBase::Musical, baseTick};
				part.length = partTicks;
				part.fromPitchSegments = true;
				for (size_t i = 0; i < notes.size(); ++i)
				{
					notes[i].id = static_cast<ObjectId>(i) + 1;
					part.notes[notes[i].id] = notes[i];
				}
				for (size_t i = 0; i < controllers.size(); ++i)
				{
					controllers[i].id = static_cast<ObjectId>(i) + 1;
					part.controllers[controllers[i].id] = controllers[i];
				}
				RangeClipboard copied;
				copied.start = span.start;
				copied.end = span.end;
				copied.startTicks = baseTick;
				copied.endTicks = ticksOfSample(project, span.end);
				copied.sampleRate = project.sampleRate;
				copied.tracks = {0};
				copied.events = true;
				copied.midiParts = {part};
				copied.lanes = {{0, 0}};
				model.setRangeClipboard(std::move(copied), context);
				context.markUnchanged();
				return Json::object();
			}
			const auto run = [&model, &project, &context](const char* command, const Json& commandParameters)
			{ return model.runEdit(command, project, commandParameters, context); };
			if (track != 0)
			{
				const auto target = project.trackById.find(track);
				require(target != project.trackById.end() &&
						(target->second.type == TrackType::Midi || target->second.type == TrackType::Instrument),
					"track " + std::to_string(track) + " isn't a MIDI or instrument track");
				Json earlier = Json::array();
				for (const auto& [each, part] : project.midiParts)
					if (part.track == track && part.fromPitchSegments && !part.lock)
						earlier.push_back(each);
				if (!earlier.empty())
					run("event.remove", {{"events", earlier}});
			}
			else
			{
				track = run("track.add", {{"type", "midi"}, {"name", clipName}}).at("track").at("id").get<ObjectId>();
			}
			const int64_t partStart = inTrackBase(project, track, span.start);
			const ObjectId partId = run("midiPart.add",
				{{"track", track}, {"position", partStart},
					{"length", std::max<int64_t>(1, inTrackBase(project, track, span.end) - partStart)},
					{"name", clipName}})
										.at("part")
										.at("id")
										.get<ObjectId>();
			if (!notesJson.empty())
				run("note.add", {{"part", partId}, {"notes", notesJson}});
			if (!controllersJson.empty())
				run("controller.add", {{"part", partId}, {"controllers", controllersJson}});
			MidiPart& converted = project.midiParts.at(partId);
			converted.fromPitchSegments = true;
			context.emit("midiPart.changed", {{"part", toJson(converted)}});
			return Json{{"track", track}, {"part", partId}};
		}
	}

	void registerPitchSegmentCommands(ProjectModel& model, Engine& engine, Jobs& jobs)
	{
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		const Json text = {{"type", "string"}};
		const Json boolean = {{"type", "boolean"}};
		const Json starts = {{"type", "array"}, {"items", integer}};
		const Json amount = {{"type", "number"}, {"minimum", 0}, {"maximum", 100}};
		const Json fraction = {{"type", "number"}, {"minimum", 0}, {"maximum", 1}};
		const Json formant = {{"type", "number"}, {"minimum", -g_mostFormant}, {"maximum", g_mostFormant}};
		const Json volume = {{"type", "number"}, {"minimum", -g_mostVolume}, {"maximum", g_mostVolume}};
		const Json segmentSchema =
			objectSchema({{"start", integer}, {"end", integer}, {"pitch", number}, {"curve", text}, {"shift", number},
							 {"straighten", number}, {"tiltStart", number}, {"tiltEnd", number}, {"anchor", fraction},
							 {"straightenFrom", fraction}, {"straightenTo", fraction}, {"formant", number},
							 {"volume", number}, {"muted", boolean}},
				{"start", "end", "pitch"});
		const Json segmentsSchema = {{"type", "array"}, {"items", segmentSchema}};
		const Json resultSchema = objectSchema({{"clip", integer}, {"segments", segmentsSchema}}, {"clip", "segments"});
		const std::string clipText = "Takes the clip, or an audio event that plays it; every event of the clip plays "
									 "the change. ";
		const std::string chosenText = "segments are the segments' starts, default all. ";
		const std::string resultText =
			"Returns the clip's segments by start: each with start and end in clip frames, its audio's pitch as a MIDI "
			"note with fractions, curve (how far the audio's pitch is from that, in cents, as text: evenly spaced "
			"values from start to end), shift (the semitones it plays higher), straighten (0 to 1, how much of the "
			"curve is taken out) and its range straightenFrom to straightenTo (fractions of the segment), tiltStart "
			"and "
			"tiltEnd (the semitones the curve is tilted up at its start and end, zero at anchor, its place along the "
			"segment from 0 to 1), formant (the percent its formants are shifted, 100 an octave up), volume (its level "
			"in dB) and muted. It plays at pitch + shift + the curve's edits, with the formant shift and volume, or "
			"without any of the changes while the clip's pitchBypass is on.";
		const auto edit = [&model, &engine](const char* name, const std::string& description, Json properties,
							  const std::vector<std::string>& required, const Json& result, const char* action,
							  void (*change)(Project&, Clip&, const Json&))
		{
			properties["clip"] = {{"type", "integer"}};
			properties["event"] = {{"type", "integer"}};
			model.addEdit(engine, {name, 1, description, objectSchema(std::move(properties), required), result, false},
				action,
				[change](Project& project, CommandContext& context)
				{
					Clip& clip = changeable(project, context.parameters());
					change(project, clip, context.parameters());
					return changed(project, clip, context);
				});
		};

		engine.registerCommand(
			{g_kind, 1,
				"Finds the notes of a clip with monophonic audio, such as a voice, and makes them its pitch segments "
				"(Edit, and Reanalyze Audio, reference manual pp. 662-663, 686), in place of those between start and "
				"end (clip frames; default the event's section, or for a clip all of it). A note has a steady pitch "
				"between 50 and 1200 Hz, or vibrato around one; breath, consonants and silence between the notes are "
				"in no segment and play as they are. Takes the clip, or an audio event that plays it. A job, whose "
				"result is clip.setPitchSegments', one undo step; job.cancel stops it. Fails without any note, and if "
				"the clip is removed or gets another file, or another project is opened, while it runs. Returns the "
				"running job if one already does the same. Not usable inside history.transaction.",
				objectSchema({{"clip", integer}, {"event", integer}, {"start", integer}, {"end", integer}}),
				objectSchema({{"job", Jobs::schema()}}, {"job"}), false},
			[&model, &jobs](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Project& project = model.project();
				const Clip& clip = clipOf(project, parameters);
				const MediaFile& media = project.media.at(clip.media);
				time::Samples start = 0;
				time::Samples end = media.length;
				if (parameters.contains("event"))
				{
					const AudioEvent& event = project.audioEvents.at(parameters.at("event").get<ObjectId>());
					start = event.offset;
					end = event.offset + event.length;
				}
				start = std::max<time::Samples>(0, parameters.value("start", start));
				end = std::min(parameters.value("end", end), media.length);
				require(start < end, "start must be before end, within the clip");
				const Json subject = {{"clip", clip.id}, {"start", start}, {"end", end},
					{"project", model.openedRevision()}, {"path", media.path}};
				if (std::optional<Json> running = jobs.running(g_kind, subject))
					return Json{{"job", std::move(*running)}};
				return Json{{"job",
					jobs.start(
						g_kind, [media = media, subject](JobContext& job) { return detect(media, subject, job); }, {},
						subject, clip.id)}};
			});

		model.addEdit(engine,
			{"clip.setPitchSegments", 1,
				"Makes segments a clip's pitch segments, in place of those that reach into the clip frames from start "
				"to end (default the whole clip): what clip.detectPitch found, or segments from elsewhere. They must "
				"be within start and end and not overlap. With project (project.revision's) it fails if another "
				"project was opened since, and with path if the clip has another file now. Emits clip.changed. " +
					resultText,
				objectSchema({{"clip", integer}, {"start", integer}, {"end", integer}, {"project", integer},
								 {"path", text}, {"segments", segmentsSchema}},
					{"clip", "segments"}),
				resultSchema, false},
			"Detect pitch",
			[&model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				require(!parameters.contains("project") ||
						parameters.at("project").get<uint64_t>() == model.openedRevision(),
					"another project was opened meanwhile");
				Clip& clip = changeable(project, {{"clip", parameters.at("clip")}});
				const MediaFile& media = project.media.at(clip.media);
				require(!parameters.contains("path") || parameters.at("path").get<std::string>() == media.path,
					"clip " + std::to_string(clip.id) + " got another media file meanwhile");
				const auto start = parameters.value("start", time::Samples{0});
				const time::Samples end = std::min(parameters.value("end", media.length), media.length);
				std::vector<ClipPitchSegment> segments = pitchSegmentsFromJson(parameters.at("segments"), end);
				require(segments.size() == parameters.at("segments").size() &&
						(segments.empty() || segments.front().start >= start),
					"the segments must be within start and end, not overlap, and have values in range");
				for (ClipPitchSegment& segment : clip.pitchSegments)
					if (segment.end <= start || segment.start >= end)
						segments.push_back(std::move(segment));
				std::sort(segments.begin(), segments.end(),
					[](const ClipPitchSegment& a, const ClipPitchSegment& b) { return a.start < b.start; });
				clip.pitchSegments = std::move(segments);
				return changed(project, clip, context);
			});

		engine.registerCommand(
			{"clip.getPitchSegments", 1,
				"A clip's pitch segments. Takes the clip, or an audio event that plays it. " + resultText,
				objectSchema({{"clip", integer}, {"event", integer}}), resultSchema, true},
			[&model](CommandContext& context)
			{ return segmentsResult(clipOf(model.project(), context.parameters())); });

		const Json snap = {{"type", "string"}, {"enum", {"off", "absolute", "relative"}}};
		const Json scale = objectSchema({{"root", {{"type", "integer"}, {"minimum", 0}, {"maximum", 11}}},
											{"type", {{"type", "string"}, {"enum", midi::scaleTypeNames()}}}},
			{"root", "type"});
		const Json chordTrackMode = {{"type", "string"}, {"enum", {"chords", "scales", "chordsAndScales"}}};
		edit("clip.movePitchSegments",
			"Raises or lowers pitch segments by semitones, with fractions (reference manual pp. 674-675). snap is the "
			"Pitch Snap Mode: absolute (default) ends each on the semitone closest to where it goes, relative moves "
			"by whole semitones and keeps its deviation in cents, off moves freely. With scale, or chordTrackMode at "
			"each segment's place on the chord track (which needs event, the audio event that places the clip in the "
			"project), Snap Pitch Editing ends each on the nearest pitch of the scale or chord track instead, unless "
			"snap is off (pp. 677-679); with next true, for the arrow keys, each goes to the next pitch of the scale "
			"or chord track in the direction of semitones. A segment plays at most 24 "
			"semitones from its audio's pitch, with its formants kept. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"semitones", number}, {"snap", snap}, {"scale", scale},
				{"chordTrackMode", chordTrackMode}, {"next", boolean}},
			{"semitones"}, resultSchema, "Move pitch",
			[](Project& project, Clip& clip, const Json& parameters)
			{
				const auto semitones = parameters.at("semitones").get<double>();
				const std::string mode = parameters.value("snap", std::string("absolute"));
				const bool next = parameters.value("next", false);
				const PitchSnapTarget target = snapTargetOf(project, parameters);
				for (ClipPitchSegment* segment : chosen(clip, parameters))
				{
					const double start = segment->pitch + segment->shift;
					double pitch = movedPitch(start, semitones, mode);
					if (target.requested() && mode != "off")
					{
						const std::vector<int> classes = targetClasses(project, *segment, target);
						if (!classes.empty())
							pitch = next ? nextScalePitch(start, pitch, semitones, mode == "relative", classes)
										 : snappedPitch(pitch, classes, mode == "relative");
					}
					moveTo(*segment, pitch);
				}
			});

		edit("clip.quantizePitchSegments",
			"Moves pitch segments to the nearest semitone (Correct Pitch, reference manual pp. 676-677), or with scale "
			"or chordTrackMode to the nearest pitch of a scale (Quantize Pitches, p. 677) or of the chord track "
			"(which needs event, the audio event that places the clip in the project): root 0 is C, type as "
			"midi.transpose's. amount is how much of the way they go, in percent (default 100). With snap relative "
			"they keep their deviation in cents from the semitone they are nearest to; absolute (default) puts them "
			"on the pitch. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"amount", amount}, {"scale", scale}, {"chordTrackMode", chordTrackMode},
				{"snap", {{"type", "string"}, {"enum", {"absolute", "relative"}}}}},
			{}, resultSchema, "Quantize pitch",
			[](Project& project, Clip& clip, const Json& parameters)
			{
				const PitchSnapTarget target = snapTargetOf(project, parameters);
				const double part = parameters.value("amount", 100.0) / 100.0;
				const bool relative = parameters.value("snap", std::string("absolute")) == "relative";
				for (ClipPitchSegment* segment : chosen(clip, parameters))
				{
					const double pitch = segment->pitch + segment->shift;
					double nearest = pitch;
					if (target.requested())
					{
						const std::vector<int> classes = targetClasses(project, *segment, target);
						if (classes.empty())
							continue;
						nearest = snappedPitch(pitch, classes, relative);
					}
					else if (!relative)
					{
						nearest = static_cast<double>(std::lround(pitch));
					}
					moveTo(*segment, pitch + (part * (nearest - pitch)));
				}
			});

		edit("clip.straightenPitchSegments",
			"Straightens the pitch curves of pitch segments (Straighten Curve, reference manual p. 681): amount, in "
			"percent, of what each moves around its pitch, such as vibrato, is taken out; 0 plays the curve as it is, "
			"100 leaves a level pitch. from and to (fractions of each segment from its start, 0 to 1; default "
			"unchanged) "
			"restrict it to that range of the curve (Straighten Ranges of Pitch Curves, p. 682). " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"amount", amount}, {"from", fraction}, {"to", fraction}}, {"amount"}, resultSchema,
			"Straighten pitch",
			[](Project&, Clip& clip, const Json& parameters)
			{
				const double amount = parameters.at("amount").get<double>() / 100.0;
				for (ClipPitchSegment* segment : chosen(clip, parameters))
				{
					const double from = parameters.value("from", segment->straightenFrom);
					const double to = parameters.value("to", segment->straightenTo);
					require(from >= 0.0 && from <= to && to <= 1.0,
						"the range to straighten must be within the segment, from 0 to 1 with from not after to");
					segment->straightenFrom = from;
					segment->straightenTo = to;
					segment->straighten = amount;
				}
			});

		edit("clip.setPitchSegmentFormant",
			"Shifts the formants of pitch segments without changing their pitch or timing (Shift Formant, reference "
			"manual pp. 684-685): percent, from -100 to 100; 0 leaves them as they are, 100 shifts them an octave up "
			"and -100 an octave down. Adds to the clip's own formantShift. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"percent", formant}}, {"percent"}, resultSchema, "Shift formant",
			[](Project&, Clip& clip, const Json& parameters)
			{
				const double percent = parameters.at("percent").get<double>();
				for (ClipPitchSegment* segment : chosen(clip, parameters))
					segment->formant = std::clamp(percent, -g_mostFormant, g_mostFormant);
			});

		edit("clip.setPitchSegmentVolume",
			"Changes the volume of pitch segments (Editing Volume, reference manual p. 685): volume in dB, from -24 to "
			"24; 0 leaves it as it is. A segment plays its audio times the gain at that level. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"volume", volume}}, {"volume"}, resultSchema, "Set pitch volume",
			[](Project&, Clip& clip, const Json& parameters)
			{
				const double level = parameters.at("volume").get<double>();
				for (ClipPitchSegment* segment : chosen(clip, parameters))
					segment->volume = std::clamp(level, -g_mostVolume, g_mostVolume);
			});

		edit("clip.setPitchSegmentMute",
			"Mutes pitch segments (reference manual p. 685): muted true silences them, false unmutes them; a muted "
			"segment plays no volume whatever its volume is. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"muted", boolean}}, {"muted"}, resultSchema, "Mute pitch",
			[](Project&, Clip& clip, const Json& parameters)
			{
				const bool muted = parameters.at("muted").get<bool>();
				for (ClipPitchSegment* segment : chosen(clip, parameters))
					segment->muted = muted;
			});

		model.addEdit(engine,
			{"clip.setPitchBypass", 1,
				"Bypasses the clip's pitch, formant and volume changes (Changes Bypass, reference manual p. 660): "
				"while bypass is true its events play the audio as it is, so that the changes can be compared "
				"with the original; the changes stay stored and turning it off plays them again. " +
					clipText + "Emits clip.changed. Returns the clip and bypass.",
				objectSchema({{"clip", integer}, {"event", integer}, {"bypass", boolean}}, {"bypass"}),
				objectSchema({{"clip", integer}, {"bypass", boolean}}, {"clip", "bypass"}), false},
			"Bypass pitch changes",
			[](Project& project, CommandContext& context)
			{
				Clip& clip = changeable(project, context.parameters());
				clip.pitchBypass = context.parameters().at("bypass").get<bool>();
				context.emit("clip.changed", {{"clip", toJson(project, clip)}});
				return Json{{"clip", clip.id}, {"bypass", clip.pitchBypass}};
			});

		edit("clip.tiltPitchSegments",
			"Tilts the pitch curves of pitch segments (Tilt, reference manual p. 680): raises or lowers the start "
			"(edge start) or the end (edge end) of each segment's curve by semitones, pivoting at its tilt/rotate "
			"anchor (clip.setPitchSegmentAnchor), which stays as it is, and leaving the curve on the other side of "
			"the anchor unchanged. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"edge", {{"type", "string"}, {"enum", {"start", "end"}}}}, {"semitones", number}},
			{"edge", "semitones"}, resultSchema, "Tilt pitch",
			[](Project&, Clip& clip, const Json& parameters)
			{
				const bool start = parameters.at("edge").get<std::string>() == "start";
				const double semitones = parameters.at("semitones").get<double>();
				for (ClipPitchSegment* segment : chosen(clip, parameters))
				{
					double& tilt = start ? segment->tiltStart : segment->tiltEnd;
					tilt = std::clamp(tilt + semitones, -g_mostShift, g_mostShift);
				}
			});

		edit("clip.rotatePitchSegments",
			"Rotates the pitch curves of pitch segments around their tilt/rotate anchor (Rotating a Pitch Curve, "
			"reference manual p. 681): edge is the control dragged, start or end, which moves by semitones; the other "
			"end moves the opposite way in proportion, so the curve turns about the anchor "
			"(clip.setPitchSegmentAnchor). "
			"The anchor must not be at the end dragged. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"edge", {{"type", "string"}, {"enum", {"start", "end"}}}}, {"semitones", number}},
			{"edge", "semitones"}, resultSchema, "Rotate pitch",
			[](Project&, Clip& clip, const Json& parameters)
			{
				const bool start = parameters.at("edge").get<std::string>() == "start";
				const double semitones = parameters.at("semitones").get<double>();
				for (ClipPitchSegment* segment : chosen(clip, parameters))
				{
					const double anchor = std::clamp(segment->anchor, 0.0, 1.0);
					double startTilt = 0.0;
					double endTilt = 0.0;
					if (start)
					{
						require(anchor > 1e-9,
							"the anchor is at the start of the pitch segment: move it to rotate from the start");
						startTilt = semitones;
						endTilt = -semitones * (1.0 - anchor) / anchor;
					}
					else
					{
						require(anchor < 1.0 - 1e-9,
							"the anchor is at the end of the pitch segment: move it to rotate from the end");
						endTilt = semitones;
						startTilt = -semitones * anchor / (1.0 - anchor);
					}
					segment->tiltStart = std::clamp(segment->tiltStart + startTilt, -g_mostShift, g_mostShift);
					segment->tiltEnd = std::clamp(segment->tiltEnd + endTilt, -g_mostShift, g_mostShift);
				}
			});

		edit("clip.setPitchSegmentAnchor",
			"Moves the anchor that tilting and rotating a pitch segment's curve pivots at (Set Tilt/Rotate Anchor, "
			"reference manual p. 680): anchor is its place along each segment, 0 at its start to 1 at its end; 0.5 "
			"without anchor resets it to the center. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"anchor", fraction}}, {}, resultSchema, "Set pitch anchor",
			[](Project&, Clip& clip, const Json& parameters)
			{
				const double anchor = parameters.value("anchor", 0.5);
				require(
					anchor >= 0.0 && anchor <= 1.0, "anchor must be from 0 to 1, from the segment's start to its end");
				for (ClipPitchSegment* segment : chosen(clip, parameters))
					segment->anchor = anchor;
			});

		edit("clip.warpPitchSegments",
			"Moves the start or end of a pitch segment in time (Warping Segments, reference manual pp. 682-683): edge "
			"is start or end, and frames how many clip frames later it plays, negative for earlier, through the clip's "
			"free warp markers. Markers anchor the segment's other end and the adjacent segment's outer end, so that "
			"the segment and its neighbour stretch or squeeze around them. The timing does not follow the project's "
			"tempo. A segment edge at the clip's start or end can't be warped. " +
				clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"edge", {{"type", "string"}, {"enum", {"start", "end"}}}}, {"frames", integer}},
			{"edge", "frames"}, resultSchema, "Warp pitch",
			[](Project& project, Clip& clip, const Json& parameters)
			{
				const bool start = parameters.at("edge").get<std::string>() == "start";
				const auto frames = parameters.at("frames").get<time::Samples>();
				const std::vector<ClipPitchSegment*> picked = chosen(clip, parameters);
				require(picked.size() == 1, "warp takes one pitch segment");
				ClipPitchSegment& segment = *picked.front();
				if (frames == 0)
					return;
				const time::Samples length = project.media.at(clip.media).length;
				const time::Samples position = start ? segment.start : segment.end;
				require(position > 0 && position < length,
					"the segment's " + std::string(start ? "start" : "end") + " at " + std::to_string(position) +
						" is at the clip's edge and can't be warped");
				require(frames > -length && frames < length, "frames must be within the clip's length");
				const auto index = static_cast<size_t>(&segment - clip.pitchSegments.data());
				const std::vector<dsp::WarpPoint> map = clipWarpMap(clip.warp, length);
				const std::vector<WarpMarker> unchanged = clip.warp.markers;
				const auto currentTarget = [&map](time::Samples at)
				{ return std::llround(dsp::warpTarget(map, static_cast<double>(at))); };
				const auto addAnchor = [&](time::Samples at)
				{
					if (at <= 0 || at >= length)
						return;
					if (std::any_of(clip.warp.markers.begin(), clip.warp.markers.end(),
							[at](const WarpMarker& marker) { return marker.position == at; }))
						return;
					const time::Samples target = currentTarget(at);
					if (target > 0 && target < length)
						clip.warp.markers.push_back({at, target});
				};
				if (start)
				{
					if (index > 0)
						addAnchor(clip.pitchSegments[index - 1].start);
					addAnchor(segment.end);
				}
				else
				{
					addAnchor(segment.start);
					if (index + 1 < clip.pitchSegments.size())
						addAnchor(clip.pitchSegments[index + 1].end);
				}
				const time::Samples target = currentTarget(position) + frames;
				const auto found = std::find_if(clip.warp.markers.begin(), clip.warp.markers.end(),
					[position](const WarpMarker& marker) { return marker.position == position; });
				if (found != clip.warp.markers.end())
					found->target = target;
				else
					clip.warp.markers.push_back({position, target});
				checkMarkers(clip.warp, length, unchanged);
			});

		edit("clip.resetPitchSegments",
			"Resets pitch segments to their audio (reference manual p. 686): what is pitch (Reset Pitch Changes), "
			"curve (Reset Pitch Curve Changes, including tilt and rotation), formant (Reset Formant Shift Changes), "
			"volume (Reset Volume Changes, including muting), warp (Reset Warp Changes: removes the warp markers that "
			"warp the chosen segments, of all segments without segments) or all (default). " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts},
				{"what", {{"type", "string"}, {"enum", {"pitch", "curve", "formant", "volume", "warp", "all"}}}}},
			{}, resultSchema, "Reset pitch",
			[](Project& project, Clip& clip, const Json& parameters)
			{
				const std::string what = parameters.value("what", std::string("all"));
				const bool pitchChanges = what == "pitch" || what == "all";
				const bool curveChanges = what == "curve" || what == "all";
				const bool formantChanges = what == "formant" || what == "all";
				const bool volumeChanges = what == "volume" || what == "all";
				const bool warpChanges = what == "warp" || what == "all";
				const std::vector<ClipPitchSegment*> picked = chosen(clip, parameters);
				if (pitchChanges || curveChanges || formantChanges || volumeChanges)
				{
					for (ClipPitchSegment* segment : picked)
					{
						if (pitchChanges)
							segment->shift = 0.0;
						if (curveChanges)
						{
							segment->straighten = 0.0;
							segment->tiltStart = 0.0;
							segment->tiltEnd = 0.0;
							segment->straightenFrom = 0.0;
							segment->straightenTo = 1.0;
						}
						if (formantChanges)
							segment->formant = 0.0;
						if (volumeChanges)
						{
							segment->volume = 0.0;
							segment->muted = false;
						}
					}
				}
				if (warpChanges)
					resetSegmentWarps(project, clip, picked);
			});

		edit("clip.splitPitchSegments",
			"Splits pitch segments at clip frame at (reference manual p. 669): each chosen segment that spans at "
			"becomes two notes meeting there. Each part's pitch is recalculated as the median of the segment's "
			"pitch and curve over it, and its curve from that; its shift, tilt, anchor and straighten range are "
			"divided so that it plays as before. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"at", integer}}, {"at"}, resultSchema, "Split pitch",
			[](Project& project, Clip& clip, const Json& parameters)
			{
				const auto at = parameters.at("at").get<time::Samples>();
				const double rate = project.media.at(clip.media).sampleRate;
				const std::vector<ClipPitchSegment*> picked = chosen(clip, parameters);
				const std::set<const ClipPitchSegment*> which(picked.begin(), picked.end());
				std::vector<ClipPitchSegment> result;
				result.reserve(clip.pitchSegments.size() + picked.size());
				bool splitAny = false;
				for (const ClipPitchSegment& source : clip.pitchSegments)
				{
					if (which.count(&source) == 0 || at <= source.start || at >= source.end)
					{
						result.push_back(source);
						continue;
					}
					splitAny = true;
					const double f =
						static_cast<double>(at - source.start) / static_cast<double>(source.end - source.start);
					ClipPitchSegment left = source;
					left.end = at;
					ClipPitchSegment right = source;
					right.start = at;
					splitEdits(source, f, left, right);
					const std::vector<const ClipPitchSegment*> pieces{&source};
					recalculate(left, pieces, rate);
					recalculate(right, pieces, rate);
					result.push_back(std::move(left));
					result.push_back(std::move(right));
				}
				require(splitAny, "no chosen pitch segment contains frame " + std::to_string(at) + " inside");
				clip.pitchSegments = std::move(result);
			});

		edit("clip.gluePitchSegments",
			"Glues pitch segments (reference manual p. 670): one chosen segment joins the next one, or with direction "
			"previous the one before it; several chosen segments must be contiguous and become one. The glued segment "
			"spans from the first's start to the last's end, and its edits are the first's. Its pitch is recalculated "
			"as the median of the joined segments' stored pitches and curves over that span, with the last value "
			"carried through gaps, and its curve from that; no audio is read. A curve holds values at most 7 "
			"semitones from its segment's pitch, so gluing a long note at 60 to a shorter one at 76 and splitting them "
			"again gives 67 for the second; clip.detectPitch with start and end finds such a stretch's pitch anew. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"direction", {{"type", "string"}, {"enum", {"previous", "next"}}}}}, {},
			resultSchema, "Glue pitch",
			[](Project& project, Clip& clip, const Json& parameters)
			{
				const double rate = project.media.at(clip.media).sampleRate;
				const std::string direction = parameters.value("direction", std::string("next"));
				const std::vector<ClipPitchSegment*> picked = chosen(clip, parameters);
				require(!picked.empty(), "glue needs a pitch segment");
				std::vector<size_t> indices;
				indices.reserve(picked.size());
				for (const ClipPitchSegment* segment : picked)
					indices.push_back(static_cast<size_t>(segment - clip.pitchSegments.data()));
				std::sort(indices.begin(), indices.end());
				indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
				size_t first = indices.front();
				size_t last = indices.back();
				if (indices.size() == 1 && direction == "previous")
				{
					require(first > 0,
						"no pitch segment before the one at " + std::to_string(clip.pitchSegments[first].start));
					--first;
				}
				else if (indices.size() == 1)
				{
					require(last + 1 < clip.pitchSegments.size(),
						"no pitch segment after the one at " + std::to_string(clip.pitchSegments[last].start));
					++last;
				}
				else
				{
					for (size_t i = 1; i < indices.size(); ++i)
						require(indices[i] == indices[i - 1] + 1, "glue needs contiguous pitch segments");
				}
				std::vector<const ClipPitchSegment*> pieces;
				pieces.reserve(last - first + 1);
				for (size_t i = first; i <= last; ++i)
					pieces.push_back(&clip.pitchSegments[i]);
				ClipPitchSegment merged = clip.pitchSegments[first];
				merged.end = clip.pitchSegments[last].end;
				recalculate(merged, pieces, rate);
				clip.pitchSegments[first] = std::move(merged);
				clip.pitchSegments.erase(clip.pitchSegments.begin() + static_cast<std::ptrdiff_t>(first + 1),
					clip.pitchSegments.begin() + static_cast<std::ptrdiff_t>(last + 1));
			});

		edit("clip.deletePitchSegments",
			"Deletes pitch segments (reference manual p. 670): they are no longer notes, and play as their audio "
			"does. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}}, {}, resultSchema, "Delete pitch",
			[](Project&, Clip& clip, const Json& parameters)
			{
				const std::vector<ClipPitchSegment*> picked = chosen(clip, parameters);
				std::set<time::Samples> starts;
				for (const ClipPitchSegment* segment : picked)
					starts.insert(segment->start);
				clip.pitchSegments.erase(
					std::remove_if(clip.pitchSegments.begin(), clip.pitchSegments.end(),
						[&starts](const ClipPitchSegment& segment) { return starts.count(segment.start) != 0; }),
					clip.pitchSegments.end());
			});

		edit("clip.resizePitchSegments",
			"Moves the start and end of one pitch segment (reference manual p. 671): start and end are new clip "
			"frames, either or both; they stop at the clip's bounds and at the neighbours' ends, so that segments "
			"don't overlap. segments names the one segment. Its pitch is recalculated as the median of the segment's "
			"stored pitch and curve over the new range, and its curve from that; the edits stay. No audio is read: a "
			"part added on either side carries the segment's first or last value on, also where the audio has a pitch "
			"or the end was moved in and out again; clip.detectPitch with start and end finds such a stretch's pitch "
			"anew. " +
				clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"start", integer}, {"end", integer}}, {}, resultSchema, "Resize pitch",
			[](Project& project, Clip& clip, const Json& parameters)
			{
				require(parameters.contains("start") || parameters.contains("end"),
					"give start or end, the clip frame to resize a pitch segment to");
				const std::vector<ClipPitchSegment*> picked = chosen(clip, parameters);
				require(picked.size() == 1, "resize takes one pitch segment");
				ClipPitchSegment& segment = *picked.front();
				const auto index = static_cast<size_t>(&segment - clip.pitchSegments.data());
				const time::Samples length = project.media.at(clip.media).length;
				const time::Samples lower = index > 0 ? clip.pitchSegments[index - 1].end : 0;
				const time::Samples upper =
					index + 1 < clip.pitchSegments.size() ? clip.pitchSegments[index + 1].start : length;
				const time::Samples start = std::clamp(parameters.value("start", segment.start), lower, upper);
				const time::Samples end = std::clamp(parameters.value("end", segment.end), lower, upper);
				require(start < end, "start must be before end");
				const ClipPitchSegment original = segment;
				const std::vector<const ClipPitchSegment*> pieces{&original};
				segment.start = start;
				segment.end = end;
				recalculate(segment, pieces, project.media.at(clip.media).sampleRate);
			});

		model.addEdit(engine,
			{"clip.extractMidi", 1,
				"Extracts MIDI from an audio event's pitch segments into a MIDI part (Extract MIDI, reference manual "
				"pp. 687-689): notes at the nearest semitone of each segment's pitch and shift over the event's "
				"sections. pitchMode: notes (default, notes only), staticPitchBend (a pitch bend at each note to its "
				"segment's pitch), continuousPitchBend (pitch bends along each segment's curve), "
				"noteExpressionPitchBend or noteExpressionTuning (those curves as each note's pitchBend or tuning "
				"expression); pitchBendRange is 1 to 24 semitones (default 2). volumeMode: fixed (default, velocity 0 "
				"to 1, default 100/127), dynamic (velocity from each segment's audio level), controller (a control "
				"change curve of the audio's level, controller 0 to 127, default 7), noteExpressionController (that "
				"controller as MIDI expression points of each note) or noteExpressionVolume (the audio's level as "
				"each note's volume expression). Destination: track (a MIDI or instrument track, such as the first "
				"selected, where earlier extractions are replaced), neither (a new MIDI track named after the clip) "
				"or clipboard (the range clipboard, with no undo step and nothing returned). Emits note.added, "
				"controller.added and midiPart.added or midiPart.changed. Returns the track and part.",
				objectSchema({{"event", integer},
								 {"pitchMode",
									 {{"type", "string"},
										 {"enum",
											 {"notes", "staticPitchBend", "continuousPitchBend",
												 "noteExpressionPitchBend", "noteExpressionTuning"}}}},
								 {"pitchBendRange", {{"type", "number"}, {"minimum", 1}, {"maximum", 24}}},
								 {"volumeMode",
									 {{"type", "string"},
										 {"enum",
											 {"fixed", "dynamic", "controller", "noteExpressionController",
												 "noteExpressionVolume"}}}},
								 {"velocity", {{"type", "number"}, {"minimum", 0}, {"maximum", 1}}},
								 {"controller", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
								 {"track", integer}, {"clipboard", boolean}},
					{"event"}),
				objectSchema({{"track", integer}, {"part", integer}}), false},
			"Extract MIDI",
			[&model](Project& project, CommandContext& context) { return extractMidi(model, project, context); });
	}
}
