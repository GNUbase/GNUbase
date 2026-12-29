// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"
#include "platform/audio/device.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// External instruments (#1867, docs/features/external-hardware.md): hardware instruments whose audio comes in on the
// audio device's inputs and whose notes leave on a MIDI device's output port. The user setting
// audio.externalInstruments has them by name, and an instrument track names one with the plugin id
// "externalInstrument:<name>".
namespace gnubase::engine
{
	// The name of the external instrument a plugin id names, or none for another plugin.
	std::optional<std::string> externalInstrumentName(std::string_view plugin);

	// The schema of the user setting audio.externalInstruments.
	Json externalInstrumentsSchema();

	// Where an external instrument meets the open device. Its plugin is made again when any of this changes.
	struct ExternalInstrumentSetup
	{
		std::vector<int> returnPorts; // the device input of each return channel, or -1
		// How many frames late its audio arrives: the device's round trip and the instrument's own delay.
		uint32_t latency = 0;

		bool operator==(const ExternalInstrumentSetup& other) const
		{
			return returnPorts == other.returnPorts && latency == other.latency;
		}
		bool operator!=(const ExternalInstrumentSetup& other) const { return !(*this == other); }
	};

	// An external instrument as an instrument track's plugin. Its audio comes from the device's return inputs, late by
	// the setup's latency, which it reports as a plugin does: delay compensation lines it up with the other paths. Its
	// MIDI output is the audio engine's (AudioEngine::midiOutputPort).
	class ExternalInstrument final : public plugin::Plugin, public plugin::AudioPorts, public plugin::Latency
	{
	public:
		// channels: the slot's, which the return channels are converted to.
		ExternalInstrument(std::string name, ExternalInstrumentSetup setup, uint32_t channels);

		// [any] Linear return gain, which the next block glides to.
		void setReturnGain(float gain) noexcept;

		// [audio] Before the graph processes a block: the device's inputs.
		void setInputs(const float* const* inputs, int channels) noexcept;

		const plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) override;
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		plugin::ProcessStatus process(const plugin::Process& process) noexcept override;
		void* extension(std::string_view id) override;

		uint32_t audioPortCount(bool input) const override { return input ? 0 : 1; }
		bool audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const override;
		uint32_t latency() const override { return m_setup.latency; }

	private:
		plugin::Descriptor m_descriptor;
		ExternalInstrumentSetup m_setup;
		uint32_t m_channels;
		std::atomic<float> m_returnGain{1.0f};

		// The audio thread's.
		float m_lastReturnGain = -1.0f; // at the end of the last block; below 0 before the first
		uint32_t m_maxFrames = 0;
		std::vector<const float*> m_backs; // the device's inputs by return channel, or nullptr for silence
	};
}
