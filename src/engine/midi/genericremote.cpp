// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/genericremote.h"

#include "engine/document/projectmodel.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/settings/store.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::engine::midi
{
	namespace
	{
		constexpr size_t g_maxControls = 256;
		constexpr size_t g_maxBanks = 32;
		constexpr int g_maxData14 = 16383;
		// A control that is this close to its parameter, in the share of the range, has reached it (pick-up).
		constexpr double g_pickupTolerance = 0.5 / 127.0;

		// The MIDI Status column of the control table (p. 1092).
		enum class Status : uint8_t
		{
			Cc,
			NoteOn,
			NoteOff,
			PolyPressure,
			ProgramChange,
			ProgramChangeTrigger,
			ChannelPressure,
			PitchBend,
			Nrpn,
			Rpn,
		};
		constexpr std::array<const char*, 10> g_statusNames = {"cc", "noteOn", "noteOff", "polyPressure",
			"programChange", "programChangeTrigger", "channelPressure", "pitchBend", "nrpn", "rpn"};

		const char* nameOf(Status status)
		{
			return g_statusNames.at(static_cast<size_t>(status));
		}

		// Whether the control's Address says which controller, note, program or parameter it is.
		bool usesAddress(Status status)
		{
			return status != Status::ProgramChange && status != Status::ChannelPressure && status != Status::PitchBend;
		}

		int defaultMax(Status status)
		{
			return status == Status::PitchBend || status == Status::Nrpn || status == Status::Rpn ? g_maxData14 : 127;
		}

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

		const Json& controlSchema()
		{
			static const Json schema =
				objectSchema({{"name", {{"type", "string"}}}, {"status", {{"type", "string"}, {"enum", g_statusNames}}},
								 {"channel", {{"type", "integer"}, {"minimum", 0}, {"maximum", 15}}},
								 {"address", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxData14}}},
								 {"maxValue", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxData14}}},
								 {"receive", {{"type", "boolean"}}}, {"relative", {{"type", "boolean"}}},
								 {"pickup", {{"type", "boolean"}}}},
					{"name", "status", "channel", "address", "maxValue", "receive", "relative", "pickup"});
			return schema;
		}

		// What a control does: change a channel's parameter (parameter.list names the target; channel is the
		// channel's position among the mixer's channels, resolved when a message comes in because the setup is
		// global and track ids are not; null is the focused track) or run an engine command.
		const Json& assignmentSchema()
		{
			static const Json schema = {{"type", {"object", "null"}},
				{"properties",
					{{"target",
						 objectSchema({{"type", {{"type", "string"}, {"enum", {"parameter", "command"}}}},
										  {"channel", {{"type", {"integer", "null"}}, {"minimum", 0}}},
										  {"target", {{"type", "object"}}}, {"command", {{"type", "string"}}},
										  {"parameters", {{"type", "object"}}}},
							 {"type"})},
						{"pushButton", {{"type", "boolean"}}}, {"toggle", {{"type", "boolean"}}}}},
				{"required", {"target", "pushButton", "toggle"}}, {"additionalProperties", false}};
			return schema;
		}

		const Json& controlsSchema()
		{
			static const Json schema = {{"type", "array"}, {"maxItems", g_maxControls}, {"items", controlSchema()}};
			return schema;
		}

		const Json& banksSchema()
		{
			static const Json schema = {{"type", "array"}, {"minItems", 1}, {"maxItems", g_maxBanks},
				{"items",
					objectSchema({{"name", {{"type", "string"}}},
									 {"assignments", {{"type", "array"}, {"items", assignmentSchema()}}}},
						{"name", "assignments"})}};
			return schema;
		}

		Json setupSchema()
		{
			return objectSchema({{"input", {{"type", "string"}}}, {"controls", controlsSchema()},
									{"banks", banksSchema()}, {"bank", {{"type", "integer"}, {"minimum", 0}}}},
				{"input", "controls", "banks", "bank"});
		}

		// What the commands return: the setup, with the session state learn and track.
		Json stateSchema()
		{
			Json schema = setupSchema();
			schema.at("properties")["learn"] = {{"type", {"integer", "null"}}};
			schema.at("properties")["track"] = {{"type", {"integer", "null"}}};
			schema.at("required").push_back("learn");
			schema.at("required").push_back("track");
			return schema;
		}

		Json defaultSetup()
		{
			return {{"input", ""}, {"controls", Json::array()},
				{"banks", {{{"name", "Bank 1"}, {"assignments", Json::array()}}}}, {"bank", 0}};
		}

		const settings::Format& genericRemoteFormat()
		{
			static const settings::Format format{"generic-remote", 1,
				{{"genericRemote.setup",
					"The generic remote's setup (genericRemote.set, reference manual pp. 1091-1095): the MIDI input "
					"port, the table of controls and the banks of assignments.",
					setupSchema(), defaultSetup()}},
				{}};
			return format;
		}

		// A message of the remote's input, as the controls see it.
		struct Message
		{
			Status status = Status::Cc;
			int channel = 0;
			int address = 0;
			int value = 0; // -1: the control's maximum (a program change trigger)
		};

		// RPN or NRPN selected on a MIDI channel, with the data entry that came after it.
		struct ParameterNumber
		{
			Status kind = Status::Cc; // Nrpn or Rpn once one is selected
			int msb = -1;
			int lsb = -1;
			int dataMsb = 0;
			int dataLsb = 0;
		};

		struct PickupState
		{
			bool tracking = false;
			double hardware = -1.0;
			double value = 0.0;
		};

		struct GenericRemote
		{
			explicit GenericRemote(const std::filesystem::path& directory) : store(genericRemoteFormat(), directory)
			{
				setup = store.value("genericRemote.setup");
			}

			settings::Store store;
			Json setup;
			int learn = -1;     // the control waiting for a message, -1 for none
			ObjectId track = 0; // the focused track, 0 for none
			std::array<ParameterNumber, 16> numbers{};
			std::map<size_t, PickupState> pickups;
		};

		Json stateOf(const GenericRemote& remote)
		{
			Json state = remote.setup;
			state["learn"] = remote.learn >= 0 ? Json(remote.learn) : Json(nullptr);
			state["track"] = remote.track != 0 ? Json(remote.track) : Json(nullptr);
			return state;
		}

		void checkSetup(const Json& setup)
		{
			const size_t controls = setup.at("controls").size();
			const Json& banks = setup.at("banks");
			require(static_cast<size_t>(setup.at("bank").get<int>()) < banks.size(),
				"bank must be the index of one of the banks");
			for (const Json& bank : banks)
			{
				require(bank.at("assignments").size() == controls,
					"every bank needs one assignment, or null, for each control");
				for (const Json& assignment : bank.at("assignments"))
					if (assignment.is_object())
					{
						const Json& target = assignment.at("target");
						if (target.at("type") == "parameter")
							require(target.contains("target"), "a parameter assignment names its target");
						else
							require(target.contains("command"), "a command assignment names its command");
					}
			}
		}

		void controlChange(GenericRemote& remote, int channel, int controller, int value, bool learning,
			std::vector<Message>& messages)
		{
			ParameterNumber& number = remote.numbers.at(static_cast<size_t>(channel));
			switch (controller)
			{
			case 98:
			case 100: // the selected (N)RPN's low byte
				number.kind = controller == 98 ? Status::Nrpn : Status::Rpn;
				number.lsb = value;
				break;
			case 99:
			case 101: // the selected (N)RPN's high byte, which starts a new selection
				number.kind = controller == 99 ? Status::Nrpn : Status::Rpn;
				number.msb = value;
				number.lsb = -1;
				break;
			case 6:
			case 38:
				if (number.kind != Status::Cc && number.msb >= 0 && number.lsb >= 0)
				{
					(controller == 6 ? number.dataMsb : number.dataLsb) = value;
					messages.push_back(
						{number.kind, channel, (number.msb << 7) | number.lsb, (number.dataMsb << 7) | number.dataLsb});
					return;
				}
				break;
			default:
				break;
			}
			if (number.kind == Status::Rpn && number.msb == 127 && number.lsb == 127)
				number = {}; // the null RPN deselects
			if (learning && controller >= 98 && controller <= 101)
				return; // what selects an (N)RPN isn't a control to learn
			messages.push_back({Status::Cc, channel, controller, value});
		}
		// The messages a raw event of the audio engine stands for: a note-off is a note-off and a note-on with value
		// 0, a program change is also a trigger of its program, and RPN and NRPN data entries are decoded.
		void decode(GenericRemote& remote, const Json& event, bool learning, std::vector<Message>& messages)
		{
			const int channel = event.at("channel").get<int>();
			const int data1 = event.at("data1").get<int>();
			const int data2 = event.at("data2").get<int>();
			switch (event.at("status").get<int>())
			{
			case 0x80:
				messages.push_back({Status::NoteOff, channel, data1, data2});
				messages.push_back({Status::NoteOn, channel, data1, 0});
				break;
			case 0x90:
				if (data2 > 0)
				{
					messages.push_back({Status::NoteOn, channel, data1, data2});
				}
				else
				{
					messages.push_back({Status::NoteOff, channel, data1, 0});
					messages.push_back({Status::NoteOn, channel, data1, 0});
				}
				break;
			case 0xA0:
				messages.push_back({Status::PolyPressure, channel, data1, data2});
				break;
			case 0xB0:
				controlChange(remote, channel, data1, data2, learning, messages);
				break;
			case 0xC0:
				messages.push_back({Status::ProgramChange, channel, 0, data1});
				messages.push_back({Status::ProgramChangeTrigger, channel, data1, -1});
				break;
			case 0xD0:
				messages.push_back({Status::ChannelPressure, channel, 0, data1});
				break;
			case 0xE0:
				messages.push_back({Status::PitchBend, channel, 0, data1 | (data2 << 7)});
				break;
			default:
				break;
			}
		}

		// What Learn takes for a control: a note-off, a note-on with value 0 and a plain program change don't count.
		bool learnable(const Message& message)
		{
			return message.status != Status::NoteOff && message.status != Status::ProgramChange &&
				(message.status != Status::NoteOn || message.value != 0);
		}

		bool matches(const Json& control, const Message& message)
		{
			return control.at("status") == nameOf(message.status) && control.at("channel") == message.channel &&
				(!usesAddress(message.status) || control.at("address") == message.address);
		}

		void save(GenericRemote& remote, CommandContext& context)
		{
			remote.store.set("genericRemote.setup", remote.setup);
			context.emit("genericRemote.changed", stateOf(remote));
		}

		// One remote control change of a parameter, in the one undo step that setParameters records.
		void changeParameter(ProjectModel& model, GenericRemote& remote, Project& project, CommandContext& context,
			const Json& change, int& applied)
		{
			ObjectId channel = 0;
			if (change.at("channel").is_null())
			{
				const auto track = project.trackById.find(remote.track);
				if (track != project.trackById.end())
					channel = track->second.channel;
			}
			else
			{
				// The channel's position among the mixer's channels: the tracks with a channel, in the track list's
				// order.
				auto position = change.at("channel").get<size_t>();
				for (const ObjectId id : project.trackOrder())
					if (const ObjectId candidate = project.trackById.at(id).channel; candidate != 0 && position-- == 0)
					{
						channel = candidate;
						break;
					}
			}
			if (channel == 0)
				return;
			const Json parameters = {{"channel", channel}, {"target", change.at("target")}};
			Json got;
			try
			{
				got = context.call("parameter.get", parameters);
			}
			catch (const CommandError&)
			{
				return; // the parameter is gone
			}
			const Json& parameter = got.at("parameter");
			const auto minimum = parameter.at("minimum").get<double>();
			const auto maximum = parameter.at("maximum").get<double>();
			const auto current = parameter.at("value").get<double>();
			if (!(maximum > minimum))
				return;
			const double position = (current - minimum) / (maximum - minimum);
			const auto amount = change.at("amount").get<double>();
			const auto mode = change.at("mode").get<std::string>();
			PickupState& state = remote.pickups[change.at("control").get<size_t>()];
			double target = amount;
			if (mode == "relative")
			{
				target = std::clamp(position + amount, 0.0, 1.0);
			}
			else if (mode == "toggle")
			{
				target = position > 0.5 ? 0.0 : 1.0;
			}
			else if (change.at("pickup").get<bool>() && (!state.tracking || state.value != current))
			{
				bool crossed = true;
				if (state.hardware < 0.0)
					crossed = std::abs(amount - position) <= g_pickupTolerance;
				else if (state.hardware < position)
					crossed = amount >= position - g_pickupTolerance;
				else if (state.hardware > position)
					crossed = amount <= position + g_pickupTolerance;
				if (!crossed)
				{
					state.hardware = amount;
					state.tracking = false;
					return;
				}
			}
			Json set = parameters;
			set["value"] = minimum + (target * (maximum - minimum));
			set["held"] = false; // a MIDI control has no release: a jump must not block the lanes it writes (#2873)
			const Json result = model.runEdit("parameter.set", project, set, context);
			state.tracking = true;
			state.hardware = amount;
			state.value = result.at("parameter").at("value").get<double>();
			++applied;
		}
	}

	void registerGenericRemoteCommands(
		ProjectModel& model, Engine& engine, const std::function<void(const std::string& key)>& setInput)
	{
		const auto remote = std::make_shared<GenericRemote>(engine.settingsDirectory());
		setInput(remote->setup.at("input").get<std::string>());
		const Json stateResult = stateSchema();
		engine.registerCommand(
			{"genericRemote.setup", 1,
				"The generic remote's setup (reference manual pp. 1091-1095): input, the MIDI input port its "
				"messages come from (an input key, backend/in/id, or empty for none); controls, the table of "
				"controls, each with its name, status (cc, noteOn, noteOff, polyPressure, programChange, "
				"programChangeTrigger, channelPressure, pitchBend, nrpn or rpn), channel (0 to 15), address (the "
				"controller, note, program or parameter number, unused by programChange, channelPressure and "
				"pitchBend), maxValue (the value that stands for the top of the range), receive, relative (an "
				"endless encoder) and pickup flags; banks, each with a name and one assignment, or null, for each "
				"control; bank, the index of the bank in use; learn, the control waiting for a message "
				"(genericRemote.learn) or null; and track, the track whose channel an assignment without a track "
				"changes (genericRemote.focus) or null. An assignment has a target, pushButton and toggle; the "
				"target is {type: \"parameter\", channel, target}, a channel parameter as parameter.list names it "
				"with channel the channel's position among the mixer's channels (the tracks that have a channel, in "
				"the track list's order, from 0; null for the focused track), or {type: \"command\", command, "
				"parameters}, any engine command. The setup is saved globally in the settings folder, so a channel "
				"is named by its position, which is looked up when a message comes in, and not by an id of the "
				"project; learn and track are session state.",
				objectSchema(Json::object()), stateResult, true},
			[remote](CommandContext&) { return stateOf(*remote); });
		engine.registerCommand(
			{"genericRemote.set", 1,
				"Changes the generic remote's setup (see genericRemote.setup) and keeps the members the call leaves "
				"out. Every bank needs an assignment, or null, for each control: with controls but no banks, the "
				"banks' assignments are cut or padded with nulls to the new number of controls. It is saved "
				"globally in the settings folder, not in the project; emits genericRemote.changed and returns the "
				"setup. Message to control: a control with receive acts on a message of its status, channel and "
				"address; its value over maxValue gives the amount. A relative control moves a parameter by the "
				"amount of the turns (bit 6 of the value is the direction, the lower 6 bits the number of turns). An "
				"assignment with toggle switches a parameter between its minimum and maximum, one with pushButton "
				"acts on a value other than 0 only, and a command assignment runs its command for each message. "
				"Absolute controls with pickup wait until they reach the parameter's value.",
				objectSchema({{"input", {{"type", "string"}}}, {"controls", controlsSchema()}, {"banks", banksSchema()},
					{"bank", {{"type", "integer"}, {"minimum", 0}}}}),
				stateResult, false},
			[remote, setInput](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Json next = remote->setup;
				for (const char* key : {"input", "controls", "banks", "bank"})
					if (parameters.contains(key))
						next[key] = parameters.at(key);
				if (parameters.contains("controls") && !parameters.contains("banks"))
				{
					const size_t count = next.at("controls").size();
					for (Json& bank : next.at("banks"))
					{
						Json& assignments = bank.at("assignments");
						while (assignments.size() > count)
							assignments.erase(assignments.size() - 1);
						while (assignments.size() < count)
							assignments.push_back(nullptr);
					}
				}
				checkSetup(next);
				const bool inputChanged = next.at("input") != remote->setup.at("input");
				remote->setup = std::move(next);
				if (remote->learn >= static_cast<int>(remote->setup.at("controls").size()))
					remote->learn = -1;
				remote->pickups.clear();
				save(*remote, context);
				if (inputChanged)
					setInput(remote->setup.at("input").get<std::string>());
				return stateOf(*remote);
			});
		engine.registerCommand(
			{"genericRemote.focus", 1,
				"Sets the track whose channel the generic remote's assignments without a track change (the track "
				"selected in the project window), or none with track null or left out. Session state, not saved and "
				"no undo step. Emits genericRemote.changed and returns the setup.",
				objectSchema({{"track", {{"type", {"integer", "null"}}}}}), stateResult, false},
			[remote, &model](CommandContext& context)
			{
				const Json& track =
					context.parameters().contains("track") ? context.parameters().at("track") : Json(nullptr);
				ObjectId id = 0;
				if (!track.is_null())
				{
					id = track.get<ObjectId>();
					require(model.project().trackById.count(id) != 0, "no track " + std::to_string(id));
				}
				if (remote->track != id)
				{
					remote->track = id;
					remote->pickups.clear();
				}
				context.emit("genericRemote.changed", stateOf(*remote));
				return stateOf(*remote);
			});
		engine.registerCommand(
			{"genericRemote.learn", 1,
				"Makes control (an index into the controls) the control that the next message on the generic "
				"remote's MIDI input sets: its status, channel and address, with maxValue at the status's usual "
				"top (127, or 16383 for pitchBend, nrpn and rpn). A program change becomes programChangeTrigger "
				"(reference manual p. 1095), a note-on noteOn; note-offs and the controller numbers that select an "
				"NRPN or RPN are skipped, and a data entry that follows one is learned as nrpn or rpn. Without "
				"control, or with null, stops learning. Emits genericRemote.changed and returns the setup.",
				objectSchema({{"control", {{"type", {"integer", "null"}}, {"minimum", 0}}}}), stateResult, false},
			[remote](CommandContext& context)
			{
				const Json& control =
					context.parameters().contains("control") ? context.parameters().at("control") : Json(nullptr);
				int learn = -1;
				if (!control.is_null())
				{
					learn = control.get<int>();
					require(static_cast<size_t>(learn) < remote->setup.at("controls").size(),
						"control must be an index into the controls");
				}
				remote->learn = learn;
				remote->numbers = {};
				context.emit("genericRemote.changed", stateOf(*remote));
				return stateOf(*remote);
			});
		const Json eventSchema = objectSchema({{"status", {{"type", "integer"}, {"minimum", 0x80}, {"maximum", 0xE0}}},
												  {"channel", {{"type", "integer"}, {"minimum", 0}, {"maximum", 15}}},
												  {"data1", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
												  {"data2", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
												  {"port", {{"type", "integer"}, {"minimum", 0}}}},
			{"status", "channel", "data1", "data2"});
		engine.registerCommand(
			{"genericRemote.remoteInput", 1,
				"The messages that came in on the generic remote's MIDI input, as the audio engine reports them: "
				"each has its status (0x80 to 0xE0, the message type without the channel), channel (0 to 15), data1 "
				"and data2 (0 to 127; a pitch bend's low and high bytes), and optionally the port it came from as "
				"the audio engine tags it; messages tagged with a port other than the remote's current input are "
				"ignored. While a control is learning (genericRemote.learn), the first message that can be learned "
				"is set on it; otherwise the controls that match a message act on the current bank's assignment: "
				"parameter changes are undo steps of genericRemote.setParameters, which gets the time, a command "
				"runs as if called, and one that fails announces genericRemote.failed and leaves the rest.",
				objectSchema({{"events", {{"type", "array"}, {"items", eventSchema}}}, {"time", {{"type", "number"}}}},
					{"events"}),
				objectSchema(Json::object()), false},
			[remote](CommandContext& context)
			{
				Json pending = Json::array();
				const auto flush = [&]
				{
					if (!pending.empty())
					{
						Json changes = {{"changes", std::move(pending)}};
						if (const auto time = context.parameters().find("time"); time != context.parameters().end())
							changes["time"] = *time;
						context.call("genericRemote.setParameters", std::move(changes));
					}
					pending = Json::array();
				};
				const uint64_t inputPort = chordPadPortHash(remote->setup.at("input").get<std::string>());
				bool learned = false;
				std::vector<Message> messages;
				for (const Json& event : context.parameters().at("events"))
				{
					if (const auto port = event.find("port"); port != event.end() && port->get<uint64_t>() != inputPort)
						continue;
					messages.clear();
					decode(*remote, event, remote->learn >= 0, messages);
					for (const Message& message : messages)
					{
						if (remote->learn >= 0)
						{
							if (!learnable(message))
								continue;
							Json& control = remote->setup.at("controls").at(static_cast<size_t>(remote->learn));
							control["status"] = nameOf(message.status);
							control["channel"] = message.channel;
							control["address"] = usesAddress(message.status) ? message.address : 0;
							control["maxValue"] = defaultMax(message.status);
							remote->learn = -1;
							learned = true;
							break;
						}
						const size_t controls = remote->setup.at("controls").size();
						for (size_t index = 0; index < controls; ++index)
						{
							const Json control = remote->setup.at("controls").at(index);
							const Json assignment = remote->setup.at("banks")
														.at(remote->setup.at("bank").get<size_t>())
														.at("assignments")
														.at(index);
							if (!control.at("receive").get<bool>() || !matches(control, message) ||
								assignment.is_null())
								continue;
							const int maxValue = control.at("maxValue").get<int>();
							const int raw = message.value < 0 ? maxValue : std::min(message.value, maxValue);
							if (assignment.at("pushButton").get<bool>() && raw == 0)
								continue;
							const Json& target = assignment.at("target");
							if (target.at("type") == "command")
							{
								flush();
								const std::string command = target.at("command").get<std::string>();
								try
								{
									context.call(command, target.value("parameters", Json::object()));
								}
								catch (const CommandError& error)
								{
									context.emit("genericRemote.failed",
										{{"control", index}, {"command", command}, {"error", error.what()}});
								}
								continue;
							}
							Json change = {{"control", index},
								{"channel", target.contains("channel") ? target.at("channel") : Json(nullptr)},
								{"target", target.at("target")}, {"pickup", control.at("pickup")}};
							if (control.at("relative").get<bool>())
							{
								const int turns = raw & 0x7F;
								const int delta = (turns & 0x40) != 0 ? -(turns & 0x3F) : turns;
								change["mode"] = "relative";
								change["amount"] = static_cast<double>(delta) / maxValue;
							}
							else
							{
								change["mode"] = assignment.at("toggle").get<bool>() ? "toggle" : "absolute";
								change["amount"] = static_cast<double>(raw) / maxValue;
							}
							pending.push_back(std::move(change));
						}
					}
				}
				flush();
				if (learned)
					save(*remote, context);
				return Json::object();
			});
		model.addEdit(
			engine,
			{"genericRemote.setParameters", 1,
				"Changes channel parameters for the generic remote: each change names the "
				"control it came from, channel (the channel's position among the mixer's channels, from 0, or null "
				"for the focused track, genericRemote.focus), the parameter's "
				"target as parameter.list names it, mode (absolute, with amount the position in the parameter's "
				"range from 0 to 1; relative, with amount the share of the range to move by; or toggle, which "
				"switches between minimum and maximum) and whether the control picks up. Changes of channels "
				"that don't exist or parameters that no longer exist are skipped, and pick-up holds back an "
				"absolute change until the control reaches the parameter. Each is a parameter.set. Returns how "
				"many it applied. " +
					std::string(g_remoteMovementText),
				objectSchema(
					{{"changes",
						 {{"type", "array"},
							 {"items",
								 objectSchema(
									 {{"control", {{"type", "integer"}, {"minimum", 0}}},
										 {"channel", {{"type", {"integer", "null"}}, {"minimum", 0}}},
										 {"target", {{"type", "object"}}},
										 {"mode", {{"type", "string"}, {"enum", {"absolute", "relative", "toggle"}}}},
										 {"amount", {{"type", "number"}}}, {"pickup", {{"type", "boolean"}}}},
									 {"control", "channel", "target", "mode", "amount", "pickup"})}}},
						{"time", {{"type", "number"}}}},
					{"changes"}),
				objectSchema({{"applied", {{"type", "integer"}}}}, {"applied"}), false},
			"Remote control",
			[&model, remote](Project& project, CommandContext& context)
			{
				int applied = 0;
				for (const Json& change : context.parameters().at("changes"))
					changeParameter(model, *remote, project, context, change, applied);
				if (applied == 0)
					context.markUnchanged();
				return Json{{"applied", applied}};
			},
			[&model](const Json& parameters) { return model.remoteMovement(parameters); });
	}
}
