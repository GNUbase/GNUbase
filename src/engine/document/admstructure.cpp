// SPDX-License-Identifier: GPL-3.0-or-later
// The ADM object structure (#189, docs/features/object-audio.md, reference manual pp. 837-838, 848-853): beds and
// objects with their names, source tracks, object groups and IDs.
#include "engine/document/admstructure.h"

#include "engine/document/projectmodel.h"
#include "engine/engine.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr size_t g_maxAdmObjects = 128; // reference manual p. 837
		constexpr int g_maxAdmObjectId = 128;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		bool sourceType(TrackType type)
		{
			return type == TrackType::Audio || type == TrackType::Instrument || type == TrackType::Group ||
				type == TrackType::RackInstrument;
		}

		// Whether track is an audio, group or instrument track with a channel (reference manual p. 838).
		bool usableSource(const Project& project, ObjectId track)
		{
			const auto found = project.trackById.find(track);
			if (found == project.trackById.end() || !sourceType(found->second.type) || found->second.channel == 0)
				return false;
			const auto channel = project.channels.find(found->second.channel);
			return channel != project.channels.end() && channel->second.format != ChannelFormat::None;
		}

		ObjectId sourceTrack(const Project& project, ObjectId track)
		{
			if (track == 0 || !usableSource(project, track))
				return 0;
			return track;
		}

		int lowestFreeObjectId(const AdmStructure& structure)
		{
			std::set<int> used;
			for (const AdmObject& object : structure.objects)
				used.insert(object.objectId);
			for (int id = 1; id <= g_maxAdmObjectId; ++id)
				if (used.count(id) == 0)
					return id;
			return 0;
		}

		int requireFreeObjectId(const AdmStructure& structure)
		{
			const int id = lowestFreeObjectId(structure);
			require(id != 0, "there is no free object ID from 1 to " + std::to_string(g_maxAdmObjectId));
			return id;
		}

		std::string defaultObjectName(const std::vector<AdmObject>& objects)
		{
			size_t count = 0;
			for (const AdmObject& object : objects)
				if (!object.bed)
					++count;
			for (size_t number = count + 1;; ++number)
			{
				const std::string name = "Object " + std::to_string(number);
				const bool taken = std::any_of(
					objects.begin(), objects.end(), [&name](const AdmObject& object) { return object.name == name; });
				if (!taken)
					return name;
			}
		}

		void requireGroup(const AdmStructure& structure, const std::string& group)
		{
			require(group.empty() ||
					std::find(structure.groups.begin(), structure.groups.end(), group) != structure.groups.end(),
				"there is no object group " + group);
		}

		void requireObjectId(const AdmStructure& structure, int id, ObjectId except)
		{
			require(id >= 1 && id <= g_maxAdmObjectId,
				"an object ID is from 1 to " + std::to_string(g_maxAdmObjectId) + ", not " + std::to_string(id));
			const bool taken = std::any_of(structure.objects.begin(), structure.objects.end(),
				[&id, except](const AdmObject& object) { return object.id != except && object.objectId == id; });
			require(!taken, "object ID " + std::to_string(id) + " is used by another audio object");
		}

		bool usesTrack(const AdmStructure& structure, ObjectId track, ObjectId except)
		{
			return std::any_of(structure.objects.begin(), structure.objects.end(),
				[track, except](const AdmObject& object) { return object.id != except && object.track == track; });
		}

		ObjectId requireSourceTrack(
			const Project& project, const AdmStructure& structure, ObjectId track, ObjectId except)
		{
			if (track == 0)
				return 0;
			require(project.trackById.count(track) != 0, "no track " + std::to_string(track));
			require(usableSource(project, track),
				"track " + std::to_string(track) + " is no audio, group or instrument track");
			require(!usesTrack(structure, track, except),
				"track " + std::to_string(track) + " is already the source of another audio object");
			return track;
		}

		AdmObject* findObject(AdmStructure& structure, ObjectId id)
		{
			const auto found = std::find_if(structure.objects.begin(), structure.objects.end(),
				[id](const AdmObject& object) { return object.id == id; });
			require(found != structure.objects.end(), "no ADM object " + std::to_string(id));
			return &*found;
		}

		std::vector<ObjectId> objectIds(const AdmStructure& structure, const Json& json, const char* key)
		{
			const auto ids = json.at(key).get<std::vector<ObjectId>>();
			std::set<ObjectId> seen;
			for (const ObjectId id : ids)
			{
				require(seen.insert(id).second, "lists ADM object " + std::to_string(id) + " twice");
				require(std::any_of(structure.objects.begin(), structure.objects.end(),
							[id](const AdmObject& object) { return object.id == id; }),
					"no ADM object " + std::to_string(id));
			}
			return ids;
		}

		size_t objectCount(const AdmStructure& structure)
		{
			return static_cast<size_t>(std::count_if(structure.objects.begin(), structure.objects.end(),
				[](const AdmObject& object) { return !object.bed; }));
		}

		Json resultOf(const Project& project)
		{
			return admStructureJson(project);
		}

		Json finish(Project& project, CommandContext& context, const AdmStructure& before)
		{
			Json result = resultOf(project);
			if (project.adm == before)
			{
				context.markUnchanged();
				return result;
			}
			context.emit("adm.changed", result);
			return result;
		}
	}

	Json toJson(const AdmStructure& structure)
	{
		Json objects = Json::array();
		for (const AdmObject& object : structure.objects)
			objects.push_back({{"id", object.id}, {"bed", object.bed}, {"name", object.name}, {"track", object.track},
				{"group", object.group}, {"objectId", object.objectId}});
		return {{"objects", std::move(objects)}, {"groups", structure.groups}};
	}

	Json admStructureJson(const Project& project)
	{
		AdmStructure structure = project.adm;
		// A source track that is gone (as after an undo that didn't restore it, in a hand-edited project) is none.
		for (AdmObject& object : structure.objects)
			object.track = sourceTrack(project, object.track);
		return toJson(structure);
	}

	AdmStructure admStructureFromJson(const Json& json, const Project& project, std::vector<std::string>* warnings)
	{
		AdmStructure structure;
		if (!json.is_object())
		{
			if (warnings != nullptr)
				warnings->emplace_back("the ADM object structure was dropped: it is no object");
			return structure;
		}
		if (json.contains("groups"))
		{
			structure.groups.clear();
			if (!json.at("groups").is_array())
			{
				if (warnings != nullptr)
					warnings->emplace_back("the ADM object groups were dropped: groups is no array");
			}
			else
			{
				std::set<std::string> seen;
				for (const Json& item : json.at("groups"))
				{
					if (!item.is_string() || item.get<std::string>().empty() ||
						!seen.insert(item.get<std::string>()).second)
					{
						if (warnings != nullptr)
							warnings->emplace_back(
								"an ADM object group was dropped: groups have unique, non-empty names");
						continue;
					}
					structure.groups.emplace_back(item.get<std::string>());
				}
			}
		}
		struct Staged
		{
			AdmObject object;
			int wantedId = 0;
		};
		std::vector<Staged> staged;
		std::set<ObjectId> entries;
		std::set<ObjectId> tracks;
		bool bed = false;
		for (const Json& item : json.value("objects", Json::array()))
		{
			if (!item.is_object() || !item.contains("id") || !item.at("id").is_number_integer() ||
				item.at("id").get<ObjectId>() == 0)
			{
				if (warnings != nullptr)
					warnings->emplace_back("an ADM object was dropped: it has no usable id");
				continue;
			}
			Staged entry;
			entry.object.id = item.at("id").get<ObjectId>();
			if (!entries.insert(entry.object.id).second)
			{
				if (warnings != nullptr)
					warnings->emplace_back(
						"ADM object " + std::to_string(entry.object.id) + " was dropped: its id is used twice");
				continue;
			}
			entry.object.bed = item.value("bed", false);
			if (entry.object.bed && bed)
			{
				if (warnings != nullptr)
					warnings->emplace_back("ADM object " + std::to_string(entry.object.id) +
						" was dropped: the project already has a bed");
				continue;
			}
			bed = bed || entry.object.bed;
			if (item.contains("name") && item.at("name").is_string() && !item.at("name").get<std::string>().empty())
			{
				entry.object.name = item.at("name").get<std::string>();
			}
			else
			{
				std::vector<AdmObject> existing;
				existing.reserve(staged.size());
				for (const Staged& each : staged)
					existing.push_back(each.object);
				entry.object.name = entry.object.bed ? "Bed" : defaultObjectName(existing);
			}
			const ObjectId track =
				item.contains("track") && item.at("track").is_number_integer() ? item.at("track").get<ObjectId>() : 0;
			if (track != 0 && project.trackById.count(track) != 0 && usableSource(project, track) &&
				tracks.insert(track).second)
			{
				entry.object.track = track;
			}
			else if (track != 0)
			{
				if (warnings != nullptr)
					warnings->emplace_back(
						"ADM object " + entry.object.name + " lost its source track " + std::to_string(track));
			}
			if (item.contains("group") && item.at("group").is_string())
			{
				entry.object.group = item.at("group").get<std::string>();
				if (!entry.object.group.empty() &&
					std::find(structure.groups.begin(), structure.groups.end(), entry.object.group) ==
						structure.groups.end())
				{
					if (warnings != nullptr)
						warnings->emplace_back(
							"ADM object " + entry.object.name + " lost its group " + entry.object.group);
					entry.object.group.clear();
				}
			}
			if (item.contains("objectId") && item.at("objectId").is_number_integer())
				entry.wantedId = item.at("objectId").get<int>();
			staged.push_back(std::move(entry));
		}
		std::set<int> ids;
		for (Staged& entry : staged)
			if (entry.wantedId >= 1 && entry.wantedId <= g_maxAdmObjectId && ids.insert(entry.wantedId).second)
				entry.object.objectId = entry.wantedId;
		structure.objects.clear();
		for (Staged& entry : staged)
		{
			if (entry.object.objectId == 0)
			{
				int free = 1;
				while (free <= g_maxAdmObjectId && ids.count(free) != 0)
					++free;
				if (free > g_maxAdmObjectId)
				{
					if (warnings != nullptr)
						warnings->emplace_back("ADM object " + entry.object.name +
							" was dropped: there is no free object ID from 1 to " + std::to_string(g_maxAdmObjectId));
					continue;
				}
				entry.object.objectId = free;
				ids.insert(free);
				if (warnings != nullptr)
					warnings->emplace_back(
						"ADM object " + entry.object.name + " got object ID " + std::to_string(free));
			}
			structure.objects.push_back(std::move(entry.object));
		}
		if (objectCount(structure) > g_maxAdmObjects)
		{
			structure.objects.erase(std::remove_if(structure.objects.begin(), structure.objects.end(),
										[&](const AdmObject& object)
										{
											const bool drop = !object.bed && objectCount(structure) > g_maxAdmObjects;
											if (warnings != nullptr && drop)
												warnings->emplace_back("ADM object " + object.name +
													" was dropped: a project has at most " +
													std::to_string(g_maxAdmObjects) + " audio objects");
											return drop;
										}),
				structure.objects.end());
		}
		return structure;
	}

	bool admTracksRemoved(Project& project, const std::vector<ObjectId>& tracks)
	{
		bool changed = false;
		for (AdmObject& object : project.adm.objects)
			if (object.track != 0 && std::find(tracks.begin(), tracks.end(), object.track) != tracks.end())
			{
				object.track = 0;
				changed = true;
			}
		return changed;
	}

	void registerAdmCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json objectIdSchema = {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxAdmObjectId}};
		const Json trackSchema = {{"type", "integer"}, {"minimum", 0}};
		const Json nameSchema = {{"type", "string"}};
		const Json idsSchema = {{"type", "array"}, {"items", integer}, {"minItems", 1}};
		const Json objectSchema = {{"type", "object"},
			{"properties",
				{{"id", integer}, {"bed", {{"type", "boolean"}}}, {"name", {{"type", "string"}}},
					{"track", trackSchema}, {"group", {{"type", "string"}}}, {"objectId", objectIdSchema}}},
			{"required", {"id", "bed", "name", "track", "group", "objectId"}}, {"additionalProperties", false}};
		const Json resultSchema = {{"type", "object"},
			{"properties",
				{{"objects", {{"type", "array"}, {"items", objectSchema}}},
					{"groups", {{"type", "array"}, {"items", {{"type", "string"}}}}}}},
			{"required", {"objects", "groups"}}};
		const Json empty = {{"type", "object"}, {"additionalProperties", false}};

		model.addEdit(engine,
			{"adm.get", 1,
				"The ADM object structure (reference manual pp. 837-838, 848-853): objects lists the bed and the audio "
				"objects in the order they were added, each with id (the item's id in the project), bed (true for the "
				"bed), name, track (its source track, an audio, group or instrument track, or 0 for none), group (one "
				"of groups, or empty for none) and objectId (the ID a renderer uses, from 1 to 128, unique in the "
				"structure). groups are the object groups available, by default Dialog, Music, Effects and Narration.",
				empty, resultSchema, true},
			"", [](Project& project, CommandContext&) { return admStructureJson(project); });

		model.addEdit(engine,
			{"adm.addObjects", 1,
				"Adds audio objects to the ADM object structure (reference manual p. 849). count is how many, 1 to "
				"128 by default 1. Each is named Object N and gets the lowest free object ID, from 1 to 128; a project "
				"has at most 128 audio objects (p. 837). Emits adm.changed with the structure.",
				{{"type", "object"},
					{"properties", {{"count", {{"type", "integer"}, {"minimum", 1}, {"maximum", 128}}}}},
					{"additionalProperties", false}},
				resultSchema, false},
			"Add ADM objects",
			[](Project& project, CommandContext& context)
			{
				const AdmStructure before = project.adm;
				const auto count = static_cast<size_t>(context.parameters().value("count", int64_t{1}));
				require(count >= 1, "count must be at least 1");
				require(objectCount(project.adm) + count <= g_maxAdmObjects,
					"a project has at most " + std::to_string(g_maxAdmObjects) + " audio objects");
				for (size_t i = 0; i < count; ++i)
				{
					AdmObject object;
					object.id = project.newId();
					object.name = defaultObjectName(project.adm.objects);
					object.objectId = requireFreeObjectId(project.adm);
					project.adm.objects.push_back(std::move(object));
				}
				return finish(project, context, before);
			});

		model.addEdit(engine,
			{"adm.addBed", 1,
				"Adds the bed to the ADM object structure (reference manual pp. 839, 849): a project has one. name "
				"defaults to Bed; track is its source track, an audio, group or instrument track, or 0 for none; "
				"objectId is the ID a renderer uses, from 1 to 128, the lowest free one by default. group assigns it "
				"to one of the object groups, by default none. Emits adm.changed with the structure.",
				{{"type", "object"},
					{"properties",
						{{"name", nameSchema}, {"track", trackSchema}, {"group", {{"type", "string"}}},
							{"objectId", objectIdSchema}}},
					{"additionalProperties", false}},
				resultSchema, false},
			"Add ADM bed",
			[](Project& project, CommandContext& context)
			{
				const AdmStructure before = project.adm;
				require(std::none_of(project.adm.objects.begin(), project.adm.objects.end(),
							[](const AdmObject& object) { return object.bed; }),
					"the project already has a bed");
				AdmObject object;
				object.id = project.newId();
				object.bed = true;
				object.name = context.parameters().value("name", std::string("Bed"));
				require(!object.name.empty(), "a name must not be empty");
				object.track = requireSourceTrack(
					project, project.adm, context.parameters().value("track", ObjectId{0}), object.id);
				object.group = context.parameters().value("group", std::string());
				requireGroup(project.adm, object.group);
				object.objectId = context.parameters().contains("objectId")
					? context.parameters().at("objectId").get<int>()
					: requireFreeObjectId(project.adm);
				requireObjectId(project.adm, object.objectId, object.id);
				project.adm.objects.push_back(std::move(object));
				return finish(project, context, before);
			});

		model.addEdit(engine,
			{"adm.set", 1,
				"Changes an item of the ADM object structure (reference manual pp. 848-849). object is the item's id "
				"in the project. name renames it; track makes an audio, group or instrument track its source and 0 "
				"removes the source (no two items have the same source track); group assigns it to one of the object "
				"groups and an empty string removes the group; objectId sets the ID a renderer uses, from 1 to 128, "
				"unique in the structure. What isn't given stays. Emits adm.changed with the structure.",
				{{"type", "object"},
					{"properties",
						{{"object", integer}, {"name", nameSchema}, {"track", trackSchema},
							{"group", {{"type", "string"}}}, {"objectId", objectIdSchema}}},
					{"required", {"object"}}, {"additionalProperties", false}},
				resultSchema, false},
			"Change ADM object",
			[](Project& project, CommandContext& context)
			{
				const AdmStructure before = project.adm;
				const Json& parameters = context.parameters();
				AdmObject& object = *findObject(project.adm, parameters.at("object").get<ObjectId>());
				if (parameters.contains("name"))
				{
					const std::string name = parameters.at("name").get<std::string>();
					require(!name.empty(), "a name must not be empty");
					object.name = name;
				}
				if (parameters.contains("track"))
					object.track =
						requireSourceTrack(project, project.adm, parameters.at("track").get<ObjectId>(), object.id);
				if (parameters.contains("group"))
				{
					const std::string group = parameters.at("group").get<std::string>();
					requireGroup(project.adm, group);
					object.group = group;
				}
				if (parameters.contains("objectId"))
				{
					const int id = parameters.at("objectId").get<int>();
					requireObjectId(project.adm, id, object.id);
					object.objectId = id;
				}
				return finish(project, context, before);
			});

		model.addEdit(engine,
			{"adm.remove", 1,
				"Removes items from the ADM object structure (reference manual p. 849): objects are their ids in the "
				"project. Their object IDs become free again. Emits adm.changed with the structure.",
				{{"type", "object"}, {"properties", {{"objects", idsSchema}}}, {"required", {"objects"}},
					{"additionalProperties", false}},
				resultSchema, false},
			"Remove ADM objects",
			[](Project& project, CommandContext& context)
			{
				const AdmStructure before = project.adm;
				const std::vector<ObjectId> ids = objectIds(project.adm, context.parameters(), "objects");
				project.adm.objects.erase(std::remove_if(project.adm.objects.begin(), project.adm.objects.end(),
											  [&ids](const AdmObject& object)
											  { return std::find(ids.begin(), ids.end(), object.id) != ids.end(); }),
					project.adm.objects.end());
				return finish(project, context, before);
			});

		model.addEdit(engine,
			{"adm.createFromTracks", 1,
				"Adds an audio object to the ADM object structure for each track in tracks (reference manual pp. 841, "
				"849), with the track as its source and its name, and the lowest free object IDs. Each track must be "
				"an audio, group or instrument track that is not a source track yet; a project has at most 128 audio "
				"objects. Emits adm.changed with the structure.",
				{{"type", "object"}, {"properties", {{"tracks", idsSchema}}}, {"required", {"tracks"}},
					{"additionalProperties", false}},
				resultSchema, false},
			"Create ADM objects from tracks",
			[](Project& project, CommandContext& context)
			{
				const AdmStructure before = project.adm;
				const auto tracks = context.parameters().at("tracks").get<std::vector<ObjectId>>();
				std::set<ObjectId> seen;
				for (const ObjectId track : tracks)
					require(seen.insert(track).second, "lists track " + std::to_string(track) + " twice");
				for (const ObjectId track : tracks)
				{
					require(project.trackById.count(track) != 0, "no track " + std::to_string(track));
					require(usableSource(project, track),
						"track " + std::to_string(track) + " is no audio, group or instrument track");
					require(!usesTrack(project.adm, track, 0),
						"track " + std::to_string(track) + " is already the source of another audio object");
				}
				require(objectCount(project.adm) + tracks.size() <= g_maxAdmObjects,
					"a project has at most " + std::to_string(g_maxAdmObjects) + " audio objects");
				for (const ObjectId track : tracks)
				{
					AdmObject object;
					object.id = project.newId();
					object.name = project.trackById.at(track).name;
					object.track = track;
					object.objectId = requireFreeObjectId(project.adm);
					project.adm.objects.push_back(std::move(object));
				}
				return finish(project, context, before);
			});

		model.addEdit(engine,
			{"adm.applySourceTrackName", 1,
				"Applies the name of the source track as the name of each item in objects (the items' ids in the "
				"project; reference manual p. 849). Items without a source track keep their names. Emits adm.changed "
				"with the structure.",
				{{"type", "object"}, {"properties", {{"objects", idsSchema}}}, {"required", {"objects"}},
					{"additionalProperties", false}},
				resultSchema, false},
			"Apply source track names",
			[](Project& project, CommandContext& context)
			{
				const AdmStructure before = project.adm;
				for (const ObjectId id : objectIds(project.adm, context.parameters(), "objects"))
				{
					AdmObject& object = *findObject(project.adm, id);
					if (object.track != 0)
						object.name = project.trackById.at(object.track).name;
				}
				return finish(project, context, before);
			});

		model.addEdit(engine,
			{"adm.setGroups", 1,
				"Replaces the object groups available in the ADM object structure (reference manual p. 852): groups "
				"are unique non-empty names. Items assigned to a group that isn't in the new list lose their group. "
				"Emits adm.changed with the structure.",
				{{"type", "object"}, {"properties", {{"groups", {{"type", "array"}, {"items", {{"type", "string"}}}}}}},
					{"required", {"groups"}}, {"additionalProperties", false}},
				resultSchema, false},
			"Set ADM object groups",
			[](Project& project, CommandContext& context)
			{
				const AdmStructure before = project.adm;
				std::vector<std::string> groups;
				std::set<std::string> seen;
				for (const Json& item : context.parameters().at("groups"))
				{
					const std::string name = item.get<std::string>();
					require(!name.empty(), "a group name must not be empty");
					require(seen.insert(name).second, "lists group " + name + " twice");
					groups.push_back(name);
				}
				project.adm.groups = std::move(groups);
				for (AdmObject& object : project.adm.objects)
					if (!object.group.empty() &&
						std::find(project.adm.groups.begin(), project.adm.groups.end(), object.group) ==
							project.adm.groups.end())
						object.group.clear();
				return finish(project, context, before);
			});
	}
}
