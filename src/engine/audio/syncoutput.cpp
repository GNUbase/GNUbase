// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/syncoutput.h"

#include "engine/audio/midiports.h"
#include "engine/engine.h"

#include <algorithm>
#include <cmath>
#include <string>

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

		Json portsSchema()
		{
			return {{"type", "array"}, {"items", {{"type", "string"}}},
				{"maxItems", static_cast<int>(SyncOutput::g_maxPorts)}};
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
								{"properties", {{"ports", portsSchema()}}}}}}}};
		}
	}

	SyncGenerator::SyncGenerator() : m_clock(g_capacity), m_mtc(g_capacity)
	{
	}

	void SyncGenerator::reset() noexcept
	{
		m_clockRunning = false;
		m_mtcRunning = false;
		m_stopPhase = 0.0;
	}

	void SyncGenerator::process(const graph::TransportBlock& transport, uint32_t frames, const time::TempoMap& tempo,
		double sampleRate, time::FrameRate rate, double startTime, const SyncOptions& options) noexcept
	{
		m_clock.clear();
		m_mtc.clear();
		if (!transport.playing)
		{
			if (m_clockRunning)
				add(m_clock, 0, 0xFC); // Stop
			m_clockRunning = false;
			m_mtcRunning = false;
			if (!options.clockInStop)
			{
				m_stopPhase = 0.0;
				return;
			}
			const double interval = sampleRate * 60.0 / (std::max(transport.tempo, time::g_minBpm) * 24.0);
			for (; m_stopPhase < frames; m_stopPhase += interval)
				add(m_clock, static_cast<uint32_t>(m_stopPhase), 0xF8);
			m_stopPhase -= frames;
			return;
		}
		m_stopPhase = 0.0;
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
		if (!m_clockRunning || begin != m_clockNext)
		{
			if (m_clockRunning)
				add(m_clock, segment.offset, 0xFC);
			const time::Ticks at = std::max<time::Ticks>(tempo.toTicks(begin, sampleRate), 0);
			const int64_t sixteenth = (at + g_sixteenth - 1) / g_sixteenth;
			const int64_t pointer = std::min<int64_t>(sixteenth, 0x3FFF);
			add(m_clock, segment.offset, 0xF2, 3, static_cast<uint8_t>(pointer & 0x7F),
				static_cast<uint8_t>(pointer >> 7));
			add(m_clock, segment.offset, sixteenth == 0 || options.alwaysSendStart ? 0xFA : 0xFB);
			m_clockTick = sixteenth * 6;
			m_clockRunning = true;
		}
		for (;; ++m_clockTick)
		{
			const time::Samples at = tempo.toSamples(m_clockTick * g_clockTicks, sampleRate);
			if (at >= end)
				break;
			add(m_clock, segment.offset + static_cast<uint32_t>(std::max<int64_t>(at - begin, 0)), 0xF8);
		}
		m_clockNext = end;
	}

	void SyncGenerator::playMtc(
		const graph::TransportSegment& segment, double sampleRate, time::FrameRate rate, double startTime) noexcept
	{
		// MTC counts 24, 25 or 30 frames: 50 and 60 fps send every other frame.
		const int fps = rate.framesPerSecond > 30 ? rate.framesPerSecond / 2 : rate.framesPerSecond;
		const time::FrameRate counted{fps, rate.pullDown, rate.dropFrame};
		int code = 3; // 30 fps
		if (fps == 24)
			code = 0;
		else if (fps == 25)
			code = 1;
		else if (rate.dropFrame)
			code = 2;
		const double perSecond = fps * 4.0 * 1000.0 / (rate.pullDown ? 1001.0 : 1000.0); // quarter frames
		const int64_t begin = segment.position;
		const int64_t end = begin + segment.frames;
		if (!m_mtcRunning || begin != m_mtcNext)
		{
			const double first =
				std::ceil(((startTime + (static_cast<double>(begin) / sampleRate)) * perSecond) - 1e-6);
			const auto quarter = std::max<int64_t>(static_cast<int64_t>(first), 0);
			m_quarterFrame = (quarter + 7) / 8 * 8; // a full timecode begins
			m_mtcRunning = true;
		}
		for (;; ++m_quarterFrame)
		{
			const int64_t at =
				std::llround(((static_cast<double>(m_quarterFrame) / perSecond) - startTime) * sampleRate);
			if (at >= end)
				break;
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
		m_settings = {{"midiClock", {{"ports", Json::array()}, {"alwaysSendStart", false}, {"sendInStop", false}}},
			{"mtc", {{"ports", Json::array()}}}};
		Json result = settingsSchema();
		result["required"] = {"midiClock", "mtc"};
		engine.registerCommand({"sync.get", 1, "The project synchronization setup's destinations (see sync.set).",
								   CommandInfo{}.parameters, result, true},
			[this](CommandContext&) { return m_settings; });
		engine.registerCommand(
			{"sync.set", 1,
				"Changes the given settings of the project synchronization setup's destinations (reference manual "
				"pp. 1507-1511) and keeps the rest; emits sync.changed with all of them. midiClock: ports, the MIDI "
				"output ports that get MIDI clock (keys, backend/out/id, as channel.set midiPort takes them); where "
				"playback starts or jumps they get Stop if the clock ran, the Song Position Pointer of the next "
				"sixteenth and Continue, or Start from the project start or with alwaysSendStart, then 24 clocks per "
				"quarter note that follow the tempo, and Stop where playback stops; sendInStop: the clock goes on at "
				"the cursor's tempo while the transport stands. mtc: ports, the ports that get MIDI timecode as "
				"quarter frames while playing, at the project's frame rate (50 and 60 fps as 25 and 30, 23.976 as "
				"24, 29.97 as 30) from the project setup's start time on; after a start or jump they begin with a "
				"full timecode. Up to 16 ports each. The settings last while the engine runs.",
				settingsSchema(), result, false},
			[this, &midi](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				for (const char* kind : {"midiClock", "mtc"})
					if (parameters.contains(kind))
						for (const auto& [key, value] : parameters.at(kind).items())
							m_settings[kind][key] = value;
				Config& config = m_config.writeBuffer();
				config = Config{};
				for (const Json& port : m_settings.at("midiClock").at("ports"))
					config.clockSlots.at(config.clockCount++) = midi.outputSlot(port.get<std::string>());
				for (const Json& port : m_settings.at("mtc").at("ports"))
					config.mtcSlots.at(config.mtcCount++) = midi.outputSlot(port.get<std::string>());
				config.options.alwaysSendStart = m_settings.at("midiClock").at("alwaysSendStart").get<bool>();
				config.options.clockInStop = m_settings.at("midiClock").at("sendInStop").get<bool>();
				m_config.publish();
				context.emit("sync.changed", m_settings);
				return m_settings;
			});
	}

	void SyncOutput::process(const graph::TransportBlock& transport, uint32_t frames, const time::TempoMap& tempo,
		double sampleRate, time::FrameRate rate, double startTime, MidiPorts& midi, HostTime time,
		double deviceRate) noexcept
	{
		m_config.update();
		const Config& config = m_config.readBuffer();
		if (config.clockCount == 0 && config.mtcCount == 0)
		{
			m_generator.reset(); // a port that comes starts afresh
			return;
		}
		m_generator.process(transport, frames, tempo, sampleRate, rate, startTime, config.options);
		for (size_t i = 0; i < config.clockCount; ++i)
			midi.send(config.clockSlots.at(i), m_generator.clock(), time, deviceRate);
		for (size_t i = 0; i < config.mtcCount; ++i)
			midi.send(config.mtcSlots.at(i), m_generator.mtc(), time, deviceRate);
	}
}
