// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/syncoutput.h"

#include "engine/audio/arranger.h"
#include "engine/audio/midiports.h"
#include "engine/audio/transport.h"
#include "engine/engine.h"
#include "platform/log.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <map>
#include <optional>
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

		// The clock whose tick index is the first at or after position.
		int64_t clockFrom(int64_t position, const time::TempoMap& tempo, double sampleRate) noexcept
		{
			const time::Ticks at = std::max<time::Ticks>(tempo.toTicks(position, sampleRate), 0);
			int64_t tick = (at + g_clockTicks - 1) / g_clockTicks;
			while (tempo.toSamples(tick * g_clockTicks, sampleRate) < position)
				++tick;
			while (tick > 0 && tempo.toSamples((tick - 1) * g_clockTicks, sampleRate) >= position)
				--tick;
			return tick;
		}

		// The name of an MMC Motion Control Tally state, as sync.machine reports it, or no name for another code.
		const char* motionStateName(uint8_t code) noexcept
		{
			switch (code)
			{
			case 0x01:
				return "stop";
			case 0x02:
				return "play";
			case 0x04:
				return "fastForward";
			case 0x05:
				return "rewind";
			case 0x09:
				return "pause";
			case 0x0A:
				return "eject";
			case 0x45:
				return "variablePlay";
			case 0x46:
				return "search";
			case 0x47:
				return "shuttle";
			case 0x48:
				return "step";
			default:
				return nullptr;
			}
		}

		constexpr auto g_machinePoll = std::chrono::milliseconds(200); // the machine is asked for its timecode
		constexpr auto g_machineTimeout = std::chrono::seconds(1);     // no response for so long: it is gone

		// MMC's standard track bitmap: the first audio track's bit, and the MMC Master Panel's other tracks (p. 1512).
		constexpr size_t g_firstAudioBit = 5;
		constexpr std::array<std::pair<const char*, size_t>, 4> g_machineExtraTracks{
			{{"A1", 3}, {"A2", 4}, {"TC", 2}, {"VD", 0}}};

		Json portsSchema()
		{
			return {{"type", "array"}, {"items", {{"type", "string"}}},
				{"maxItems", static_cast<int>(SyncOutput::g_maxPorts)}};
		}

		Json defaultSettings()
		{
			return {{"midiClock",
						{{"ports", Json::array()}, {"alwaysSendStart", false}, {"sendInStop", false},
							{"followsProjectPosition", true}}},
				{"mtc", {{"ports", Json::array()}, {"followsProjectTime", true}}},
				{"machineControlInput", {{"active", false}, {"input", ""}, {"output", ""}, {"deviceId", 127}}},
				{"machineControl",
					{{"active", false}, {"input", ""}, {"output", ""}, {"deviceId", 127}, {"tracks", 4}}},
				{"sources",
					{{"externalSync", false}, {"timecode", "internal"}, {"mtcInput", "all"}, {"ltcInput", ""},
						{"lockFrames", 2}, {"dropOutFrames", 10}, {"inhibitRestart", 0},
						{"detectFrameRateChanges", false}}}};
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
									 {"sendInStop", {{"type", "boolean"}}},
									 {"followsProjectPosition", {{"type", "boolean"}}}}}}},
						{"mtc",
							{{"type", "object"}, {"additionalProperties", false},
								{"properties",
									{{"ports", portsSchema()}, {"followsProjectTime", {{"type", "boolean"}}}}}}},
						{"machineControlInput",
							{{"type", "object"}, {"additionalProperties", false},
								{"properties",
									{{"active", {{"type", "boolean"}}}, {"input", {{"type", "string"}}},
										{"output", {{"type", "string"}}},
										{"deviceId", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}}}}}},
						{"machineControl",
							{{"type", "object"}, {"additionalProperties", false},
								{"properties",
									{{"active", {{"type", "boolean"}}}, {"input", {{"type", "string"}}},
										{"output", {{"type", "string"}}},
										{"deviceId", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
										{"tracks",
											{{"type", "integer"}, {"minimum", 1},
												{"maximum", SyncOutput::g_maxMachineTracks}}}}}}},
						{"sources",
							{{"type", "object"}, {"additionalProperties", false},
								{"properties",
									{{"externalSync", {{"type", "boolean"}}},
										{"timecode", {{"type", "string"}, {"enum", {"internal", "mtc", "ltc"}}}},
										{"mtcInput", {{"type", "string"}}}, {"ltcInput", {{"type", "string"}}},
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

	void SyncGenerator::silenceStop() noexcept
	{
		silence();
		add(m_clock, 0, 0xFC); // Stop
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
			playMtc(transport.segments[s], sampleRate, rate, startTime, options);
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
			const int64_t sixteenth = sixteenthFrom(begin, tempo, sampleRate);
			if (options.clockFollowsPosition)
			{
				if (m_clockRunning)
					add(m_clock, segment.offset, 0xFC);
				const int64_t pointer = std::min<int64_t>(sixteenth, 0x3FFF);
				add(m_clock, segment.offset, 0xF2, 3, static_cast<uint8_t>(pointer & 0x7F),
					static_cast<uint8_t>(pointer >> 7));
				add(m_clock, segment.offset, sixteenth == 0 || options.alwaysSendStart ? 0xFA : 0xFB);
				m_clockStarted = true;
				m_clockTick = sixteenth * 6;
			}
			else if (!m_clockRunning) // a start, not a locate while playing: the clock stays where it is
			{
				add(m_clock, segment.offset, !m_clockStarted || options.alwaysSendStart ? 0xFA : 0xFB);
				m_clockStarted = true;
				m_clockTick = sixteenth * 6;
			}
			else // a jump while playing: go on with the first clock at or after the new position
			{
				m_clockTick = clockFrom(begin, tempo, sampleRate);
			}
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

	void SyncGenerator::playMtc(const graph::TransportSegment& segment, double sampleRate, time::FrameRate rate,
		double startTime, const SyncOptions& options) noexcept
	{
		// MTC counts 24, 25 or 30 frames: 50 and 60 fps send every other frame.
		const time::FrameRate counted = countedRate(rate);
		const int code = mtcRateCode(counted);
		const double perSecond =
			counted.framesPerSecond * 4.0 * 1000.0 / (rate.pullDown ? 1001.0 : 1000.0); // quarter frames
		// With MIDI Timecode Follows Project Time off, a jump while playing doesn't move the timecode.
		const int64_t begin = !m_mtcRunning || options.mtcFollowsTime ? segment.position : m_mtcNext;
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

	SyncOutput::SyncOutput() : m_settings(defaultSettings())
	{
	}

	void SyncOutput::registerCommands(Engine& engine, MidiPorts& midi)
	{
		m_engine = &engine;
		m_midi = &midi;
		Json result = settingsSchema();
		result["properties"]["status"] = {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"locked", {{"type", "boolean"}}}, {"frameRate", {{"type", Json::array({"string", "null"})}}}}},
			{"required", {"locked", "frameRate"}}};
		result["required"] = {"midiClock", "mtc", "machineControlInput", "machineControl", "sources", "status"};
		engine.registerCommand(
			{"sync.get", 1,
				"The project synchronization setup's destinations and sources (see sync.set), and the status of "
				"following timecode: whether playback is locked to it and the frame rate it comes in at, as "
				"project.set frameRate names it, null while it isn't.",
				CommandInfo{}.parameters, result, true},
			[this](CommandContext&) { return status(); });
		engine.registerCommand(
			{"sync.set", 1,
				"Changes the given settings of the project synchronization setup's destinations and sources (reference "
				"manual pp. 1507-1512) and keeps the rest; emits sync.changed with all of them. midiClock: ports, the "
				"MIDI output ports that get MIDI clock (keys, backend/out/id, as channel.set midiPort takes them); "
				"where playback starts or jumps they get Stop if the clock ran, the Song Position Pointer of the next "
				"sixteenth and Continue, or Start from the project start or with alwaysSendStart, then 24 clocks per "
				"quarter note that follow the tempo, and Stop where playback stops; sendInStop: the clock goes on at "
				"the cursor's tempo while the transport stands; followsProjectPosition: with it off the clock sends "
				"no Song Position Pointer, starts at the receiver's own start and ignores a locate while playing, "
				"going on with the first clock at or after the new position. "
				"mtc: ports, the ports that get MIDI timecode as "
				"quarter frames while playing, at the project's frame rate (50 and 60 fps as 25 and 30, 23.976 as "
				"24, 29.97 as 30) from the project setup's start time on; after a start or jump they begin with MTC's "
				"full-frame SysEx of the position, and on a stop they end with it, so a receiver that stands still is "
				"positioned; with followsProjectTime off, a start still carries the project's time and position with "
				"its full frame, but a locate or cycle while playing sends no full frame and the quarter frames go on "
				"evenly until the stop. Up to 16 ports each, each once; a "
				"change while playing sends Stop to the clock ports "
				"and starts afresh. machineControl: with active on and externalSync on, the transport commands go to "
				"the machine control output (output, a MIDI output port key, backend/out/id) as MIDI machine control "
				"SysEx to the machine of deviceId (0 to 127, 127 for all): a locate to the cursor's position, play, "
				"stop, and record on or off; play sends a locate to the cursor's position and play, and while the "
				"timecode source is mtc or ltc it waits for the incoming timecode to start playback instead of "
				"starting on the internal clock. input is the MIDI input port the machine's responses come in at "
				"(sync.machine), and tracks the number of audio tracks it has (1 to 64), for sync.setMachine. "
				"machineControlInput: with active on, the machine control commands (SysEx F0 7F <deviceId> 06 ... "
				"F7) that come in at input, a MIDI input port key, addressed to deviceId or to all (127), are "
				"followed (sync.machineControl), and a master that reads the position gets it at output, a MIDI "
				"output port key. sources: with externalSync on and timecode mtc, playback "
				"follows the MIDI "
				"timecode (quarter frames, and MTC's full-frame SysEx as the position at once) that comes in at "
				"mtcInput (an input key, backend/in/id, or all for all MIDI "
				"inputs): after lockFrames frames of quarter frames in a row it plays from where the timecode is, at "
				"the project "
				"setup's start time and frame rate, follows its jumps and a drift of more than a frame, and stops "
				"after dropOutFrames frames without it; after a stop it ignores the timecode for inhibitRestart ms. "
				"With detectFrameRateChanges a change of the timecode's frame count stops playback too, and announces "
				"it with sync.frameRateChanged. With timecode ltc it follows the linear timecode (LTC) that comes in "
				"as audio at ltcInput, an input port's name in audio.ports, or empty for the first one, the same way. "
				"The speed "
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
								   "Announces with sync.changed that playback locked to the timecode or lost it. "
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
				"Applies a MIDI machine control (MMC) message that came in: message is the SysEx's bytes, F0 to F7. "
				"Commands (sub-ID 06), from the input of sync.set machineControlInput and addressed to its deviceId "
				"or to all (127): stop, play and the locate move the transport, Record Strobe (06) and Record Exit "
				"(07) start and end recording as transport.record does, Write (40) and Masked Write (41) of the "
				"Track Record Ready field (4F) set the record enable of the audio tracks, the machine's track 1 being "
				"the project's first, Read (42) of the Selected Time Code (01) sends the position back, and Read of "
				"the Motion Control Tally (48) and Record Status (4D) answers with the transport's motion state and "
				"whether it records. A response (07), from the input of machineControl, carries the machine's "
				"timecode, motion state and record status (sync.machine). The engine runs it on its own.",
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
		registerMachineCommands();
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
		if (m_midi == nullptr || m_engine == nullptr)
			return;
		// What came in at the machine control inputs: post it as it is, for the command thread to check and apply
		// (sync.machineControl), which alone reads the device ids.
		audio::MidiMessage message;
		while (m_midi->takeMachineControl(message))
		{
			Json bytes = Json::array();
			for (uint8_t i = 0; i < message.size; ++i)
				bytes.push_back(message.bytes[i]);
			m_engine->post("sync.machineControl", {{"message", std::move(bytes)}});
		}
		if (const auto now = std::chrono::steady_clock::now();
			m_machineOnline.load(std::memory_order_relaxed) && now - m_machinePolled >= g_machinePoll)
		{
			m_machinePolled = now;
			m_engine->post("sync.pollMachine");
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
		const Json machineBefore = machine();
		const auto tracksBefore = m_settings.at("machineControl").at("tracks").get<size_t>();
		m_settings = std::move(settings);
		Config& config = m_config.writeBuffer();
		readDestinations(m_settings, config);
		const Json& sources = m_settings.at("sources");
		if (sources.at("externalSync").get<bool>() && sources.at("timecode") != "internal")
			config.follow = sources.at("timecode") == "mtc" ? Source::Mtc : Source::Ltc;
		config.followOptions.lockFrames = sources.at("lockFrames").get<int>();
		config.followOptions.dropOutFrames = sources.at("dropOutFrames").get<int>();
		config.followOptions.inhibitRestartMs = sources.at("inhibitRestart").get<int>();
		config.followOptions.detectRateChanges = sources.at("detectFrameRateChanges").get<bool>();
		if (config.follow == Source::Mtc)
		{
			const auto input = sources.at("mtcInput").get<std::string>();
			m_midi->followTimecode(input == "all" ? std::string() : input);
		}
		findLtcInput();
		const Json& control = m_settings.at("machineControl");
		m_mmcActive = control.at("active").get<bool>();
		const auto output = control.at("output").get<std::string>();
		const auto deviceId = control.at("deviceId").get<uint8_t>();
		if (output != m_mmcOutput || deviceId != m_mmcDeviceId)
		{
			m_mmcOutput = output;
			m_mmcDeviceId = deviceId;
			// Another machine, which nothing is known of yet.
			m_machineArmed.reset();
			clearMachineAnswer();
			m_machineOnline.store(false, std::memory_order_relaxed);
		}
		const MachineTracks armed = m_machineArmed;
		for (size_t bit = g_firstAudioBit + control.at("tracks").get<size_t>(); bit < m_machineArmed.size(); ++bit)
			m_machineArmed.reset(bit);
		// The machine disarms the tracks that the panel no longer has too.
		if (m_machineArmed != armed &&
			!m_midi->playOutput(m_mmcOutput, trackRecordReady(m_mmcDeviceId, m_machineArmed, tracksBefore)))
			logging::warning("The machine control output {} didn't take the armed tracks", m_mmcOutput);
		const Json& master = m_settings.at("machineControlInput");
		m_midi->machineControlInputs(master.at("active").get<bool>() ? master.at("input").get<std::string>() : "",
			control.at("input").get<std::string>());
		for (const std::string& port : {m_mmcOutput, master.at("output").get<std::string>()})
			if (!port.empty())
				m_midi->outputSlot(port); // keeps the port open, so the commands find it
		m_config.publish();
		if (context != nullptr)
		{
			context->emit("sync.changed", status());
			if (const Json now = machine(); now != machineBefore)
				context->emit("sync.machineChanged", now);
		}
	}

	void SyncOutput::readDestinations(const Json& settings, Config& config)
	{
		config = Config{};
		for (const Json& port : settings.at("midiClock").at("ports"))
			config.clockSlots.at(config.clockCount++) = m_midi->outputSlot(port.get<std::string>());
		for (const Json& port : settings.at("mtc").at("ports"))
			config.mtcSlots.at(config.mtcCount++) = m_midi->outputSlot(port.get<std::string>());
		config.options.alwaysSendStart = settings.at("midiClock").at("alwaysSendStart").get<bool>();
		config.options.clockInStop = settings.at("midiClock").at("sendInStop").get<bool>();
		config.options.clockFollowsPosition = settings.at("midiClock").at("followsProjectPosition").get<bool>();
		config.options.mtcFollowsTime = settings.at("mtc").at("followsProjectTime").get<bool>();
	}

	std::vector<std::string> SyncOutput::destinations() const
	{
		std::vector<std::string> ports;
		for (const Json& port : m_settings.at("midiClock").at("ports"))
			ports.push_back(port.get<std::string>());
		for (const Json& port : m_settings.at("mtc").at("ports"))
			ports.push_back(port.get<std::string>());
		return ports;
	}

	void SyncOutput::applyForRender(const Json& setup)
	{
		std::string problem = validate(setup, settingsSchema());
		if (problem.empty())
			problem = portListedTwice(setup);
		if (!problem.empty())
		{
			logging::warning("The render plays without the synchronization destinations: {}", problem);
			return;
		}
		Json settings = changedBy(defaultSettings(), setup);
		if (settings == m_settings)
			return;
		m_settings = std::move(settings);
		readDestinations(m_settings, m_config.writeBuffer());
		m_config.publish();
	}

	void SyncOutput::setAudioInputs(std::vector<std::string> names)
	{
		m_audioInputs = std::move(names);
		findLtcInput();
	}

	void SyncOutput::findLtcInput()
	{
		const auto name = m_settings.at("sources").at("ltcInput").get<std::string>();
		const auto found =
			name.empty() ? m_audioInputs.begin() : std::find(m_audioInputs.begin(), m_audioInputs.end(), name);
		m_ltcInput.store(found == m_audioInputs.end() ? -1 : static_cast<int>(found - m_audioInputs.begin()),
			std::memory_order_relaxed);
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

	void SyncOutput::handOverToRender(MidiPorts& midi, HostTime time, double deviceRate) noexcept
	{
		if (m_rendering)
			return; // it keeps the ports that it took over until its Stop
		m_rendering = true;
		// No block of the live engine takes new settings over while the render plays, and none may have done since
		// they came: take them over here, at the render's first block, as process does (#3334).
		const Config previous = m_config.readBuffer();
		m_config.update();
		// A clock that ran until now stops on the ports it ran on: the render's Song Position Pointer positions a
		// receiver only while it stands.
		if (m_generator.clockRunning() && previous.clockCount != 0)
		{
			m_generator.silenceStop();
			for (size_t i = 0; i < previous.clockCount; ++i)
				midi.send(previous.clockSlots.at(i), m_generator.clock(), time, deviceRate);
		}
		m_generator.silence();
		// The render drives the ports that the settings have now.
		const Config& config = m_config.readBuffer();
		m_renderClockCount = config.clockCount;
		for (size_t i = 0; i < config.clockCount; ++i)
			m_renderClock.at(i) = config.clockSlots.at(i);
	}

	void SyncOutput::stopDestinations(MidiPorts& midi, HostTime time, double deviceRate) noexcept
	{
		if (!m_rendering)
			return; // no render drove them
		m_generator.silenceStop();
		for (size_t i = 0; i < m_renderClockCount; ++i)
			midi.send(m_renderClock.at(i), m_generator.clock(), time, deviceRate);
		m_renderClockCount = 0;
		m_rendering = false;
	}

	void SyncOutput::follow(const audio::MidiBuffer& timecode, const float* const* inputs, int inputChannels,
		double deviceRate, int64_t blockStart, uint32_t frames, uint32_t inputLatency, uint32_t latency,
		Transport& transport, double sampleRate, time::FrameRate rate, double startTime,
		const ArrangerPlan* plan) noexcept
	{
		const Config& config = m_config.readBuffer();
		if (config.follow != m_following)
		{
			m_follower.reset();
			m_following = config.follow;
		}
		if (config.follow == Source::Internal)
		{
			m_locked.store(-1, std::memory_order_release);
			return;
		}
		const ArrangerPlan* chain = plan != nullptr && plan->plays() ? plan : nullptr;
		time::Samples position = transport.positionNow();
		if (chain != nullptr) // along the chain; far from any timecode where that isn't defined, so that it moves
			position =
				arrangerChainTime(*chain, transport.arrangerNow(*chain), position).value_or(-time::g_maxPosition);
		const int input = m_ltcInput.load(std::memory_order_relaxed);
		const time::Samples to = config.follow == Source::Mtc
			? m_follower.follow(timecode, blockStart, frames, latency, transport.playingNow(), position, sampleRate,
				  rate, startTime, config.followOptions)
			: m_follower.followLtc(input >= 0 && input < inputChannels ? inputs[input] : nullptr, deviceRate,
				  blockStart, frames, inputLatency, latency, transport.playingNow(), position, sampleRate, rate,
				  startTime, config.followOptions);
		m_locked.store(m_follower.lockedCode(), std::memory_order_release);
		if (to == SyncFollower::g_locate)
			transport.locateAlong(
				m_follower.locateTarget(), chain); // a full frame while playback stands: the cursor goes there
		else if (to != SyncFollower::g_keep)
			transport.chaseAlong(to, chain);
	}

	bool SyncOutput::mmcMaster() const
	{
		return m_mmcActive && m_settings.at("sources").at("externalSync").get<bool>();
	}

	bool SyncOutput::mmcPlayWaits() const
	{
		return mmcMaster() && m_settings.at("sources").at("timecode") != "internal";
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

		// An MMC response (SysEx F0 7F <deviceId> 07 <fields...> F7) with the fields' bytes, each field with its
		// count where its code has one.
		audio::MidiMessage mmcResponseMessage(uint8_t deviceId, const std::vector<uint8_t>& fields) noexcept
		{
			audio::MidiMessage message;
			size_t at = 0;
			message.bytes[at++] = 0xF0;
			message.bytes[at++] = 0x7F;
			message.bytes[at++] = deviceId;
			message.bytes[at++] = 0x07;
			for (const uint8_t byte : fields)
			{
				if (at + 1 >= audio::MidiMessage::g_maxBytes)
					break;
				message.bytes[at++] = byte;
			}
			message.bytes[at++] = 0xF7;
			message.size = static_cast<uint8_t>(at);
			return message;
		}

		// A position in MMC's standard time code: hours with the frame count in bits 5-6, minutes, seconds, frames and
		// subframes, hundredths of a frame.
		std::array<uint8_t, 5> mmcTimecode(
			time::Samples position, double sampleRate, time::FrameRate rate, double startTime)
		{
			const time::FrameRate counted = countedRate(rate);
			const double seconds = startTime + (static_cast<double>(position) / sampleRate);
			const time::Timecode timecode = time::toTimecode(seconds, counted);
			const int subframe = static_cast<int>(
				std::llround((seconds - time::toSeconds(timecode, counted)) * counted.framesPerSecond * 100.0));
			return {static_cast<uint8_t>((timecode.hours % 24) | (mtcRateCode(counted) << 5)),
				static_cast<uint8_t>(timecode.minutes), static_cast<uint8_t>(timecode.seconds),
				static_cast<uint8_t>(timecode.frames), static_cast<uint8_t>(std::clamp(subframe, 0, 99))};
		}

		// The bit of a machine's track in MMC's standard track bitmap, whose bytes have 7 bits each.
		std::optional<size_t> machineTrackBit(const std::string& track, int tracks)
		{
			for (const auto& [name, bit] : g_machineExtraTracks)
				if (track == name)
					return bit;
			for (int number = 1; number <= tracks; ++number)
				if (track == std::to_string(number))
					return g_firstAudioBit + static_cast<size_t>(number) - 1;
			return std::nullopt;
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
		const auto [hours, minutes, seconds, frames, subframes] = mmcTimecode(position, sampleRate, rate, startTime);
		// Locate: 6 bytes follow, the sub-command 01 for a target point
		return mmcSend(mmcMessage(m_mmcDeviceId, {0x44, 0x06, 0x01, hours, minutes, seconds, frames, subframes}));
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

	void SyncOutput::applyMachineControl(CommandContext& context)
	{
		const auto message = context.parameters().at("message").get<std::vector<uint8_t>>();
		if (message.size() < 6 || message.front() != 0xF0 || message[1] != 0x7F || message.back() != 0xF7)
			return; // not machine control
		const uint8_t device = message[2];
		if (message[3] == 0x07)
		{
			if (device == m_mmcDeviceId || m_mmcDeviceId == 0x7F)
				applyMachineResponse(context, message);
			return;
		}
		const Json& settings = m_settings.at("machineControlInput");
		if (message[3] != 0x06 || !settings.at("active").get<bool>() ||
			(device != settings.at("deviceId").get<uint8_t>() && device != 0x7F))
			return; // for another machine
		// One message may carry several commands. Those from 40 to 77 have a count and that many bytes of data.
		for (size_t at = 4; at + 1 < message.size();)
		{
			const uint8_t command = message[at++];
			std::vector<uint8_t> data;
			if (command >= 0x40 && command < 0x78)
			{
				const size_t end = at + 1 + message[at];
				if (end >= message.size())
					return; // cut short
				data.assign(message.begin() + static_cast<std::ptrdiff_t>(at) + 1,
					message.begin() + static_cast<std::ptrdiff_t>(end));
				at = end;
			}
			applyMachineCommand(context, command, data);
		}
	}

	namespace
	{
		// Runs a command that machine control asks for. One that the engine refuses, such as a locked recording or a
		// start mode without its selection, is logged and otherwise left alone.
		void callForMachine(CommandContext& context, const char* name, const Json& parameters)
		{
			try
			{
				context.call(name, parameters);
			}
			catch (const CommandError& error)
			{
				logging::warning("The machine control command doesn't apply: {}", error.what());
			}
		}

		// Write and Masked Write of the Track Record Ready field: the record enable of the audio tracks.
		void applyTrackRecordReady(CommandContext& context, uint8_t command, const std::vector<uint8_t>& data)
		{
			// Write: 4F, a count and as many bytes of the track bitmap; the tracks of bytes left out are off. Masked
			// Write: 4F, the number of one byte of the bitmap, the mask of the bits that change, and their values.
			const bool masked = command == 0x41;
			if (data.size() < 2 || data[0] != 0x4F || (masked ? data.size() != 4 : data.size() < size_t{2} + data[1]))
				return;
			const Json project = context.call("project.get");
			std::map<uint64_t, bool> enabled;
			for (const Json& channel : project.at("channels"))
				enabled.emplace(channel.at("id").get<uint64_t>(), channel.at("recordEnable").get<bool>());
			size_t bit = g_firstAudioBit;
			for (const Json& track : project.at("tracks"))
			{
				if (track.at("type") != "audio")
					continue;
				const size_t byte = bit / 7;
				const unsigned flag = 1U << (bit % 7);
				++bit;
				if (masked && (byte != data[1] || (data[2] & flag) == 0))
					continue;
				unsigned bits = 0; // of a byte that a Write leaves out
				if (masked)
					bits = data[3];
				else if (byte < data[1])
					bits = data[2 + byte];
				const bool on = (bits & flag) != 0;
				const auto channel = track.at("channel").get<uint64_t>();
				if (const auto found = enabled.find(channel); found != enabled.end() && found->second != on)
					callForMachine(context, "channel.set",
						{{"channel", channel}, {"recordEnable", on}, {"linked", false}}); // the master names each track
			}
		}
	}

	void SyncOutput::applyMachineCommand(CommandContext& context, uint8_t command, const std::vector<uint8_t>& data)
	{
		switch (command)
		{
		case 0x01: // Stop
			callForMachine(context, "transport.stop", Json::object());
			break;
		case 0x02: // Play
		case 0x03: // Deferred Play
			callForMachine(context, "transport.play", Json::object());
			break;
		case 0x06: // Record Strobe: punch in — recording starts as transport.record does, playback too if it stood
			callForMachine(context, "transport.record", {{"record", true}});
			break;
		case 0x07: // Record Exit: punch out, playback goes on
			callForMachine(context, "transport.record", {{"record", false}});
			break;
		case 0x40: // Write
		case 0x41: // Masked Write
			applyTrackRecordReady(context, command, data);
			break;
		case 0x42: // Read: the fields of the response
		{
			const auto output = m_settings.at("machineControlInput").at("output").get<std::string>();
			if (output.empty())
				break;
			const Json transport = context.call("transport.get");
			const bool playing = transport.at("playing").get<bool>();
			const bool recording = transport.at("recording").get<bool>();
			std::vector<uint8_t> fields;
			bool answered = false;
			for (const uint8_t field : data)
			{
				if (field == 0x01) // Selected Time Code: hr mn sc fr sub
				{
					const auto position = transport.at("position").get<time::Samples>();
					const auto [hours, minutes, seconds, frames, subframes] =
						mmcTimecode(position, m_sampleRate, m_projectRate, m_startTime);
					fields.insert(fields.end(), {0x01, hours, minutes, seconds, frames, subframes});
					answered = true;
				}
				else if (field == 0x48) // Motion Control Tally: state, process and their successes
				{
					fields.insert(fields.end(),
						{0x48, 0x03, static_cast<uint8_t>(playing ? 0x02 : 0x01), 0x7F,
							static_cast<uint8_t>((1U << 4) | 1U)});
					answered = true;
				}
				else if (field == 0x4D) // Record Status: activity in bits 0-3
				{
					fields.insert(fields.end(), {0x4D, 0x01, static_cast<uint8_t>(recording ? 0x01 : 0x00)});
					answered = true;
				}
			}
			if (answered)
				m_midi->playOutput(output,
					mmcResponseMessage(m_settings.at("machineControlInput").at("deviceId").get<uint8_t>(), fields));
			break;
		}
		case 0x44: // Locate: 01 hr mn ss ff sub, the target point with its subframes in hundredths of a frame
		{
			if (data.size() != 6 || data[0] != 0x01)
				break;
			const int code = (data[1] >> 5) & 3; // the frame count in the hours byte's bits 5-6
			const time::FrameRate rate = SyncFollower::rateOf(code, m_projectRate);
			const time::Timecode timecode{false, data[1] & 0x1F, data[2], data[3], data[4]};
			const double seconds = time::toSeconds(timecode, rate) + (data[5] / (100.0 * rate.framesPerSecond));
			if (const int64_t position = std::llround((seconds - m_startTime) * m_sampleRate); position >= 0)
				callForMachine(context, "transport.locate", {{"position", position}});
			break;
		}
		default:
			break; // the others have no transport equivalent here
		}
	}

	void SyncOutput::clearMachineAnswer()
	{
		m_machineConnected = false;
		m_machineTimecode.clear();
		m_machineMotion.clear();
		m_machineRecording.reset();
	}

	void SyncOutput::applyMachineResponse(CommandContext& context, const std::vector<uint8_t>& message)
	{
		if (!m_machineOnline.load(std::memory_order_relaxed) || message.size() < 6)
			return;
		const Json before = machine();
		const size_t end = message.size() - 1; // the F7
		bool answered = false;
		for (size_t at = 4; at < end;)
		{
			const uint8_t field = message[at++];
			if (field >= 0x01 && field <= 0x1F) // a five-byte time code, 01 the Selected Time Code
			{
				if (at + 5 > end)
					break;
				if (field == 0x01)
				{
					const time::Timecode timecode{false, message[at] & 0x1F, message[at + 1] & 0x3F,
						message[at + 2] & 0x3F, message[at + 3] & 0x1F};
					m_machineTimecode =
						time::formatTimecode(timecode, SyncFollower::rateOf((message[at] >> 5) & 3, m_projectRate));
					answered = true;
				}
				at += 5;
			}
			else if (field >= 0x20 && field <= 0x3F) // a two-byte time code
			{
				if (at + 2 > end)
					break;
				at += 2;
			}
			else if (field >= 0x40 && field <= 0x77) // a counted field
			{
				if (at >= end)
					break;
				const size_t count = message[at++];
				if (at + count > end)
					break;
				if (field == 0x48 && count >= 3) // Motion Control Tally: state, process, successes
				{
					const char* motion = motionStateName(message[at]);
					m_machineMotion = motion != nullptr ? motion : "";
					answered = true;
				}
				else if (field == 0x4D && count >= 1) // Record Status: activity in bits 0-3, 1 recording
				{
					m_machineRecording = (message[at] & 0x0F) == 0x01;
					answered = true;
				}
				at += count;
			}
			else if (field >= 0x78) // no data
			{
			}
			else
			{
				break;
			}
		}
		if (!answered)
			return;
		m_machineConnected = true;
		m_machineAnswered = std::chrono::steady_clock::now();
		if (const Json now = machine(); now != before)
			context.emit("sync.machineChanged", now);
	}

	Json SyncOutput::machine() const
	{
		Json armed = Json::array();
		for (size_t bit = g_firstAudioBit; bit < m_machineArmed.size(); ++bit)
			if (m_machineArmed[bit])
				armed.push_back(std::to_string(bit - g_firstAudioBit + 1));
		for (const auto& [name, bit] : g_machineExtraTracks)
			if (m_machineArmed[bit])
				armed.push_back(name);
		return {{"online", m_machineOnline.load(std::memory_order_relaxed)}, {"connected", m_machineConnected},
			{"timecode", m_machineTimecode.empty() ? Json(nullptr) : Json(m_machineTimecode)},
			{"motion", m_machineMotion.empty() ? Json(nullptr) : Json(m_machineMotion)},
			{"recording", m_machineRecording.has_value() ? Json(*m_machineRecording) : Json(nullptr)},
			{"armed", std::move(armed)}};
	}

	void SyncOutput::sendToMachine(std::initializer_list<uint8_t> command)
	{
		sendToMachine(mmcMessage(m_mmcDeviceId, command));
	}

	void SyncOutput::sendToMachine(const audio::MidiMessage& message)
	{
		if (!mmcOutputConnected() || !m_midi->playOutput(m_mmcOutput, message))
			throw CommandError("the machine control output " +
				(m_mmcOutput.empty() ? std::string("(none named in machineControl.output)") : m_mmcOutput) +
				" is not connected");
	}

	audio::MidiMessage SyncOutput::trackRecordReady(uint8_t deviceId, const MachineTracks& armed, size_t tracks)
	{
		audio::MidiMessage message = mmcMessage(deviceId, {0x40, 0, 0x4F, 0});
		const size_t count = (g_firstAudioBit + tracks + 6) / 7;
		size_t at = message.size - size_t{1}; // over the F7
		message.bytes.at(at - 1) = static_cast<uint8_t>(count);
		message.bytes.at(at - 3) = static_cast<uint8_t>(count + 2);
		for (size_t byte = 0; byte < count; ++byte)
		{
			unsigned bits = 0;
			for (size_t bit = byte * 7; bit < std::min((byte + 1) * 7, armed.size()); ++bit)
				bits |= armed[bit] ? 1U << (bit % 7) : 0U;
			message.bytes.at(at++) = static_cast<uint8_t>(bits);
		}
		message.bytes.at(at++) = 0xF7;
		message.size = static_cast<uint8_t>(at);
		return message;
	}

	void SyncOutput::setMachine(CommandContext& context)
	{
		const Json& parameters = context.parameters();
		const int tracks = m_settings.at("machineControl").at("tracks").get<int>();
		MachineTracks armed;
		for (const Json& track : parameters.value("armed", Json::array()))
		{
			const auto bit = machineTrackBit(track.get<std::string>(), tracks);
			if (!bit)
				throw CommandError(track.get<std::string>() + " is no track of the machine: 1 to " +
					std::to_string(tracks) + ", A1, A2, TC or VD");
			armed.set(*bit);
		}
		const Json before = machine();
		if (parameters.contains("armed") && armed != m_machineArmed)
		{
			sendToMachine(trackRecordReady(m_mmcDeviceId, armed, static_cast<size_t>(tracks)));
			m_machineArmed = armed;
		}
		if (const bool online = parameters.value("online", m_machineOnline.load(std::memory_order_relaxed));
			online != m_machineOnline.load(std::memory_order_relaxed))
		{
			if (online) // the first poll, or why there can be none
				sendToMachine({0x42, 0x03, 0x01, 0x48, 0x4D});
			clearMachineAnswer();
			m_machineOnline.store(online, std::memory_order_relaxed);
		}
		if (const Json now = machine(); now != before)
			context.emit("sync.machineChanged", now);
	}

	void SyncOutput::registerMachineCommands()
	{
		const Json result = Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
			"online": {"type": "boolean"}, "connected": {"type": "boolean"}, "timecode": {"type": ["string", "null"]},
			"motion": {"type": ["string", "null"]}, "recording": {"type": ["boolean", "null"]},
			"armed": {"type": "array", "items": {"type": "string"}}},
			"required": ["online", "connected", "timecode", "motion", "recording", "armed"]})");
		m_engine->registerCommand(
			{"sync.machine", 1,
				"The external machine that the MMC Master Panel controls over the machine control output (sync.set "
				"machineControl, reference manual p. 1512): online, whether sync.machineCommand controls it; "
				"connected, whether it answers, with its timecode (null while it doesn't), its motion state (stop, "
				"play, fastForward, rewind, pause, eject, variablePlay, search, shuttle or step, null while it "
				"didn't answer with one) and recording, whether it records (null while it didn't answer with its "
				"Record Status); and armed, its tracks armed for recording with sync.setMachine.",
				CommandInfo{}.parameters, result, true},
			[this](CommandContext&) { return machine(); });
		m_engine->registerCommand(
			{"sync.setMachine", 1,
				"Sets what is given of the MMC Master Panel's machine (sync.machine) and emits sync.machineChanged if "
				"it changes. online: sync.machineCommand controls the machine, which is asked five times a second "
				"while the audio device runs for its timecode, motion state and record status (MMC Read, which it "
				"answers at machineControl.input). "
				"armed: all tracks of the machine that are armed for recording, 1 to machineControl.tracks, A1 and A2 "
				"(auxiliary tracks), TC (timecode) and VD (video); the machine gets them as MMC's Track Record Ready "
				"field. Both need the machine control output to be connected. Another output or device ID starts "
				"offline, with no tracks armed.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
					"online": {"type": "boolean"},
					"armed": {"type": "array", "items": {"type": "string"}, "maxItems": 68}}})"),
				result, false},
			[this](CommandContext& context)
			{
				setMachine(context);
				return machine();
			});
		m_engine->registerCommand(
			{"sync.machineCommand", 1,
				"Sends the MMC Master Panel's machine (sync.machine), which must be online, a transport command over "
				"the machine control output: play, stop, record (Record Strobe), rewind or fastForward. It moves the "
				"machine alone, not the project's transport, and also without MMC Master Active.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
					"command": {"type": "string", "enum": ["play", "stop", "record", "rewind", "fastForward"]}},
					"required": ["command"]})"),
				Json{{"type", "object"}}, false},
			[this](CommandContext& context)
			{
				if (!m_machineOnline.load(std::memory_order_relaxed))
					throw CommandError("the machine isn't online: set it online with sync.setMachine");
				static const std::map<std::string, uint8_t> commands{
					{"stop", 0x01}, {"play", 0x02}, {"fastForward", 0x04}, {"rewind", 0x05}, {"record", 0x06}};
				sendToMachine({commands.at(context.parameters().at("command").get<std::string>())});
				return Json::object();
			});
		m_engine->registerCommand({"sync.pollMachine", 1,
									  "Asks the MMC Master Panel's machine for its timecode, motion state and record "
									  "status while it is online, and "
									  "announces with sync.machineChanged when it no longer answers. The engine runs "
									  "it on its own.",
									  CommandInfo{}.parameters, Json{{"type", "object"}}, false},
			[this](CommandContext& context)
			{
				context.leaveOutOfLog();
				if (!m_machineOnline.load(std::memory_order_relaxed))
					return Json::object();
				const Json before = machine();
				if (std::chrono::steady_clock::now() - m_machineAnswered >= g_machineTimeout)
					clearMachineAnswer();
				if (mmcOutputConnected())
				{
					sendToMachine({0x42, 0x03, 0x01, 0x48, 0x4D}); // Read timecode, motion tally and record status
				}
				else // its port is gone
				{
					clearMachineAnswer();
					m_machineOnline.store(false, std::memory_order_relaxed);
				}
				if (const Json now = machine(); now != before)
					context.emit("sync.machineChanged", now);
				return Json::object();
			});
	}
}
