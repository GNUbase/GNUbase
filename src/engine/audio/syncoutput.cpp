// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/syncoutput.h"

#include "engine/audio/arranger.h"
#include "engine/audio/midiports.h"
#include "engine/audio/transport.h"
#include "engine/engine.h"
#include "platform/log.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr time::Ticks g_clockTicks = time::g_ticksPerQuarter / 24; // a MIDI clock
		constexpr time::Ticks g_sixteenth = time::g_ticksPerQuarter / 4;   // a Song Position Pointer step
		constexpr size_t g_capacity = 1024;                                // messages per block and kind

		void add(audio::MidiBuffer& buffer, uint32_t offset, uint8_t status, uint8_t size = 1, uint8_t first = 0,
			uint8_t second = 0) noexcept
		{
			audio::MidiMessage message;
			message.offset = offset;
			message.size = size;
			message.bytes = {status, first, second};
			buffer.add(message);
		}

		// Adds a whole SysEx message (its bytes, 0xF0 ... 0xF7 included) at offset.
		void addSysex(audio::MidiBuffer& buffer, uint32_t offset,
			const std::array<uint8_t, audio::MidiMessage::g_maxBytes>& bytes, uint8_t size) noexcept
		{
			audio::MidiMessage message;
			message.offset = offset;
			message.size = size;
			message.bytes = bytes;
			buffer.add(message);
		}

		// The frame rate MTC counts at: 50 and 60 fps send every other frame, so they count as 25 and 30.
		time::FrameRate countedRate(time::FrameRate rate) noexcept
		{
			const int fps = rate.framesPerSecond > 30 ? rate.framesPerSecond / 2 : rate.framesPerSecond;
			return {fps, rate.pullDown, rate.dropFrame};
		}

		// The frame rate code MTC's hours byte carries: 0 24, 1 25, 2 30 drop, 3 30.
		int mtcRateCode(time::FrameRate counted) noexcept
		{
			if (counted.framesPerSecond == 24)
				return 0;
			if (counted.framesPerSecond == 25)
				return 1;
			return counted.dropFrame ? 2 : 3;
		}

		// MTC's full-frame SysEx (F0 7F 7F 01 01 hr mn ss ff F7) of the timecode at position, at the project's frame
		// rate and start time: it positions a receiver that stands still.
		void addMtcFull(audio::MidiBuffer& buffer, uint32_t offset, time::Samples position, double sampleRate,
			time::FrameRate rate, double startTime) noexcept
		{
			const time::FrameRate counted = countedRate(rate);
			const time::Timecode timecode =
				time::toTimecode(startTime + (static_cast<double>(position) / sampleRate), counted);
			std::array<uint8_t, audio::MidiMessage::g_maxBytes> bytes{};
			bytes = {0xF0, 0x7F, 0x7F, 0x01, 0x01,
				static_cast<uint8_t>((timecode.hours % 24) | (mtcRateCode(counted) << 5)),
				static_cast<uint8_t>(timecode.minutes), static_cast<uint8_t>(timecode.seconds),
				static_cast<uint8_t>(timecode.frames), 0xF7};
			addSysex(buffer, offset, bytes, 10);
		}

		// The sixteenth whose Song Position Pointer a clock that starts at position sends.
		int64_t sixteenthFrom(int64_t position, const time::TempoMap& tempo, double sampleRate) noexcept
		{
			const time::Ticks at = std::max<time::Ticks>(tempo.toTicks(position, sampleRate), 0);
			return (at + g_sixteenth - 1) / g_sixteenth;
		}

		Json portsSchema()
		{
			return {{"type", "array"}, {"items", {{"type", "string"}}},
				{"maxItems", static_cast<int>(SyncOutput::g_maxPorts)}};
		}

		Json defaultSettings()
		{
			return {{"midiClock", {{"ports", Json::array()}, {"alwaysSendStart", false}, {"sendInStop", false}}},
				{"mtc", {{"ports", Json::array()}}},
				{"machineControl", {{"active", false}, {"input", ""}, {"output", ""}, {"deviceId", 127}}},
				{"sources",
					{{"externalSync", false}, {"timecode", "internal"}, {"mtcInput", "all"}, {"lockFrames", 2},
						{"dropOutFrames", 10}, {"inhibitRestart", 0}, {"detectFrameRateChanges", false}}}};
		}

		// What is wrong with the ports of valid settings, all or some: one listed twice would get everything twice.
		std::string portListedTwice(const Json& settings)
		{
			for (const char* kind : {"midiClock", "mtc"})
			{
				if (!settings.contains(kind) || !settings.at(kind).contains("ports"))
					continue;
				const Json& ports = settings.at(kind).at("ports");
				for (auto port = ports.begin(); port != ports.end(); ++port)
					if (std::find(ports.begin(), port, *port) != port)
						return port->get<std::string>() + " is listed twice in " + kind + ".ports";
			}
			return {};
		}

		// The settings with those given changed.
		Json changedBy(Json settings, const Json& changes)
		{
			for (const auto& [kind, values] : changes.items())
				for (const auto& [key, value] : values.items())
					settings[kind][key] = value;
			return settings;
		}

		Json settingsSchema()
		{
			return {{"type", "object"}, {"additionalProperties", false},
				{"properties",
					{{"midiClock",
						 {{"type", "object"}, {"additionalProperties", false},
							 {"properties",
								 {{"ports", portsSchema()}, {"alwaysSendStart", {{"type", "boolean"}}},
									 {"sendInStop", {{"type", "boolean"}}}}}}},
						{"mtc",
							{{"type", "object"}, {"additionalProperties", false},
								{"properties", {{"ports", portsSchema()}}}}},
						{"machineControl",
							{{"type", "object"}, {"additionalProperties", false},
								{"properties",
									{{"active", {{"type", "boolean"}}}, {"input", {{"type", "string"}}},
										{"output", {{"type", "string"}}},
										{"deviceId", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}}}}}},
						{"sources",
							{{"type", "object"}, {"additionalProperties", false},
								{"properties",
									{{"externalSync", {{"type", "boolean"}}},
										{"timecode", {{"type", "string"}, {"enum", {"internal", "mtc"}}}},
										{"mtcInput", {{"type", "string"}}},
										{"lockFrames", {{"type", "integer"}, {"minimum", 2}, {"maximum", 100}}},
										{"dropOutFrames", {{"type", "integer"}, {"minimum", 1}, {"maximum", 100}}},
										{"inhibitRestart", {{"type", "integer"}, {"minimum", 0}, {"maximum", 10000}}},
										{"detectFrameRateChanges", {{"type", "boolean"}}}}}}}}}};
		}
	}

	SyncGenerator::SyncGenerator() : m_clock(g_capacity), m_mtc(g_capacity)
	{
	}

	void SyncGenerator::stop(time::Samples position, double sampleRate, time::FrameRate rate, double startTime) noexcept
	{
		m_clock.clear();
		m_mtc.clear();
		if (m_clockRunning)
			add(m_clock, 0, 0xFC); // Stop
		// A cursor that moved while stopped gets the full frame too: it positions a receiver that stands still.
		if (m_mtcRunning || (m_stoppedAt >= 0 && position != m_stoppedAt))
			addMtcFull(m_mtc, 0, position, sampleRate, rate, startTime);
		m_stoppedAt = position;
		m_clockRunning = false;
		m_mtcRunning = false;
		m_stopPhase = 0.0;
	}

	void SyncGenerator::process(const graph::TransportBlock& transport, uint32_t frames, const time::TempoMap& tempo,
		double sampleRate, time::FrameRate rate, double startTime, const SyncOptions& options) noexcept
	{
		if (!transport.playing)
		{
			const double phase = m_stopPhase;
			stop(transport.position, sampleRate, rate, startTime);
			if (!options.clockInStop)
				return;
			const double interval = sampleRate * 60.0 / (std::max(transport.tempo, time::g_minBpm) * 24.0);
			for (m_stopPhase = phase; m_stopPhase < frames; m_stopPhase += interval)
				add(m_clock, static_cast<uint32_t>(m_stopPhase), 0xF8);
			m_stopPhase -= frames;
			return;
		}
		m_clock.clear();
		m_mtc.clear();
		m_stopPhase = 0.0;
		m_stoppedAt = -1; // while playing, any stop position is a move from none
		for (size_t s = 0; s < transport.segmentCount; ++s)
		{
			playClock(transport.segments[s], tempo, sampleRate, options);
			playMtc(transport.segments[s], sampleRate, rate, startTime);
		}
	}

	void SyncGenerator::playClock(const graph::TransportSegment& segment, const time::TempoMap& tempo,
		double sampleRate, const SyncOptions& options) noexcept
	{
		const int64_t begin = segment.position;
		const int64_t end = begin + segment.frames;
		bool jump = !m_clockRunning || begin != m_clockNext;
		if (!jump)
		{
			// A tempo change moves the clocks under the playback position. Unless the next clock still is the
			// first at or after it (or the song position's), the receiver would get a burst of clocks or none for a
			// while: that is a jump.
			const time::Samples at = tempo.toSamples(m_clockTick * g_clockTicks, sampleRate);
			if (at != m_clockAt)
				jump = m_clockTick == m_clockFirst
					? sixteenthFrom(begin, tempo, sampleRate) * 6 != m_clockTick
					: at < begin || tempo.toSamples((m_clockTick - 1) * g_clockTicks, sampleRate) >= begin;
		}
		if (jump)
		{
			if (m_clockRunning)
				add(m_clock, segment.offset, 0xFC);
			const int64_t sixteenth = sixteenthFrom(begin, tempo, sampleRate);
			const int64_t pointer = std::min<int64_t>(sixteenth, 0x3FFF);
			add(m_clock, segment.offset, 0xF2, 3, static_cast<uint8_t>(pointer & 0x7F),
				static_cast<uint8_t>(pointer >> 7));
			add(m_clock, segment.offset, sixteenth == 0 || options.alwaysSendStart ? 0xFA : 0xFB);
			m_clockTick = sixteenth * 6;
			m_clockFirst = m_clockTick;
			m_clockRunning = true;
		}
		for (;; ++m_clockTick)
		{
			const time::Samples at = tempo.toSamples(m_clockTick * g_clockTicks, sampleRate);
			if (at >= end)
			{
				m_clockAt = at;
				break;
			}
			add(m_clock, segment.offset + static_cast<uint32_t>(std::max<int64_t>(at - begin, 0)), 0xF8);
		}
		m_clockNext = end;
	}

	void SyncGenerator::playMtc(
		const graph::TransportSegment& segment, double sampleRate, time::FrameRate rate, double startTime) noexcept
	{
		// MTC counts 24, 25 or 30 frames: 50 and 60 fps send every other frame.
		const time::FrameRate counted = countedRate(rate);
		const int code = mtcRateCode(counted);
		const double perSecond =
			counted.framesPerSecond * 4.0 * 1000.0 / (rate.pullDown ? 1001.0 : 1000.0); // quarter frames
		const int64_t begin = segment.position;
		const int64_t end = begin + segment.frames;
		const auto sampleOf = [&](int64_t quarter)
		{ return std::llround(((static_cast<double>(quarter) / perSecond) - startTime) * sampleRate); };
		const auto firstFull = [&]
		{
			const double first =
				std::ceil(((startTime + (static_cast<double>(begin) / sampleRate)) * perSecond) - 1e-6);
			const auto quarter = std::max<int64_t>(static_cast<int64_t>(first), 0);
			return (quarter + 7) / 8 * 8; // a full timecode begins
		};
		bool jump = !m_mtcRunning || begin != m_mtcNext || counted.framesPerSecond != m_mtcRate.framesPerSecond ||
			counted.pullDown != m_mtcRate.pullDown || counted.dropFrame != m_mtcRate.dropFrame;
		if (!jump)
		{
			// A changed start time or frame rate moves the quarter frames under the playback position: a jump
			// unless the next one still is the first at or after it (or the full timecode's MTC waits for).
			const int64_t at = sampleOf(m_quarterFrame);
			if (at != m_mtcAt)
				jump = m_quarterFrame == m_mtcFirst ? firstFull() != m_quarterFrame
													: at < begin || sampleOf(m_quarterFrame - 1) >= begin;
		}
		if (jump)
		{
			addMtcFull(m_mtc, segment.offset, begin, sampleRate, rate, startTime); // positions a stopped receiver
			m_quarterFrame = firstFull();
			m_mtcFirst = m_quarterFrame;
			m_mtcRate = counted;
			m_mtcRunning = true;
		}
		for (;; ++m_quarterFrame)
		{
			const int64_t at = sampleOf(m_quarterFrame);
			if (at >= end)
			{
				m_mtcAt = at;
				break;
			}
			const int64_t piece = m_quarterFrame % 8;
			const time::Timecode timecode = time::fromFrameNumber((m_quarterFrame - piece) / 4, counted);
			const int hours = timecode.hours % 24;
			const std::array<int, 8> values = {timecode.frames & 0xF, timecode.frames >> 4, timecode.seconds & 0xF,
				timecode.seconds >> 4, timecode.minutes & 0xF, timecode.minutes >> 4, hours & 0xF,
				(hours >> 4) | (code << 1)};
			add(m_mtc, segment.offset + static_cast<uint32_t>(std::max<int64_t>(at - begin, 0)), 0xF1, 2,
				static_cast<uint8_t>((piece << 4) | values.at(static_cast<size_t>(piece))));
		}
		m_mtcNext = end;
	}

	void SyncOutput::registerCommands(Engine& engine, MidiPorts& midi)
	{
		m_engine = &engine;
		m_midi = &midi;
		m_settings = defaultSettings();
		Json result = settingsSchema();
		result["properties"]["status"] = {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"locked", {{"type", "boolean"}}}, {"frameRate", {{"type", Json::array({"string", "null"})}}}}},
			{"required", {"locked", "frameRate"}}};
		result["required"] = {"midiClock", "mtc", "machineControl", "sources", "status"};
		engine.registerCommand(
			{"sync.get", 1,
				"The project synchronization setup's destinations and sources (see sync.set), and the status of "
				"following MIDI timecode: whether playback is locked to it and the frame rate it comes in at, as "
				"project.set frameRate names it, null while it isn't.",
				CommandInfo{}.parameters, result, true},
			[this](CommandContext&) { return status(); });
		engine.registerCommand(
			{"sync.set", 1,
				"Changes the given settings of the project synchronization setup's destinations and sources (reference "
				"manual pp. 1507-1511) and keeps the rest; emits sync.changed with all of them. midiClock: ports, the "
				"MIDI output ports that get MIDI clock (keys, backend/out/id, as channel.set midiPort takes them); "
				"where playback starts or jumps they get Stop if the clock ran, the Song Position Pointer of the next "
				"sixteenth and Continue, or Start from the project start or with alwaysSendStart, then 24 clocks per "
				"quarter note that follow the tempo, and Stop where playback stops; sendInStop: the clock goes on at "
				"the cursor's tempo while the transport stands. mtc: ports, the ports that get MIDI timecode as "
				"quarter frames while playing, at the project's frame rate (50 and 60 fps as 25 and 30, 23.976 as "
				"24, 29.97 as 30) from the project setup's start time on; after a start or jump they begin with MTC's "
				"full-frame SysEx of the position, and on a stop they end with it, so a receiver that stands still is "
				"positioned. Up to 16 ports each, each once; a change while playing sends Stop to the clock ports "
				"and starts afresh. machineControl: with active on and externalSync on, the transport commands go to "
				"the machine control output (output, a MIDI output port key, backend/out/id) as MIDI machine control "
				"SysEx to the machine of deviceId (0 to 127, 127 for all): a locate to the cursor's position, play, "
				"stop, and record on or off; play sends a locate to the cursor's position and play, and while the "
				"timecode source is mtc it waits for the incoming timecode to start playback instead of starting on "
				"the internal clock. input is the MIDI "
				"input port the machine is connected to: the machine control commands (SysEx F0 7F <deviceId> 06 ... "
				"F7) that come in there, addressed to deviceId or to all (127), are followed — stop, play and the "
				"locate "
				"move the transport, and the record commands arm or disarm the audio tracks their track selectors name "
				"(sync.machineControl). sources: with externalSync on and timecode mtc, playback "
				"follows the MIDI "
				"timecode (quarter frames, and MTC's full-frame SysEx as a whole timecode at once) that comes in at "
				"mtcInput (an input key, backend/in/id, or all for all MIDI "
				"inputs): after lockFrames frames of it in a row it plays from where the timecode is, at the project "
				"setup's start time and frame rate, follows its jumps and a drift of more than a frame, and stops "
				"after dropOutFrames frames without it; after a stop it ignores the timecode for inhibitRestart ms. "
				"With detectFrameRateChanges a change of the timecode's frame count stops playback too, and announces "
				"it with sync.frameRateChanged. The speed "
				"comes from the audio clock. The settings are the user setting sync.setup, so they stay after a "
				"restart. sync.changed also announces that playback locked to the timecode or lost it (sync.get "
				"status).",
				settingsSchema(), result, false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				if (const std::string problem = portListedTwice(parameters); !problem.empty())
					throw CommandError(problem);
				m_engine->setSettings(context, {{"sync.setup", changedBy(m_settings, parameters)}});
				return status();
			});
		engine.registerCommand({"sync.update", 1,
								   "Announces with sync.changed that playback locked to the MIDI timecode or lost it. "
								   "The engine runs it on "
								   "its own.",
								   CommandInfo{}.parameters, Json{{"type", "object"}}, false},
			[this](CommandContext& context)
			{
				context.leaveOutOfLog();
				context.emit("sync.changed", status());
				return Json::object();
			});
		engine.registerCommand(
			{"sync.rateChange", 1,
				"Announces with sync.frameRateChanged that Auto-Detect Frame Rate Changes found the incoming MIDI "
				"timecode at another frame count and stopped playback: from and to are the frame counts as MIDI "
				"timecode "
				"numbers them (0 24, 1 25, 2 30 drop, 3 30). The engine runs it on its own.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
					"from": {"type": "integer", "minimum": 0, "maximum": 3},
					"to": {"type": "integer", "minimum": 0, "maximum": 3}}, "required": ["from", "to"]})"),
				Json{{"type", "object"}}, false},
			[this](CommandContext& context)
			{
				context.leaveOutOfLog();
				const Json& parameters = context.parameters();
				const int from = parameters.at("from").get<int>();
				const int to = parameters.at("to").get<int>();
				context.emit("sync.frameRateChanged",
					{{"from", time::frameRateName(SyncFollower::rateOf(from, m_projectRate))},
						{"to", time::frameRateName(SyncFollower::rateOf(to, m_projectRate))}});
				return Json::object();
			});
		engine.registerCommand(
			{"sync.machineControl", 1,
				"Applies a MIDI machine control (MMC) command that came in at the machine control input (sync.set "
				"machineControl input): message is the SysEx's bytes, F0 to F7, addressed to the machine control "
				"deviceId or to all (127). Stop, play and the locate move the transport, and the record commands arm "
				"or disarm the audio tracks their track selectors name (all of them without any). The engine runs it "
				"on its own.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
					"message": {"type": "array", "items": {"type": "integer", "minimum": 0, "maximum": 255},
						"maxItems": 32}}, "required": ["message"]})"),
				Json{{"type", "object"}}, false},
			[this](CommandContext& context)
			{
				context.leaveOutOfLog();
				applyMachineControl(context);
				return Json::object();
			});
	}

	Json SyncOutput::status() const
	{
		Json result = m_settings;
		const int code = m_locked.load(std::memory_order_acquire);
		result["status"] = {{"locked", code >= 0},
			{"frameRate",
				code >= 0 ? Json(time::frameRateName(SyncFollower::rateOf(code, m_projectRate))) : Json(nullptr)}};
		return result;
	}

	void SyncOutput::poll()
	{
		const int code = m_locked.load(std::memory_order_acquire);
		if (std::exchange(m_polled, code) != code && m_engine != nullptr)
			m_engine->post("sync.update");
		if (const int change = m_follower.takeRateChange(); change >= 0 && m_engine != nullptr)
			m_engine->post("sync.rateChange", {{"from", (change >> 8) & 0xFF}, {"to", change & 0xFF}});
		// The machine control commands that came in at the machine control input: post them as they are, for the
		// command thread to check and apply (sync.machineControl). Only the MMC shape, not the device id yet, which
		// only the command thread reads.
		audio::MidiMessage message;
		while (m_midi != nullptr && m_midi->takeMachineControl(message))
		{
			if (message.size >= 6 && message.bytes[0] == 0xF0 && message.bytes[1] == 0x7F && message.bytes[3] == 0x06 &&
				message.bytes[message.size - 1] == 0xF7 && m_engine != nullptr)
			{
				Json bytes = Json::array();
				for (uint8_t i = 0; i < message.size; ++i)
					bytes.push_back(message.bytes[i]);
				m_engine->post("sync.machineControl", {{"message", std::move(bytes)}});
			}
		}
	}

	void SyncOutput::apply(const Json& setup, CommandContext* context)
	{
		std::string problem = validate(setup, settingsSchema());
		if (problem.empty())
			problem = portListedTwice(setup);
		if (!problem.empty())
		{
			logging::warning("The user setting sync.setup is left alone: {}", problem);
			return;
		}
		Json settings = changedBy(defaultSettings(), setup);
		if (settings == m_settings)
			return;
		m_settings = std::move(settings);
		Config& config = m_config.writeBuffer();
		config = Config{};
		for (const Json& port : m_settings.at("midiClock").at("ports"))
			config.clockSlots.at(config.clockCount++) = m_midi->outputSlot(port.get<std::string>());
		for (const Json& port : m_settings.at("mtc").at("ports"))
			config.mtcSlots.at(config.mtcCount++) = m_midi->outputSlot(port.get<std::string>());
		config.options.alwaysSendStart = m_settings.at("midiClock").at("alwaysSendStart").get<bool>();
		config.options.clockInStop = m_settings.at("midiClock").at("sendInStop").get<bool>();
		const Json& sources = m_settings.at("sources");
		config.follow = sources.at("externalSync").get<bool>() && sources.at("timecode") == "mtc";
		config.followOptions.lockFrames = sources.at("lockFrames").get<int>();
		config.followOptions.dropOutFrames = sources.at("dropOutFrames").get<int>();
		config.followOptions.inhibitRestartMs = sources.at("inhibitRestart").get<int>();
		config.followOptions.detectRateChanges = sources.at("detectFrameRateChanges").get<bool>();
		if (config.follow)
		{
			const auto input = sources.at("mtcInput").get<std::string>();
			m_midi->followTimecode(input == "all" ? std::string() : input);
		}
		const Json& machine = m_settings.at("machineControl");
		m_mmcActive = machine.at("active").get<bool>();
		m_mmcOutput = machine.at("output").get<std::string>();
		m_mmcDeviceId = machine.at("deviceId").get<uint8_t>();
		m_midi->machineControlInput(machine.at("input").get<std::string>());
		if (!m_mmcOutput.empty())
			m_midi->outputSlot(m_mmcOutput); // keeps the port open, so the commands find it
		m_config.publish();
		if (context != nullptr)
			context->emit("sync.changed", status());
	}

	void SyncOutput::process(const graph::TransportBlock& transport, uint32_t frames, const time::TempoMap& tempo,
		double sampleRate, time::FrameRate rate, double startTime, MidiPorts& midi, HostTime time,
		double deviceRate) noexcept
	{
		const Config previous = m_config.readBuffer();
		if (m_config.update())
		{
			// New settings: Stop to the ports that had the clock, and the ports that have it now start afresh.
			m_generator.stop(transport.position, sampleRate, rate, startTime);
			for (size_t i = 0; i < previous.clockCount; ++i)
				midi.send(previous.clockSlots.at(i), m_generator.clock(), time, deviceRate);
		}
		const Config& config = m_config.readBuffer();
		if (config.clockCount == 0 && config.mtcCount == 0)
			return;
		m_generator.process(transport, frames, tempo, sampleRate, rate, startTime, config.options);
		for (size_t i = 0; i < config.clockCount; ++i)
			midi.send(config.clockSlots.at(i), m_generator.clock(), time, deviceRate);
		for (size_t i = 0; i < config.mtcCount; ++i)
			midi.send(config.mtcSlots.at(i), m_generator.mtc(), time, deviceRate);
	}

	void SyncOutput::follow(const audio::MidiBuffer& timecode, int64_t blockStart, uint32_t frames, uint32_t latency,
		Transport& transport, double sampleRate, time::FrameRate rate, double startTime,
		const ArrangerPlan* plan) noexcept
	{
		const Config& config = m_config.readBuffer();
		if (config.follow != m_following)
		{
			m_follower.reset();
			m_following = config.follow;
		}
		if (!config.follow)
		{
			m_locked.store(-1, std::memory_order_release);
			return;
		}
		const ArrangerPlan* chain = plan != nullptr && plan->plays() ? plan : nullptr;
		time::Samples position = transport.positionNow();
		if (chain != nullptr) // along the chain; far from any timecode where that isn't defined, so that it moves
			position =
				arrangerChainTime(*chain, transport.arrangerNow(*chain), position).value_or(-time::g_maxPosition);
		const time::Samples to = m_follower.follow(timecode, blockStart, frames, latency, transport.playingNow(),
			position, sampleRate, rate, startTime, config.followOptions);
		m_locked.store(m_follower.lockedCode(), std::memory_order_release);
		if (to != SyncFollower::g_keep)
			transport.chaseAlong(to, chain);
	}

	bool SyncOutput::mmcMaster() const
	{
		return m_mmcActive && m_settings.at("sources").at("externalSync").get<bool>();
	}

	bool SyncOutput::mmcPlayWaits() const
	{
		return mmcMaster() && m_settings.at("sources").at("timecode") == "mtc";
	}

	bool SyncOutput::mmcOutputConnected() const
	{
		return !m_mmcOutput.empty() && m_midi != nullptr && m_midi->hasOutput(m_mmcOutput);
	}

	namespace
	{
		// An MMC command (SysEx F0 7F <deviceId> 06 <command and data> F7) as a message.
		audio::MidiMessage mmcMessage(uint8_t deviceId, std::initializer_list<uint8_t> command) noexcept
		{
			audio::MidiMessage message;
			size_t at = 0;
			message.bytes[at++] = 0xF0;
			message.bytes[at++] = 0x7F;
			message.bytes[at++] = deviceId;
			message.bytes[at++] = 0x06;
			for (const uint8_t byte : command)
				message.bytes[at++] = byte;
			message.bytes[at++] = 0xF7;
			message.size = static_cast<uint8_t>(at);
			return message;
		}
	}

	// Command thread, with MMC master on: the command to the machine control output, or nothing without one.
	// Returns whether the output took it.
	bool SyncOutput::mmcSend(const audio::MidiMessage& message)
	{
		if (!mmcMaster() || m_midi == nullptr)
			return false;
		if (m_mmcOutput.empty() || !m_midi->playOutput(m_mmcOutput, message))
		{
			logging::warning("The machine control output {} didn't take an MMC command",
				m_mmcOutput.empty() ? std::string("(none named)") : m_mmcOutput);
			return false;
		}
		return true;
	}

	bool SyncOutput::mmcLocate(time::Samples position, double sampleRate, time::FrameRate rate, double startTime)
	{
		const time::FrameRate counted = countedRate(rate);
		const double seconds = startTime + (static_cast<double>(position) / sampleRate);
		const time::Timecode timecode = time::toTimecode(seconds, counted);
		// The subframe is a hundredth of a frame.
		const int subframe = static_cast<int>(
			std::llround((seconds - time::toSeconds(timecode, counted)) * counted.framesPerSecond * 100.0));
		return mmcSend(mmcMessage(m_mmcDeviceId,
			{0x44, 0x06, 0x01, // Locate: 6 bytes follow, the sub-command 01 for a target point
				static_cast<uint8_t>((timecode.hours % 24) | (mtcRateCode(counted) << 5)),
				static_cast<uint8_t>(timecode.minutes), static_cast<uint8_t>(timecode.seconds),
				static_cast<uint8_t>(timecode.frames), static_cast<uint8_t>(std::clamp(subframe, 0, 99))}));
	}

	bool SyncOutput::mmcPlay()
	{
		return mmcSend(mmcMessage(m_mmcDeviceId, {0x02})); // Play
	}

	bool SyncOutput::mmcStop()
	{
		return mmcSend(mmcMessage(m_mmcDeviceId, {0x01})); // Stop
	}

	bool SyncOutput::mmcRecord(bool on)
	{
		return mmcSend(mmcMessage(m_mmcDeviceId, {on ? uint8_t{0x06} : uint8_t{0x07}})); // Record Strobe, Record Exit
	}

	void SyncOutput::applyMachineControl(CommandContext& context) const
	{
		const Json& bytes = context.parameters().at("message");
		if (bytes.size() < 6)
			return;
		const auto byte = [&bytes](size_t i) { return bytes.at(i).get<uint8_t>(); };
		if (byte(0) != 0xF0 || byte(1) != 0x7F || byte(3) != 0x06 || byte(bytes.size() - 1) != 0xF7)
			return; // not a machine control command
		if (const uint8_t device = byte(2); device != m_mmcDeviceId && device != 0x7F)
			return; // for another machine
		const auto call = [&context](const char* name, const Json& parameters)
		{
			try
			{
				context.call(name, parameters);
			}
			catch (const CommandError& error) // a locked recording, or a start mode without its selection
			{
				logging::warning("The machine control command doesn't apply: {}", error.what());
			}
		};
		switch (const uint8_t command = byte(4))
		{
		case 0x01: // Stop
			call("transport.stop", Json::object());
			break;
		case 0x02: // Play
		case 0x03: // Deferred Play
			call("transport.play", Json::object());
			break;
		case 0x06: // Record Strobe: arm the tracks the selectors name
		case 0x07: // Record Exit: disarm them
		{
			// The track selectors after the command byte: each names the n-th audio track, 1 to 126, and 127 all
			// of them; without any, all.
			std::vector<size_t> selected;
			bool all = bytes.size() <= 6;
			for (size_t i = 5; i + 1 < bytes.size(); ++i)
			{
				const uint8_t selector = byte(i);
				if (selector == 0x7F)
					all = true;
				else if (selector >= 1 && selector <= 126)
					selected.push_back(selector);
			}
			const Json project = context.call("project.get");
			size_t audio = 0; // the audio tracks so far, in the track list's order
			for (const Json& track : project.at("tracks"))
			{
				if (track.at("type") != "audio")
					continue;
				++audio;
				if (!all && std::find(selected.begin(), selected.end(), audio) == selected.end())
					continue;
				call("channel.set", {{"channel", track.at("channel")}, {"recordEnable", command == 0x06}});
			}
			break;
		}
		case 0x44: // Locate: 06 01 hr mn ss ff sub, the target point with its subframes in hundredths of a frame
		{
			if (bytes.size() < 12 || byte(5) != 0x06 || byte(6) != 0x01)
				break;
			const Json project = context.call("project.get");
			const auto named = time::frameRateFromName(project.at("frameRate").get<std::string>());
			if (!named)
				break;
			const int code = (byte(7) >> 5) & 3; // the frame count in the hours byte's bits 5-6
			const time::FrameRate rate = SyncFollower::rateOf(code, *named);
			const time::Timecode timecode{false, byte(7) & 0x1F, byte(8), byte(9), byte(10)};
			const double seconds = time::toSeconds(timecode, rate) + (byte(11) / (100.0 * rate.framesPerSecond));
			const double startTime = project.at("startTime").get<double>();
			const int64_t position = std::llround((seconds - startTime) * project.at("sampleRate").get<double>());
			if (position >= 0)
				call("transport.locate", {{"position", position}});
			break;
		}
		default:
			break; // the others have no transport equivalent here
		}
	}
}
