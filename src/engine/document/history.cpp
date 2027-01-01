// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/history.h"

#include "engine/processors/builtin.h"
#include "platform/log.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		bool operator==(const ProjectSettings& a, const ProjectSettings& b)
		{
			return std::tie(a.name, a.sampleRate, a.tempo, a.tempoTrackActive, a.otherTempo, a.signatures, a.autoFades,
					   a.panLaw, a.maxVolume, a.colors, a.setup, a.busses, a.cueMixes, a.tracks, a.activeMarkerTrack,
					   a.arranger, a.rootKey, a.transpose, a.chords, a.chordPads, a.inputTransformer, a.layered,
					   a.modulators, a.adm) ==
				std::tie(b.name, b.sampleRate, b.tempo, b.tempoTrackActive, b.otherTempo, b.signatures, b.autoFades,
					b.panLaw, b.maxVolume, b.colors, b.setup, b.busses, b.cueMixes, b.tracks, b.activeMarkerTrack,
					b.arranger, b.rootKey, b.transpose, b.chords, b.chordPads, b.inputTransformer, b.layered,
					b.modulators, b.adm);
		}

		ProjectSettings settings(const Project& project)
		{
			ProjectSettings result{project.name, project.sampleRate, project.tempo, project.tempoTrackActive,
				project.otherTempo, project.signatures, project.autoFades, project.panLaw, project.maxVolume,
				project.colors, project.setup, project.busses, project.cueMixes, project.tracks,
				project.activeMarkerTrack, project.arranger, project.rootKey, project.transpose, project.chords,
				project.chordPads, project.inputTransformer, project.layered, project.modulators, project.adm};
			// A display choice and the step input position must survive replaying other settings, also while merging or
			// joining history steps.
			result.setup.timeFormat.clear();
			result.chordPads.stepPosition = 0;
			return result;
		}

		// Walks two maps in id order and calls visit(id, before, after) with nullptr for a missing object.
		template <typename T, typename Visit>
		void compare(const std::map<ObjectId, T>& before, const std::map<ObjectId, T>& after, Visit visit)
		{
			auto b = before.begin();
			auto a = after.begin();
			while (b != before.end() || a != after.end())
			{
				if (a == after.end() || (b != before.end() && b->first < a->first))
				{
					visit(b->first, &b->second, nullptr);
					++b;
				}
				else if (b == before.end() || a->first < b->first)
				{
					visit(a->first, nullptr, &a->second);
					++a;
				}
				else
				{
					visit(b->first, &b->second, &a->second);
					++b;
					++a;
				}
			}
		}

		template <typename T> std::optional<T> optional(const T* object)
		{
			return object != nullptr ? std::optional<T>(*object) : std::nullopt;
		}

		template <typename T> std::vector<ObjectChange<T>> differences(
			const std::map<ObjectId, T>& before, const std::map<ObjectId, T>& after)
		{
			std::vector<ObjectChange<T>> changes;
			compare(before, after,
				[&changes](ObjectId id, const T* old, const T* now)
				{
					if (old == nullptr || now == nullptr || !(*old == *now))
						changes.push_back({id, optional(old), optional(now)});
				});
			return changes;
		}

		template <typename T> void applyObjects(
			std::map<ObjectId, T>& objects, const std::vector<ObjectChange<T>>& changes, Direction direction)
		{
			for (const ObjectChange<T>& change : changes)
			{
				const std::optional<T>& target = direction == Direction::Redo ? change.after : change.before;
				if (target)
					objects[change.id] = *target;
				else
					objects.erase(change.id);
			}
		}

		using ParameterValues = std::map<uint32_t, double>;

		// Gives values what changed from one map to the other, and leaves the rest.
		void applyValues(ParameterValues& values, const ParameterValues& from, const ParameterValues& to)
		{
			for (const auto& [id, value] : to)
				if (const auto old = from.find(id); old == from.end() || old->second != value)
					values[id] = value;
			for (const auto& [id, value] : from)
				if (to.count(id) == 0)
					values.erase(id);
		}

		// As applyObjects, for what hosts a plugin (a slot, or a channel with its instrument): a step that didn't
		// change the plugin's settings leaves those the project has now, and one that set values changes only these.
		// The commands that replace the settings (plugin.compare, preset loads) store what the running plugin had
		// before (ProjectModel::keepLiveSettings), which an older step doesn't know (#2986). Redoing one of those
		// (liveSettings) gives the settings it stored, also where it left them as they were (plugin.applyCompare).
		// Returns the ids of liveSettings whose plugin goes on with the settings it has, so that what it reported stays
		// too. replaced gets the ids whose plugin is made anew, which then has its state's values.
		template <typename T> std::set<ObjectId> applyPlugins(std::map<ObjectId, T>& objects,
			const std::vector<ObjectChange<T>>& changes, const std::set<ObjectId>& liveSettings, Direction direction,
			std::string T::* plugin, std::shared_ptr<const std::vector<uint8_t>> T::* state,
			ParameterValues T::* parameters, std::set<ObjectId>& replaced)
		{
			std::set<ObjectId> running;
			std::vector<ObjectChange<T>> kept = changes;
			for (ObjectChange<T>& change : kept)
			{
				T* const before = change.before ? &*change.before : nullptr;
				T* const after = change.after ? &*change.after : nullptr;
				const auto now = objects.find(change.id);
				if (before == nullptr || after == nullptr || now == objects.end() ||
					before->*plugin != after->*plugin || before->*state != after->*state)
				{
					replaced.insert(change.id);
					continue;
				}
				const bool live = liveSettings.count(change.id) != 0;
				if (live && direction == Direction::Redo)
				{
					if (now->second.*state == after->*state && now->second.*parameters == after->*parameters)
						running.insert(change.id);
					else if (now->second.*state != after->*state)
						replaced.insert(change.id);
					continue;
				}
				if (live && before->*parameters == after->*parameters)
					running.insert(change.id);
				T& target = direction == Direction::Redo ? *after : *before;
				const T& source = direction == Direction::Redo ? *before : *after;
				ParameterValues values = now->second.*parameters;
				applyValues(values, source.*parameters, target.*parameters);
				target.*state = now->second.*state;
				target.*parameters = std::move(values);
			}
			applyObjects(objects, kept, direction);
			return running;
		}

		// The values set for the plugin of a slot, or for the instrument a channel hosts, unless it is built in and has
		// the parameter: playback takes such a value from the slot itself. Null for none.
		ParameterValues* hostedValues(Project& project, ObjectId id, uint32_t parameter)
		{
			if (const auto slot = project.slots.find(id); slot != project.slots.end())
			{
				const processors::BuiltinInfo* const info = processors::findBuiltinPlugin(slot->second.plugin);
				const bool builtin = info != nullptr && processors::findParameter(*info, parameter) != nullptr;
				return builtin ? nullptr : &slot->second.parameters;
			}
			const auto channel = project.channels.find(id);
			return channel != project.channels.end() && processors::findBuiltin(channel->second.instrument) == nullptr
				? &channel->second.instrumentParameters
				: nullptr;
		}

		// What the plugins reported of their parameters. A plugin that goes on running gets only the values that the
		// step changed, as values set for it: the ones before may be its own, such as a preset's, which it wouldn't get
		// otherwise (#3029). What it changed itself since stays.
		void applyReported(Project& project, const ProjectChange& change, Direction direction,
			const std::set<ObjectId>& running, const std::set<ObjectId>& replaced)
		{
			// By id: some plugins have thousands of parameters, and record does this for each step of a drag.
			const auto values = [](const std::vector<PluginParameter>& parameters)
			{
				std::unordered_map<uint32_t, std::pair<double, bool>> result;
				for (const PluginParameter& parameter : parameters)
					result.try_emplace(parameter.id, parameter.value, parameter.fromPlugin);
				return result;
			};
			for (const ObjectChange<std::vector<PluginParameter>>& each : change.pluginParameters)
			{
				if (running.count(each.id) != 0)
					continue;
				const auto now = project.pluginParameters.find(each.id);
				if (!each.before || !each.after || now == project.pluginParameters.end() ||
					replaced.count(each.id) != 0)
				{
					applyObjects(project.pluginParameters, {each}, direction);
					continue;
				}
				std::vector<PluginParameter> source = each.before.value_or(std::vector<PluginParameter>());
				std::vector<PluginParameter> target = each.after.value_or(std::vector<PluginParameter>());
				if (direction == Direction::Undo)
					source.swap(target);
				if (change.liveSettings.count(each.id) != 0)
					source = now->second; // a step that stored all settings gives back all of them
				const auto sourceValues = values(source);
				const auto targetValues = values(target);
				for (PluginParameter& parameter : now->second)
				{
					const auto from = sourceValues.find(parameter.id);
					const auto to = targetValues.find(parameter.id);
					if (from == sourceValues.end() || to == targetValues.end() || from->second == to->second)
						continue;
					std::tie(parameter.value, parameter.fromPlugin) = to->second;
					if (ParameterValues* const set = hostedValues(project, each.id, parameter.id))
					{
						(*set)[parameter.id] = parameter.value;
						parameter.fromPlugin = false;
					}
				}
			}
		}

		// A part without its notes and controllers.
		std::optional<MidiPart> properties(const MidiPart* part)
		{
			if (part == nullptr)
				return std::nullopt;
			MidiPart copy;
			copy.id = part->id;
			copy.track = part->track;
			copy.name = part->name;
			copy.position = part->position;
			copy.length = part->length;
			copy.mute = part->mute;
			copy.lock = part->lock;
			copy.shared = part->shared;
			copy.color = part->color;
			copy.lane = part->lane;
			copy.transpose = part->transpose;
			copy.velocity = part->velocity;
			copy.rootKey = part->rootKey;
			copy.independent = part->independent;
			copy.pattern = part->pattern;
			copy.patternOffset = part->patternOffset;
			copy.fromHitpoints = part->fromHitpoints;
			copy.fromPitchSegments = part->fromPitchSegments;
			copy.group = part->group;
			return copy;
		}

		// A lane without its points.
		std::optional<AutomationLane> properties(const AutomationLane* lane)
		{
			if (lane == nullptr)
				return std::nullopt;
			AutomationLane copy;
			copy.id = lane->id;
			copy.track = lane->track;
			copy.bus = lane->bus;
			copy.target = lane->target;
			copy.read = lane->read;
			copy.write = lane->write;
			copy.suspendRead = lane->suspendRead;
			copy.suspendWrite = lane->suspendWrite;
			return copy;
		}
	}

	bool ProjectChange::empty() const
	{
		return !settingsBefore && !timeFormatBefore && tracks.empty() && channels.empty() && slots.empty() &&
			pluginParameters.empty() && media.empty() && clips.empty() && poolFolders.empty() && audioEvents.empty() &&
			audioParts.empty() && midiParts.empty() && markers.empty() && videoEvents.empty() && automation.empty() &&
			linkGroups.empty() && drumMaps.empty() && articulationMaps.empty() && patterns.empty();
	}

	ProjectChange difference(const Project& before, const Project& after)
	{
		ProjectChange change;
		if (before.setup.timeFormat != after.setup.timeFormat)
		{
			change.timeFormatBefore = before.setup.timeFormat;
			change.timeFormatAfter = after.setup.timeFormat;
		}
		if (before.chordPads.stepPosition != after.chordPads.stepPosition)
		{
			change.stepPositionBefore = before.chordPads.stepPosition;
			change.stepPositionAfter = after.chordPads.stepPosition;
		}
		ProjectSettings old = settings(before);
		ProjectSettings now = settings(after);
		if (!(old == now))
		{
			change.settingsBefore = std::move(old);
			change.settingsAfter = std::move(now);
		}
		change.tracks = differences(before.trackById, after.trackById);
		change.channels = differences(before.channels, after.channels);
		change.slots = differences(before.slots, after.slots);
		change.pluginParameters = differences(before.pluginParameters, after.pluginParameters);
		change.media = differences(before.media, after.media);
		change.clips = differences(before.clips, after.clips);
		change.poolFolders = differences(before.poolFolders, after.poolFolders);
		change.audioEvents = differences(before.audioEvents, after.audioEvents);
		change.audioParts = differences(before.audioParts, after.audioParts);
		change.markers = differences(before.markers, after.markers);
		change.videoEvents = differences(before.videoEvents, after.videoEvents);
		change.linkGroups = differences(before.linkGroups, after.linkGroups);
		change.drumMaps = differences(before.drumMaps, after.drumMaps);
		change.articulationMaps = differences(before.articulationMaps, after.articulationMaps);
		change.patterns = differences(before.patterns, after.patterns);

		const MidiPart empty;
		compare(before.midiParts, after.midiParts,
			[&change, &empty](ObjectId id, const MidiPart* old, const MidiPart* now)
			{
				const MidiPart& from = old != nullptr ? *old : empty;
				const MidiPart& to = now != nullptr ? *now : empty;
				MidiPartChange part{id, properties(old), properties(now), differences(from.notes, to.notes),
					differences(from.controllers, to.controllers), differences(from.hiddenNotes, to.hiddenNotes),
					differences(from.hiddenControllers, to.hiddenControllers)};
				const bool propertiesChanged = old == nullptr || now == nullptr || !sameProperties(*old, *now);
				if (propertiesChanged || !part.notes.empty() || !part.controllers.empty() ||
					!part.hiddenNotes.empty() || !part.hiddenControllers.empty())
					change.midiParts.push_back(std::move(part));
			});

		const AutomationLane noLane;
		compare(before.automation, after.automation,
			[&change, &noLane](ObjectId id, const AutomationLane* old, const AutomationLane* now)
			{
				const AutomationLane& from = old != nullptr ? *old : noLane;
				const AutomationLane& to = now != nullptr ? *now : noLane;
				AutomationLaneChange lane{id, properties(old), properties(now), differences(from.points, to.points),
					differences(from.trim, to.trim)};
				if (old == nullptr || now == nullptr || !sameProperties(*old, *now) || !lane.points.empty() ||
					!lane.trim.empty())
					change.automation.push_back(std::move(lane));
			});
		return change;
	}

	void markLiveSettings(ProjectChange& change, ObjectId id, const Project& before, const Project& after)
	{
		const auto changed = [id](const auto& changes)
		{ return std::any_of(changes.begin(), changes.end(), [id](const auto& each) { return each.id == id; }); };
		if (!changed(change.slots) && !changed(change.channels))
			return;
		change.liveSettings.insert(id);
		const auto old = before.pluginParameters.find(id);
		const auto now = after.pluginParameters.find(id);
		if (old != before.pluginParameters.end() && now != after.pluginParameters.end() && old->second == now->second)
			change.pluginParameters.push_back({id, old->second, now->second});
	}

	void apply(Project& project, const ProjectChange& change, Direction direction)
	{
		if (change.timeFormatBefore && change.timeFormatAfter)
			project.setup.timeFormat =
				direction == Direction::Redo ? *change.timeFormatAfter : *change.timeFormatBefore;
		if (change.stepPositionBefore && change.stepPositionAfter)
			project.chordPads.stepPosition =
				direction == Direction::Redo ? *change.stepPositionAfter : *change.stepPositionBefore;
		if (change.settingsBefore && change.settingsAfter)
		{
			const ProjectSettings& target =
				direction == Direction::Redo ? *change.settingsAfter : *change.settingsBefore;
			project.name = target.name;
			project.sampleRate = target.sampleRate;
			project.tempo = target.tempo;
			project.tempoTrackActive = target.tempoTrackActive;
			project.otherTempo = target.otherTempo;
			project.signatures = target.signatures;
			project.autoFades = target.autoFades;
			project.panLaw = target.panLaw;
			project.maxVolume = target.maxVolume;
			project.colors = target.colors;
			ProjectSetup setup = target.setup;
			setup.timeFormat = project.setup.timeFormat;
			project.setup = std::move(setup);
			project.busses = target.busses;
			project.cueMixes = target.cueMixes;
			project.tracks = target.tracks;
			project.activeMarkerTrack = target.activeMarkerTrack;
			project.arranger = target.arranger;
			project.rootKey = target.rootKey;
			project.transpose = target.transpose;
			project.chords = target.chords;
			const time::Ticks stepPosition = project.chordPads.stepPosition;
			project.chordPads = target.chordPads;
			project.chordPads.stepPosition = stepPosition;
			project.inputTransformer = target.inputTransformer;
			project.layered = target.layered;
			project.modulators = target.modulators;
			project.adm = target.adm;
		}
		applyObjects(project.trackById, change.tracks, direction);
		std::set<ObjectId> replaced;
		std::set<ObjectId> running = applyPlugins(project.channels, change.channels, change.liveSettings, direction,
			&Channel::instrument, &Channel::instrumentState, &Channel::instrumentParameters, replaced);
		running.merge(applyPlugins(project.slots, change.slots, change.liveSettings, direction, &Slot::plugin,
			&Slot::state, &Slot::parameters, replaced));
		applyReported(project, change, direction, running, replaced);
		applyObjects(project.media, change.media, direction);
		applyObjects(project.clips, change.clips, direction);
		applyObjects(project.poolFolders, change.poolFolders, direction);
		applyObjects(project.audioEvents, change.audioEvents, direction);
		applyObjects(project.audioParts, change.audioParts, direction);
		applyObjects(project.markers, change.markers, direction);
		applyObjects(project.videoEvents, change.videoEvents, direction);
		applyObjects(project.linkGroups, change.linkGroups, direction);
		applyObjects(project.drumMaps, change.drumMaps, direction);
		applyObjects(project.articulationMaps, change.articulationMaps, direction);
		applyObjects(project.patterns, change.patterns, direction);
		for (const MidiPartChange& partChange : change.midiParts)
		{
			const std::optional<MidiPart>& target = direction == Direction::Redo ? partChange.after : partChange.before;
			if (!target)
			{
				project.midiParts.erase(partChange.id);
				continue;
			}
			MidiPart& part = project.midiParts[partChange.id];
			part.id = target->id;
			part.track = target->track;
			part.name = target->name;
			part.position = target->position;
			part.length = target->length;
			part.mute = target->mute;
			part.lock = target->lock;
			part.shared = target->shared;
			part.color = target->color;
			part.lane = target->lane;
			part.transpose = target->transpose;
			part.velocity = target->velocity;
			part.rootKey = target->rootKey;
			part.independent = target->independent;
			part.pattern = target->pattern;
			part.patternOffset = target->patternOffset;
			part.fromHitpoints = target->fromHitpoints;
			part.fromPitchSegments = target->fromPitchSegments;
			part.group = target->group;
			applyObjects(part.notes, partChange.notes, direction);
			applyObjects(part.controllers, partChange.controllers, direction);
			applyObjects(part.hiddenNotes, partChange.hiddenNotes, direction);
			applyObjects(part.hiddenControllers, partChange.hiddenControllers, direction);
		}
		for (const AutomationLaneChange& laneChange : change.automation)
		{
			const std::optional<AutomationLane>& target =
				direction == Direction::Redo ? laneChange.after : laneChange.before;
			if (!target)
			{
				project.automation.erase(laneChange.id);
				continue;
			}
			AutomationLane& lane = project.automation[laneChange.id];
			lane.id = target->id;
			lane.track = target->track;
			lane.bus = target->bus;
			lane.target = target->target;
			lane.read = target->read;
			lane.write = target->write;
			lane.suspendRead = target->suspendRead;
			lane.suspendWrite = target->suspendWrite;
			applyObjects(lane.points, laneChange.points, direction);
			applyObjects(lane.trim, laneChange.trim, direction);
		}
	}

	void History::record(HistoryStep step)
	{
		m_steps.erase(m_steps.begin() + static_cast<std::ptrdiff_t>(m_position), m_steps.end());
		step.id = ++m_lastId;
		m_steps.push_back(std::move(step));
		m_position = m_steps.size();
		trim();
	}

	const HistoryStep& History::undo()
	{
		GNUBASE_ASSERT(m_position > 0);
		HistoryStep& step = m_steps[--m_position];
		step.merge.clear(); // an undone gesture is over: after a redo, no transaction joins it again
		return step;
	}

	const HistoryStep& History::redo()
	{
		GNUBASE_ASSERT(m_position < m_steps.size());
		return m_steps[m_position++];
	}

	void History::removeLast()
	{
		GNUBASE_ASSERT(!m_steps.empty());
		GNUBASE_ASSERT(m_position == m_steps.size());
		m_steps.pop_back();
		m_position = m_steps.size();
	}

	void History::join(size_t first, std::optional<HistoryStep> step)
	{
		GNUBASE_ASSERT(first <= m_position);
		const auto begin = m_steps.begin() + static_cast<std::ptrdiff_t>(first);
		const auto end = m_steps.begin() + static_cast<std::ptrdiff_t>(m_position);
		if (step)
			step->id = first < m_position ? std::prev(end)->id : ++m_lastId;
		m_steps.erase(begin, end);
		m_position = first;
		if (step)
		{
			m_steps.insert(m_steps.begin() + static_cast<std::ptrdiff_t>(first), std::move(*step));
			++m_position;
		}
	}

	void History::clear()
	{
		m_steps.clear();
		m_position = 0;
	}

	void History::setMaxSteps(size_t maxSteps)
	{
		m_maxSteps = maxSteps;
		trim();
	}

	void History::trim()
	{
		if (m_maxSteps == 0 || m_steps.size() <= m_maxSteps)
			return;
		// Drop the oldest done steps first; steps that can be redone go only when nothing done is left.
		const size_t excess = m_steps.size() - m_maxSteps;
		const size_t dropped = std::min(excess, m_position);
		m_steps.erase(m_steps.begin(), m_steps.begin() + static_cast<std::ptrdiff_t>(dropped));
		m_position -= dropped;
		if (m_steps.size() > m_maxSteps)
			m_steps.resize(m_maxSteps);
	}

	bool mixerParameterChange(const ProjectChange& change)
	{
		// Anything but a channel, a slot or the busses changed: a track, an event or part, an automation lane, a
		// marker or another object, so no mixer parameter change.
		if (!change.tracks.empty() || !change.media.empty() || !change.clips.empty() || !change.poolFolders.empty() ||
			!change.audioEvents.empty() || !change.audioParts.empty() || !change.midiParts.empty() ||
			!change.markers.empty() || !change.videoEvents.empty() || !change.automation.empty() ||
			!change.linkGroups.empty() || !change.drumMaps.empty() || !change.articulationMaps.empty() ||
			!change.patterns.empty())
			return false;
		if (!change.channels.empty() || !change.slots.empty())
			return true; // volume, pan, routing, the pre section, EQ, the strip, sends and inserts
		if (change.settingsBefore && change.settingsAfter)
		{
			// A bus's fader changes the settings' busses and nothing else.
			ProjectSettings before = *change.settingsBefore;
			ProjectSettings after = *change.settingsAfter;
			before.busses.clear();
			after.busses.clear();
			before.cueMixes.clear();
			after.cueMixes.clear();
			return before == after;
		}
		return false;
	}

	ObjectId samplerChange(const ProjectChange& change)
	{
		if (change.channels.size() != 1 || change.settingsBefore || change.timeFormatBefore ||
			change.stepPositionBefore || !change.tracks.empty() || !change.slots.empty() ||
			!change.audioEvents.empty() || !change.audioParts.empty() || !change.midiParts.empty() ||
			!change.markers.empty() || !change.videoEvents.empty() || !change.automation.empty() ||
			!change.linkGroups.empty() || !change.drumMaps.empty() || !change.articulationMaps.empty() ||
			!change.patterns.empty())
			return 0;
		// Loading a sample into a project without a sampler pool folder adds the folder, which is no other change.
		for (const ObjectChange<PoolFolder>& each : change.poolFolders)
			if (each.before || !each.after)
				return 0;
		const ObjectChange<Channel>& each = change.channels.front();
		if (!each.before || !each.after || each.before->instrument != "sampler")
			return 0;
		// What the sampler panel sets: the sample, the settings, A or B. The fader, the routing and the rest are the
		// mixer's.
		Channel after = *each.after;
		after.sample = each.before->sample;
		after.instrumentParameters = each.before->instrumentParameters;
		after.settingsB = each.before->settingsB;
		after.otherParameters = each.before->otherParameters;
		return after == *each.before ? each.before->track : 0;
	}
}
