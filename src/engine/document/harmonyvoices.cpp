// SPDX-License-Identifier: GPL-3.0-or-later
// Harmony voices from monophonic audio (#184, reference manual pp. 690-691). A job finds the notes of an audio event,
// gives each voice a copy of its clip with the notes as pitch segments at the voice's pitches, and
// event.applyHarmonyVoices puts them on new tracks, as one undo step. docs/features/harmony-voices.md describes it.
#include "engine/document/harmonyvoices.h"

#include "engine/analysis/pitch.h"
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
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr int g_mostVoices = 4;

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
		double shiftOf(const Task& task, int voice, const ClipPitchSegment& segment)
		{
			const auto at = static_cast<double>(segmentChordFrame(segment, task.media.sampleRate));
			const midi::Harmony* harmony = nullptr;
			for (const auto& [from, chord] : task.chords)
				if (from <= at)
					harmony = &chord;
			if (harmony == nullptr || harmony->chord.root < 0 || harmony->voicing.empty())
				return g_voices.at(static_cast<size_t>(voice)).semitones;
			const int pitch = static_cast<int>(std::lround(segment.pitch));
			return midi::followPitch(pitch, "singleVoice", *harmony, *harmony, voice) - pitch;
		}

		// The shift a voice moves a note: a shift further off than a segment can move goes by octaves until it fits, so
		// that the voice keeps its note of the chord.
		double fittedShift(const Task& task, int voice, const ClipPitchSegment& segment)
		{
			double shift = shiftOf(task, voice, segment);
			while (shift > dsp::g_maxRealtimePitchSemitones)
				shift -= 12.0;
			while (shift < -dsp::g_maxRealtimePitchSemitones)
				shift += 12.0;
			return shift;
		}

		Json generate(const Task& task, JobContext& job)
		{
			const std::vector<DetectedNote> found = detectNotes(task.media, task.start, task.end, job);
			require(!found.empty(), "no notes found in the audio event: harmony voices need monophonic audio");

			Json voices = Json::array();
			for (int voice = 0; voice < task.voices; ++voice)
			{
				const std::string name = g_voices.at(static_cast<size_t>(voice)).name;
				Json segments = Json::array();
				for (const DetectedNote& detected : found)
				{
					ClipPitchSegment segment = detected.segment;
					segment.shift = fittedShift(task, voice, segment);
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
			const bool chords = hasChordTrack(project);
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
			// The voices follow the chord track in Single Voice mode with their voice, so that they change with its
			// chords (reference manual pp. 690, 1340).
			if (chords)
			{
				for (size_t i = 0; i < tracks.size(); ++i)
					followInSingleVoice(project, tracks[i], static_cast<int>(i));
				context.emit("chord.changed", chordJson(project));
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
		const Json fraction = {{"type", "number"}, {"minimum", 0}, {"maximum", 1}};
		const Json boolean = {{"type", "boolean"}};
		const Json segmentSchema =
			objectSchema({{"start", integer}, {"end", integer}, {"pitch", number}, {"curve", text}, {"shift", number},
							 {"straighten", number}, {"tiltStart", number}, {"tiltEnd", number}, {"anchor", fraction},
							 {"straightenFrom", fraction}, {"straightenTo", fraction}, {"formant", number},
							 {"volume", number}, {"muted", boolean}},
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
				"voicing of the chord where the note's pitch is reached: the first curve value within 50 cents of its "
				"pitch (its start without a curve), plus 50 ms or half of what is left, whichever is less; a shift of "
				"more than 24 semitones, the most a "
				"pitch segment can move, goes by octaves until it fits, so that the voice keeps its note of the chord. "
				"Before the first chord, under an undefined one, and with no or a muted chord track, soprano is 3 "
				"semitones above the original, and alto, tenor and bass are 3, 6 and 9 semitones below it. "
				"reduceVibrato (0 to 100 percent, default 0) straightens the notes' pitch curves, taking that much of "
				"their vibrato out; it straightens whole segments, the slides at their ends included, so at 100 "
				"percent the notes play level and two notes with a slide between them meet in a step. What is between "
				"the notes, such as breath and consonants, and the timing stay as they are. A cancellable job, whose "
				"result has the new tracks, "
				"events and clips. The voice tracks follow the chord track in Single Voice mode with their voice, "
				"soprano to bass, with the chord track's voicings, so that they change with its chords. One undo "
				"step. Fails for an event in an audio part, on a frozen track or without notes, and if the project "
				"changes while the job runs. Emits clip.added, track.added, audioEvent.added and chord.changed. Not "
				"usable inside history.transaction.",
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
