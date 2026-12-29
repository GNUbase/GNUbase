// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/mackiesurface.h"

#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/document/volumescale.h"
#include "engine/processors/builtin.h"
#include "engine/time/timecode.h"
#include "platform/audio/device.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>

namespace gnubase::engine::midi::mackie
{
	namespace
	{
		constexpr double g_clicks = 64.0;   // V-pot clicks over a continuous parameter's range
		constexpr size_t g_cellWidth = 7;   // the display's characters per strip
		constexpr size_t g_rowWidth = 56;   // and per device, in each of its two rows
		constexpr size_t g_subtitleAt = 17; // where a row's title, subtitle and page number stand
		constexpr size_t g_pageAt = 46;
		constexpr double g_signalLedDb = -70.0;   // meter levels at or below are silence on the SIGNAL LEDs
		constexpr double g_meterBottomDb = -44.0; // the first lit segment of the Mackie Control's twelve
		constexpr double g_meterModeHold = 600.0; // ms: the device ignores its display after a meter mode change

		double steadyMillis()
		{
			return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch())
				.count();
		}

		const settings::Format& mackieControlFormat()
		{
			static const settings::Format format{"mackie-controls", 1,
				{{"mackieControl.devices",
					"The Mackie Control protocol's devices (mackieControl.add, docs/features/mackie-control.md): each "
					"with its id, name, MIDI input and output ports (keys backend/in/id and backend/out/id, empty for "
					"none), Enable Auto Select and its user commands.",
					{{"type", "array"}, {"maxItems", g_maxDevices}, {"items", {{"type", "object"}}}}, Json::array()}},
				{}};
			return format;
		}

		// A text as the display can show it: its characters are ASCII.
		std::string ascii(const std::string& text)
		{
			std::string shown;
			for (const char character : text)
			{
				const auto byte = static_cast<unsigned char>(character);
				if (byte >= 0x20 && byte < 0x7F)
					shown += character;
				else if (byte >= 0xC3) // the first byte of a letter; signs such as the degree sign are left out
					shown += '?';
			}
			return shown;
		}

		// Shortens a text to width characters: without its spaces, and if it is still too long, without the end of what
		// comes before its last number, so that "Audio 01" and "Audio 02" stay different.
		std::string fit(const std::string& text, size_t width)
		{
			std::string shown = ascii(text);
			if (shown.size() > width)
				shown.erase(std::remove(shown.begin(), shown.end(), ' '), shown.end());
			if (shown.size() <= width)
				return shown;
			const size_t letter = shown.find_last_not_of("0123456789");
			const size_t digits =
				std::min(letter == std::string::npos ? shown.size() : shown.size() - letter - 1, width - 1);
			return shown.substr(0, width - digits) + shown.substr(shown.size() - digits);
		}

		void put(std::string& row, size_t at, const std::string& text)
		{
			for (size_t i = 0; i < text.size() && at + i < row.size(); ++i)
				row[at + i] = text[i];
		}

		// A strip's seven characters, with the text in their middle.
		void putCell(std::string& row, size_t strip, const std::string& text)
		{
			const std::string shown = fit(text, g_cellWidth);
			std::string cell(g_cellWidth, ' ');
			put(cell, (g_cellWidth - shown.size()) / 2, shown);
			put(row, strip * g_cellWidth, cell);
		}

		const Channel* findChannel(const Project& project, ObjectId id)
		{
			const auto found = project.channels.find(id);
			return found != project.channels.end() ? &found->second : nullptr;
		}

		const Track* trackOf(const Project& project, ObjectId channelId)
		{
			const Channel* channel = findChannel(project, channelId);
			const auto track = channel != nullptr ? project.trackById.find(channel->track) : project.trackById.end();
			return track != project.trackById.end() ? &track->second : nullptr;
		}

		std::string channelName(const Project& project, ObjectId channel)
		{
			const Track* track = trackOf(project, channel);
			return track != nullptr ? track->name : std::string();
		}

		Cell parameterCell(ObjectId channel, const ControlledParameter& parameter, std::string text)
		{
			Cell cell;
			cell.kind = Cell::Kind::Parameter;
			cell.text = std::move(text);
			cell.channel = channel;
			cell.parameter = parameter;
			return cell;
		}

		// The cell of the parameter with a target, or one that controls nothing when the channel lacks it.
		Cell cellOf(ObjectId channel, const std::vector<ControlledParameter>& parameters,
			const AutomationTarget& target, const std::string& text)
		{
			for (const ControlledParameter& parameter : parameters)
				if (parameter.target == target)
					return parameterCell(channel, parameter, text);
			return {};
		}

		AutomationTarget stripTarget(uint32_t parameter)
		{
			return {AutomationTargetType::Strip, parameter, 0, 0, 0};
		}

		AutomationTarget sendTarget(AutomationTargetType type, size_t number)
		{
			return {type, 0, static_cast<uint8_t>(number), 0, 0};
		}

		// One of the plugins, strip modules or instruments that V-pot 1 selects on page 1 of their modes.
		struct Item
		{
			std::string name;
			ObjectId channel = 0; // or a bus
			std::string plugin;   // the name of what is loaded, or empty for nothing
			ObjectId slot = 0;    // an insert's
			bool active = false;
			uint32_t section = 0; // a strip module's switch
		};

		Item insertItem(const Project& project, std::string name, ObjectId owner, ObjectId slotId)
		{
			Item item{std::move(name), owner, {}, slotId, false, 0};
			if (const auto slot = project.slots.find(slotId); slot != project.slots.end())
			{
				item.plugin = slot->second.name.empty() ? slot->second.plugin : slot->second.name;
				item.active = slot->second.active;
			}
			return item;
		}

		std::vector<Item> insertItems(const Project& project, const std::string& prefix, ObjectId owner)
		{
			std::vector<Item> items;
			if (const ConstInsertChain chain = insertChain(project, owner))
				for (const ObjectId slot : *chain.slots)
					items.push_back(insertItem(project, prefix + std::to_string(items.size() + 1), owner, slot));
			return items;
		}

		std::vector<Item> itemsOf(const ProjectModel& model, const Surface& surface)
		{
			const Project& project = model.project();
			std::vector<Item> items;
			const auto addInstrument = [&](ObjectId id)
			{
				if (const Channel* channel = findChannel(project, id);
					channel != nullptr && !channel->instrument.empty())
					items.push_back(
						{channelName(project, id), id, model.instrumentName(channel->instrument), 0, false, 0});
			};
			switch (surface.mode)
			{
			case Mode::Strip:
				if (const Channel* channel = findChannel(project, surface.selected);
					channel != nullptr && channel->format != ChannelFormat::None)
					items = {{"Gate", channel->id, "Gate", 0, false, StripParameter::GateOn},
						{"Comp", channel->id, "Compressor", 0, false, StripParameter::CompressorOn},
						{"Limiter", channel->id, "Limiter", 0, false, StripParameter::LimiterOn}};
				break;
			case Mode::Inserts:
				items = insertItems(project, "IFX ", surface.selected);
				break;
			case Mode::MasterInserts:
				items = insertItems(project, "MFX ", mainMix(project));
				break;
			case Mode::EffectInserts:
				for (const ObjectId track : project.trackOrder())
					if (const Track& effect = project.trackById.at(track); effect.type == TrackType::Effect)
						if (const Channel* channel = findChannel(project, effect.channel))
							items.push_back(insertItem(project, effect.name, channel->id,
								channel->slots.empty() ? 0 : channel->slots.front()));
				break;
			case Mode::Instrument:
				addInstrument(surface.selected);
				break;
			case Mode::Instruments:
				for (const ObjectId track : project.trackOrder())
					addInstrument(project.trackById.at(track).channel);
				break;
			default:
				break;
			}
			return items;
		}

		// The parameters of an item, with their short names.
		std::vector<Cell> parametersOf(const ProjectModel& model, const Item& item)
		{
			std::vector<Cell> cells;
			for (const ControlledParameter& parameter : model.controlledParameters(item.channel))
			{
				const AutomationTarget& target = parameter.target;
				if (item.section != 0)
				{
					if (target.type == AutomationTargetType::Strip && target.parameter > item.section &&
						target.parameter < item.section + 10)
						cells.push_back(parameterCell(
							item.channel, parameter, parameter.name.substr(parameter.name.find(' ') + 1)));
				}
				else if (item.slot != 0 ? target.type == AutomationTargetType::Plugin && target.slot == item.slot
										: target.type == AutomationTargetType::Instrument)
				{
					cells.push_back(parameterCell(item.channel, parameter, parameter.name));
				}
			}
			return cells;
		}

		// Puts the cells of the surface's page into page, of all that the mode has.
		void turnTo(Page& page, Surface& surface, std::vector<Cell> all)
		{
			const size_t width = surface.width();
			page.pages = std::max(1, static_cast<int>((all.size() + width - 1) / width));
			surface.page = std::clamp(surface.page, 0, page.pages - 1);
			const size_t first = static_cast<size_t>(surface.page) * width;
			for (size_t i = 0; i < width && first + i < all.size(); ++i)
				page.cells[i] = std::move(all[first + i]);
		}

		// The modes with something to select on page 1 and its parameters from page 2 on.
		void itemPage(Page& page, const ProjectModel& model, Surface& surface, const char* title)
		{
			const std::vector<Item> items = itemsOf(model, surface);
			page.title = title;
			if (items.empty())
			{
				surface.page = surface.item = 0;
				page.cells[2].text = "Not Loaded";
				return;
			}
			page.items = static_cast<int>(items.size());
			surface.item = std::clamp(surface.item, 0, page.items - 1);
			const Item& item = items[static_cast<size_t>(surface.item)];
			std::vector<Cell> all(surface.width());
			all[0].kind = Cell::Kind::Item;
			all[0].text = fit(item.name, g_cellWidth);
			if (item.section != 0)
			{
				all[1] = cellOf(
					item.channel, model.controlledParameters(item.channel), stripTarget(item.section), std::string());
				all[1].text = all[1].parameter.value > 0.5 ? "On" : "Off";
			}
			else if (item.slot != 0)
			{
				all[1].kind = Cell::Kind::Active;
				all[1].slot = item.slot;
				all[1].on = item.active;
				all[1].text = item.active ? "On" : "Off";
			}
			all[2].text = item.plugin.empty() ? "Not Loaded" : item.plugin;
			if (!item.plugin.empty())
				for (Cell& cell : parametersOf(model, item))
					all.push_back(std::move(cell));
			turnTo(page, surface, std::move(all));
			if (surface.page > 0)
				page.title = item.plugin;
		}

		// The LEDs of a V-pot's ring: a dot around the center for the pan, from the center for a parameter that is
		// boosted or cut, else from the left; 0 for nothing.
		int ringOf(const ControlledParameter& parameter)
		{
			const int position = 1 + static_cast<int>(std::lround(Scale(parameter).position(parameter.value) * 10.0));
			if (parameter.target.type == AutomationTargetType::Pan)
				return (position == 6 ? 0x40 : 0x00) | position; // the center LED below the ring
			return (parameter.minimum < 0.0 && parameter.maximum == -parameter.minimum ? 0x10 : 0x20) | position;
		}

		int ringOf(const Cell& cell, const Surface& surface, const Page& page, const Project& project)
		{
			switch (cell.kind)
			{
			case Cell::Kind::Parameter:
				return ringOf(cell.parameter);
			case Cell::Kind::Item:
				return 1 + (page.items > 1 ? surface.item * 10 / (page.items - 1) : 0);
			case Cell::Kind::Active:
			case Cell::Kind::Monitor:
			case Cell::Kind::AllSends:
				return cell.on ? 0x20 | 11 : 0;
			case Cell::Kind::CueSend:
				if (cell.cueSetting == CueSetting::Level)
				{
					const double position = volumePosition(
						std::clamp(cell.value, g_minChannelVolume, project.maxVolume), project.maxVolume);
					return 0x20 | (1 + static_cast<int>(std::lround(position * 10.0)));
				}
				if (cell.cueSetting == CueSetting::Pan)
				{
					const int position =
						1 + static_cast<int>(std::lround(((std::clamp(cell.value, -1.0, 1.0) + 1.0) / 2.0) * 10.0));
					return (position == 6 ? 0x40 : 0x00) | position;
				}
				return cell.on ? 0x20 | 11 : 0;
			case Cell::Kind::None:
				break;
			}
			return 0;
		}

		int faderOf(const ControlledParameter& parameter)
		{
			return static_cast<int>(std::lround(Scale(parameter).position(parameter.value) * g_faderRange));
		}

		void sendIfChanged(
			ProjectModel& model, Device& device, const std::string& key, const std::vector<uint8_t>& bytes)
		{
			const auto sent = device.sent.find(key);
			if (sent == device.sent.end() || sent->second != bytes)
				send(model, device, key, bytes);
		}

		void sendFader(ProjectModel& model, Device& device, const std::string& key, int channel, int value)
		{
			sendIfChanged(model, device, key,
				{static_cast<uint8_t>(0xE0 | channel), static_cast<uint8_t>(value & 0x7F),
					static_cast<uint8_t>(value >> 7)});
		}

		void sendLed(ProjectModel& model, Device& device, int note, bool on, bool blinks = false)
		{
			const uint8_t velocity = blinks ? 1 : 127;
			sendIfChanged(model, device, "led:" + std::to_string(note),
				{0x90, static_cast<uint8_t>(note), on ? velocity : uint8_t{0}});
		}

		// The value of a cue send as the display shows it.
		std::string cueText(const Project& project, const Cell& cell)
		{
			processors::ParameterInfo info;
			if (cell.cueSetting == CueSetting::Level)
			{
				info.minimum = g_minChannelVolume;
				info.maximum = project.maxVolume;
				info.unit = "dB";
				return processors::valueToText(info, cell.value);
			}
			if (cell.cueSetting == CueSetting::Pan)
			{
				info.minimum = -1.0;
				info.maximum = 1.0;
				return processors::valueToText(info, cell.value);
			}
			return cell.on ? "On" : "Off";
		}

		// The value of a cell as the display shows it.
		std::string valueText(const ProjectModel& model, const Cell& cell)
		{
			if (cell.kind == Cell::Kind::None)
				return cell.text;
			if (cell.kind == Cell::Kind::Parameter)
				return model.controlText(cell.channel, cell.parameter);
			if (cell.kind == Cell::Kind::CueSend)
				return cueText(model.project(), cell);
			return cell.on ? "On" : "Off";
		}

		// Whether the device's display text still waits after a meter mode change.
		bool textHeld(const Device& device, const Surface& surface)
		{
			if (device.textHoldClock)
			{
				if (!surface.timed)
					return (surface.now == 0.0 ? steadyMillis() : surface.now) < device.textHoldClockUntil;
				return surface.now < device.textHoldUntil;
			}
			return device.textHoldUntil > 0.0 && surface.now < device.textHoldUntil;
		}

		// The displays' two rows: the page's title and the channels' names, or for the modes of the selected channel
		// the parameters' names and the page's title. A V-pot that was just moved shows its value, and all do with
		// NAME/VALUE (Remote Control Devices pp. 16-45).
		void sendDisplays(ProjectModel& model, Surface& surface, const Page& page)
		{
			std::array<std::string, 2> rows;
			rows.fill(std::string(g_rowWidth * surface.devices.size(), ' '));
			std::array<char, 16> number{};
			std::snprintf(number.data(), number.size(), "Page:%02d/%02d", (surface.page + 1) % 100, page.pages % 100);
			std::string& titles = page.perChannel ? rows[0] : rows[1];
			if (!page.perChannel || !surface.values)
			{
				put(titles, 0, ascii(page.title).substr(0, g_subtitleAt - 1));
				put(titles, g_subtitleAt, ascii(page.subtitle).substr(0, g_pageAt - g_subtitleAt - 1));
				put(titles, g_pageAt, number.data());
			}
			for (size_t strip = 0; strip < page.cells.size(); ++strip)
			{
				const Cell& cell = page.cells[strip];
				const bool value = surface.values || surface.edited.count(static_cast<int>(strip)) != 0;
				if (page.perChannel)
				{
					const Project& project = model.project();
					const ObjectId channel = channelAt(surface, project, static_cast<size_t>(surface.bank) + strip);
					put(rows[1], strip * g_cellWidth, fit(channelName(project, channel), g_cellWidth - 1));
					if (value)
						putCell(rows[0], strip, valueText(model, cell));
				}
				else if (cell.kind != Cell::Kind::None)
				{
					putCell(rows[0], strip,
						value && cell.kind == Cell::Kind::Parameter ? valueText(model, cell) : cell.text);
				}
				else
				{
					put(rows[0], strip * g_cellWidth, ascii(cell.text)); // a plugin's name goes on over the next strips
				}
			}
			for (size_t index = 0; index < surface.devices.size(); ++index)
			{
				Device& device = surface.devices[index];
				if (device.output.empty() || textHeld(device, surface))
					continue;
				device.textHoldUntil = 0.0;
				device.textHoldClock = false;
				for (size_t row = 0; row < rows.size(); ++row)
					for (size_t strip = 0; strip < g_strips; ++strip)
					{
						const size_t offset = (row * g_rowWidth) + (strip * g_cellWidth);
						const std::string text =
							rows.at(row).substr((index * g_rowWidth) + (strip * g_cellWidth), g_cellWidth);
						// The main unit's model number is 14, the extender's 15.
						std::vector<uint8_t> message{0xF0, 0x00, 0x00, 0x66,
							static_cast<uint8_t>(index == 0 ? 0x14 : 0x15), 0x12, static_cast<uint8_t>(offset)};
						message.insert(message.end(), text.begin(), text.end());
						message.push_back(0xF7);
						sendIfChanged(model, device, "text:" + std::to_string(offset), message);
					}
			}
		}

		// The time display's ten digits, from the left: bars, beats, sixteenths and ticks, or the timecode's hours,
		// minutes, seconds and frames, as the transport bar shows them (Remote Control Devices p. 48).
		std::string timeDigits(const Project& project, time::Samples position, bool timecode)
		{
			std::array<char, 48> text{};
			if (timecode)
			{
				const double seconds = (static_cast<double>(position) / project.sampleRate) + project.setup.startTime;
				const time::Timecode at = time::toTimecode(seconds, project.setup.frameRate);
				std::snprintf(
					text.data(), text.size(), "%3d%02d%02d %02d", at.hours, at.minutes, at.seconds, at.frames);
			}
			else
			{
				const time::BarsBeats at =
					project.signatures.toBarsBeats(project.tempo.toTicks(position, project.sampleRate));
				std::snprintf(text.data(), text.size(), "%3d%2d%2d%3d",
					static_cast<int>((at.bar + 1 + project.setup.barOffset) % 1000), at.beat + 1, at.sixteenth + 1,
					at.tick);
			}
			return std::string(text.data()).substr(0, 10);
		}

		// The main unit's master section: the buttons' LEDs and the master fader.
		void sendMaster(ProjectModel& model, Surface& surface, const Json& transport)
		{
			const Project& project = model.project();
			Device& device = surface.devices.front();
			const Mode mode = surface.mode;
			sendLed(model, device, NoteFirst, mode == Mode::Routing);
			sendLed(
				model, device, NoteLast, mode == Mode::Sends || mode == Mode::ChannelSends, mode == Mode::ChannelSends);
			sendLed(model, device, NotePan, mode == Mode::Pan);
			sendLed(model, device, NotePlugins, mode == Mode::Inserts);
			sendLed(model, device, NoteEq, mode == Mode::Eq || mode == Mode::EqPages, mode == Mode::EqPages);
			sendLed(model, device, NoteDynamics, mode == Mode::Strip);
			sendLed(model, device, NoteSends, mode == Mode::EffectInserts || mode == Mode::CueSends,
				mode == Mode::CueSends);
			sendLed(model, device, NoteInstrument, mode == Mode::Instrument || mode == Mode::Instruments,
				mode == Mode::Instruments);
			sendLed(model, device, NoteMaster, mode == Mode::MasterInserts || mode == Mode::QuickControls,
				mode == Mode::QuickControls);
			sendLed(model, device, NoteFlip, surface.flip);
			sendLed(model, device, NoteProject, surface.soloListens);
			sendLed(model, device, NoteMotors, surface.motors);
			sendLed(model, device, NoteZoom, surface.zoom);
			sendLed(model, device, NoteScrub, surface.jog);
			sendLed(model, device, NoteTimecodeLed, surface.timecode);
			sendLed(model, device, NoteBeatsLed, !surface.timecode);
			const Track* track = trackOf(project, surface.selected);
			sendLed(model, device, NoteRead,
				track != nullptr &&
					std::any_of(project.automation.begin(), project.automation.end(),
						[&](const auto& lane) { return lane.second.track == track->id && lane.second.read; }));
			sendLed(model, device, NoteWrite, track != nullptr && track->writeAutomation);
			sendLed(model, device, NoteSoloLed,
				std::any_of(project.channels.begin(), project.channels.end(),
					[](const auto& channel) { return channel.second.solo; }));
			const bool playing = transport.at("playing").get<bool>();
			sendLed(model, device, NoteStop, !playing);
			sendLed(model, device, NotePlay, playing);
			sendLed(model, device, NoteRecord, transport.at("recording").get<bool>());
			sendLed(model, device, NoteCycle, transport.at("cycle").get<bool>());
			sendLed(model, device, NotePunch, transport.at("punchIn").get<bool>());
			if (!surface.motors)
				return;
			const ObjectId busId = mainMix(project);
			int fader = 0;
			for (const Bus& bus : project.busses)
				if (bus.id == busId && project.maxVolume > g_minChannelVolume)
				{
					double volume = bus.volume;
					if (const auto played = model.playedValue(
							busId, toJson(AutomationTarget{AutomationTargetType::Volume, 0, 0, 0, 0})))
						volume = *played;
					fader = static_cast<int>(std::lround(
						volumePosition(std::clamp(volume, g_minChannelVolume, project.maxVolume), project.maxVolume) *
						g_faderRange));
				}
			sendFader(model, device, "master", 8, fader);
		}
	}

	bool displayTextHeld(const Device& device, const Surface& surface)
	{
		return textHeld(device, surface);
	}

	const std::vector<std::string>& modeNames()
	{
		static const std::vector<std::string> names{"routing", "sends", "channelSends", "pan", "inserts",
			"quickControls", "eq", "eqPages", "strip", "effectInserts", "instrument", "instruments", "masterInserts",
			"cueSends"};
		return names;
	}

	Surface::Surface(const std::filesystem::path& directory) : store(mackieControlFormat(), directory)
	{
		for (const Json& saved : store.value("mackieControl.devices"))
			devices.push_back(Device{saved.at("id").get<int>(), saved.at("name").get<std::string>(),
				saved.at("input").get<std::string>(), saved.at("output").get<std::string>(),
				saved.at("autoSelect").get<bool>(), saved.value("relayClick", false),
				saved.value("smartSwitchDelay", 0), saved.value("commands", Json::array()), {}, {}, 0.0, false, 0.0,
				-1});
	}

	void Surface::setMode(Mode to)
	{
		mode = to;
		page = 0;
		item = 0;
		pushed.clear();
		edited.clear();
	}

	void Surface::releaseButtons()
	{
		shift = false;
		winding = 0;
		jogPlayback = false;
		jogging = false;
		for (Device& device : devices)
			device.held.clear();
	}

	std::vector<ObjectId> channelsOf(const Surface& surface, const Project& project)
	{
		std::vector<ObjectId> channels;
		for (const ObjectId id : project.trackOrder())
			if (const Track& track = project.trackById.at(id); track.channel != 0 &&
				(!surface.shown || track.type == *surface.shown ||
					(*surface.shown == TrackType::Instrument && track.type == TrackType::RackInstrument)))
				channels.push_back(track.channel);
		return channels;
	}

	ObjectId channelAt(const Surface& surface, const Project& project, size_t position)
	{
		const std::vector<ObjectId> channels = channelsOf(surface, project);
		return position < channels.size() ? channels[position] : 0;
	}

	Scale::Scale(const Json& described)
		: m_minimum(described.at("minimum").get<double>()), m_maximum(described.at("maximum").get<double>())
	{
		const std::string type = described.at("target").at("type").get<std::string>();
		m_volume = type == automationTargetTypeName(AutomationTargetType::Volume) ||
			type == automationTargetTypeName(AutomationTargetType::SendLevel);
		m_logarithmic = m_minimum > 0.0 && described.at("unit") == "Hz";
		const auto steps = described.at("stepCount").get<double>();
		if (described.at("stepped").get<bool>())
			m_step = steps > 0.0 ? (m_maximum - m_minimum) / steps : 1.0;
	}

	Scale::Scale(const ControlledParameter& parameter)
		: m_volume(parameter.target.type == AutomationTargetType::Volume ||
			  parameter.target.type == AutomationTargetType::SendLevel),
		  m_logarithmic(parameter.minimum > 0.0 && parameter.unit == "Hz"), m_minimum(parameter.minimum),
		  m_maximum(parameter.maximum)
	{
	}

	double Scale::position(double value) const
	{
		const double inside = std::clamp(value, m_minimum, m_maximum);
		if (m_volume)
			return volumePosition(inside, m_maximum);
		if (m_logarithmic)
			return std::log(inside / m_minimum) / std::log(m_maximum / m_minimum);
		return (inside - m_minimum) / (m_maximum - m_minimum);
	}

	double Scale::value(double position) const
	{
		const double inside = std::clamp(position, 0.0, 1.0);
		if (m_volume)
			return volumeAt(inside, m_maximum);
		if (m_logarithmic)
			return m_minimum * std::pow(m_maximum / m_minimum, inside);
		return m_minimum + (inside * (m_maximum - m_minimum));
	}

	double Scale::turned(double from, double clicks) const
	{
		if (m_step > 0.0)
			return std::clamp(from + (clicks * m_step), m_minimum, m_maximum);
		return value(position(from) + (clicks / g_clicks));
	}

	Page pageOf(const ProjectModel& model, Surface& surface)
	{
		using Type = AutomationTargetType;
		using P = StripParameter;
		const Project& project = model.project();
		Page page;
		page.cells.resize(surface.width());
		page.subtitle = channelName(project, surface.selected);
		if (surface.devices.empty())
			return page;
		// The modes whose V-pots belong to the strips' channels: a parameter of each per page.
		const auto perChannel =
			[&](std::string title, const std::vector<std::pair<const char*, AutomationTarget>>& pages)
		{
			page.perChannel = true;
			page.title = std::move(title);
			page.pages = static_cast<int>(pages.size());
			surface.page = std::clamp(surface.page, 0, page.pages - 1);
			const auto& [name, target] = pages[static_cast<size_t>(surface.page)];
			page.subtitle = name;
			for (size_t strip = 0; strip < page.cells.size(); ++strip)
				if (const ObjectId id = channelAt(surface, project, static_cast<size_t>(surface.bank) + strip); id != 0)
					page.cells[strip] = cellOf(id, model.controlledParameters(id), target, name);
		};
		switch (surface.mode)
		{
		case Mode::Routing:
			perChannel("Routing",
				{{"Monitor", {}}, {"Input Gain", stripTarget(P::PreGain)}, {"Input Phase", stripTarget(P::Phase)}});
			if (surface.page == 0) // no parameter, but a button of the channel
				for (size_t strip = 0; strip < page.cells.size(); ++strip)
				{
					page.cells[strip] = {};
					const ObjectId id = channelAt(surface, project, static_cast<size_t>(surface.bank) + strip);
					if (const Channel* channel = findChannel(project, id))
					{
						page.cells[strip].kind = Cell::Kind::Monitor;
						page.cells[strip].channel = id;
						page.cells[strip].on = channel->monitor;
					}
				}
			break;
		case Mode::Pan:
			perChannel("Pan", {{"Left-Right", {Type::Pan, 0, 0, 0, 0}}, {"Front-Rear", stripTarget(P::SurroundFront)}});
			break;
		case Mode::ChannelSends:
		{
			page.perChannel = true;
			page.title = "FX Send" + std::to_string(static_cast<size_t>(surface.item) + 1);
			page.pages = 4;
			surface.page = std::clamp(surface.page, 0, page.pages - 1);
			const size_t number = static_cast<size_t>(surface.item) + 1;
			const std::array<const char*, 4> names{"Level", "Enable", "Pre/Post", "All Sends"};
			page.subtitle = names[static_cast<size_t>(surface.page)];
			for (size_t strip = 0; strip < page.cells.size(); ++strip)
			{
				const ObjectId id = channelAt(surface, project, static_cast<size_t>(surface.bank) + strip);
				if (id == 0)
					continue;
				if (surface.page == 3)
				{
					const Channel* channel = findChannel(project, id);
					if (channel != nullptr && channel->format != ChannelFormat::None)
					{
						page.cells[strip].kind = Cell::Kind::AllSends;
						page.cells[strip].channel = id;
						page.cells[strip].text = "All Sends";
						page.cells[strip].on = std::any_of(
							channel->sends.begin(), channel->sends.end(), [](const Send& send) { return send.on; });
					}
				}
				else
				{
					AutomationTarget target;
					if (surface.page == 0)
						target = sendTarget(Type::SendLevel, number);
					else if (surface.page == 1)
						target = sendTarget(Type::SendOn, number);
					else
						target = sendTarget(Type::SendPreFader, number);
					page.cells[strip] = cellOf(id, model.controlledParameters(id), target, page.subtitle);
				}
			}
			break;
		}
		case Mode::CueSends:
		{
			page.perChannel = true;
			page.title = "Cue Send " + std::to_string(surface.item + 1);
			for (const CueMix& mix : project.cueMixes)
				if (mix.slot == surface.item + 1 && !mix.name.empty())
					page.title = mix.name;
			page.pages = 5;
			surface.page = std::clamp(surface.page, 0, page.pages - 1);
			const std::array<const char*, 5> names{"Level", "Enable", "Pre/Post", "Pan", "All Cues"};
			page.subtitle = names[static_cast<size_t>(surface.page)];
			const bool hasCue = std::any_of(project.cueMixes.begin(), project.cueMixes.end(),
				[slot = surface.item + 1](const CueMix& mix) { return mix.slot == slot; });
			for (size_t strip = 0; strip < page.cells.size(); ++strip)
			{
				const ObjectId id = channelAt(surface, project, static_cast<size_t>(surface.bank) + strip);
				const Channel* channel = findChannel(project, id);
				if (channel == nullptr || channel->format == ChannelFormat::None)
					continue;
				Cell& cell = page.cells[strip];
				cell.kind = Cell::Kind::CueSend;
				cell.channel = id;
				cell.cue = static_cast<uint8_t>(surface.item + 1);
				if (surface.page == 4)
				{
					cell.cueSetting = CueSetting::All;
					cell.cue = 0;
					cell.text = "All Cues";
					cell.on = false;
					for (const CueMix& mix : project.cueMixes)
						cell.on = cell.on || channel->cueSends[static_cast<size_t>(mix.slot - 1)].on;
					continue;
				}
				if (!hasCue)
				{
					cell.kind = Cell::Kind::None;
					continue;
				}
				const CueSend& send = channel->cueSends[static_cast<size_t>(surface.item)];
				if (surface.page == 0)
					cell.cueSetting = CueSetting::Level;
				else if (surface.page == 1)
					cell.cueSetting = CueSetting::On;
				else if (surface.page == 2)
					cell.cueSetting = CueSetting::PreFader;
				else
					cell.cueSetting = CueSetting::Pan;
				cell.value = cell.cueSetting == CueSetting::Level ? send.level : send.pan;
				cell.on = cell.cueSetting == CueSetting::On ? send.on : send.preFader;
			}
			break;
		}
		case Mode::Sends:
		{
			// As many sends as there are V-pots: their levels, their switches and pre-fader, then the next sends.
			page.title = "FX Send";
			const std::vector<ControlledParameter> parameters = model.controlledParameters(surface.selected);
			std::vector<Cell> all;
			for (size_t first = 1; first <= g_maxSends; first += surface.width())
				for (const auto& [name, type] : {std::pair("Level ", Type::SendLevel), std::pair("On ", Type::SendOn),
						 std::pair("Pre ", Type::SendPreFader)})
					for (size_t number = first; number < first + surface.width(); ++number)
						all.push_back(cellOf(
							surface.selected, parameters, sendTarget(type, number), name + std::to_string(number)));
			turnTo(page, surface, std::move(all));
			break;
		}
		case Mode::Eq:
		case Mode::EqPages:
		{
			const bool onePage = surface.mode == Mode::Eq;
			page.title = "EQ";
			const std::vector<ControlledParameter> parameters = model.controlledParameters(surface.selected);
			std::vector<Cell> first;
			std::vector<Cell> second;
			for (int band = 1; band <= 4; ++band)
			{
				const std::string name = "EQ" + std::to_string(band);
				const auto cell = [&](P::Id id, const char* what)
				{ return cellOf(surface.selected, parameters, stripTarget(P::band(band, id)), name + what); };
				first.push_back(cell(P::BandFrequency, "Freq"));
				first.push_back(cell(P::BandGain, "Gain"));
				second.push_back(cell(P::BandQ, " Q"));
				second.push_back(cell(P::BandOn, " On"));
			}
			if (onePage)
			{
				for (const int pushed : surface.pushed)
					if (static_cast<size_t>(pushed) < first.size())
						first[static_cast<size_t>(pushed)] = second[static_cast<size_t>(pushed)];
			}
			else
			{
				first.insert(first.end(), second.begin(), second.end());
			}
			turnTo(page, surface, std::move(first));
			break;
		}
		case Mode::QuickControls:
			page.title = "Quick Controls";
			if (const Track* track = trackOf(project, surface.selected))
			{
				std::vector<Cell> all(g_maxQuickControls);
				for (size_t slot = 0; slot < all.size(); ++slot)
				{
					const std::optional<AutomationTarget>& target = track->quickControls.at(slot);
					if (!target)
						continue;
					ObjectId channel = surface.selected;
					if (const auto other = project.trackById.find(track->quickControlTracks.at(slot));
						other != project.trackById.end())
						channel = other->second.channel;
					all[slot] = cellOf(channel, model.controlledParameters(channel), *target, "");
					all[slot].text = all[slot].parameter.name;
				}
				turnTo(page, surface, std::move(all));
			}
			break;
		case Mode::Strip:
			itemPage(page, model, surface, "ChanStrip");
			break;
		case Mode::Inserts:
			itemPage(page, model, surface, "Inserts");
			break;
		case Mode::EffectInserts:
			itemPage(page, model, surface, "FX Channels");
			page.subtitle.clear();
			break;
		case Mode::Instrument:
			itemPage(page, model, surface, "Instrument");
			break;
		case Mode::Instruments:
			itemPage(page, model, surface, "Instruments");
			page.subtitle.clear();
			break;
		case Mode::MasterInserts:
			itemPage(page, model, surface, "Master Inserts");
			page.subtitle.clear();
			break;
		}
		return page;
	}

	void send(ProjectModel& model, Device& device, const std::string& key, const std::vector<uint8_t>& bytes)
	{
		audio::MidiMessage message;
		message.size = static_cast<uint8_t>(bytes.size());
		std::copy(bytes.begin(), bytes.end(), message.bytes.begin());
		if (model.playMidiOutput(device.output, message))
			device.sent[key] = bytes;
		else
			device.sent.erase(key);
	}

	void sendTime(ProjectModel& model, Surface& surface, CommandContext& context)
	{
		if (surface.devices.empty() || surface.devices.front().output.empty())
			return;
		const auto position = context.call("transport.get").at("position").get<time::Samples>();
		const std::string digits = timeDigits(model.project(), position, surface.timecode);
		for (size_t digit = 0; digit < digits.size(); ++digit)
		{
			// The dots stand after the bars, the beats and the sixteenths; the controllers count from the right.
			const int dot = digit == 2 || digit == 4 || digit == 6 ? 0x40 : 0;
			const auto controller = static_cast<int>(ControllerTime + digits.size() - 1 - digit);
			sendIfChanged(model, surface.devices.front(), "time:" + std::to_string(digit),
				{0xB0, static_cast<uint8_t>(controller), static_cast<uint8_t>((digits[digit] & 0x3F) | dot)});
		}
	}

	void sendMeters(ProjectModel& model, Surface& surface, CommandContext& context)
	{
		if (std::all_of(surface.devices.begin(), surface.devices.end(),
				[](const Device& device) { return device.output.empty(); }))
			return;
		const Project& project = model.project();
		const std::vector<ObjectId> channels = channelsOf(surface, project);
		const int most = channels.size() > surface.width() ? static_cast<int>(channels.size() - surface.width()) : 0;
		surface.bank = std::clamp(surface.bank, 0, most);
		std::map<ObjectId, double> peaks;
		std::vector<ObjectId> ids;
		for (size_t at = 0; at < surface.width(); ++at)
			if (const ObjectId id = channelAt(surface, project, static_cast<size_t>(surface.bank) + at);
				id != 0 && std::find(ids.begin(), ids.end(), id) == ids.end())
				ids.push_back(id);
		if (!ids.empty())
		{
			try
			{
				const Json meters = context.call("meter.get", {{"channels", ids}});
				for (const Json& each : meters.at("channels"))
				{
					double peak = -std::numeric_limits<double>::infinity();
					bool any = false;
					for (const Json& value : each.at("peak"))
						if (value.is_number())
						{
							any = true;
							peak = std::max(peak, value.get<double>());
						}
					if (any)
						peaks[each.at("channel").get<ObjectId>()] = peak;
				}
			}
			catch (const CommandError&) // NOLINT(bugprone-empty-catch): no graph yet
			{
			}
		}
		for (size_t index = 0; index < surface.devices.size(); ++index)
		{
			Device& device = surface.devices[index];
			if (device.output.empty())
				continue;
			for (size_t strip = 0; strip < g_strips; ++strip)
			{
				const size_t at = (g_strips * index) + strip;
				const size_t position = static_cast<size_t>(surface.bank) + at;
				const Channel* channel =
					position < channels.size() ? findChannel(project, channels[position]) : nullptr;
				const int number = static_cast<int>(strip);
				// The channel's meter: the hardware lights its SIGNAL LED, and shows the level in the display while
				// SHIFT and SMPTE/BEATS have the meters on. The channel pressure message holds the strip in its
				// high nibble and the twelve steps in its low one. The device lowers its bars by itself, so a level
				// above 0 goes out again with every refresh.
				uint8_t level = 0;
				if (const ObjectId id = channel != nullptr ? channel->id : ObjectId{0}; id != 0)
					if (const auto found = peaks.find(id); found != peaks.end())
					{
						if (found->second > g_signalLedDb)
							level = found->second <= g_meterBottomDb
								? 1
								: static_cast<uint8_t>(std::clamp(1 +
										  static_cast<int>(
											  (found->second - g_meterBottomDb) * 11.0 / (0.0 - g_meterBottomDb)),
									  1, 12));
					}
				const std::vector<uint8_t> message{0xD0, static_cast<uint8_t>((number << 4) | level)};
				if (level > 0)
					send(model, device, "meter:" + std::to_string(number), message);
				else
					sendIfChanged(model, device, "meter:" + std::to_string(number), message);
			}
		}
	}

	void sendFeedback(ProjectModel& model, Surface& surface, CommandContext& context)
	{
		const std::vector<std::string> events = context.eventNames();
		if (std::find(events.begin(), events.end(), "midi.changed") != events.end())
		{
			for (Device& device : surface.devices)
				device.sent.clear(); // the device may be back, without what it was sent before
			surface.releaseButtons();
		}
		// Nothing to send without a device that has an output.
		if (std::all_of(surface.devices.begin(), surface.devices.end(),
				[](const Device& device) { return device.output.empty(); }))
			return;
		const Project& project = model.project();
		const std::vector<ObjectId> channels = channelsOf(surface, project);
		// The channel set is held when channels go away: the bank stops at the last channels.
		const int most = channels.size() > surface.width() ? static_cast<int>(channels.size() - surface.width()) : 0;
		surface.bank = std::clamp(surface.bank, 0, most);
		const Page page = pageOf(model, surface);
		for (size_t index = 0; index < surface.devices.size(); ++index)
		{
			Device& device = surface.devices[index];
			if (device.output.empty())
				continue;
			const auto meterModel = static_cast<uint8_t>(index == 0 ? 0x14 : 0x15);
			// The device's own relay click: on or off (reference manual p. 46).
			sendIfChanged(model, device, "relayClick",
				{0xF0, 0x00, 0x00, 0x66, meterModel, 0x0A, static_cast<uint8_t>(device.relayClick ? 0x01 : 0x00),
					0xF7});
			sendIfChanged(model, device, "meterLine", {0xF0, 0x00, 0x00, 0x66, meterModel, 0x21, 0x01, 0xF7});
			for (size_t strip = 0; strip < g_strips; ++strip)
			{
				const size_t at = (g_strips * index) + strip;
				const size_t position = static_cast<size_t>(surface.bank) + at;
				const Channel* channel =
					position < channels.size() ? findChannel(project, channels[position]) : nullptr;
				const Cell volume = channel == nullptr ? Cell{}
													   : cellOf(channel->id, model.controlledParameters(channel->id),
															 {AutomationTargetType::Volume, 0, 0, 0, 0}, {});
				// The fader shows the channel's volume on the mixer's fader scale, or with FLIP what the V-pot
				// controls, and 0 for nothing. The faders are a closed servo loop: the host sends each fader message
				// back, or the fader returns to its old place, so a fader that just moved gets no entry here and is
				// sent again.
				const Cell& onFader = surface.flip ? page.cells[at] : volume;
				const Cell& onVpot = surface.flip ? volume : page.cells[at];
				const int number = static_cast<int>(strip);
				if (surface.motors)
					sendFader(model, device, "fader:" + std::to_string(strip), number,
						onFader.kind == Cell::Kind::Parameter ? faderOf(onFader.parameter) : 0);
				sendIfChanged(model, device, "ring:" + std::to_string(strip),
					{0xB0, static_cast<uint8_t>(ControllerVpotRing + number),
						static_cast<uint8_t>(ringOf(onVpot, surface, page, project))});
				// The buttons' LEDs: record arm, solo or listen, mute, and the selected channel's select.
				sendLed(model, device, NoteRec + number, channel != nullptr && channel->recordEnable);
				sendLed(model, device, NoteSolo + number,
					channel != nullptr && (surface.soloListens ? channel->listen : channel->solo));
				sendLed(model, device, NoteMute + number, channel != nullptr && channel->mute);
				sendLed(model, device, NoteSelect + number, channel != nullptr && surface.selected == channel->id);
				// The channel's meter mode: the SIGNAL LED, and the LCD level meter while SHIFT and SMPTE/BEATS have
				// them on. The device ignores its display for a while after a mode change, so the text waits.
				const std::string meterKey = "meterMode:" + std::to_string(number);
				const auto bits = static_cast<uint8_t>(0x01 | (surface.meters ? 0x04 : 0x00));
				const std::vector<uint8_t> meterMode{
					0xF0, 0x00, 0x00, 0x66, meterModel, 0x20, static_cast<uint8_t>(number), bits, 0xF7};
				if (device.meterMode != bits)
				{
					device.meterMode = bits;
					if (surface.timed || surface.now != 0.0)
					{
						device.textHoldUntil = surface.now + g_meterModeHold;
						device.textHoldClock = false;
					}
					else
					{
						device.textHoldClock = true;
						device.textHoldClockUntil = steadyMillis() + g_meterModeHold;
						device.textHoldUntil = g_meterModeHold;
					}
				}
				sendIfChanged(model, device, meterKey, meterMode);
			}
			if (index == 0)
				sendMaster(model, surface, context.call("transport.get"));
		}
		sendDisplays(model, surface, page);
		sendTime(model, surface, context);
		sendMeters(model, surface, context);
	}

}
