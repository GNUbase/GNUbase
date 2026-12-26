// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// The VST3 preset file (.vstpreset): the state of a VST3 plugin as the adapter saves and loads it, so a project's
// plugin state and a preset file are the same bytes (docs/plugin-api.md, "State and presets").
//
// Layout, little-endian: the header "VST3", version 1 (int32), the class id as 32 ASCII hex digits and the offset of
// the chunk list (int64); then the chunks' data; then the chunk list: "List", the entry count (int32) and per entry the
// chunk id (4 ASCII characters: "Comp" component state, "Cont" controller state), its offset and its size (int64).
//
// The adapter adds the chunk "GNUl" while the host has the plugin in its low-latency mode: the normalized value
// (double) that the mode's parameter had before, as the states have the mode on. Other hosts skip the chunk.
//
// A component without a state leaves its parameters' values to the host. The adapter keeps them in the component
// state's place, where only it reads them: "GNUparam", then per parameter its id (int32) and normalized value (double).
namespace gnubase::pluginhost::vst3
{
	struct PresetFile
	{
		std::string classId; // 32 hex digits
		std::vector<uint8_t> component;
		std::vector<uint8_t> controller;
		bool hasController = false;
		std::optional<double> lowLatency; // the mode's parameter as the user had it
	};

	using ParameterValues = std::vector<std::pair<uint32_t, double>>; // by parameter id

	std::vector<uint8_t> writePresetFile(const PresetFile& preset);
	// False if the bytes are no preset file or have no component state.
	bool readPresetFile(const uint8_t* data, size_t size, PresetFile& preset);

	std::vector<uint8_t> writeParameterValues(const ParameterValues& values);
	// Nothing if the component state is the plugin's own.
	std::optional<ParameterValues> readParameterValues(const std::vector<uint8_t>& component);
}
