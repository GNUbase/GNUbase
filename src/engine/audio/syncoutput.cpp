// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/syncoutput.h"

#include "engine/audio/arranger.h"
#include "engine/audio/midiports.h"
#include "engine/audio/transport.h"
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

	void SyncGenerator::stop() noexcept
	{
		m_clock.clear();
		m_mtc.clear();
		if (m_clockRunning)
			add(m_clock, 0, 0xFC); // Stop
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
			stop();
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
		m_settings = {{"midiClock", {{"ports", Json::array()}, {"alwaysSendStart", false}, {"sendInStop", false}}},
			{"mtc", {{"ports", Json::array()}}},
			{"sources",
				{{"externalSync", false}, {"timecode", "internal"}, {"mtcInput", "all"}, {"lockFrames", 2},
					{"dropOutFrames", 10}, {"inhibitRestart", 0}, {"detectFrameRateChanges", false}}}};
		Json result = settingsSchema();
		result["required"] = {"midiClock", "mtc", "sources"};
		engine.registerCommand(
			{"sync.get", 1, "The project synchronization setup's destinations and sources (see sync.set).",
				CommandInfo{}.parameters, result, true},
			[this](CommandContext&) { return m_settings; });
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
				"24, 29.97 as 30) from the project setup's start time on; after a start or jump they begin with a "
				"full timecode. Up to 16 ports each, each once; a change while playing sends Stop to the clock ports "
				"and starts afresh. sources: with externalSync on and timecode mtc, playback follows the MIDI "
				"timecode (quarter frames) that comes in at mtcInput (an input key, backend/in/id, or all for all MIDI "
				"inputs): after lockFrames frames of it in a row it plays from where the timecode is, at the project "
				"setup's start time and frame rate, follows its jumps and a drift of more than a frame, and stops "
				"after dropOutFrames frames without it; after a stop it ignores the timecode for inhibitRestart ms. "
				"With detectFrameRateChanges a change of the timecode's frame count stops playback too. The speed "
				"comes from the audio clock. The settings last while the engine runs.",
				settingsSchema(), result, false},
			[this, &midi](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				for (const char* kind : {"midiClock", "mtc"})
				{
					if (!parameters.contains(kind) || !parameters.at(kind).contains("ports"))
						continue;
					const Json& ports = parameters.at(kind).at("ports");
					for (auto port = ports.begin(); port != ports.end(); ++port)
						if (std::find(ports.begin(), port, *port) != port)
							throw CommandError(port->get<std::string>() + " is listed twice in " + kind + ".ports");
				}
				for (const char* kind : {"midiClock", "mtc", "sources"})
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
				const Json& sources = m_settings.at("sources");
				config.follow = sources.at("externalSync").get<bool>() && sources.at("timecode") == "mtc";
				config.followOptions.lockFrames = sources.at("lockFrames").get<int>();
				config.followOptions.dropOutFrames = sources.at("dropOutFrames").get<int>();
				config.followOptions.inhibitRestartMs = sources.at("inhibitRestart").get<int>();
				config.followOptions.detectRateChanges = sources.at("detectFrameRateChanges").get<bool>();
				if (config.follow)
				{
					const auto input = sources.at("mtcInput").get<std::string>();
					midi.followTimecode(input == "all" ? std::string() : input);
				}
				m_config.publish();
				context.emit("sync.changed", m_settings);
				return m_settings;
			});
	}

	void SyncOutput::process(const graph::TransportBlock& transport, uint32_t frames, const time::TempoMap& tempo,
		double sampleRate, time::FrameRate rate, double startTime, MidiPorts& midi, HostTime time,
		double deviceRate) noexcept
	{
		const Config previous = m_config.readBuffer();
		if (m_config.update())
		{
			// New settings: Stop to the ports that had the clock, and the ports that have it now start afresh.
			m_generator.stop();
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
			return;
		const ArrangerPlan* chain = plan != nullptr && plan->plays() ? plan : nullptr;
		time::Samples position = transport.positionNow();
		if (chain != nullptr) // along the chain; far from any timecode where that isn't defined, so that it moves
			position =
				arrangerChainTime(*chain, transport.arrangerNow(*chain), position).value_or(-time::g_maxPosition);
		const time::Samples to = m_follower.follow(timecode, blockStart, frames, latency, transport.playingNow(),
			position, sampleRate, rate, startTime, config.followOptions);
		if (to == SyncFollower::g_keep)
			return;
		if (chain == nullptr || to < 0)
		{
			transport.chase(to);
			return;
		}
		const ArrangerPlace place = arrangerAtChainTime(*chain, to);
		ArrangerState state;
		state.step = place.step;
		state.repeat = place.repeat;
		transport.chase(place.position, arrangerIdentity(*chain, state), chain->generation);
	}
}
