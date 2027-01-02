// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/processors/builtinplugin.h"
#include "engine/dsp/dsp.h"
#include "engine/plugins/effectevents.h"
#include "engine/plugins/pluginslot.h"
#include "engine/processors/midieffects.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>

namespace gnubase::engine::processors
{
	namespace
	{
		bool isMidiEffect(const BuiltinInfo& info)
		{
			return findMidiEffect(info.id) == &info;
		}

		plugin::Descriptor describe(const BuiltinInfo& info)
		{
			plugin::Descriptor descriptor;
			descriptor.id = "builtin:" + info.id;
			descriptor.format = "builtin";
			descriptor.formatId = info.id;
			descriptor.name = info.name;
			descriptor.vendor = "GNUbase";
			descriptor.version = GNUBASE_VERSION;
			if (isMidiEffect(info))
				descriptor.features = {"note-effect"};
			else
				descriptor.features = {info.instrument ? "instrument" : "audio-effect"};
			return descriptor;
		}

		plugin::ChannelLayout layoutOf(uint32_t channels)
		{
			switch (channels)
			{
			case 1:
				return plugin::ChannelLayout::Mono;
			case 2:
				return plugin::ChannelLayout::Stereo;
			default:
				return plugin::ChannelLayout::Other; // more channels, in no particular order
			}
		}
	}

	BuiltinPlugin::BuiltinPlugin(const BuiltinInfo& info, plugin::Host& host, uint32_t channels)
		: m_info(info), m_host(host), m_noteEffect(isMidiEffect(info)), m_channels(channels),
		  m_descriptor(describe(info)), m_values(info.parameters.size()), m_pending(info.parameters.size())
	{
	}

	bool BuiltinPlugin::init()
	{
		if (m_noteEffect)
			m_processor = createMidiEffect(m_info.id);
		else
			m_processor = createBuiltin(m_info.id);
		m_tempoMap = plugin::extension<HostTempoMap>(m_host);
		for (size_t i = 0; i < m_info.parameters.size(); ++i)
		{
			m_values[i] = m_info.parameters[i].defaultValue;
			m_pending[i] = false;
		}
		return true;
	}

	bool BuiltinPlugin::activate(double sampleRate, uint32_t /*minFrames*/, uint32_t maxFrames)
	{
		if (!m_processor)
			return false;
		m_processor->prepareFor(sampleRate, maxFrames);
		m_maxFrames = maxFrames;
		m_segments.resize(g_maxTransportSegments);
		// Values set while inactive reach the processor with the first block.
		for (std::atomic<bool>& pending : m_pending)
			pending = true;
		return true;
	}

	void BuiltinPlugin::reset() noexcept
	{
		if (m_processor)
			(*m_processor).reset();
	}

	plugin::ProcessStatus BuiltinPlugin::process(const plugin::Process& process) noexcept
	{
		if (m_noteEffect)
			return processNotes(process);
		const uint32_t mainInputs = mainInputCount();
		const uint32_t inputs = mainInputs + m_info.sideChainInputs;
		if (!m_processor || process.audioInputCount != inputs || process.audioOutputCount != 1 ||
			process.audioOutputs[0].channelCount != m_channels ||
			(mainInputs == 1 && process.audioInputs[0].channelCount != m_channels) || process.transportCount == 0 ||
			process.frames > m_maxFrames)
			return plugin::ProcessStatus::Error;
		for (uint32_t i = mainInputs; i < inputs; ++i)
			if (process.audioInputs[i].channelCount != m_channels)
				return plugin::ProcessStatus::Error;

		// graph::Processor processes in place, in the plugin's output.
		const plugin::AudioBuffer& out = process.audioOutputs[0];
		for (uint32_t c = 0; c < m_channels; ++c)
		{
			if (mainInputs == 1)
				std::memcpy(out.channels[c], process.audioInputs[0].channels[c], process.frames * sizeof(float));
			else
				std::fill(out.channels[c], out.channels[c] + process.frames, 0.0f);
		}

		m_events.clear();
		m_eventsOut.clear();
		applyPending();
		for (const plugin::Event& event : process.eventsIn)
			translate(event);

		// Side-chain audio goes to the processor for each input the host switched on; the others stay empty, so a
		// processor that detects a side-chain follows its main input when the side-chain is off.
		std::array<graph::AudioBus, g_maxSideChainInputs> sideChain{};
		const uint32_t sideChainCount = std::min(m_info.sideChainInputs, g_maxSideChainInputs);
		for (uint32_t i = 0; i < sideChainCount; ++i)
			if (m_sideChainActive[i])
			{
				sideChain[i].audio = process.audioInputs[mainInputs + i].channels;
				sideChain[i].channels = static_cast<int>(process.audioInputs[mainInputs + i].channelCount);
			}
		const graph::TransportBlock transport = convert(process);
		m_processor->process({out.channels, static_cast<int>(m_channels), process.frames, m_events, m_eventsOut,
			transport, sideChainCount > 0 ? sideChain.data() : nullptr, static_cast<int>(sideChainCount)});
		return plugin::ProcessStatus::Continue;
	}

	plugin::ProcessStatus BuiltinPlugin::processNotes(const plugin::Process& process) noexcept
	{
		// Audio ports a host passes anyway are left as they are.
		if (!m_processor || process.transportCount == 0 || process.frames > m_maxFrames)
			return plugin::ProcessStatus::Error;
		m_events.clear();
		m_eventsOut.clear();
		applyPending();
		for (const plugin::Event& event : process.eventsIn)
		{
			graph::ProcessEvent converted;
			if (!plugins::toGraphEffectEvent(event, process.eventsIn, converted))
				continue;
			if (converted.type == graph::ProcessEvent::Type::Parameter)
			{
				const int index = indexOf(converted.parameter);
				if (index < 0)
					continue;
				m_values[static_cast<size_t>(index)] = converted.parameterValue;
			}
			m_events.add(converted);
		}
		const graph::TransportBlock transport = convert(process);
		m_processor->process({nullptr, 0, process.frames, m_events, m_eventsOut, transport});
		for (const graph::ProcessEvent& event : m_eventsOut)
			plugins::convertEffectEvent(event, process.frames, process.eventsOut);
		return plugin::ProcessStatus::Continue;
	}

	void* BuiltinPlugin::extension(std::string_view id)
	{
		if (m_noteEffect && id == plugin::NotePorts::extensionId())
			return static_cast<plugin::NotePorts*>(this);
		if (id == plugin::AudioPortsActivation::extensionId() && m_info.sideChainInputs > 0)
			return static_cast<plugin::AudioPortsActivation*>(this);
		if (id == plugin::KeySwitches::extensionId() && !keySwitches().empty())
			return static_cast<plugin::KeySwitches*>(this);
		if (id == plugin::NoteExpressions::extensionId() && !noteExpressions(0, 0).empty())
			return static_cast<plugin::NoteExpressions*>(this);
		if (id == plugin::Presets::extensionId() && !builtinPrograms(m_info.id).empty())
			return static_cast<plugin::Presets*>(this);
		if (id == KeyChords::extensionId())
			return dynamic_cast<KeyChords*>(m_processor.get());
		return plugin::provide<plugin::AudioPorts, plugin::Params, plugin::State, plugin::Latency, plugin::Tail>(
			this, id);
	}

	uint32_t BuiltinPlugin::audioPortCount(bool input) const
	{
		if (m_noteEffect)
			return 0;
		if (input)
			return mainInputCount() + m_info.sideChainInputs;
		return 1;
	}

	bool BuiltinPlugin::setAudioPortActive(bool input, uint32_t index, bool active)
	{
		if (!input || index < mainInputCount() || index >= audioPortCount(true))
			return false;
		const uint32_t sideChain = index - mainInputCount();
		if (sideChain >= g_maxSideChainInputs)
			return false;
		m_sideChainActive[sideChain] = active;
		return true;
	}

	bool BuiltinPlugin::setAudioPortActiveWhileProcessing(bool input, uint32_t index, bool active) noexcept
	{
		return setAudioPortActive(input, index, active);
	}

	uint32_t BuiltinPlugin::notePortCount(bool /*input*/) const
	{
		return m_noteEffect ? 1 : 0;
	}

	bool BuiltinPlugin::notePortInfo(bool input, uint32_t index, plugin::NotePortInfo& info) const
	{
		if (index >= notePortCount(input))
			return false;
		info.id = 0;
		info.name = input ? "MIDI In" : "MIDI Out";
		info.dialects = plugin::NotePortInfo::Notes | plugin::NotePortInfo::Midi2;
		info.preferred = plugin::NotePortInfo::Midi2;
		return true;
	}

	bool BuiltinPlugin::audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const
	{
		if (index >= audioPortCount(input))
			return false;
		info = plugin::AudioPortInfo{};
		const bool main = !input || (index == 0 && mainInputCount() == 1);
		info.id = index;
		if (!input)
			info.name = "Output";
		else if (main)
			info.name = "Input";
		else
			info.name = "Side-chain In";
		info.channelCount = m_channels;
		info.layout = layoutOf(m_channels);
		info.flags = main ? plugin::AudioPortInfo::Main : plugin::AudioPortInfo::Optional;
		return true;
	}

	uint32_t BuiltinPlugin::paramCount() const
	{
		return static_cast<uint32_t>(m_info.parameters.size());
	}

	bool BuiltinPlugin::paramInfo(uint32_t index, plugin::ParamInfo& info) const
	{
		if (index >= paramCount())
			return false;
		const ParameterInfo& parameter = m_info.parameters[index];
		info = {}; // the host may pass one it used before
		info.id = parameter.id;
		info.flags = plugin::ParamInfo::Automatable;
		if (parameter.stepped)
		{
			// One step for each whole number from the minimum to the maximum.
			info.flags |= plugin::ParamInfo::Stepped;
			info.stepCount = static_cast<uint32_t>(std::lround(parameter.maximum - parameter.minimum));
		}
		if (!parameter.options.empty())
			info.flags |= plugin::ParamInfo::Enum;
		info.name = parameter.name;
		info.unit = parameter.unit;
		info.minimum = parameter.minimum;
		info.maximum = parameter.maximum;
		info.defaultValue = parameter.defaultValue;
		return true;
	}

	bool BuiltinPlugin::paramValue(uint32_t param, double& value) const
	{
		const int index = indexOf(param);
		if (index < 0)
			return false;
		value = m_values[static_cast<size_t>(index)];
		return true;
	}

	bool BuiltinPlugin::paramValueToText(uint32_t param, double value, std::string& text) const
	{
		const int index = indexOf(param);
		if (index < 0)
			return false;
		text = valueToText(m_info.parameters[static_cast<size_t>(index)], value);
		return true;
	}

	bool BuiltinPlugin::paramTextToValue(uint32_t param, std::string_view text, double& value) const
	{
		const int index = indexOf(param);
		if (index < 0)
			return false;
		const std::optional<double> parsed = textToValue(m_info.parameters[static_cast<size_t>(index)], text);
		if (!parsed.has_value())
			return false;
		value = *parsed;
		return true;
	}

	void BuiltinPlugin::flushParams(const plugin::EventList& in, plugin::EventList& /*out*/) noexcept
	{
		for (const plugin::Event& event : in)
			if (event.space == plugin::g_coreEventSpace && event.type == plugin::EventType::ParamValue)
				setValue(event.param, event.value);
	}

	bool BuiltinPlugin::saveState(std::vector<uint8_t>& data, plugin::StateContext /*context*/)
	{
		data.clear();
		for (size_t i = 0; i < m_info.parameters.size(); ++i)
		{
			const uint32_t id = m_info.parameters[i].id;
			const double value = m_values[i];
			const size_t at = data.size();
			data.resize(at + sizeof(id) + sizeof(value));
			std::memcpy(data.data() + at, &id, sizeof(id));
			std::memcpy(data.data() + at + sizeof(id), &value, sizeof(value));
		}
		return true;
	}

	namespace
	{
		constexpr size_t g_stateEntry = sizeof(uint32_t) + sizeof(double);

		// A value from a state or a file for parameter, clamped to its range and a stepped parameter's rounded to a
		// step; none if it isn't a number, NaN or infinite, so that a damaged or hand-edited state plays and reports
		// what the plugin can take.
		std::optional<double> usable(const ParameterInfo& parameter, double value)
		{
			if (!std::isfinite(value))
				return std::nullopt;
			return dsp::clampParameter(value, parameter.minimum, parameter.maximum, parameter.stepped);
		}
	}

	std::map<uint32_t, double> BuiltinPlugin::stateValues(const std::vector<uint8_t>& state)
	{
		std::map<uint32_t, double> values;
		if (state.size() % g_stateEntry != 0)
			return values;
		for (size_t at = 0; at < state.size(); at += g_stateEntry)
		{
			uint32_t id = 0;
			double value = 0.0;
			std::memcpy(&id, state.data() + at, sizeof(id));
			std::memcpy(&value, state.data() + at + sizeof(id), sizeof(value));
			values[id] = value;
		}
		return values;
	}

	double BuiltinPlugin::staticValue(
		const ParameterInfo& parameter, const std::map<uint32_t, double>& set, const std::vector<uint8_t>* state)
	{
		if (const auto value = set.find(parameter.id); value != set.end())
			if (const std::optional<double> checked = usable(parameter, value->second))
				return *checked;
		if (state != nullptr)
		{
			const std::map<uint32_t, double> values = stateValues(*state);
			if (const auto saved = values.find(parameter.id); saved != values.end())
				if (const std::optional<double> checked = usable(parameter, saved->second))
					return *checked;
		}
		return parameter.defaultValue;
	}

	bool BuiltinPlugin::loadState(const uint8_t* data, size_t size, plugin::StateContext /*context*/)
	{
		if (size % g_stateEntry != 0)
			return false;
		for (const auto& [id, value] : stateValues(std::vector<uint8_t>(data, data + size)))
		{
			const int index = indexOf(id);
			if (index < 0)
				continue;
			if (const std::optional<double> checked = usable(m_info.parameters[static_cast<size_t>(index)], value))
				setValue(id, *checked);
		}
		if (auto* hostParams = plugin::extension<plugin::HostParams>(m_host))
			hostParams->rescanParams(plugin::HostParams::Values);
		return true;
	}

	std::vector<plugin::KeySwitch> BuiltinPlugin::keySwitches()
	{
		if (m_info.id == "testSynth")
			return {{"Sustain", 0}, {"Staccato", 1}};
		return {};
	}

	std::vector<plugin::NoteExpressionInfo> BuiltinPlugin::noteExpressions(uint32_t /*port*/, uint32_t /*channel*/)
	{
		if (m_info.id != "testSynth")
			return {};
		plugin::NoteExpressionInfo pressure;
		pressure.id = plugin::expressionId(plugin::NoteExpression::Pressure);
		pressure.name = "Pressure";
		pressure.shortName = "Press";
		pressure.minValue = 0.0;
		pressure.maxValue = 1.0;
		pressure.defaultValue = 0.0;
		plugin::NoteExpressionInfo own;
		own.id = plugin::g_firstPluginExpression;
		own.name = "Own";
		own.shortName = "Own";
		own.minValue = -2.0;
		own.maxValue = 2.0;
		own.defaultValue = 0.0;
		own.flags = plugin::NoteExpressionInfo::Bipolar;
		return {pressure, own};
	}

	std::vector<plugin::PresetInfo> BuiltinPlugin::presets()
	{
		std::vector<plugin::PresetInfo> result;
		for (const ProgramInfo& program : builtinPrograms(m_info.id))
			result.push_back({program.name, {}, std::to_string(result.size()), {}, plugin::PresetInfo::Factory});
		return result;
	}

	bool BuiltinPlugin::loadPreset(const plugin::PresetInfo& preset)
	{
		const std::vector<ProgramInfo>& programs = builtinPrograms(m_info.id);
		const ProgramInfo* program = nullptr;
		for (size_t i = 0; i < programs.size(); ++i)
			if (preset.location.empty() && preset.key == std::to_string(i))
				program = &programs[i];
		if (program == nullptr)
			return false;
		for (const ParameterInfo& parameter : m_info.parameters)
		{
			const auto value = std::find_if(program->values.begin(), program->values.end(),
				[&parameter](const auto& each) { return each.first == parameter.id; });
			setValue(parameter.id, value != program->values.end() ? value->second : parameter.defaultValue);
		}
		if (auto* hostParams = plugin::extension<plugin::HostParams>(m_host))
			hostParams->rescanParams(plugin::HostParams::Values);
		return true;
	}

	uint32_t BuiltinPlugin::latency() const
	{
		return m_processor ? m_processor->latency() : 0;
	}

	uint32_t BuiltinPlugin::tail() const noexcept
	{
		// UINT32_MAX, the processor's endless, is g_infiniteTail.
		return m_processor ? m_processor->tail() : 0;
	}

	int BuiltinPlugin::indexOf(uint32_t param) const
	{
		for (size_t i = 0; i < m_info.parameters.size(); ++i)
			if (m_info.parameters[i].id == param)
				return static_cast<int>(i);
		return -1;
	}

	void BuiltinPlugin::setValue(uint32_t param, double value) noexcept
	{
		const int index = indexOf(param);
		if (index < 0)
			return;
		m_values[static_cast<size_t>(index)] = value;
		m_pending[static_cast<size_t>(index)] = true;
	}

	void BuiltinPlugin::applyPending() noexcept
	{
		for (size_t i = 0; i < m_pending.size(); ++i)
			if (m_pending[i].exchange(false))
				addParameter(0, m_info.parameters[i].id, m_values[i]);
	}

	void BuiltinPlugin::addParameter(uint32_t offset, uint32_t param, double value) noexcept
	{
		graph::ProcessEvent event;
		event.offset = offset;
		event.type = graph::ProcessEvent::Type::Parameter;
		event.parameter = param;
		event.parameterValue = value;
		m_events.add(event);
	}

	void BuiltinPlugin::translate(const plugin::Event& event) noexcept
	{
		// Types are numbered per namespace: an extension's event can have the number of a core type.
		if (event.space != plugin::g_coreEventSpace)
			return;
		if (event.type == plugin::EventType::ParamValue)
		{
			const int index = indexOf(event.param);
			if (index < 0)
				return;
			m_values[static_cast<size_t>(index)] = event.value;
			addParameter(event.offset, event.param, event.value);
		}
		else if ((event.type == plugin::EventType::NoteOn || event.type == plugin::EventType::NoteOff) &&
			event.key >= 0)
		{
			graph::ProcessEvent note;
			note.offset = event.offset;
			note.type = event.type == plugin::EventType::NoteOn ? graph::ProcessEvent::Type::NoteOn
																: graph::ProcessEvent::Type::NoteOff;
			note.channel = static_cast<uint8_t>(std::max<int16_t>(event.channel, 0));
			note.key = static_cast<uint8_t>(event.key);
			note.velocity = static_cast<uint16_t>(std::lround(std::clamp(event.value, 0.0, 1.0) * 65535.0));
			if (event.type == plugin::EventType::NoteOn)
			{
				note.attributeType = plugin::noteAttributeType(event);
				note.attributeData = plugin::noteAttributeData(event);
			}
			m_events.add(note);
		}
	}

	graph::TransportBlock BuiltinPlugin::convert(const plugin::Process& process) noexcept
	{
		graph::TransportBlock block = toTransportBlock(process, m_segments);
		if (m_tempoMap != nullptr)
			block.tempoMap = m_tempoMap->tempoMap();
		return block;
	}

	graph::TransportBlock toTransportBlock(
		const plugin::Process& process, std::vector<graph::TransportSegment>& segments) noexcept
	{
		const plugin::Transport& first = process.transport[0].transport;
		graph::TransportBlock block;
		block.position = first.position;
		if ((first.flags & plugin::Transport::TempoValid) != 0 && first.tempo > 0.0)
			block.tempo = first.tempo;
		// After a count-in the block plays from a later segment on: the frames before it are stopped.
		const size_t total = process.transportCount;
		size_t start = 0;
		while (start < total && (process.transport[start].transport.flags & plugin::Transport::Playing) == 0)
			++start;
		block.playing = start < total;
		if (!block.playing)
			return block;
		const size_t count = std::min<size_t>(total - start, segments.size());
		for (size_t i = 0; i < count; ++i)
		{
			const plugin::TransportSegment& segment = process.transport[start + i];
			const uint32_t end = i + 1 < count ? process.transport[start + i + 1].offset : process.frames;
			const bool recording = (segment.transport.flags & plugin::Transport::Recording) != 0;
			segments[i] = {segment.offset, end - segment.offset, segment.transport.position, recording};
			block.recording = block.recording || recording;
		}
		block.segments = segments.data();
		block.segmentCount = count;
		return block;
	}

	BuiltinFactory::BuiltinFactory(uint32_t channels) : m_channels(channels)
	{
		for (const BuiltinInfo& info : builtins())
			m_descriptors.push_back(describe(info));
		for (const BuiltinInfo& info : midiEffects())
			m_descriptors.push_back(describe(info));
	}

	std::unique_ptr<plugin::Plugin> BuiltinFactory::create(std::string_view id, plugin::Host& host)
	{
		for (const std::vector<BuiltinInfo>* infos : {&builtins(), &midiEffects()})
			for (const BuiltinInfo& info : *infos)
				if (id == "builtin:" + info.id)
					return std::make_unique<BuiltinPlugin>(info, host, m_channels);
		return nullptr;
	}
}
