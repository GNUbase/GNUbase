// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/mackiecontrol.h"

#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/volumescale.h"
#include "engine/engine.h"
#include "engine/settings/store.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::midi
{
	namespace
	{
		constexpr size_t g_strips = 8;          // one device's channel strips; together the devices form one surface
		constexpr size_t g_maxDevices = 8;      // a main unit and its extenders
		constexpr int g_faderRange = 16383;     // the faders' 14-bit range
		constexpr double g_vpotStep = 1.0 / 64; // a V-pot click's share of the pan's range

		// The protocol's messages, on MIDI channel 0: the channel strips' buttons as notes, the V-pots as control
		// changes 16 to 23 (48 to 55 are their LED rings, output only), the faders as pitch bends on the strip's MIDI
		// channel, the master fader's on channel 8.
		constexpr int g_noteRec = 0;       // + strip
		constexpr int g_noteSolo = 8;      // + strip
		constexpr int g_noteMute = 16;     // + strip
		constexpr int g_noteSelect = 24;   // + strip
		constexpr int g_noteVpotPush = 32; // + strip
		constexpr int g_noteBankLeft = 46;
		constexpr int g_noteBankRight = 47;
		constexpr int g_noteShift = 70;
		constexpr int g_noteStop = 93;
		constexpr int g_notePlay = 94;
		constexpr int g_noteRecord = 95;
		constexpr int g_noteFaderTouch = 104; // + strip; the master fader's touch is note 112
		constexpr int g_ccVpot = 16;          // + strip
		constexpr int g_ccVpotRing = 48;      // + strip, output only: the V-pot's LED ring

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

		// One device's saved setup: its id, name, ports and Enable Auto Select.
		const Json& deviceSchema()
		{
			static const Json schema =
				objectSchema({{"id", {{"type", "integer"}, {"minimum", 1}}}, {"name", {{"type", "string"}}},
								 {"input", {{"type", "string"}}}, {"output", {{"type", "string"}}},
								 {"autoSelect", {{"type", "boolean"}}}},
					{"id", "name", "input", "output", "autoSelect"});
			return schema;
		}

		const Json& devicesSchema()
		{
			static const Json schema = {{"type", "array"}, {"maxItems", g_maxDevices}, {"items", deviceSchema()}};
			return schema;
		}

		const settings::Format& mackieControlFormat()
		{
			static const settings::Format format{"mackie-controls", 1,
				{{"mackieControl.devices",
					"The Mackie Control protocol's devices (mackieControl.add, docs/features/mackie-control.md): each "
					"with its id, name, MIDI input and output ports (keys backend/in/id and backend/out/id, empty for "
					"none) and Enable Auto Select.",
					devicesSchema(), Json::array()}},
				{}};
			return format;
		}

		struct Device
		{
			int id = 0;
			std::string name;
			std::string input;
			std::string output;
			bool autoSelect = false;
			// What the device last got on its output, by "fader:<strip>", "ring:<strip>", "led:<note>" and "master".
			std::map<std::string, int> sent;
		};

		struct MackieControl
		{
			explicit MackieControl(const std::filesystem::path& directory) : store(mackieControlFormat(), directory)
			{
				for (const Json& saved : store.value("mackieControl.devices"))
					devices.push_back(Device{saved.at("id").get<int>(), saved.at("name").get<std::string>(),
						saved.at("input").get<std::string>(), saved.at("output").get<std::string>(),
						saved.at("autoSelect").get<bool>(), {}});
			}

			settings::Store store;
			std::vector<Device>
				devices;           // in the order they were added; device i's strips are the surface's 8*i to 8*i+7
			int bank = 0;          // the channel set's first channel, as a position among the mixer's channels
			ObjectId selected = 0; // the selected channel's id, 0 for none, so that the surface follows it when
								   // tracks are added, moved or removed around it
			bool shift = false;    // the SHIFT button is held
		};

		Json deviceToJson(const Device& device)
		{
			return {{"id", device.id}, {"name", device.name}, {"input", device.input}, {"output", device.output},
				{"autoSelect", device.autoSelect}};
		}

		// The mixer's channels, in the track list's order: the tracks that have a channel.
		std::vector<ObjectId> mixerChannels(const Project& project)
		{
			std::vector<ObjectId> channels;
			for (const ObjectId id : project.trackOrder())
				if (const ObjectId channel = project.trackById.at(id).channel; channel != 0)
					channels.push_back(channel);
			return channels;
		}

		// The channel at a position among the mixer's channels, 0 for none.
		ObjectId channelAt(const Project& project, size_t position)
		{
			const std::vector<ObjectId> channels = mixerChannels(project);
			return position < channels.size() ? channels[position] : 0;
		}

		// What mackieControl.list returns: the devices and the session state.
		Json listOf(const MackieControl& mackie, const Project& project)
		{
			Json devices = Json::array();
			for (const Device& device : mackie.devices)
				devices.push_back(deviceToJson(device));
			// The selected channel's position among the mixer's channels, or null when it isn't among them.
			int position = -1;
			if (mackie.selected != 0)
			{
				const std::vector<ObjectId> channels = mixerChannels(project);
				const auto found = std::find(channels.begin(), channels.end(), mackie.selected);
				if (found != channels.end())
					position = static_cast<int>(found - channels.begin());
			}
			return {{"devices", std::move(devices)}, {"bank", mackie.bank},
				{"selected", position >= 0 ? Json(position) : Json(nullptr)}};
		}

		Device* findDevice(MackieControl& mackie, int id)
		{
			for (Device& device : mackie.devices)
				if (device.id == id)
					return &device;
			return nullptr;
		}

		int nextId(const MackieControl& mackie)
		{
			int id = 1;
			for (const Device& device : mackie.devices)
				id = std::max(id, device.id + 1);
			return id;
		}

		void save(MackieControl& mackie, const Project& project, CommandContext& context)
		{
			Json devices = Json::array();
			for (const Device& device : mackie.devices)
				devices.push_back(deviceToJson(device));
			mackie.store.set("mackieControl.devices", std::move(devices));
			context.emit("mackieControl.changed", listOf(mackie, project));
		}

		std::vector<std::string> inputKeys(const MackieControl& mackie)
		{
			std::vector<std::string> keys;
			keys.reserve(mackie.devices.size());
			for (const Device& device : mackie.devices)
				keys.push_back(device.input);
			return keys;
		}

		// Sends the device one message, if the output is there. Records what it got, or forgets it when it didn't.
		void send(ProjectModel& model, Device& device, const std::string& key, int value, uint8_t status, int data1,
			int data2)
		{
			audio::MidiMessage message;
			message.size = 3;
			message.bytes = {status, static_cast<uint8_t>(data1 & 0x7F), static_cast<uint8_t>(data2 & 0x7F)};
			if (model.playMidiOutput(device.output, message))
				device.sent[key] = value;
			else
				device.sent.erase(key);
		}

		void sendIfChanged(ProjectModel& model, Device& device, const std::string& key, int value, uint8_t status,
			int data1, int data2)
		{
			const auto sent = device.sent.find(key);
			if (sent != device.sent.end() && sent->second == value)
				return;
			send(model, device, key, value, status, data1, data2);
		}

		// Feedback: the motor faders, the V-pots' LED rings and the buttons' LEDs follow the channels of the current
		// channel set, the master fader the main mix bus's volume. Only what changed since the device last got it.
		void sendFeedback(ProjectModel& model, MackieControl& mackie, CommandContext& context)
		{
			// Nothing to send without a device that has an output.
			bool anyOutput = false;
			for (const Device& device : mackie.devices)
				if (!device.output.empty())
					anyOutput = true;
			if (!anyOutput)
				return;
			for (const std::string& event : context.eventNames())
				if (event == "midi.changed")
					for (Device& device : mackie.devices)
						device.sent.clear(); // the device may be back, without what it was sent before
			const Project& project = model.project();
			const std::vector<ObjectId> channels = mixerChannels(project);
			// The channel set is held when channels go away: the bank stops at the last channels.
			const size_t width = g_strips * mackie.devices.size();
			const int most = channels.size() > width ? static_cast<int>(channels.size() - width) : 0;
			mackie.bank = std::clamp(mackie.bank, 0, most);
			for (size_t index = 0; index < mackie.devices.size(); ++index)
			{
				Device& device = mackie.devices[index];
				if (device.output.empty())
					continue;
				const size_t base = static_cast<size_t>(mackie.bank) + (g_strips * index);
				for (int strip = 0; strip < static_cast<int>(g_strips); ++strip)
				{
					const size_t position = base + static_cast<size_t>(strip);
					const ObjectId channelId = position < channels.size() ? channels[position] : 0;
					const auto channel = channelId != 0 ? project.channels.find(channelId) : project.channels.end();
					// The fader shows the channel's volume on the mixer's fader scale, 0 for a channel that isn't
					// there. The faders are a closed servo loop: the host sends each fader message back, or the fader
					// returns to its old place, so a fader that just moved gets no entry here and is sent again.
					int fader = 0;
					if (channel != project.channels.end())
						if (const auto volume = model.controlPosition(channel->second, {{"type", "volume"}}))
						{
							const double maximum = project.maxVolume;
							const double decibels = g_minChannelVolume + (*volume * (maximum - g_minChannelVolume));
							fader = static_cast<int>(std::lround(volumePosition(decibels, maximum) * g_faderRange));
						}
					sendIfChanged(model, device, "fader:" + std::to_string(strip), fader,
						static_cast<uint8_t>(0xE0 | strip), fader & 0x7F, fader >> 7);
					// The V-pot's ring shows the channel's pan as a single dot, 1 to 11 around the center, with the
					// center LED (bit 6) lit at the center; 0 for a channel that isn't there or has no pan.
					int ring = 0;
					if (channel != project.channels.end())
						if (const auto pan = model.controlPosition(channel->second, {{"type", "pan"}}))
							ring = 1 + static_cast<int>(std::lround(*pan * 10.0));
					const int ringValue = (ring == 6 ? 0x40 : 0x00) | ring;
					sendIfChanged(model, device, "ring:" + std::to_string(strip), ringValue, 0xB0, g_ccVpotRing + strip,
						ringValue);
					// The buttons' LEDs: record arm, solo, mute, and the selected channel's select.
					const bool there = channel != project.channels.end();
					const int leds[] = {
						(g_noteRec + strip), (g_noteSolo + strip), (g_noteMute + strip), (g_noteSelect + strip)};
					const bool on[] = {there && channel->second.recordEnable, there && channel->second.solo,
						there && channel->second.mute, there && mackie.selected == channelId};
					for (int led = 0; led < 4; ++led)
						sendIfChanged(model, device, "led:" + std::to_string(leds[led]), on[led] ? 127 : 0, 0x90,
							leds[led], on[led] ? 127 : 0);
				}
				// The main unit's master fader shows the main mix bus's volume, on the same scale.
				if (index == 0)
				{
					const ObjectId busId = mainMix(project);
					int fader = 0;
					for (const Bus& bus : project.busses)
						if (bus.id == busId && project.maxVolume > g_minChannelVolume)
							fader = static_cast<int>(std::lround(
								volumePosition(
									std::clamp(bus.volume, g_minChannelVolume, project.maxVolume), project.maxVolume) *
								g_faderRange));
					sendIfChanged(model, device, "master", fader, 0xE8, fader & 0x7F, fader >> 7);
				}
			}
		}

		// One change of the edit mackieControl.setChannels applies.
		void applyChange(
			ProjectModel& model, Project& project, CommandContext& context, const Json& change, int& applied)
		{
			if (change.contains("parameter"))
			{
				const std::string parameter = change.at("parameter").get<std::string>();
				const std::string mode = change.at("mode").get<std::string>();
				const double amount = change.at("amount").get<double>();
				if (change.contains("bus"))
				{
					// The master fader: the main mix bus's volume.
					const ObjectId busId = change.at("bus").get<ObjectId>();
					for (const Bus& bus : project.busses)
						if (bus.id == busId && project.maxVolume > g_minChannelVolume)
						{
							const double minimum = g_minChannelVolume;
							const double maximum = project.maxVolume;
							// A fader's position is on the mixer's fader scale, not linear in dB.
							double target = mode == "absolute"
								? volumeAt(amount, maximum)
								: std::clamp(bus.volume + (amount * (maximum - minimum)), minimum, maximum);
							model.runEdit("bus.set", project, {{"bus", busId}, {"volume", target}}, context);
							++applied;
							return;
						}
					return;
				}
				const ObjectId channelId = change.at("channel").get<ObjectId>();
				const auto channel = project.channels.find(channelId);
				if (channel == project.channels.end())
					return;
				Json target = {{"type", parameter}};
				Json got;
				try
				{
					got = context.call("parameter.get", {{"channel", channelId}, {"target", target}});
				}
				catch (const CommandError&)
				{
					return; // the parameter is gone
				}
				const Json& described = got.at("parameter");
				const double minimum = described.at("minimum").get<double>();
				const double maximum = described.at("maximum").get<double>();
				if (!(maximum > minimum))
					return;
				// A fader's position is on the mixer's fader scale, not linear in dB.
				double value = mode == "absolute" && parameter == "volume" ? volumeAt(amount, maximum)
																		   : minimum + (amount * (maximum - minimum));
				if (mode == "relative")
					value = std::clamp(
						described.at("value").get<double>() + (amount * (maximum - minimum)), minimum, maximum);
				const Json set = {{"channel", channelId}, {"target", std::move(target)}, {"value", value},
					{"held", false}, {"automate", true}};
				model.runEdit("parameter.set", project, set, context);
				++applied;
				return;
			}
			// A channel's button: mute, solo, record arm or listen, as it is now switched to the other state.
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
	}

	void registerMackieControlCommands(
		ProjectModel& model, Engine& engine, const std::function<void(const std::vector<std::string>&)>& setInputs)
	{
		const auto mackie = std::make_shared<MackieControl>(engine.settingsDirectory());
		setInputs(inputKeys(*mackie));
		const Json listResult =
			objectSchema({{"devices", devicesSchema()}, {"bank", {{"type", "integer"}, {"minimum", 0}}},
							 {"selected", {{"type", {"integer", "null"}}, {"minimum", 0}}}},
				{"devices", "bank", "selected"});
		const Json deviceParameter = {{"type", "integer"}, {"minimum", 1}};
		engine.registerCommand(
			{"mackieControl.list", 1,
				"The Mackie Control protocol's remote devices (docs/features/mackie-control.md): devices, each with "
				"its "
				"id, name, input and output MIDI ports (keys backend/in/id and backend/out/id, empty for none) and "
				"autoSelect (Enable Auto Select: touching a fader selects its channel); bank, the channel set's first "
				"channel as a position among the mixer's channels (the tracks that have a channel, in the track list's "
				"order, from 0); and selected, the selected channel's position or null. The devices' setups are saved "
				"globally in the settings folder; bank and selected are session state.",
				objectSchema(Json::object()), listResult, true},
			[mackie, &model](CommandContext&) { return listOf(*mackie, model.project()); });
		engine.registerCommand(
			{"mackieControl.add", 1,
				"Adds a Mackie Control device (a main unit or an extender: its eight strips follow the devices before "
				"it, as one continuous surface) with the given input and output MIDI ports (keys backend/in/id and "
				"backend/out/id, empty for none) and name (\"Mackie Control N\" by default). At most 8 devices. It is "
				"saved globally in the settings folder, not in the project; emits mackieControl.changed and returns "
				"the list (mackieControl.list).",
				objectSchema(
					{{"input", {{"type", "string"}}}, {"output", {{"type", "string"}}}, {"name", {{"type", "string"}}}},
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
					device.sent.clear();
				mackie->bank = 0;
				mackie->selected = 0;
				save(*mackie, model.project(), context);
				setInputs(inputKeys(*mackie));
				return listOf(*mackie, model.project());
			});
		engine.registerCommand(
			{"mackieControl.set", 1,
				"Changes the Mackie Control device with this id: name, input and output MIDI ports (keys "
				"backend/in/id and backend/out/id, empty for none) and autoSelect (Enable Auto Select). It is saved "
				"globally in the settings folder; emits mackieControl.changed and returns the list "
				"(mackieControl.list). Messages of an input that another device now has are ignored, and everything "
				"the "
				"device shows is sent again.",
				objectSchema(
					{{"device", deviceParameter}, {"name", {{"type", "string"}}}, {"input", {{"type", "string"}}},
						{"output", {{"type", "string"}}}, {"autoSelect", {{"type", "boolean"}}}},
					{"device"}),
				listResult, false},
			[mackie, setInputs, &model](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const int id = parameters.at("device").get<int>();
				Device* device = findDevice(*mackie, id);
				require(device != nullptr, "no device " + std::to_string(id));
				const bool inputChanged = parameters.contains("input") && parameters.at("input") != device->input;
				if (parameters.contains("name"))
					device->name = parameters.at("name").get<std::string>();
				if (inputChanged)
					device->input = parameters.at("input").get<std::string>();
				if (parameters.contains("output"))
					device->output = parameters.at("output").get<std::string>();
				if (parameters.contains("autoSelect"))
					device->autoSelect = parameters.at("autoSelect").get<bool>();
				device->sent.clear();
				save(*mackie, model.project(), context);
				if (inputChanged)
					setInputs(inputKeys(*mackie));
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
				"(0 to 16383, where 0 dB is at three quarters, engine/document/volumescale.h); a V-pot (a control "
				"change 16 to 23) moves its channel's pan by the clicks (bit 6 of the value is the direction, the "
				"lower "
				"six bits the number of clicks); the REC, SOLO, MUTE and SELECT buttons (notes 0 to 7, 8 to 15, 16 to "
				"23, 24 to 31) switch the channel's record arm, solo, mute, or select it; a V-pot's push (notes 32 to "
				"39) switches the channel's listen; the BANK buttons (notes 46 and 47, with SHIFT held, note 70, in "
				"steps of 1) shift the channel set by 8; the STOP, PLAY and RECORD buttons (notes 93, 94, 95) run "
				"transport.stop, transport.play and transport.toggle with setting record; a fader's touch (notes 104 "
				"to "
				"111) selects its channel when the device has Enable Auto Select, and mackieControl.selected announces "
				"it with the track. The changes of one call are undo steps of mackieControl.setChannels, one movement "
				"one step. time, in ms, is when the messages came in (now when left out).",
				objectSchema({{"events", {{"type", "array"}, {"items", eventSchema}}}, {"time", {{"type", "number"}}}},
					{"events"}),
				objectSchema(Json::object()), false},
			[mackie, &model](CommandContext& context)
			{
				const Project& project = model.project();
				Json pending = Json::array();
				const auto flush = [&]
				{
					if (!pending.empty())
					{
						Json changes = {{"changes", std::move(pending)}};
						if (const auto time = context.parameters().find("time"); time != context.parameters().end())
							changes["time"] = *time;
						context.call("mackieControl.setChannels", changes);
					}
					pending = Json::array();
				};
				// Selects the channel at this position among the mixer's channels: the selected channel of the
				// surface, kept by its id so that it stays the selected one when tracks come and go around it, and
				// announced for the project window to select, on every press.
				const auto select = [&](size_t position)
				{
					const ObjectId channel = channelAt(project, position);
					if (channel == 0)
						return;
					mackie->selected = channel;
					const auto found = project.channels.find(channel);
					if (found != project.channels.end() && found->second.track != 0)
					{
						context.emit("mackieControl.changed", listOf(*mackie, project));
						context.emit("mackieControl.selected", {{"track", found->second.track}});
					}
				};
				// Shifts the channel set by the given number of channels, held at the last channels.
				const auto shiftBank = [&](int delta)
				{
					const size_t count = mixerChannels(project).size();
					const size_t width = g_strips * mackie->devices.size();
					const int most = count > width ? static_cast<int>(count - width) : 0;
					const int bank = std::clamp(mackie->bank + delta, 0, most);
					if (bank == mackie->bank)
						return;
					mackie->bank = bank;
					for (Device& device : mackie->devices)
						device.sent.clear(); // the strips show other channels now
					context.emit("mackieControl.changed", listOf(*mackie, project));
				};
				for (const Json& event : context.parameters().at("events"))
				{
					// The device whose input port the message came from; without a port, the first device.
					size_t index = 0;
					if (const auto port = event.find("port"); port != event.end())
					{
						index = mackie->devices.size();
						for (size_t at = 0; at < mackie->devices.size(); ++at)
							if (!mackie->devices[at].input.empty() &&
								port->get<uint64_t>() == chordPadPortHash(mackie->devices[at].input))
								index = at;
						if (index == mackie->devices.size())
							continue;
					}
					if (mackie->devices.empty())
						continue;
					Device& device = mackie->devices[index];
					const int status = event.at("status").get<int>();
					const int channel = event.at("channel").get<int>();
					const int data1 = event.at("data1").get<int>();
					const int data2 = event.at("data2").get<int>();
					const size_t base = static_cast<size_t>(mackie->bank) + (g_strips * index);
					const auto channelOf = [&](int strip)
					{ return channelAt(project, base + static_cast<size_t>(strip)); };
					switch (status)
					{
					case 0xE0: // a fader's position, 14 bits
					{
						const int value = data1 | (data2 << 7);
						if (channel < static_cast<int>(g_strips))
						{
							const std::string key = "fader:" + std::to_string(channel);
							const ObjectId channelId = channelOf(channel);
							if (channelId == 0)
							{
								// A strip without a channel has no volume to set: its fader goes back to 0.
								send(model, device, key, 0, static_cast<uint8_t>(0xE0 | channel), 0, 0);
								break;
							}
							pending.push_back({{"channel", channelId}, {"parameter", "volume"}, {"mode", "absolute"},
								{"amount", static_cast<double>(value) / g_faderRange}});
							// The faders are a closed servo loop: the host sends each fader message back, so
							// forget what the device last got and let the feedback send the position the channel
							// really has, also when this changed nothing.
							device.sent.erase(key);
						}
						else if (channel == 8 && index == 0)
						{
							pending.push_back({{"bus", mainMix(project)}, {"parameter", "volume"}, {"mode", "absolute"},
								{"amount", static_cast<double>(value) / g_faderRange}});
							device.sent.erase("master");
						}
						break;
					}
					case 0xB0: // a V-pot's rotation
						if (data1 >= g_ccVpot && data1 < g_ccVpot + static_cast<int>(g_strips))
						{
							const int strip = data1 - g_ccVpot;
							const ObjectId channelId = channelOf(strip);
							if (channelId == 0)
								break;
							const int turns = data2 & 0x3F;
							const int delta = (data2 & 0x40) != 0 ? -turns : turns;
							pending.push_back({{"channel", channelId}, {"parameter", "pan"}, {"mode", "relative"},
								{"amount", delta * g_vpotStep}});
						}
						break;
					case 0x90:
					case 0x80: // the buttons, as note on and off
					{
						const int note = data1;
						const bool on = status == 0x90 && data2 > 0;
						if (note == g_noteShift)
						{
							mackie->shift = on;
							break;
						}
						if (note >= g_noteFaderTouch && note < g_noteFaderTouch + static_cast<int>(g_strips))
						{
							if (on && device.autoSelect)
								select(base + static_cast<size_t>(note - g_noteFaderTouch));
							break;
						}
						if (!on)
							break;
						if (note >= g_noteRec && note < g_noteRec + static_cast<int>(g_strips))
						{
							const ObjectId channelId = channelOf(note - g_noteRec);
							const auto found =
								channelId != 0 ? project.channels.find(channelId) : project.channels.end();
							if (found != project.channels.end())
								pending.push_back({{"channel", channelId}, {"state", "recordEnable"},
									{"value", !found->second.recordEnable}});
						}
						else if (note >= g_noteSolo && note < g_noteSolo + static_cast<int>(g_strips))
						{
							const ObjectId channelId = channelOf(note - g_noteSolo);
							const auto found =
								channelId != 0 ? project.channels.find(channelId) : project.channels.end();
							if (found != project.channels.end())
								pending.push_back(
									{{"channel", channelId}, {"state", "solo"}, {"value", !found->second.solo}});
						}
						else if (note >= g_noteMute && note < g_noteMute + static_cast<int>(g_strips))
						{
							const ObjectId channelId = channelOf(note - g_noteMute);
							const auto found =
								channelId != 0 ? project.channels.find(channelId) : project.channels.end();
							if (found != project.channels.end())
								pending.push_back(
									{{"channel", channelId}, {"state", "mute"}, {"value", !found->second.mute}});
						}
						else if (note >= g_noteSelect && note < g_noteSelect + static_cast<int>(g_strips))
						{
							select(base + static_cast<size_t>(note - g_noteSelect));
						}
						else if (note >= g_noteVpotPush && note < g_noteVpotPush + static_cast<int>(g_strips))
						{
							const ObjectId channelId = channelOf(note - g_noteVpotPush);
							const auto found =
								channelId != 0 ? project.channels.find(channelId) : project.channels.end();
							if (found != project.channels.end())
								pending.push_back(
									{{"channel", channelId}, {"state", "listen"}, {"value", !found->second.listen}});
						}
						else if (note == g_noteBankLeft)
						{
							shiftBank(mackie->shift ? -1 : -static_cast<int>(g_strips));
						}
						else if (note == g_noteBankRight)
						{
							shiftBank(mackie->shift ? 1 : static_cast<int>(g_strips));
						}
						else if (note == g_noteStop)
						{
							flush();
							context.call("transport.stop");
						}
						else if (note == g_notePlay)
						{
							flush();
							context.call("transport.play");
						}
						else if (note == g_noteRecord)
						{
							flush();
							context.call("transport.toggle", {{"setting", "record"}});
						}
						break;
					}
					default:
						break;
					}
				}
				flush();
				return Json::object();
			});
		model.addEdit(
			engine,
			{"mackieControl.setChannels", 1,
				"Changes the mixer's channels and the main mix bus for a Mackie Control device: each change has "
				"channel "
				"(a channel id) with parameter (volume or pan), mode (absolute, with amount the position in the "
				"parameter's range from 0 to 1, for volume on the mixer's fader scale, where 0 dB is at three "
				"quarters; "
				"or relative, with amount the share of the range to move by) or state "
				"(mute, solo, recordEnable or listen, with value the state to set), or bus (a bus id) with parameter "
				"volume, mode and amount for the master fader. Changes of channels that don't exist, of parameters "
				"that no longer exist and of states the channel doesn't have (record arm on a group or effect "
				"channel, listen on a MIDI channel) are skipped. Each is a parameter.set, channel.set or bus.set. "
				"Returns how many it applied. " +
					std::string(g_remoteMovementText),
				objectSchema(
					{{"changes",
						 {{"type", "array"},
							 {"items",
								 objectSchema({{"channel", {{"type", "integer"}, {"minimum", 1}}},
												  {"bus", {{"type", "integer"}, {"minimum", 1}}},
												  {"parameter", {{"type", "string"}, {"enum", {"volume", "pan"}}}},
												  {"mode", {{"type", "string"}, {"enum", {"absolute", "relative"}}}},
												  {"amount", {{"type", "number"}}},
												  {"state",
													  {{"type", "string"},
														  {"enum", {"mute", "solo", "recordEnable", "listen"}}}},
												  {"value", {{"type", "boolean"}}}},
									 {})}}},
						{"time", {{"type", "number"}}}},
					{"changes"}),
				objectSchema({{"applied", {{"type", "integer"}}}}, {"applied"}), false},
			"Remote control",
			[&model, mackie](Project& project, CommandContext& context)
			{
				int applied = 0;
				for (const Json& change : context.parameters().at("changes"))
					require(change.contains("parameter") != change.contains("state"),
						"a change has a parameter or a state");
				for (const Json& change : context.parameters().at("changes"))
					applyChange(model, project, context, change, applied);
				if (applied == 0)
					context.markUnchanged();
				return Json{{"applied", applied}};
			},
			[&model](const Json& parameters) { return model.remoteMovement(parameters); });
		model.addRemoteFeedback([&model, mackie](CommandContext& context) { sendFeedback(model, *mackie, context); });
	}
}
