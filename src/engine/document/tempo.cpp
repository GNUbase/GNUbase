// SPDX-License-Identifier: GPL-3.0-or-later
// The tempo track (#155, reference manual pp. 162, 1446-1458): tempo.add, tempo.set and tempo.remove edit the tempo
// track's tempo events, in either tempo mode, and tempo.tap applies a tapped tempo. project.set switches between fixed
// tempo and tempo track mode (tempoTrackActive). Each command is one undo step and changes nothing if it fails
// (ProjectModel::add). tempo.export and tempo.import write and read the tempo track with the time signature events
// as a file of their own (#160, reference manual p. 1462). tempo.fromMidi and tempo.detect make the tempo track follow
// tapped MIDI notes or the beats of a recording (#158, reference manual pp. 1130, 1459-1461).
#include "engine/analysis/tempodetect.h"
#include "engine/audiofile/audiofile.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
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

		double checkedBpm(const Json& value)
		{
			const auto bpm = value.get<double>();
			require(bpm >= time::g_minBpm && bpm <= time::g_maxBpm, "tempo must be from 1 to 999 BPM");
			return bpm;
		}

		// A position parameter in ticks, or "cursor".
		time::Ticks ticksFrom(const Project& project, const Json& value, CommandContext& context)
		{
			if (value.is_string())
			{
				require(value.get<std::string>() == "cursor", "position must be ticks or \"cursor\"");
				const auto cursor = context.call("transport.get").at("position").get<time::Samples>();
				return project.tempo.toTicks(cursor, project.sampleRate);
			}
			const auto ticks = value.get<time::Ticks>();
			require(ticks >= 0, "position must not be negative");
			return ticks;
		}

		// The index of the tempo event at a position.
		std::ptrdiff_t indexAt(const std::vector<time::TempoPoint>& points, time::Ticks position)
		{
			const auto found = std::find_if(points.begin(), points.end(),
				[position](const time::TempoPoint& point) { return point.position == position; });
			require(found != points.end(), "no tempo event at " + std::to_string(position));
			return found - points.begin();
		}

		// The tempo track as the given points, which must make a tempo map.
		void setTempoTrack(Project& project, std::vector<time::TempoPoint> points, CommandContext& context)
		{
			std::sort(points.begin(), points.end(),
				[](const time::TempoPoint& a, const time::TempoPoint& b) { return a.position < b.position; });
			for (size_t i = 1; i < points.size(); ++i)
				require(points[i].position != points[i - 1].position,
					"two tempo events at " + std::to_string(points[i].position));
			points.front().ramp = false; // nothing to ramp from
			const time::TempoMap before = project.tempo;
			project.tempoTrack() = time::TempoMap(points);
			tempoChanged(project, before, context);
		}

		// Whether a new tempo event ramps: the user setting editing.tempoType, with auto the type of the event before
		// it.
		bool newRamp(const std::vector<time::TempoPoint>& points, time::Ticks position, CommandContext& context)
		{
			const std::string type =
				context.call("settings.get", {{"key", "editing.tempoType"}}).at("value").get<std::string>();
			if (type != "auto")
				return type == "ramp";
			const auto before = std::find_if(points.rbegin(), points.rend(),
				[position](const time::TempoPoint& point) { return point.position < position; });
			return before != points.rend() && before->ramp;
		}

		// Adds a tempo event, or changes the one at its position.
		void addPoint(
			Project& project, time::Ticks position, double bpm, std::optional<bool> ramp, CommandContext& context)
		{
			std::vector<time::TempoPoint> points = project.tempoTrack().points();
			const bool isRamp = ramp ? *ramp : newRamp(points, position, context);
			const auto found = std::find_if(points.begin(), points.end(),
				[position](const time::TempoPoint& point) { return point.position == position; });
			if (found != points.end())
				*found = {position, bpm, isRamp};
			else
				points.push_back({position, bpm, isRamp});
			setTempoTrack(project, std::move(points), context);
		}

		Json addTempo(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const time::Ticks position = ticksFrom(project, parameters.at("position"), context);
			const double bpm = checkedBpm(parameters.at("bpm"));
			const std::optional<bool> ramp =
				parameters.contains("ramp") ? std::optional<bool>(parameters.at("ramp").get<bool>()) : std::nullopt;
			addPoint(project, position, bpm, ramp, context);
			return {{"position", position}, {"tempo", tempoJson(project)}};
		}

		Json setTempo(Project& project, CommandContext& context)
		{
			std::vector<time::TempoPoint> points = project.tempoTrack().points();
			const std::vector<time::TempoPoint> before = points;
			std::vector<time::Ticks> changed;
			for (const Json& change : context.parameters().at("events"))
			{
				const auto position = change.at("position").get<time::Ticks>();
				require(std::find(changed.begin(), changed.end(), position) == changed.end(),
					"tempo event " + std::to_string(position) + " is changed twice");
				changed.push_back(position);
				// Positions name the events as they were; the moves all happen at once.
				time::TempoPoint& point = points.at(static_cast<size_t>(indexAt(before, position)));
				if (change.contains("to"))
				{
					const auto to = change.at("to").get<time::Ticks>();
					require(position != 0 || to == 0, "the first tempo event stays at the project start");
					require(to > 0 || position == 0, "only the first tempo event is at the project start");
					point.position = to;
				}
				if (change.contains("bpm"))
					point.bpm = checkedBpm(change.at("bpm"));
				if (change.contains("ramp"))
					point.ramp = change.at("ramp").get<bool>();
			}
			setTempoTrack(project, std::move(points), context);
			return {{"tempo", tempoJson(project)}};
		}

		Json removeTempo(Project& project, CommandContext& context)
		{
			std::vector<time::TempoPoint> points = project.tempoTrack().points();
			for (const Json& item : context.parameters().at("positions"))
			{
				const auto position = item.get<time::Ticks>();
				require(position != 0, "the first tempo event can't be removed");
				points.erase(points.begin() + indexAt(points, position));
			}
			setTempoTrack(project, std::move(points), context);
			return {{"tempo", tempoJson(project)}};
		}

		// Where a tapped tempo goes (reference manual p. 1458): a new tempo event at a position in ticks, the project
		// tempo (nullopt), or nowhere (display).
		struct TapTarget
		{
			bool apply = true;
			std::optional<time::Ticks> event;
		};

		TapTarget tapTarget(
			const Project& project, const std::string& mode, const Json& parameters, CommandContext& context)
		{
			if (mode == "display")
				return {false, std::nullopt};
			if (mode == "project" || (mode == "auto" && !project.tempoTrackActive))
				return {true, std::nullopt};
			const auto selection = parameters.find("selection");
			if (mode == "selection" || (mode == "auto" && selection != parameters.end()))
			{
				if (selection == parameters.end())
					return {false, std::nullopt}; // nothing selected
				return {true, ticksFrom(project, *selection, context)};
			}
			const Json transport = context.call("transport.get");
			const bool fromStart = mode == "playbackStart" || (mode == "auto" && transport.at("playing").get<bool>());
			const auto at = transport.at(fromStart ? "start" : "position").get<time::Samples>();
			return {true, project.tempo.toTicks(at, project.sampleRate)};
		}

		Json tapTempo(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const double bpm = std::round(checkedBpm(parameters.at("bpm")) * 1000.0) / 1000.0;
			const std::string mode = parameters.contains("mode")
				? parameters.at("mode").get<std::string>()
				: context.call("settings.get", {{"key", "transport.tapTempoMode"}}).at("value").get<std::string>();
			const TapTarget target = tapTarget(project, mode, parameters, context);
			Json result = {{"bpm", bpm}, {"applied", "none"}, {"position", nullptr}};
			if (!target.apply)
				return result;
			if (target.event)
			{
				addPoint(project, *target.event, bpm, std::nullopt, context);
				result["applied"] = "event";
				result["position"] = *target.event;
				return result;
			}
			// The project tempo: the first tempo event in tempo track mode, the fixed tempo otherwise.
			std::vector<time::TempoPoint> points = project.tempo.points();
			points.front().bpm = bpm;
			const time::TempoMap before = project.tempo;
			project.tempo = time::TempoMap(points);
			tempoChanged(project, before, context);
			result["applied"] = "project";
			return result;
		}

		constexpr double g_highestTempoLimit = 1000.0; // BPM, above the fastest tempo
		constexpr double g_secondsPerMinute = 60.0;
		constexpr double g_minDetectSeconds = 7.0; // reference manual p. 1460
		constexpr double g_chord = 0.03;           // seconds: notes that start this close together are one tap
		// Rounds a retimed position that lands on exactly half a tick up, whichever part it is in: far above the
		// conversions' floating point error, which grows with the tick count, and far below a tick, so shared copies at
		// the same tempo round their ties alike instead of a tick apart. No offset rules out a tie for every tempo
		// ratio, but this one, the golden ratio's fractional part over 1000, is one no simple ratio and no family of
		// tempos one would type produces, so only a ratio chosen to hit it could (#865).
		constexpr double g_retimeTieOffset = 0.000618033988749895;

		// The tempo track playing beats (seconds, in order) distance ticks apart: a step tempo event at each beat but
		// the last replaces the tempo events from the first beat to the last; beats before the project start don't
		// count. The first beat stays at its position;
		// with barStart it moves to the nearest bar start after the project start, which a tempo event at the bar
		// before puts at the beat's time. Activates the tempo track; its events come from the tempo playing.
		void followBeats(
			Project& project, std::vector<double> beats, time::Ticks distance, bool barStart, CommandContext& context)
		{
			beats.erase(beats.begin(), std::lower_bound(beats.begin(), beats.end(), 0.0)); // not before the start
			require(beats.size() >= 2, "a tempo needs two notes or beats at least");
			const time::TempoMap playing = project.tempo;
			time::Ticks start = playing.toTicks(beats.front());
			std::vector<time::TempoPoint> added;
			if (barStart)
			{
				const time::SignatureMap& bars = project.signatures;
				const int64_t bar = bars.toBarsBeats(start).bar;
				const time::Ticks next = bars.barStart(bar + 1);
				time::Ticks grid = start - bars.barStart(bar) <= next - start ? bars.barStart(bar) : next;
				if (grid == 0 && start > 0)
					grid = next;
				if (grid != start)
				{
					const time::Ticks before = bars.barStart(bars.toBarsBeats(grid).bar - 1);
					const double bpm = g_secondsPerMinute * static_cast<double>(grid - before) /
						static_cast<double>(time::g_ticksPerQuarter) / (beats.front() - playing.toSeconds(before));
					require(bpm >= time::g_minBpm && bpm <= time::g_maxBpm,
						"the first note is too far from a bar start to begin there");
					added.push_back({before, bpm, false});
					start = grid;
				}
			}
			const double quarters = static_cast<double>(distance) / static_cast<double>(time::g_ticksPerQuarter);
			for (size_t i = 0; i + 1 < beats.size(); ++i)
				added.push_back({start + (static_cast<time::Ticks>(i) * distance),
					std::clamp(
						g_secondsPerMinute * quarters / (beats[i + 1] - beats[i]), time::g_minBpm, time::g_maxBpm),
					false});
			const time::Ticks from = added.front().position;
			const time::Ticks to = start + (static_cast<time::Ticks>(beats.size() - 1) * distance);
			std::vector<time::TempoPoint> points;
			for (const time::TempoPoint& point : playing.points())
				if (point.position < from || point.position > to)
					points.push_back(point);
			// A ramp after the last beat starts there, at the last beat's tempo, so that beat keeps its time (#812).
			const auto after = std::find_if(
				points.begin(), points.end(), [to](const time::TempoPoint& point) { return point.position > to; });
			if (after != points.end() && after->ramp)
				added.push_back({to, added.back().bpm, false});
			points.insert(points.end(), added.begin(), added.end());
			if (!project.tempoTrackActive)
			{
				project.otherTempo = project.tempo;
				project.tempoTrackActive = true;
			}
			setTempoTrack(project, std::move(points), context);
		}

		// The start times, in seconds, of the notes of MIDI parts, or of the selected ones (notes), in order.
		std::vector<double> noteStarts(const Project& project, const std::vector<const MidiPart*>& parts,
			const std::optional<std::set<ObjectId>>& notes)
		{
			std::vector<double> starts;
			for (const MidiPart* part : parts)
			{
				const time::Ticks at = time::toTicks(part->position, project.tempo, project.sampleRate);
				for (const auto& [id, note] : part->notes)
					if (!notes || notes->count(id) != 0)
						starts.push_back(project.tempo.toSeconds(at + note.position));
			}
			std::sort(starts.begin(), starts.end());
			return starts;
		}

		std::vector<const MidiPart*> midiPartsOf(const Project& project, const Json& ids)
		{
			std::vector<const MidiPart*> parts;
			for (const Json& id : ids)
			{
				const auto found = project.midiParts.find(id.get<ObjectId>());
				require(found != project.midiParts.end(), "no MIDI part " + id.dump());
				parts.push_back(&found->second);
			}
			require(!parts.empty(), "parts must name at least one MIDI part");
			return parts;
		}

		// Calculate Tempo from MIDI Events (reference manual pp. 1130, 1459-1460).
		Json tempoFromMidi(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<const MidiPart*> parts = midiPartsOf(project, parameters.at("parts"));
			std::optional<std::set<ObjectId>> notes;
			if (parameters.contains("notes"))
				notes = parameters.at("notes").get<std::set<ObjectId>>();
			const time::Ticks distance = parameters.value("distance", time::g_ticksPerQuarter);
			require(distance > 0, "distance must be positive");
			// Notes struck together, such as a chord, are one tap.
			std::vector<double> taps;
			for (const double start : noteStarts(project, parts, notes))
				if (taps.empty() || start - taps.back() > g_chord)
					taps.push_back(start);
			followBeats(project, taps, distance, parameters.value("beginAtBarStart", false), context);
			return {{"tempo", tempoJson(project)}};
		}

		// The material of an audio event or a MIDI part: where it is, in project seconds, and its pulses, from where
		// its sounds start or its notes' velocities.
		struct Material
		{
			double start = 0.0;
			double end = 0.0;
			std::vector<analysis::Pulse> pulses;
		};

		// Where sounds start in a file from frame start to end, in seconds from start at rate frames per second.
		std::vector<analysis::Pulse> pulsesOf(
			const MediaFile& media, time::Samples start, time::Samples end, double rate)
		{
			try
			{
				const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(media.path);
				const int channels = std::max(reader->info().channels, 1);
				// What sounds already at the start doesn't start there.
				const time::Samples from =
					std::max<time::Samples>(0, start - analysis::OnsetDetector::lead(media.sampleRate));
				reader->seek(from);
				analysis::PulseDetector detector(media.sampleRate, channels);
				constexpr size_t block = 65536;
				std::vector<float> buffer(block * static_cast<size_t>(channels));
				for (time::Samples at = from; at < end;)
				{
					const size_t read =
						reader->read(buffer.data(), static_cast<size_t>(std::min<time::Samples>(block, end - at)));
					if (read == 0)
						break;
					detector.feed(buffer.data(), read);
					at += static_cast<time::Samples>(read);
				}
				std::vector<analysis::Pulse> pulses;
				for (const analysis::Pulse& pulse : detector.finish())
				{
					const double frame = (pulse.time * media.sampleRate) - static_cast<double>(start - from);
					if (frame >= -0.5 && frame < static_cast<double>(end - start))
						pulses.push_back({std::max(frame, 0.0) / rate, pulse.weight});
				}
				return pulses;
			}
			catch (const AudioFileError& error)
			{
				throw CommandError("can't read " + media.path + ": " + error.what());
			}
		}

		Material materialOf(const Project& project, ObjectId id)
		{
			Material material;
			if (const auto event = project.audioEvents.find(id); event != project.audioEvents.end())
			{
				const AudioEvent& audio = event->second;
				const Clip& clip = project.clips.at(audio.clip);
				// Its beats follow the tempo there (reference manual pp. 1460-1461).
				require(!clip.warp.musical, "tempo detection needs audio that isn't in musical mode");
				const MediaFile& media = project.media.at(clip.media);
				material.start =
					static_cast<double>(time::toSamples(audio.position, project.tempo, project.sampleRate)) /
					project.sampleRate;
				const double rate = media.sampleRate / clip.warp.stretch; // the clip frames played in a second
				material.end = material.start + (static_cast<double>(audio.length) / rate);
				material.pulses = pulsesOf(media, audio.offset, audio.offset + audio.length, rate);
				return material;
			}
			const auto part = project.midiParts.find(id);
			require(part != project.midiParts.end(), "no audio event or MIDI part " + std::to_string(id));
			const MidiPart& midi = part->second;
			const time::Ticks at = time::toTicks(midi.position, project.tempo, project.sampleRate);
			const time::Position end{midi.position.base, midi.position.value + midi.length};
			material.start = project.tempo.toSeconds(at);
			material.end = project.tempo.toSeconds(time::toTicks(end, project.tempo, project.sampleRate));
			for (const auto& [noteId, note] : midi.notes)
				material.pulses.push_back(
					{project.tempo.toSeconds(at + note.position) - material.start, static_cast<double>(note.velocity)});
			return material;
		}

		// The beats of the material of event, in project seconds, as the parameters of tempo.detect and
		// tempo.detectBeats ask for them.
		std::vector<double> beatsOf(const Project& project, const Material& material, const Json& parameters)
		{
			require(material.end - material.start >= g_minDetectSeconds - 1e-9,
				"tempo detection needs 7 seconds of material at least");
			const double factor = parameters.value("factor", 1.0);
			require(factor > 0.0, "factor must be positive");
			std::vector<double> kept;
			for (const Json& position : parameters.value("keep", Json::array()))
			{
				const double at = (position.get<double>() / project.sampleRate) - material.start;
				require(at >= -0.5 / project.sampleRate && at < material.end - material.start,
					"keep must name positions within the event");
				require(kept.empty() || at > kept.back(), "keep must be in order");
				kept.push_back(std::max(at, 0.0));
			}
			std::vector<double> beats =
				analysis::rescaleBeats(analysis::detectBeats(material.pulses, material.end - material.start, kept),
					factor, parameters.value("offbeat", false));
			if (parameters.value("smooth", false))
				beats = analysis::smoothBeats(beats);
			require(beats.size() >= 2, "no beats found in " + parameters.at("event").dump());
			for (double& beat : beats)
				beat += material.start;
			return beats;
		}

		Json positionsJson(const Project& project, const std::vector<double>& beats)
		{
			Json positions = Json::array();
			for (const double beat : beats)
				positions.push_back(std::llround(beat * project.sampleRate));
			return positions;
		}

		Json detectBeats(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const Material material = materialOf(project, parameters.at("event").get<ObjectId>());
			Json sounds = Json::array();
			for (const analysis::Pulse& pulse : material.pulses)
				sounds.push_back({{"position", std::llround((material.start + pulse.time) * project.sampleRate)},
					{"weight", pulse.weight}});
			return {{"start", std::llround(material.start * project.sampleRate)},
				{"end", std::llround(material.end * project.sampleRate)},
				{"positions", positionsJson(project, beatsOf(project, material, parameters))},
				{"sounds", std::move(sounds)}};
		}

		Json exportTempo(Project& project, CommandContext& context)
		{
			const TempoTrackFile file{project.tempoTrack(), project.signatures};
			try
			{
				saveTempoTrack(file, context.parameters().at("path").get<std::string>());
			}
			catch (const DawProjectError& error)
			{
				throw CommandError(error.what());
			}
			return {{"tempoEvents", file.tempo.points().size()}, {"signatureEvents", file.signatures.changes().size()}};
		}

		Json importTempo(Project& project, CommandContext& context)
		{
			TempoTrackFile file;
			try
			{
				file = loadTempoTrack(context.parameters().at("path").get<std::string>());
			}
			catch (const DawProjectError& error)
			{
				throw CommandError(error.what());
			}
			require(!trackLocked(project, TrackType::Signature) || file.signatures == project.signatures,
				"the signature track is locked");
			// The file's tempo changes play: the tempo track becomes active, as for a MIDI file's (midiFile.import).
			const time::TempoMap before = project.tempo;
			if (file.tempo.points().size() > 1 && !project.tempoTrackActive)
			{
				project.otherTempo = project.tempo;
				project.tempoTrackActive = true;
			}
			project.tempoTrack() = std::move(file.tempo);
			project.signatures = std::move(file.signatures);
			context.emit("signature.changed", {{"signatures", signaturesJson(project)}});
			tempoChanged(project, before, context);
			return {{"tempo", tempoJson(project)}, {"signatures", signaturesJson(project)}};
		}
	}

	Json tempoJson(const Project& project)
	{
		return {{"tempo", toJson(project.tempo)}, {"tempoTrackActive", project.tempoTrackActive},
			{"tempoTrack", toJson(project.tempoTrack())}, {"fixedTempo", project.fixedTempo()}};
	}

	Json tempoLimitsJson(const Project& project)
	{
		const auto json = [](const std::optional<double>& limit) { return limit ? Json(*limit) : Json(); };
		return {{"lower", json(project.tempoLowerLimit)}, {"upper", json(project.tempoUpperLimit)}};
	}

	void setTempoLimits(Project& project, const Json& limits)
	{
		const auto limit = [&limits](const char* key, const std::optional<double>& now) -> std::optional<double>
		{
			const auto given = limits.find(key);
			if (given == limits.end())
				return now;
			if (given->is_null())
				return std::nullopt;
			const auto bpm = given->get<double>();
			if (bpm < 0.0 || bpm > g_highestTempoLimit)
				throw std::invalid_argument("a visible tempo limit must be from 0 to 1000 BPM");
			return bpm;
		};
		const std::optional<double> lower = limit("lower", project.tempoLowerLimit);
		const std::optional<double> upper = limit("upper", project.tempoUpperLimit);
		if (upper && *upper - lower.value_or(0.0) < 1.0)
			throw std::invalid_argument("the upper visible tempo limit must be at least 1 BPM above the lower one");
		project.tempoLowerLimit = lower;
		project.tempoUpperLimit = upper;
	}

	void tempoChanged(Project& project, const time::TempoMap& before, CommandContext& context)
	{
		// A linear part stays where it is in samples, and its notes and controllers, in ticks from its start, stay at
		// their time with it (reference manual p. 1446). Parts whose notes or controllers move are reported, and below
		// the copies a split changes.
		const auto retimePart = [&project, &before](MidiPart& part)
		{
			// Retime through the part start's exact time and round the relative position once, so that shared copies
			// at the same tempo round to the same ticks instead of a tick apart from each of their own starts; the
			// tie offset rounds a position on exactly half a tick the same way whatever the start (#865).
			const double startSeconds = static_cast<double>(part.position.value) / project.sampleRate;
			const double startBefore = before.toTicksExact(startSeconds);
			const double start = project.tempo.toTicksExact(startSeconds);
			const auto retime = [&](time::Ticks position) -> time::Ticks
			{
				const double exact =
					project.tempo.toTicksExact(before.toSecondsExact(startBefore + static_cast<double>(position))) -
					start;
				return static_cast<time::Ticks>(std::floor(exact + 0.5 + g_retimeTieOffset));
			};
			bool moved = false;
			const auto update = [&moved](time::Ticks& value, time::Ticks to)
			{
				moved = moved || value != to;
				value = to;
			};
			const auto retimeNote = [&retime, &update](time::Ticks& position, time::Ticks& length)
			{
				const time::Ticks end = retime(position + length);
				update(position, retime(position));
				update(length, std::max<time::Ticks>(length > 0 ? 1 : 0, end - position));
			};
			for (auto* notes : {&part.notes, &part.hiddenNotes})
				for (auto& [noteId, note] : *notes)
				{
					retimeNote(note.position, note.length);
					if (note.origin)
					{
						retimeNote(note.origin->original.position, note.origin->original.length);
						retimeNote(note.origin->quantized.position, note.origin->quantized.length);
					}
				}
			for (auto* controllers : {&part.controllers, &part.hiddenControllers})
				for (auto& [controllerId, controller] : *controllers)
				{
					update(controller.position, retime(controller.position));
					if (controller.quantizeOrigin)
					{
						update(controller.quantizeOrigin->position, retime(controller.quantizeOrigin->position));
						update(controller.quantizeOrigin->movedTo, retime(controller.quantizeOrigin->movedTo));
					}
				}
			return moved;
		};
		std::set<ObjectId> changed;
		if (project.tempo != before)
		{
			// The linear parts of inactive track versions too, which aren't there to see and so aren't reported.
			forEveryEventAndPart(
				project, [](const AudioEvent&, bool) {}, [](const AudioPart&, bool) {},
				[&](MidiPart& part, bool plays)
				{
					if (part.position.base != time::TimeBase::Linear || !retimePart(part))
						return;
					if (plays)
						changed.insert(part.id);
				});
		}
		// Shared copies that now hold different notes, such as copies before and after a tempo event, or a linear and
		// a musical copy, can't share them all. Copies that still hold the same notes as each other stay shared: the
		// largest set of matching copies (the first of equal ones) keeps the group and its note and controller ids,
		// every other set gets a group of its own with new ids, and a copy that matches no other becomes a real copy,
		// as event.toRealCopy makes it. The same goes for the shared copies an inactive version holds, a group of their
		// own (track-versions.md), which aren't reported.
		std::map<ObjectId, std::vector<std::vector<MidiPart*>>> groups; // the sets of matching copies
		std::set<const MidiPart*> playing;
		forEveryEventAndPart(
			project, [](const AudioEvent&, bool) {}, [](const AudioPart&, bool) {},
			[&groups, &playing](MidiPart& part, bool plays)
			{
				if (part.shared == 0)
					return;
				if (plays)
					playing.insert(&part);
				std::vector<std::vector<MidiPart*>>& sets = groups[part.shared];
				const auto matching = std::find_if(sets.begin(), sets.end(),
					[&part](const std::vector<MidiPart*>& set) { return sameContents(*set.front(), part); });
				if (matching != sets.end())
					matching->push_back(&part);
				else
					sets.push_back({&part});
			});
		const auto report = [&changed, &playing](const MidiPart& part)
		{
			if (playing.count(&part) != 0)
				changed.insert(part.id);
		};
		for (auto& entry : groups)
		{
			const std::vector<std::vector<MidiPart*>>& sets = entry.second;
			if (sets.size() < 2)
				continue;
			const auto keeps = std::max_element(sets.begin(), sets.end(),
				[](const std::vector<MidiPart*>& a, const std::vector<MidiPart*>& b) { return a.size() < b.size(); });
			for (auto set = sets.begin(); set != sets.end(); ++set)
			{
				MidiPart& source = *set->front();
				if (set == keeps)
				{
					if (set->size() < 2)
					{
						source.shared = 0; // the last of its copies is a part like any other
						report(source);
					}
					continue;
				}
				renumber(project, source);
				source.shared = set->size() < 2 ? 0 : project.newId();
				report(source);
				for (auto other = std::next(set->begin()); other != set->end(); ++other)
				{
					(*other)->shared = source.shared;
					copyContents(source, **other);
					report(**other);
				}
			}
		}
		for (const ObjectId id : changed)
			context.emit("midiPart.changed", {{"part", toJson(project.midiParts.at(id))}});
		// A cycle marker in ticks can get shorter than a sample at a faster tempo.
		for (auto& [id, marker] : project.markers)
			if (keepMinimumLength(project, marker))
				context.emit("marker.changed", {{"marker", toJson(marker)}});
		for (auto& [id, event] : project.videoEvents)
			if (keepMinimumLength(project, event))
				context.emit("videoEvent.changed", {{"event", toJson(event)}});
		context.emit("tempo.changed", tempoJson(project));
	}

	Json ProjectModel::detectTempo(Project& project, CommandContext& context)
	{
		const Json& parameters = context.parameters();
		const Material material = materialOf(project, parameters.at("event").get<ObjectId>());
		const bool reset = parameters.value("reset", false);
		require(material.end - material.start >= g_minDetectSeconds - 1e-9,
			"tempo detection needs 7 seconds of material at least");
		const std::vector<double> beats = reset ? std::vector<double>() : beatsOf(project, material, parameters);
		// Nothing moves in time while the tempo changes (reference manual p. 1461): the musical tracks become linear
		// before the old tempo events go.
		if (!reset)
		{
			std::vector<ObjectId> musical;
			for (const auto& [id, track] : project.trackById)
				if (track.timeBase == time::TimeBase::Musical && track.type != TrackType::Folder &&
					track.type != TrackType::Ruler && track.type != TrackType::Tempo &&
					track.type != TrackType::Signature)
					musical.push_back(id);
			for (const ObjectId id : musical)
				runEdit("track.set", project, {{"track", id}, {"timeBase", "linear"}}, context);
		}
		// What an analysis of the event made before goes: the tempo events inside it, but the first. Their ticks
		// follow the tempo track's own tempo, also while it is inactive (#812).
		const time::Ticks from = project.tempoTrack().toTicks(material.start);
		const time::Ticks to = project.tempoTrack().toTicks(material.end);
		std::vector<time::TempoPoint> points = project.tempoTrack().points();
		points.erase(std::remove_if(points.begin() + 1, points.end(), [from, to](const time::TempoPoint& point)
						 { return point.position >= from && point.position < to; }),
			points.end());
		if (points.size() != project.tempoTrack().points().size())
			setTempoTrack(project, std::move(points), context);
		if (reset)
			return {{"tempo", tempoJson(project)}, {"beats", 0}, {"positions", Json::array()}};
		followBeats(project, beats, time::g_ticksPerQuarter, false, context);
		return {{"tempo", tempoJson(project)}, {"beats", beats.size()}, {"positions", positionsJson(project, beats)}};
	}

	void ProjectModel::registerTempoCommands(Engine& engine)
	{
		const Json positionSchema = {{"type", {"integer", "string"}}};
		const Json ticksSchema = {{"type", "integer"}};
		const Json bpmSchema = {{"type", "number"}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json tempoResult = {{"type", "object"},
			{"properties", {{"tempo", {{"type", "object"}}}, {"position", ticksSchema}}}, {"required", {"tempo"}}};

		add(engine,
			{"tempo.add", 1,
				"Adds a tempo event to the tempo track at position, in ticks or \"cursor\", with a tempo in BPM (1 to "
				"999), or changes the one there. ramp true changes the tempo gradually from the event before it, "
				"false jumps there; without it the user setting editing.tempoType decides (ramp, step, or auto: the "
				"type of the event before it). The tempo track keeps its events in fixed tempo mode too, and plays "
				"them in tempo track mode (project.set tempoTrackActive). Returns the position in ticks and the "
				"tempo as tempo.changed reports it. Like every command that would change the tempo track's events, "
				"refused while the tempo track is locked (track.set lock).",
				objectSchema(
					{{"position", positionSchema}, {"bpm", bpmSchema}, {"ramp", booleanSchema}}, {"position", "bpm"}),
				tempoResult, false},
			addTempo);
		add(engine,
			{"tempo.set", 1,
				"Changes tempo events of the tempo track, each named by its position in ticks: to moves it (the "
				"first event stays at the project start, and no two events share a position), bpm sets its tempo "
				"and ramp its type. All changes happen at once. Refused while the tempo track is locked.",
				objectSchema({{"events",
								 {{"type", "array"},
									 {"items",
										 objectSchema({{"position", ticksSchema}, {"to", ticksSchema},
														  {"bpm", bpmSchema}, {"ramp", booleanSchema}},
											 {"position"})}}}},
					{"events"}),
				tempoResult, false},
			setTempo);
		add(engine,
			{"tempo.remove", 1,
				"Removes tempo events from the tempo track, by their positions in ticks. The first one stays. Refused "
				"while the tempo track is locked.",
				objectSchema({{"positions", {{"type", "array"}, {"items", ticksSchema}}}}, {"positions"}), tempoResult,
				false},
			removeTempo);
		const Json limitSchema = {{"type", {"number", "null"}}, {"minimum", 0.0}, {"maximum", g_highestTempoLimit}};
		addEdit(engine,
			{"tempo.setLimits", 1,
				"Visible Tempo Lower and Upper Limit: the tempos in BPM (0 to 1000, at least 1 apart) that the tempo "
				"curve shows on the tempo track and in the tempo track editor. null, a new project's, follows the "
				"tempo events; one that isn't given stays. It changes how the curve looks, not the tempo, so it is "
				"no undo step; it is saved with the project (project.get tempoLimits). Emits tempo.limitsChanged. "
				"Limits the project has already change nothing.",
				objectSchema({{"lower", limitSchema}, {"upper", limitSchema}}),
				objectSchema({{"lower", limitSchema}, {"upper", limitSchema}}, {"lower", "upper"}), false},
			"Change visible tempo limits",
			[](Project& project, CommandContext& context) -> Json
			{
				const Json before = tempoLimitsJson(project);
				try
				{
					setTempoLimits(project, context.parameters());
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(error.what());
				}
				Json limits = tempoLimitsJson(project);
				if (limits == before)
					context.markUnchanged();
				else
					context.emit("tempo.limitsChanged", limits);
				return limits;
			});
		addEdit(engine,
			{"tempo.follow", 1,
				"The project plays at a fixed tempo in BPM (fixed tempo mode), the one of an Ableton Link session "
				"(link.set). The engine runs it on its own while Link is on; it is no undo step, and the tempo track "
				"keeps "
				"its events.",
				objectSchema({{"bpm", bpmSchema}}, {"bpm"}), tempoResult, false},
			"Follow tempo",
			[](Project& project, CommandContext& context) -> Json
			{
				require(context.internal(), "only the engine runs tempo.follow; use project.set tempo or link.set");
				context.markUnrecorded();
				const time::TempoMap tempo(checkedBpm(context.parameters().at("bpm")));
				if (!project.tempoTrackActive && project.tempo == tempo)
				{
					context.markUnchanged();
					return {{"tempo", tempoJson(project)}};
				}
				const time::TempoMap before = project.tempo;
				if (project.tempoTrackActive)
				{
					project.otherTempo = project.tempo;
					project.tempoTrackActive = false;
				}
				project.tempo = tempo;
				tempoChanged(project, before, context);
				return {{"tempo", tempoJson(project)}};
			});
		add(engine,
			{"tempo.tap", 1,
				"Applies a tempo found by tapping (Tap Tempo), rounded to 0.001 BPM, as mode says (default: the user "
				"setting transport.tapTempoMode): selection adds a tempo event at selection (ticks, the start of the "
				"selected events or range), playbackStart at the last playback start position, cursor at the "
				"project cursor; project sets the project tempo (the first tempo event in tempo track mode, the "
				"fixed tempo otherwise); display changes nothing. auto sets the project tempo in fixed tempo mode, "
				"else adds an event at selection if given, at the playback start while playing, or at the cursor. "
				"New events' type follows editing.tempoType, as in tempo.add. Returns the tempo, what it did "
				"(applied: event, project or none) and an event's position.",
				objectSchema(
					{{"bpm", bpmSchema},
						{"mode",
							{{"type", "string"},
								{"enum", {"auto", "selection", "playbackStart", "cursor", "project", "display"}}}},
						{"selection", positionSchema}},
					{"bpm"}),
				{{"type", "object"},
					{"properties",
						{{"bpm", bpmSchema}, {"applied", {{"type", "string"}, {"enum", {"event", "project", "none"}}}},
							{"position", {{"type", {"integer", "null"}}}}}},
					{"required", {"bpm", "applied", "position"}}},
				false},
			tapTempo);
		add(engine,
			{"tempo.fromMidi", 1,
				"Calculates the tempo from MIDI notes tapped to freely played material (Calculate Tempo from MIDI "
				"Events): the notes of parts (MIDI part ids), or the selected ones among them (notes), are distance "
				"ticks apart (Distance of Notes, default a quarter). Notes that start within 30 ms of each other are "
				"one. A step tempo event at each note but the last replaces the tempo events from the first note to "
				"the last, so that each note is distance after the one before and keeps its time; the first one keeps "
				"its position, or with beginAtBarStart moves to the nearest bar start after the project start, where "
				"a tempo event at the bar before puts it. Notes on linear tracks stay at their time, those on musical "
				"ones follow the tempo. Makes the tempo track active; its events come from the tempo the project "
				"played. Returns the tempo as tempo.changed reports it.",
				objectSchema({{"parts", {{"type", "array"}, {"items", ticksSchema}}},
								 {"notes", {{"type", "array"}, {"items", ticksSchema}}}, {"distance", ticksSchema},
								 {"beginAtBarStart", booleanSchema}},
					{"parts"}),
				tempoResult, false},
			tempoFromMidi);
		const Json positionsSchema = {{"type", "array"}, {"items", ticksSchema}};
		const std::string keepText =
			"keep are beats that stay where they are, positions in project samples in order, such as those an earlier "
			"call returned up to one corrected by hand: the detection goes on after the last one, at the tempo of the "
			"last few. factor, offbeat and smooth change those too. ";
		add(engine,
			{"tempo.detectBeats", 1,
				"Finds the beats that tempo.detect with the same parameters puts on the tempo track, and changes "
				"nothing: to show and correct them first. " +
					keepText +
					"Returns where the event starts and ends, the beats' positions, and the sounds they were found "
					"from, the position of each and how much it weighs. Positions are in project samples.",
				objectSchema({{"event", ticksSchema}, {"factor", bpmSchema}, {"offbeat", booleanSchema},
								 {"smooth", booleanSchema}, {"keep", positionsSchema}},
					{"event"}),
				objectSchema({{"start", ticksSchema}, {"end", ticksSchema}, {"positions", positionsSchema},
								 {"sounds",
									 {{"type", "array"},
										 {"items",
											 objectSchema({{"position", ticksSchema}, {"weight", bpmSchema}},
												 {"position", "weight"})}}}},
					{"start", "end", "positions", "sounds"}),
				true},
			detectBeats);
		add(engine,
			{"tempo.detect", 1,
				"Detects the tempo of an audio event or a MIDI part (event, its id) of at least 7 seconds with "
				"discernible beats (Tempo Detection), audio not in musical mode, and makes the tempo track follow it: "
				"where its sounds start (as hitpoint detection hears them, and changes of the spectrum such as legato "
				"notes; or the notes) give the beats, whose tempo may change. The tempo "
				"events inside the event but the first go, which an earlier detection made, and a step tempo event "
				"at each beat but the last, a quarter apart, replaces those from the first beat, which keeps its "
				"position, to the last. factor (default 1) makes the beats that many times as fast: 2 (Multiply by "
				"2), 0.5 (Divide by 2), 4/3 or 3/4. offbeat moves them by half a beat (Offbeat Correction), smooth "
				"puts them on one steady tempo (Smooth Tempo). " +
					keepText +
					"Every musical track that holds events, parts, markers "
					"or automation becomes linear first, so nothing moves in time. reset only removes the tempo events "
					"inside the event (Reset the analysis result). Makes the tempo track active. One undo step. "
					"Returns "
					"the tempo as tempo.changed reports it, the number of beats and their positions in project "
					"samples.",
				objectSchema({{"event", ticksSchema}, {"factor", bpmSchema}, {"offbeat", booleanSchema},
								 {"smooth", booleanSchema}, {"keep", positionsSchema}, {"reset", booleanSchema}},
					{"event"}),
				objectSchema({{"tempo", {{"type", "object"}}}, {"beats", ticksSchema}, {"positions", positionsSchema}},
					{"tempo", "beats", "positions"}),
				false},
			[this](Project& project, CommandContext& context) { return detectTempo(project, context); });
		const Json pathSchema = objectSchema({{"path", {{"type", "string"}}}}, {"path"});
		add(engine,
			{"tempo.export", 1,
				"Exports the tempo track's events, which fixed tempo mode keeps too, and the time signature events "
				"into an XML file at path (File > Export > Tempo Track), which tempo.import reads. Returns the number "
				"of tempo and time signature events.",
				pathSchema,
				{{"type", "object"}, {"properties", {{"tempoEvents", ticksSchema}, {"signatureEvents", ticksSchema}}},
					{"required", {"tempoEvents", "signatureEvents"}}},
				true, false, true},
			exportTempo);
		add(engine,
			{"tempo.import", 1,
				"Imports a file that tempo.export wrote (File > Import > Tempo Track): its tempo events replace the "
				"tempo track's and its time signature events the project's. A file with tempo changes makes the "
				"tempo track active; the fixed tempo stays. Refused while the signature track is locked (track.set "
				"lock), unless the file's time signature events are the project's, and while the tempo track is "
				"locked, unless the file's tempo events are the project's. One undo step. Returns the tempo as "
				"tempo.changed reports it and the time signature events as signature.changed does.",
				pathSchema,
				{{"type", "object"},
					{"properties", {{"tempo", {{"type", "object"}}}, {"signatures", {{"type", "array"}}}}},
					{"required", {"tempo", "signatures"}}},
				false},
			importTempo);
	}
}
