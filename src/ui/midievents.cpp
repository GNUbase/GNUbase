// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/midievents.h"

#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/midi/quantizesettings.h"
#include "platform/log.h"
#include "ui/enginebinding.h"

#include <map>
#include <set>
#include <tuple>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	std::optional<size_t> neighbourOf(const std::vector<bool>& selected, bool next)
	{
		const size_t count = selected.size();
		if (next)
		{
			size_t at = count;
			while (at > 0 && !selected[at - 1])
				--at;
			return at < count ? std::optional(at) : std::nullopt;
		}
		size_t at = 0;
		while (at < count && !selected[at])
			++at;
		return at > 0 ? std::optional(at - 1) : std::nullopt;
	}

	Json copiesOf(const Json& project, const std::vector<MidiEvent>& events,
		const std::function<void(uint64_t& part, Json& event)>& place)
	{
		std::map<uint64_t, std::pair<std::set<uint64_t>, std::set<uint64_t>>> byPart; // notes, controller events
		for (const MidiEvent& event : events)
		{
			auto& [notes, controllers] = byPart[event.part];
			(event.note ? notes : controllers).insert(event.id);
		}
		std::map<std::pair<uint64_t, bool>, Json> copies; // by the part they go to, notes and controller events
		for (const Json& part : project.value("midiParts", Json::array()))
		{
			const auto found = byPart.find(part.at("id").get<uint64_t>());
			if (found == byPart.end())
				continue;
			for (const bool note : {true, false})
				for (const Json& event : part.at(note ? "notes" : "controllers"))
				{
					if ((note ? found->second.first : found->second.second).count(event.at("id").get<uint64_t>()) == 0)
						continue;
					Json copy = event;
					copy.erase("id");
					copy.erase(note ? "origin" : "quantizeOrigin");
					// project.get leaves a step's curve out, for which controller.add takes the user setting's.
					if (!note && !copy.contains("curve"))
						if (const auto type = engine::controllerTypeFromName(event.at("type").get<std::string>());
							type && engine::canCurve(*type))
							copy["curve"] = "step";
					uint64_t target = found->first;
					place(target, copy);
					copies[{target, !note}].push_back(std::move(copy));
				}
		}
		Json commands = Json::array();
		for (auto& [key, items] : copies)
			commands.push_back({{"command", key.second ? "controller.add" : "note.add"},
				{"parameters", {{"part", key.first}, {key.second ? "controllers" : "notes", std::move(items)}}}});
		return commands;
	}

	Json repeatsOf(const Json& project, const std::vector<MidiEvent>& events, int64_t length, int64_t count)
	{
		Json commands;
		for (int64_t i = 1; i <= count; ++i)
		{
			Json copies = copiesOf(project, events, [shift = i * length](uint64_t& /*part*/, Json& event)
				{ event["position"] = event.at("position").get<int64_t>() + shift; });
			if (i == 1)
			{
				commands = std::move(copies);
				continue;
			}
			// The same parts and lists each time.
			for (size_t c = 0; c < copies.size(); ++c)
				for (const char* list : {"notes", "controllers"})
					for (Json& event : copies[c].at("parameters").value(list, Json::array()))
						commands[c]["parameters"][list].push_back(std::move(event));
		}
		return commands;
	}

	void sendCopies(EngineBinding& binding, const std::string& editor, const std::string& description, Json commands)
	{
		if (commands.empty())
			return;
		std::vector<uint64_t> parts;
		for (const Json& command : commands)
			parts.push_back(command.at("parameters").at("part").get<uint64_t>());
		binding.send("history.transaction", {{"description", description}, {"commands", std::move(commands)}},
			[&binding, editor, parts = std::move(parts)](const engine::Result& result)
			{
				if (!result.ok())
				{
					logging::warning("The editor cannot copy the events: {}", result.error);
					return;
				}
				Json view = {{"editor", editor}, {"selection", Json::array()}, {"controllerSelection", Json::array()}};
				const Json& results = result.value.at("results");
				for (size_t i = 0; i < results.size(); ++i)
					for (const auto& [list, id, selection] : {std::tuple{"notes", "note", "selection"},
							 std::tuple{"controllers", "controller", "controllerSelection"}})
						for (const Json& added : results[i].value(list, Json::array()))
							view[selection].push_back({{"part", parts.at(i)}, {id, added.at("id")}});
				binding.send("editor.set", std::move(view));
			});
	}

	engine::SnapGrid gridOf(const Json& project, const TimeContext& time, engine::GridFormat format)
	{
		engine::SnapGrid grid;
		grid.tempo = time.tempo;
		grid.signatures = time.signatures;
		grid.sampleRate = time.sampleRate;
		grid.quantize = engine::midi::quantizeSettingsFromJson(project.value("quantize", Json::object()));
		grid.frameRate = format == engine::GridFormat::UserFrames
			? time::FrameRate{time.userFramesPerSecond, false, false}
			: time.frameRate;
		grid.startTime = time.startTime;
		return grid;
	}

	engine::GridFormat primaryFormatOf(const Json& project, const engine::SnapSettings& snap)
	{
		return engine::gridFormatFromName(project.value("timeFormat", std::string())).value_or(snap.format);
	}

	int64_t nudgeTicks(const Json& project, const TimeContext& time, const engine::SnapSettings& snap,
		const engine::NudgeSettings& nudge, int64_t at)
	{
		const engine::GridFormat primary = primaryFormatOf(project, snap);
		const time::Samples position =
			time::toSamples(time::Position{time::TimeBase::Musical, at}, time.tempo, time.sampleRate);
		return time::toTicks(engine::gridStep(engine::nudgeGrid(nudge, snap, primary),
								 gridOf(project, time, engine::nudgeFormat(nudge, snap, primary)), position),
			time.tempo, time.sampleRate);
	}

	void injectNote(EngineBinding& binding, uint64_t channel, int pitch, int velocity, bool drumSounds)
	{
		binding.send("midi.inject",
			{{"channel", channel}, {"drumSounds", drumSounds},
				{"messages",
					Json::array({{{"position", 0}, {"bytes", {velocity > 0 ? 0x90 : 0x80, pitch, velocity}}}})}},
			[](const engine::Result&) {});
	}
}
