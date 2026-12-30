// SPDX-License-Identifier: GPL-3.0-or-later
// Dynamics events and how they play through a track's dynamics mapping (#737, reference manual pp. 1177-1179).
#include "engine/midi/dynamics.h"

#include "engine/midi/midivalues.h"
#include "engine/midi/trackchannel.h"
#include "engine/midi/trackloop.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>

namespace gnubase::engine::midi
{
	namespace
	{
		constexpr std::array<const char*, g_dynamicsSymbols> g_names = {
			"pppp", "ppp", "pp", "p", "mp", "mf", "f", "ff", "fff", "ffff"};

		constexpr std::array<const char*, 4> g_volumes = {"off", "cc11", "cc7", "noteVolume"};

		// Where a name is in a list of them.
		template <size_t Size>
		std::optional<size_t> indexOf(const std::array<const char*, Size>& names, const std::string& name)
		{
			for (size_t i = 0; i < Size; ++i)
				if (names.at(i) == name)
					return i;
			return std::nullopt;
		}

		int inRange(const Json& value, int lowest, int highest, const std::string& name)
		{
			const auto number = value.get<int64_t>();
			if (number < lowest || number > highest)
				throw std::invalid_argument("dynamicsMapping." + name + " must be " + std::to_string(lowest) + " to " +
					std::to_string(highest));
			return static_cast<int>(number);
		}
	}

	const char* dynamicsName(size_t symbol)
	{
		return g_names.at(std::min(symbol, g_names.size() - 1));
	}

	std::optional<uint16_t> dynamicsFromName(const std::string& name)
	{
		const std::optional<size_t> found = indexOf(g_names, name);
		return found.has_value() ? std::optional<uint16_t>(static_cast<uint16_t>(*found)) : std::nullopt;
	}

	Json dynamicsLevelsJson(const DynamicsLevels& levels)
	{
		Json json = Json::object();
		for (size_t symbol = 0; symbol < levels.size(); ++symbol)
		{
			const DynamicsLevel& level = levels.at(symbol);
			json[dynamicsName(symbol)] = {
				{"velocity", level.velocity}, {"volume", level.volume}, {"controller", level.controller}};
		}
		return json;
	}

	Json dynamicsMappingJson(const DynamicsMapping& mapping)
	{
		return {{"active", mapping.active}, {"changeVelocities", mapping.changeVelocities},
			{"sendVolume", g_volumes.at(static_cast<size_t>(mapping.volume))}, {"sendController", mapping.controller},
			{"levels", dynamicsLevelsJson(mapping.levels)}};
	}

	DynamicsMapping changedDynamicsMapping(DynamicsMapping mapping, const Json& changes)
	{
		mapping.active = changes.value("active", mapping.active);
		mapping.changeVelocities = changes.value("changeVelocities", mapping.changeVelocities);
		if (const auto volume = changes.find("sendVolume"); volume != changes.end())
		{
			const std::optional<size_t> found = indexOf(g_volumes, volume->get<std::string>());
			if (!found.has_value())
				throw std::invalid_argument("dynamicsMapping.sendVolume must be off, cc11, cc7 or noteVolume");
			mapping.volume = static_cast<DynamicsVolume>(*found);
		}
		if (const auto controller = changes.find("sendController"); controller != changes.end())
			mapping.controller = inRange(*controller, -1, 127, "sendController");
		const Json levels = changes.value("levels", Json::object());
		for (auto each = levels.begin(); each != levels.end(); ++each)
		{
			const std::optional<uint16_t> symbol = dynamicsFromName(each.key());
			if (!symbol.has_value())
				throw std::invalid_argument("dynamicsMapping.levels has no dynamics symbol " + each.key());
			const std::string name = "levels." + each.key();
			DynamicsLevel& level = mapping.levels.at(*symbol);
			if (each->contains("velocity"))
				level.velocity = inRange(each->at("velocity"), 1, g_maxDynamicsVelocity, name + ".velocity");
			if (each->contains("volume"))
				level.volume = inRange(each->at("volume"), 0, 127, name + ".volume");
			if (each->contains("controller"))
				level.controller = inRange(each->at("controller"), 0, 127, name + ".controller");
		}
		return mapping;
	}

	std::optional<MidiPart> playedDynamics(const Project& project, const MidiPart& part)
	{
		const auto track = project.trackById.find(part.track);
		if (track == project.trackById.end() || !track->second.dynamicsMapping.active)
			return std::nullopt;
		const DynamicsMapping& mapping = track->second.dynamicsMapping;
		// The levels by position: of several symbols at one, the latest added counts.
		std::map<time::Ticks, const DynamicsLevel*> levels;
		for (const auto& [id, controller] : part.controllers)
			if (controller.type == ControllerType::Dynamics && !controller.muted)
				levels[controller.position] = &mapping.levels.at(controller.number % g_dynamicsSymbols);
		if (levels.empty())
			return std::nullopt;

		MidiPart played = part;
		std::set<uint8_t> channels;
		for (auto& [id, note] : played.notes)
		{
			channels.insert(note.channel);
			auto next = levels.upper_bound(note.position);
			const DynamicsLevel* level = next == levels.begin() ? nullptr : std::prev(next)->second;
			if (level != nullptr && mapping.changeVelocities && note.velocity > 0)
			{
				const double velocity = std::round(note.velocity * (level->velocity / 100.0));
				note.velocity = static_cast<uint16_t>(
					std::clamp(velocity, static_cast<double>(velocityFromMidi1(1)), g_maxVelocity));
			}
			// A note with a volume expression of its own keeps that.
			const uint32_t volume = plugin::expressionId(plugin::NoteExpression::Volume);
			if (mapping.volume != DynamicsVolume::NoteVolume ||
				std::any_of(note.expressions.begin(), note.expressions.end(),
					[volume](const ExpressionPoint& point) { return point.type == volume; }))
				continue;
			if (level != nullptr)
				note.expressions.push_back({volume, 0, level->volume / 127.0});
			for (; next != levels.end() && next->first < note.position + note.length; ++next)
				note.expressions.push_back({volume, next->first - note.position, next->second->volume / 127.0});
			std::stable_sort(note.expressions.begin(), note.expressions.end(),
				[](const ExpressionPoint& a, const ExpressionPoint& b) { return a.position < b.position; });
		}

		for (auto it = played.controllers.begin(); it != played.controllers.end();)
			it = it->second.type == ControllerType::Dynamics ? played.controllers.erase(it) : std::next(it);
		// On the track's own channel the channel here doesn't matter, so one event is enough.
		if (channels.empty() || trackMidiChannel(project, part.track).has_value())
			channels = {uint8_t{0}};
		ObjectId id = g_lastEventId; // ids no event of a project has
		const auto send = [&](time::Ticks position, int number, int value)
		{
			for (const uint8_t channel : channels)
			{
				Controller event;
				event.id = id--;
				event.position = position;
				event.number = static_cast<uint16_t>(number);
				event.value = controllerFromMidi1(static_cast<uint8_t>(value));
				event.channel = channel;
				played.controllers[event.id] = std::move(event);
			}
		};
		for (const auto& [position, level] : levels)
		{
			if (mapping.volume == DynamicsVolume::Expression)
				send(position, 11, level->volume);
			else if (mapping.volume == DynamicsVolume::MainVolume)
				send(position, 7, level->volume);
			if (mapping.controller >= 0)
				send(position, mapping.controller, level->controller);
		}
		return played;
	}
}
