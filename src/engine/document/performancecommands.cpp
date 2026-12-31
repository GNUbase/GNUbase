// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/performancecommands.h"

#include "engine/document/projectmodel.h"
#include "engine/engine.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	void registerPluginPerformanceCommands(const ProjectModel& model, Engine& engine, SlotLoad load)
	{
		engine.registerCommand(
			{"plugin.performance", 1,
				"The processing load of each plugin in the project that processes audio, in slots and as instruments, "
				"to find the ones that cost the most. Each has its slot (a hosted instrument's is its channel's id), "
				"channel, track and trackName (for a bus the bus as channel, track 0 and the bus's name), plugin id, "
				"name, whether it is the track's instrument, its load and its peak: as in audio.performance, the share "
				"of a block's duration that a thread spent on it, averaged over about 0.3 s, and the highest of a "
				"block since the last audio.resetPerformance, new device or new processing threads, also across "
				"audio.reset. Plugins that are inactive or turned "
				"off by latency constraining aren't listed. For a plugin in a host process that includes the wait "
				"for the process. Plugins run on several threads at once, so their loads can add up to more than the "
				"block's. GNUbase's own instruments aren't listed: they are part of their channel.",
				Json::parse(R"({"type": "object", "additionalProperties": false})"),
				Json::parse(R"({"type": "object", "required": ["plugins"], "properties": {
					"plugins": {"type": "array", "items": {"type": "object", "required": ["slot", "channel", "track",
						"trackName", "plugin", "name", "instrument", "load", "peak"], "properties": {
						"slot": {"type": "integer"}, "channel": {"type": "integer"}, "track": {"type": "integer"},
						"trackName": {"type": "string"}, "plugin": {"type": "string"}, "name": {"type": "string"},
						"instrument": {"type": "boolean"}, "load": {"type": "number"},
						"peak": {"type": "number"}}}}}})"),
				true},
			[&model, load = std::move(load)](CommandContext&)
			{
				const Project& project = model.project();
				Json plugins = Json::array();
				const auto add = [&](ObjectId slot, ObjectId channel, ObjectId track, const std::string& trackName,
									 const std::string& plugin, const std::string& name, bool instrument)
				{
					const std::optional<Json> measured = load(slot);
					if (!measured)
						return;
					Json entry = {{"slot", slot}, {"channel", channel}, {"track", track}, {"trackName", trackName},
						{"plugin", plugin}, {"name", name}, {"instrument", instrument}};
					entry.update(*measured);
					plugins.push_back(std::move(entry));
				};
				const auto addSlots = [&](const std::vector<ObjectId>& slots, ObjectId channel, ObjectId track,
										  const std::string& trackName)
				{
					for (const ObjectId id : slots)
					{
						const Slot& slot = project.slots.at(id);
						add(id, channel, track, trackName, slot.plugin, slot.name.empty() ? slot.plugin : slot.name,
							false);
					}
				};
				for (const auto& [id, channel] : project.channels)
				{
					const auto track = project.trackById.find(channel.track);
					const std::string trackName = track != project.trackById.end() ? track->second.name : std::string();
					if (!channel.instrument.empty())
						add(id, id, channel.track, trackName, channel.instrument,
							model.instrumentName(channel.instrument), true);
					addSlots(channel.slots, id, channel.track, trackName);
				}
				for (const Bus& bus : project.busses)
					addSlots(bus.slots, bus.id, 0, bus.name);
				return Json{{"plugins", std::move(plugins)}};
			});
	}
}
