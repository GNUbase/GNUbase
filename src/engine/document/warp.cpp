// SPDX-License-Identifier: GPL-3.0-or-later
// Tempo matching and warping (#144, reference manual pp. 648-658): a clip's warp settings are in the clip, so each
// command is one undo step and changes nothing if it fails (ProjectModel::addEdit). Playback warps in real time on the
// disk threads (dsp::WarpReader); flattening renders the same into a new file on the command thread.
#include "engine/document/warp.h"

#include "engine/audio/playback.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/chordtrack.h"
#include "engine/document/pitchsegments.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/media/backup.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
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

		constexpr double g_mapStep = 4096.0;
		constexpr double g_maxTempo = 999.0;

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

		// A limit as text: 0.25, 4.
		std::string limitText(double value)
		{
			return value == std::floor(value) ? std::to_string(std::llround(value)) : Json(value).dump();
		}

		const MediaFile& mediaOf(const Project& project, const Clip& clip)
		{
			return project.media.at(clip.media);
		}

		Clip& clipOf(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("clip").get<ObjectId>();
			const auto found = project.clips.find(id);
			require(found != project.clips.end(), "no clip " + std::to_string(id));
			return found->second;
		}

		// The free warp markers as a map from clip frames to the clip frames they play at.
		std::vector<dsp::WarpPoint> markerMap(const ClipWarp& warp, double length)
		{
			std::vector<dsp::WarpPoint> map{{0.0, 0.0}};
			for (const WarpMarker& marker : warp.markers)
				if (static_cast<double>(marker.position) < length && static_cast<double>(marker.target) < length)
					map.push_back({static_cast<double>(marker.position), static_cast<double>(marker.target)});
			map.push_back({length, length});
			return map;
		}

		// The definition grid: clip frames to beats from the grid start, linear between the beats edited and at the
		// clip's tempo beyond them.
		class Definition
		{
		public:
			Definition(const ClipWarp& warp, double tempo, double sampleRate)
				: m_framesPerBeat(sampleRate * 60.0 / tempo)
			{
				m_anchors.push_back({static_cast<double>(warp.gridStart), 0.0});
				for (const BeatEdit& edit : warp.beats)
					m_anchors.push_back({static_cast<double>(edit.frame), static_cast<double>(edit.beat)});
			}

			double beatAt(double frame) const
			{
				if (frame <= m_anchors.front().source || m_anchors.size() == 1)
					return m_anchors.front().target + ((frame - m_anchors.front().source) / m_framesPerBeat);
				if (frame >= m_anchors.back().source)
					return m_anchors.back().target + ((frame - m_anchors.back().source) / m_framesPerBeat);
				return dsp::warpTarget(m_anchors, frame);
			}

			double frameAt(double beat) const
			{
				if (beat <= m_anchors.front().target || m_anchors.size() == 1)
					return m_anchors.front().source + ((beat - m_anchors.front().target) * m_framesPerBeat);
				if (beat >= m_anchors.back().target)
					return m_anchors.back().source + ((beat - m_anchors.back().target) * m_framesPerBeat);
				return dsp::warpSource(m_anchors, beat);
			}

		private:
			double m_framesPerBeat;
			std::vector<dsp::WarpPoint> m_anchors; // source: the clip frame, target: the beat
		};

		Json warpResult(const Project& project, const Clip& clip, CommandContext& context)
		{
			Json json = toJson(project, clip);
			Json warp = json.at("warp");
			context.emit("clip.changed", {{"clip", std::move(json)}});
			return {{"clip", clip.id}, {"warp", std::move(warp)}};
		}

		// Gives a clip without a tempo one, for its definition grid.
		void defineTempo(const Project& project, Clip& clip)
		{
			if (clip.warp.tempo <= 0.0)
				clip.warp.tempo = definitionTempo(project, clip);
		}

		// Checks that the beats edited come one after the other in time, after the grid start.
		void checkBeats(const ClipWarp& warp, time::Samples length)
		{
			time::Samples frame = warp.gridStart;
			int64_t beat = 0;
			for (const BeatEdit& edit : warp.beats)
			{
				require(edit.beat > beat && edit.frame > frame,
					"beat " + std::to_string(edit.beat) + " must come after beat " + std::to_string(beat) +
						" and the grid start");
				beat = edit.beat;
				frame = edit.frame;
			}
			require(warp.gridStart < length && frame < length,
				"the grid must start before the clip ends (" + std::to_string(length) + ")");
		}

		void sortBeats(ClipWarp& warp)
		{
			std::sort(warp.beats.begin(), warp.beats.end(),
				[](const BeatEdit& a, const BeatEdit& b) { return a.beat < b.beat; });
		}

		// Real-time warping stretches audio within its preset's range (dsp::WarpReader), 4 times to a quarter as long
		// for most: no section between two markers, or a marker and the clip's end, may go beyond.
		void checkRatio(const WarpMarker& from, const WarpMarker& to, const ClipWarp& warp)
		{
			const dsp::StretchLimits limits = realtimeLimits(warp);
			const double ratio = warp.stretch * static_cast<double>(to.target - from.target) /
				static_cast<double>(to.position - from.position);
			require(ratio >= limits.minRatio && ratio <= limits.maxRatio,
				"the " + warp.preset + " preset can stretch audio in real time to " + limitText(limits.minRatio) +
					" to " + limitText(limits.maxRatio) + " times as long: the audio from " +
					std::to_string(from.position) + " to " + std::to_string(to.position) + " would play " +
					std::to_string(ratio) + " times as long");
		}

		// All sections, for another preset, if its range is narrower than the one before it had.
		void checkRatios(const ClipWarp& warp, time::Samples length, const dsp::StretchLimits& before)
		{
			const dsp::StretchLimits limits = realtimeLimits(warp);
			if (limits.minRatio <= before.minRatio && limits.maxRatio >= before.maxRatio)
				return;
			WarpMarker from;
			for (const WarpMarker& marker : warp.markers)
				checkRatio(std::exchange(from, marker), marker, warp);
			checkRatio(from, {length, length}, warp);
		}

		WarpMarker& markerAt(ClipWarp& warp, time::Samples position)
		{
			const auto found = std::find_if(warp.markers.begin(), warp.markers.end(),
				[position](const WarpMarker& marker) { return marker.position == position; });
			require(found != warp.markers.end(), "no warp marker at " + std::to_string(position));
			return *found;
		}

		std::vector<ObjectId> eventList(const Project& project, const Json& parameters)
		{
			std::vector<ObjectId> events;
			for (const Json& id : parameters.at("events"))
			{
				const auto event = id.get<ObjectId>();
				require(project.audioEvents.count(event) != 0, "no audio event " + std::to_string(event));
				if (std::find(events.begin(), events.end(), event) == events.end())
					events.push_back(event);
			}
			return events;
		}

		// A file in folder named after name that isn't there yet.
		fs::path newFile(const fs::path& folder, const std::string& name)
		{
			fs::path path = folder / fs::u8path(name + ".wav");
			std::error_code error;
			for (int n = 2; fs::exists(path, error); ++n)
				path = folder / fs::u8path(name + " " + std::to_string(n) + ".wav");
			return path;
		}

		// Renders what the event plays of its clip, warped as it plays and with the clip's fades where playback puts
		// them (warpedClipEdges), into a 32-bit float WAV file.
		AudioFileInfo renderWarped(const MediaFile& media, const Clip& clip, std::vector<dsp::WarpPoint> map,
			const dsp::StretchAlgorithm& algorithm, const std::vector<dsp::PitchPoint>& pitch,
			const std::vector<dsp::FormantPoint>& formants, const std::vector<dsp::GainPoint>& gains,
			const fs::path& path)
		{
			const WarpedClipEdges edges = warpedClipEdges(clip, media.length, map);
			const GainRamp fadeIn{edges.start, edges.fadeInEnd, clip.fadeIn, false};
			const GainRamp fadeOut{edges.fadeOutStart, edges.end, clip.fadeOut, true};
			dsp::WarpReader reader(
				AudioFileReader::open(media.path), std::move(map), algorithm, pitch, 0, formants, gains);
			const AudioFileInfo& info = reader.info();
			fs::create_directories(path.parent_path());
			WriteOptions options;
			options.sampleFormat = SampleFormat::Float32;
			options.sampleRate = info.sampleRate;
			options.channels = info.channels;
			const std::unique_ptr<AudioFileWriter> writer = AudioFileWriter::create(path.u8string(), options);
			constexpr size_t block = 4096;
			std::vector<float> buffer(block * static_cast<size_t>(info.channels));
			const auto channels = static_cast<size_t>(info.channels);
			time::Samples left = info.frames;
			while (left > 0)
			{
				const size_t got = reader.read(buffer.data(), std::min<size_t>(block, static_cast<size_t>(left)));
				if (got == 0)
					break;
				const time::Samples at = info.frames - left;
				for (size_t f = 0; f < got; ++f)
				{
					const time::Samples frame = at + static_cast<time::Samples>(f);
					double gain = 1.0;
					if (edges.fadeInEnd > edges.start)
						gain *= fadeIn.gainAt(frame);
					if (edges.end > edges.fadeOutStart)
						gain *= fadeOut.gainAt(frame);
					for (size_t c = 0; c < channels; ++c)
						buffer[(f * channels) + c] *= static_cast<float>(gain);
				}
				writer->write(buffer.data(), got);
				left -= static_cast<time::Samples>(got);
			}
			writer->close();
			AudioFileInfo written = info;
			written.frames = info.frames - left;
			return written;
		}
	}

	std::vector<dsp::WarpPoint> clipWarpMap(const ClipWarp& warp, time::Samples length)
	{
		return markerMap(warp, static_cast<double>(length));
	}

	dsp::StretchAlgorithm stretchAlgorithm(const ClipWarp& warp)
	{
		return {dsp::stretchPresetFromString(warp.preset).value_or(dsp::StretchPreset::Quality),
			{warp.window, warp.smear}, warp.formantShift};
	}

	dsp::StretchLimits realtimeLimits(const ClipWarp& warp)
	{
		return dsp::stretchLimits(stretchAlgorithm(warp).preset, dsp::StretchMode::RealTime);
	}

	const char* const g_stretchParametersText =
		"The spectral presets are for factors of up to 100 and sound design: spectral keeps tones clean and smears "
		"attacks, smear leaves only the color of the sound. window (ms, 10 to 1000, default 100) is how much audio "
		"their spectra span, longer being smoother; smear (0 to 100 %, default 50) how long the smear preset holds "
		"what sounded, 100 freezing it. formantShift (semitones, -24 to 24, default 0) shifts the spectral envelope on "
		"its own, with the presets quality, efficient, spectral and smear. ";

	dsp::StretchAlgorithm stretchAlgorithmFrom(const Json& parameters, dsp::StretchAlgorithm algorithm)
	{
		algorithm.preset = dsp::stretchPresetFromString(parameters.value("preset", std::string()))
							   .value_or(algorithm.preset); // the schemas only let known names through
		algorithm.spectral.window = parameters.value("window", algorithm.spectral.window);
		algorithm.spectral.smear = parameters.value("smear", algorithm.spectral.smear);
		algorithm.formantShift = parameters.value("formantShift", algorithm.formantShift);
		require(algorithm.spectral.window >= dsp::g_minSpectralWindow &&
				algorithm.spectral.window <= dsp::g_maxSpectralWindow,
			"window must be from 10 to 1000 ms");
		require(algorithm.spectral.smear >= 0.0 && algorithm.spectral.smear <= 100.0, "smear must be from 0 to 100");
		require(std::abs(algorithm.formantShift) <= dsp::g_maxFormantShift, "formantShift must be from -24 to 24");
		return algorithm;
	}

	void checkMarkers(ClipWarp& warp, time::Samples length, const std::vector<WarpMarker>& unchanged)
	{
		std::sort(warp.markers.begin(), warp.markers.end(),
			[](const WarpMarker& a, const WarpMarker& b) { return a.position < b.position; });
		// The warp the markers made before the edit, from the clip's start to its end.
		std::vector<dsp::WarpPoint> map{{0.0, 0.0}};
		for (const WarpMarker& marker : unchanged)
			map.push_back({static_cast<double>(marker.position), static_cast<double>(marker.target)});
		map.push_back({static_cast<double>(length), static_cast<double>(length)});
		std::sort(map.begin(), map.end(),
			[](const dsp::WarpPoint& a, const dsp::WarpPoint& b) { return a.source < b.source; });
		// Within half a frame of the map: no further than rounding puts a marker inserted on it (#1266).
		const auto onMap = [&map](const WarpMarker& marker)
		{
			return std::abs(static_cast<double>(marker.target) -
					   dsp::warpTarget(map, static_cast<double>(marker.position))) <= 0.5;
		};
		// Whether the section from one marker to the next plays as before, give or take that rounding: both ends on
		// the map with no point of it in between (the map is sorted: a binary search, as dsp::warpTarget's).
		const auto asBefore = [&map, &onMap](const WarpMarker& from, const WarpMarker& to)
		{
			const auto next = std::upper_bound(map.begin(), map.end(), static_cast<double>(from.position),
				[](double source, const dsp::WarpPoint& point) { return source < point.source; });
			return next != map.end() && next->source >= static_cast<double>(to.position) && onMap(from) && onMap(to);
		};
		WarpMarker before;
		for (const WarpMarker& marker : warp.markers)
		{
			require(marker.position > 0 && marker.position < length && marker.target > 0 && marker.target < length,
				"a warp marker and where it goes must be within the clip (1 to " + std::to_string(length - 1) + ")");
			require(marker.position > before.position && marker.target > before.target,
				"warp markers can't pass each other: the marker at " + std::to_string(marker.position) +
					" must go after " + std::to_string(before.target));
			if (!asBefore(before, marker))
				checkRatio(before, marker, warp);
			before = marker;
		}
		if (const WarpMarker end{length, length}; !asBefore(before, end))
			checkRatio(before, end, warp);
	}

	EventWarp::EventWarp(const Project& project, const AudioEvent& event)
		: EventWarp(project.clips.at(event.clip).warp, definitionTempo(project, project.clips.at(event.clip)),
			  static_cast<double>(mediaOf(project, project.clips.at(event.clip)).length),
			  mediaOf(project, project.clips.at(event.clip)).sampleRate, project.sampleRate, project.tempo,
			  event.position, static_cast<double>(event.offset), static_cast<double>(event.length))
	{
	}

	EventWarp::EventWarp(const ClipWarp& warp, double definitionTempo, double mediaLength, double mediaSampleRate,
		double sampleRate, const time::TempoMap& tempo, time::Position eventPosition, double eventOffset,
		double eventLength)
		: m_tempo(&tempo), m_sampleRate(sampleRate), m_ratio(sampleRate / mediaSampleRate), m_stretch(warp.stretch),
		  m_framesPerBeat(mediaSampleRate * 60.0 / (definitionTempo > 0.0 ? definitionTempo : 1.0)),
		  m_eventOffset(eventOffset), m_eventLength(eventLength), m_musical(warp.musical),
		  m_markers(markerMap(warp, mediaLength))
	{
		m_anchors.push_back({static_cast<double>(warp.gridStart), 0.0});
		for (const BeatEdit& edit : warp.beats)
			m_anchors.push_back({static_cast<double>(edit.frame), static_cast<double>(edit.beat)});
		const double offset = warpedFrame(eventOffset);
		m_startTicks = static_cast<double>(time::toTicks(eventPosition, tempo, sampleRate));
		m_startBeat = beatAt(offset);
		m_startFrame = offset;
		m_startSamples = samplesAt(0.0);
	}

	double EventWarp::warpedFrame(double frame) const
	{
		return dsp::warpTarget(m_markers, frame);
	}

	double EventWarp::beatAt(double frame) const
	{
		if (frame <= m_anchors.front().source || m_anchors.size() == 1)
			return m_anchors.front().target + ((frame - m_anchors.front().source) / m_framesPerBeat);
		if (frame >= m_anchors.back().source)
			return m_anchors.back().target + ((frame - m_anchors.back().source) / m_framesPerBeat);
		return dsp::warpTarget(m_anchors, frame);
	}

	double EventWarp::samplesAt(double beats) const
	{
		const auto ticks = std::llround(m_startTicks + (beats * static_cast<double>(time::g_ticksPerQuarter)));
		return m_tempo->toSeconds(ticks) * m_sampleRate;
	}

	double EventWarp::offset(double frame) const
	{
		const double warpedAt = warpedFrame(frame);
		if (!m_musical)
			return (warpedAt - m_startFrame) * m_ratio * m_stretch;
		return samplesAt((beatAt(warpedAt) - m_startBeat) * m_stretch) - m_startSamples;
	}

	double EventWarp::unstretchedLength() const
	{
		const double end = warpedFrame(m_eventOffset + m_eventLength);
		return m_musical ? (beatAt(end) - m_startBeat) * static_cast<double>(time::g_ticksPerQuarter)
						 : (end - m_startFrame) * m_ratio;
	}

	double EventWarp::frameAt(double samples) const
	{
		// The samples grow with the frame: bracket it, widening from the event, then halve the bracket.
		auto low = m_eventOffset;
		double high = low;
		double step = std::max(1.0, m_eventLength);
		while (offset(high) < samples && step < 1e15)
		{
			high += step;
			step *= 2.0;
		}
		step = std::max(1.0, m_eventLength);
		while (offset(low) > samples && step < 1e15)
		{
			low -= step;
			step *= 2.0;
		}
		for (int i = 0; i < 100 && high - low > 1e-6; ++i)
		{
			const double middle = (low + high) / 2.0;
			if (offset(middle) < samples)
				low = middle;
			else
				high = middle;
		}
		return (low + high) / 2.0;
	}

	std::vector<double> EventWarp::breaks() const
	{
		std::vector<double> result;
		result.reserve(m_markers.size() + m_anchors.size());
		for (const dsp::WarpPoint& point : m_markers)
			result.push_back(point.source);
		if (m_musical)
			for (const dsp::WarpPoint& anchor : m_anchors)
				result.push_back(dsp::warpSource(m_markers, anchor.source));
		return result;
	}

	namespace
	{
		// A warped event's playedLength and fadeRoom (audioEventJson).
		std::pair<time::Samples, time::Samples> warpedLengths(const Project& project, const AudioEvent& event)
		{
			const EventSpan span = eventSpan(project, event);
			return {span.end - span.start, fadeRoom(project, event)};
		}
	}

	void addWarpedLengths(Json& json, const Project& project, const AudioEvent& event)
	{
		if (!warped(project.clips.at(event.clip)))
			return;
		const auto [playedLength, room] = warpedLengths(project, event);
		json["playedLength"] = playedLength;
		json["fadeRoom"] = room;
	}

	Json audioEventJson(const Project& project, const AudioEvent& event)
	{
		Json json = toJson(event);
		addWarpedLengths(json, project, event);
		return json;
	}

	void announceWarpedEvents(const Project& before, const Project& after, CommandContext& context)
	{
		// Only the tempo, the media, the clips and the events move them (#1183).
		if (before.audioEvents == after.audioEvents && before.clips == after.clips && before.tempo == after.tempo &&
			before.media == after.media && before.sampleRate == after.sampleRate)
			return;
		for (const auto& [id, event] : after.audioEvents)
		{
			const auto previous = before.audioEvents.find(id);
			const bool now = warped(after.clips.at(event.clip));
			const bool was = previous != before.audioEvents.end() && warped(before.clips.at(previous->second.clip));
			if (!now && !was)
				continue;
			// An event that changed is announced with toJson's fields alone: again with its lengths.
			if (previous != before.audioEvents.end() && previous->second == event && now == was &&
				warpedLengths(after, event) == warpedLengths(before, previous->second))
				continue;
			context.emit("audioEvent.changed", {{"event", audioEventJson(after, event)}});
		}
	}

	bool warped(const Clip& clip)
	{
		return clip.warp.musical || !clip.warp.markers.empty() || clip.warp.stretch != 1.0;
	}

	namespace
	{
		void noteEventStart(ClipEventStarts& starts, time::Ticks at, bool plays)
		{
			std::optional<time::Ticks>& first = plays ? starts.playing : starts.inactive;
			first = std::min(first.value_or(at), at);
		}
	}

	double definitionTempo(const ClipWarp& warp, const time::TempoMap& tempo, const ClipEventStarts& starts)
	{
		if (warp.tempo > 0.0)
			return warp.tempo;
		// The events that play decide, so that they play as before. Without one, inactive track versions' events do:
		// they play the clip as soon as their version is active (#1461, #1534).
		// The audio of a stretched clip is that much faster than it plays (#2872).
		const double bpm = tempo.bpmAt(starts.playing.value_or(starts.inactive.value_or(0)));
		return warp.stretch == 1.0 ? bpm : std::clamp(bpm * warp.stretch, 1.0, g_maxTempo);
	}

	double definitionTempo(const Project& project, const Clip& clip)
	{
		if (clip.warp.tempo > 0.0)
			return clip.warp.tempo;
		ClipEventStarts starts;
		forEveryEventAndPart(
			project,
			[&](const AudioEvent& event, bool plays)
			{
				if (event.clip == clip.id)
					noteEventStart(starts, time::toTicks(event.position, project.tempo, project.sampleRate), plays);
			},
			[](const AudioPart&, bool) {}, [](const MidiPart&, bool) {});
		return definitionTempo(clip.warp, project.tempo, starts);
	}

	std::map<ObjectId, double> definitionTempos(const Project& project)
	{
		std::map<ObjectId, ClipEventStarts> starts;
		for (const auto& [id, clip] : project.clips)
			if (clip.warp.tempo <= 0.0)
				starts[id];
		forEveryEventAndPart(
			project,
			[&](const AudioEvent& event, bool plays)
			{
				const auto found = starts.find(event.clip);
				if (found == starts.end())
					return;
				noteEventStart(found->second, time::toTicks(event.position, project.tempo, project.sampleRate), plays);
			},
			[](const AudioPart&, bool) {}, [](const MidiPart&, bool) {});
		std::map<ObjectId, double> tempos;
		for (const auto& [id, clip] : project.clips)
		{
			const auto found = starts.find(id);
			tempos[id] =
				definitionTempo(clip.warp, project.tempo, found != starts.end() ? found->second : ClipEventStarts{});
		}
		return tempos;
	}

	StretchRoom stretchRoom(const Project& project, const AudioEvent& event)
	{
		const Clip& clip = project.clips.at(event.clip);
		const EventWarp warp(project, event);
		double shortest = 1.0;
		double longest = 1.0;
		const auto count = [&shortest, &longest](double ratio)
		{
			shortest = std::min(shortest, ratio);
			longest = std::max(longest, ratio);
		};
		const std::vector<dsp::WarpPoint> map =
			markerMap(clip.warp, static_cast<double>(mediaOf(project, clip).length));
		for (size_t i = 1; i < map.size(); ++i)
		{
			count((map[i].target - map[i - 1].target) / (map[i].source - map[i - 1].source));
			// In musical mode the tempo stretches what the event plays of the section too: on average over it. The
			// markers count alone as well, as checkMarkers has them.
			const double from = std::max(map[i - 1].source, static_cast<double>(event.offset));
			const double to = std::min(map[i].source, static_cast<double>(event.offset + event.length));
			if (clip.warp.musical && from < to)
				count((warp.offset(to) - warp.offset(from)) / ((to - from) * warp.ratio() * clip.warp.stretch));
		}
		// A little within the range, so that rounding in the warp map doesn't leave it.
		constexpr double inside = 1e-9;
		const dsp::StretchLimits limits = realtimeLimits(clip.warp);
		return {clip.warp.musical, warp.unstretchedLength(),
			std::min(clip.warp.stretch, limits.minRatio / shortest * (1.0 + inside)),
			std::max(clip.warp.stretch, limits.maxRatio / longest * (1.0 - inside))};
	}

	HeardMap heardMap(
		const std::vector<dsp::WarpPoint>& old, const std::function<double(double)>& at, std::vector<double> breaks)
	{
		const double oldEnd = old.back().source;
		// Step back past what rounding through the processes can undo.
		const auto left = [&at](double frame) { return at(frame - 0.001); };
		breaks.erase(std::remove_if(breaks.begin(), breaks.end(),
						 [oldEnd](double frame) { return frame <= 0.0 || frame >= oldEnd; }),
			breaks.end());
		std::sort(breaks.begin(), breaks.end());
		// Where audio was heard, to where it is heard now: each stretch of it is as many times as long as its frames.
		HeardMap heard;
		heard.map.push_back({0.0, at(0.0)});
		double from = 0.0;
		const auto stretchTo = [&](double to, double atTo)
		{
			const double startTarget = dsp::warpTarget(old, from);
			const double end = dsp::warpTarget(old, to);
			heard.map.push_back(
				{end, heard.map.back().target + ((end - startTarget) * (atTo - at(from)) / (to - from))});
			from = to;
		};
		for (const double frame : breaks)
		{
			if (frame - from < 1e-6)
				continue;
			const double atLeft = left(frame);
			stretchTo(frame, atLeft);
			// Audio inserted at frame moves everything after it right by the frames inserted; it doesn't stretch what
			// comes before it.
			if (const double jump = at(frame) - atLeft; jump > 0.5)
			{
				const dsp::WarpPoint last = heard.map.back();
				heard.map.push_back({last.source, last.target + jump});
			}
			heard.breaks.push_back(heard.map.back().source);
		}
		stretchTo(oldEnd, left(oldEnd));
		return heard;
	}

	void moveWarp(ClipWarp& warp, const std::function<double(double)>& at, std::vector<double> breaks,
		time::Samples oldLength, time::Samples length, double sampleRate)
	{
		const auto oldEnd = static_cast<double>(oldLength);
		constexpr double below = -std::numeric_limits<double>::infinity();
		// Step back past what rounding through the processes can undo.
		const auto left = [&at](double frame) { return at(frame - 0.001); };
		const std::vector<dsp::WarpPoint> old = markerMap(warp, oldEnd);
		const auto slope = [&old](double frame, bool after)
		{
			const auto next = after
				? std::upper_bound(old.begin(), old.end(), frame,
					  [](double value, const dsp::WarpPoint& point) { return value < point.source; })
				: std::lower_bound(old.begin(), old.end(), frame,
					  [](const dsp::WarpPoint& point, double value) { return point.source < value; });
			size_t index = static_cast<size_t>(next - old.begin());
			if (index > 0)
				--index;
			index = std::min(index, old.size() - 2);
			return (old[index + 1].target - old[index].target) / (old[index + 1].source - old[index].source);
		};
		struct Splice
		{
			double position = 0.0; // where the inserted audio starts in the new clip
			double end = 0.0;      // where it ends
			double oldTarget = 0.0;
			double oldPosition = 0.0;
			bool markerAtStart = false;
		};
		std::sort(breaks.begin(), breaks.end());
		// Audio removed at the clip's end leaves the warp, grid and markers in front of it as they were.
		const auto preservesPrefix = [&]()
		{
			if (length > oldLength)
				return false;
			const auto newEnd = static_cast<double>(length);
			if (std::abs(at(newEnd) - newEnd) > 0.5)
				return false;
			return std::all_of(breaks.begin(), breaks.end(),
				[&](double frame)
				{
					if (frame <= 0.0 || frame > newEnd)
						return true;
					return std::abs(left(frame) - frame) <= 0.5 && std::abs(at(frame) - frame) <= 0.5;
				});
		};
		if (preservesPrefix())
		{
			std::vector<WarpMarker> markers;
			for (const WarpMarker& marker : warp.markers)
				if (marker.position < length && marker.target < length)
					markers.push_back(marker);
			warp.markers = std::move(markers);
			warp.quantizeOrigin.reset();
			warp.created.clear();
			warp.gridStart = std::min<time::Samples>(warp.gridStart, length - 1);
			std::vector<BeatEdit> beats;
			for (const BeatEdit& edit : warp.beats)
				if (edit.frame > warp.gridStart && edit.frame < length)
					beats.push_back(edit);
			warp.beats = std::move(beats);
			return;
		}
		std::vector<Splice> splices;
		double lastBreak = 0.0;
		for (const double frame : breaks)
		{
			if (frame <= 0.0 || frame >= oldEnd || frame - lastBreak <= 1e-6)
				continue;
			lastBreak = frame;
			const double atLeft = left(frame);
			const double atRight = at(frame);
			if (atRight - atLeft <= 0.5)
				continue;
			Splice splice;
			splice.position = atLeft;
			splice.end = atRight;
			splice.oldPosition = frame;
			splice.oldTarget = dsp::warpTarget(old, frame);
			splice.markerAtStart =
				std::any_of(warp.markers.begin(), warp.markers.end(), [frame](const WarpMarker& marker)
					{ return std::abs(static_cast<double>(marker.position) - frame) <= 0.5; });
			splices.push_back(splice);
		}
		HeardMap heard = heardMap(old, at, std::move(breaks));
		std::vector<double> bends = std::move(heard.breaks);
		const auto heardLeft = [&heard](double source)
		{
			if (source >= heard.map.back().source)
				return heard.map.back().target;
			return dsp::warpTarget(heard.map, std::nextafter(source, below));
		};
		// Shorter audio can bring anchors together: only those that still come one after the other stay.
		WarpMarker before;
		double lastKept = 0.0; // the target it had
		std::vector<WarpMarker> markers;
		for (const WarpMarker& marker : warp.markers)
		{
			const auto target = static_cast<double>(marker.target);
			const WarpMarker next{std::llround(at(static_cast<double>(marker.position))),
				std::llround(dsp::warpTarget(heard.map, target))};
			if (next.position <= before.position || next.target <= before.target || next.position >= length ||
				next.target >= length)
				continue;
			markers.push_back(next);
			before = next;
			lastKept = target;
		}
		// The clip's end always plays at its end, so a section behind the last marker kept can be heard elsewhere than
		// the map says. The grid goes by the clip's new warp then, which bends at that marker, to stay on the audio.
		const double oldEndLeft = left(oldEnd);
		const bool mapped =
			markers.size() == warp.markers.size() && std::abs(heard.map.back().target - oldEndLeft) <= 2.0;
		if (!mapped)
			for (const WarpMarker& marker : warp.markers)
				if (static_cast<double>(marker.target) >= lastKept)
					bends.push_back(static_cast<double>(marker.target));
		// An insertion at the end of the clip leaves all audio in front where it was; a marker at the old end keeps
		// the stretch before it and lets what comes after follow one to one.
		if (static_cast<double>(length) > oldEndLeft + 0.5 && oldEndLeft > 0.5 &&
			oldEndLeft < static_cast<double>(length) - 0.5 && std::abs(slope(oldEnd, false) - 1.0) > 1e-12)
			markers.push_back({std::llround(oldEndLeft), std::llround(heardLeft(oldEnd))});
		for (const Splice& splice : splices)
		{
			const double atLeft = heardLeft(splice.oldTarget);
			if (splice.position > 0.5 && splice.position < static_cast<double>(length) - 0.5 &&
				std::abs(slope(splice.oldPosition, false) - 1.0) > 1e-12)
				markers.push_back({std::llround(splice.position), std::llround(atLeft)});
			if (splice.end > 0.5 && splice.end < static_cast<double>(length) - 0.5 && !splice.markerAtStart &&
				std::abs(slope(splice.oldPosition, true) - 1.0) > 1e-12)
				markers.push_back(
					{std::llround(splice.end), std::llround(dsp::warpTarget(heard.map, splice.oldTarget))});
		}
		std::sort(markers.begin(), markers.end(), [](const WarpMarker& a, const WarpMarker& b)
			{ return std::tie(a.position, a.target) < std::tie(b.position, b.target); });
		{
			std::vector<WarpMarker> settled;
			settled.reserve(markers.size());
			WarpMarker keptBefore;
			for (const WarpMarker& marker : markers)
			{
				if (marker.position <= keptBefore.position || marker.target <= keptBefore.target ||
					marker.position >= length || marker.target >= length)
					continue;
				settled.push_back(marker);
				keptBefore = marker;
			}
			markers = std::move(settled);
		}
		warp.markers = std::move(markers);
		warp.quantizeOrigin.reset();
		warp.created.clear();
		const std::vector<dsp::WarpPoint> now = markerMap(warp, static_cast<double>(length));
		const auto moved = [&](double frame)
		{ return mapped ? dsp::warpTarget(heard.map, frame) : dsp::warpTarget(now, at(dsp::warpSource(old, frame))); };
		const auto gridStart = static_cast<double>(warp.gridStart);
		const time::Samples newStart = std::min<time::Samples>(std::llround(moved(gridStart)), length - 1);
		if (warp.tempo <= 0.0)
		{
			warp.gridStart = newStart;
			return;
		}
		const Definition grid(warp, warp.tempo, sampleRate);
		std::map<int64_t, double> beats; // to their frames before the edit
		for (const BeatEdit& edit : warp.beats)
			beats[edit.beat] = static_cast<double>(edit.frame);
		double last = gridStart;
		for (const double frame : bends)
		{
			if (frame <= gridStart || frame >= oldEnd)
				continue;
			last = std::max(last, frame);
			const double beat = grid.beatAt(frame);
			const double low = std::floor(beat + 1e-6);
			const double high = std::ceil(beat - 1e-6);
			for (const double whole : {low, high})
				if (whole > 0.0 && grid.frameAt(whole) < oldEnd)
					beats.emplace(static_cast<int64_t>(whole), grid.frameAt(whole));
			// An insertion that starts on a beat moves the audio of that beat behind it; pin the beat before too, so
			// that the grid in front of the insertion stays where it was.
			const bool insertion = std::any_of(splices.begin(), splices.end(),
				[frame](const Splice& splice) { return std::abs(splice.oldTarget - frame) <= 0.5; });
			if (low == high && insertion)
			{
				const double prior = low - 1.0;
				if (prior > 0.0 && grid.frameAt(prior) < oldEnd)
					beats.emplace(static_cast<int64_t>(prior), grid.frameAt(prior));
			}
		}
		if (const double span = moved(oldEnd) - moved(last); last < oldEnd && span > 1e-6)
		{
			if (const double audioSpan = oldEnd - last; std::abs(span - audioSpan) > 0.5)
				warp.tempo = std::clamp(warp.tempo * audioSpan / span, 1.0 / g_maxMovedTempo, g_maxMovedTempo);
		}
		warp.gridStart = newStart;
		warp.beats.clear();
		time::Samples previous = warp.gridStart;
		for (const auto& [beat, frame] : beats)
			if (const auto next = static_cast<time::Samples>(std::llround(moved(frame)));
				next > previous && next < length)
			{
				warp.beats.push_back({beat, next});
				previous = next;
			}
		// Beats back where the tempo puts them, as when the process that moved them goes, are no edited ones.
		ClipWarp plain = warp;
		plain.beats.clear();
		const Definition even(plain, warp.tempo, sampleRate);
		if (std::all_of(warp.beats.begin(), warp.beats.end(),
				[&even](const BeatEdit& edit)
				{
					return std::abs(even.frameAt(static_cast<double>(edit.beat)) - static_cast<double>(edit.frame)) <=
						1.0;
				}))
			warp.beats.clear();
	}

	double definitionBeatAt(const Project& project, const Clip& clip, double frame)
	{
		const MediaFile& media = mediaOf(project, clip);
		const Definition definition(clip.warp, definitionTempo(project, clip), media.sampleRate);
		return definition.beatAt(dsp::warpTarget(markerMap(clip.warp, static_cast<double>(media.length)), frame));
	}

	double warpedOffset(const Project& project, const AudioEvent& event, double frame)
	{
		return EventWarp(project, event).offset(frame);
	}

	double warpedFrameAt(const Project& project, const AudioEvent& event, double offset)
	{
		return EventWarp(project, event).frameAt(offset);
	}

	std::vector<dsp::WarpPoint> warpMap(const Project& project, const AudioEvent& event)
	{
		const EventWarp warp(project, event);
		const auto start = static_cast<double>(event.offset);
		const double end = start + static_cast<double>(event.length);
		std::vector<double> frames;
		for (int64_t step = 0; start + (static_cast<double>(step) * g_mapStep) < end; ++step)
			frames.push_back(start + (static_cast<double>(step) * g_mapStep));
		frames.push_back(end);
		for (const double at : warp.breaks())
			if (at > start && at < end)
				frames.push_back(at);
		std::sort(frames.begin(), frames.end());
		std::vector<dsp::WarpPoint> map;
		for (const double frame : frames)
		{
			const double target = warp.offset(frame) / warp.ratio();
			if (map.empty() || (frame > map.back().source && target > map.back().target))
				map.push_back({frame, target});
		}
		if (map.size() < 2) // an event without length
			map.push_back({end + 1.0, 1.0});
		return map;
	}

	std::vector<dsp::WarpPoint> playedMap(const Project& project, const AudioEvent& event)
	{
		if (warped(project.clips.at(event.clip)))
			return warpMap(project, event);
		const auto offset = static_cast<double>(event.offset);
		const auto length = static_cast<double>(std::max<time::Samples>(event.length, 1));
		return {{offset, 0.0}, {offset + length, length}};
	}

	WarpedClipEdges warpedClipEdges(const Clip& clip, time::Samples length, const std::vector<dsp::WarpPoint>& map)
	{
		const auto at = [&map](time::Samples frame)
		{ return static_cast<time::Samples>(std::llround(dsp::warpTarget(map, static_cast<double>(frame)))); };
		return {at(0), at(clip.fadeIn.length), at(length - clip.fadeOut.length), at(length)};
	}

	void ProjectModel::registerWarpCommands(Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		const Json boolean = {{"type", "boolean"}};
		const Json preset = {{"type", "string"}, {"enum", dsp::stretchPresetNames()}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		const Json markersSchema = {{"type", "array"},
			{"items", objectSchema({{"position", integer}, {"target", integer}}, {"position", "target"})}};
		const Json warpSchema = objectSchema(
			{{"musical", boolean}, {"tempo", number}, {"beatsPerBar", integer}, {"gridStart", integer},
				{"beats",
					{{"type", "array"},
						{"items", objectSchema({{"beat", integer}, {"frame", integer}}, {"beat", "frame"})}}},
				{"markers", markersSchema}, {"stretch", number}, {"preset", preset}, {"window", number},
				{"smear", number}, {"formantShift", number},
				{"quantizeOrigin",
					objectSchema(
						{{"original", markersSchema}, {"quantized", markersSchema}}, {"original", "quantized"})},
				{"created", ids}},
			{"musical", "tempo", "beatsPerBar", "gridStart", "beats", "markers", "stretch", "preset"});
		const Json resultSchema = objectSchema({{"clip", integer}, {"warp", warpSchema}}, {"clip", "warp"});
		const std::string warpText =
			"A clip's warp has musical (musical mode: its beats follow the project's tempo), its definition: tempo "
			"(BPM of quarter notes, 0 until one is set), beatsPerBar, gridStart (the clip frame of beat 0, which may "
			"precede the audio) and beats "
			"(the beats, counted in quarters from the grid start, that Auto Adjust or Manual Adjust put elsewhere "
			"than the tempo would, each at a clip frame), its free warp markers (each plays the audio at its "
			"position where the clip frame target would play without it), stretch (how many times as long all of it "
			"plays on top of the others, 0.25 to 4, or 0.1 to 100 with the spectral presets, as event.resize with mode "
			"timeStretch sets it) and preset, the time stretch algorithm of real-time warping, with window, smear and "
			"formantShift; after warp quantizing also quantizeOrigin, the markers before it "
			"(original) and as it "
			"left them (quantized), and created, the positions of the markers quantize.createWarpMarkers made. Emits "
			"clip.changed. Returns the clip's id and its warp.";
		const std::string markerRules =
			"Markers can't pass each other, and no section between two of them, or one and the clip's start or end, "
			"may play more than 4 times or less than a quarter as long, the real-time stretcher's range (0.1 to 100 "
			"times with the spectral presets); a section "
			"that plays as it did, as in a project from before the range was checked, may stay beyond it. ";

		addEdit(engine,
			{"clip.setWarp", 1,
				"Changes a clip's musical mode and definition (the Definition and Warp sections of the sample "
				"editor, the pool's Musical Mode column, reference manual pp. 616, 648-650): musical turns musical "
				"mode on or off, which in a clip without a tempo takes the project's at the start of its first event "
				"on the active track versions, or without one there on an inactive version, so that nothing changes "
				"until the tempo does, and ends the clip's stretch, which its tempo takes the place of; tempo (1-999 "
				"BPM); bars and beats, its length from the "
				"grid start to its end in bars and quarters, which sets the tempo that makes it that long; "
				"beatsPerBar (1-64); gridStart (a clip frame, 0 or more; the edited beats move with it); preset (the "
				"algorithm preset of real-time warping, refused where its range is too narrow for the clip's warp), "
				"window, smear and formantShift. " +
					std::string(g_stretchParametersText) + "What isn't given stays. " + warpText,
				objectSchema({{"clip", integer}, {"musical", boolean}, {"tempo", number}, {"bars", integer},
								 {"beats", integer}, {"beatsPerBar", integer}, {"gridStart", integer},
								 {"preset", preset}, {"window", number}, {"smear", number}, {"formantShift", number}},
					{"clip"}),
				resultSchema, false},
			"Set musical mode",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = clipOf(project, parameters);
				ClipWarp& warp = clip.warp;
				const time::Samples length = mediaOf(project, clip).length;
				warp.beatsPerBar = parameters.value("beatsPerBar", warp.beatsPerBar);
				require(warp.beatsPerBar >= 1 && warp.beatsPerBar <= 64, "beatsPerBar must be from 1 to 64");
				if (parameters.contains("gridStart"))
				{
					const auto start = parameters.at("gridStart").get<time::Samples>();
					// Only Set Definition from Tempo puts the grid start before the audio, by up to a quarter.
					require(start >= 0, "gridStart must be 0 or more");
					for (BeatEdit& edit : warp.beats)
						edit.frame += start - warp.gridStart;
					warp.gridStart = start;
				}
				const dsp::StretchAlgorithm algorithm = stretchAlgorithmFrom(parameters, stretchAlgorithm(warp));
				const dsp::StretchLimits limits = realtimeLimits(warp);
				warp.preset = dsp::toString(algorithm.preset);
				warp.window = algorithm.spectral.window;
				warp.smear = algorithm.spectral.smear;
				warp.formantShift = algorithm.formantShift;
				if (parameters.contains("tempo"))
				{
					warp.tempo = parameters.at("tempo").get<double>();
					require(warp.tempo >= 1.0 && warp.tempo <= g_maxTempo, "tempo must be from 1 to 999 BPM");
				}
				if (parameters.contains("bars") || parameters.contains("beats"))
				{
					const int64_t quarters = (parameters.value("bars", int64_t{0}) * warp.beatsPerBar) +
						parameters.value("beats", int64_t{0});
					require(quarters > 0, "bars and beats must make a length");
					warp.tempo = static_cast<double>(quarters) * 60.0 * mediaOf(project, clip).sampleRate /
						static_cast<double>(length - warp.gridStart);
					require(warp.tempo >= 1.0 && warp.tempo <= g_maxTempo,
						"that length makes a tempo of " + std::to_string(warp.tempo) + " BPM, not 1 to 999");
					warp.beats.clear();
				}
				const bool was = std::exchange(warp.musical, parameters.value("musical", warp.musical));
				if (warp.musical)
					defineTempo(project, clip);
				if (warp.musical && !was) // in the tempo it got, or replaced by following the project's
					warp.stretch = 1.0;
				checkRatios(warp, length, limits);
				checkBeats(warp, length);
				return warpResult(project, clip, context);
			});

		addEdit(engine,
			{"clip.autoAdjust", 1,
				"Extracts a clip's definition grid from its hitpoints (Auto Adjust, reference manual pp. 651-652): "
				"the section from start to end (clip frames; default the whole clip) is taken to start and end at a "
				"barline and to be bars bars long (default: the whole bars nearest its length at the clip's tempo, or "
				"the project's without one). That makes the clip's tempo and grid start; every beat with a hitpoint "
				"that counts within a quarter beat of it is then edited to be at that hitpoint. The snap point of "
				"event, "
				"an audio event of the clip such as the one the sample editor shows, moves to the start of the "
				"section (emitting audioEvent.changed). Fails without such hitpoints. " +
					warpText,
				objectSchema(
					{{"clip", integer}, {"event", integer}, {"start", integer}, {"end", integer}, {"bars", integer}},
					{"clip"}),
				resultSchema, false},
			"Auto adjust",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = clipOf(project, parameters);
				const MediaFile& media = mediaOf(project, clip);
				const auto start = parameters.value("start", time::Samples{0});
				const auto end = parameters.value("end", media.length);
				require(start >= 0 && start < end && end <= media.length,
					"the section must be within the clip (0 to " + std::to_string(media.length) + ")");
				const std::vector<bool> active = activeHitpoints(project, clip);
				std::vector<time::Samples> hits;
				for (size_t i = 0; i < clip.hitpoints.size(); ++i)
					if (active[i] && clip.hitpoints[i].position >= start && clip.hitpoints[i].position < end)
						hits.push_back(clip.hitpoints[i].position);
				require(!hits.empty(), "the clip has no hitpoints there: detect them first (clip.detectHitpoints)");
				ClipWarp& warp = clip.warp;
				const auto frames = static_cast<double>(end - start);
				const double tempo = definitionTempo(project, clip);
				const int64_t bars = parameters.value("bars",
					std::max<int64_t>(1,
						std::llround(
							frames * tempo / 60.0 / media.sampleRate / static_cast<double>(warp.beatsPerBar))));
				require(bars >= 1, "bars must be 1 or more");
				const int64_t quarters = bars * warp.beatsPerBar;
				const double beatFrames = frames / static_cast<double>(quarters);
				warp.tempo = media.sampleRate * 60.0 / beatFrames;
				require(warp.tempo >= 1.0 && warp.tempo <= g_maxTempo,
					"that makes a tempo of " + std::to_string(warp.tempo) + " BPM, not 1 to 999");
				warp.gridStart = start;
				warp.beats.clear();
				for (int64_t beat = 1; beat < quarters; ++beat)
				{
					const double expected = static_cast<double>(start) + (static_cast<double>(beat) * beatFrames);
					const auto nearest = std::min_element(hits.begin(), hits.end(),
						[expected](time::Samples a, time::Samples b)
						{
							return std::abs(static_cast<double>(a) - expected) <
								std::abs(static_cast<double>(b) - expected);
						});
					if (std::abs(static_cast<double>(*nearest) - expected) < beatFrames / 4.0 &&
						*nearest != std::llround(expected) &&
						(warp.beats.empty() || *nearest > warp.beats.back().frame))
						warp.beats.push_back({beat, *nearest});
				}
				checkBeats(warp, media.length);
				if (parameters.contains("event"))
				{
					const auto id = parameters.at("event").get<ObjectId>();
					const auto event = project.audioEvents.find(id);
					require(event != project.audioEvents.end() && event->second.clip == clip.id,
						"no audio event " + std::to_string(id) + " of clip " + std::to_string(clip.id));
					event->second.snapPoint = start;
					context.emit("audioEvent.changed", {{"event", toJson(event->second)}});
				}
				return warpResult(project, clip, context);
			});

		addEdit(engine,
			{"clip.adjustGrid", 1,
				"Corrects a clip's definition grid by hand (Manual Adjust, reference manual pp. 652-654), moving a "
				"line of the grid to the clip frame frame. mode start: the grid start, and the beats edited with it "
				"(Set Grid Start); stretch: makes beat beat (default the second bar's first) be at frame by changing "
				"the tempo, dropping the beats edited, so that every bar is as long (Stretch Grid); bar: puts beat "
				"beat at frame and the beats edited after it with it (Set Bar Position, Move Following Bars); beat: "
				"puts beat beat at frame alone (Set Beat Position); remove: drops the edit of beat beat (Remove Beat "
				"Edit). A clip without a tempo gets the project's first. " +
					warpText,
				objectSchema(
					{{"clip", integer},
						{"mode", {{"type", "string"}, {"enum", {"start", "stretch", "bar", "beat", "remove"}}}},
						{"beat", integer}, {"frame", integer}},
					{"clip", "mode"}),
				resultSchema, false},
			"Adjust grid",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = clipOf(project, parameters);
				const MediaFile& media = mediaOf(project, clip);
				ClipWarp& warp = clip.warp;
				defineTempo(project, clip);
				const std::string mode = parameters.at("mode").get<std::string>();
				const int64_t beat = parameters.value("beat", int64_t{warp.beatsPerBar});
				require(mode == "start" || beat >= 1, "beat must be 1 or more");
				require(mode == "remove" || parameters.contains("frame"), "give the frame to move the line to");
				const auto frame = parameters.value("frame", time::Samples{0});
				const auto edit = std::find_if(
					warp.beats.begin(), warp.beats.end(), [beat](const BeatEdit& e) { return e.beat == beat; });
				if (mode == "start")
				{
					require(frame >= 0, "the grid start must be 0 or more");
					for (BeatEdit& each : warp.beats)
						each.frame += frame - warp.gridStart;
					warp.gridStart = frame;
				}
				else if (mode == "stretch")
				{
					require(frame > warp.gridStart, "the beat must be after the grid start");
					warp.tempo = static_cast<double>(beat) * 60.0 * media.sampleRate /
						static_cast<double>(frame - warp.gridStart);
					require(warp.tempo >= 1.0 && warp.tempo <= g_maxTempo,
						"that makes a tempo of " + std::to_string(warp.tempo) + " BPM, not 1 to 999");
					warp.beats.clear();
				}
				else if (mode == "bar")
				{
					const Definition definition(warp, warp.tempo, media.sampleRate);
					const time::Samples by = frame - std::llround(definition.frameAt(static_cast<double>(beat)));
					for (BeatEdit& each : warp.beats)
						if (each.beat > beat)
							each.frame += by;
					if (edit != warp.beats.end())
						edit->frame = frame;
					else
						warp.beats.push_back({beat, frame});
				}
				else if (mode == "beat")
				{
					if (edit != warp.beats.end())
						edit->frame = frame;
					else
						warp.beats.push_back({beat, frame});
				}
				else
				{
					require(edit != warp.beats.end(), "beat " + std::to_string(beat) + " isn't edited");
					warp.beats.erase(edit);
				}
				sortBeats(warp);
				checkBeats(warp, media.length);
				return warpResult(project, clip, context);
			});

		addEdit(engine,
			{"audioEvent.addWarpMarker", 1,
				"Free Warp in the project window and the audio part editor (reference manual p. 1467): inserts a "
				"marker "
				"at the audio under position and makes it play at to, both project sample positions. Maps through the "
				"event's musical mode, definition and existing markers. Anchors a trimmed event's offset if inserting "
				"the marker "
				"would otherwise move it. " +
					markerRules + warpText,
				objectSchema({{"event", integer}, {"position", integer}, {"to", integer}}, {"event", "position", "to"}),
				resultSchema, false},
			"Insert warp marker",
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto id = parameters.at("event").get<ObjectId>();
				const auto found = project.audioEvents.find(id);
				require(found != project.audioEvents.end(), "no audio event " + std::to_string(id));
				const AudioEvent& event = found->second;
				const auto start =
					static_cast<double>(time::toSamples(event.position, project.tempo, project.sampleRate));
				const auto frame = [&project, &event, start](time::Samples at)
				{ return warpedFrameAt(project, event, static_cast<double>(at) - start); };
				const auto position = std::llround(frame(parameters.at("position").get<time::Samples>()));
				// A marker's target is in the definition grid's frames, before the free warp markers. Remove
				// their inverse from the frame at the release, while keeping musical mode and the event offset.
				const auto target = std::llround(
					EventWarp(project, event).warpedFrame(frame(parameters.at("to").get<time::Samples>())));
				const Clip& clip = project.clips.at(event.clip);
				if (event.offset > 0 && position > event.offset &&
					std::none_of(clip.warp.markers.begin(), clip.warp.markers.end(),
						[&event, position](const WarpMarker& marker)
						{ return marker.position >= event.offset && marker.position < position; }))
				{
					// Inserting into the segment containing the event's offset would also move the offset. Keep
					// its old mapping, so the dragged audio actually reaches the requested time after insertion.
					const auto offset =
						std::llround(EventWarp(project, event).warpedFrame(static_cast<double>(event.offset)));
					runEdit("clip.addWarpMarker", project,
						{{"clip", event.clip}, {"position", event.offset}, {"target", offset}}, context);
				}
				return runEdit("clip.addWarpMarker", project,
					{{"clip", event.clip}, {"position", position}, {"target", target}}, context);
			});

		addEdit(engine,
			{"clip.addWarpMarker", 1,
				"Inserts a free warp marker into a clip at position (a clip frame) that plays it at target, default "
				"position (Free Warp, reference manual pp. 654-655). " +
					markerRules + warpText,
				objectSchema({{"clip", integer}, {"position", integer}, {"target", integer}}, {"clip", "position"}),
				resultSchema, false},
			"Insert warp marker",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = clipOf(project, parameters);
				const std::vector<WarpMarker> unchanged = clip.warp.markers;
				const auto position = parameters.at("position").get<time::Samples>();
				require(std::none_of(clip.warp.markers.begin(), clip.warp.markers.end(),
							[position](const WarpMarker& marker) { return marker.position == position; }),
					"there is a warp marker at " + std::to_string(position) + " already");
				clip.warp.markers.push_back({position, parameters.value("target", position)});
				checkMarkers(clip.warp, mediaOf(project, clip).length, unchanged);
				return warpResult(project, clip, context);
			});

		addEdit(engine,
			{"clip.setWarpMarker", 1,
				"Moves the free warp marker of a clip at position so that it plays at target, a clip frame "
				"(Correcting Warp Marker Positions, reference manual p. 656). " +
					markerRules + warpText,
				objectSchema(
					{{"clip", integer}, {"position", integer}, {"target", integer}}, {"clip", "position", "target"}),
				resultSchema, false},
			"Move warp marker",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = clipOf(project, parameters);
				const std::vector<WarpMarker> unchanged = clip.warp.markers;
				markerAt(clip.warp, parameters.at("position").get<time::Samples>()).target =
					parameters.at("target").get<time::Samples>();
				checkMarkers(clip.warp, mediaOf(project, clip).length, unchanged);
				return warpResult(project, clip, context);
			});

		addEdit(engine,
			{"clip.removeWarpMarkers", 1,
				"Removes the free warp markers of a clip at positions (Deleting Warp Markers, reference manual p. "
				"656), or without positions all of them, which resets the free warp edits and leaves musical mode "
				"and the definition as they are (Reset, p. 656). " +
					warpText,
				objectSchema({{"clip", integer}, {"positions", ids}}, {"clip"}), resultSchema, false},
			"Remove warp markers",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip& clip = clipOf(project, parameters);
				// A marker the user adds at the frame of a removed one that quantize.createWarpMarkers made is the
				// user's own: the Reset of the Warp Marker Creation Rules leaves it (#1668).
				std::vector<time::Samples>& created = clip.warp.created;
				if (!parameters.contains("positions"))
				{
					clip.warp.markers.clear();
					created.clear();
				}
				for (const Json& position : parameters.value("positions", Json::array()))
				{
					const WarpMarker& marker = markerAt(clip.warp, position.get<time::Samples>());
					created.erase(std::remove(created.begin(), created.end(), marker.position), created.end());
					clip.warp.markers.erase(clip.warp.markers.begin() + (&marker - clip.warp.markers.data()));
				}
				return warpResult(project, clip, context);
			});

		addEdit(engine,
			{"event.unstretch", 1,
				"Removes all real-time stretching from the clips of audio events (Unstretch Audio, reference manual "
				"pp. 657-658): turns musical mode off and removes their free warp markers and their stretch, keeping "
				"their definitions. Every event of those clips plays its audio unstretched again. Emits clip.changed "
				"for "
				"each clip that changes. Returns the clips changed.",
				objectSchema({{"events", ids}}, {"events"}), objectSchema({{"clips", ids}}, {"clips"}), false},
			"Unstretch audio",
			[](Project& project, CommandContext& context)
			{
				Json clips = Json::array();
				for (const ObjectId id : eventList(project, context.parameters()))
				{
					Clip& clip = project.clips.at(project.audioEvents.at(id).clip);
					if (!warped(clip))
						continue;
					clip.warp.musical = false;
					clip.warp.markers.clear();
					clip.warp.created.clear();
					clip.warp.stretch = 1.0;
					context.emit("clip.changed", {{"clip", toJson(project, clip)}});
					clips.push_back(clip.id);
				}
				return Json{{"clips", std::move(clips)}};
			});

		addEdit(engine,
			{"event.flatten", 1,
				"Flattens the real-time processing of audio events (Flatten Real Time Processing, reference manual pp. "
				"657, 689): renders what each event of a warped clip, or one with pitch edits (clip.detectPitch), "
				"plays, as it plays it now, into a 32-bit float WAV file in the project's media folder (for a project "
				"without a file, the folder its recordings go to, "
				"and refused without that folder) "
				"with the algorithm preset (default the clip's; refused where its range is too narrow for the clip's "
				"warp), named after the clip with Flattened, and makes the "
				"event play a new clip of it from its start, with its volume curve and snap point where its audio "
				"is. It then no longer follows tempo changes, warp or pitch edits. Events without either stay; "
				"fails if none has one. Emits media.added, clip.added and audioEvent.changed. Returns the events "
				"flattened and their new media files and clips. Clears slice and quantize origins from the old clip. "
				"A failed outer transaction or late render-lock check also removes the rendered files.",
				objectSchema({{"events", ids}, {"preset", preset}}, {"events"}),
				objectSchema({{"events", ids}, {"media", ids}, {"clips", ids}}, {"events", "media", "clips"}), false},
			"Flatten real-time processing",
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				// The clip as the track's Single Voice follow plays the event (#184).
				const auto followedClip = [&project](const AudioEvent& event, const std::vector<dsp::WarpPoint>& map)
				{ return playedClip(project, event, ChordFollower(project, event.track), map); };
				std::vector<ObjectId> events;
				for (const ObjectId id : eventList(project, parameters))
				{
					const AudioEvent& event = project.audioEvents.at(id);
					const Clip& clip = project.clips.at(event.clip);
					bool pitched = playsPitchEdits(clip, event);
					if (!pitched && !clip.pitchSegments.empty())
						pitched = playsPitchEdits(followedClip(event, playedMap(project, event)), event);
					if (warped(clip) || pitched)
						events.push_back(id);
				}
				require(!events.empty(), "none of the events plays a warped clip or pitch edits");
				const fs::path folder = writeFolder();
				require(!folder.empty(), "there is no folder to flatten into: save the project first");
				Json flattened = Json::array();
				Json media = Json::array();
				Json clips = Json::array();
				for (const ObjectId id : events)
				{
					AudioEvent& event = project.audioEvents.at(id);
					const Clip& source = project.clips.at(event.clip);
					const std::vector<dsp::WarpPoint> map = playedMap(project, event);
					const Clip played = playedClip(project, event, ChordFollower(project, event.track), map);
					const dsp::StretchAlgorithm algorithm =
						playedAlgorithm(played, event, stretchAlgorithmFrom(parameters, stretchAlgorithm(source.warp)));
					ClipWarp warp = source.warp;
					warp.preset = dsp::toString(algorithm.preset);
					checkRatios(warp, mediaOf(project, source).length, realtimeLimits(source.warp));
					const fs::path path = newFile(folder, source.name + " Flattened");
					MediaFile file;
					context.onFailure(
						[path = path]
						{
							std::error_code ignored;
							fs::remove(path, ignored);
						});
					try
					{
						const MediaFile& sourceMedia = mediaOf(project, source);
						const AudioFileInfo info = renderWarped(sourceMedia, source, map, algorithm,
							withPitchEdits(played, map, {}), withFormantEdits(played, map),
							withGainEdits(played, map, sourceMedia.sampleRate), path);
						file = {project.newId(), path.u8string(), info.sampleRate, info.channels, info.frames,
							std::nullopt};
					}
					catch (const AudioFileError& error)
					{
						throw CommandError(error.what());
					}
					catch (const std::invalid_argument& error)
					{
						throw CommandError(error.what());
					}
					catch (const fs::filesystem_error& error)
					{
						throw CommandError(error.what());
					}
					project.media[file.id] = file;
					context.emit("media.added", {{"media", toJson(file)}});
					Clip clip;
					clip.id = project.newId();
					clip.name = source.name + " Flattened";
					clip.media = file.id;
					clip.folder = source.folder;
					const auto moved = [&map](time::Samples frame)
					{ return std::llround(dsp::warpTarget(map, static_cast<double>(frame))); };
					for (VolumePoint& point : event.volumeCurve)
						point.position = moved(point.position);
					if (event.snapPoint)
						event.snapPoint = moved(*event.snapPoint);
					// The event's fades play as long as they did, in frames of what it played (warpEvent); the clip's
					// are in the file.
					event.fadeIn.length = std::min(event.fadeIn.length, file.length);
					event.fadeOut.length = std::min(event.fadeOut.length, file.length - event.fadeIn.length);
					event.clip = clip.id;
					event.offset = 0;
					event.length = file.length;
					event.quantizeOrigin.reset();
					event.sliceOrigin.reset();
					event.slicedFrom = 0;
					project.clips[clip.id] = clip;
					context.emit("clip.added", {{"clip", toJson(project, clip)}});
					context.emit("audioEvent.changed", {{"event", toJson(event)}});
					flattened.push_back(id);
					media.push_back(file.id);
					clips.push_back(clip.id);
				}
				return Json{{"events", std::move(flattened)}, {"media", std::move(media)}, {"clips", std::move(clips)}};
			});
	}
}
