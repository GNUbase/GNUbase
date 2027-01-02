// SPDX-License-Identifier: GPL-3.0-or-later
// Track versions (#165, reference manual pp. 230-237). Like every command that changes the project, each is one undo
// step and changes nothing if it fails (ProjectModel::addEdit).
#include "engine/document/trackversions.h"

#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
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

		std::string idText(ObjectId id)
		{
			return std::to_string(id);
		}

		// The tracks of the parameters' tracks, each once, in their order; every one an audio, instrument or MIDI
		// track. Changes nothing: a track that has only its first version keeps storing none of its own, so that a
		// command that then leaves it alone leaves it as it was (firstVersion).
		std::vector<ObjectId> tracksOf(const Project& project, const Json& parameters)
		{
			std::vector<ObjectId> tracks;
			for (const Json& item : parameters.at("tracks"))
			{
				const auto id = item.get<ObjectId>();
				const auto found = project.trackById.find(id);
				require(found != project.trackById.end(), "no track " + idText(id));
				require(hasVersions(found->second.type), "track " + idText(id) + " has no versions");
				if (std::find(tracks.begin(), tracks.end(), id) == tracks.end())
					tracks.push_back(id);
			}
			return tracks;
		}

		// Gives the track its first version as a version of its own, for a command that changes its versions.
		void firstVersion(Track& track)
		{
			if (track.versions.empty())
				track.versions.emplace_back();
		}

		// Drops the first version again when it is all the track has and nothing about it changed: a track with only
		// v1 stores none of its own.
		void forgetFirstVersion(Track& track)
		{
			if (track.versions.size() == 1 && track.versions.front() == TrackVersion())
				track.versions.clear();
		}

		TrackVersion* versionOf(Track& track, int id)
		{
			const auto found = std::find_if(track.versions.begin(), track.versions.end(),
				[id](const TrackVersion& version) { return version.id == id; });
			return found != track.versions.end() ? &*found : nullptr;
		}

		// Whether the track has a version with the ID: one of its own, or the first one it doesn't store.
		bool hasVersion(const Track& track, int id)
		{
			if (track.versions.empty())
				return id == TrackVersion().id;
			return std::any_of(track.versions.begin(), track.versions.end(),
				[id](const TrackVersion& version) { return version.id == id; });
		}

		TrackVersion& active(Track& track)
		{
			return *versionOf(track, track.activeVersion);
		}

		// Moves the track's events and parts out of the project into its active version, which holds them while
		// another one is active. A MIDI or audio part whose shared copies all go with it stays one of them; one whose
		// group still has copies elsewhere stops being a copy of them, since only the parts that play are edited
		// together.
		void stash(Project& project, Track& track, CommandContext& context)
		{
			TrackVersion& version = active(track);
			// Takes out of objects those on the track, in id order, announcing each as kind.removed.
			const auto take = [&track, &context](auto& objects, auto& into, const char* kind, const char* key)
			{
				for (auto object = objects.begin(); object != objects.end();)
				{
					if (object->second.track != track.id)
					{
						++object;
						continue;
					}
					context.emit(std::string(kind) + ".removed", {{key, object->first}});
					into.push_back(std::move(object->second));
					object = objects.erase(object);
				}
			};
			take(project.audioEvents, version.audioEvents, "audioEvent", "event");
			take(project.audioParts, version.audioParts, "audioPart", "part");
			take(project.midiParts, version.midiParts, "midiPart", "part");
			// Whether a group has copies outside the version: in the project or in another version.
			const auto elsewhere = [&project, &version](ObjectId group, auto projectParts, auto versionParts)
			{
				const auto inGroup = [group](const auto& part) { return part.shared == group; };
				for (const auto& entry : project.*projectParts)
					if (inGroup(entry.second))
						return true;
				for (const auto& [trackId, other] : project.trackById)
					for (const TrackVersion& otherVersion : other.versions)
						if (&otherVersion != &version &&
							std::any_of(
								(otherVersion.*versionParts).begin(), (otherVersion.*versionParts).end(), inGroup))
							return true;
				return false;
			};
			for (MidiPart& part : version.midiParts)
				if (part.shared != 0 && elsewhere(part.shared, &Project::midiParts, &TrackVersion::midiParts))
					detach(project, part);
			// An audio part's copies elsewhere don't keep its events alike while it is stashed: it leaves their group.
			for (AudioPart& part : version.audioParts)
				if (part.shared != 0 && elsewhere(part.shared, &Project::audioParts, &TrackVersion::audioParts))
					part.shared = 0;
		}

		// Makes a version of the track active: its events and parts go into the project. The active one's must be
		// stashed or gone.
		void unstash(Project& project, Track& track, int id, CommandContext& context)
		{
			track.activeVersion = id;
			TrackVersion& version = active(track);
			for (AudioPart& part : version.audioParts)
			{
				context.emit("audioPart.added", {{"part", toJson(part)}});
				project.audioParts[part.id] = std::move(part);
			}
			for (AudioEvent& event : version.audioEvents)
			{
				context.emit("audioEvent.added", {{"event", toJson(event)}});
				project.audioEvents[event.id] = std::move(event);
			}
			for (MidiPart& part : version.midiParts)
			{
				context.emit("midiPart.added", {{"part", toJson(part)}});
				const ObjectId partId = part.id;
				project.midiParts[partId] = std::move(part);
			}
			version.audioEvents.clear();
			version.audioParts.clear();
			version.midiParts.clear();
		}

		// Whether an event or part lies in an audio part, whose lanes its lane is one of.
		bool inPart(const AudioEvent& event)
		{
			return event.part != 0;
		}
		template <typename Part> bool inPart(const Part& /*part*/)
		{
			return false;
		}

		// Calls use with each event and part of a version that lies on one of the track's lanes.
		template <typename Version, typename Use> void onLanesOf(Version& version, const Use& use)
		{
			for (auto& event : version.audioEvents)
				if (!inPart(event))
					use(event);
			for (auto& part : version.audioParts)
				use(part);
			for (auto& part : version.midiParts)
				use(part);
		}

		template <typename T> void append(std::vector<T>& to, std::vector<T> from)
		{
			to.insert(to.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end()));
		}

		void changed(const Project& project, ObjectId track, CommandContext& context)
		{
			context.emit("track.changed", {{"track", toJson(project.trackById.at(track))}});
		}

		Json versionsResult(const Project& project, const std::vector<ObjectId>& tracks)
		{
			Json result = Json::array();
			for (const ObjectId id : tracks)
				result.push_back(toJson(project.trackById.at(id)));
			return {{"tracks", std::move(result)}};
		}

		// New Version and Duplicate Version: a new version, active, with one ID on every track.
		Json addVersions(Project& project, CommandContext& context, bool duplicate)
		{
			const std::vector<ObjectId> tracks = tracksOf(project, context.parameters());
			const int id = newVersionId(project);
			for (const ObjectId trackId : tracks)
			{
				Track& track = project.trackById.at(trackId);
				firstVersion(track);
				TrackVersion version;
				version.id = id;
				version.name = context.parameters().value("name", newVersionName(track));
				stash(project, track, context);
				if (duplicate)
				{
					TrackVersion copy = copyVersion(project, active(track), trackId);
					version.audioEvents = std::move(copy.audioEvents);
					version.audioParts = std::move(copy.audioParts);
					version.midiParts = std::move(copy.midiParts);
				}
				track.versions.push_back(std::move(version));
				unstash(project, track, id, context);
				changed(project, trackId, context);
			}
			return versionsResult(project, tracks);
		}

		Json renameVersions(Project& project, CommandContext& context)
		{
			const std::string name = context.parameters().at("name").get<std::string>();
			const std::vector<ObjectId> tracks = tracksOf(project, context.parameters());
			for (const ObjectId id : tracks)
			{
				Track& track = project.trackById.at(id);
				firstVersion(track);
				active(track).name = name;
				forgetFirstVersion(track); // the first version's own name leaves the track as it was
				changed(project, id, context);
			}
			return versionsResult(project, tracks);
		}

		// Delete Version: the active version goes with its events and parts, and the one before it becomes active (the
		// next one for the first). Tracks with only one version keep it.
		Json removeVersions(Project& project, CommandContext& context)
		{
			std::vector<ObjectId> removed;
			for (const ObjectId id : tracksOf(project, context.parameters()))
			{
				Track& track = project.trackById.at(id);
				if (track.versions.size() < 2)
					continue;
				stash(project, track, context); // into the version that goes
				const auto place = std::find_if(track.versions.begin(), track.versions.end(),
					[&track](const TrackVersion& version) { return version.id == track.activeVersion; });
				const auto next = track.versions.erase(place);
				const int nextId = (next == track.versions.begin() ? *next : *std::prev(next)).id;
				unstash(project, track, nextId, context);
				forgetFirstVersion(track); // back to the first version only
				removed.push_back(id);
				changed(project, id, context);
			}
			require(!removed.empty(), "no track has a version to delete: each has only one");
			return versionsResult(project, removed);
		}

		// Activates the version with an ID on those of the tracks that have one.
		Json activateVersions(Project& project, CommandContext& context)
		{
			const int id = context.parameters().at("version").get<int>();
			std::vector<ObjectId> activated;
			for (const ObjectId trackId : tracksOf(project, context.parameters()))
			{
				Track& track = project.trackById.at(trackId);
				if (!hasVersion(track, id))
					continue;
				activated.push_back(trackId);
				if (track.activeVersion == id)
					continue;
				stash(project, track, context);
				unstash(project, track, id, context);
				changed(project, trackId, context);
			}
			require(!activated.empty(), "none of the tracks has a version with ID " + std::to_string(id));
			return versionsResult(project, activated);
		}

		Json assignCommonId(Project& project, CommandContext& context)
		{
			const std::vector<ObjectId> tracks = tracksOf(project, context.parameters());
			const int id = newVersionId(project);
			for (const ObjectId trackId : tracks)
			{
				Track& track = project.trackById.at(trackId);
				firstVersion(track);
				active(track).id = id;
				track.activeVersion = id;
				changed(project, trackId, context);
			}
			return versionsResult(project, tracks);
		}

		// Create Lanes from Versions (p. 237): a new version, active, with a copy of what every version of a track has,
		// each on lanes of its own from the first version down. The active version's takes are in front, so that an
		// audio track plays what it did; MIDI parts are muted.
		Json lanesFromVersions(Project& project, CommandContext& context)
		{
			const int id = newVersionId(project);
			std::vector<ObjectId> made;
			for (const ObjectId trackId : tracksOf(project, context.parameters()))
			{
				Track& track = project.trackById.at(trackId);
				if (track.versions.size() < 2)
					continue;
				const int playing = track.activeVersion;
				stash(project, track, context);
				TrackVersion lanes;
				lanes.id = id;
				lanes.name = "Lanes from Version";
				std::vector<std::pair<const TrackVersion*, int>> versions; // with the first of its lanes
				std::vector<int> solo; // the active version's soloed lanes, where they go
				int next = 0;
				for (const TrackVersion& version : track.versions)
				{
					int last = -1;
					onLanesOf(version, [&last](const auto& item) { last = std::max(last, item.lane); });
					versions.emplace_back(&version, next);
					if (version.id == playing)
						for (const int lane : track.soloLanes)
							if (lane <= last) // one past its last lane doesn't count, and would on the next version's
								solo.push_back(next + lane);
					next += last + 1;
				}
				require(next <= g_lastLane + 1, track.name + "'s versions have too many lanes for one version");
				track.soloLanes = std::move(solo);
				// Copied last, its takes come in front.
				std::stable_partition(versions.begin(), versions.end(),
					[playing](const auto& version) { return version.first->id != playing; });
				for (const auto& [version, first] : versions)
				{
					TrackVersion copy = copyVersion(project, *version, trackId);
					onLanesOf(copy,
						[lane = first](auto& item)
						{
							item.lane += lane;
							item.group = 0; // or takes that were in one group in two versions would be edited together
						});
					for (MidiPart& part : copy.midiParts)
						part.mute = true;
					append(lanes.audioEvents, std::move(copy.audioEvents));
					append(lanes.audioParts, std::move(copy.audioParts));
					append(lanes.midiParts, std::move(copy.midiParts));
				}
				track.versions.push_back(std::move(lanes));
				unstash(project, track, id, context);
				changed(project, trackId, context);
				made.push_back(trackId);
			}
			require(!made.empty(), "each of the tracks has only one version");
			return versionsResult(project, made);
		}

		// A copy of what lies on one of a track's lanes, alone on the first lane. MIDI parts that are muted because a
		// take on another lane plays over them (event.toFront) play in it.
		TrackVersion versionOfLane(Project& project, ObjectId track, int lane)
		{
			TrackVersion version;
			for (const auto& [id, event] : project.audioEvents)
				if (event.track == track)
				{
					const auto part = project.audioParts.find(event.part);
					if ((part == project.audioParts.end() ? event.lane : part->second.lane) == lane)
						version.audioEvents.push_back(event);
				}
			for (const auto& [id, part] : project.audioParts)
				if (part.track == track && part.lane == lane)
					version.audioParts.push_back(part);
			const auto at = [&project](const time::Position& position)
			{ return time::toSamples(position, project.tempo, project.sampleRate); };
			const auto end = [&at](const MidiPart& part)
			{ return at({part.position.base, part.position.value + part.length}); };
			for (const auto& [id, part] : project.midiParts)
				if (part.track == track && part.lane == lane)
				{
					version.midiParts.push_back(part);
					for (const auto& [otherId, other] : project.midiParts)
						if (other.track == track && other.lane != lane && !other.mute &&
							at(other.position) < end(part) && at(part.position) < end(other))
							version.midiParts.back().mute = false;
				}
			TrackVersion copy = copyVersion(project, version, track);
			onLanesOf(copy, [](auto& item) { item.lane = 0; });
			return copy;
		}

		// Create Versions from Lanes (p. 237): a new version for each lane, beside the active one, which keeps them.
		Json versionsFromLanes(Project& project, CommandContext& context)
		{
			std::map<ObjectId, std::set<int>> chosen;
			for (const Json& each : context.parameters().value("lanes", Json::array()))
				chosen[each.at("track").get<ObjectId>()].insert(each.at("lane").get<int>());
			const int firstId = newVersionId(project);
			std::vector<ObjectId> made;
			for (const ObjectId trackId : tracksOf(project, context.parameters()))
			{
				std::set<int> lanes;
				const auto use = [trackId, &lanes](const auto& items)
				{
					for (const auto& [id, item] : items)
						if (item.track == trackId && !inPart(item))
							lanes.insert(item.lane);
				};
				use(project.audioEvents);
				use(project.audioParts);
				use(project.midiParts);
				if (const auto named = chosen.find(trackId); named != chosen.end())
				{
					for (const int lane : named->second)
						require(lanes.count(lane) != 0,
							"lane " + std::to_string(lane) + " of track " + idText(trackId) + " is empty");
					lanes = named->second;
				}
				else if (lanes.size() < 2)
				{
					continue;
				}
				Track& track = project.trackById.at(trackId);
				firstVersion(track);
				int id = firstId;
				for (const int lane : lanes)
				{
					TrackVersion version = versionOfLane(project, trackId, lane);
					version.id = id++;
					version.name = newVersionName(track);
					track.versions.push_back(std::move(version));
				}
				changed(project, trackId, context);
				made.push_back(trackId);
			}
			require(!made.empty(), "the tracks have events and parts on one lane at most");
			return versionsResult(project, made);
		}

		// The part's notes and controllers with new ids, the same new id for the same old one, so that the shared
		// copies of a group keep sharing them; renumber gives a part ids no other part has.
		void renumberShared(Project& project, MidiPart& part, std::map<ObjectId, ObjectId>& noteIds,
			std::map<ObjectId, ObjectId>& controllerIds)
		{
			for (auto* notes : {&part.notes, &part.hiddenNotes})
			{
				std::map<ObjectId, Note> renumbered;
				for (auto& [id, note] : *notes)
				{
					const auto found = noteIds.find(id);
					note.id =
						found != noteIds.end() ? found->second : noteIds.emplace(id, project.newId()).first->second;
					renumbered[note.id] = note;
				}
				*notes = std::move(renumbered);
			}
			for (auto* controllers : {&part.controllers, &part.hiddenControllers})
			{
				std::map<ObjectId, Controller> renumbered;
				for (auto& [id, controller] : *controllers)
				{
					const auto found = controllerIds.find(id);
					controller.id = found != controllerIds.end()
						? found->second
						: controllerIds.emplace(id, project.newId()).first->second;
					if (controller.quantizeOrigin)
					{
						const auto note = noteIds.find(controller.quantizeOrigin->note);
						if (note != noteIds.end())
							controller.quantizeOrigin->note = note->second;
						else
							controller.quantizeOrigin.reset();
					}
					renumbered[controller.id] = std::move(controller);
				}
				*controllers = std::move(renumbered);
			}
		}
	}

	int newVersionId(const Project& project)
	{
		int highest = 1; // every track's first version
		for (const auto& [id, track] : project.trackById)
			for (const TrackVersion& version : track.versions)
				highest = std::max(highest, version.id);
		return highest + 1;
	}

	std::string newVersionName(const Track& track)
	{
		const auto taken = [&track](const std::string& name)
		{
			return std::any_of(track.versions.begin(), track.versions.end(),
				[&name](const TrackVersion& version) { return version.name == name; });
		};
		for (size_t number = track.versions.size() + 1;; ++number)
			if (const std::string name = "v" + std::to_string(number); !taken(name))
				return name;
	}

	TrackVersion copyVersion(
		Project& project, const TrackVersion& version, ObjectId track, const std::map<ObjectId, ObjectId>& patterns)
	{
		TrackVersion copy;
		copy.id = version.id;
		copy.name = version.name;
		// A version's shared copies get a group of their own: two versions never play together, so a group across
		// them is none, and the first switch would take the copies apart anyway.
		std::map<ObjectId, ObjectId> groups; // a copied group -> the copy's own
		const auto groupOf = [&project, &groups](ObjectId shared)
		{
			if (shared != 0 && groups.find(shared) == groups.end())
				groups[shared] = project.newId();
			return shared == 0 ? 0 : groups.at(shared);
		};
		std::map<ObjectId, ObjectId> parts;
		for (AudioPart part : version.audioParts)
		{
			part.track = track;
			part.shared = groupOf(part.shared);
			parts[part.id] = project.newId();
			part.id = parts.at(part.id);
			copy.audioParts.push_back(std::move(part));
		}
		// New ids in stack order keep it, with every copy ordered by its id.
		std::vector<AudioEvent> events = version.audioEvents;
		std::stable_sort(events.begin(), events.end(),
			[](const AudioEvent& a, const AudioEvent& b) { return stackKey(a) < stackKey(b); });
		std::map<ObjectId, ObjectId> ids;
		for (const AudioEvent& event : events)
			ids[event.id] = project.newId();
		for (AudioEvent& event : events)
		{
			event.id = ids.at(event.id);
			event.track = track;
			event.front = 0;
			remapCopiedEvent(event, ids);
			const auto part = parts.find(event.part);
			event.part = part == parts.end() ? 0 : part->second;
		}
		copy.audioEvents = std::move(events);
		// The copies of a MIDI group keep sharing their notes and controllers, with each other and with nothing else.
		std::map<ObjectId, std::map<ObjectId, ObjectId>> notes; // per new group: the ids its copies share
		std::map<ObjectId, std::map<ObjectId, ObjectId>> controllers;
		for (MidiPart part : version.midiParts)
		{
			part.id = project.newId();
			part.track = track;
			if (const auto pattern = patterns.find(part.pattern); pattern != patterns.end())
				part.pattern = pattern->second;
			if (part.shared == 0)
			{
				renumber(project, part);
			}
			else
			{
				part.shared = groupOf(part.shared);
				renumberShared(project, part, notes[part.shared], controllers[part.shared]);
			}
			copy.midiParts.push_back(std::move(part));
		}
		return copy;
	}

	void registerTrackVersionCommands(ProjectModel& model, Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json tracksSchema = {{"type", "array"}, {"items", idSchema}, {"minItems", 1}};
		const Json nameSchema = {{"type", "string"}, {"minLength", 1}};
		const auto schema = [](Json properties, std::vector<std::string> required)
		{
			return Json{{"type", "object"}, {"properties", std::move(properties)}, {"required", std::move(required)},
				{"additionalProperties", false}};
		};
		const Json result = schema({{"tracks", {{"type", "array"}, {"items", {{"type", "object"}}}}}}, {"tracks"});
		const std::string tracks =
			"tracks: audio, instrument and MIDI tracks; each has its first version, v1 with ID 1, until it gets more "
			"(versions and activeVersion in project.get). ";
		const std::string returns = " Returns the tracks with their versions; emits track.changed for each, and the "
									"events of the events and parts that come and go.";

		model.addEdit(engine,
			{"trackVersion.add", 1,
				"New Version (reference manual p. 232): gives each of the tracks a new, empty version and activates "
				"it; the events and parts of the version that was active stay with it. The new versions share a new "
				"ID; each is named vN (N one more than the track's number of versions, or the next number none of its "
				"versions' names has) unless name is given. " +
					tracks + returns,
				schema({{"tracks", tracksSchema}, {"name", nameSchema}}, {"tracks"}), result, false},
			"New Version",
			[](Project& project, CommandContext& context) { return addVersions(project, context, false); });
		model.addEdit(engine,
			{"trackVersion.duplicate", 1,
				"Duplicate Version (p. 234): gives each of the tracks a new version with a copy of the active one's "
				"events and parts, named and with an ID as trackVersion.add gives them, and activates it. " +
					tracks + returns,
				schema({{"tracks", tracksSchema}, {"name", nameSchema}}, {"tracks"}), result, false},
			"Duplicate Version",
			[](Project& project, CommandContext& context) { return addVersions(project, context, true); });
		model.addEdit(engine,
			{"trackVersion.set", 1,
				"Rename Version (p. 236): names the active version of each of the tracks. " + tracks + returns,
				schema({{"tracks", tracksSchema}, {"name", nameSchema}}, {"tracks", "name"}), result, false},
			"Rename Version", renameVersions);
		model.addEdit(engine,
			{"trackVersion.remove", 1,
				"Delete Version (p. 235): deletes the active version of each of the tracks that have more than one, "
				"with its events and parts, and activates the version before it (the next one for the first). Fails "
				"if every track has only one version. " +
					tracks +
					" Returns the tracks that lost a version, with their versions; emits track.changed for "
					"each, and the events of the events and parts that come and go.",
				schema({{"tracks", tracksSchema}}, {"tracks"}), result, false},
			"Delete Version", removeVersions);
		model.addEdit(engine,
			{"trackVersion.activate", 1,
				"Activates the version with the ID version on each of the tracks that has one (pp. 233-234): its "
				"events and parts play and show, while those of the version that was active stay with that one. Fails "
				"if none of the tracks has such a version. " +
					tracks +
					" Returns the tracks with such a version, with their versions; emits track.changed for each that "
					"changed, and the events of the events and parts that come and go.",
				schema({{"tracks", tracksSchema}, {"version", {{"type", "integer"}, {"minimum", 1}}}},
					{"tracks", "version"}),
				result, false},
			"Activate Version", activateVersions);
		model.addEdit(engine,
			{"trackVersion.assignCommonId", 1,
				"Assign Common Version ID (p. 233): gives the active versions of the tracks a new ID they share, so "
				"that trackVersion.activate activates them together. " +
					tracks + returns,
				schema({{"tracks", tracksSchema}}, {"tracks"}), result, false},
			"Assign Common Version ID", assignCommonId);
		model.addEdit(engine,
			{"trackVersion.toLanes", 1,
				"Create Lanes from Versions (p. 237): gives each of the tracks that have more than one version a new "
				"one named Lanes from Version, with a copy of what every version has, each version on lanes of its own "
				"in the versions' order, and activates it; the other versions stay. On an audio track the takes of the "
				"version that was active are in front (event.toFront), and its soloed lanes stay soloed; MIDI parts "
				"are muted until one is brought to the front. An empty version gets no lane. Fails if every track has "
				"only "
				"one version. " +
					tracks + returns,
				schema({{"tracks", tracksSchema}}, {"tracks"}), result, false},
			"Create Lanes from Versions", lanesFromVersions);
		const Json laneSchema =
			schema({{"track", idSchema}, {"lane", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_lastLane}}}},
				{"track", "lane"});
		model.addEdit(engine,
			{"trackVersion.fromLanes", 1,
				"Create Versions from Lanes (p. 237): gives each of the tracks a new version for each of its lanes "
				"with "
				"events or parts, with a copy of them on its first lane, named as trackVersion.add names them. lanes "
				"converts only those lanes of the tracks it names; of the others, every lane, unless only one is used. "
				"The active version stays active and keeps its lanes. Crossfades between lanes are discarded, and MIDI "
				"parts that are muted because another lane's play over them are unmuted in their version. The tracks' "
				"first new versions share an ID, and so do the second ones and so on. Fails if no track gets a "
				"version. " +
					tracks + returns,
				schema({{"tracks", tracksSchema}, {"lanes", {{"type", "array"}, {"items", laneSchema}}}}, {"tracks"}),
				result, false},
			"Create Versions from Lanes", versionsFromLanes);
	}
}
