// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/mackiecontrol.h"

#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/document/volumescale.h"
#include "engine/engine.h"
#include "engine/midi/mackiesurface.h"
#include "engine/time/timecode.h"
#include "platform/log.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::midi
{
	using namespace mackie;

	namespace
	{
		constexpr double g_valueTime = 2000.0; // ms: how long the display shows a value that was just changed
		constexpr double g_windSpeed = 4.0;   // REWIND and FAST FWD wind as the transport bar's buttons do: a second at
		constexpr double g_windDelay = 300.0; // once, and while held after this many ms, this many seconds a second
		constexpr double g_jogRelease = 300.0; // ms: the jog wheel's playback goes on this long after it last moved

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

		// The buttons that user commands can be assigned to: F1 to F8, the same with SHIFT, and the foot switches.
		const std::vector<std::string>& userButtons()
		{
			static const std::vector<std::string> buttons = []
			{
				std::vector<std::string> names;
				for (const char* prefix : {"F", "Shift+F"})
					for (int number = 1; number <= 8; ++number)
						names.push_back(prefix + std::to_string(number));
				names.insert(names.end(), {"FootSwitch1", "FootSwitch2"});
				return names;
			}();
			return buttons;
		}

		// A device's user commands: what its buttons run.
		const Json& commandsSchema()
		{
			static const Json target = objectSchema(
				{{"type", {{"type", "string"}, {"enum", {"command", "uiCommand"}}}},
					{"command", {{"type", "string"}, {"minLength", 1}}}, {"parameters", {{"type", "object"}}}},
				{"type", "command"});
			static const Json schema = {{"type", "array"}, {"maxItems", userButtons().size()},
				{"items",
					objectSchema({{"button", {{"type", "string"}, {"enum", userButtons()}}}, {"target", target}},
						{"button", "target"})}};
			return schema;
		}

		// One device's setup: its id, name, ports, Enable Auto Select and user commands.
		const Json& devicesSchema()
		{
			static const Json device =
				objectSchema({{"id", {{"type", "integer"}, {"minimum", 1}}}, {"name", {{"type", "string"}}},
								 {"input", {{"type", "string"}}}, {"output", {{"type", "string"}}},
								 {"autoSelect", {{"type", "boolean"}}}, {"relayClick", {{"type", "boolean"}}},
								 {"smartSwitchDelay", {{"type", "integer"}, {"minimum", 0}, {"maximum", 10000}}},
								 {"commands", commandsSchema()}},
					{"id", "name", "input", "output", "autoSelect", "relayClick", "smartSwitchDelay", "commands"});
			static const Json schema = {{"type", "array"}, {"maxItems", g_maxDevices}, {"items", device}};
			return schema;
		}

		Json deviceToJson(const Device& device)
		{
			return {{"id", device.id}, {"name", device.name}, {"input", device.input}, {"output", device.output},
				{"autoSelect", device.autoSelect}, {"relayClick", device.relayClick},
				{"smartSwitchDelay", device.smartSwitchDelay}, {"commands", device.commands}};
		}

		// What mackieControl.list returns: the devices and the session state.
		Json listOf(const Surface& mackie, const Project& project)
		{
			Json devices = Json::array();
			for (const Device& device : mackie.devices)
				devices.push_back(deviceToJson(device));
			// The selected channel's position among the mixer's channels, or null when it isn't among them.
			int position = -1;
			if (mackie.selected != 0)
			{
				const std::vector<ObjectId> channels = channelsOf(mackie, project);
				const auto found = std::find(channels.begin(), channels.end(), mackie.selected);
				if (found != channels.end())
					position = static_cast<int>(found - channels.begin());
			}
			return {{"devices", std::move(devices)}, {"bank", mackie.bank},
				{"selected", position >= 0 ? Json(position) : Json(nullptr)},
				{"mode", modeNames().at(static_cast<size_t>(mackie.mode))}, {"page", mackie.page},
				{"item", mackie.item}, {"flip", mackie.flip}};
		}

		Device* findDevice(Surface& mackie, int id)
		{
			for (Device& device : mackie.devices)
				if (device.id == id)
					return &device;
			return nullptr;
		}

		int nextId(const Surface& mackie)
		{
			int id = 1;
			for (const Device& device : mackie.devices)
				id = std::max(id, device.id + 1);
			return id;
		}

		void save(Surface& mackie, const Project& project, CommandContext& context)
		{
			Json devices = Json::array();
			for (const Device& device : mackie.devices)
				devices.push_back(deviceToJson(device));
			mackie.store.set("mackieControl.devices", std::move(devices));
			context.emit("mackieControl.changed", listOf(mackie, project));
		}

		std::vector<std::string> inputKeys(const Surface& mackie)
		{
			std::vector<std::string> keys;
			keys.reserve(mackie.devices.size());
			for (const Device& device : mackie.devices)
				keys.push_back(device.input);
			return keys;
		}

		// The automation lanes of a track or of a bus, to tell whether a release changed one of them.
		std::map<ObjectId, AutomationLane> lanesOf(const Project& project, ObjectId owner)
		{
			std::map<ObjectId, AutomationLane> lanes;
			for (const auto& [id, lane] : project.automation)
				if (automationOwner(lane) == owner)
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

		// A fader's release: its write pass punches out at the cursor, and a lane that a jump punched out while the
		// fader was held writes again from the next touch (pp. 885, 894). The control's values are ignored.
		// Returns whether the release changed a lane: the end of the pass is no part of the project, so a release
		// that ended none changed nothing.
		bool releaseFader(ProjectModel& model, Project& project, CommandContext& context, const Json& change)
		{
			Json control;
			ObjectId owner = 0;
			if (change.contains("bus"))
			{
				owner = change.at("bus").get<ObjectId>();
				control = {{"bus", owner}, {"volume", 0}};
			}
			else
			{
				const auto channel = project.channels.find(change.at("channel").get<ObjectId>());
				if (channel == project.channels.end())
					return false; // the channel is gone: nothing to let go of
				owner = channel->second.track;
				control = {{"channel", change.at("channel")}, {"target", change.at("target")}};
			}
			const std::map<ObjectId, AutomationLane> before = lanesOf(project, owner);
			try
			{
				model.runEdit(
					"automation.release", project, {{"controls", Json::array({std::move(control)})}}, context);
			}
			catch (const CommandError&) // NOLINT(bugprone-empty-catch): the lane is gone: nothing to let go of
			{
				return false;
			}
			return !sameLanes(before, lanesOf(project, owner));
		}

		// Lets go of what faders wrote before their device went away, so that in touch mode their passes punch out
		// (p. 894). A release that ends no pass records no undo step of its own.
		void releaseWritten(CommandContext& context, const std::vector<FaderWrite>& writes)
		{
			Json controls = Json::array();
			for (const FaderWrite& write : writes)
			{
				if (write.channel != 0)
					controls.push_back({{"channel", write.channel}, {"target", toJson(write.target)}});
				else if (write.bus != 0)
					controls.push_back({{"bus", write.bus}, {"volume", 0}});
			}
			if (controls.empty())
				return;
			try
			{
				context.call("automation.release", {{"controls", std::move(controls)}});
			}
			catch (const CommandError&) // NOLINT(bugprone-empty-catch): the channel or the bus is gone
			{
			}
		}

		// One change of the edit mackieControl.setChannels applies.
		void applyChange(ProjectModel& model, Project& project, CommandContext& context, const Json& change,
			int& applied, bool& released)
		{
			if (change.value("released", false))
			{
				if (releaseFader(model, project, context, change))
					released = true;
				return;
			}
			if (change.contains("bus"))
			{
				// The master fader: the main mix bus's volume, on the mixer's fader scale.
				Json set = {{"bus", change.at("bus")},
					{"volume", volumeAt(std::clamp(change.at("amount").get<double>(), 0.0, 1.0), project.maxVolume)}};
				set["held"] = change.value("held", false);
				if (isBus(project, change.at("bus").get<ObjectId>()))
				{
					model.runEdit("bus.set", project, set, context);
					++applied;
				}
				return;
			}
			if (change.contains("sendsAll"))
			{
				const ObjectId channelId = change.at("channel").get<ObjectId>();
				const auto channel = project.channels.find(channelId);
				if (channel == project.channels.end() || channel->second.format == ChannelFormat::None)
					return;
				Json sends = Json::array();
				for (uint8_t number = 1; number <= g_maxSends; ++number)
					sends.push_back({{"send", number}, {"on", change.at("sendsAll").get<bool>()}});
				model.runEdit("channel.set", project, {{"channel", channelId}, {"sends", std::move(sends)}}, context);
				++applied;
				return;
			}
			if (change.contains("cue"))
			{
				const ObjectId channelId = change.at("channel").get<ObjectId>();
				const auto found = project.channels.find(channelId);
				if (found == project.channels.end() || found->second.format == ChannelFormat::None)
					return;
				const std::string setting = change.at("setting").get<std::string>();
				const auto hasCue = [&project](int slot)
				{
					return std::any_of(project.cueMixes.begin(), project.cueMixes.end(),
						[slot](const CueMix& mix) { return mix.slot == slot; });
				};
				if (setting == "all")
				{
					Json sends = Json::array();
					for (const CueMix& mix : project.cueMixes)
						sends.push_back({{"cue", mix.slot}, {"on", change.at("value").get<bool>()}});
					if (sends.empty())
						return;
					model.runEdit(
						"channel.set", project, {{"channel", channelId}, {"cueSends", std::move(sends)}}, context);
					++applied;
					return;
				}
				const int slot = change.at("cue").get<int>();
				if (slot < 1 || slot > static_cast<int>(g_maxCueMixes) || !hasCue(slot))
					return;
				const CueSend& send = found->second.cueSends[static_cast<size_t>(slot - 1)];
				Json item = {{"cue", slot}};
				if (setting == "on" || setting == "preFader")
				{
					item[setting == "on" ? "on" : "preFader"] = change.at("value").get<bool>();
				}
				else if (setting == "level")
				{
					const std::string mode = change.at("mode").get<std::string>();
					const double amount = change.at("amount").get<double>();
					if (mode == "absolute")
					{
						item["level"] = volumeAt(std::clamp(amount, 0.0, 1.0), project.maxVolume);
					}
					else
					{
						const double position = volumePosition(
							std::clamp(send.level, g_minChannelVolume, project.maxVolume), project.maxVolume);
						item["level"] = volumeAt(std::clamp(position + (amount / 64.0), 0.0, 1.0), project.maxVolume);
					}
				}
				else if (setting == "pan")
				{
					const std::string mode = change.at("mode").get<std::string>();
					const double amount = change.at("amount").get<double>();
					item["pan"] = mode == "absolute" ? std::clamp((amount * 2.0) - 1.0, -1.0, 1.0)
													 : std::clamp(send.pan + (amount * 2.0 / 64.0), -1.0, 1.0);
				}
				else
				{
					return;
				}
				model.runEdit(
					"channel.set", project, {{"channel", channelId}, {"cueSends", Json::array({item})}}, context);
				++applied;
				return;
			}
			if (change.contains("route"))
			{
				const std::string route = change.at("route").get<std::string>();
				if (route != "input" && route != "output")
					return;
				// As channel.set takes it: an input bus, an output bus, a group, an effect or a folder channel (p.
				// 458).
				try
				{
					model.runEdit("channel.set", project,
						{{"channel", change.at("channel")}, {route, change.value("destination", ObjectId{0})}},
						context);
					++applied;
				}
				catch (const CommandError&) // NOLINT(bugprone-empty-catch): the channel or the destination is gone
				{
					// A channel that went away, a destination that did, or two routes of one call that together
					// make a loop: skip it, so that the rest of the batch still applies.
				}
				return;
			}
			if (change.contains("send"))
			{
				const ObjectId channelId = change.at("channel").get<ObjectId>();
				const auto found = project.channels.find(channelId);
				if (found == project.channels.end() || found->second.format == ChannelFormat::None)
					return;
				const int number = change.at("send").get<int>();
				if (number < 1 || number > static_cast<int>(g_maxSends))
					return;
				const Send& send = found->second.sends[static_cast<size_t>(number - 1)];
				const std::string setting = change.at("setting").get<std::string>();
				Json item = {{"send", number}};
				if (setting == "pan")
				{
					const double amount = change.at("amount").get<double>();
					item["pan"] = change.at("mode") == "absolute"
						? std::clamp((amount * 2.0) - 1.0, -1.0, 1.0)
						: std::clamp(send.pan + (amount * 2.0 / 64.0), -1.0, 1.0);
				}
				else if (setting == "destination")
				{
					item["destination"] = change.value("destination", ObjectId{0});
				}
				else
				{
					return;
				}
				try
				{
					model.runEdit(
						"channel.set", project, {{"channel", channelId}, {"sends", Json::array({item})}}, context);
					++applied;
				}
				catch (const CommandError&) // NOLINT(bugprone-empty-catch): a linked panner, a loop, a gone channel
				{
					// A send whose panner follows its channel's, a destination that would make a loop, or one that
					// went away: skip it, so that the rest of the batch still applies.
				}
				return;
			}
			if (change.contains("target"))
			{
				const double amount = change.at("amount").get<double>();
				Json set = {{"channel", change.at("channel")}, {"target", change.at("target")}};
				Json described;
				try
				{
					described = context.call("parameter.get", set).at("parameter");
				}
				catch (const CommandError&)
				{
					return; // the channel or the parameter is gone
				}
				if (!(described.at("maximum").get<double>() > described.at("minimum").get<double>()))
					return;
				const Scale scale(described);
				const double from = change.value("from", described.at("value").get<double>());
				set["value"] = change.at("mode") == "absolute" ? scale.value(amount) : scale.turned(from, amount);
				if (change.contains("from"))
					set["from"] = from; // the linked channels move from there too
				set["held"] = change.value("held", false);
				set["automate"] = true;
				model.runEdit("parameter.set", project, set, context);
				++applied;
				return;
			}
			// A channel's button: mute, solo, record arm, listen or monitor, as it is now switched to the other state.
			const ObjectId channelId = change.at("channel").get<ObjectId>();
			const auto channel = project.channels.find(channelId);
			if (channel == project.channels.end())
				return;
			const std::string state = change.at("state").get<std::string>();
			try
			{
				model.runEdit(
					"channel.set", project, {{"channel", channelId}, {state, change.at("value").get<bool>()}}, context);
				++applied;
			}
			catch (const CommandError&) // NOLINT(bugprone-empty-catch): the channel doesn't have that state
			{
				// Record arm on a group or effect channel, listen on a MIDI channel: skip it, as a parameter that
				// is gone, so that the rest of the batch still applies.
			}
		}

		// Whether a change sets one of a channel's sends, and has what its setting needs: a panning its mode and
		// amount, a destination the destination, which a change without one would silently disconnect.
		bool sendChange(const Json& change)
		{
			if (!change.contains("channel") || !change.contains("send") || !change.contains("setting"))
				return false;
			const std::string setting = change.at("setting").get<std::string>();
			if (setting == "pan")
				return change.contains("mode") && change.contains("amount");
			if (setting == "destination")
				return change.contains("destination");
			return false;
		}

		// And whether it sets where a channel records from or plays, with the destination: without one, the change
		// would silently disconnect the channel.
		bool routeChange(const Json& change)
		{
			return change.contains("channel") && change.contains("route") && change.contains("destination");
		}

		const char* cueSettingName(CueSetting setting)
		{
			switch (setting)
			{
			case CueSetting::Level:
				return "level";
			case CueSetting::On:
				return "on";
			case CueSetting::PreFader:
				return "preFader";
			case CueSetting::Pan:
				return "pan";
			case CueSetting::All:
				return "all";
			}
			return "";
		}

		// The commands parameter, one per button at most.
		Json userCommands(const Json& parameters)
		{
			Json commands = parameters.value("commands", Json::array());
			std::set<std::string> buttons;
			for (const Json& each : commands)
				require(buttons.insert(each.at("button").get<std::string>()).second,
					"the button " + each.at("button").get<std::string>() + " has two commands");
			return commands;
		}

		double steadyNow()
		{
			return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch())
				.count();
		}

		// Whether a user command switches something on or off, for the smart switch (reference manual p. 1081):
		// commands such as adding a marker or duplicating do something once.
		bool switchesSomething(const std::string& command)
		{
			if (command == "transport.toggle")
				return true;
			const size_t dot = command.find('.');
			const std::string name = dot == std::string::npos ? command : command.substr(dot + 1);
			return name.find("toggle") != std::string::npos || name.find("Toggle") != std::string::npos ||
				name.find("switch") != std::string::npos || name.find("Switch") != std::string::npos;
		}

		bool userCommandSwitches(const Device& device, const std::string& button)
		{
			for (const Json& each : device.commands)
				if (each.at("button") == button)
					return switchesSomething(each.at("target").at("command").get<std::string>());
			return false;
		}

		// The place a V-pot's click takes a cell that picks one of the places its audio can go, held at the first and
		// the last; cell.choices.size() when the cell has no choice now.
		size_t nextChoice(const Cell& cell, int clicks)
		{
			if (cell.choices.size() < 2)
				return cell.choices.size();
			size_t from = cell.choices.size();
			for (size_t i = 0; i < cell.choices.size(); ++i)
				if (cell.choices[i].id == cell.choice)
					from = i;
			// A place that isn't a choice, such as a bus's child or a plugin's side-chain input: a click to the right
			// goes on to the first destination, and one to the left back to none.
			if (from == cell.choices.size())
				return clicks < 0 ? 0 : 1;
			if (clicks < 0)
				return from == 0 ? 0 : from - 1;
			return std::min(from + 1, cell.choices.size() - 1);
		}

		// What the messages of one mackieControl.remoteInput do.
		class Input
		{
		public:
			Input(ProjectModel& model, Surface& surface, CommandContext& context)
				: m_model(model), m_surface(surface), m_context(context), m_project(model.project())
			{
				const auto time = context.parameters().find("time");
				m_surface.now = time != context.parameters().end() ? time->get<double>() : steadyNow();
			}

			void take(const Json& event);
			// Applies the changes of parameters and channels taken so far, before a command that comes after them.
			void flush();

		private:
			void fader(size_t index, int channel, int value);
			void turn(size_t index, int strip, int clicks);
			void push(size_t strip);
			void press(size_t index, int note);
			void stripButton(int first, size_t strip);
			void masterButton(int note);
			void transportButton(int note);
			void modeButton(int note);
			void navigationButton(int note);

			// Runs a command after the changes so far. What it refuses, such as to stop a locked recording, loses
			// none of the other messages.
			void run(const std::string& command, const Json& parameters = Json::object());
			void runInUi(const std::string& command, const Json& parameters = Json::object());
			// Presses and releases a key in the window that the app has active, as the keyboard's does, e.g. one of
			// the navigation buttons.
			void pressKeyInUi(const std::string& keys);
			void runUserCommand(const Device& device, const std::string& button);
			void pressCommand(size_t index, int note, const std::string& button);
			void releaseCommand(size_t index, int note);
			void toggle(ObjectId channel, const char* state, bool on);
			// A held fader's write, remembered so that its release lets go of it and of nothing else.
			void remember(int fader, const FaderWrite& write);
			void change(ObjectId channel, const ControlledParameter& parameter, const char* mode, double amount,
				bool held = false);
			void changeVolume(size_t strip, const char* mode, double amount, bool held = false);
			void touchFader(size_t index, int note, bool on);
			void selectAt(size_t position);
			void shiftBank(int delta);
			void showChannels(int button);
			void turnPage(int delta);
			void setMode(Mode mode);
			void switchRead();
			void switchWrite();
			void stop();
			void wind(int direction);
			void turnWheel(int clicks);
			void changed() { m_context.emit("mackieControl.changed", listOf(m_surface, m_project)); }
			// The display shows a V-pot's value for a while after it was moved.
			void showValue(size_t strip) { m_surface.edited[static_cast<int>(strip)] = m_surface.now + g_valueTime; }

			ProjectModel& m_model;
			Surface& m_surface;
			CommandContext& m_context;
			const Project& m_project;
			Json m_pending = Json::array();
		};

		void Input::flush()
		{
			if (m_pending.empty())
				return;
			const Json changes = {{"changes", std::exchange(m_pending, Json::array())}, {"time", m_surface.now}};
			m_context.call("mackieControl.setChannels", changes);
		}

		void Input::run(const std::string& command, const Json& parameters)
		{
			flush();
			try
			{
				m_context.call(command, parameters);
			}
			catch (const CommandError& error)
			{
				logging::warning("A Mackie Control button can't run {}: {}", command, error.what());
			}
		}

		void Input::runInUi(const std::string& command, const Json& parameters)
		{
			flush();
			m_context.emit("mackieControl.uiCommand", {{"command", command}, {"parameters", parameters}});
		}

		void Input::pressKeyInUi(const std::string& keys)
		{
			flush();
			m_context.emit("mackieControl.uiKey", {{"keys", keys}});
		}

		void Input::runUserCommand(const Device& device, const std::string& button)
		{
			for (const Json& each : device.commands)
				if (each.at("button") == button)
				{
					const Json& target = each.at("target");
					const Json parameters = target.value("parameters", Json::object());
					const auto command = target.at("command").get<std::string>();
					if (target.at("type") == "command")
						run(command, parameters);
					else
						runInUi(command, parameters);
					return;
				}
		}

		void Input::pressCommand(size_t index, int note, const std::string& button)
		{
			Device& device = m_surface.devices[index];
			if (device.smartSwitchDelay > 0 && userCommandSwitches(device, button))
				device.held[note] = {button, m_surface.now};
			runUserCommand(device, button);
		}

		// A user command's button went up: a smart switch held at least its delay switches back (p. 1081).
		void Input::releaseCommand(size_t index, int note)
		{
			Device& device = m_surface.devices[index];
			const auto found = device.held.find(note);
			if (found == device.held.end())
				return;
			const HeldCommand held = found->second;
			device.held.erase(found);
			if (device.smartSwitchDelay > 0 && m_surface.now - held.time >= device.smartSwitchDelay)
				runUserCommand(device, held.button);
		}

		void Input::toggle(ObjectId channel, const char* state, bool on)
		{
			m_pending.push_back({{"channel", channel}, {"state", state}, {"value", !on}});
		}

		// What a held fader wrote, once, so that its release lets go of it even when the strip shows another channel
		// or parameter by then (p. 894).
		void Input::remember(int fader, const FaderWrite& write)
		{
			std::vector<FaderWrite>& writes = m_surface.written[fader];
			if (std::find(writes.begin(), writes.end(), write) == writes.end())
				writes.push_back(write);
		}

		// Changes a parameter from the value that its automation plays, which the device shows, as the controls on the
		// screen do. Only the first change of a movement, which comes in many inputs: the next ones go on from the
		// value that it set, as the played value stays the same while the automation is read and not written.
		void Input::change(
			ObjectId channel, const ControlledParameter& parameter, const char* mode, double amount, bool held)
		{
			Json target = toJson(parameter.target);
			if (std::abs(m_surface.now - m_surface.movedAt) > g_remoteMovementPause)
				m_surface.moved.clear();
			m_surface.movedAt = m_surface.now;
			const bool first = m_surface.moved.emplace(channel, target.dump()).second;
			Json change = {{"channel", channel}, {"target", std::move(target)}, {"mode", mode}, {"amount", amount}};
			if (first && parameter.played)
				change["from"] = parameter.value;
			if (held)
				change["held"] = true; // a fader that is touched tells when it is let go (p. 894)
			m_pending.push_back(std::move(change));
		}

		// A fader's touch and release (notes 104 to 111, and the first device's master fader, 112): while it is held,
		// what the fader writes is held too, and the release punches its write pass out at the cursor (pp. 885, 894).
		// With Enable Auto Select a touch selects the strip's channel (p. 8).
		void Input::touchFader(size_t index, int note, bool on)
		{
			const bool master = note == NoteFaderTouch + static_cast<int>(g_strips);
			// Only the first device has the master section: its fader 9 moves the main mix (fader()), so other
			// devices' note 112 is nothing.
			if (master && index != 0)
				return;
			const size_t strip = static_cast<size_t>(g_strips * index) + static_cast<size_t>(note - NoteFaderTouch);
			const int fader = master ? g_masterFader : static_cast<int>(strip);
			// A touch that the device sends again while the fader is already held selects its channel again.
			if (on)
			{
				if (master)
					m_surface.masterTouched = true;
				else
					m_surface.touched.insert(fader);
				if (!master && m_surface.devices[index].autoSelect)
					selectAt(static_cast<size_t>(m_surface.bank) + strip);
				return;
			}
			if (master)
				m_surface.masterTouched = false;
			else
				m_surface.touched.erase(fader);
			// The release lets go of what this fader wrote with held, which its changes remembered: the strip may
			// show another channel or parameter by now, as a bank shift, a mode change or FLIP makes it, and its
			// lane's pass punches out where the cursor is now (touch mode), as a lane that a jump punched out while
			// the fader was held writes again from the next touch. A fader that wrote nothing lets nothing go.
			const auto written = m_surface.written.find(fader);
			if (written == m_surface.written.end())
				return;
			for (const FaderWrite& write : written->second)
			{
				if (write.channel != 0)
					m_pending.push_back(
						{{"channel", write.channel}, {"target", toJson(write.target)}, {"released", true}});
				else if (write.bus != 0)
					m_pending.push_back({{"bus", write.bus}, {"released", true}});
			}
			m_surface.written.erase(written);
		}

		// Changes the volume of the strip's channel, if it has one.
		void Input::changeVolume(size_t strip, const char* mode, double amount, bool held)
		{
			const ObjectId id = channelAt(m_surface, m_project, static_cast<size_t>(m_surface.bank) + strip);
			for (const ControlledParameter& parameter : m_model.controlledParameters(id))
				if (parameter.target.type == AutomationTargetType::Volume)
				{
					if (held)
						remember(static_cast<int>(strip), {id, 0, parameter.target});
					change(id, parameter, mode, amount, held);
				}
		}

		// Selects the channel at this position among the shown channels: the selected channel of the surface, kept by
		// its id so that it stays the selected one when tracks come and go around it, and announced for the project
		// window to select, on every press.
		void Input::selectAt(size_t position)
		{
			const auto found = m_project.channels.find(channelAt(m_surface, m_project, position));
			if (found == m_project.channels.end() || found->second.track == 0)
				return;
			m_surface.selected = found->first;
			m_surface.edited.clear();
			changed();
			m_context.emit("mackieControl.selected", {{"track", found->second.track}});
		}

		// Shifts the channel set by the given number of channels, held at the last channels.
		void Input::shiftBank(int delta)
		{
			const size_t count = channelsOf(m_surface, m_project).size();
			const int most = count > m_surface.width() ? static_cast<int>(count - m_surface.width()) : 0;
			const int bank = std::clamp(m_surface.bank + delta, 0, most);
			if (bank == m_surface.bank)
				return;
			m_surface.bank = bank;
			m_surface.edited.clear();
			for (Device& device : m_surface.devices)
				device.sent.clear(); // the strips show other channels now
			changed();
		}

		// SHIFT with one of the right FADER BANKS section's buttons: the channel set shows one channel type (Remote
		// Control Devices pp. 10-11).
		void Input::showChannels(int button)
		{
			switch (button)
			{
			case 0:
			case 7:
				m_surface.shown.reset();
				break;
			case 1:
				m_surface.shown = TrackType::Audio;
				break;
			case 2:
				m_surface.shown = TrackType::Group;
				break;
			case 3:
				m_surface.shown = TrackType::Effect;
				break;
			case 4:
				m_surface.shown = TrackType::Instrument;
				break;
			case 5:
				m_surface.shown = TrackType::Midi;
				break;
			default: // the busses aren't channels of the channel set
				return;
			}
			m_surface.bank = 0;
			m_surface.edited.clear();
			changed();
		}

		void Input::turnPage(int delta)
		{
			// SHIFT goes to the first or the last page (p. 16), where pageOf holds it.
			const int pages = pageOf(m_model, m_surface).pages;
			m_surface.page = std::clamp(m_surface.page + (m_surface.shift ? delta * pages : delta), 0, pages - 1);
			m_surface.edited.clear();
			m_surface.pushed.clear();
			changed();
		}

		void Input::setMode(Mode mode)
		{
			// SHIFT and LAST or SENDS again goes on to the next send (pp. 22, 24).
			if ((mode == Mode::ChannelSends || mode == Mode::CueSends) && m_surface.mode == mode)
			{
				const int count =
					mode == Mode::ChannelSends ? static_cast<int>(g_maxSends) : static_cast<int>(g_maxCueMixes);
				m_surface.item = (m_surface.item + 1) % count;
				m_surface.edited.clear();
			}
			else
			{
				m_surface.setMode(mode);
			}
			changed();
		}

		void Input::fader(size_t index, int channel, int value)
		{
			const double amount = static_cast<double>(value) / g_faderRange;
			// The faders are a closed servo loop: the host sends each fader message back, so forget what the device
			// last got and let the feedback send the position that is really there, also when this changed nothing.
			Device& device = m_surface.devices[index];
			if (channel == 8 && index == 0)
			{
				device.sent.erase("master");
				const ObjectId bus = mainMix(m_project);
				Json move = {{"bus", bus}, {"mode", "absolute"}, {"amount", amount}};
				if (m_surface.masterTouched)
				{
					move["held"] = true; // the touch tells when the fader is let go (p. 894)
					remember(g_masterFader, {0, bus, {}});
				}
				m_pending.push_back(std::move(move));
				return;
			}
			if (channel >= static_cast<int>(g_strips))
				return;
			device.sent.erase("fader:" + std::to_string(channel));
			const size_t strip = (g_strips * index) + static_cast<size_t>(channel);
			const bool held = m_surface.touched.count(static_cast<int>(strip)) != 0;
			if (m_surface.flip)
			{
				const Page page = pageOf(m_model, m_surface);
				const Cell& cell = page.cells[strip];
				if (cell.kind == Cell::Kind::Parameter)
				{
					if (held)
						remember(static_cast<int>(strip), {cell.channel, 0, cell.parameter.target});
					change(cell.channel, cell.parameter, "absolute", amount, held);
					showValue(strip);
				}
				else if (cell.kind == Cell::Kind::AllSends)
				{
					m_pending.push_back({{"channel", cell.channel}, {"sendsAll", amount > 0.5}});
					showValue(strip);
				}
				else if (cell.kind == Cell::Kind::CueSend)
				{
					Json change = {{"channel", cell.channel}, {"cue", cell.cue}};
					change["setting"] = cueSettingName(cell.cueSetting);
					if (cell.cueSetting == CueSetting::Level || cell.cueSetting == CueSetting::Pan)
					{
						change["mode"] = "absolute";
						change["amount"] = amount;
					}
					else
					{
						change["value"] = amount > 0.5;
					}
					m_pending.push_back(std::move(change));
					showValue(strip);
				}
				else if (cell.kind == Cell::Kind::SendPan)
				{
					m_pending.push_back({{"channel", cell.channel}, {"send", cell.send}, {"setting", "pan"},
						{"mode", "absolute"}, {"amount", amount}});
					showValue(strip);
				}
				else if (cell.kind == Cell::Kind::Choice && !cell.choices.empty())
				{
					// The fader stands where the choice is among the places the cell can go.
					const size_t to = std::min(cell.choices.size() - 1,
						static_cast<size_t>(std::lround(amount * static_cast<double>(cell.choices.size() - 1))));
					if (cell.choices[to].id != cell.choice)
					{
						Json change = {{"channel", cell.channel}, {"setting", "destination"},
							{"destination", cell.choices[to].id}};
						if (cell.send != 0)
							change["send"] = cell.send;
						else
							change["route"] = cell.input ? "input" : "output";
						m_pending.push_back(std::move(change));
						showValue(strip);
					}
				}
				return;
			}
			changeVolume(strip, "absolute", amount, held);
		}

		void Input::turn(size_t index, int strip, int clicks)
		{
			const size_t at = (g_strips * index) + static_cast<size_t>(strip);
			if (m_surface.flip)
			{
				changeVolume(at, "clicks", clicks);
				return;
			}
			Page page = pageOf(m_model, m_surface);
			if (page.cells[at].kind == Cell::Kind::Choice)
			{
				// A turn of a choice counts from the project as the turns before it in this call left it.
				flush();
				page = pageOf(m_model, m_surface);
			}
			const Cell& cell = page.cells[at];
			switch (cell.kind)
			{
			case Cell::Kind::Parameter:
				change(cell.channel, cell.parameter, "clicks", clicks);
				showValue(at);
				break;
			case Cell::Kind::Item:
				m_surface.item = std::clamp(m_surface.item + (clicks < 0 ? -1 : 1), 0, page.items - 1);
				changed();
				break;
			case Cell::Kind::Active:
				if (cell.on != (clicks > 0))
					run("plugin.set", {{"slot", cell.slot}, {"active", clicks > 0}});
				break;
			case Cell::Kind::Monitor:
				toggle(cell.channel, "monitor", clicks < 0);
				showValue(at);
				break;
			case Cell::Kind::AllSends:
				m_pending.push_back({{"channel", cell.channel}, {"sendsAll", clicks > 0}});
				showValue(at);
				break;
			case Cell::Kind::CueSend:
			{
				Json change = {{"channel", cell.channel}, {"cue", cell.cue}};
				change["setting"] = cueSettingName(cell.cueSetting);
				if (cell.cueSetting == CueSetting::Level || cell.cueSetting == CueSetting::Pan)
				{
					change["mode"] = "clicks";
					change["amount"] = clicks;
				}
				else
				{
					change["value"] = clicks > 0;
				}
				m_pending.push_back(std::move(change));
				showValue(at);
				break;
			}
			case Cell::Kind::SendPan:
				m_pending.push_back({{"channel", cell.channel}, {"send", cell.send}, {"setting", "pan"},
					{"mode", "clicks"}, {"amount", clicks}});
				showValue(at);
				break;
			case Cell::Kind::Choice:
			{
				// The next or the previous place that it can go, held at the first and the last.
				const size_t to = nextChoice(cell, clicks);
				if (to == cell.choices.size() || cell.choices[to].id == cell.choice)
					break;
				Json change = {
					{"channel", cell.channel}, {"setting", "destination"}, {"destination", cell.choices[to].id}};
				if (cell.send != 0)
					change["send"] = cell.send;
				else
					change["route"] = cell.input ? "input" : "output";
				m_pending.push_back(std::move(change));
				showValue(at);
				break;
			}
			case Cell::Kind::None:
				break;
			}
		}

		// A V-pot's push: with the standard panner the channel's monitoring (p. 12), with the equalizer on one page the
		// V-pot's other parameter, the quality or the band's switch (p. 33).
		void Input::push(size_t strip)
		{
			const auto at = static_cast<int>(strip);
			if (m_surface.mode == Mode::Pan)
			{
				const ObjectId id = channelAt(m_surface, m_project, static_cast<size_t>(m_surface.bank) + strip);
				if (const auto found = m_project.channels.find(id); found != m_project.channels.end())
					toggle(id, "monitor", found->second.monitor);
			}
			else if (m_surface.mode == Mode::Eq)
			{
				if (m_surface.pushed.erase(at) == 0)
					m_surface.pushed.insert(at);
				m_surface.edited.erase(at);
				changed();
			}
		}

		// A strip's button: first is the note of the first strip's, and strip counts over the surface.
		void Input::stripButton(int first, size_t strip)
		{
			const size_t position = static_cast<size_t>(m_surface.bank) + strip;
			const auto found = m_project.channels.find(channelAt(m_surface, m_project, position));
			if (first == NoteVpotPush)
				push(strip);
			else if (found == m_project.channels.end())
				return;
			else if (first == NoteSelect)
				selectAt(position);
			else if (first == NoteMute)
				toggle(found->first, "mute", found->second.mute);
			else if (first == NoteRec)
				toggle(found->first, "recordEnable", found->second.recordEnable);
			else if (m_surface.soloListens)
				toggle(found->first, "listen", found->second.listen);
			else
				toggle(found->first, "solo", found->second.solo);
		}

		void Input::press(size_t index, int note)
		{
			if (note < NoteFirst)
			{
				stripButton(note - (note % static_cast<int>(g_strips)),
					(g_strips * index) + (static_cast<size_t>(note) % g_strips));
			}
			else if (note >= NoteFunction && note < NoteFaderBank)
			{
				pressCommand(
					index, note, (m_surface.shift ? "Shift+F" : "F") + std::to_string(note - NoteFunction + 1));
			}
			else if (note == NoteFootSwitch || note == NoteFootSwitch + 1)
			{
				pressCommand(index, note, "FootSwitch" + std::to_string(note - NoteFootSwitch + 1));
			}
			else if (note == NoteScrub)
			{
				m_surface.jog = !m_surface.jog;
				m_surface.jogUntil = 0.0;
				changed();
			}
			else if (note >= NoteFaderBank && note < NoteUndo)
			{
				if (m_surface.shift)
					showChannels(note - NoteFaderBank);
			}
			else if (note >= NoteLeft && note <= NoteRecord)
			{
				transportButton(note);
			}
			else if (note >= NoteUp && note <= NoteZoom)
			{
				navigationButton(note);
			}
			else
			{
				modeButton(note);
				masterButton(note);
			}
		}

		// The buttons that assign the V-pots, some to something else with SHIFT.
		void Input::modeButton(int note)
		{
			struct Assignment
			{
				int note;
				Mode mode;
				Mode shifted;
			};
			constexpr std::array<Assignment, 9> assignments{{{NoteFirst, Mode::Routing, Mode::Routing},
				{NoteLast, Mode::Sends, Mode::ChannelSends}, {NotePan, Mode::Pan, Mode::Pan},
				{NotePlugins, Mode::Inserts, Mode::QuickControls}, {NoteEq, Mode::Eq, Mode::EqPages},
				{NoteDynamics, Mode::Strip, Mode::Strip}, {NoteSends, Mode::EffectInserts, Mode::CueSends},
				{NoteInstrument, Mode::Instrument, Mode::Instruments},
				{NoteMaster, Mode::MasterInserts, Mode::QuickControls}}};
			for (const Assignment& each : assignments)
				if (each.note == note)
					setMode(m_surface.shift ? each.shifted : each.mode);
		}

		void Input::masterButton(int note)
		{
			const bool shift = m_surface.shift;
			const int channels = shift ? 1 : static_cast<int>(g_strips);
			switch (note)
			{
			case NoteBankLeft:
				shiftBank(-channels);
				break;
			case NoteBankRight:
				shiftBank(channels);
				break;
			case NoteChannelLeft:
				turnPage(-1);
				break;
			case NoteChannelRight:
				turnPage(1);
				break;
			case NoteFlip:
				m_surface.flip = !m_surface.flip;
				changed();
				break;
			case NoteNameValue:
				m_surface.values = !m_surface.values;
				changed();
				break;
			case NoteTimeFormat:
				if (shift)
				{
					m_surface.meters = !m_surface.meters;
					changed();
					break;
				}
				m_surface.timecode = !m_surface.timecode;
				run("project.setTimeFormat", {{"timeFormat", m_surface.timecode ? "timecode" : "barsBeats"}});
				changed();
				break;
			case NoteMotors:
				m_surface.motors = !m_surface.motors;
				for (Device& device : m_surface.devices) // the faders move to where they belong (p. 9)
				{
					for (size_t strip = 0; strip < g_strips; ++strip)
						device.sent.erase("fader:" + std::to_string(strip));
					device.sent.erase("master");
				}
				changed();
				break;
			case NoteProject:
				if (!shift)
				{
					runInUi("window.project"); // the project window to the front (p. 50)
					break;
				}
				m_surface.soloListens = !m_surface.soloListens;
				changed();
				break;
			case NoteUndo:
				if (shift)
					runInUi("window.history");
				else
					run("history.undo");
				break;
			case NoteRedo:
				run("history.redo");
				break;
			case NoteSave:
				runInUi(shift ? "file.saveNewVersion" : "file.save");
				break;
			case NoteRevert:
				runInUi("file.revert");
				break;
			case NoteRead:
				if (shift)
					run("automation.switchAll", {{"toggle", "read"}});
				else
					switchRead();
				break;
			case NoteWrite:
				if (shift)
					run("automation.switchAll", {{"toggle", "write"}});
				else
					switchWrite();
				break;
			case NoteMixer:
				if (shift)
					run("channel.deactivateAll", {{"state", "listen"}});
				else
					runInUi("window.mixer");
				break;
			case NoteEdit:
				if (shift) // closes the active window (p. 51)
					runInUi("window.closeActive");
				else
					runInUi("window.channelSettingsToggle");
				break;
			case NoteSoloDefeat:
				run("channel.deactivateAll", {{"state", shift ? "mute" : "solo"}});
				break;
			default:
				break;
			}
		}

		void Input::switchWrite()
		{
			const auto channel = m_project.channels.find(m_surface.selected);
			if (channel == m_project.channels.end())
				return;
			const Track& track = m_project.trackById.at(channel->second.track);
			run("track.set", {{"track", track.id}, {"writeAutomation", !track.writeAutomation}});
		}

		// READ: turns the reading of the selected track's automation off while any of its lanes reads, else on, in one
		// step.
		void Input::switchRead()
		{
			const auto channel = m_project.channels.find(m_surface.selected);
			if (channel == m_project.channels.end())
				return;
			std::vector<ObjectId> lanes;
			bool reads = false;
			for (const auto& [id, lane] : m_project.automation)
				if (lane.track == channel->second.track)
				{
					lanes.push_back(id);
					reads = reads || lane.read;
				}
			Json commands = Json::array();
			for (const ObjectId id : lanes)
				commands.push_back(
					{{"command", "automationLane.set"}, {"parameters", {{"lane", id}, {"read", !reads}}}});
			if (!commands.empty())
				run("history.transaction", {{"description", "Read Automation"}, {"commands", std::move(commands)}});
		}

		void Input::transportButton(int note)
		{
			const bool shift = m_surface.shift;
			const bool left = note == NoteLeft || note == NoteRewind;
			switch (note)
			{
			case NoteLeft:
			case NoteRight:
				if (shift)
					run("transport.set", {{left ? "left" : "right", "cursor"}});
				else
					run("transport.locate", {{"target", left ? "leftLocator" : "rightLocator"}});
				break;
			case NoteCycle:
				run("transport.toggle", {{"setting", "cycle"}});
				break;
			case NotePunch:
				run("transport.toggle", {{"setting", "punchIn"}});
				break;
			case NotePrevious:
				run("marker.locatePrevious");
				break;
			case NoteAdd:
				run("marker.add");
				break;
			case NoteNext:
				run("marker.locateNext");
				break;
			case NoteRewind:
			case NoteFastForward:
				if (shift)
					run("transport.locate", {{"target", left ? "projectStart" : "projectEnd"}});
				else
					wind(left ? -1 : 1);
				break;
			case NoteStop:
				m_surface.jogPlayback = false;
				m_surface.jogUntil = 0.0;
				stop();
				break;
			case NotePlay:
				m_surface.jogPlayback = false;
				m_surface.jogUntil = 0.0;
				run("transport.play");
				break;
			case NoteRecord:
				m_surface.jogPlayback = false;
				m_surface.jogUntil = 0.0;
				run("transport.toggle", {{"setting", "record"}});
				break;
			default:
				break;
			}
		}

		// STOP, or while the transport stands, back to where playback started (p. 46).
		void Input::stop()
		{
			flush();
			const Json transport = m_context.call("transport.get");
			if (transport.at("playing").get<bool>() || transport.at("countingIn").get<bool>() ||
				transport.at("recordWaiting").get<bool>())
				run("transport.stop");
			else
				run("transport.locate", {{"position", transport.at("start")}});
		}

		// The navigation buttons move the selection or zoom where the focus is, as the arrow keys do, in the window
		// that the app has active (pp. 51-52): they press the keys themselves, so that a focused editor, the edit
		// history, a list or a key the user bound differently all follow. In zoom mode they zoom instead.
		void Input::navigationButton(int note)
		{
			const size_t index = static_cast<size_t>(note - NoteUp);
			if (note == NoteZoom)
			{
				m_surface.zoom = !m_surface.zoom;
				changed();
				return;
			}
			if (m_surface.zoom)
			{
				constexpr std::array<const char*, 4> zooms{
					"zoom.outVertically", "zoom.inVertically", "zoom.out", "zoom.in"};
				runInUi(zooms.at(index));
				return;
			}
			constexpr std::array<const char*, 4> arrows{"Up", "Down", "Left", "Right"};
			pressKeyInUi(arrows.at(index));
		}

		void Input::wind(int direction)
		{
			m_surface.winding = direction;
			m_surface.woundAt = m_surface.now + g_windDelay;
			run("transport.locate", {{"by", direction}});
		}

		// The transport wheel moves the cursor by a sixteenth note a click, or by a frame while the time display shows
		// timecode: the display's own steps.
		void Input::turnWheel(int clicks)
		{
			flush();
			const Json transport = m_context.call("transport.get");
			const auto position = transport.at("position").get<time::Samples>();
			const bool jogging = m_surface.jog;
			const bool moving = m_surface.jogPlayback || m_surface.now <= m_surface.jogUntil;
			const time::Samples from = jogging && moving ? m_surface.jogPosition : position;
			time::Samples to = 0;
			if (m_surface.timecode)
				to = from + std::llround(clicks * m_project.sampleRate / time::realRate(m_project.setup.frameRate));
			else
				to = m_project.tempo.toSamples(
					m_project.tempo.toTicks(from, m_project.sampleRate) + (clicks * (time::g_ticksPerQuarter / 4)),
					m_project.sampleRate);
			to = std::max(to, time::Samples{0});
			run("transport.locate", {{"position", to}});
			if (!jogging)
				return;
			// The jog function hears playback while the wheel moves (p. 47): start it, and stop it after the wheel
			// stands still. While it moves, the clicks count from where the wheel last put the cursor, not from where
			// playback ran on in between.
			m_surface.jogPosition = to;
			if (!transport.at("playing").get<bool>())
			{
				m_context.call("transport.play");
				m_surface.jogPlayback = true;
			}
			m_surface.jogUntil = m_surface.now + g_jogRelease;
		}

		void Input::take(const Json& event)
		{
			// The device whose input port the message came from; without a port, the first device.
			size_t index = 0;
			const std::vector<Device>& devices = m_surface.devices;
			if (const auto port = event.find("port"); port != event.end())
				while (index < devices.size() &&
					(devices[index].input.empty() || port->get<uint64_t>() != chordPadPortHash(devices[index].input)))
					++index;
			if (index >= devices.size())
				return;
			const int channel = event.at("channel").get<int>();
			const int data1 = event.at("data1").get<int>();
			const int data2 = event.at("data2").get<int>();
			const int clicks = (data2 & 0x40) != 0 ? -(data2 & 0x3F) : data2 & 0x3F; // of a V-pot or the wheel
			const auto strips = static_cast<int>(g_strips);
			switch (event.at("status").get<int>())
			{
			case 0xE0: // a fader's position, 14 bits
				fader(index, channel, data1 | (data2 << 7));
				break;
			case 0xB0:
				if (clicks == 0)
					break;
				if (data1 >= ControllerVpot && data1 < ControllerVpot + strips)
					turn(index, data1 - ControllerVpot, clicks);
				else if (data1 == ControllerWheel)
					turnWheel(clicks);
				break;
			case 0x90:
			case 0x80: // the buttons, as note on and off
			{
				const bool on = event.at("status") == 0x90 && data2 > 0;
				if (data1 == NoteShift)
				{
					m_surface.shift = on;
				}
				else if (!on && (data1 == NoteRewind || data1 == NoteFastForward))
				{
					m_surface.winding = 0;
				}
				else if (data1 >= NoteFaderTouch && data1 <= NoteFaderTouch + static_cast<int>(g_strips))
				{
					// A fader's touch and release (notes 104 to 111, and the master fader's 112, p. 8): it tells
					// exactly how long the fader is held, for touch automation (pp. 885, 894).
					touchFader(index, data1, on);
				}
				else if (!on)
				{
					releaseCommand(index, data1);
				}
				else if (on)
				{
					press(index, data1);
				}
				break;
			}
			default:
				break;
			}
		}
	}

	void registerMackieControlCommands(ProjectModel& model, Engine& engine,
		const std::function<void(const std::vector<std::string>&)>& openInputs,
		const std::function<void(RemoteDisplay)>& setDisplay)
	{
		const auto mackie = std::make_shared<Surface>(engine.settingsDirectory());
		// How often the engine runs mackieControl.refresh: all the time while a device has an output, for the time
		// display, the level meters and the SIGNAL LEDs, the values that go from the display and held buttons; also
		// while a held button winds or the jog wheel plays, with or without an output.
		const auto followDisplay = [mackie, setDisplay]
		{
			const bool shows = std::any_of(mackie->devices.begin(), mackie->devices.end(),
				[](const Device& device) { return !device.output.empty(); });
			if (shows || mackie->winding != 0 || mackie->jogPlayback)
				setDisplay(RemoteDisplay::Always);
			else
				setDisplay(RemoteDisplay::Off);
		};
		const auto setInputs = [openInputs, followDisplay](const std::vector<std::string>& keys)
		{
			openInputs(keys);
			followDisplay();
		};
		setInputs(inputKeys(*mackie));
		const Json listResult = objectSchema(
			{{"devices", devicesSchema()}, {"bank", {{"type", "integer"}, {"minimum", 0}}},
				{"selected", {{"type", {"integer", "null"}}, {"minimum", 0}}},
				{"mode", {{"type", "string"}, {"enum", modeNames()}}}, {"page", {{"type", "integer"}, {"minimum", 0}}},
				{"item", {{"type", "integer"}, {"minimum", 0}}}, {"flip", {{"type", "boolean"}}}},
			{"devices", "bank", "selected", "mode", "page", "item", "flip"});
		const Json deviceParameter = {{"type", "integer"}, {"minimum", 1}};
		engine.registerCommand(
			{"mackieControl.list", 1,
				"The Mackie Control protocol's remote devices (docs/features/mackie-control.md): devices, each with "
				"its "
				"id, name, input and output MIDI ports (keys backend/in/id and backend/out/id, empty for none), "
				"autoSelect (Enable Auto Select: touching a fader selects its channel), relayClick (Relay Click, p. "
				"46) "
				"and smartSwitchDelay (Smart Switch Delay in ms, p. 1081); bank, the channel set's first "
				"channel as a position among the mixer's channels (the tracks that have a channel, in the track list's "
				"order, from 0; only those of the type that SHIFT and a button of the right FADER BANKS section "
				"chose); "
				"selected, the selected channel's position or null; mode, what the V-pots are assigned to, with its "
				"page "
				"and item, the send, insert, module or instrument it shows, both from 0; and flip, whether the faders "
				"and the V-pots have switched their functions. The devices' setups with their user commands (commands, "
				"mackieControl.set) are saved globally in the settings folder; the rest is session state.",
				objectSchema(Json::object()), listResult, true},
			[mackie, &model](CommandContext&) { return listOf(*mackie, model.project()); });
		engine.registerCommand(
			{"mackieControl.add", 1,
				"Adds a Mackie Control device (a main unit or an extender: its eight strips follow the devices before "
				"it, as one continuous surface) with the given input and output MIDI ports (keys backend/in/id and "
				"backend/out/id, empty for none), name (\"Mackie Control N\" by default), autoSelect, relayClick, "
				"smartSwitchDelay and commands (see mackieControl.set). At most 8 devices. It is "
				"saved globally in the settings folder, not in the project; emits mackieControl.changed and returns "
				"the list (mackieControl.list).",
				objectSchema(
					{{"input", {{"type", "string"}}}, {"output", {{"type", "string"}}}, {"name", {{"type", "string"}}},
						{"autoSelect", {{"type", "boolean"}}}, {"relayClick", {{"type", "boolean"}}},
						{"smartSwitchDelay", {{"type", "integer"}, {"minimum", 0}, {"maximum", 10000}}},
						{"commands", commandsSchema()}},
					{}),
				listResult, false},
			[mackie, setInputs, &model](CommandContext& context)
			{
				require(mackie->devices.size() < g_maxDevices, "at most " + std::to_string(g_maxDevices) + " devices");
				const Json& parameters = context.parameters();
				Device device;
				device.id = nextId(*mackie);
				device.name = parameters.value("name", "Mackie Control " + std::to_string(device.id));
				device.input = parameters.value("input", "");
				device.output = parameters.value("output", "");
				device.autoSelect = parameters.value("autoSelect", false);
				device.relayClick = parameters.value("relayClick", false);
				device.smartSwitchDelay = parameters.value("smartSwitchDelay", 0);
				device.commands = userCommands(parameters);
				mackie->devices.push_back(device);
				save(*mackie, model.project(), context);
				setInputs(inputKeys(*mackie));
				return listOf(*mackie, model.project());
			});
		engine.registerCommand(
			{"mackieControl.remove", 1,
				"Removes the Mackie Control device with this id. It is saved globally in the settings folder; emits "
				"mackieControl.changed and returns the list (mackieControl.list).",
				objectSchema({{"device", deviceParameter}}, {"device"}), listResult, false},
			[mackie, setInputs, &model](CommandContext& context)
			{
				const int id = context.parameters().at("device").get<int>();
				const Device* found = findDevice(*mackie, id);
				require(found != nullptr, "no device " + std::to_string(id));
				mackie->devices.erase(std::find_if(mackie->devices.begin(), mackie->devices.end(),
					[id](const Device& device) { return device.id == id; }));
				// The channel set's strips move up: everything the devices show is sent again.
				for (Device& device : mackie->devices)
				{
					device.sent.clear();
					device.meterMode = -1;
				}
				mackie->bank = 0;
				mackie->selected = 0;
				// The device that went away held its faders, and the strips move up: no other fader counts as held,
				// and what they wrote is let go of, so that in touch mode their passes punch out.
				mackie->releaseButtons();
				releaseWritten(context, mackie->takeWritten());
				save(*mackie, model.project(), context);
				setInputs(inputKeys(*mackie));
				return listOf(*mackie, model.project());
			});
		engine.registerCommand(
			{"mackieControl.set", 1,
				"Changes the Mackie Control device with this id: name, input and output MIDI ports (keys "
				"backend/in/id and backend/out/id, empty for none), autoSelect (Enable Auto Select), relayClick (the "
				"device's own relay click at the main transport buttons, reference manual p. 46), smartSwitchDelay "
				"(ms, 0 for never, reference manual p. 1081: a user command that switches something, held at least "
				"this long, switches back when it is released) and commands, the "
				"user commands of its buttons (reference manual pp. 1081-1082): each has a button, F1 to F8, the same "
				"with Shift+ or FootSwitch1 and FootSwitch2, and a target, {type: \"command\", command, parameters} "
				"for "
				"an engine command, or {type: \"uiCommand\", command, parameters} for one of the user interface that a "
				"key command can run, which the event mackieControl.uiCommand hands on. It is saved "
				"globally in the settings folder; emits mackieControl.changed and returns the list "
				"(mackieControl.list). Messages of an input that another device now has are ignored, and everything "
				"the "
				"device shows is sent again.",
				objectSchema({{"device", deviceParameter}, {"name", {{"type", "string"}}},
								 {"input", {{"type", "string"}}}, {"output", {{"type", "string"}}},
								 {"autoSelect", {{"type", "boolean"}}}, {"relayClick", {{"type", "boolean"}}},
								 {"smartSwitchDelay", {{"type", "integer"}, {"minimum", 0}, {"maximum", 10000}}},
								 {"commands", commandsSchema()}},
					{"device"}),
				listResult, false},
			[mackie, setInputs, followDisplay, &model](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const int id = parameters.at("device").get<int>();
				Device* device = findDevice(*mackie, id);
				require(device != nullptr, "no device " + std::to_string(id));
				const bool inputChanged = parameters.contains("input") && parameters.at("input") != device->input;
				const bool outputChanged = parameters.contains("output") && parameters.at("output") != device->output;
				if (parameters.contains("name"))
					device->name = parameters.at("name").get<std::string>();
				if (inputChanged)
				{
					device->input = parameters.at("input").get<std::string>();
					// The messages of a held fader come no more: it counts as released, and what it wrote is let go
					// of, as when its device is removed.
					mackie->releaseButtons();
					releaseWritten(context, mackie->takeWritten());
				}
				if (parameters.contains("output"))
					device->output = parameters.at("output").get<std::string>();
				if (outputChanged)
					device->meterMode = -1;
				if (parameters.contains("autoSelect"))
					device->autoSelect = parameters.at("autoSelect").get<bool>();
				if (parameters.contains("relayClick"))
					device->relayClick = parameters.at("relayClick").get<bool>();
				if (parameters.contains("smartSwitchDelay"))
					device->smartSwitchDelay = parameters.at("smartSwitchDelay").get<int>();
				if (parameters.contains("commands"))
					device->commands = userCommands(parameters);
				device->sent.clear();
				save(*mackie, model.project(), context);
				if (inputChanged)
					setInputs(inputKeys(*mackie));
				followDisplay(); // the output may have come or gone
				return listOf(*mackie, model.project());
			});
		engine.registerCommand(
			{"mackieControl.reset", 1,
				"Resets the Mackie Control device with this id, as after the communication with it was interrupted "
				"(reference manual p. 1080): everything the channel set shows is sent to its output again. Emits "
				"mackieControl.changed and returns the list (mackieControl.list).",
				objectSchema({{"device", deviceParameter}}, {"device"}), listResult, false},
			[mackie, &model](CommandContext& context)
			{
				const int id = context.parameters().at("device").get<int>();
				Device* device = findDevice(*mackie, id);
				require(device != nullptr, "no device " + std::to_string(id));
				device->sent.clear();
				device->meterMode = -1;
				context.emit("mackieControl.changed", listOf(*mackie, model.project()));
				return listOf(*mackie, model.project());
			});
		engine.registerCommand(
			{"mackieControl.select", 1,
				"Selects the channel of this track on the Mackie Control devices (docs/features/mackie-control.md), as "
				"the project window does, so that the SELECT buttons' LEDs follow the selection made there: the app "
				"calls it when the track selection changes. track is the selected track, or null for none; a track "
				"without a channel selects nothing. A SELECT button press announces mackieControl.selected again, "
				"whatever the selection is now. Emits mackieControl.changed and returns the list "
				"(mackieControl.list).",
				objectSchema({{"track", {{"type", {"integer", "null"}}, {"minimum", 1}}}}, {}), listResult, false},
			[mackie, &model](CommandContext& context)
			{
				const Project& project = model.project();
				const Json& parameters = context.parameters();
				ObjectId channel = 0;
				if (parameters.contains("track") && !parameters.at("track").is_null())
				{
					const ObjectId track = parameters.at("track").get<ObjectId>();
					const auto found = project.trackById.find(track);
					require(found != project.trackById.end(), "no track " + std::to_string(track));
					channel = found->second.channel;
				}
				mackie->selected = channel;
				context.emit("mackieControl.changed", listOf(*mackie, project));
				return listOf(*mackie, project);
			});
		const Json eventSchema = objectSchema({{"status", {{"type", "integer"}, {"minimum", 0x80}, {"maximum", 0xE0}}},
												  {"channel", {{"type", "integer"}, {"minimum", 0}, {"maximum", 15}}},
												  {"data1", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
												  {"data2", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
												  {"port", {{"type", "integer"}, {"minimum", 0}}}},
			{"status", "channel", "data1", "data2"});
		engine.registerCommand(
			{"mackieControl.remoteInput", 1,
				"The channel messages that came in on the Mackie Control devices' MIDI inputs, as the audio engine "
				"reports them: each has its status (0x80 to 0xE0, the message type without the channel), channel (0 to "
				"15), data1 and data2 (0 to 127; a pitch bend's low and high bytes), and optionally the port it came "
				"from, as the audio engine tags it. Each device takes the messages of its input port (a message "
				"without a port goes to the first device). A fader (a pitch bend on a strip's channel, 0 to 7; the "
				"master fader on 8 of the first device) sets the volume of the strip's channel of the current channel "
				"set (bank, from mackieControl.list) absolutely, at the fader's position on the mixer's fader scale "
				"(0 to 16383, where 0 dB is at three quarters, engine/document/volumescale.h). A V-pot (a control "
				"change 16 to 23; bit 6 of the value is the direction, the lower six bits the number of clicks) "
				"changes "
				"what its mode assigns to it, and the transport wheel (control change 60) moves the project cursor. "
				"The buttons are notes, which act when they are pressed: docs/features/mackie-control.md lists them. "
				"The buttons that belong to the user interface, such as MIXER and SAVE, and the user commands of type "
				"uiCommand are announced as mackieControl.uiCommand with command and parameters, which the app runs "
				"in the window that has the focus, as the keys they stand for. The navigation buttons, outside zoom "
				"mode, are announced as mackieControl.uiKey with keys (\"Up\", \"Down\", \"Left\" or \"Right\"), which "
				"the app presses in the window that has the focus, so that an editor, the edit history, a list or "
				"a key the user bound differently follows; in zoom mode they are mackieControl.uiCommand. A "
				"fader's touch (notes 104 to 111) selects its channel when the device has Enable Auto Select, and "
				"mackieControl.selected announces it with the track, as a SELECT button's press. Each device's own "
				"relay click follows its relayClick option (reference manual p. 46). SCRUB toggles the jog mode, in "
				"which the wheel plays while it moves the cursor. A user command whose command switches something, "
				"held for smartSwitchDelay ms, runs its command again when it is released. The changes of one "
				"call are undo steps of mackieControl.setChannels, one movement one step. time, in ms, is when the "
				"messages came in (now when left out).",
				objectSchema({{"events", {{"type", "array"}, {"items", eventSchema}}}, {"time", {{"type", "number"}}}},
					{"events"}),
				objectSchema(Json::object()), false},
			[mackie, followDisplay, &model](CommandContext& context)
			{
				Input input(model, *mackie, context);
				for (const Json& event : context.parameters().at("events"))
					input.take(event);
				input.flush();
				sendFeedback(model, *mackie, context); // also when nothing was announced: a fader goes back
				followDisplay();
				return Json::object();
			});
		engine.registerCommand(
			{"mackieControl.refresh", 1,
				"Brings the Mackie Control devices' displays up to date with the time: the time display follows the "
				"project cursor, the value of a V-pot that was moved gives way to its name again after 2 seconds, the "
				"level meters and SIGNAL LEDs follow the channels' levels, the cursor winds on while REWIND or FAST "
				"FWD is held, and playback that the jog wheel started stops when the wheel stood still, at where the "
				"wheel last put the cursor. Each refresh sends the time display and the meters; the rest goes out "
				"when a value leaves the display or the display text was held back after a meter mode change. The "
				"engine posts this command itself while a device has an output, a held button winds or the jog wheel "
				"started playback, so clients need it only where playback is rendered offline (audio.render). time, "
				"in ms, is now on the clock of mackieControl.remoteInput's time (the steady clock when left out).",
				objectSchema({{"time", {{"type", "number"}}}}), objectSchema(Json::object()), false},
			[mackie, followDisplay, &model](CommandContext& context)
			{
				context.leaveOutOfLog(); // the engine's own run, many times a second
				const auto given = context.parameters().find("time");
				mackie->now = given != context.parameters().end() ? given->get<double>() : steadyNow();
				if (mackie->winding != 0 && mackie->now > mackie->woundAt)
				{
					const double seconds = (mackie->now - mackie->woundAt) / 1000.0 * g_windSpeed * mackie->winding;
					mackie->woundAt = mackie->now;
					context.call("transport.locate", {{"by", seconds}});
				}
				if (mackie->jogPlayback && mackie->now > mackie->jogUntil)
				{
					mackie->jogPlayback = false;
					const int64_t position = mackie->jogPosition;
					try
					{
						context.call("transport.stop");
						context.call("transport.locate", {{"position", position}});
					}
					catch (const CommandError& error)
					{
						logging::warning("The Mackie Control's jog playback didn't stop: {}", error.what());
					}
				}
				for (Device& device : mackie->devices)
					if (device.textHeld && device.textHoldUntil == 0.0)
						device.textHoldUntil = mackie->now + g_meterModeHold;
				const bool textReady =
					std::any_of(mackie->devices.begin(), mackie->devices.end(), [&](const Device& device)
						{ return !device.output.empty() && device.textHeld && !displayTextHeld(device, *mackie); });
				const size_t shown = mackie->edited.size();
				for (auto each = mackie->edited.begin(); each != mackie->edited.end();)
					each = each->second <= mackie->now ? mackie->edited.erase(each) : std::next(each);
				if (mackie->edited.size() != shown || textReady)
				{
					sendFeedback(model, *mackie, context);
				}
				else
				{
					sendTime(model, *mackie, context);
					sendMeters(model, *mackie, context);
				}
				followDisplay();
				return Json::object();
			});
		model.addEdit(
			engine,
			{"mackieControl.setChannels", 1,
				"Changes the mixer's channels and the main mix bus for a Mackie Control device: each change has one of "
				"target, a parameter's as parameter.list names it, with channel (a channel or bus id), mode and amount "
				"(absolute: the position in the parameter's range from 0 to 1, for volumes and send levels on the "
				"mixer's fader scale, where 0 dB is at three quarters, and logarithmic for frequencies; or clicks: "
				"steps of a stepped parameter, else 1/64 of that range each), and from, the value that it moves from "
				"in place of the static one, such as what its automation plays (see parameter.set); state (mute, solo, "
				"recordEnable, listen "
				"or monitor) with channel and value, the state to set; bus (a bus id) with amount, the position of "
				"its fader; sendsAll (on or off) with channel, all of its sends; or cue (its slot 1 to 8, or 0 for "
				"all) "
				"with channel and setting (level or pan with mode and amount, or on, preFader or all with value), a "
				"cue send; send (1 to 16) with channel and setting (pan with mode and amount, or destination with "
				"destination, the id of the group, effect or folder channel that it goes to, or 0), the same of "
				"one send; route (input or output) with channel and destination, where the channel records from "
				"or plays, an input bus, an output bus, a group, an effect or a folder channel, or 0. A send's "
				"panning needs its mode and amount, and its destination the destination, as a route needs its own: "
				"a change without them is refused, not taken as 'none'. With held a target's change comes from a "
				"fader that is touched, which tells when it is let go (notes 104 to 111, and the master fader's "
				"112), and released with channel and target, or with bus, lets the fader go: in touch mode its "
				"write pass then punches out there (automation.release, pp. 885, 894). A release needs its channel "
				"with the target or its bus, and released false is no release. Changes of channels that "
				"don't exist, of parameters that no longer exist, of states the "
				"channel doesn't have (record arm on a group or effect channel, listen on a MIDI channel) and of cue "
				"sends without a cue mix are skipped, so are routes and sends that the channel refuses, such as one "
				"that would make a loop. "
				"Each is a parameter.set, channel.set or bus.set. Returns how many it applied: a release applies no "
				"value, though one that ends a pass keeps what its punch out wrote. " +
					std::string(g_remoteMovementText),
				objectSchema(
					{{"changes",
						 {{"type", "array"},
							 {"items",
								 objectSchema(
									 {{"channel", {{"type", "integer"}, {"minimum", 1}}},
										 {"bus", {{"type", "integer"}, {"minimum", 1}}},
										 {"target", {{"type", "object"}}},
										 {"mode", {{"type", "string"}, {"enum", {"absolute", "clicks"}}}},
										 {"amount", {{"type", "number"}}}, {"from", {{"type", "number"}}},
										 {"state",
											 {{"type", "string"},
												 {"enum", {"mute", "solo", "recordEnable", "listen", "monitor"}}}},
										 {"value", {{"type", "boolean"}}}, {"sendsAll", {{"type", "boolean"}}},
										 {"cue", {{"type", "integer"}, {"minimum", 0}, {"maximum", 8}}},
										 {"send", {{"type", "integer"}, {"minimum", 1}, {"maximum", 16}}},
										 {"destination", {{"type", "integer"}, {"minimum", 0}}},
										 {"route", {{"type", "string"}, {"enum", {"input", "output"}}}},
										 {"held", {{"type", "boolean"}}}, {"released", {{"type", "boolean"}}},
										 {"setting",
											 {{"type", "string"},
												 {"enum", {"level", "on", "preFader", "pan", "all", "destination"}}}}},
									 {})}}},
						{"time", {{"type", "number"}}}},
					{"changes"}),
				objectSchema({{"applied", {{"type", "integer"}}}}, {"applied"}), false},
			"Remote control",
			[&model](Project& project, CommandContext& context)
			{
				int applied = 0;
				// Whether a release changed a lane: it applied no value, but the punch out is no part of the project
				// and puts back what it ended, so the call keeps its changes.
				bool released = false;
				for (const Json& change : context.parameters().at("changes"))
				{
					const bool parameter = change.contains("channel") && change.contains("target") &&
						change.contains("mode") && change.contains("amount");
					const bool state =
						change.contains("channel") && change.contains("state") && change.contains("value");
					const bool bus = change.contains("bus") && change.contains("amount");
					const bool allSends = change.contains("channel") && change.contains("sendsAll");
					const bool cueSwitch =
						change.contains("channel") && change.contains("cue") && change.contains("value");
					const bool cueTurn = change.contains("channel") && change.contains("cue") &&
						change.contains("mode") && change.contains("amount");
					const bool send = sendChange(change);
					const bool route = routeChange(change);
					// A release names the control that the fader wrote with held: a channel with its target, or the
					// bus of the master fader.
					const bool release = change.value("released", false) &&
						((change.contains("channel") && change.contains("target")) || change.contains("bus"));
					require(parameter || state || bus || allSends || cueSwitch || cueTurn || send || route || release,
						"a change has a channel with a target, mode and amount, a state and value, a cue send, a "
						"send's setting with what it needs, a route and its destination, a release with a channel "
						"and a target or a bus, or a bus with an amount");
				}
				for (const Json& change : context.parameters().at("changes"))
					applyChange(model, project, context, change, applied, released);
				if (applied == 0 && !released)
					context.markUnchanged();
				return Json{{"applied", applied}};
			},
			[&model](const Json& parameters)
			{
				// A call that only lets go of controls joins the movement that ran before, as the screen's release
				// joins its drag, so that one Undo takes back the punch out with the write.
				const Json& changes = parameters.at("changes");
				const bool releasesOnly = !changes.empty() &&
					std::all_of(changes.begin(), changes.end(),
						[](const Json& change) { return change.value("released", false); });
				return model.remoteMovement(parameters, releasesOnly);
			});
		model.addRemoteFeedback([&model, mackie](CommandContext& context) { sendFeedback(model, *mackie, context); });
	}
}
