// SPDX-License-Identifier: GPL-3.0-or-later
// Harmony voices from monophonic audio (#184, reference manual pp. 690-691). A job finds the notes of an audio event,
// gives each voice a copy of its clip with the notes as pitch segments at the voice's pitches, and
// event.applyHarmonyVoices puts them on new tracks, as one undo step. docs/features/harmony-voices.md describes it.
#include "engine/document/harmonyvoices.h"

#include "engine/analysis/pitch.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/chordtrack.h"
#include "engine/document/document.h"
#include "engine/document/pitchsegments.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/warp.h"
#include "engine/dsp/timestretch.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr size_t g_block = 65536;
		constexpr int g_mostVoices = 4;
		constexpr double g_curveSeconds = 0.01; // between two values of a segment's curve
		// Semitones from its middle that a note's pitch can be: a slide from another note is cut in its middle, and
		// what is further off is a harmonic that the detection took for the pitch.
		constexpr double g_mostDeviation = 7.0;

		struct Voice
		{
			const char* name;
			double semitones; // from the original without a chord track (p. 691)
		};
		constexpr std::array<Voice, g_mostVoices> g_voices{
			{{"Soprano", 3.0}, {"Alto", -3.0}, {"Tenor", -6.0}, {"Bass", -9.0}}};

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// What the job works on, taken from the project when it starts.
		struct Task
		{
			ObjectId event = 0;
			MediaFile media;
			time::Samples start = 0; // the clip frames the event plays
			time::Samples end = 0;
			int voices = 1;
			double reduceVibrato = 0.0;                           // 0 to 1
			std::vector<std::pair<double, midi::Harmony>> chords; // the clip frame each plays from, in order
			Json revision;
		};

		// The chord track's chords by the clip frame they play from under an event; none while it is muted.
		std::vector<std::pair<double, midi::Harmony>> chordsUnder(const Project& project, const AudioEvent& event)
		{
			std::vector<std::pair<double, midi::Harmony>> chords;
			if (project.chords.mute)
				return chords;
			const auto start = static_cast<double>(eventSpan(project, event).start);
			for (auto& [position, harmony] : chordProgression(project))
			{
				const auto at = static_cast<double>(
					project.tempo.toSamples(position + project.chords.shiftChords, project.sampleRate));
				chords.emplace_back(
					static_cast<double>(event.offset) + eventFrames(project, event, at - start), std::move(harmony));
			}
			return chords;
		}

		// How far a voice moves a note: to its pitch in the voicing of the chord playing there, by whole semitones, so
		// that the singer's intonation stays; without a chord there by the voice's own interval.
		double shiftOf(const Task& task, int voice, const analysis::PitchSegment& note)
		{
			// A singer may start a note a little before the chord it belongs to, and slide to it even earlier.
			const double at = static_cast<double>(task.start) + static_cast<double>(note.steadyStart) +
				std::min(task.media.sampleRate * 0.05, static_cast<double>(note.steadyEnd - note.steadyStart) / 2.0);
			const midi::Harmony* harmony = nullptr;
			for (const auto& [from, chord] : task.chords)
				if (from <= at)
					harmony = &chord;
			if (harmony == nullptr || harmony->chord.root < 0 || harmony->voicing.empty())
				return g_voices.at(static_cast<size_t>(voice)).semitones;
			const int pitch = static_cast<int>(std::lround(note.pitch));
			return midi::followPitch(pitch, "singleVoice", *harmony, *harmony, voice) - pitch;
		}

		// The event's section of the audio, its channels mixed.
		std::vector<float> readMono(const Task& task, JobContext& job)
		{
			const auto reader = AudioFileReader::open(task.media.path);
			reader->seek(task.start);
			const auto channels = static_cast<size_t>(task.media.channels);
			const auto frames = static_cast<size_t>(task.end - task.start);
			std::vector<float> mono(frames);
			std::vector<float> buffer(g_block * channels);
			for (size_t at = 0; at < frames;)
			{
				job.checkCancelled();
				const size_t count = reader->read(buffer.data(), std::min(g_block, frames - at));
				require(count != 0, "the audio file ends before the event does");
				for (size_t i = 0; i < count; ++i)
				{
					float sum = 0.0F;
					for (size_t c = 0; c < channels; ++c)
						sum += buffer[(i * channels) + c];
					mono[at + i] = sum;
				}
				at += count;
			}
			return mono;
		}

		// The values of a note's pitch curve, in cents from its pitch, evenly spaced from its start to its end.
		std::vector<int> noteCurve(const analysis::PitchCurve& pitch, const analysis::PitchSegment& note, double rate)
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

		Json generate(const Task& task, JobContext& job)
		{
			const auto checkCancelled = [&job] { job.checkCancelled(); };
			job.progress(0.0, task.media.path);
			const std::vector<float> mono = readMono(task, job);
			const analysis::PitchCurve curve = analysis::pitchCurve(mono, task.media.sampleRate, checkCancelled,
				[&job, &task](double part) { job.progress(part, task.media.path); });
			const std::vector<analysis::PitchSegment> notes = analysis::pitchSegments(curve, task.end - task.start);
			require(!notes.empty(), "no notes found in the audio event: harmony voices need monophonic audio");

			Json voices = Json::array();
			for (int voice = 0; voice < task.voices; ++voice)
			{
				const std::string name = g_voices.at(static_cast<size_t>(voice)).name;
				Json segments = Json::array();
				for (const analysis::PitchSegment& note : notes)
				{
					ClipPitchSegment segment;
					segment.start = task.start + note.start;
					segment.end = task.start + note.end;
					segment.pitch = note.pitch;
					segment.curve = noteCurve(curve, note, task.media.sampleRate);
					segment.shift = std::clamp(shiftOf(task, voice, note), -dsp::g_maxRealtimePitchSemitones,
						dsp::g_maxRealtimePitchSemitones);
					segment.straighten = task.reduceVibrato;
					segments.push_back(toJson(segment));
				}
				voices.push_back({{"name", name}, {"segments", std::move(segments)}});
			}
			job.checkCancelled();
			return job.command("event.applyHarmonyVoices",
				{{"event", task.event}, {"revision", task.revision}, {"voices", std::move(voices)}});
		}

		// Takes a track's objects out of a map of the project.
		template <typename Object>
		std::map<ObjectId, Object> takeFrom(std::map<ObjectId, Object>& objects, ObjectId track)
		{
			std::map<ObjectId, Object> taken;
			for (auto object = objects.begin(); object != objects.end();)
			{
				const auto next = std::next(object);
				if (object->second.track == track)
					taken.insert(objects.extract(object));
				object = next;
			}
			return taken;
		}

		// Copies of a track with its channel, right below it in the order of names, without its events, parts and
		// versions.
		std::vector<ObjectId> emptyCopies(ProjectModel& model, Project& project, ObjectId track,
			const std::vector<std::string>& names, CommandContext& context)
		{
			std::map<ObjectId, AudioEvent> events = takeFrom(project.audioEvents, track);
			std::map<ObjectId, AudioPart> parts = takeFrom(project.audioParts, track);
			std::vector<TrackVersion> versions = std::exchange(project.trackById.at(track).versions, {});
			const int active = std::exchange(project.trackById.at(track).activeVersion, Track().activeVersion);
			std::vector<ObjectId> copies;
			for (auto name = names.rbegin(); name != names.rend(); ++name)
			{
				const auto copy = model.runEdit("track.duplicate", project, {{"track", track}}, context)
									  .at("track")
									  .at("id")
									  .get<ObjectId>();
				model.runEdit("track.set", project, {{"track", copy}, {"name", *name}}, context);
				copies.insert(copies.begin(), copy);
			}
			project.trackById.at(track).versions = std::move(versions);
			project.trackById.at(track).activeVersion = active;
			project.audioEvents.merge(events);
			project.audioParts.merge(parts);
			return copies;
		}

		Json applyVoices(ProjectModel& model, Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			require(context.internal(), "only the job of event.generateHarmonyVoices can apply its result");
			require(context.call("project.revision").at("revision") == parameters.at("revision"),
				"project changed meanwhile; generate the harmony voices again");
			const AudioEvent source = project.audioEvents.at(parameters.at("event").get<ObjectId>());
			const Clip sourceClip = project.clips.at(source.clip);
			const time::Samples length = project.media.at(sourceClip.media).length;
			const Json& voices = parameters.at("voices");
			std::vector<std::string> names;
			for (const Json& voice : voices)
				names.push_back(voice.at("name").get<std::string>());
			const std::vector<ObjectId> tracks = emptyCopies(model, project, source.track, names, context);
			Json events = Json::array();
			Json clips = Json::array();
			for (size_t i = 0; i < tracks.size(); ++i)
			{
				Clip clip = sourceClip;
				clip.id = project.newId();
				clip.name = sourceClip.name + " " + names[i];
				for (ClipRegion& region : clip.regions)
					region.id = project.newId();
				clip.pitchSegments = pitchSegmentsFromJson(voices.at(i).at("segments"), length);
				require(clip.pitchSegments.size() == voices.at(i).at("segments").size(),
					"the voice's pitch segments don't fit the clip");
				project.clips[clip.id] = clip;
				context.emit("clip.added", {{"clip", toJson(project, clip)}});

				AudioEvent event = source;
				event.id = project.newId();
				event.track = tracks[i];
				event.clip = clip.id;
				event.name.clear();
				event.lane = 0;
				event.lock = false;
				event.crossfade = Crossfade();
				event.front = 0;
				event.rank = 0;
				event.group = 0;
				event.quantizeOrigin.reset();
				event.sliceOrigin.reset();
				event.slicedFrom = 0;
				project.audioEvents[event.id] = event;
				context.emit("audioEvent.added", {{"event", audioEventJson(project, event)}});
				events.push_back(event.id);
				clips.push_back(clip.id);
			}
			return {{"tracks", tracks}, {"events", std::move(events)}, {"clips", std::move(clips)}};
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required)
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}
	}

	void registerHarmonyVoiceCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		const Json text = {{"type", "string"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		const Json segmentSchema = objectSchema({{"start", integer}, {"end", integer}, {"pitch", number},
													{"curve", text}, {"shift", number}, {"straighten", number}},
			{"start", "end", "pitch"});
		const Json voicesSchema = {{"type", "array"},
			{"items",
				objectSchema({{"name", text}, {"segments", {{"type", "array"}, {"items", segmentSchema}}}},
					{"name", "segments"})}};

		model.addEdit(engine,
			{"event.applyHarmonyVoices", 1,
				"Internal harmony voices job edit: puts copies of an audio event and its clip on new tracks at "
				"revision, "
				"each clip with the voice's pitch segments. Engine-posted work only; clients use "
				"event.generateHarmonyVoices.",
				objectSchema({{"event", integer}, {"revision", integer}, {"voices", voicesSchema}},
					{"event", "revision", "voices"}),
				objectSchema({{"tracks", ids}, {"events", ids}, {"clips", ids}}, {"tracks", "events", "clips"}), false},
			"Generate harmony voices",
			[&model](Project& project, CommandContext& context) { return applyVoices(model, project, context); });

		engine.registerCommand(
			{"event.generateHarmonyVoices", 1,
				"Generate Harmony Voices (reference manual pp. 690-691): finds the notes of an audio event with "
				"monophonic audio and makes 1 to 4 harmony voices of it (voices, default 4): soprano, alto, tenor and "
				"bass, in this order. Each voice is a copy of the event on a new track named after the voice, a copy "
				"of "
				"the event's track without its other events, right below it, playing a copy of the event's clip with "
				"its notes as pitch segments at the voice's pitches (see clip.getPitchSegments and the other pitch "
				"edits): they stay editable in the sample editor, and the clip shares the original's media file, so "
				"nothing is rendered. Where the chord track has a chord, each note moves to the voice's pitch in the "
				"voicing of the chord playing at the note's start; before the first chord, under an undefined one, and "
				"with no or a muted chord track, soprano is 3 semitones above the original, and alto, tenor and bass "
				"are 3, 6 and 9 semitones below it. reduceVibrato (0 to 100 percent, default 0) straightens the notes' "
				"pitch curves, taking that much of their vibrato out. What is between the notes, such as breath and "
				"consonants, and the timing stay as they are. A cancellable job, whose result has the new tracks, "
				"events and clips. One undo step. Fails for an event in an audio part, on a frozen track or without "
				"notes, and if the project changes while the job runs. Emits clip.added, track.added and "
				"audioEvent.added. Not usable inside history.transaction.",
				objectSchema(
					{{"event", integer}, {"voices", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_mostVoices}}},
						{"reduceVibrato", {{"type", "number"}, {"minimum", 0}, {"maximum", 100}}}},
					{"event"}),
				objectSchema({{"job", Jobs::schema()}}, {"job"}), false},
			[&model, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Project& project = model.project();
				const auto id = parameters.at("event").get<ObjectId>();
				const auto found = project.audioEvents.find(id);
				require(found != project.audioEvents.end(), "no audio event " + std::to_string(id));
				const AudioEvent& event = found->second;
				require(event.part == 0, "the audio event is in an audio part: dissolve the part first");
				require(!project.trackById.at(event.track).frozen, "the audio event's track is frozen");
				Task task;
				task.event = id;
				task.media = project.media.at(project.clips.at(event.clip).media);
				task.start = std::clamp<time::Samples>(event.offset, 0, task.media.length);
				task.end = std::clamp<time::Samples>(event.offset + event.length, task.start, task.media.length);
				task.voices = parameters.value("voices", g_mostVoices);
				task.reduceVibrato = parameters.value("reduceVibrato", 0.0) / 100.0;
				task.chords = chordsUnder(project, event);
				task.revision = context.call("project.revision").at("revision");
				return engine.startJob("event.generateHarmonyVoices",
					[task = std::move(task)](JobContext& job) { return generate(task, job); });
			});
	}
}
