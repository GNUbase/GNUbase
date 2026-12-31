// SPDX-License-Identifier: GPL-3.0-or-later
// Audio pitch editing (#183): docs/features/pitch-editing.md. A job finds the notes of a clip's audio, the commands
// change how far each plays from its pitch, and the render snapshot turns that into the pitch map of dsp::WarpReader.
#include "engine/document/pitchsegments.h"

#include "engine/analysis/pitch.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/offlineprocessing.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/warp.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/midi/functions.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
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
				segment.straightenTo <= 1.0 &&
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

		// The pitch closest to a pitch: a semitone, or one of the scale.
		double nearestPitch(double pitch, const std::optional<midi::Scale>& scale)
		{
			const int around = static_cast<int>(std::lround(pitch));
			if (!scale)
				return around;
			int nearest = midi::nearestInScale(around, *scale);
			for (int candidate = around - 6; candidate <= around + 6; ++candidate)
				if (midi::nearestInScale(candidate, *scale) == candidate &&
					std::abs(candidate - pitch) < std::abs(nearest - pitch))
					nearest = candidate;
			return nearest;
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

	bool edited(const ClipPitchSegment& segment)
	{
		return segment.shift != 0.0 || curveEdited(segment);
	}

	bool playsPitchEdits(const Clip& clip, const AudioEvent& event)
	{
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
		// What the segments add, from each point on.
		std::vector<dsp::PitchPoint> edits;
		const ClipPitchSegment* previous = nullptr;
		for (const ClipPitchSegment& segment : clip.pitchSegments)
		{
			const auto start = static_cast<double>(segment.start);
			const auto end = static_cast<double>(segment.end);
			if (!edited(segment) || start >= map.back().source || end <= map.front().source)
				continue;
			const bool joined = previous != nullptr && previous->end == segment.start;
			if (joined)
				edits.pop_back(); // the end of the one before, which this one's start stands for
			const auto shiftAt = [&segment](double frame) { return segment.shift + curveOffset(segment, frame); };
			// Notes that move alike play on without a seam between them.
			if (!joined || curveEdited(*previous) || curveEdited(segment) || previous->shift != segment.shift)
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

	dsp::StretchAlgorithm playedAlgorithm(const Clip& clip, const AudioEvent& event, dsp::StretchAlgorithm algorithm)
	{
		algorithm.preserveFormants = algorithm.preserveFormants || playsPitchEdits(clip, event);
		return algorithm;
	}

	Json toJson(const ClipPitchSegment& segment)
	{
		return {{"start", segment.start}, {"end", segment.end}, {"pitch", segment.pitch},
			{"curve", curveText(segment.curve)}, {"shift", segment.shift}, {"straighten", segment.straighten},
			{"tiltStart", segment.tiltStart}, {"tiltEnd", segment.tiltEnd}, {"anchor", segment.anchor},
			{"straightenFrom", segment.straightenFrom}, {"straightenTo", segment.straightenTo}};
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

	void registerPitchSegmentCommands(ProjectModel& model, Engine& engine, Jobs& jobs)
	{
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		const Json text = {{"type", "string"}};
		const Json starts = {{"type", "array"}, {"items", integer}};
		const Json amount = {{"type", "number"}, {"minimum", 0}, {"maximum", 100}};
		const Json fraction = {{"type", "number"}, {"minimum", 0}, {"maximum", 1}};
		const Json segmentSchema =
			objectSchema({{"start", integer}, {"end", integer}, {"pitch", number}, {"curve", text}, {"shift", number},
							 {"straighten", number}, {"tiltStart", number}, {"tiltEnd", number}, {"anchor", fraction},
							 {"straightenFrom", fraction}, {"straightenTo", fraction}},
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
			"segment from 0 to 1). It plays at pitch + shift + the curve's edits.";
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
		edit("clip.movePitchSegments",
			"Raises or lowers pitch segments by semitones, with fractions (reference manual pp. 674-675). snap is the "
			"Pitch Snap Mode: absolute (default) ends each on the semitone closest to where it goes, relative moves "
			"by whole semitones and keeps its deviation in cents, off moves freely. A segment plays at most 24 "
			"semitones from its audio's pitch, with its formants kept. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"semitones", number}, {"snap", snap}}, {"semitones"}, resultSchema, "Move pitch",
			[](Project&, Clip& clip, const Json& parameters)
			{
				const auto semitones = parameters.at("semitones").get<double>();
				const std::string mode = parameters.value("snap", std::string("absolute"));
				for (ClipPitchSegment* segment : chosen(clip, parameters))
					moveTo(*segment, movedPitch(segment->pitch + segment->shift, semitones, mode));
			});

		const Json scale = objectSchema({{"root", {{"type", "integer"}, {"minimum", 0}, {"maximum", 11}}},
											{"type", {{"type", "string"}, {"enum", midi::scaleTypeNames()}}}},
			{"root", "type"});
		edit("clip.quantizePitchSegments",
			"Moves pitch segments to the nearest semitone (Correct Pitch, reference manual pp. 676-677), or with scale "
			"to the nearest pitch of a scale (Quantize Pitches, p. 677): root 0 is C, type as midi.transpose's. amount "
			"is how much of the way they go, in percent (default 100). With snap relative they keep their deviation in "
			"cents from the semitone they are nearest to; absolute (default) puts them on the pitch. " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"amount", amount}, {"scale", scale},
				{"snap", {{"type", "string"}, {"enum", {"absolute", "relative"}}}}},
			{}, resultSchema, "Quantize pitch",
			[](Project&, Clip& clip, const Json& parameters)
			{
				std::optional<midi::Scale> to;
				if (parameters.contains("scale"))
				{
					const Json& given = parameters.at("scale");
					const auto type = midi::scaleTypeFromName(given.at("type").get<std::string>());
					require(type.has_value(), "scale.type is not a scale type");
					to = midi::Scale{given.at("root").get<int>(), type.value_or(midi::ScaleType::Major)};
				}
				const double part = parameters.value("amount", 100.0) / 100.0;
				const bool relative = parameters.value("snap", std::string("absolute")) == "relative";
				for (ClipPitchSegment* segment : chosen(clip, parameters))
				{
					const double pitch = segment->pitch + segment->shift;
					const double nearest = relative ? nearestPitch(std::round(pitch), to) + pitch - std::round(pitch)
													: nearestPitch(pitch, to);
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
			"curve (Reset Pitch Curve Changes, including tilt and rotation), warp (Reset Warp Changes: removes the "
			"warp markers that warp the chosen segments, of all segments without segments) or all (default). " +
				chosenText + clipText + "Emits clip.changed. " + resultText,
			{{"segments", starts}, {"what", {{"type", "string"}, {"enum", {"pitch", "curve", "warp", "all"}}}}}, {},
			resultSchema, "Reset pitch",
			[](Project& project, Clip& clip, const Json& parameters)
			{
				const std::string what = parameters.value("what", std::string("all"));
				const bool pitchChanges = what == "pitch" || what == "all";
				const bool curveChanges = what == "curve" || what == "all";
				const bool warpChanges = what == "warp" || what == "all";
				const std::vector<ClipPitchSegment*> picked = chosen(clip, parameters);
				if (pitchChanges || curveChanges)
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
	}
}
