// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/trackvisibility.h"

#include "engine/document/mixerviews.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr std::array<const char*, 5> g_syncs = {"", "window1", "window2", "window3", "window4"};

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// The ids that are tracks of the project.
		std::vector<ObjectId> existing(const Project& project, std::vector<ObjectId> ids)
		{
			ids.erase(std::remove_if(
						  ids.begin(), ids.end(), [&project](ObjectId id) { return project.trackById.count(id) == 0; }),
				ids.end());
			return ids;
		}

		// Track ids from the parameters, sorted and once each; throws for an id that is no track.
		std::vector<ObjectId> tracksFrom(const Project& project, const Json& json)
		{
			auto ids = json.get<std::vector<ObjectId>>();
			for (const ObjectId id : ids)
				require(project.trackById.count(id) != 0, "no track " + std::to_string(id) + " in the project");
			std::sort(ids.begin(), ids.end());
			ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
			return ids;
		}

		// Track type names from the parameters, sorted and once each; throws for a name that is no track type.
		std::vector<std::string> typesFrom(const Json& json)
		{
			auto types = json.get<std::vector<std::string>>();
			for (const std::string& type : types)
				require(trackTypeFromName(type).has_value(), "no track type " + type);
			std::sort(types.begin(), types.end());
			types.erase(std::unique(types.begin(), types.end()), types.end());
			return types;
		}

		// The ids with the tracks inside the folders among them, nested too, sorted and once each: a hidden folder
		// hides them all in the track list, and the mixers that follow hide their channels with it (#906).
		std::vector<ObjectId> withInside(const Project& project, std::vector<ObjectId> ids)
		{
			const std::set<ObjectId> given(ids.begin(), ids.end());
			std::vector<ObjectId> pending(given.begin(), given.end());
			std::set<ObjectId> all = given;
			while (!pending.empty())
			{
				const ObjectId id = pending.back();
				pending.pop_back();
				const auto track = project.trackById.find(id);
				if (track == project.trackById.end())
					continue;
				for (const ObjectId child : track->second.children)
					if (all.insert(child).second)
						pending.push_back(child);
			}
			return {all.begin(), all.end()};
		}

		// The ids without the tracks that a folder among them brings in, sorted and once each: those hide with the
		// folder where the lists are read (withInside) and leave with it, when they leave the folder (#1533). The ids
		// of keep stay, hidden on their own before the folder was.
		std::vector<ObjectId> withoutInside(
			const Project& project, const std::vector<ObjectId>& ids, const std::vector<ObjectId>& keep = {})
		{
			const std::set<ObjectId> all(ids.begin(), ids.end());
			std::vector<ObjectId> result;
			for (const ObjectId id : all)
			{
				bool inside = false;
				for (auto track = project.trackById.find(id); !inside && track != project.trackById.end();
					track = project.trackById.find(track->second.parent))
					inside = all.count(track->second.parent) != 0;
				if (!inside || std::find(keep.begin(), keep.end(), id) != keep.end())
					result.push_back(id);
			}
			return result;
		}

		const VisibilityConfiguration* active(const TrackVisibility& visibility)
		{
			for (const VisibilityConfiguration& configuration : visibility.configurations)
				if (configuration.name == visibility.configuration)
					return &configuration;
			return nullptr;
		}

		// trackVisibilityJson for the visibility with the project's tracks.
		Json visibilityJson(const Project& project, TrackVisibility visibility)
		{
			visibility.hidden = existing(project, withInside(project, visibility.hidden));
			for (VisibilityConfiguration& configuration : visibility.configurations)
				configuration.hidden = existing(project, withInside(project, configuration.hidden));
			const VisibilityConfiguration* configuration = active(visibility);
			Json json = toJson(visibility);
			json["modified"] = configuration != nullptr && configuration->hidden != visibility.hidden;
			return json;
		}
	}

	Json trackVisibilityJson(const Project& project)
	{
		return visibilityJson(project, project.trackVisibility);
	}

	std::vector<ObjectId> hiddenTracks(const Project& project)
	{
		return existing(project, withInside(project, project.trackVisibility.hidden));
	}

	// Undo Visibility Change keeps the last 10 changes of the tracks (reference manual pp. 456-457).
	void recordTrackVisibility(Project& project, const TrackVisibility& before)
	{
		constexpr size_t visibilitySteps = 10;
		auto& [undone, redone] = project.trackVisibilityHistory;
		undone.push_back(before);
		if (undone.size() > visibilitySteps)
			undone.erase(undone.begin());
		redone.clear();
	}

	namespace
	{
		// Gives the mixers that follow the track visibility their state: a track's channel is hidden there while
		// the track is. Busses keep theirs. Each change is a visibility change of that mixer, for Undo Visibility
		// Change (#542). Returns the mixers whose view changed.
		std::vector<std::string> syncMixerViews(Project& project)
		{
			const std::vector<ObjectId> hiddenIds = hiddenTracks(project);
			const std::set<ObjectId> tracks(hiddenIds.begin(), hiddenIds.end());
			std::vector<std::string> changed;
			for (const std::string& mixer : {std::string("lower"), project.trackVisibility.sync})
			{
				if (mixer.empty())
					continue;
				// A mixer without a view yet gets one only for channels to hide, so a load adds none to the project.
				const auto view = project.mixers.find(mixer);
				const std::vector<ObjectId> before =
					view != project.mixers.end() ? view->second.hidden : std::vector<ObjectId>();
				std::vector<ObjectId> hidden;
				for (const ObjectId id : before)
					if (project.channels.count(id) == 0)
						hidden.push_back(id);
				for (const auto& [id, channel] : project.channels)
					if (tracks.count(channel.track) != 0)
						hidden.push_back(id);
				std::sort(hidden.begin(), hidden.end());
				if (hidden == before)
					continue;
				MixerView& changedView = project.mixers[mixer];
				recordMixerView(project, mixer, changedView);
				changedView.hidden = std::move(hidden);
				changed.push_back(mixer);
				// The windows linked to the synced one take its change too, so that they keep the same channels.
				for (const std::string& linked : shareLinkedView(project, mixer))
					changed.push_back(linked);
			}
			return changed;
		}

		// syncMixerViews with mixer.changed for each view that changed. For silent, the view changes without it:
		// mixer.set, which called followMixer, emits the view itself right after (#906). Returns whether any mixer
		// changed.
		bool syncMixers(Project& project, CommandContext& context, const std::string& silent = {})
		{
			bool changed = false;
			for (const std::string& mixer : syncMixerViews(project))
				if (mixer != silent)
				{
					context.emit("mixer.changed", mixerViewJson(project, mixer));
					changed = true;
				}
			return changed;
		}

		// The tracks with audio events, audio parts, MIDI parts, video events or markers that play in [from, to), in
		// project samples, and the folders around them: what Show Tracks with Data shows (reference manual pp. 67-68).
		// A folder shows with the tracks inside it that have data, since a hidden folder hides them. The tracks that
		// hold the project's own events — the chord, tempo, signature, transpose and arranger ones — count as without
		// data: every track follows them, and counting them would hide them whenever the range holds none of their
		// events.
		std::set<ObjectId> tracksWithData(const Project& project, time::Samples from, time::Samples to)
		{
			std::set<ObjectId> found;
			const auto add = [&](ObjectId track, time::Samples start, time::Samples end)
			{
				if (start < to && end > from)
					found.insert(track);
			};
			const auto samples = [&project](const time::Position& position)
			{ return time::toSamples(position, project.tempo, project.sampleRate); };
			for (const auto& [id, event] : project.audioEvents)
			{
				const EventSpan span = eventSpan(project, event);
				add(event.track, span.start, span.end);
			}
			for (const auto& [id, part] : project.audioParts)
				add(part.track, samples(part.position),
					samples({part.position.base, part.position.value + part.length}));
			for (const auto& [id, part] : project.midiParts)
				add(part.track, samples(part.position),
					samples({part.position.base, part.position.value + part.length}));
			for (const auto& [id, event] : project.videoEvents)
				add(event.track, samples(event.position), samples(event.end));
			// A position marker has the same position and end: it counts as one sample long, so that the cursor or a
			// locator exactly on it finds it, as a jump to a marker leaves the cursor on it.
			for (const auto& [id, marker] : project.markers)
			{
				const time::Samples start = samples(marker.position);
				add(marker.track, start, std::max(samples(marker.end), start + 1));
			}
			std::set<ObjectId> all = found;
			for (const ObjectId track : found)
				for (auto up = project.trackById.find(track); up != project.trackById.end();
					up = project.trackById.find(up->second.parent))
					all.insert(up->second.parent); // 0 is no track, which the readers leave out
			return all;
		}

		// trackVisibility.set's tail: the mixers that follow take the visibility, and the change is announced once.
		// A visibility the project has already changes nothing, which would count the project as modified (#1258).
		Json announce(Project& project, const Json& before, CommandContext& context)
		{
			const bool mixersChanged = syncMixers(project, context);
			Json result = trackVisibilityJson(project);
			if (toJson(project.trackVisibility) == before && !mixersChanged)
			{
				context.markUnchanged();
				return result;
			}
			context.emit("trackVisibility.changed", result);
			return result;
		}

		// Whether a visibility change that is kept for Undo Visibility Change changes what the track list shows:
		// the hidden tracks and the track type filter. The configurations and the sync are settings of their own.
		bool changesWhatShows(const TrackVisibility& before, const TrackVisibility& after)
		{
			return before.hidden != after.hidden || before.hiddenTypes != after.hiddenTypes;
		}

		// Undo or Redo Visibility Change of the tracks: the visibility goes back to the one before the last change,
		// or forward to the one it last undid. Nothing changes when there is none.
		ProjectModel::Handler visibilityStep(bool redo)
		{
			return [redo](Project& project, CommandContext& context)
			{
				auto& [undone, redone] = project.trackVisibilityHistory;
				std::vector<TrackVisibility>& from = redo ? redone : undone;
				if (from.empty())
				{
					context.markUnchanged(); // nothing to undo or redo (#1258)
					return trackVisibilityJson(project);
				}
				TrackVisibility& visibility = project.trackVisibility;
				const TrackVisibility before = visibility;
				const Json previous = toJson(before);
				(redo ? undone : redone).push_back(before);
				// Only what it shows goes back: the configurations and the sync stay, as the mixers' zoom does.
				visibility.hidden = from.back().hidden;
				visibility.hiddenTypes = from.back().hiddenTypes;
				from.pop_back();
				return announce(project, previous, context);
			};
		}
	}

	Json trackLayoutJson(const Project& project)
	{
		TrackLayout layout;
		for (const auto& [track, height] : project.trackLayout.heights)
			if (project.trackById.count(track) != 0 || isBus(project, track))
				layout.heights[track] = height;
		layout.laneHeights = project.trackLayout.laneHeights;
		layout.folded = existing(project, project.trackLayout.folded);
		return toJson(layout, project);
	}

	void followMixer(Project& project, const std::string& mixer, CommandContext& context)
	{
		TrackVisibility& visibility = project.trackVisibility;
		if (mixer != "lower" && mixer != visibility.sync)
			return;
		const std::vector<ObjectId>& channels = project.mixers[mixer].hidden;
		const auto shows = [&channels](ObjectId channel)
		{ return std::find(channels.begin(), channels.end(), channel) == channels.end(); };
		const std::vector<ObjectId> before = withInside(project, visibility.hidden);
		std::set<ObjectId> hidden(before.begin(), before.end());
		// A hidden track whose channel shows again shows with the tracks inside it: those of a folder whose group
		// channel shows again, though their channels are still hidden in the mixer, as the folder hid them (#1366).
		std::vector<ObjectId> shown;
		for (const auto& [id, channel] : project.channels)
			if (shows(id) && hidden.count(channel.track) != 0)
				shown.push_back(channel.track);
		shown = withInside(project, std::move(shown));
		for (const auto& [id, channel] : project.channels)
			if (!shows(id) && !std::binary_search(shown.begin(), shown.end(), channel.track))
				hidden.insert(channel.track);
			else
				hidden.erase(channel.track);
		for (const ObjectId id : shown)
			hidden.erase(id);
		const std::vector<ObjectId> tracks = withInside(project, {hidden.begin(), hidden.end()});
		visibility.hidden = withoutInside(project, tracks, visibility.hidden);
		if (tracks != before)
			context.emit("trackVisibility.changed", trackVisibilityJson(project));
		// Also without a change of the tracks: a channel of a track inside a folder that is hidden still shows in
		// the mixer the change came from, which the tracks hide again (#906). mixer.set emits the view itself.
		syncMixers(project, context, mixer);
	}

	void followTrackFolders(Project& project, CommandContext& context, const Project& before)
	{
		// With the visibility the edit left: the commands that change it announce that themselves (#1539). Once: a
		// trackVisibility.set in a transaction after the track edit announced it already (#1622).
		if (Json now = trackVisibilityJson(project); now != visibilityJson(before, project.trackVisibility))
		{
			context.discardEvents("trackVisibility.changed");
			context.emit("trackVisibility.changed", std::move(now));
		}
		syncMixers(project, context);
	}

	void followTrackFolders(Project& project, CommandContext& context, const Json& before)
	{
		if (Json now = trackVisibilityJson(project); now != before)
			context.emit("trackVisibility.changed", std::move(now));
		syncMixers(project, context);
	}

	// A command that changed the layout emits trackLayout.changed once with what it left.
	void followTrackLayout(Project& project, CommandContext& context, const Project& before)
	{
		Json now = trackLayoutJson(project);
		context.discardEvents("trackLayout.changed");
		if (now != trackLayoutJson(before))
			context.emit("trackLayout.changed", std::move(now));
	}

	void sanitizeTrackVisibility(Project& project)
	{
		TrackVisibility& visibility = project.trackVisibility;
		// An unknown sync would make syncMixers a mixer view of its own, which the project would then save (#906).
		if (std::find(g_syncs.begin(), g_syncs.end(), visibility.sync) == g_syncs.end())
			visibility.sync.clear();
		std::vector<VisibilityConfiguration> configurations;
		std::set<std::string> names;
		for (VisibilityConfiguration& configuration : visibility.configurations)
			if (!configuration.name.empty() && names.insert(configuration.name).second)
			{
				configuration.hidden = existing(project, std::move(configuration.hidden));
				configurations.push_back(std::move(configuration));
			}
		visibility.configurations = std::move(configurations);
		if (active(visibility) == nullptr)
			visibility.configuration.clear();
		visibility.hidden = existing(project, std::move(visibility.hidden));
		// A track type the build doesn't know, or the same one twice, would hide nothing or all of it: dropped
		// here, as trackVisibility.set refuses it.
		std::vector<std::string> types;
		for (const std::string& type : visibility.hiddenTypes)
			if (trackTypeFromName(type).has_value() && std::find(types.begin(), types.end(), type) == types.end())
				types.push_back(type);
		std::sort(types.begin(), types.end());
		visibility.hiddenTypes = std::move(types);
		// The mixers that follow hide the channels of the tracks inside the hidden folders, as after
		// trackVisibility.set (#1366). The project's load announces the whole project, its mixer views too.
		syncMixerViews(project);
		project.mixerHistory.clear();        // a loaded project has no visibility changes to undo
		project.trackVisibilityHistory = {}; // nor have the tracks any
	}

	void registerTrackVisibilityCommands(ProjectModel& model, Engine& engine)
	{
		const Json idsSchema = {{"type", "array"}, {"items", {{"type", "integer"}}}};
		const Json typesSchema = {{"type", "array"}, {"items", {{"type", "string"}}}};
		const Json syncSchema = {
			{"type", "string"}, {"enum", std::vector<std::string>(g_syncs.begin(), g_syncs.end())}};
		const Json configurationsSchema = {{"type", "array"},
			{"items",
				{{"type", "object"}, {"properties", {{"name", {{"type", "string"}}}, {"hidden", idsSchema}}},
					{"required", {"name", "hidden"}}, {"additionalProperties", false}}}};
		const Json resultSchema = {{"type", "object"},
			{"properties",
				{{"hidden", idsSchema}, {"sync", syncSchema}, {"configurations", configurationsSchema},
					{"configuration", {{"type", "string"}}}, {"modified", {{"type", "boolean"}}},
					{"hiddenTypes", typesSchema}}},
			{"required", {"hidden", "sync", "configurations", "configuration", "modified", "hiddenTypes"}}};
		const std::string text =
			"hidden: the tracks (by id) the project window's track list and event display don't show; the tracks "
			"inside a folder in it hide with it, nested ones too, also those that join it later, and are in the list "
			"while "
			"they are in the folder: one that leaves the folder leaves the list too, unless it was hidden on its own. "
			"sync: the mixer window (window1 "
			"to window4) whose channel visibility follows the tracks', and back (Sync Visibility of Project and "
			"Mixer), or empty; the lower zone's mixer always follows, so a hidden track's channel is hidden in it, "
			"and a channel hidden there hides its track. "
			"configurations: the track visibility configurations, each a name and its hidden tracks, folders the same "
			"way; "
			"configuration: "
			"the active one's name, or empty; modified: whether the hidden tracks differ from the active "
			"configuration's. Tracks that are gone are left out. "
			"hiddenTypes: the track types the track list hides (Set Track Type Filter), sorted, as track.add names "
			"them, e.g. audio, midi or marker; a filter of its own, which no configuration holds and which the "
			"mixers that follow the tracks don't take.";

		engine.registerCommand(
			{"trackVisibility.get", 1, "What the project window hides (reference manual pp. 58, 80-82). " + text,
				{{"type", "object"}, {"additionalProperties", false}}, resultSchema, true},
			[&model](CommandContext&) { return trackVisibilityJson(model.project()); });

		model.addEdit(engine,
			{"trackVisibility.set", 1,
				"Changes what the project window hides; what isn't given stays. " + text +
					" configurations replaces the list; names are unique and not empty. Without the active one in it, "
					"none is active; the one new name in such a list is its rename and takes the tracks the active one "
					"hides on their own inside its folders. configuration makes one active and, without hidden, hides "
					"its tracks. hiddenTypes replaces the track types the track list hides, refused for a name that "
					"is no track type. configurationPosition makes the configuration at that position, counted from "
					"1, active as configuration with its name does, and is refused when there is none. Undo "
					"Visibility Change keeps the changes of the hidden tracks and of the track types. A setting, "
					"not an undo step, saved with the project. Emits trackVisibility.changed, "
					"and mixer.changed for the mixers that follow. The visibility the project has already changes "
					"nothing: no event, and the project doesn't count as modified.",
				{{"type", "object"},
					{"properties",
						{{"hidden", idsSchema}, {"sync", syncSchema}, {"configurations", configurationsSchema},
							{"configuration", {{"type", "string"}}}, {"hiddenTypes", typesSchema},
							{"configurationPosition", {{"type", "integer"}, {"minimum", 1}}}}},
					{"additionalProperties", false}},
				resultSchema, false},
			"Change track visibility",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				TrackVisibility& visibility = project.trackVisibility;
				const TrackVisibility visibilityBefore = visibility;
				const Json before = toJson(visibilityBefore);
				if (parameters.contains("configurations"))
				{
					std::vector<VisibilityConfiguration> configurations;
					std::set<std::string> names;
					const Json& items = parameters.at("configurations");
					const std::vector<ObjectId> current = hiddenTracks(project);
					const std::vector<ObjectId> none;
					const VisibilityConfiguration* const wasActive = active(visibility);
					const auto isOld = [&visibility](const Json& item)
					{
						return std::any_of(visibility.configurations.begin(), visibility.configurations.end(),
							[&item](const VisibilityConfiguration& old) { return item.at("name") == old.name; });
					};
					// The one new name that replaces the active one is its rename; of several, none is (#1694).
					const bool renamed = wasActive != nullptr &&
						std::none_of(items.begin(), items.end(),
							[&visibility](const Json& item) { return item.at("name") == visibility.configuration; }) &&
						std::count_if(
							items.begin(), items.end(), [&isOld](const Json& item) { return !isOld(item); }) == 1;
					// Only Update Configuration, which keeps the active one active, gives it the stored form of hidden:
					// Add Configuration sends it too, unchanged, while it makes the new one active (#1694).
					const bool update = !parameters.contains("configuration") ||
						parameters.at("configuration") == visibility.configuration;
					for (const Json& item : items)
					{
						const auto name = item.at("name").get<std::string>();
						require(!name.empty(), "a configuration needs a name");
						require(names.insert(name).second, "two configurations are named " + name);
						const auto old = std::find_if(visibility.configurations.begin(),
							visibility.configurations.end(), [&name](const VisibilityConfiguration& configuration)
							{ return configuration.name == name; });
						// The tracks hidden on their own inside its folders, which stay when they leave them (#1533):
						// the configuration's of the name, or the active one's that Rename Configuration renamed; a
						// new one with the tracks hidden now, as Add Configuration sends it, and the active one that
						// Update Configuration sends take the visibility's (#1622).
						const VisibilityConfiguration* from = renamed ? wasActive : nullptr;
						if (old != visibility.configurations.end())
							from = &*old;
						const std::vector<ObjectId> ids = tracksFrom(project, item.at("hidden"));
						const std::vector<ObjectId>* keep = from != nullptr ? &from->hidden : &none;
						if (ids == current && (from == nullptr || (from == wasActive && name == from->name && update)))
							keep = &visibility.hidden;
						configurations.push_back({name, withoutInside(project, ids, *keep)});
					}
					visibility.configurations = std::move(configurations);
					if (active(visibility) == nullptr)
						visibility.configuration.clear();
				}
				// The configuration to make active: by name, or by its position in the list, which the key commands
				// for the first eight configurations send (reference manual pp. 455-457).
				std::optional<std::string> chosen;
				if (parameters.contains("configuration"))
					chosen = parameters.at("configuration").get<std::string>();
				if (parameters.contains("configurationPosition"))
				{
					const auto position = parameters.at("configurationPosition").get<int>();
					require(position >= 1 && position <= static_cast<int>(visibility.configurations.size()),
						"there is no visibility configuration at position " + std::to_string(position));
					const std::string& name = visibility.configurations[static_cast<size_t>(position) - 1].name;
					if (chosen.has_value() && *chosen != name)
						throw CommandError("the configuration at position " + std::to_string(position) + " is " + name +
							", not " + *chosen);
					chosen = name;
				}
				if (chosen.has_value())
				{
					visibility.configuration = *chosen;
					const auto configuration = std::find_if(visibility.configurations.begin(),
						visibility.configurations.end(), [&visibility](const VisibilityConfiguration& item)
						{ return item.name == visibility.configuration; });
					require(visibility.configuration.empty() || configuration != visibility.configurations.end(),
						"no configuration " + visibility.configuration);
					// With the ids of removed tracks, which an undo brings back (#1475).
					if (configuration != visibility.configurations.end() && !parameters.contains("hidden"))
						visibility.hidden = configuration->hidden;
				}
				if (parameters.contains("hidden"))
					visibility.hidden =
						withoutInside(project, tracksFrom(project, parameters.at("hidden")), visibility.hidden);
				if (parameters.contains("hiddenTypes"))
					visibility.hiddenTypes = typesFrom(parameters.at("hiddenTypes"));
				if (parameters.contains("sync"))
					visibility.sync = parameters.at("sync").get<std::string>();
				// Undo Visibility Change keeps the tracks' last changes, not the configurations' settings.
				if (changesWhatShows(visibilityBefore, visibility))
					recordTrackVisibility(project, visibilityBefore);
				return announce(project, before, context);
			});

		for (const bool redo : {false, true})
			model.addEdit(engine,
				{redo ? "trackVisibility.redoVisibility" : "trackVisibility.undoVisibility", 1,
					redo ? "Redo Visibility Change (reference manual p. 457): the track list goes forward to the "
						   "visibility that trackVisibility.undoVisibility last went back from, until a new one "
						   "comes. Only what it shows goes back, the hidden tracks and the track type filter; the "
						   "configurations and the sync stay. Returns the visibility, unchanged when there is none, "
						   "and emits trackVisibility.changed, and mixer.changed for the mixers that follow. With "
						   "nothing to undo or redo, the project doesn't count as modified and no event goes out."
						 : "Undo Visibility Change (reference manual p. 457): the track list goes back to the "
						   "visibility before its last visibility change (trackVisibility.set changing the hidden "
						   "tracks or the track types, trackVisibility.showTracksWithData, or a configuration "
						   "applied), up to 10 changes back; the mixers that follow have their own. Not kept in the "
						   "file. Returns the visibility, unchanged when there is none, and emits "
						   "trackVisibility.changed.",
					{{"type", "object"}, {"additionalProperties", false}}, resultSchema, false},
				redo ? "Redo visibility change" : "Undo visibility change", visibilityStep(redo));

		// Show Tracks with Data (reference manual pp. 67-68): the track visibility agent that hides the tracks
		// without events or parts.
		model.addEdit(engine,
			{"trackVisibility.showTracksWithData", 1,
				"Show Tracks with Data (reference manual pp. 67-68): a track visibility agent that makes the track "
				"list show only the tracks with audio events, audio parts, MIDI parts, video events or markers, and "
				"the folders around them, and hides the other tracks. range: all (default), cursor (the events, parts "
				"or markers at the project cursor) or locators (those between the left and right locators). Tracks of "
				"other kinds, such as chord, tempo, signature, transpose or arranger tracks, hold the project's own "
				"events rather than their own and hide too. A visibility change as trackVisibility.set "
				"makes one, for Undo Visibility Change; emits trackVisibility.changed, and mixer.changed for the "
				"mixers that follow. A visibility the project has already changes nothing: no event, and the project "
				"doesn't count as modified.",
				{{"type", "object"},
					{"properties", {{"range", {{"type", "string"}, {"enum", {"all", "cursor", "locators"}}}}}},
					{"additionalProperties", false}},
				resultSchema, false},
			"Change track visibility",
			[](Project& project, CommandContext& context)
			{
				const std::string range = context.parameters().value("range", "all");
				time::Samples from = std::numeric_limits<time::Samples>::min();
				time::Samples to = std::numeric_limits<time::Samples>::max();
				if (range != "all")
				{
					const Json transport = context.call("transport.get");
					if (range == "cursor")
					{
						from = transport.at("position").get<time::Samples>();
						to = from + 1;
					}
					else
					{
						from = std::min(
							transport.at("left").get<time::Samples>(), transport.at("right").get<time::Samples>());
						to = std::max(
							transport.at("left").get<time::Samples>(), transport.at("right").get<time::Samples>());
					}
				}
				const TrackVisibility& visibility = project.trackVisibility;
				const TrackVisibility before = visibility;
				const Json previous = toJson(before);
				const std::set<ObjectId> withData = tracksWithData(project, from, to);
				std::vector<ObjectId> hidden;
				for (const auto& [id, track] : project.trackById)
					if (withData.count(id) == 0)
						hidden.push_back(id);
				project.trackVisibility.hidden = withoutInside(project, hidden);
				if (changesWhatShows(before, project.trackVisibility))
					recordTrackVisibility(project, before);
				return announce(project, previous, context);
			});
	}

	void registerTrackLayoutCommands(ProjectModel& model, Engine& engine)
	{
		const Json heightsSchema = {{"type", "array"},
			{"items",
				{{"type", "object"},
					{"properties",
						{{"track", {{"type", "integer"}}},
							{"height",
								{{"type", "number"}, {"minimum", g_minTrackHeight}, {"maximum", g_maxTrackHeight}}}}},
					{"required", {"track", "height"}}, {"additionalProperties", false}}}};
		Json laneHeightsSchema = heightsSchema;
		laneHeightsSchema["items"]["properties"]["lane"] = {
			{"type", "integer"}, {"minimum", 0}, {"maximum", g_lastLane}};
		laneHeightsSchema["items"]["required"] = {"track", "lane", "height"};
		const Json foldedSchema = {{"type", "array"}, {"items", {{"type", "integer"}}}};
		const Json properties = {
			{"heights", heightsSchema}, {"laneHeights", laneHeightsSchema}, {"folded", foldedSchema}};
		const Json resultSchema = {{"type", "object"}, {"properties", properties}, {"required", {"heights", "folded"}}};
		const std::string text =
			"heights: the tracks' heights in the track list and event display, in dp before vertical zoom (20 to 400), "
			"by track id, sorted, and by bus id those of the rows of input and output busses; tracks without one are "
			"40 dp high. laneHeights: the heights that lanes of audio, instrument and MIDI tracks have of their own "
			"(reference manual p. 227), by track and lane, left out without any; the other lanes are as high as their "
			"track, and a height goes with its lane when the lanes are reordered (track.moveLanes). folded: the folded "
			"folder tracks, sorted, whose "
			"tracks the track list and event display don't show. Tracks that are gone are left out.";

		engine.registerCommand(
			{"trackLayout.get", 1,
				"The track list's track and lane heights and folded folders (reference manual pp. 217, 225, 227). " +
					text,
				{{"type", "object"}, {"additionalProperties", false}}, resultSchema, true},
			[&model](CommandContext&) { return trackLayoutJson(model.project()); });

		model.addEdit(engine,
			{"trackLayout.set", 1,
				"Changes the track list's track and lane heights and folded folders; what isn't given stays. " + text +
					" heights and laneHeights set the given tracks' and lanes' heights, the others keep theirs; folded "
					"replaces the folded "
					"folders among the tracks that are there, keeping the fold states of removed tracks for undo. "
					"Settings, not an undo step, saved with the project. Emits trackLayout.changed when the layout "
					"changes, also when a track with a height or fold state is removed, as undo and redo do when one "
					"comes back or goes. Values the project has already change nothing: no event, and the project "
					"doesn't count as modified.",
				{{"type", "object"}, {"properties", properties}, {"additionalProperties", false}}, resultSchema, false},
			"Change track layout",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				TrackLayout& layout = project.trackLayout;
				const TrackLayout before = layout;
				if (parameters.contains("heights"))
					for (const Json& item : parameters.at("heights"))
					{
						const auto track = item.at("track").get<ObjectId>();
						require(project.trackById.count(track) != 0 || isBus(project, track),
							"no track " + std::to_string(track) + " in the project");
						layout.heights[track] = item.at("height").get<double>();
					}
				if (parameters.contains("laneHeights"))
					for (const Json& item : parameters.at("laneHeights"))
					{
						const auto id = item.at("track").get<ObjectId>();
						const auto track = project.trackById.find(id);
						require(track != project.trackById.end(), "no track " + std::to_string(id) + " in the project");
						require(hasLanes(track->second.type), "track " + std::to_string(id) + " has no lanes");
						layout.laneHeights[id][laneKey(track->second, item.at("lane").get<int>())] =
							item.at("height").get<double>();
					}
				if (parameters.contains("folded"))
				{
					std::vector<ObjectId> folded = tracksFrom(project, parameters.at("folded"));
					for (const ObjectId id : folded)
						require(project.trackById.at(id).type == TrackType::Folder,
							"track " + std::to_string(id) + " is not a folder");
					// Folded replaces the folded folders among the tracks that are there, keeping the fold states of
					// removed tracks for undo (#1258).
					for (const ObjectId id : before.folded)
						if (project.trackById.count(id) == 0)
							folded.push_back(id);
					std::sort(folded.begin(), folded.end());
					folded.erase(std::unique(folded.begin(), folded.end()), folded.end());
					layout.folded = std::move(folded);
				}
				Json result = trackLayoutJson(project);
				// The layout the project has already is no change, which would count the project as modified (#1131).
				if (layout == before)
				{
					context.markUnchanged();
					return result;
				}
				context.emit("trackLayout.changed", result);
				return result;
			});
	}
}
