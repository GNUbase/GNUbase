// SPDX-License-Identifier: GPL-3.0-or-later
// The channel latency overview (#119, reference manual pp. 498-499, docs/features/latency-and-monitoring.md):
// channel.latency reads the latency that each of an audio channel's insert slots, channel strip modules and panner
// adds, in samples and in milliseconds, and the channel's total. The slots' latencies come from the audio engine
// (ProjectModel::setSlotLatency), which also reports whether the plugin has a low-latency mode and which of them
// latency constraining turns off or switches to that mode while the user setting audio.constrainLatency is on.
#include "engine/document/latencycommands.h"

#include "engine/document/projectmodel.h"
#include "engine/document/stripparameters.h"
#include "engine/dsp/dynamics.h"
#include "engine/engine.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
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

		// The strip limiter's look-ahead counts in a channel's or a bus's latency while it is on or an automation lane
		// could turn it on, as the graph build counts it (AudioEngine). `bus` is 0 for a channel, whose lanes are its
		// track's; a bus's lanes name it in `bus`.
		bool limiterCounts(const Project& project, const ChannelSections& sections, ObjectId track, ObjectId bus)
		{
			if (sections.limiter.on)
				return true;
			const AutomationTarget target{AutomationTargetType::Strip, StripParameter::LimiterOn, 0, 0, 0};
			return std::any_of(project.automation.begin(), project.automation.end(),
				[track, bus, &target](const auto& idAndLane)
				{
					const AutomationLane& lane = idAndLane.second;
					return lane.target == target && (bus != 0 ? lane.bus == bus : lane.track == track);
				});
		}

		// One row of the overview: what adds latency, of which type, by how many samples and milliseconds, and what
		// latency constraining does with it.
		Json source(const std::string& name, const char* type, uint64_t latency, double sampleRate, Json extra = {})
		{
			Json row = {{"name", name}, {"type", type}, {"latency", latency},
				{"ms", 1000.0 * static_cast<double>(latency) / sampleRate}};
			for (const auto& [key, value] : extra.items())
				row[key] = value;
			return row;
		}

		// The sources on a channel or a bus: its insert slots, the strip limiter's look-ahead and its panner.
		Json latencySources(const Project& project, const std::vector<ObjectId>& slots, const ChannelSections& sections,
			ObjectId track, ObjectId bus, bool audio, double sampleRate,
			const std::function<Json(ObjectId)>& slotLatency)
		{
			Json sources = Json::array();
			uint64_t total = 0;
			// The insert slots, from top to bottom, with the latency their plugin reports; a slot without a plugin
			// made yet, without a device or inactive adds none.
			for (const ObjectId id : slots)
			{
				const Slot& slot = project.slots.at(id);
				const Json reported = slotLatency ? slotLatency(id) : Json::object();
				const uint64_t latency = reported.value("latency", 0);
				total += latency;
				Json extra = {{"slot", id}, {"lowLatency", reported.value("lowLatency", false)},
					{"off", reported.value("off", false)}, {"hasLowLatency", reported.value("hasLowLatency", false)}};
				sources.push_back(source(
					slot.name.empty() ? slot.plugin : slot.name, "insert", latency, sampleRate, std::move(extra)));
			}
			if (audio && limiterCounts(project, sections, track, bus))
			{
				// The strip's limiter: its 1 ms look-ahead, the only strip module that adds latency.
				const auto latency = static_cast<uint64_t>(std::lround(dsp::Limiter::g_lookaheadSeconds * sampleRate));
				total += latency;
				sources.push_back(source("Limiter", "strip", latency, sampleRate));
			}
			if (audio) // GNUbase's panners add no latency yet
				sources.push_back(source("Panner", "panner", 0, sampleRate));
			return {{"sources", std::move(sources)}, {"total", total},
				{"totalMs", 1000.0 * static_cast<double>(total) / sampleRate}};
		}

		Json channelLatency(const Project& project, const Channel& channel, double sampleRate,
			const std::function<Json(ObjectId)>& slotLatency)
		{
			Json result = latencySources(project, channel.slots, channel.sections, channel.track, 0,
				channel.format != ChannelFormat::None, sampleRate, slotLatency);
			result["channel"] = channel.id;
			return result;
		}

		Json busLatency(
			const Project& project, const Bus& bus, double sampleRate, const std::function<Json(ObjectId)>& slotLatency)
		{
			Json result = latencySources(project, bus.slots, bus.sections, 0, bus.id, bus.format != ChannelFormat::None,
				sampleRate, slotLatency);
			result["channel"] = bus.id;
			return result;
		}

		const Bus* findBus(const Project& project, ObjectId id)
		{
			for (const Bus& bus : project.busses)
				if (bus.id == id)
					return &bus;
			return nullptr;
		}
	}

	Constrained constrainDecision(uint32_t latency, uint32_t threshold, bool hasLowLatency, bool alreadyLowLatency)
	{
		if (latency <= threshold || alreadyLowLatency)
			return Constrained::Keep;
		return hasLowLatency ? Constrained::LowLatency : Constrained::Off;
	}

	void registerLatencyCommands(ProjectModel& model, Engine& engine)
	{
		engine.registerCommand(
			{"channel.latency", 1,
				"The Channel Latency Overview (reference manual pp. 498-499) of every channel, or of those given "
				"(channels and busses alike): "
				"for each, sources lists what adds latency on the channel, in the order the audio passes it: each "
				"insert slot with its plugin's name and the latency the plugin reports in samples (latency) and "
				"milliseconds (ms), and with lowLatency whether latency constraining switched the plugin to its "
				"low-latency mode and off whether it turned the plugin off, as it has no such mode or refused it, "
				"both while the user setting audio.constrainLatency is on (a plugin that refuses to leave the mode "
				"stays in it), and hasLowLatency whether the plugin has a low-latency mode at all "
				"(the overview marks those (*), the rest (**) - reference manual p. 499); the channel strip's modules "
				"that add latency (the limiter's look-ahead while it is on); and the panner. A bus has its inserts, "
				"its strip's limiter and its panner the same way. Each source has its "
				"type: \"insert\", \"strip\" or \"panner\". total "
				"and totalMs add them up. A slot whose plugin isn't made yet, with no audio device open or inactive "
				"reports 0. MIDI and VCA channels have no sources and a total of 0. sampleRate is the project's.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
					"channels": {"type": "array", "items": {"type": "integer"}}}})"),
				Json::parse(R"({"type": "object", "required": ["sampleRate", "channels"], "properties": {
					"sampleRate": {"type": "number"},
					"channels": {"type": "array", "items": {"type": "object", "required": ["channel", "sources",
						"total", "totalMs"], "properties": {
						"channel": {"type": "integer"},
						"sources": {"type": "array", "items": {"type": "object", "required": ["name", "type",
							"latency", "ms"], "properties": {
							"slot": {"type": "integer"},
							"name": {"type": "string"},
							"type": {"type": "string", "enum": ["insert", "strip", "panner"]},
							"latency": {"type": "integer", "minimum": 0},
							"ms": {"type": "number", "minimum": 0},
							"lowLatency": {"type": "boolean"},
							"off": {"type": "boolean"},
							"hasLowLatency": {"type": "boolean"}}}},
						"total": {"type": "integer", "minimum": 0},
						"totalMs": {"type": "number", "minimum": 0}}}}}})"),
				true},
			[&model](CommandContext& context)
			{
				const Project& project = model.project();
				std::vector<ObjectId> wanted;
				if (const auto given = context.parameters().find("channels"); given != context.parameters().end())
				{
					wanted = given->get<std::vector<ObjectId>>();
					for (const ObjectId id : wanted)
						require(project.channels.count(id) != 0 || findBus(project, id) != nullptr,
							"no channel or bus " + std::to_string(id));
				}
				else
				{
					for (const auto& [id, channel] : project.channels)
						wanted.push_back(id);
				}
				Json channels = Json::array();
				for (const ObjectId id : wanted)
					if (const auto channel = project.channels.find(id); channel != project.channels.end())
						channels.push_back(
							channelLatency(project, channel->second, project.sampleRate, model.slotLatency()));
					else
						channels.push_back(
							busLatency(project, *findBus(project, id), project.sampleRate, model.slotLatency()));
				return Json{{"sampleRate", project.sampleRate}, {"channels", std::move(channels)}};
			});
	}
}
