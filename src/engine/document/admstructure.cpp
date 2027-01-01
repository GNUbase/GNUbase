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
		constexpr const char* g_stereoModes[] = {"loro", "ltrt", "direct"};
		constexpr const char* g_surround51Modes[] = {"standard", "matrix", "direct"};

		struct DownmixEntry
		{
			const char* name;
			AdmTrimBalance AdmTrimDownmix::* balance;
		};
		constexpr DownmixEntry g_downmixes[] = {
			{"stereoDirect", &AdmTrimDownmix::stereoDirect},
			{"surround51Stereo", &AdmTrimDownmix::surround51Stereo},
			{"surround512", &AdmTrimDownmix::surround512},
			{"surround514", &AdmTrimDownmix::surround514},
			{"surround71", &AdmTrimDownmix::surround71},
		};

		struct TrimKey
		{
			const char* name;
			double AdmTrimBalance::* value;
			double min;
			double max;
			const char* range;
		};
		constexpr TrimKey g_trimKeys[] = {
			{"surroundTrim", &AdmTrimBalance::surroundTrim, g_minTrim, g_maxTrim, "-12 to 0 dB"},
			{"heightTrim", &AdmTrimBalance::heightTrim, g_minTrim, g_maxTrim, "-12 to 0 dB"},
			{"overheadBalance", &AdmTrimBalance::overheadBalance, g_minBalance, g_maxBalance, "-1 to 1"},
			{"listenerBalance", &AdmTrimBalance::listenerBalance, g_minBalance, g_maxBalance, "-1 to 1"},
		};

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
				const Panner panner = channelPannerFor(format, destination, found->second.channelPanner);
				// A bed keeps the channel's own speakers where the decoder or the converter takes the panner's place:
				// the file has what the channel plays, not what it plays into (p. 843).
				if (panner != Panner::Decoder && panner != Panner::Converter)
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
			return {{"automatic", balance.automatic}, {"surroundTrim", balance.surroundTrim},
				{"heightTrim", balance.heightTrim}, {"overheadBalance", balance.overheadBalance},
				{"listenerBalance", balance.listenerBalance}};
		}

		AdmTrimBalance& trimBalanceOf(AdmTrimDownmix& settings, const std::string& name)
		{
			for (const DownmixEntry& downmix : g_downmixes)
				if (name == downmix.name)
					return settings.*(downmix.balance);
			return settings.surround71;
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
			std::string text = value.get<std::string>();
			for (const char* choice : choices)
				if (text == choice)
					return text;
			if (warnings != nullptr)
				warnings->emplace_back(where + " " + key + " was reset: there is no mode " + text);
			return fallback;
		}

		template <size_t N> bool isChoice(const char* const (&choices)[N], const std::string& value)
		{
			return std::any_of(
				std::begin(choices), std::end(choices), [&value](const char* choice) { return value == choice; });
		}

		void readTrimBalance(
			const Json& entry, AdmTrimBalance& balance, const std::string& where, std::vector<std::string>* warnings)
		{
			if (entry.contains("automatic"))
			{
				if (entry.at("automatic").is_boolean())
					balance.automatic = entry.at("automatic").get<bool>();
				else if (warnings != nullptr)
					warnings->emplace_back(where + " automatic was reset: it is no boolean");
			}
			for (const TrimKey& key : g_trimKeys)
				balance.*key.value = readRange(entry, key.name, key.min, key.max, where, warnings);
		}

		void setTrimBalance(AdmTrimDownmix& settings, const std::string& name, const Json& parameters)
		{
			AdmTrimBalance& balance = trimBalanceOf(settings, name);
			const std::string item = "downmixes." + name;
			if (parameters.contains("automatic"))
				balance.automatic = parameters.at("automatic").get<bool>();
			for (const TrimKey& key : g_trimKeys)
			{
				if (!parameters.contains(key.name))
					continue;
				const double value = parameters.at(key.name).get<double>();
				require(std::isfinite(value) && value >= key.min && value <= key.max,
					item + " " + key.name + " must be from " + key.range);
				balance.*key.value = value;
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

	Json admTrimDownmixJson(const AdmTrimDownmix& settings)
	{
		Json downmixes = Json::object();
		for (const DownmixEntry& downmix : g_downmixes)
			downmixes[downmix.name] = trimBalanceJson(settings.*(downmix.balance));
		return {{"stereoMode", settings.stereoMode}, {"surround51Mode", settings.surround51Mode},
			{"downmixes", std::move(downmixes)}};
	}

	AdmTrimDownmix admTrimDownmixFromJson(const Json& json, std::vector<std::string>* warnings)
	{
		AdmTrimDownmix settings;
		const std::string where = "the ADM renderer's trim and downmix settings";
		if (!json.is_object())
		{
			if (warnings != nullptr)
				warnings->emplace_back(where + " were dropped: they are no object");
			return settings;
		}
		settings.stereoMode = readChoice(json, "stereoMode", g_stereoModes, "loro", where, warnings);
		settings.surround51Mode = readChoice(json, "surround51Mode", g_surround51Modes, "standard", where, warnings);
		if (!json.contains("downmixes"))
			return settings;
		const Json& downmixes = json.at("downmixes");
		if (!downmixes.is_object())
		{
			if (warnings != nullptr)
				warnings->emplace_back(where + " downmixes were dropped: they are no object");
			return settings;
		}
		for (const DownmixEntry& downmix : g_downmixes)
		{
			if (!downmixes.contains(downmix.name))
				continue;
			const Json& entry = downmixes.at(downmix.name);
			const std::string entryWhere = where + " " + downmix.name;
			if (!entry.is_object())
			{
				if (warnings != nullptr)
					warnings->emplace_back(entryWhere + " was dropped: it is no object");
				continue;
			}
			readTrimBalance(entry, settings.*(downmix.balance), entryWhere, warnings);
		}
		return settings;
	}

	Json toJson(const AdmStructure& structure)
	{
		Json objects = Json::array();
		for (const AdmObject& object : structure.objects)
			objects.push_back({{"id", object.id}, {"bed", object.bed}, {"name", object.name}, {"track", object.track},
				{"group", object.group}, {"objectId", object.objectId}});
		return {{"objects", std::move(objects)}, {"groups", structure.groups},
			{"trimDownmix", admTrimDownmixJson(structure.trimDownmix)}};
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
			structure.trimDownmix = admTrimDownmixFromJson(json.at("trimDownmix"), warnings);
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
		const auto enumSchema = [](const auto& choices)
		{
			Json values = Json::array();
			for (const char* choice : choices)
				values.push_back(choice);
			return Json{{"type", "string"}, {"enum", std::move(values)}};
		};
		const auto trimBalanceSchema = [](bool complete)
		{
			Json properties = {{"automatic", {{"type", "boolean"}}}};
			Json required = Json::array({"automatic"});
			for (const TrimKey& key : g_trimKeys)
			{
				properties[key.name] = {{"type", "number"}, {"minimum", key.min}, {"maximum", key.max}};
				required.push_back(key.name);
			}
			Json schema = {{"type", "object"}, {"properties", std::move(properties)}, {"additionalProperties", false}};
			if (complete)
				schema["required"] = std::move(required);
			return schema;
		};
		const Json fullTrimBalance = trimBalanceSchema(true);
		const Json partialTrimBalance = trimBalanceSchema(false);
		const auto downmixesSchema = [&fullTrimBalance, &partialTrimBalance](bool complete)
		{
			Json properties = Json::object();
			Json required = Json::array();
			for (const DownmixEntry& downmix : g_downmixes)
			{
				properties[downmix.name] = complete ? fullTrimBalance : partialTrimBalance;
				required.push_back(downmix.name);
			}
			Json schema = {{"type", "object"}, {"properties", std::move(properties)}, {"additionalProperties", false}};
			if (complete)
				schema["required"] = std::move(required);
			return schema;
		};
		const auto trimDownmixSchema = [&enumSchema, &downmixesSchema](bool complete)
		{
			Json schema = {{"type", "object"},
				{"properties",
					{{"stereoMode", enumSchema(g_stereoModes)}, {"surround51Mode", enumSchema(g_surround51Modes)},
						{"downmixes", downmixesSchema(complete)}}},
				{"additionalProperties", false}};
			if (complete)
				schema["required"] = {"stereoMode", "surround51Mode", "downmixes"};
			return schema;
		};
		const Json resultSchema = {{"type", "object"},
			{"properties",
				{{"objects", {{"type", "array"}, {"items", objectSchema}}},
					{"groups", {{"type", "array"}, {"items", {{"type", "string"}}}}},
					{"trimDownmix", trimDownmixSchema(true)}}},
			{"required", {"objects", "groups", "trimDownmix"}}};
		const Json trimDownmixChangeSchema = trimDownmixSchema(false);
		const Json empty = {{"type", "object"}, {"additionalProperties", false}};

		model.addEdit(engine,
			{"adm.get", 1,
				"The ADM object structure (reference manual pp. 837-838, 848-853): objects lists the bed and the audio "
				"objects in the order they were added, each with id (the item's id in the project), bed (true for the "
				"bed), name, track (its source track, an audio, group or instrument track, or 0 for none), group (one "
				"of groups, or empty for none) and objectId (the ID a renderer uses, from 1 to 128, unique in the "
				"structure). groups are the object groups available, by default Dialog, Music, Effects and Narration. "
				"trimDownmix are the renderer's static trim and downmix settings (pp. 845-846, 850): stereoMode is "
				"the rendering mode for stereo downmixes from 5.1 (loro for Lo/Ro, ltrt for Lt/Rt or direct, "
				"rendered to stereo directly; loro by default) and surround51Mode the rendering mode for downmixes "
				"to 5.1 (standard, a 7.1 render whose side and rear surrounds are added, matrix, the same with "
				"matrix coefficients, or direct, rendered to 5.1 directly; standard by default). downmixes holds "
				"each of the stereoDirect, surround51Stereo, surround512, surround514 and surround71 downmixes "
				"(the Stereo Direct, 5.1/Stereo, 5.1.2, 5.1.4 and 7.1 downmixes) with automatic (on by default: the "
				"renderer's default trim and balance values), surroundTrim and heightTrim (dB from -12 to 0, "
				"lowering the surround and height channels) and overheadBalance and listenerBalance (from -1 to 1, "
				"moving the overhead or listener-plane content to the front at 1 or the rear at -1 when folded "
				"down).",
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
				"saved with the project and written to exported ADM files, where an audioFormatCustomSet holds them. "
				"stereoMode is the rendering mode for stereo downmixes from 5.1 (loro for Lo/Ro, ltrt for Lt/Rt or "
				"direct, rendered to stereo directly) and surround51Mode that for downmixes to 5.1 (standard, a 7.1 "
				"render whose side and rear surrounds are added, matrix, the same with matrix coefficients, or "
				"direct, rendered to 5.1 directly). downmixes holds, for each of stereoDirect, surround51Stereo, "
				"surround512, surround514 and surround71 (the Stereo Direct, 5.1/Stereo, 5.1.2, 5.1.4 and 7.1 "
				"downmixes), automatic (on by default: the renderer's default trim and balance values), surroundTrim "
				"and heightTrim (dB from -12 to 0, lowering the surround and height channels) and overheadBalance "
				"and listenerBalance (from -1 to 1, moving the overhead or listener-plane content to the front at 1 "
				"or the rear at -1 when folded down). What isn't given stays. Emits adm.changed with the structure.",
				trimDownmixChangeSchema, resultSchema, false},
			"Set ADM renderer trim and downmix",
			[](Project& project, CommandContext& context)
			{
				const AdmStructure before = project.adm;
				const Json& parameters = context.parameters();
				AdmTrimDownmix& settings = project.adm.trimDownmix;
				if (parameters.contains("stereoMode"))
				{
					const std::string mode = parameters.at("stereoMode").get<std::string>();
					require(isChoice(g_stereoModes, mode), "stereoMode is loro, ltrt or direct, not " + mode);
					settings.stereoMode = mode;
				}
				if (parameters.contains("surround51Mode"))
				{
					const std::string mode = parameters.at("surround51Mode").get<std::string>();
					require(
						isChoice(g_surround51Modes, mode), "surround51Mode is standard, matrix or direct, not " + mode);
					settings.surround51Mode = mode;
				}
				if (parameters.contains("downmixes"))
				{
					const Json& downmixes = parameters.at("downmixes");
					for (const DownmixEntry& downmix : g_downmixes)
						if (downmixes.contains(downmix.name))
							setTrimBalance(settings, downmix.name, downmixes.at(downmix.name));
				}
				return finish(project, context, before);
			});
	}
}
