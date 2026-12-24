// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "platform/audio/device.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// External effects (#1867, docs/features/external-hardware.md): hardware effects behind the audio device's ports, used
// in insert slots like plugins. The user setting audio.externalEffects has them by name, and a slot names one with the
// plugin id "external:<name>".
namespace gnubase::engine
{
	// The name of the external effect a slot's plugin id names, or none for another plugin.
	std::optional<std::string> externalEffectName(std::string_view plugin);

	// The schema of the user setting audio.externalEffects.
	Json externalEffectsSchema();

	// Where an external effect meets the open device. Its plugin is made again when any of this changes.
	struct ExternalEffectSetup
	{
		std::vector<int> sendPorts;   // the device output of each send channel, or -1
		std::vector<int> returnPorts; // the device input of each return channel, or -1
		// How many frames later than it was sent the audio is back: the device's round trip and the effect's own delay.
		uint32_t latency = 0;

		bool operator==(const ExternalEffectSetup& other) const
		{
			return sendPorts == other.sendPorts && returnPorts == other.returnPorts && latency == other.latency;
		}
		bool operator!=(const ExternalEffectSetup& other) const { return !(*this == other); }
	};

	// An external effect as a slot's plugin. What it sends in a block leaves with that block's device outputs, and its
	// output is what the device's inputs bring in the same block, so it is late by the setup's latency, which it
	// reports as a plugin does: delay compensation lines it up with the other paths, and a bypassed slot too.
	class ExternalEffect final : public plugin::Plugin, public plugin::AudioPorts, public plugin::Latency
	{
	public:
		// channels: the slot's, which the send and return channels are converted from and to.
		ExternalEffect(std::string name, ExternalEffectSetup setup, uint32_t channels);

		// [any] Linear gains, which the next block glides to.
		void setGains(float send, float back) noexcept;

		// [audio] Before the graph processes a block: the device's inputs.
		void setInputs(const float* const* inputs, int channels) noexcept;
		// [audio] After it: adds what the effect sends to the device's outputs. Slots are added one after the other,
		// so that the sum doesn't depend on the threads that processed them.
		void addSends(float* const* outputs, int channels, uint32_t frames) const noexcept;

		const plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) override;
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		plugin::ProcessStatus process(const plugin::Process& process) noexcept override;
		void* extension(std::string_view id) override;

		uint32_t audioPortCount(bool /*input*/) const override { return 1; }
		bool audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const override;
		uint32_t latency() const override { return m_setup.latency; }

	private:
		plugin::Descriptor m_descriptor;
		ExternalEffectSetup m_setup;
		uint32_t m_channels;
		std::atomic<float> m_sendGain{1.0f};
		std::atomic<float> m_returnGain{1.0f};

		// The audio thread's.
		float m_lastSendGain = -1.0f; // at the end of the last block; below 0 before the first
		float m_lastReturnGain = -1.0f;
		uint32_t m_maxFrames = 0;
		uint32_t m_sent = 0;               // the frames in m_send, 0 if the last block failed
		std::vector<float> m_send;         // send channels x m_maxFrames
		std::vector<float*> m_sends;       // its channels
		std::vector<const float*> m_backs; // the device's inputs by return channel, or nullptr for silence
	};

	// Measure Delay (reference manual pp. 47-48): sends a click to an external effect once and records what comes back.
	// The command thread makes it, the audio thread runs it, and a job reads it once it is done.
	class DelayMeasurement
	{
	public:
		// roundTrip: the device's own latency in frames, which the effect's delay is measured on top of.
		DelayMeasurement(ExternalEffectSetup ports, double sampleRate, uint32_t roundTrip);

		// [audio] Takes the block's inputs and adds the click to its outputs; true once it is done.
		bool process(const audio::DeviceBlock& block, int inputs, int outputs) noexcept;

		// The effect's delay in frames, or none if nothing came back. After process returned true.
		std::optional<int64_t> delay() const;

		// Set last by whoever ends it: the audio thread when it is done, or the command thread when the device stops.
		std::atomic<bool> done{false};
		bool aborted = false; // written before done

	private:
		ExternalEffectSetup m_ports;
		uint32_t m_roundTrip;
		size_t m_click;             // the frame of the click, after silence in which the effect falls quiet
		size_t m_position = 0;      // audio thread
		std::vector<float> m_heard; // per frame, the loudest return channel's level
	};
}
