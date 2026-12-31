// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/graph/events.h"
#include "engine/graph/graph.h"
#include "engine/graph/processor.h"
#include "engine/processors/builtin.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// GNUbase's built-in processors as built-in plugins: the plugin API (docs/plugin-api.md) on top of the built-in
// registry, so a plugin slot hosts the mixing effects like any other plugin, inside the engine, and the MIDI insert and
// send slots host the built-in MIDI effects (#1380).
namespace gnubase::time
{
	class TempoMap;
}

namespace gnubase::engine::processors
{
	// A host extension for built-in plugins, which run in the engine: the project's tempo map, so that a MIDI effect
	// finds the tempo at any frame of a block, also under tempo ramps (the arpeggiator's steps, rule 6). The plugin
	// transport carries a tempo per segment only, and a plugin in a host process can't share the engine's map.
	class HostTempoMap
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.builtin.tempo-map"; }

		// [audio] The tempo map for the block being processed, or nullptr: then the transport's tempo holds for it.
		virtual const time::TempoMap* tempoMap() const noexcept = 0;

	protected:
		~HostTempoMap() = default;
	};

	// One built-in processor behind the plugin API: a main audio input (none for instruments), its side-chain inputs
	// (BuiltinInfo::sideChainInputs) and an output with the same channels, the processor's parameters with
	// sample-accurate changes, notes, its latency and tail, and the parameter values as its state. A built-in MIDI
	// effect (midiEffects()) has no audio ports but a note port in and out that take notes and MIDI 2.0, so that
	// controllers, pitch bend and pressure pass at full resolution.
	class BuiltinPlugin final : public plugin::Plugin,
								public plugin::AudioPorts,
								public plugin::AudioPortsActivation,
								public plugin::NotePorts,
								public plugin::Params,
								public plugin::State,
								public plugin::Latency,
								public plugin::Tail,
								public plugin::KeySwitches,
								public plugin::NoteExpressions,
								public plugin::Presets
	{
	public:
		// The transport segments of a block it takes: as many as a plugin slot or a track's sequencer gives
		// (plugins::g_maxTransportSegments).
		static constexpr size_t g_maxTransportSegments = 64;

		BuiltinPlugin(const BuiltinInfo& info, plugin::Host& host, uint32_t channels);

		const plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override;
		bool activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) override;
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override;
		plugin::ProcessStatus process(const plugin::Process& process) noexcept override;
		void* extension(std::string_view id) override;

		// AudioPorts
		uint32_t audioPortCount(bool input) const override;
		bool audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const override;

		// AudioPortsActivation: the side-chain inputs, which start off and switch between blocks. Only plugins with
		// side-chain inputs offer the extension.
		bool audioPortsActivatableWhileProcessing() const override { return true; }
		bool setAudioPortActive(bool input, uint32_t index, bool active) override;
		bool setAudioPortActiveWhileProcessing(bool input, uint32_t index, bool active) noexcept override;

		// NotePorts: MIDI effects only.
		uint32_t notePortCount(bool input) const override;
		bool notePortInfo(bool input, uint32_t index, plugin::NotePortInfo& info) const override;

		// Params
		uint32_t paramCount() const override;
		bool paramInfo(uint32_t index, plugin::ParamInfo& info) const override;
		bool paramValue(uint32_t param, double& value) const override;
		bool paramValueToText(uint32_t param, double value, std::string& text) const override;
		bool paramTextToValue(uint32_t param, std::string_view text, double& value) const override;
		bool paramChangesInterpolated() const override { return false; }
		void flushParams(const plugin::EventList& in, plugin::EventList& out) noexcept override;

		// State: the parameter values, as pairs of id and value. Loading clamps them to their parameters' ranges,
		// rounds a stepped parameter's to a step, and skips NaN and infinite ones and unknown ids.
		bool saveState(std::vector<uint8_t>& data, plugin::StateContext context) override;
		bool loadState(const uint8_t* data, size_t size, plugin::StateContext context) override;
		// The parameter values a state holds, by id, the last of an id winning; none if it isn't one of these states.
		static std::map<uint32_t, double> stateValues(const std::vector<uint8_t>& state);
		// A slot's static value for one of its parameters: the value set for it (Slot::parameters), else its state's
		// (Slot::state, none if null), else its default. Values are clamped to the parameter's range, a stepped one's
		// rounded to a step, and NaN or infinite ones are skipped. Playback and parameter.get both take it.
		static double staticValue(
			const ParameterInfo& parameter, const std::map<uint32_t, double>& set, const std::vector<uint8_t>* state);

		// Latency and Tail, from activate on.
		uint32_t latency() const override;
		uint32_t tail() const noexcept override;

		// KeySwitches: the test synth's only, Sustain (C-2) and Staccato (C#-2), for tests of Import Key Switches;
		// they play like any other note. The others have no such extension.
		std::vector<plugin::KeySwitch> keySwitches() override;

		// NoteExpressions: the test synth's only: a common Pressure and one of its own, for tests of plugin note
		// expressions (#1516). The others have no such extension.
		std::vector<plugin::NoteExpressionInfo> noteExpressions(uint32_t port, uint32_t channel) override;

		// Presets: the processor's programs (builtinPrograms), factory presets inside the plugin with their index as
		// key. Loading one sets every parameter to the program's value or its default. Only for processors with
		// programs.
		std::vector<plugin::PresetInfo> presets() override;
		bool loadPreset(const plugin::PresetInfo& preset) override;

	private:
		static constexpr uint32_t g_maxSideChainInputs = 8;
		uint32_t mainInputCount() const noexcept { return m_info.instrument ? 0U : 1U; }
		int indexOf(uint32_t param) const;
		void setValue(uint32_t param, double value) noexcept;
		void applyPending() noexcept;
		void addParameter(uint32_t offset, uint32_t param, double value) noexcept;
		void translate(const plugin::Event& event) noexcept;
		plugin::ProcessStatus processNotes(const plugin::Process& process) noexcept;
		graph::TransportBlock convert(const plugin::Process& process) noexcept;

		const BuiltinInfo& m_info;
		plugin::Host& m_host;
		bool m_noteEffect; // a MIDI effect
		const HostTempoMap* m_tempoMap = nullptr;
		uint32_t m_channels;
		uint32_t m_maxFrames = 0;                                   // from activate
		std::array<bool, g_maxSideChainInputs> m_sideChainActive{}; // per side-chain input: the host switched it on
		plugin::Descriptor m_descriptor;
		std::shared_ptr<graph::Processor> m_processor;
		std::vector<std::atomic<double>> m_values; // written while processing, read by paramValue on the main thread
		std::vector<std::atomic<bool>> m_pending;  // values the processor hasn't got yet
		graph::EventBuffer m_events{graph::g_maxEventsPerBlock};
		graph::EventBuffer m_eventsOut{graph::g_maxEventsPerBlock};
		std::vector<graph::TransportSegment> m_segments;
	};

	// The plugin transport of a block as the graph's, for a built-in processor behind the plugin wrapper, with the
	// segments in segments: as many as the process has, up to its size.
	graph::TransportBlock toTransportBlock(
		const plugin::Process& process, std::vector<graph::TransportSegment>& segments) noexcept;

	// The built-in processors and MIDI effects as a plugin factory: ids "builtin:<processor or MIDI effect id>", audio
	// ports with the given channels.
	class BuiltinFactory final : public plugin::Factory
	{
	public:
		explicit BuiltinFactory(uint32_t channels = 2);

		size_t count() const override { return m_descriptors.size(); }
		const plugin::Descriptor& descriptor(size_t index) const override { return m_descriptors[index]; }
		std::unique_ptr<plugin::Plugin> create(std::string_view id, plugin::Host& host) override;

	private:
		uint32_t m_channels;
		std::vector<plugin::Descriptor> m_descriptors;
	};
}
