// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/graph/processor.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	class Engine;
}

// GNUbase's built-in processors: they run inside the engine, unlike third-party plugins. The mixing effects (EQ,
// gate, compressor, limiter, delay, reverb, dither, drum chain, voice chain; effects.h), the modulation effects
// (chorus, two-stage chorus, flanger, phaser, tremolo, chopper, vibrato, auto pan, rotary speaker, ring modulator,
// detuned voices, frequency shifter, metallic comb; modulation.h), the filter effects (auto filter, dual filter, morph
// filter, wah, step filter, steep low-pass; filters.h), the multi-effect (multieffect.h), and test processors
// (generators, gain and pan, a simple synth), so MIDI-to-audio paths can be tested before plugin hosting.
// builtinplugin.h offers them all through the plugin API.
namespace gnubase::engine::processors
{
	struct ParameterInfo
	{
		uint32_t id = 0; // what parameter events use
		std::string name;
		double minimum = 0.0;
		double maximum = 1.0;
		double defaultValue = 0.0;
		std::string unit;     // e.g. "Hz", "dB", "s"; empty for plain numbers
		bool stepped = false; // whole numbers only, or the stepCount + 1 values below
		// The steps of a stepped parameter: minimum + k * (maximum - minimum) / stepCount; 0 means whole numbers, as
		// a built-in processor's.
		uint32_t stepCount = 0;
		std::vector<std::string> options; // the names of a stepped parameter's values, from the minimum on
	};

	struct BuiltinInfo
	{
		std::string id; // what createBuiltin takes, e.g. "sine"
		std::string name;
		std::string description;
		bool instrument = false; // plays notes; has no audio input
		std::vector<ParameterInfo> parameters;
		// Audio inputs after the main one (#74): side-chain inputs, as a plugin has them through AudioPorts.
		uint32_t sideChainInputs = 0;
	};

	// Every built-in processor, sorted by id.
	const std::vector<BuiltinInfo>& builtins();

	// A new instance of a built-in processor with its parameters at their defaults. Throws std::invalid_argument for
	// an unknown id.
	std::shared_ptr<graph::Processor> createBuiltin(const std::string& id);

	// Whether id is a built-in instrument.
	bool isInstrument(const std::string& id);

	// The built-in processor with this id, or nullptr.
	const BuiltinInfo* findBuiltin(const std::string& id);

	// The built-in processor a plugin id ("builtin:<id>") names, or nullptr. Instruments too.
	const BuiltinInfo* findBuiltinPlugin(const std::string& plugin);

	// The parameters of a built-in instrument that a track playing it gets as its quick controls when it is created and
	// with Get Default QCs from Plug-in (reference manual pp. 1007-1010): its main sound parameters, at most 8, in
	// slot order. None for the other processors.
	std::vector<uint32_t> defaultQuickControls(const std::string& id);

	// The parameter of a built-in processor with this id, or nullptr.
	const ParameterInfo* findParameter(const BuiltinInfo& info, uint32_t id);

	// A parameter's value as text: a stepped parameter's option, or else the number, whole for stepped parameters
	// and with two decimals otherwise, followed by the unit ("0.50 s"). The same in every C locale.
	std::string valueToText(const ParameterInfo& parameter, double value);

	// What a text means as a value of a parameter: the name of one of its options, or a number, optionally followed
	// by the parameter's unit (both in any case). The value is clamped to the parameter's range and, if it is stepped,
	// rounded to a whole number. Nothing for any other text, or a number that isn't finite.
	std::optional<double> textToValue(const ParameterInfo& parameter, std::string_view text);

	// A built-in instrument's program (reference manual p. 194): values for some of its parameters, by id; the others
	// are at their defaults.
	struct ProgramInfo
	{
		std::string name;
		std::vector<std::pair<uint32_t, double>> values;
	};

	// The programs of the built-in processor with this id, in order: the test synth's, Pluck and Pad, for tests of the
	// instrument track's Programs, and the factory presets of the drum and the voice chain (#1873). The others have
	// none.
	const std::vector<ProgramInfo>& builtinPrograms(const std::string& id);

	// Registers processor.list, which returns builtins().
	void registerCommands(Engine& engine);

	// Splits a block at its events: calls handle(event) at each event's offset and render(begin, end) for the frames
	// in between, so parameter changes and notes take effect at their exact sample.
	template <typename Handle, typename Render>
	void splitAtEvents(const graph::ProcessContext& context, Handle&& handle, Render&& render)
	{
		uint32_t position = 0;
		for (const graph::ProcessEvent& event : context.eventsIn)
		{
			const uint32_t offset = std::min(event.offset, context.frames);
			if (offset > position)
			{
				render(position, offset);
				position = offset;
			}
			handle(event);
		}
		if (position < context.frames)
			render(position, context.frames);
	}
}
