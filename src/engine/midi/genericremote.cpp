// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/genericremote.h"

#include "engine/document/midifader.h"
#include "engine/document/projectmodel.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/settings/store.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <pugixml.hpp>
#include <set>
#include <sstream>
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

		// The status of a control, whose name the schema has checked.
		Status statusOf(const std::string& name)
		{
			size_t index = 0;
			while (index + 1 < g_statusNames.size() && name != g_statusNames.at(index))
				++index;
			return static_cast<Status>(index);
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
								 {"receive", {{"type", "boolean"}}}, {"transmit", {{"type", "boolean"}}},
								 {"relative", {{"type", "boolean"}}}, {"pickup", {{"type", "boolean"}}}},
					{"name", "status", "channel", "address", "maxValue", "receive", "relative", "pickup"});
			return schema;
		}

		// Which busses an assignment or a change counts, if it names a bus.
		Json busSchema()
		{
			return {{"type", "string"}, {"enum", {"input", "output"}}};
		}

		// What a control does: change a channel's parameter (parameter.list names the target; channel is the
		// channel's position among the mixer's channels, resolved when a message comes in because the setup is
		// global and track ids are not; null is the focused track), change the volume of the bus at position channel
		// among the busses of the direction bus, change a global quick control's parameter, or run an engine command or
		// a UI command.
		const Json& assignmentSchema()
		{
			static const Json schema = {{"type", {"object", "null"}},
				{"properties",
					{{"target",
						 objectSchema(
							 {{"type",
								  {{"type", "string"},
									  {"enum", {"parameter", "quickControl", "command", "uiCommand"}}}},
								 {"slot", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_maxQuickControls - 1}}},
								 {"bus", busSchema()}, {"channel", {{"type", {"integer", "null"}}, {"minimum", 0}}},
								 {"target", {{"type", "object"}}}, {"command", {{"type", "string"}}},
								 {"parameters", {{"type", "object"}}}},
							 {"type"})},
						{"pushButton", {{"type", "boolean"}}}, {"toggle", {{"type", "boolean"}}},
						{"notAutomated", {{"type", "boolean"}}}}},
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

		Json setupProperties()
		{
			return {{"input", {{"type", "string"}}}, {"output", {{"type", "string"}}},
				{"smartSwitchDelay", {{"type", "integer"}, {"minimum", 0}, {"maximum", 10000}}},
				{"autoSelect", {{"type", "boolean"}}}, {"controls", controlsSchema()}, {"banks", banksSchema()},
				{"bank", {{"type", "integer"}, {"minimum", 0}}}};
		}

		// Of a saved setup; those from before the output and its flags lack them (complete adds them).
		Json setupSchema()
		{
			return objectSchema(setupProperties(), {"input", "controls", "banks", "bank"});
		}

		// What the commands return: the setup, with the session state learn and track.
		Json stateSchema()
		{
			Json schema = setupSchema();
			schema.at("properties")["learn"] = {{"type", {"integer", "null"}}};
			schema.at("properties")["track"] = {{"type", {"integer", "null"}}};
			for (const char* key : {"output", "smartSwitchDelay", "autoSelect", "learn", "track"})
				schema.at("required").push_back(key);
			return schema;
		}

		Json defaultSetup()
		{
			return {{"input", ""}, {"output", ""}, {"smartSwitchDelay", 0}, {"autoSelect", false},
				{"controls", Json::array()}, {"banks", {{{"name", "Bank 1"}, {"assignments", Json::array()}}}},
				{"bank", 0}};
		}

		// Gives a setup the members and flags that a client or an older file left out.
		Json complete(Json setup)
		{
			const Json defaults = defaultSetup();
			for (const auto& [key, value] : defaults.items())
				if (!setup.contains(key))
					setup[key] = value;
			for (Json& control : setup.at("controls"))
				if (!control.contains("transmit"))
					control["transmit"] = false;
			for (Json& bank : setup.at("banks"))
				for (Json& assignment : bank.at("assignments"))
					if (assignment.is_object() && !assignment.contains("notAutomated"))
						assignment["notAutomated"] = false;
			return setup;
		}

		const settings::Format& genericRemoteFormat()
		{
			static const settings::Format format{"generic-remote", 1,
				{{"genericRemote.setup",
					"The generic remote's setup (genericRemote.set, reference manual pp. 1091-1095): the MIDI input "
					"and output ports, the table of controls, the banks of assignments and the options.",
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
			// Relative on a MIDI controller, which keeps whole steps only: where the turns are, and of what (the
			// project, channel and target), so that small turns add up.
			double unrounded = 0.0;
			Json turned;
		};

		// What tells a control's messages from others: status, channel and address (0 for a status without one).
		using MessageKey = std::array<int, 3>;
		MessageKey keyOf(const Json& control)
		{
			const Status status = statusOf(control.at("status").get<std::string>());
			return {static_cast<int>(status), control.at("channel").get<int>(),
				usesAddress(status) ? control.at("address").get<int>() : 0};
		}

		// The values of lights that were just switched on with one message, which some devices send back.
		struct Echo
		{
			std::vector<int> values;
			double time = 0.0; // of the last one, in ms
		};
		// Longer than a device takes to answer, shorter than two presses of a button that sends no release.
		constexpr double g_echoTime = 100.0;

		struct GenericRemote
		{
			explicit GenericRemote(const std::filesystem::path& directory) : store(genericRemoteFormat(), directory)
			{
				setup = complete(store.value("genericRemote.setup"));
			}

			settings::Store store;
			Json setup;
			int learn = -1;     // the control waiting for a message, -1 for none
			ObjectId track = 0; // the focused track, 0 for none
			std::array<ParameterNumber, 16> numbers{};
			std::map<size_t, PickupState> pickups;
			std::map<size_t, int> sent;        // the value each control of the device shows, as far as known
			std::map<size_t, double> pressed;  // when a button that toggles a parameter went down, in ms
			std::map<MessageKey, Echo> echoes; // of the controls with a command
		};

		// The engine's clock in ms, which the time of remoteInput's messages goes by.
		double timeOf(const Engine& engine)
		{
			return std::chrono::duration<double, std::milli>(engine.clock().now().time_since_epoch()).count();
		}

		// The assignment of a control in the bank in use, or null.
		const Json& assignmentOf(const GenericRemote& remote, size_t control)
		{
			return remote.setup.at("banks").at(remote.setup.at("bank").get<size_t>()).at("assignments").at(control);
		}

		Json stateOf(const GenericRemote& remote)
		{
			Json state = remote.setup;
			state["learn"] = remote.learn >= 0 ? Json(remote.learn) : Json(nullptr);
			state["track"] = remote.track != 0 ? Json(remote.track) : Json(nullptr);
			return state;
		}

		// The only target a bus has.
		const Json& busVolume()
		{
			static const Json target = {{"type", "volume"}};
			return target;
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
						{
							require(target.contains("target"), "a parameter assignment names its target");
							if (target.contains("bus"))
							{
								require(target.value("channel", Json(nullptr)).is_number(),
									"a bus assignment names the bus's position as channel");
								require(target.at("target") == busVolume(), "only a bus's volume can be assigned");
							}
						}
						else if (target.at("type") == "quickControl")
						{
							require(target.contains("slot"), "a quick control assignment names its slot");
						}
						else
						{
							require(target.contains("command"), "a command assignment names its command");
						}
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

		void save(GenericRemote& remote, CommandContext& context)
		{
			remote.store.set("genericRemote.setup", remote.setup);
			context.emit("genericRemote.changed", stateOf(remote));
		}

		// The channel that an assignment or a change names by its position among the mixer's channels: the tracks with
		// a channel, in the track list's order. Null is the focused track's; 0 for none.
		ObjectId channelAt(const GenericRemote& remote, const Project& project, const Json& position)
		{
			if (position.is_null())
			{
				const auto track = project.trackById.find(remote.track);
				return track == project.trackById.end() ? 0 : track->second.channel;
			}
			auto left = position.get<size_t>();
			for (const ObjectId id : project.trackOrder())
				if (const ObjectId channel = project.trackById.at(id).channel; channel != 0 && left-- == 0)
					return channel;
			return 0;
		}

		// The bus that an assignment or a change names by its position among the top-level busses of its direction, in
		// the project's order, as the mixer shows them; null for none.
		const Bus* busAt(const Project& project, const Json& direction, const Json& position)
		{
			if (!position.is_number())
				return nullptr;
			auto left = position.get<size_t>();
			for (const Bus& bus : project.busses)
				if (bus.parent == 0 && (bus.direction == BusDirection::Input) == (direction == "input") && left-- == 0)
					return &bus;
			return nullptr;
		}

		// The parameter that an assignment's target, or a change, names now: a channel's, or a bus's volume.
		struct Parameter
		{
			ObjectId channel = 0; // 0 for none
			Json target;
			const Bus* bus = nullptr;
		};
		Parameter parameterOf(
			const GenericRemote& remote, const Project& project, CommandContext& context, const Json& named)
		{
			if (named.contains("bus"))
				return {0, busVolume(),
					named.value("target", Json(nullptr)) == busVolume()
						? busAt(project, named.at("bus"), named.value("channel", Json(nullptr)))
						: nullptr};
			if (!named.contains("slot"))
				return {channelAt(remote, project, named.contains("channel") ? named.at("channel") : Json(nullptr)),
					named.at("target"), nullptr};
			// A global quick control of the instrument that has the remote-control focus.
			const Json track = context.call("quickControl.globalRemote").at("track");
			if (track.is_null() || project.trackById.count(track.get<ObjectId>()) == 0)
				return {};
			try
			{
				const Json slot = context.call("quickControl.globalList", {{"track", track}})
									  .at("quickControls")
									  .at(named.at("slot").get<size_t>());
				if (slot.contains("channel"))
					return {slot.at("channel").get<ObjectId>(), slot.at("target"), nullptr};
			}
			catch (const CommandError&)
			{
				return {}; // the track plays no instrument any more
			}
			return {};
		}

		// Another track has the focus: what follows the focused track picks up its parameters anew.
		void focusTrack(GenericRemote& remote, ObjectId track)
		{
			if (remote.track == track)
				return;
			remote.track = track;
			for (auto state = remote.pickups.begin(); state != remote.pickups.end();)
			{
				const Json& assignment = assignmentOf(remote, state->first);
				const bool fixed = assignment.is_object() && assignment.at("target").contains("channel") &&
					!assignment.at("target").at("channel").is_null();
				state = fixed ? std::next(state) : remote.pickups.erase(state);
			}
		}

		// Sends a control of the device the message it would send at this value itself. False if the output isn't
		// there.
		bool transmit(const ProjectModel& model, const std::string& output, const Json& control, int value)
		{
			const auto send = [&](int status, int data1, int data2, uint8_t size = 3)
			{
				audio::MidiMessage message;
				message.size = size;
				message.bytes = {static_cast<uint8_t>(status | control.at("channel").get<int>()),
					static_cast<uint8_t>(data1 & 0x7F), static_cast<uint8_t>(size == 3 ? data2 & 0x7F : 0)};
				return model.playMidiOutput(output, message);
			};
			const int address = control.at("address").get<int>();
			const Status status = statusOf(control.at("status").get<std::string>());
			const int data = std::min(value, 127);
			switch (status)
			{
			case Status::Cc:
				return send(0xB0, address, data);
			case Status::NoteOn:
				return send(0x90, address, data);
			case Status::NoteOff:
				return send(0x80, address, data);
			case Status::PolyPressure:
				return send(0xA0, address, data);
			case Status::ProgramChange:
				return send(0xC0, data, 0, 2);
			case Status::ProgramChangeTrigger:
				return true; // stands for one program, not for a value to show
			case Status::ChannelPressure:
				return send(0xD0, data, 0, 2);
			case Status::PitchBend:
				return send(0xE0, value, value >> 7);
			case Status::Nrpn:
			case Status::Rpn:
			{
				const int select = status == Status::Nrpn ? 99 : 101;
				return send(0xB0, select, address >> 7) && send(0xB0, select - 1, address) &&
					send(0xB0, 6, value >> 7) && send(0xB0, 38, value);
			}
			}
			return true;
		}

		// Puts another setup in place. A control that both setups light keeps what the device shows, whatever its place
		// in the table. A button that only the old setup lights goes to 0, so that no light stays on; a fader or knob
		// stays where it is, as a motor fader that moves down may move the volume with it (#3084).
		void replaceSetup(const ProjectModel& model, GenericRemote& remote, Json next)
		{
			const Json old = std::exchange(remote.setup, std::move(next));
			const std::map<size_t, int> sent = std::exchange(remote.sent, {});
			remote.echoes.clear();
			const auto output = old.at("output").get<std::string>();
			if (output.empty())
				return;
			const Json& controls = remote.setup.at("controls");
			for (const auto& [index, value] : sent)
			{
				const Json& control = old.at("controls").at(index);
				const Json& assignment = old.at("banks").at(old.at("bank").get<size_t>()).at("assignments").at(index);
				if (!control.at("transmit").get<bool>())
					continue;
				const bool button = assignment.is_object() &&
					(assignment.at("target").at("type") == "command" || assignment.at("toggle") == true ||
						assignment.at("pushButton") == true);
				bool kept = false;
				for (size_t place = 0; output == remote.setup.at("output") && place < controls.size(); ++place)
				{
					const Json& now = controls.at(place);
					if (!now.at("transmit").get<bool>() || keyOf(now) != keyOf(control))
						continue;
					remote.sent.emplace(place, value);
					kept = true;
				}
				if (!kept && button && value != 0)
					transmit(model, output, control, 0);
			}
		}

		// Whether settings (transport.get, metronome.get) are as a command would set them; nullopt for a command that
		// sets anything but switches and modes, such as a locator.
		std::optional<bool> settingsAre(const Json& settings, const Json& given)
		{
			bool same = true;
			const Json leaves = given.flatten(); // by JSON pointer
			for (const auto& [pointer, value] : leaves.items())
			{
				const Json::json_pointer at(pointer);
				if (!(value.is_boolean() || value.is_string()) || !settings.contains(at) ||
					settings.at(at).type() != value.type())
					return std::nullopt;
				same = same && settings.at(at) == value;
			}
			return same;
		}

		// Whether the function of a transport or metronome command is on, which the light of its button shows (#3084):
		// playback, recording, a switch that the command toggles or the settings that it makes. nullopt for a command
		// without a state. states keeps the answers of the queries for the other controls.
		std::optional<bool> functionState(
			CommandContext& context, const Json& target, std::map<std::string, Json>& states)
		{
			const std::string command = target.value("command", std::string());
			const Json parameters = target.value("parameters", Json::object());
			const auto state = [&](const std::string& query) -> const Json&
			{
				const auto known = states.find(query);
				return known != states.end() ? known->second : states[query] = context.call(query);
			};
			if (command == "transport.set")
				return settingsAre(state("transport.get"), parameters);
			if (command == "metronome.set")
				return settingsAre(state("metronome.get"), parameters);
			Json key;
			if (command == "transport.play")
				key = "playing";
			else if (command == "transport.toggle")
				key = parameters.value("setting", Json("playing"));
			else if (command == "transport.record" && parameters.value("record", Json(true)) == true)
				key = "record";
			if (!key.is_string())
				return std::nullopt;
			const Json& transport = state("transport.get");
			if (key == "record") // on while transport.toggle would end it: also in the count-in and the pre-roll
				return transport.at("recording") == true || transport.at("countingIn") == true ||
					transport.at("recordWaiting") == true;
			const auto on = transport.find(key.get<std::string>());
			return on != transport.end() && on->is_boolean() ? std::optional(on->get<bool>()) : std::nullopt;
		}

		// What a control with transmit shows.
		struct Shown
		{
			double position = 0.0;  // from 0 to 1
			bool sevenBits = false; // the project keeps the value in 7 bits, a MIDI controller's
		};
		// Of an assignment, now: 0 for a channel, a bus or a quick control that isn't there; nullopt for no assignment
		// and for a command without a state.
		std::optional<Shown> shownBy(const ProjectModel& model, const GenericRemote& remote, CommandContext& context,
			const Json& assignment, std::map<std::string, Json>& states)
		{
			if (assignment.is_null() || assignment.at("target").at("type") == "uiCommand")
				return std::nullopt;
			const Json& target = assignment.at("target");
			if (target.at("type") == "command")
			{
				const std::optional<bool> on = functionState(context, target, states);
				return on ? std::optional(Shown{*on ? 1.0 : 0.0, false}) : std::nullopt;
			}
			const Project& project = model.project();
			const Parameter parameter = parameterOf(remote, project, context, target);
			if (parameter.bus != nullptr)
				return Shown{
					(parameter.bus->volume - g_minChannelVolume) / (project.maxVolume - g_minChannelVolume), false};
			const auto channel = project.channels.find(parameter.channel);
			if (channel == project.channels.end())
				return Shown{};
			if (const std::optional<double> midi = model.midiFaderPosition(channel->second, parameter.target))
				return Shown{*midi, true};
			return Shown{model.controlPosition(channel->second, parameter.target).value_or(0.0), false};
		}

		// Feedback (the Transmit flag, p. 1092): each control with transmit gets the value that its assignment shows
		// when it changed since the device last got it or sent it, and 0 once its assignment has none any more, so that
		// a button of another bank doesn't stay lit.
		// ponytail: looks every transmitting control's parameter up after each command with an event; index them by
		// channel if setups of hundreds of controls make automation playback busy.
		void sendFeedback(
			const ProjectModel& model, const Engine& engine, GenericRemote& remote, CommandContext& context)
		{
			const auto output = remote.setup.at("output").get<std::string>();
			if (output.empty())
				return;
			for (const std::string& event : context.eventNames())
				if (event == "midi.changed")
					remote.sent.clear(); // the device may be back, without what it was sent before
			std::map<std::string, Json> states;
			const Json& controls = remote.setup.at("controls");
			for (size_t index = 0; index < controls.size(); ++index)
			{
				const Json& control = controls.at(index);
				if (!control.at("transmit").get<bool>())
					continue;
				const std::optional<Shown> shown = shownBy(model, remote, context, assignmentOf(remote, index), states);
				const auto sent = remote.sent.find(index);
				if (!shown && sent == remote.sent.end())
					continue;
				const auto maxValue = control.at("maxValue").get<double>();
				const double position = shown ? shown->position : 0.0;
				const int value = static_cast<int>(std::lround(position * maxValue));
				if (sent != remote.sent.end() && sent->second == value)
					continue;
				// A 14-bit fader on a 7-bit value stands well anywhere in its step: a correction would pull at it while
				// it moves.
				if (sent != remote.sent.end() && shown && shown->sevenBits &&
					std::lround(sent->second / maxValue * g_midiFaderMaximum) ==
						std::lround(position * g_midiFaderMaximum))
					continue;
				if (!transmit(model, output, control, value))
				{
					remote.sent.erase(index);
					continue;
				}
				remote.sent[index] = value;
				// Not of a 0: it can't be told from the release of the button, which often follows at once.
				const Json& assignment = assignmentOf(remote, index);
				if (value != 0 && assignment.is_object() && assignment.at("target").at("type") == "command")
				{
					Echo& echo = remote.echoes[keyOf(control)];
					const double now = timeOf(engine);
					if (now - echo.time > g_echoTime)
						echo.values.clear(); // never came
					echo.values.push_back(
						std::min(value, defaultMax(statusOf(control.at("status").get<std::string>()))));
					echo.time = now;
				}
			}
		}

		// Whether a message that came in at time only sends a light's value back, which mustn't run the commands of its
		// controls again. Any other message of theirs since the light went on ends the wait, so a button that sends
		// its releases can be pressed again at once; those from before it, which a busy engine takes later, don't
		// count.
		bool isEcho(GenericRemote& remote, const MessageKey& key, int value, double time)
		{
			const auto echo = remote.echoes.find(key);
			if (echo == remote.echoes.end() || time < echo->second.time)
				return false;
			std::vector<int>& values = echo->second.values;
			const auto returned = std::find(values.begin(), values.end(), value);
			if (returned == values.end() || time - echo->second.time > g_echoTime)
			{
				remote.echoes.erase(echo);
				return false;
			}
			values.erase(returned);
			return true;
		}

		// The setup files of Import and Export (p. 1092): the controls and banks, without the ports, which are this
		// machine's, as XML of GNUbase's own. What an assignment acts on is the JSON of its target.
		constexpr std::array<const char*, 4> g_controlFlags = {"receive", "transmit", "relative", "pickup"};
		constexpr std::array<const char*, 3> g_assignmentFlags = {"pushButton", "toggle", "notAutomated"};

		std::string writeSetup(const Json& setup)
		{
			pugi::xml_document document;
			pugi::xml_node root = document.append_child("GenericRemote");
			for (const Json& control : setup.at("controls"))
			{
				pugi::xml_node node = root.append_child("Control");
				for (const char* key : {"name", "status"})
					node.append_attribute(key) = control.at(key).get<std::string>().c_str();
				for (const char* key : {"channel", "address", "maxValue"})
					node.append_attribute(key) = control.at(key).get<int>();
				for (const char* key : g_controlFlags)
					node.append_attribute(key) = control.at(key).get<bool>();
			}
			for (const Json& bank : setup.at("banks"))
			{
				pugi::xml_node node = root.append_child("Bank");
				node.append_attribute("name") = bank.at("name").get<std::string>().c_str();
				for (const Json& assignment : bank.at("assignments"))
				{
					pugi::xml_node assigned = node.append_child("Assignment");
					if (assignment.is_null())
						continue;
					assigned.append_attribute("target") = assignment.at("target").dump().c_str();
					for (const char* key : g_assignmentFlags)
						assigned.append_attribute(key) = assignment.at(key).get<bool>();
				}
			}
			std::ostringstream out;
			document.save(out, "\t");
			return out.str();
		}

		// What genericRemote.set takes, which checks it.
		Json readSetup(const std::string& path)
		{
			std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
			require(static_cast<bool>(in), "can't open " + path);
			const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
			pugi::xml_document document;
			const pugi::xml_node root =
				document.load_string(text.c_str()) ? document.child("GenericRemote") : pugi::xml_node();
			require(static_cast<bool>(root), path + " isn't a generic remote setup");
			Json controls = Json::array();
			for (const pugi::xml_node node : root.children("Control"))
			{
				Json control = {{"name", node.attribute("name").value()}, {"status", node.attribute("status").value()}};
				for (const char* key : {"channel", "address", "maxValue"})
					control[key] = node.attribute(key).as_int(-1);
				for (const char* key : g_controlFlags)
					control[key] = node.attribute(key).as_bool();
				controls.push_back(std::move(control));
			}
			Json banks = Json::array();
			for (const pugi::xml_node node : root.children("Bank"))
			{
				Json assignments = Json::array();
				for (const pugi::xml_node assigned : node.children("Assignment"))
				{
					const pugi::xml_attribute target = assigned.attribute("target");
					if (!target)
					{
						assignments.push_back(nullptr);
						continue;
					}
					Json assignment = {{"target", Json::parse(target.value(), nullptr, false)}};
					require(!assignment.at("target").is_discarded(), path + " has an assignment that can't be read");
					for (const char* key : g_assignmentFlags)
						assignment[key] = assigned.attribute(key).as_bool();
					assignments.push_back(std::move(assignment));
				}
				banks.push_back({{"name", node.attribute("name").value()}, {"assignments", std::move(assignments)}});
			}
			return {{"controls", std::move(controls)}, {"banks", std::move(banks)}, {"bank", 0}};
		}

		// One remote control change of a parameter, in the one undo step that setParameters records. It starts from
		// what the control shows (#3212): what the automation plays, unless one of the call's changes so far, in
		// changedBefore by channel and target, set the parameter already, as the played values are only announced again
		// after the call.
		void changeParameter(ProjectModel& model, GenericRemote& remote, Project& project, CommandContext& context,
			const Json& change, std::set<std::pair<ObjectId, Json>>& changedBefore, int& applied)
		{
			const Parameter changed = parameterOf(remote, project, context, change);
			const auto channel = project.channels.find(changed.channel);
			if (changed.bus == nullptr && channel == project.channels.end())
				return;
			const Json parameters = {{"channel", changed.channel}, {"target", changed.target}};
			const std::optional<MidiFader> midi =
				changed.bus == nullptr ? midiFader(project, channel->second, changed.target) : std::nullopt;
			Json named = changed.target; // as the played values name it
			double minimum = 0.0;
			double maximum = g_midiFaderMaximum;
			double current = 0.0;
			if (changed.bus != nullptr)
			{
				minimum = g_minChannelVolume;
				maximum = project.maxVolume;
				current = changed.bus->volume;
			}
			else if (midi)
			{
				current = midi->of(channel->second);
				if (changedBefore.count({changed.channel, named}) == 0)
					current = std::round(
						model.midiFaderPosition(channel->second, named).value_or(current / maximum) * maximum);
			}
			else
			{
				try
				{
					const Json parameter = context.call("parameter.get", parameters).at("parameter");
					minimum = parameter.at("minimum").get<double>();
					maximum = parameter.at("maximum").get<double>();
					named = parameter.at("target");
					current = parameter.at("value").get<double>();
					if (changedBefore.count({changed.channel, named}) == 0)
						current = model.playedValue(changed.channel, named).value_or(current);
				}
				catch (const CommandError&)
				{
					return; // the parameter is gone
				}
			}
			if (!(maximum > minimum))
				return;
			double position = (current - minimum) / (maximum - minimum);
			const auto amount = change.at("amount").get<double>();
			const auto mode = change.at("mode").get<std::string>();
			const auto control = change.at("control").get<size_t>();
			PickupState& state = remote.pickups[control];
			double target = amount;
			bool written = true;
			const Json turned = Json::array({model.openedRevision(), changed.channel, changed.target});
			if (mode == "relative")
			{
				if (midi && state.turned == turned && state.value == current)
					position = state.unrounded / maximum;
				target = std::clamp(position + amount, 0.0, 1.0);
			}
			else if (mode == "toggle")
			{
				// From the center of a pan to the right, also where the center is 64 of 127.
				target = position > (midi ? g_midiFaderCenter / maximum : 0.5) ? 0.0 : 1.0;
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
			const double value = minimum + (target * (maximum - minimum));
			if (changed.bus != nullptr)
			{
				const Json result =
					model.runEdit("bus.set", project, {{"bus", changed.bus->id}, {"volume", value}}, context);
				state.value = result.at("bus").at("volume").get<double>();
			}
			else if (midi)
			{
				const auto rounded = static_cast<double>(std::lround(value));
				written = mode != "relative" || rounded != current;
				if (written)
				{
					model.runEdit("channel.set", project,
						{{"channel", changed.channel}, {midi->key, static_cast<int>(rounded)}}, context);
					changedBefore.emplace(changed.channel, named);
				}
				else // a turn within a step leaves the project as it is, but the movement goes on
				{
					model.remoteMovement(context.parameters());
				}
				state.value = rounded;
				state.unrounded = value;
				state.turned = turned;
			}
			else
			{
				Json set = parameters;
				set["value"] = value;
				set["from"] = current; // the linked channels move from there too
				set["held"] = false; // a MIDI control has no release: a jump must not block the lanes it writes (#2873)
				set["automate"] = !change.value("notAutomated", false);
				const Json result = model.runEdit("parameter.set", project, set, context);
				changedBefore.emplace(changed.channel, named);
				state.value = result.at("parameter").at("value").get<double>();
			}
			state.tracking = true;
			state.hardware = amount;
			if (mode == "absolute" && control < remote.setup.at("controls").size())
				remote.sent[control] = static_cast<int>(
					std::lround(amount * remote.setup.at("controls").at(control).at("maxValue").get<int>()));
			if (written)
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
				"messages come from (an input key, backend/in/id, or empty for none); output, the MIDI output port "
				"that the controls with transmit get their parameters' values on, for motor faders and LEDs (an "
				"output key, backend/out/id, or empty for none); smartSwitchDelay, how many ms a button that toggles "
				"a parameter must be held for its release to switch the parameter back, 0 for never; autoSelect, "
				"whether a control that changes a channel gives that channel's track the focus and announces it for "
				"the project window to select (genericRemote.autoSelected); controls, the table of "
				"controls, each with its name, status (cc, noteOn, noteOff, polyPressure, programChange, "
				"programChangeTrigger, channelPressure, pitchBend, nrpn or rpn), channel (0 to 15), address (the "
				"controller, note, program or parameter number, unused by programChange, channelPressure and "
				"pitchBend), maxValue (the value that stands for the top of the range), receive, transmit, relative "
				"(an endless encoder) and pickup flags; banks, each with a name and one assignment, or null, for each "
				"control; bank, the index of the bank in use; learn, the control waiting for a message "
				"(genericRemote.learn) or null; and track, the track whose channel an assignment without a track "
				"changes (genericRemote.focus) or null. An assignment has a target, pushButton, toggle and "
				"notAutomated (its changes write no automation); the "
				"target is {type: \"parameter\", channel, target}, a channel parameter as parameter.list names it "
				"with channel the channel's position among the mixer's channels (the tracks that have a channel, in "
				"the track list's order, from 0; null for the focused track), where a MIDI track also has the targets "
				"volume and pan, its midiVolume and midiPan (channel.set), {type: \"parameter\", bus, channel, target: "
				"{type: \"volume\"}}, the volume of a bus, with bus input or output and channel its position among the "
				"top-level busses of that direction, from 0, {type: \"quickControl\", slot}, a "
				"global quick control (0 to 7) of the instrument with the remote-control focus "
				"(quickControl.globalRemoteFocus), {type: \"command\", command, parameters}, any engine command, or "
				"{type: \"uiCommand\", command, parameters}, a command of the user interface that a key command can "
				"run, which the event genericRemote.uiCommand hands on. A control with transmit gets maxValue while "
				"the function of its command is on and 0 while it is off: transport.play and transport.toggle "
				"(playback), "
				"transport.toggle with a setting, transport.record, and transport.set and metronome.set with switches "
				"or modes (on while they are as the command sets them); other commands send nothing. The setup is "
				"saved globally in the settings "
				"folder, so a channel "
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
				"acts on a value other than 0 only, and a command assignment runs its command for each message, but "
				"not for one that sends the value its light was just switched on with back within 100 ms. "
				"Absolute controls with pickup wait until they reach the parameter's value. The flags transmit and "
				"notAutomated are off when left out.",
				objectSchema(setupProperties()), stateResult, false},
			[remote, setInput, &model](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Json next = remote->setup;
				for (const auto& [key, value] : parameters.items())
					next[key] = value;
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
				next = complete(std::move(next));
				const bool inputChanged = next.at("input") != remote->setup.at("input");
				replaceSetup(model, *remote, std::move(next));
				if (remote->learn >= static_cast<int>(remote->setup.at("controls").size()))
					remote->learn = -1;
				remote->pickups.clear();
				remote->pressed.clear();
				save(*remote, context);
				if (inputChanged)
					setInput(remote->setup.at("input").get<std::string>());
				return stateOf(*remote);
			});
		const Json pathSchema = objectSchema({{"path", {{"type", "string"}}}}, {"path"});
		engine.registerCommand(
			{"genericRemote.export", 1,
				"Export (reference manual p. 1092): writes the generic remote's controls and banks into a setup file "
				"at "
				"path, XML that genericRemote.import reads. The ports and options are left out, as they belong to this "
				"machine.",
				pathSchema, objectSchema(Json::object()), true, false, true},
			[remote](CommandContext& context)
			{
				const std::string path = context.parameters().at("path").get<std::string>();
				std::ofstream out(std::filesystem::u8path(path), std::ios::binary | std::ios::trunc);
				out << writeSetup(remote->setup);
				out.close();
				require(static_cast<bool>(out), "can't write " + path);
				return Json::object();
			});
		engine.registerCommand(
			{"genericRemote.import", 1,
				"Import (reference manual p. 1092): replaces the generic remote's controls and banks with those of the "
				"setup file at path (genericRemote.export) and uses its first bank; a file that doesn't fit changes "
				"nothing. Emits genericRemote.changed and returns the setup.",
				pathSchema, stateResult, false},
			[](CommandContext& context)
			{
				return context.call("genericRemote.set", readSetup(context.parameters().at("path").get<std::string>()));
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
				focusTrack(*remote, id);
				model.setRemoteFocus(id); // for the controller surfaces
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
				remote->pressed.clear();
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
				"runs as if called, and one that fails announces genericRemote.failed and leaves the rest. A command "
				"of the user interface is announced as genericRemote.uiCommand with its control, command and "
				"parameters. time, in ms, is when the messages came in (now when left out), for the smart switch.",
				objectSchema({{"events", {{"type", "array"}, {"items", eventSchema}}}, {"time", {{"type", "number"}}}},
					{"events"}),
				objectSchema(Json::object()), false},
			[remote, &model, &engine](CommandContext& context)
			{
				const double now = context.parameters().value("time", timeOf(engine));
				const double smartSwitch = remote->setup.at("smartSwitchDelay").get<double>();
				Json pending = Json::array();
				const auto flush = [&]
				{
					if (!pending.empty())
					{
						Json changes = {{"changes", std::move(pending)}};
						if (const auto time = context.parameters().find("time"); time != context.parameters().end())
							changes["time"] = *time;
						context.call("genericRemote.setParameters", changes);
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
							Json next = remote->setup;
							Json& control = next.at("controls").at(static_cast<size_t>(remote->learn));
							control["status"] = nameOf(message.status);
							control["channel"] = message.channel;
							control["address"] = usesAddress(message.status) ? message.address : 0;
							control["maxValue"] = defaultMax(message.status);
							replaceSetup(model, *remote, std::move(next));
							remote->learn = -1;
							learned = true;
							break;
						}
						const MessageKey sender = {static_cast<int>(message.status), message.channel, message.address};
						if (isEcho(*remote, sender, message.value, now))
							continue;
						const size_t controls = remote->setup.at("controls").size();
						for (size_t index = 0; index < controls; ++index)
						{
							const Json control = remote->setup.at("controls").at(index);
							const Json assignment = assignmentOf(*remote, index);
							if (!control.at("receive").get<bool>() || keyOf(control) != sender || assignment.is_null())
								continue;
							const int maxValue = control.at("maxValue").get<int>();
							const int raw = message.value < 0 ? maxValue : std::min(message.value, maxValue);
							const Json& target = assignment.at("target");
							const auto type = target.at("type").get<std::string>();
							const bool pushButton = assignment.at("pushButton").get<bool>();
							const bool toggle = assignment.at("toggle").get<bool>();
							if (pushButton && raw == 0)
							{
								// A smart switch held long enough switches back when it is released (p. 1081).
								const auto pressed = remote->pressed.find(index);
								const bool back = smartSwitch > 0.0 && pressed != remote->pressed.end() &&
									now - pressed->second >= smartSwitch;
								if (pressed != remote->pressed.end())
									remote->pressed.erase(pressed);
								if (!back)
									continue;
							}
							else if (pushButton && toggle && (type == "parameter" || type == "quickControl"))
							{
								remote->pressed.try_emplace(index, now);
							}
							if (type == "uiCommand")
							{
								context.emit("genericRemote.uiCommand",
									{{"control", index}, {"command", target.at("command")},
										{"parameters", target.value("parameters", Json::object())}});
								continue;
							}
							if (type == "command")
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
							Json change = {{"control", index}, {"pickup", control.at("pickup")},
								{"notAutomated", assignment.at("notAutomated")}};
							for (const char* key : {"bus", "channel", "target", "slot"})
								if (target.contains(key))
									change[key] = target.at(key);
							if (remote->setup.at("autoSelect").get<bool>() && type == "parameter" &&
								!target.contains("bus") && !target.value("channel", Json(nullptr)).is_null())
							{
								const Project& project = model.project();
								const auto channel =
									project.channels.find(channelAt(*remote, project, target.at("channel")));
								if (channel != project.channels.end() && channel->second.track != remote->track &&
									project.trackById.count(channel->second.track) != 0)
								{
									// Selected changes before this one belong to the track selected until now.
									const ObjectId track = channel->second.track;
									flush();
									focusTrack(*remote, track);
									context.emit("genericRemote.changed", stateOf(*remote));
									context.emit("genericRemote.autoSelected", {{"track", remote->track}});
								}
							}
							if (control.at("relative").get<bool>())
							{
								const int turns = raw & 0x7F;
								const int delta = (turns & 0x40) != 0 ? -(turns & 0x3F) : turns;
								change["mode"] = "relative";
								change["amount"] = static_cast<double>(delta) / maxValue;
							}
							else
							{
								change["mode"] = toggle ? "toggle" : "absolute";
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
				"or left out for the focused track, genericRemote.focus; with bus, input or output, the bus's position "
				"among the top-level busses of that direction) and the parameter's "
				"target as in genericRemote.setup, or slot, a global quick control as in genericRemote.setup, mode "
				"(absolute, with amount the position in the parameter's "
				"range from 0 to 1; relative, with amount the share of the range to move by; or toggle, which "
				"switches between minimum and maximum), whether the control picks up and whether the change is "
				"notAutomated. Each starts from what the parameter's control shows, which is what its automation plays "
				"(automation.values) or else its value. Changes of channels "
				"that don't exist or parameters that no longer exist are skipped, and pick-up holds back an "
				"absolute change until the control reaches the parameter. Each is a parameter.set, a bus.set of the "
				"volume or, for a MIDI track's volume and pan, a channel.set of midiVolume or midiPan. Returns how "
				"many it applied. " +
					std::string(g_remoteMovementText),
				objectSchema(
					{{"changes",
						 {{"type", "array"},
							 {"items",
								 objectSchema(
									 {{"control", {{"type", "integer"}, {"minimum", 0}}}, {"bus", busSchema()},
										 {"channel", {{"type", {"integer", "null"}}, {"minimum", 0}}},
										 {"target", {{"type", "object"}}},
										 {"slot",
											 {{"type", "integer"}, {"minimum", 0},
												 {"maximum", g_maxQuickControls - 1}}},
										 {"notAutomated", {{"type", "boolean"}}},
										 {"mode", {{"type", "string"}, {"enum", {"absolute", "relative", "toggle"}}}},
										 {"amount", {{"type", "number"}}}, {"pickup", {{"type", "boolean"}}}},
									 {"control", "mode", "amount", "pickup"})}}},
						{"time", {{"type", "number"}}}},
					{"changes"}),
				objectSchema({{"applied", {{"type", "integer"}}}}, {"applied"}), false},
			"Remote control",
			[&model, remote](Project& project, CommandContext& context)
			{
				int applied = 0;
				std::set<std::pair<ObjectId, Json>> changed;
				for (const Json& change : context.parameters().at("changes"))
					require(change.contains("target") || change.contains("slot"), "a change names its target or slot");
				for (const Json& change : context.parameters().at("changes"))
					changeParameter(model, *remote, project, context, change, changed, applied);
				if (applied == 0)
					context.markUnchanged();
				return Json{{"applied", applied}};
			},
			[&model](const Json& parameters) { return model.remoteMovement(parameters); });
		model.addRemoteFeedback(
			[&model, &engine, remote](CommandContext& context) { sendFeedback(model, engine, *remote, context); });
	}
}
