// SPDX-License-Identifier: GPL-3.0-or-later
// Folder parts (#2910, reference manual p. 251): track.folderParts names what a folder's lane shows as one part, for
// the event.* commands to edit. docs/features/folder-tracks.md describes them.
#include "engine/document/folderparts.h"

#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	std::vector<FolderPart> joinFolderParts(std::vector<FolderPart> parts)
	{
		std::stable_sort(
			parts.begin(), parts.end(), [](const FolderPart& a, const FolderPart& b) { return a.start < b.start; });
		std::vector<FolderPart> joined;
		for (FolderPart& part : parts)
		{
			if (joined.empty() || part.start > joined.back().end + 1)
			{
				joined.push_back(std::move(part));
				continue;
			}
			FolderPart& last = joined.back();
			last.end = std::max(last.end, part.end);
			last.events.insert(last.events.end(), part.events.begin(), part.events.end());
		}
		for (FolderPart& part : joined)
			std::sort(part.events.begin(), part.events.end());
		return joined;
	}

	void registerFolderPartCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		const Json part = {{"type", "object"}, {"properties", {{"start", integer}, {"end", integer}, {"events", ids}}},
			{"required", {"start", "end", "events"}}};
		model.addEdit(engine,
			{"track.folderParts", 1,
				"Lists the folder parts of a folder track (reference manual p. 251): the audio events, audio parts and "
				"MIDI parts on the tracks inside it, nested folders included, joined where they touch or overlap, each "
				"with its start and end in project samples and the ids of what it contains (events). The event.* "
				"commands with those ids edit a folder part as one, as the project window does.",
				{{"type", "object"}, {"properties", {{"track", integer}}}, {"required", {"track"}},
					{"additionalProperties", false}},
				{{"type", "object"}, {"properties", {{"parts", {{"type", "array"}, {"items", part}}}}},
					{"required", {"parts"}}},
				true},
			"",
			[](Project& project, CommandContext& context)
			{
				const auto id = context.parameters().at("track").get<ObjectId>();
				const auto folder = project.trackById.find(id);
				if (folder == project.trackById.end())
					throw CommandError("no track " + std::to_string(id));
				if (folder->second.type != TrackType::Folder)
					throw CommandError("track " + std::to_string(id) + " is no folder");
				const auto inside = [&project, id](ObjectId track)
				{
					for (ObjectId parent = project.trackById.at(track).parent; parent != 0;
						parent = project.trackById.at(parent).parent)
						if (parent == id)
							return true;
					return false;
				};
				const auto at = [&project](const time::Position& position)
				{ return time::toSamples(position, project.tempo, project.sampleRate); };
				std::vector<FolderPart> parts;
				for (const auto& [eventId, event] : project.audioEvents)
					if (event.part == 0 && inside(event.track))
					{
						const EventSpan span = eventSpan(project, event);
						parts.push_back({span.start, span.end, {eventId}});
					}
				const auto take = [&](const auto& objects)
				{
					for (const auto& [partId, each] : objects)
						if (inside(each.track))
							parts.push_back({at(each.position),
								at({each.position.base, each.position.value + each.length}), {partId}});
				};
				take(project.audioParts);
				take(project.midiParts);
				Json list = Json::array();
				for (const FolderPart& each : joinFolderParts(std::move(parts)))
					list.push_back({{"start", each.start}, {"end", each.end}, {"events", each.events}});
				return Json{{"parts", std::move(list)}};
			});
	}
}
