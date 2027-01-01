// SPDX-License-Identifier: GPL-3.0-or-later
// The Scale Assistant (#183, docs/features/pitch-editing.md): the editor scale shared by the sample editor and the
// MIDI editors, the chord track as a scale, scale suggestions, the notes of scale note guides and snapping pitches.
#include "engine/document/scaleassistant.h"

#include "engine/document/chordtrack.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/midi/functions.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr size_t g_mostSuggestions = 12;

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

		const std::vector<std::string>& chordModes()
		{
			static const std::vector<std::string> names = {"chords", "scales", "chordsAndScales"};
			return names;
		}

		Json scaleSchema()
		{
			return objectSchema({{"root", {{"type", "integer"}, {"minimum", 0}, {"maximum", 11}}},
									{"type", {{"type", "string"}, {"enum", midi::scaleTypeNames()}}}},
				{"root", "type"});
		}

		midi::Scale readScale(const Json& given)
		{
			const std::optional<midi::ScaleType> type = midi::scaleTypeFromName(given.at("type").get<std::string>());
			require(type.has_value(), "scale.type is not a scale type");
			const int root = given.at("root").get<int>();
			require(root >= 0 && root <= 11, "scale.root must be 0 to 11");
			return midi::Scale{root, type.value_or(midi::ScaleType::Major)};
		}

		int pitchClassOf(int pitch)
		{
			return ((pitch % 12) + 12) % 12;
		}

		bool holds(const std::vector<int>& classes, int pitch)
		{
			return std::find(classes.begin(), classes.end(), pitchClassOf(pitch)) != classes.end();
		}

		// Where a clip frame of an event plays, in project samples.
		time::Samples sampleOfEvent(const Project& project, const AudioEvent& event, time::Samples frame)
		{
			const EventSpan span = eventSpan(project, event);
			return span.start + std::llround(eventSamples(project, event, static_cast<double>(frame - event.offset)));
		}

		// The clip frame of an event that plays at a project sample.
		time::Samples frameOfEvent(const Project& project, const AudioEvent& event, time::Samples sample)
		{
			const EventSpan span = eventSpan(project, event);
			return event.offset + std::llround(eventFrames(project, event, static_cast<double>(sample - span.start)));
		}

		time::Ticks ticksOfSample(const Project& project, time::Samples sample)
		{
			return project.tempo.toTicks(sample, project.sampleRate);
		}

		const AudioEvent* eventOf(const Project& project, const Json& parameters)
		{
			const auto id = parameters.at("event").get<ObjectId>();
			const auto found = project.audioEvents.find(id);
			require(found != project.audioEvents.end(), "no audio event " + std::to_string(id));
			return &found->second;
		}
	}

	ScaleAssistantState currentScaleAssistant(const ScaleAssistantState& stored, uint64_t project)
	{
		if (stored.project != project)
			return ScaleAssistantState{};
		return stored;
	}

	Json scaleAssistantJson(const ScaleAssistantState& state)
	{
		return {{"useEditorScale", state.useEditorScale},
			{"scale", {{"root", state.scaleRoot}, {"type", state.scaleType}}}, {"useChordTrack", state.useChordTrack},
			{"chordTrackMode", state.chordTrackMode}, {"showScaleNoteGuides", state.showScaleNoteGuides},
			{"snapPitchEditing", state.snapPitchEditing}};
	}

	Json scaleAssistantProperties()
	{
		return {{"useEditorScale", {{"type", "boolean"}}}, {"scale", scaleSchema()},
			{"useChordTrack", {{"type", "boolean"}}}, {"chordTrackMode", {{"type", "string"}, {"enum", chordModes()}}},
			{"showScaleNoteGuides", {{"type", "boolean"}}}, {"snapPitchEditing", {{"type", "boolean"}}}};
	}

	std::vector<std::string> scaleAssistantRequired()
	{
		return {
			"useEditorScale", "scale", "useChordTrack", "chordTrackMode", "showScaleNoteGuides", "snapPitchEditing"};
	}

	void applyScaleAssistant(const Json& parameters, ScaleAssistantState& state, bool& changed)
	{
		ScaleAssistantState next = state;
		if (parameters.contains("useEditorScale"))
			next.useEditorScale = parameters.at("useEditorScale").get<bool>();
		if (parameters.contains("useChordTrack"))
			next.useChordTrack = parameters.at("useChordTrack").get<bool>();
		const bool gaveEditor = parameters.contains("useEditorScale");
		const bool gaveChord = parameters.contains("useChordTrack");
		if (gaveEditor && gaveChord && next.useEditorScale && next.useChordTrack)
			require(false, "useEditorScale and useChordTrack exclude each other");
		if (gaveEditor && next.useEditorScale && !gaveChord)
			next.useChordTrack = false;
		if (gaveChord && next.useChordTrack && !gaveEditor)
			next.useEditorScale = false;
		if (parameters.contains("scale"))
		{
			const midi::Scale scale = readScale(parameters.at("scale"));
			next.scaleRoot = scale.root;
			next.scaleType = midi::scaleTypeName(scale.type);
		}
		if (parameters.contains("chordTrackMode"))
		{
			const std::string mode = parameters.at("chordTrackMode").get<std::string>();
			require(std::find(chordModes().begin(), chordModes().end(), mode) != chordModes().end(),
				"chordTrackMode must be chords, scales or chordsAndScales, not " + mode);
			next.chordTrackMode = mode;
		}
		if (parameters.contains("showScaleNoteGuides"))
			next.showScaleNoteGuides = parameters.at("showScaleNoteGuides").get<bool>();
		if (parameters.contains("snapPitchEditing"))
			next.snapPitchEditing = parameters.at("snapPitchEditing").get<bool>();
		changed = next.useEditorScale != state.useEditorScale || next.useChordTrack != state.useChordTrack ||
			next.scaleRoot != state.scaleRoot || next.scaleType != state.scaleType ||
			next.chordTrackMode != state.chordTrackMode || next.showScaleNoteGuides != state.showScaleNoteGuides ||
			next.snapPitchEditing != state.snapPitchEditing;
		next.project = state.project;
		state = std::move(next);
	}

	bool scaleAssistantActive(const ScaleAssistantState& state)
	{
		return state.useEditorScale || state.useChordTrack;
	}

	std::vector<int> scalePitchClasses(int root, const std::string& type)
	{
		const std::optional<midi::ScaleType> kind = midi::scaleTypeFromName(type);
		if (!kind)
			return {};
		std::set<int> classes;
		for (const int step : midi::scaleSteps(*kind))
			classes.insert(pitchClassOf(root + step));
		return {classes.begin(), classes.end()};
	}

	double snappedPitch(double pitch, const std::vector<int>& classes, bool relative)
	{
		if (classes.empty())
			return pitch;
		const auto nearest = [&classes](double value)
		{
			const int around = static_cast<int>(std::floor(value));
			int best = 0;
			bool found = false;
			double bestDistance = 0.0;
			for (int candidate = around - 12; candidate <= around + 13; ++candidate)
				if (holds(classes, candidate))
				{
					const double distance = std::abs(static_cast<double>(candidate) - value);
					if (!found || distance < bestDistance - 1e-12)
					{
						best = candidate;
						bestDistance = distance;
						found = true;
					}
				}
			return found ? static_cast<double>(best) : value;
		};
		if (!relative)
			return nearest(pitch);
		const double rounded = std::round(pitch);
		return nearest(rounded) + (pitch - rounded);
	}

	Json scaleSuggestionsJson(const std::vector<double>& pitches)
	{
		std::set<int> classes;
		for (const double pitch : pitches)
			classes.insert(pitchClassOf(static_cast<int>(std::lround(pitch))));
		if (classes.empty())
			return Json::array();
		std::vector<std::pair<int, midi::Scale>> candidates; // matched pitch classes, the scale
		int most = 0;
		const std::vector<std::string> types = midi::scaleTypeNames();
		for (const std::string& name : types)
		{
			const std::optional<midi::ScaleType> type = midi::scaleTypeFromName(name);
			if (!type)
				continue;
			for (int root = 0; root < 12; ++root)
			{
				const midi::Scale scale{root, type.value_or(midi::ScaleType::Major)};
				const std::vector<int> scaleClasses = scalePitchClasses(scale.root, name);
				int matched = 0;
				for (const int pitchClass : classes)
					if (std::find(scaleClasses.begin(), scaleClasses.end(), pitchClass) != scaleClasses.end())
						++matched;
				if (matched > most)
				{
					most = matched;
					candidates.clear();
				}
				if (matched == most)
					candidates.emplace_back(matched, scale);
			}
		}
		Json result = Json::array();
		for (const auto& candidate : candidates)
		{
			if (result.size() >= g_mostSuggestions)
				break;
			const midi::Scale& scale = candidate.second;
			result.push_back(
				{{"root", scale.root}, {"type", midi::scaleTypeName(scale.type)}, {"name", midi::scaleName(scale)}});
		}
		return result;
	}

	std::vector<ScaleGuideSpan> scaleGuideSpans(const Project& project, const AudioEvent& event,
		const ScaleAssistantState& state, time::Samples from, time::Samples to)
	{
		from = std::max(from, event.offset);
		to = std::min(to, event.offset + event.length);
		if (from >= to || !scaleAssistantActive(state))
			return {};
		if (state.useEditorScale)
			return {{from, to, scalePitchClasses(state.scaleRoot, state.scaleType)}};
		const EventSpan span = eventSpan(project, event);
		std::vector<time::Samples> cuts{from, to};
		const auto addCut = [&](time::Position position)
		{
			const time::Samples sample = time::toSamples(position, project.tempo, project.sampleRate);
			if (sample <= span.start || sample >= span.end)
				return;
			const time::Samples frame = frameOfEvent(project, event, sample);
			if (frame > from && frame < to)
				cuts.push_back(frame);
		};
		for (const ChordEvent& chord : project.chords.events)
			addCut(chord.position);
		for (const ChordEvent& scale : project.chords.scales)
			addCut(scale.position);
		std::sort(cuts.begin(), cuts.end());
		cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
		std::vector<ScaleGuideSpan> spans;
		for (size_t i = 0; i + 1 < cuts.size(); ++i)
		{
			const time::Samples start = cuts[i];
			const time::Samples end = cuts[i + 1];
			const time::Samples sample = sampleOfEvent(project, event, start);
			const std::vector<int> notes =
				chordTrackPitchClasses(project, ticksOfSample(project, sample), state.chordTrackMode);
			if (notes.empty())
				continue;
			if (!spans.empty() && spans.back().end == start && spans.back().notes == notes)
				spans.back().end = end;
			else
				spans.push_back({start, end, notes});
		}
		return spans;
	}

	void registerScaleAssistantCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		const Json starts = {{"type", "array"}, {"items", integer}};
		const Json notes = {{"type", "array"}, {"items", number}};
		const Json suggestionSchema =
			objectSchema({{"root", integer}, {"type", {{"type", "string"}}}, {"name", {{"type", "string"}}}},
				{"root", "type", "name"});
		const Json resultSchema =
			objectSchema({{"suggestions", {{"type", "array"}, {"items", suggestionSchema}}}, {"count", integer}},
				{"suggestions", "count"});
		engine.registerCommand(
			{"scaleAssistant.suggestions", 1,
				"Musical scales for the Scale Assistant's Scale Suggestions (reference manual pp. 661, 671, 1201): "
				"those "
				"whose notes hold as many of the analyzed pitches as any scale does, the scales that hold all of them "
				"first, in the order of the scale types and roots, at most twelve. Give event, the audio event whose "
				"pitch segments to analyze, and optionally segments, their starts to use, default those the event "
				"plays; or notes, MIDI pitches with fractions to suggest scales for. Returns suggestions, each with "
				"its "
				"root (0 is C), type and name, and count.",
				objectSchema({{"event", integer}, {"segments", starts}, {"notes", notes}}), resultSchema, true},
			[&model](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Project& project = model.project();
				const bool hasEvent = parameters.contains("event");
				const bool hasNotes = parameters.contains("notes");
				require(hasEvent || hasNotes, "give event or notes");
				require(!(hasEvent && hasNotes), "give event or notes, not both");
				std::vector<double> pitches;
				if (hasNotes)
				{
					for (const Json& note : parameters.at("notes"))
						pitches.push_back(note.get<double>());
				}
				else
				{
					const AudioEvent* event = eventOf(project, parameters);
					const Clip& clip = project.clips.at(event->clip);
					std::vector<const ClipPitchSegment*> segments;
					if (parameters.contains("segments"))
						for (const Json& start : parameters.at("segments"))
						{
							const auto found = std::find_if(clip.pitchSegments.begin(), clip.pitchSegments.end(),
								[at = start.get<time::Samples>()](const ClipPitchSegment& segment)
								{ return segment.start == at; });
							require(found != clip.pitchSegments.end(),
								"clip " + std::to_string(clip.id) + " has no pitch segment at " + start.dump());
							segments.push_back(&*found);
						}
					else
						for (const ClipPitchSegment& segment : clip.pitchSegments)
							if (segment.end > event->offset && segment.start < event->offset + event->length)
								segments.push_back(&segment);
					for (const ClipPitchSegment* segment : segments)
						pitches.push_back(segment->pitch + segment->shift);
				}
				const Json suggestions = scaleSuggestionsJson(pitches);
				return Json{{"suggestions", suggestions}, {"count", suggestions.size()}};
			});
	}
}
