// SPDX-License-Identifier: GPL-3.0-or-later
// Harmony voices from monophonic audio (#184, reference manual pp. 690-691). A job finds the notes of an audio event,
// renders a copy of its clip for each voice with the notes moved to the voice's pitches, and event.applyHarmonyVoices
// puts the copies on new tracks, as one undo step. docs/features/harmony-voices.md describes it.
#include "engine/document/harmonyvoices.h"

#include "engine/analysis/pitch.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/chordtrack.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/warp.h"
#include "engine/dsp/pitchvoice.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr size_t g_block = 65536;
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
			std::filesystem::path folder;
			Json revision;
		};

		// The files a job wrote, removed again unless it finished.
		struct Files
		{
			std::vector<std::filesystem::path> paths;
			bool keep = false;

			Files() = default;
			Files(const Files&) = delete;
			Files& operator=(const Files&) = delete;
			~Files()
			{
				std::error_code ignored;
				if (!keep)
					for (const std::filesystem::path& path : paths)
						std::filesystem::remove(path, ignored);
			}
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

		dsp::Channels readRange(const Task& task, JobContext& job)
		{
			const auto reader = AudioFileReader::open(task.media.path);
			reader->seek(task.start);
			const auto channels = static_cast<size_t>(task.media.channels);
			const auto frames = static_cast<size_t>(task.end - task.start);
			dsp::Channels audio(channels, std::vector<float>(frames));
			std::vector<float> buffer(g_block * channels);
			for (size_t at = 0; at < frames;)
			{
				job.checkCancelled();
				const size_t count = reader->read(buffer.data(), std::min(g_block, frames - at));
				require(count != 0, "the audio file ends before the event does");
				for (size_t i = 0; i < count; ++i)
					for (size_t c = 0; c < channels; ++c)
						audio[c][at + i] = buffer[(i * channels) + c];
				at += count;
			}
			return audio;
		}

		// The clip's whole file with the event's section replaced, so that the clip's regions, hitpoints and warp fit
		// it. ponytail: a short event of a long file copies all of it; the clip processes (#141) do as well.
		void writeVoice(
			const Task& task, const dsp::Channels& section, const std::filesystem::path& path, JobContext& job)
		{
			const auto reader = AudioFileReader::open(task.media.path);
			WriteOptions options;
			options.sampleFormat = SampleFormat::Float32;
			options.sampleRate = task.media.sampleRate;
			options.channels = task.media.channels;
			const auto writer = AudioFileWriter::create(path.u8string(), options);
			const auto channels = static_cast<size_t>(task.media.channels);
			std::vector<float> buffer(g_block * channels);
			for (time::Samples at = 0; at < task.media.length;)
			{
				job.checkCancelled();
				const size_t count = reader->read(
					buffer.data(), static_cast<size_t>(std::min<time::Samples>(g_block, task.media.length - at)));
				require(count != 0, "the audio file is shorter than its clip");
				const time::Samples last = std::min(task.end, at + static_cast<time::Samples>(count));
				for (time::Samples frame = std::max(at, task.start); frame < last; ++frame)
					for (size_t c = 0; c < channels; ++c)
						buffer[(static_cast<size_t>(frame - at) * channels) + c] =
							section[c][static_cast<size_t>(frame - task.start)];
				writer->write(buffer.data(), count);
				at += static_cast<time::Samples>(count);
			}
			writer->close();
		}

		Json generate(const Task& task, JobContext& job)
		{
			const auto checkCancelled = [&job] { job.checkCancelled(); };
			job.progress(0.0, task.media.path);
			dsp::Channels audio = readRange(task, job);
			std::vector<float> mono = audio.front();
			for (size_t c = 1; c < audio.size(); ++c)
				for (size_t i = 0; i < mono.size(); ++i)
					mono[i] += audio[c][i];
			const analysis::PitchCurve curve = analysis::pitchCurve(mono, task.media.sampleRate, checkCancelled);
			const std::vector<analysis::PitchSegment> notes = analysis::pitchSegments(curve, task.end - task.start);
			require(!notes.empty(), "no notes found in the audio event: harmony voices need monophonic audio");
			audio = dsp::reduceVibrato(audio, curve, notes, task.reduceVibrato, checkCancelled);
			job.progress(0.1, task.media.path);

			Files files;
			std::filesystem::create_directories(task.folder);
			Json voices = Json::array();
			for (int voice = 0; voice < task.voices; ++voice)
			{
				const std::string name = g_voices.at(static_cast<size_t>(voice)).name;
				std::vector<dsp::ShiftedNote> shifted;
				shifted.reserve(notes.size());
				for (const analysis::PitchSegment& note : notes)
					shifted.push_back({note.start, note.end,
						std::clamp(shiftOf(task, voice, note), -dsp::g_maxPitchSemitones, dsp::g_maxPitchSemitones)});
				const auto progress = [&](double part)
				{ job.progress(0.1 + (0.85 * (voice + part) / task.voices), name); };
				const dsp::Channels section =
					dsp::shiftNotes(audio, task.media.sampleRate, shifted, checkCancelled, progress);
				files.paths.push_back(createFreeFile(task.folder, name + ".wav"));
				writeVoice(task, section, files.paths.back(), job);
				voices.push_back({{"name", name}, {"path", files.paths.back().u8string()}});
			}
			job.checkCancelled();
			Json result = job.command("event.applyHarmonyVoices",
				{{"event", task.event}, {"revision", task.revision}, {"voices", std::move(voices)}});
			files.keep = true;
			return result;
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
			const MediaFile sourceMedia = project.media.at(sourceClip.media);
			const Json& voices = parameters.at("voices");
			std::vector<std::string> names;
			for (const Json& voice : voices)
				names.push_back(voice.at("name").get<std::string>());
			const std::vector<ObjectId> tracks = emptyCopies(model, project, source.track, names, context);
			Json events = Json::array();
			Json clips = Json::array();
			for (size_t i = 0; i < tracks.size(); ++i)
			{
				MediaFile media = sourceMedia;
				media.id = project.newId();
				media.path = voices.at(i).at("path").get<std::string>();
				project.media[media.id] = media;
				context.emit("media.added", {{"media", toJson(media)}});

				Clip clip = sourceClip;
				clip.id = project.newId();
				clip.name = sourceClip.name + " " + names[i];
				clip.media = media.id;
				clip.sourceMedia = 0; // the voice's file has the clip's processing in it
				clip.processes.clear();
				clip.pitchSegments.clear(); // of the notes before the voice moved them
				for (ClipRegion& region : clip.regions)
					region.id = project.newId();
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
		const Json ids = {{"type", "array"}, {"items", integer}};

		model.addEdit(engine,
			{"event.applyHarmonyVoices", 1,
				"Internal harmony voices job edit: puts the rendered voices of an audio event on new tracks at "
				"revision. "
				"Engine-posted work only; clients use event.generateHarmonyVoices.",
				objectSchema({{"event", integer}, {"revision", integer}, {"voices", {{"type", "array"}}}},
					{"event", "revision", "voices"}),
				objectSchema({{"tracks", ids}, {"events", ids}, {"clips", ids}}, {"tracks", "events", "clips"}), false},
			"Generate harmony voices",
			[&model](Project& project, CommandContext& context) { return applyVoices(model, project, context); });

		engine.registerCommand(
			{"event.generateHarmonyVoices", 1,
				"Generate Harmony Voices (reference manual pp. 690-691): finds the notes of an audio event with "
				"monophonic "
				"audio and makes 1 to 4 harmony voices of it (voices, default 4): soprano, alto, tenor and bass, in "
				"this "
				"order. Each is a copy of the event, with its notes moved, on a new track named after the voice, a "
				"copy of "
				"the event's track without its other events, right below it. Where the chord track has a chord, each "
				"note "
				"moves to the voice's pitch in the voicing of the chord playing at the note's start; before the first "
				"chord, "
				"under an undefined one, and with no or a muted chord track, soprano is 3 semitones above the "
				"original, and "
				"alto, tenor and bass are 3, 6 and 9 semitones below it. reduceVibrato (0 to 100 percent, default 0) "
				"flattens the notes' vibrato. What is between the notes, such as breath and consonants, and the timing "
				"stay as they are. Renders one 32-bit float WAV file per voice in the media folder (the folder of "
				"recordings for a project without a file: save it first if there is none) as a cancellable job, whose "
				"result has the new tracks, events and clips. One undo step. Fails for an event in an audio part, on a "
				"frozen track or without notes, and if the project changes while the job runs. Emits media.added, "
				"clip.added, track.added and audioEvent.added. Not usable inside history.transaction.",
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
				task.folder = model.writeFolder();
				require(!task.folder.empty(), "there is no folder for the harmony voices: save the project first");
				task.revision = context.call("project.revision").at("revision");
				return engine.startJob("event.generateHarmonyVoices",
					[task = std::move(task)](JobContext& job) { return generate(task, job); });
			});
	}
}
