// SPDX-License-Identifier: GPL-3.0-or-later
// The meters' commands (#111, docs/features/metering.md): meter.get reads the channels' level meters, the main
// mix's master meter and the loudness meter, which the audio thread publishes; meter.reset starts their maxima and
// the loudness measurement over, or one of them. readMeters reads them all once a frame for the UI
// (Engine::readMeters).
#include "engine/analysis/analysis.h"
#include "engine/audio/audioengine.h"
#include "engine/engine.h"

#include <algorithm>
#include <array>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		Json decibels(double level)
		{
			const std::optional<double> db = analysis::decibels(level);
			return db ? Json(*db) : Json(nullptr);
		}

		// The values of a meter's channels in dBFS, null for silence.
		Json decibels(const std::array<float, g_maxMeterChannels>& levels, int channels)
		{
			Json result = Json::array();
			for (size_t c = 0; c < static_cast<size_t>(channels); ++c)
				result.push_back(decibels(levels[c]));
			return result;
		}

		Json loudness(const std::optional<double>& value)
		{
			return value ? Json(*value) : Json(nullptr);
		}

		Json levels(const LevelReading& reading)
		{
			return {{"peak", decibels(reading.peak, reading.channels)},
				{"rms", decibels(reading.rms, reading.channels)},
				{"peakMax", decibels(reading.peakMax, reading.channels)},
				{"rmsMax", decibels(reading.rmsMax, reading.channels)}};
		}

		// The gain reduction of a channel's strip modules in dB, null for those that are off.
		Json gainReduction(const ReductionReading& reading)
		{
			const auto module = [&reading](StripModule index)
			{ return reading.at(index) ? Json(*reading.at(index)) : Json(nullptr); };
			return {{"gate", module(GateModule)}, {"compressor", module(CompressorModule)},
				{"limiter", module(LimiterModule)}, {"tools", module(ToolsModule)},
				{"saturation", module(SaturationModule)}};
		}

		// The noise gate's state LED (reference manual p. 482), null while the gate is off.
		Json gateState(const ReductionReading& reading)
		{
			constexpr std::array<const char*, 3> names = {"open", "between", "closed"}; // dsp::Gate::State
			const std::optional<float>& state = reading.at(GateStateReading);
			return state ? Json(names.at(static_cast<size_t>(*state))) : Json(nullptr);
		}

		Json meterSchema()
		{
			return Json::parse(
				R"({"type": "object", "required": ["channels", "main", "loudness", "controlRoom"], "properties": {
				"channels": {"type": "array", "items": {"type": "object",
					"required": ["channel", "peak", "rms", "peakMax", "rmsMax", "midiActivity", "gainReduction",
						"gateState"],
					"properties": {"gainReduction": {"type": "object", "required": ["gate", "compressor", "limiter",
						"tools", "saturation"]}, "gateState": {"enum": ["open", "between", "closed", null]}}}},
				"main": {"type": "object", "required": ["peak", "rms", "peakMax", "rmsMax", "truePeak",
					"truePeakMax", "truePeakHold"]},
				"loudness": {"type": "object", "required": ["momentary", "shortTerm", "momentaryMax",
					"shortTermMax", "integrated", "range", "seconds"]},
				"controlRoom": {"type": ["object", "null"], "required": ["channel", "sources"], "properties": {
					"channel": {"type": "object", "required": ["peak", "rms", "peakMax", "rmsMax"]},
					"sources": {"type": "array", "items": {"type": "object", "required": ["source", "peak"],
						"properties": {"source": {"type": "string"}, "peak": {"type": ["number", "null"]}}}}}}}})");
		}
	}

	void keepMaxima(LevelReading& reading, const LevelReading& other)
	{
		reading.channels = std::max(reading.channels, other.channels);
		for (size_t c = 0; c < reading.peakMax.size(); ++c)
		{
			reading.peakMax[c] = std::max(reading.peakMax[c], other.peakMax[c]);
			reading.rmsMax[c] = std::max(reading.rmsMax[c], other.rmsMax[c]);
		}
	}

	void AudioEngine::readMeters(MeterFrame& frame)
	{
		frame.levels.resize(frame.channels.size());
		frame.midi.assign(frame.channels.size(), 0);
		frame.reductions.assign(frame.channels.size(), ReductionReading{});
		{
			const std::scoped_lock lock(m_channelStatesMutex);
			for (size_t i = 0; i < frame.channels.size(); ++i)
			{
				// A channel listed twice reads once: reading takes its held peak.
				const auto first = std::find(frame.channels.begin(), frame.channels.end(), frame.channels[i]);
				if (const auto index = static_cast<size_t>(first - frame.channels.begin()); index < i)
				{
					frame.levels[i] = frame.levels[index];
					frame.midi[i] = frame.midi[index];
					frame.reductions[i] = frame.reductions[index];
					continue;
				}
				const auto state = m_channelStates.find(frame.channels[i]);
				if (state == m_channelStates.end())
				{
					frame.levels[i] = LevelReading{};
					continue;
				}
				frame.levels[i] = state->second->meter.readFrame();
				frame.reductions[i] = state->second->sections.reductions().readFrame();
				frame.midi[i] = state->second->midiActivity.load(std::memory_order_relaxed) ? 1 : 0;
			}
		}
		frame.main = m_mainMeter.readFrame();
		frame.loudness = m_loudness.readFrame();

		const std::scoped_lock lock(m_exportMeters.mutex);
		if (m_exportMeters.renderer != nullptr)
		{
			MeterFrame& exported = m_exportMeters.frame;
			exported.channels = frame.channels;
			m_exportMeters.renderer->readMeters(exported);
			for (size_t i = 0; i < frame.channels.size(); ++i)
				if (exported.levels[i].channels > 0)
				{
					frame.levels[i] = exported.levels[i];
					frame.midi[i] = exported.midi[i];
					frame.reductions[i] = exported.reductions[i];
				}
			if (m_exportMeters.main)
			{
				frame.main = exported.main;
				frame.loudness = exported.loudness;
			}
		}
		for (size_t i = 0; i < frame.channels.size(); ++i)
			if (const auto kept = m_exportMeters.maxima.find(frame.channels[i]); kept != m_exportMeters.maxima.end())
				keepMaxima(frame.levels[i], kept->second);
		keepMaxima(frame.main, m_exportMeters.mainMaxima);
		for (size_t c = 0; c < m_exportMeters.truePeakHold.size(); ++c)
			frame.loudness.truePeakHold[c] = std::max(frame.loudness.truePeakHold[c], m_exportMeters.truePeakHold[c]);
	}

	void AudioEngine::resetExportMaximaOnStart()
	{
		if (!m_meterResetOnStart.load(std::memory_order_relaxed))
			return;
		const std::scoped_lock lock(m_exportMeters.mutex);
		m_exportMeters.mainMaxima = {};
		m_exportMeters.truePeakHold = {};
	}

	void AudioEngine::registerMeterCommands(Engine& engine)
	{
		engine.registerCommand(
			{"meter.get", 1,
				"The meters, as the audio thread measured them last while the device ran. channels: each channel's "
				"level where the user setting meter.position says (all channels, or those given): by default its "
				"output after its fader, panner and muting, per audio channel of the output; postFader after the fader "
				"and muting without the panner, and input after the pre section, its input gain and low and high cut, "
				"per audio channel of the channel; a MIDI channel's one value is the velocity of the loudest note that "
				"sounds, 127 as 0 dBFS. A VCA channel's level is the sum of the outputs of the channels it controls, "
				"after their faders, panners and muting whatever meter.position says, in the main mix's format. An "
				"input or output bus's level (an input or output channel's, listed after the channels) is per audio "
				"channel of the bus and follows meter.position too: input after its pre section, its input gain and "
				"low and high cut, postFader after its fader and postPanner its output, after its post-fader inserts "
				"too. Each has peak (the "
				"largest sample of the last 100 ms) and rms (averaged over the last 300 ms) in dBFS, and their maxima "
				"peakMax and rmsMax since meter.reset, also while the transport stands; null "
				"for silence, empty lists for VCA channels without audio channels and channels that haven't played "
				"yet. midiActivity: whether a note-on or controller message reached the channel, an instrument's from "
				"its "
				"track's input and parts or from the MIDI tracks routed to it, within the last 100 ms of the audio it "
				"processed (the instrument rack's Input Options light and the instrument panel's Event Received "
				"indicator); false for other channels and busses. gainReduction: by how many dB the strip's gate, "
				"compressor (without its makeup gain) and limiter or maximizer, its de-esser (tools, null for the "
				"envelope shaper) and the curve of its saturation reduced the level at most in the last 100 ms, 0 when "
				"they pass it unchanged, null for a module that is off; also an input or output bus's. gateState: "
				"open, "
				"closed or between, the most closed that the strip's gate was in the last 100 ms, null while it is "
				"off. main: the same "
				"for the main mix's first 8 device "
				"outputs, with rms averaged over the user "
				"setting meter.rmsResolution and 3 dB higher with meter.rmsAes17, plus the master meter's truePeak, "
				"truePeakMax and truePeakHold (4x oversampled, dBTP): truePeakHold is the largest true peak since "
				"meter.reset with \"main\" or without meters, also while the transport stands, as peakMax; truePeakMax "
				"the loudness meter's, which meter.reset with \"loudness\" or without meters clears. loudness: the "
				"main mix's loudness per EBU R 128 in LUFS: momentary (400 ms), shortTerm (3 s), their maxima, "
				"integrated (gated) and range (LU), and seconds measured; they change every 100 ms. truePeakMax, the "
				"loudness maxima, integrated, range and seconds only count while the transport "
				"plays, with blocks from where playback started, and go on across audio.reset at the same sample "
				"rate; null until there is a value. The user setting meter.resetOnStart starts the loudness meter "
				"and the main mix's maxima over when playback starts; with meter.measureLoudness off playback "
				"measures nothing, and with meter.holdOnStop off the measurement starts over when playback stops. "
				"While a mixdown with updateDisplay or realTime renders, the channels it plays, and the main mix if it "
				"plays it, have the mixdown's levels and gain reduction; peakMax, rmsMax and truePeakHold keep its "
				"maxima afterwards. "
				"controlRoom: the control room's own meters while it is enabled (null otherwise): channel is the "
				"signal meter of the control room channel, the same for its output in the main mix's format, and "
				"sources lists each of its sources by name (mix, cue1 to cue8, external1 to external6) with its "
				"signal indicator, peak in dBFS over the last 100 ms, null for silence. meter.reset with "
				"\"controlRoom\" starts them over.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
					"channels": {"type": "array", "items": {"type": "integer"}}}})"),
				meterSchema(), true},
			[this](CommandContext& context)
			{
				// The channels asked for, in that order, or every channel of the project.
				std::vector<ObjectId> wanted;
				if (const auto given = context.parameters().find("channels"); given != context.parameters().end())
				{
					wanted = given->get<std::vector<ObjectId>>();
					// The project's channels, not the meters: only a graph build drops a deleted channel's meter,
					// and while no device runs there is none.
					const std::vector<RenderChannel>& known = m_snapshots.latest().channels;
					const std::vector<RenderVca>& vcas = m_snapshots.latest().vcas;
					const std::vector<RenderBus>& busses = m_snapshots.latest().busses;
					for (const ObjectId id : wanted)
						if (std::none_of(known.begin(), known.end(),
								[id](const RenderChannel& channel) { return channel.id == id; }) &&
							std::none_of(
								vcas.begin(), vcas.end(), [id](const RenderVca& vca) { return vca.id == id; }) &&
							std::none_of(
								busses.begin(), busses.end(), [id](const RenderBus& bus) { return bus.id == id; }))
							throw CommandError("no channel " + std::to_string(id));
				}
				else
				{
					for (const RenderChannel& channel : m_snapshots.latest().channels)
						wanted.push_back(channel.id);
					for (const RenderVca& vca : m_snapshots.latest().vcas)
						wanted.push_back(vca.id);
					for (const RenderBus& bus : m_snapshots.latest().busses)
						wanted.push_back(bus.id);
				}
				const std::scoped_lock lock(m_exportMeters.mutex);
				// The live channel, and in its place an export's, if that has measured it.
				const auto read =
					[](AudioEngine& engine, ObjectId id, LevelReading& level, bool& midi, ReductionReading& reductions)
				{
					const std::scoped_lock states(engine.m_channelStatesMutex);
					const auto state = engine.m_channelStates.find(id);
					if (state == engine.m_channelStates.end())
						return;
					const LevelReading reading = state->second->meter.read();
					if (reading.channels == 0 && level.channels > 0)
						return;
					level = reading;
					midi = state->second->midiActivity.load(std::memory_order_relaxed);
					reductions = state->second->sections.reductions().read();
				};
				Json channels = Json::array();
				for (const ObjectId id : wanted)
				{
					LevelReading level;
					bool midi = false;
					ReductionReading reductions;
					read(*this, id, level, midi, reductions);
					if (m_exportMeters.renderer != nullptr)
						read(*m_exportMeters.renderer, id, level, midi, reductions);
					if (const auto kept = m_exportMeters.maxima.find(id); kept != m_exportMeters.maxima.end())
						keepMaxima(level, kept->second);
					Json reading = levels(level);
					reading["channel"] = id;
					reading["midiActivity"] = midi;
					reading["gainReduction"] = gainReduction(reductions);
					reading["gateState"] = gateState(reductions);
					channels.push_back(std::move(reading));
				}
				const AudioEngine& mixed =
					m_exportMeters.renderer != nullptr && m_exportMeters.main ? *m_exportMeters.renderer : *this;
				LoudnessReading measured = mixed.m_loudness.read();
				for (size_t c = 0; c < measured.truePeakHold.size(); ++c)
					measured.truePeakHold[c] = std::max(measured.truePeakHold[c], m_exportMeters.truePeakHold[c]);
				LevelReading mainLevel = mixed.m_mainMeter.read();
				keepMaxima(mainLevel, m_exportMeters.mainMaxima);
				Json main = levels(mainLevel);
				main["truePeak"] = decibels(measured.truePeak, measured.channels);
				main["truePeakMax"] = decibels(measured.truePeakMax, measured.channels);
				main["truePeakHold"] = decibels(measured.truePeakHold, measured.channels);
				return Json{{"channels", std::move(channels)}, {"main", std::move(main)},
					{"loudness",
						{{"momentary", loudness(measured.momentary)}, {"shortTerm", loudness(measured.shortTerm)},
							{"momentaryMax", loudness(measured.momentaryMax)},
							{"shortTermMax", loudness(measured.shortTermMax)},
							{"integrated", loudness(measured.integrated)}, {"range", loudness(measured.range)},
							{"seconds", measured.seconds}}},
					{"controlRoom", m_controlRoom.meters()}};
			});
		engine.registerCommand(
			{"meter.reset", 1,
				"Resets the meters' maxima (peakMax, rmsMax, truePeakMax, momentaryMax, shortTermMax) and starts the "
				"loudness measurement over (integrated, range, seconds); see meter.get. meters chooses what: \"main\" "
				"only the main mix's peakMax, rmsMax and truePeakHold (the master meter's reset), \"loudness\" only "
				"the loudness meter's values, truePeakMax included (its Reset Loudness), \"mainRmsMax\" only the main "
				"mix's rmsMax (a Ctrl-click on RMS Max.), \"mainTruePeakHold\" only its truePeakHold (on Peak Max.), "
				"\"channels\" only every channel's and bus's peakMax and rmsMax (a click on a channel's peak level); "
				"\"controlRoom\" only the control room's signal meter's maxima and its sources' indicators. left out, "
				"everything, every channel's maxima included. Announces meter.reset with the meters given.",
				Json::parse(R"({"type": "object", "additionalProperties": false,
					"properties": {"meters": {"type": "string",
						"enum": ["main", "loudness", "mainRmsMax", "mainTruePeakHold", "channels", "controlRoom"]}}})"),
				Json::parse(R"({"type": "object"})"), false},
			[this](CommandContext& context)
			{
				const std::string meters = context.parameters().value("meters", std::string());
				const bool all = meters.empty();
				const std::scoped_lock lock(m_exportMeters.mutex);
				for (AudioEngine* engine : {this, m_exportMeters.renderer})
				{
					if (engine == nullptr)
						continue;
					const std::scoped_lock states(engine->m_channelStatesMutex);
					if (all || meters == "channels")
						for (const auto& [id, state] : engine->m_channelStates)
							state->meter.reset();
					if (all || meters == "controlRoom")
						m_controlRoom.resetMeters();
					if (all || meters == "main")
						engine->m_mainMeter.reset();
					if (meters == "mainRmsMax")
						engine->m_mainMeter.resetRms();
					if (all || meters == "main" || meters == "mainTruePeakHold")
						engine->m_loudness.resetTruePeakHold();
					if (all || meters == "loudness")
						engine->m_loudness.reset();
				}
				if (all || meters == "channels")
					for (auto& [id, kept] : m_exportMeters.maxima)
						kept = {};
				if (all || meters == "main")
					m_exportMeters.mainMaxima = {};
				if (meters == "mainRmsMax")
					m_exportMeters.mainMaxima.rmsMax = {};
				if (all || meters == "main" || meters == "mainTruePeakHold")
					m_exportMeters.truePeakHold = {};
				context.emit("meter.reset", meters.empty() ? Json::object() : Json{{"meters", meters}});
				return Json::object();
			});
	}
}
