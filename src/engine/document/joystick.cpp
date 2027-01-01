// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/joystick.h"

#include "engine/document/channelformat.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/settings/store.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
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

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		const Json& deviceSchema()
		{
			static const Json schema = objectSchema(
				{{"id", {{"type", "string"}, {"minLength", 1}}}, {"name", {{"type", "string"}}}}, {"id", "name"});
			return schema;
		}

		const settings::Format& joystickFormat()
		{
			static const settings::Format format{"joystick", 1,
				{{"joystick.disabled",
					"The joysticks that are deactivated (joystick.set), by their device ids; a joystick that isn't in "
					"the list is active.",
					{{"type", "array"}, {"items", {{"type", "string"}}}}, Json::array()}},
				{}};
			return format;
		}

		// A joystick as the app reports it connected, and where its trigger and axes stood.
		struct Joystick
		{
			explicit Joystick(const std::filesystem::path& directory) : store(joystickFormat(), directory)
			{
				for (const Json& id : store.value("joystick.disabled"))
					if (id.is_string())
						disabled.insert(id.get<std::string>());
			}

			struct Device
			{
				std::string id;
				std::string name;
			};
			struct Running
			{
				bool held = false;
				uint64_t gesture = 0;
				ObjectId channel = 0; // the channel the trigger was pressed on
			};

			settings::Store store;
			std::vector<Device> devices;    // connected, as the app last reported them (session state)
			std::set<std::string> disabled; // saved in the settings folder
			ObjectId track = 0;             // the focused track (session state)
			std::map<std::string, Running> running;
			uint64_t gestures = 0;

			bool isEnabled(const std::string& id) const { return disabled.count(id) == 0; }
		};

		Json listOf(const Joystick& joystick)
		{
			Json devices = Json::array();
			for (const Joystick::Device& device : joystick.devices)
				devices.push_back(
					{{"id", device.id}, {"name", device.name}, {"enabled", joystick.isEnabled(device.id)}});
			return {
				{"devices", std::move(devices)}, {"track", joystick.track != 0 ? Json(joystick.track) : Json(nullptr)}};
		}

		const Joystick::Device* findDevice(const Joystick& joystick, const std::string& id)
		{
			const auto found = std::find_if(joystick.devices.begin(), joystick.devices.end(),
				[&id](const Joystick::Device& device) { return device.id == id; });
			return found == joystick.devices.end() ? nullptr : &*found;
		}

		// The focused track's channel when it has the surround panner, 0 for none.
		ObjectId pannerChannel(const Project& project, ObjectId track)
		{
			const auto found = project.trackById.find(track);
			if (found == project.trackById.end() || found->second.channel == 0)
				return 0;
			const auto channel = project.channels.find(found->second.channel);
			if (channel == project.channels.end())
				return 0;
			const Panner panner = channelPannerFor(
				channel->second.format, destinationFormat(project, channel->second), channel->second.channelPanner);
			return panner == Panner::Surround ? channel->second.id : 0;
		}

		// The automation lanes of a track, to tell whether a release changed anything.
		std::map<ObjectId, AutomationLane> lanesOf(const Project& project, ObjectId track)
		{
			std::map<ObjectId, AutomationLane> lanes;
			for (const auto& [id, lane] : project.automation)
				if (lane.track == track)
					lanes.emplace(id, lane);
			return lanes;
		}

		bool sameLanes(const std::map<ObjectId, AutomationLane>& a, const std::map<ObjectId, AutomationLane>& b)
		{
			if (a.size() != b.size())
				return false;
			return std::all_of(a.begin(), a.end(),
				[&b](const auto& entry)
				{
					const auto found = b.find(entry.first);
					return found != b.end() && sameProperties(entry.second, found->second) &&
						entry.second.points == found->second.points && entry.second.trim == found->second.trim;
				});
		}
	}

	void registerJoystickCommands(ProjectModel& model, Engine& engine)
	{
		const auto joystick = std::make_shared<Joystick>(engine.settingsDirectory());
		const Json listResult =
			objectSchema({{"devices",
							  {{"type", "array"},
								  {"items",
									  objectSchema({{"id", {{"type", "string"}}}, {"name", {{"type", "string"}}},
													   {"enabled", {{"type", "boolean"}}}},
										  {"id", "name", "enabled"})}}},
							 {"track", {{"type", {"integer", "null"}}}}},
				{"devices", "track"});
		engine.registerCommand(
			{"joystick.list", 1,
				"The connected joysticks that the app reported (joystick.devices, reference manual pp. 831, 1087, "
				"docs/features/joystick.md), each with its id, name and enabled (whether it is active; deactivated "
				"joysticks are kept off in the settings folder with joystick.set), and track, the focused track whose "
				"channel's surround panner the joystick moves, or null. The connected joysticks and the focus are "
				"session state.",
				objectSchema(Json::object()), listResult, true},
			[joystick](CommandContext&) { return listOf(*joystick); });
		engine.registerCommand(
			{"joystick.devices", 1,
				"Reports the joysticks that are connected now, as the app finds them: each with its id and name. It "
				"replaces the session's list and emits joystick.changed and returns the list (joystick.list). The "
				"deactivated switches saved with joystick.set apply to the devices by their ids.",
				objectSchema(
					{{"devices", {{"type", "array"}, {"uniqueBy", "id"}, {"items", deviceSchema()}}}}, {"devices"}),
				listResult, false},
			[joystick](CommandContext& context)
			{
				joystick->devices.clear();
				for (const Json& device : context.parameters().at("devices"))
					joystick->devices.push_back(
						{device.at("id").get<std::string>(), device.at("name").get<std::string>()});
				context.emit("joystick.changed", listOf(*joystick));
				return listOf(*joystick);
			});
		engine.registerCommand(
			{"joystick.set", 1,
				"Activates or deactivates a connected joystick (reference manual p. 1087): device is its id from "
				"joystick.list, enabled whether it may move the surround panner. The switches are saved globally in "
				"the settings folder by device id, so they stay when a joystick is connected again; emits "
				"joystick.changed and returns the list (joystick.list).",
				objectSchema({{"device", {{"type", "string"}, {"minLength", 1}}}, {"enabled", {{"type", "boolean"}}}},
					{"device", "enabled"}),
				listResult, false},
			[joystick](CommandContext& context)
			{
				const std::string id = context.parameters().at("device").get<std::string>();
				require(findDevice(*joystick, id) != nullptr, "no joystick " + id);
				const bool enabled = context.parameters().at("enabled").get<bool>();
				bool changed = false;
				if (enabled)
					changed = joystick->disabled.erase(id) != 0;
				else
					changed = joystick->disabled.insert(id).second;
				if (changed)
				{
					Json ids = Json::array();
					for (const std::string& each : joystick->disabled)
						ids.push_back(each);
					joystick->store.set("joystick.disabled", std::move(ids));
				}
				context.emit("joystick.changed", listOf(*joystick));
				return listOf(*joystick);
			});
		engine.registerCommand(
			{"joystick.focus", 1,
				"Sets the focused track whose channel's surround panner the joystick moves (the track selected in the "
				"project window), or none with track null or left out. Session state, not saved and no undo step. "
				"Emits joystick.changed and returns the list (joystick.list).",
				objectSchema({{"track", {{"type", {"integer", "null"}}}}}), listResult, false},
			[joystick, &model](CommandContext& context)
			{
				const Json& track =
					context.parameters().contains("track") ? context.parameters().at("track") : Json(nullptr);
				ObjectId id = 0;
				if (!track.is_null())
				{
					id = track.get<ObjectId>();
					require(model.project().trackById.count(id) != 0, "no track " + std::to_string(id));
				}
				joystick->track = id;
				context.emit("joystick.changed", listOf(*joystick));
				return listOf(*joystick);
			});
		model.addEdit(
			engine,
			{"joystick.input", 1,
				"Moves the focused track's surround panner with a joystick (reference manual p. 831): device is the "
				"joystick's id from joystick.list, trigger whether its trigger is held, and pan (-1 left to 1 right) "
				"and front (-1 rear to 1 front) where the joystick points. While the trigger is held, a deactivated "
				"joystick (joystick.set) or a focused channel without the surround panner changes nothing; with the "
				"trigger released the panner's automation is released. One press of the trigger is one undo step, "
				"named Joystick control, whose changes join the step until the trigger is released. Returns applied, "
				"whether the panner moved.",
				objectSchema({{"device", {{"type", "string"}, {"minLength", 1}}}, {"trigger", {{"type", "boolean"}}},
								 {"pan", {{"type", "number"}, {"minimum", -1}, {"maximum", 1}}},
								 {"front", {{"type", "number"}, {"minimum", -1}, {"maximum", 1}}}},
					{"device", "trigger"}),
				objectSchema({{"applied", {{"type", "boolean"}}}}, {"applied"}), false},
			"Joystick control",
			[joystick, &model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string id = parameters.at("device").get<std::string>();
				require(findDevice(*joystick, id) != nullptr, "no joystick " + id);
				const bool trigger = parameters.at("trigger").get<bool>();
				Joystick::Running& running = joystick->running[id];
				if (!trigger)
				{
					if (!std::exchange(running.held, false))
					{
						context.markUnchanged();
						return Json{{"applied", false}};
					}
					const ObjectId channel = std::exchange(running.channel, 0);
					const auto found = project.channels.find(channel);
					if (found == project.channels.end())
					{
						context.markUnchanged();
						return Json{{"applied", false}};
					}
					const Channel& current = found->second;
					const Json release = {{"controls",
						Json::array({Json{{"channel", channel}, {"pan", current.pan},
							{"surround", {{"front", current.sections.surround.front}}}}})}};
					const std::map<ObjectId, AutomationLane> before = lanesOf(project, current.track);
					model.runEdit("automation.release", project, release, context);
					if (sameLanes(before, lanesOf(project, current.track)))
						context.markUnchanged();
					return Json{{"applied", false}};
				}
				if (!joystick->isEnabled(id))
				{
					context.markUnchanged();
					return Json{{"applied", false}};
				}
				if (!running.held)
				{
					running.held = true;
					running.gesture = ++joystick->gestures;
					running.channel = pannerChannel(project, joystick->track);
				}
				const auto found = project.channels.find(running.channel);
				if (found == project.channels.end())
				{
					context.markUnchanged();
					return Json{{"applied", false}};
				}
				const ObjectId channel = running.channel;
				const double pan = parameters.value("pan", 0.0);
				const double front = parameters.value("front", 0.0);
				const Channel& current = found->second;
				if (current.pan == pan && current.sections.surround.front == front)
				{
					context.markUnchanged();
					return Json{{"applied", false}};
				}
				model.runEdit("channel.set", project,
					{{"channel", channel}, {"pan", pan}, {"surround", {{"front", front}}}}, context);
				return Json{{"applied", true}};
			},
			[joystick](const Json& parameters)
			{
				const std::string id = parameters.at("device").get<std::string>();
				const auto found = joystick->running.find(id);
				if (found == joystick->running.end() || found->second.gesture == 0)
					return std::string();
				return "joystick " + id + " " + std::to_string(found->second.gesture);
			});
	}
}
