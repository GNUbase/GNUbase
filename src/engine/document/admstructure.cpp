// SPDX-License-Identifier: GPL-3.0-or-later
// The ADM object structure (#189, docs/features/object-audio.md, reference manual pp. 837-838, 848-853): beds and
// objects with their names, source tracks, object groups and IDs.
#include "engine/document/admstructure.h"

#include "engine/document/projectmodel.h"
#include "engine/engine.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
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
		constexpr double g_minTrim = -12.0; // dB
		constexpr double g_maxTrim = 0.0;
		constexpr double g_minBalance = -1.0;
		constexpr double g_maxBalance = 1.0;
		constexpr const char* g_stereoModes[] = {"loro", "ltrt"};
		constexpr const char* g_surround51Modes[] = {"direct", "surround"};
		constexpr const char* g_downmixNames[] = {
			"stereoDirect", "surround51Stereo", "surround512", "surround514", "surround71"};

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

		// The renderer inputs an item's source takes in adm.export: the bed one per speaker of the format its channel
		// outputs, an object one per channel of its source, and one where it has no source yet.
		int objectWidth(const Project& project, const AdmObject& object)
		{
			if (object.track == 0)
				return 1;
			const auto track = project.trackById.find(object.track);
			if (track == project.trackById.end())
				return 1;
			const auto found = project.channels.find(track->second.channel);
			if (found == project.channels.end() || found->second.format == ChannelFormat::None)
				return 1;
			ChannelFormat format = found->second.format;
			if (object.bed)
			{
				const ChannelFormat destination = destinationFormat(project, found->second);
				const Panner panner = pannerFor(format, destination);
				if (panner != Panner::Decoder)
				{
					const ChannelFormat panned = pannerOutput(panner, destination);
					if (panned != ChannelFormat::None)
						format = panned;
				}
			}
			const int width = channelCount(format);
			return width > 0 ? width : 1;
		}

		void occupyInputs(std::vector<bool>& used, int objectId, int width)
		{
			for (int input = objectId; input < objectId + width; ++input)
				if (input >= 1 && input <= g_maxAdmObjectId)
					used[static_cast<size_t>(input)] = true;
		}

		std::vector<bool> occupiedInputs(const Project& project, const AdmStructure& structure, ObjectId except)
		{
			std::vector<bool> used(static_cast<size_t>(g_maxAdmObjectId) + 1, false);
			for (const AdmObject& object : structure.objects)
				if (object.id != except)
					occupyInputs(used, object.objectId, objectWidth(project, object));
			return used;
		}

		bool inputsFit(int objectId, int width, const std::vector<bool>& used)
		{
			if (objectId < 1 || objectId + width - 1 > g_maxAdmObjectId)
				return false;
			for (int input = objectId; input < objectId + width; ++input)
				if (used[static_cast<size_t>(input)])
					return false;
			return true;
		}

		int lowestFreeObjectId(const Project& project, const AdmStructure& structure, int width, ObjectId except = 0)
		{
			const std::vector<bool> used = occupiedInputs(project, structure, except);
			const int needed = std::max(width, 1);
			for (int id = 1; id + needed - 1 <= g_maxAdmObjectId; ++id)
				if (inputsFit(id, needed, used))
					return id;
			return 0;
		}

		int requireFreeObjectId(const Project& project, const AdmStructure& structure, int width, ObjectId except = 0)
		{
			const int id = lowestFreeObjectId(project, structure, width, except);
			require(id != 0,
				"there is no free object ID from 1 to " + std::to_string(g_maxAdmObjectId) +
					" where the renderer inputs fit");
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

		Json trimBalanceJson(const AdmTrimBalance& balance)
		{
			return {{"surroundTrim", balance.surroundTrim}, {"heightTrim", balance.heightTrim},
				{"overheadBalance", balance.overheadBalance}, {"listenerBalance", balance.listenerBalance}};
		}

		AdmTrimBalance& trimBalanceOf(AdmTrimDownmix& settings, const std::string& name)
		{
			if (name == "stereoDirect")
				return settings.stereoDirect;
			if (name == "surround51Stereo")
				return settings.surround51Stereo;
			if (name == "surround512")
				return settings.surround512;
			if (name == "surround514")
				return settings.surround514;
			return settings.surround71;
		}

		const AdmTrimBalance& trimBalanceOf(const AdmTrimDownmix& settings, const std::string& name)
		{
			if (name == "stereoDirect")
				return settings.stereoDirect;
			if (name == "surround51Stereo")
				return settings.surround51Stereo;
			if (name == "surround512")
				return settings.surround512;
			if (name == "surround514")
				return settings.surround514;
			return settings.surround71;
		}

		Json trimDownmixJson(const AdmTrimDownmix& settings)
		{
			Json downmixes = Json::object();
			for (const char* name : g_downmixNames)
				downmixes[name] = trimBalanceJson(trimBalanceOf(settings, name));
			return {{"automatic", settings.automatic}, {"stereoMode", settings.stereoMode},
				{"surround51Mode", settings.surround51Mode}, {"downmixes", std::move(downmixes)}};
		}

		double readRange(const Json& item, const char* key, double min, double max, const std::string& where,
			std::vector<std::string>* warnings)
		{
			if (!item.contains(key))
				return 0.0;
			const Json& value = item.at(key);
			if (!value.is_number())
			{
				if (warnings != nullptr)
					warnings->emplace_back(where + " " + key + " was reset: it is no number");
				return 0.0;
			}
			const double number = value.get<double>();
			if (!std::isfinite(number) || number < min || number > max)
			{
				if (warnings != nullptr)
					warnings->emplace_back(where + " " + key + " was reset: it is out of range");
				return 0.0;
			}
			return number;
		}

		template <size_t N> std::string readChoice(const Json& item, const char* key, const char* const (&choices)[N],
			const char* fallback, const std::string& where, std::vector<std::string>* warnings)
		{
			if (!item.contains(key))
				return fallback;
			const Json& value = item.at(key);
			if (!value.is_string())
			{
				if (warnings != nullptr)
					warnings->emplace_back(where + " " + key + " was reset: it is no string");
				return fallback;
			}
			const std::string text = value.get<std::string>();
			for (const char* choice : choices)
				if (text == choice)
					return text;
			if (warnings != nullptr)
				warnings->emplace_back(where + " " + key + " was reset: there is no mode " + text);
			return fallback;
		}

		AdmTrimDownmix trimDownmixFromJson(const Json& json, std::vector<std::string>* warnings)
		{
			AdmTrimDownmix settings;
			const std::string where = "the ADM renderer's trim and downmix settings";
			if (!json.is_object())
			{
				if (warnings != nullptr)
					warnings->emplace_back(where + " were dropped: they are no object");
				return settings;
			}
			if (json.contains("automatic"))
			{
				if (json.at("automatic").is_boolean())
					settings.automatic = json.at("automatic").get<bool>();
				else if (warnings != nullptr)
					warnings->emplace_back(where + " automatic was reset: it is no boolean");
			}
			settings.stereoMode = readChoice(json, "stereoMode", g_stereoModes, "loro", where, warnings);
			settings.surround51Mode = readChoice(json, "surround51Mode", g_surround51Modes, "direct", where, warnings);
			if (!json.contains("downmixes"))
				return settings;
			const Json& downmixes = json.at("downmixes");
			if (!downmixes.is_object())
			{
				if (warnings != nullptr)
					warnings->emplace_back(where + " downmixes were dropped: they are no object");
				return settings;
			}
			for (const char* name : g_downmixNames)
			{
				if (!downmixes.contains(name))
					continue;
				const Json& entry = downmixes.at(name);
				const std::string entryWhere = where + " " + name;
				if (!entry.is_object())
				{
					if (warnings != nullptr)
						warnings->emplace_back(entryWhere + " was dropped: it is no object");
					continue;
				}
				AdmTrimBalance& balance = trimBalanceOf(settings, name);
				balance.surroundTrim = readRange(entry, "surroundTrim", g_minTrim, g_maxTrim, entryWhere, warnings);
				balance.heightTrim = readRange(entry, "heightTrim", g_minTrim, g_maxTrim, entryWhere, warnings);
				balance.overheadBalance =
					readRange(entry, "overheadBalance", g_minBalance, g_maxBalance, entryWhere, warnings);
				balance.listenerBalance =
					readRange(entry, "listenerBalance", g_minBalance, g_maxBalance, entryWhere, warnings);
			}
			return settings;
		}

		void setTrimBalance(AdmTrimDownmix& settings, const char* name, const Json& parameters)
		{
			AdmTrimBalance& balance = trimBalanceOf(settings, name);
			const std::string item = std::string("downmixes.") + name;
			if (parameters.contains("surroundTrim"))
			{
				const double value = parameters.at("surroundTrim").get<double>();
				require(std::isfinite(value) && value >= g_minTrim && value <= g_maxTrim,
					item + " surroundTrim must be from -12 to 0 dB");
				balance.surroundTrim = value;
			}
			if (parameters.contains("heightTrim"))
			{
				const double value = parameters.at("heightTrim").get<double>();
				require(std::isfinite(value) && value >= g_minTrim && value <= g_maxTrim,
					item + " heightTrim must be from -12 to 0 dB");
				balance.heightTrim = value;
			}
			if (parameters.contains("overheadBalance"))
			{
				const double value = parameters.at("overheadBalance").get<double>();
				require(std::isfinite(value) && value >= g_minBalance && value <= g_maxBalance,
					item + " overheadBalance must be from -1 to 1");
				balance.overheadBalance = value;
			}
			if (parameters.contains("listenerBalance"))
			{
				const double value = parameters.at("listenerBalance").get<double>();
				require(std::isfinite(value) && value >= g_minBalance && value <= g_maxBalance,
					item + " listenerBalance must be from -1 to 1");
				balance.listenerBalance = value;
			}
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
		return {{"objects", std::move(objects)}, {"groups", structure.groups},
			{"trimDownmix", trimDownmixJson(structure.trimDownmix)}};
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
		if (json.contains("trimDownmix"))
			structure.trimDownmix = trimDownmixFromJson(json.at("trimDownmix"), warnings);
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
		std::vector<bool> used(static_cast<size_t>(g_maxAdmObjectId) + 1, false);
		for (Staged& entry : staged)
			if (entry.wantedId >= 1 && entry.wantedId <= g_maxAdmObjectId && ids.insert(entry.wantedId).second)
			{
				entry.object.objectId = entry.wantedId;
				occupyInputs(used, entry.object.objectId, objectWidth(project, entry.object));
			}
		structure.objects.clear();
		for (Staged& entry : staged)
		{
			if (entry.object.objectId == 0)
			{
				const int width = objectWidth(project, entry.object);
				int free = 1;
				while (free <= g_maxAdmObjectId && !inputsFit(free, width, used))
					++free;
				if (free > g_maxAdmObjectId)
				{
					if (warnings != nullptr)
						warnings->emplace_back("ADM object " + entry.object.name +
							" was dropped: there is no free object ID from 1 to " + std::to_string(g_maxAdmObjectId) +
							" where the renderer inputs fit");
					continue;
				}
				entry.object.objectId = free;
				occupyInputs(used, free, width);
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
		const Json trimBalanceSchema = {{"type", "object"},
			{"properties",
				{{"surroundTrim", {{"type", "number"}, {"minimum", g_minTrim}, {"maximum", g_maxTrim}}},
					{"heightTrim", {{"type", "number"}, {"minimum", g_minTrim}, {"maximum", g_maxTrim}}},
					{"overheadBalance", {{"type", "number"}, {"minimum", g_minBalance}, {"maximum", g_maxBalance}}},
					{"listenerBalance", {{"type", "number"}, {"minimum", g_minBalance}, {"maximum", g_maxBalance}}}}},
			{"required", {"surroundTrim", "heightTrim", "overheadBalance", "listenerBalance"}},
			{"additionalProperties", false}};
		Json trimBalanceChangeSchema = trimBalanceSchema;
		trimBalanceChangeSchema.erase("required");
		const Json downmixesSchema = {{"type", "object"},
			{"properties",
				{{"stereoDirect", trimBalanceSchema}, {"surround51Stereo", trimBalanceSchema},
					{"surround512", trimBalanceSchema}, {"surround514", trimBalanceSchema},
					{"surround71", trimBalanceSchema}}},
			{"required", {"stereoDirect", "surround51Stereo", "surround512", "surround514", "surround71"}},
			{"additionalProperties", false}};
		const Json trimDownmixSchema = {{"type", "object"},
			{"properties",
				{{"automatic", {{"type", "boolean"}}}, {"stereoMode", {{"type", "string"}, {"enum", {"loro", "ltrt"}}}},
					{"surround51Mode", {{"type", "string"}, {"enum", {"direct", "surround"}}}},
					{"downmixes", downmixesSchema}}},
			{"required", {"automatic", "stereoMode", "surround51Mode", "downmixes"}}, {"additionalProperties", false}};
		const Json downmixesChangeSchema = {{"type", "object"},
			{"properties",
				{{"stereoDirect", trimBalanceChangeSchema}, {"surround51Stereo", trimBalanceChangeSchema},
					{"surround512", trimBalanceChangeSchema}, {"surround514", trimBalanceChangeSchema},
					{"surround71", trimBalanceChangeSchema}}},
			{"additionalProperties", false}};
		const Json trimDownmixChangeSchema = {{"type", "object"},
			{"properties",
				{{"automatic", {{"type", "boolean"}}}, {"stereoMode", {{"type", "string"}, {"enum", {"loro", "ltrt"}}}},
					{"surround51Mode", {{"type", "string"}, {"enum", {"direct", "surround"}}}},
					{"downmixes", downmixesChangeSchema}}},
			{"additionalProperties", false}};
		const Json resultSchema = {{"type", "object"},
			{"properties",
				{{"objects", {{"type", "array"}, {"items", objectSchema}}},
					{"groups", {{"type", "array"}, {"items", {{"type", "string"}}}}},
					{"trimDownmix", trimDownmixSchema}}},
			{"required", {"objects", "groups", "trimDownmix"}}};
		const Json empty = {{"type", "object"}, {"additionalProperties", false}};

		model.addEdit(engine,
			{"adm.get", 1,
				"The ADM object structure (reference manual pp. 837-838, 848-853): objects lists the bed and the audio "
				"objects in the order they were added, each with id (the item's id in the project), bed (true for the "
				"bed), name, track (its source track, an audio, group or instrument track, or 0 for none), group (one "
				"of groups, or empty for none) and objectId (the ID a renderer uses, from 1 to 128, unique in the "
				"structure). groups are the object groups available, by default Dialog, Music, Effects and Narration. "
				"trimDownmix are the renderer's static trim and downmix settings (pp. 845-846, 850): automatic uses "
				"the "
				"renderer's default trim and balance values; downmixes holds the surroundTrim and heightTrim (dB from "
				"-12 to 0) and overheadBalance and listenerBalance (from -1 to 1) of the stereoDirect, "
				"surround51Stereo, surround512, surround514 and surround71 downmixes; stereoMode is the stereo "
				"downmix mode (loro or ltrt) and surround51Mode the 5.1 downmix mode (direct or surround).",
				empty, resultSchema, true},
			"", [](Project& project, CommandContext&) { return admStructureJson(project); });

		model.addEdit(engine,
			{"adm.addObjects", 1,
				"Adds audio objects to the ADM object structure (reference manual p. 849). count is how many, 1 to "
				"128 by default 1. Each is named Object N and gets the lowest free object ID, from 1 to 128, that "
				"leaves "
				"out the renderer inputs the other items take and has room for its source; a project has at most 128 "
				"audio objects (p. 837). Emits adm.changed with the structure.",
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
					object.objectId = requireFreeObjectId(project, project.adm, objectWidth(project, object));
					project.adm.objects.push_back(std::move(object));
				}
				return finish(project, context, before);
			});

		model.addEdit(engine,
			{"adm.addBed", 1,
				"Adds the bed to the ADM object structure (reference manual pp. 839, 849): a project has one. name "
				"defaults to Bed; track is its source track, an audio, group or instrument track, or 0 for none; "
				"objectId is the ID a renderer uses, from 1 to 128, by default the lowest free one that leaves out the "
				"other items' renderer inputs and has room for its source's speakers. group assigns it to one of the "
				"object groups, by default none. Emits adm.changed with the structure.",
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
					: requireFreeObjectId(project, project.adm, objectWidth(project, object));
				requireObjectId(project.adm, object.objectId, object.id);
				project.adm.objects.push_back(std::move(object));
				return finish(project, context, before);
			});

		model.addEdit(engine,
			{"adm.set", 1,
				"Changes an item of the ADM object structure (reference manual pp. 848-849). object is the item's id "
				"in the project. name renames it; track makes an audio, group or instrument track its source and 0 "
				"removes the source (no two items have the same source track); when track changes and objectId is not "
				"given, an item whose renderer inputs no longer fit moves to the lowest free object ID where they do; "
				"group assigns it to one of the object groups and an empty string removes the group; objectId sets the "
				"ID a renderer uses, from 1 to 128, unique in the structure. What isn't given stays. Emits adm.changed "
				"with the structure.",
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
				const bool trackChanged = parameters.contains("track");
				if (trackChanged)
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
				else if (trackChanged)
				{
					const int width = objectWidth(project, object);
					if (!inputsFit(object.objectId, width, occupiedInputs(project, project.adm, object.id)))
						object.objectId = requireFreeObjectId(project, project.adm, width, object.id);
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
				"849), with the track as its source and its name, and the lowest free object IDs that leave out the "
				"other items' renderer inputs and have room for the track's channels. Each track must be an audio, "
				"group or instrument track that is not a source track yet; a project has at most 128 audio objects. "
				"Emits adm.changed with the structure.",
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
					object.objectId = requireFreeObjectId(project, project.adm, objectWidth(project, object));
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

		model.addEdit(engine,
			{"adm.setTrimDownmix", 1,
				"Changes the ADM renderer's static trim and downmix settings (reference manual pp. 845-846, 850), "
				"saved with the project and written to exported ADM files. automatic uses the renderer's default trim "
				"and balance values. downmixes holds, for each of stereoDirect, surround51Stereo, surround512, "
				"surround514 and surround71 (the Stereo Direct, 5.1/Stereo, 5.1.2, 5.1.4 and 7.1 downmixes), "
				"surroundTrim and heightTrim (dB from -12 to 0, lowering the surround and height channels) and "
				"overheadBalance and listenerBalance (from -1 to 1, the balance of the overhead and listener plane). "
				"stereoMode is the rendering mode for stereo downmixes from 5.1 (loro or ltrt) and surround51Mode "
				"that for downmixes to 5.1 (direct or surround). What isn't given stays. Emits adm.changed with the "
				"structure.",
				trimDownmixChangeSchema, resultSchema, false},
			"Set ADM renderer trim and downmix",
			[](Project& project, CommandContext& context)
			{
				const AdmStructure before = project.adm;
				const Json& parameters = context.parameters();
				AdmTrimDownmix& settings = project.adm.trimDownmix;
				if (parameters.contains("automatic"))
					settings.automatic = parameters.at("automatic").get<bool>();
				if (parameters.contains("stereoMode"))
				{
					const std::string mode = parameters.at("stereoMode").get<std::string>();
					require(mode == "loro" || mode == "ltrt", "stereoMode is loro or ltrt, not " + mode);
					settings.stereoMode = mode;
				}
				if (parameters.contains("surround51Mode"))
				{
					const std::string mode = parameters.at("surround51Mode").get<std::string>();
					require(
						mode == "direct" || mode == "surround", "surround51Mode is direct or surround, not " + mode);
					settings.surround51Mode = mode;
				}
				if (parameters.contains("downmixes"))
				{
					const Json& downmixes = parameters.at("downmixes");
					for (const char* name : g_downmixNames)
						if (downmixes.contains(name))
							setTrimBalance(settings, name, downmixes.at(name));
				}
				return finish(project, context, before);
			});
	}
}
