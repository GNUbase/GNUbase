// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/graph/events.h"
#include "engine/graph/processor.h"
#include "engine/plugins/pluginslot.h"
#include "engine/time/tempomap.h"
#include "platform/rt/snapshotpublisher.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace gnubase::engine
{
	// Runs the plugins of the open extension editors (#185, docs/features/extensions.md, reference manual p. 708), so
	// that they see where the transport is and the user hears what they play while an edit is made, such as the pitch
	// of a note that is dragged. It mixes them with the auditions, past the tracks. The edited audio itself plays from
	// the clip's file. The extension editors own it with the audio engine, which outlives none of their plugins.
	class ExtensionPreview
	{
	public:
		struct Plugin
		{
			std::shared_ptr<plugins::PluginSlot> slot;
			time::Samples start = 0; // the project position that is 0 for the plugin
		};

		// released is called on the audio thread, or as the device stops, when plugins of older generations may have
		// become free (retired). Real-time safe, and never blocks.
		explicit ExtensionPreview(std::function<void()> released);
		~ExtensionPreview() = default;
		ExtensionPreview(const ExtensionPreview&) = delete;
		ExtensionPreview& operator=(const ExtensionPreview&) = delete;
		ExtensionPreview(ExtensionPreview&&) = delete;
		ExtensionPreview& operator=(ExtensionPreview&&) = delete;

		// Command thread: the plugins to run from now on, as a new generation.
		void play(std::vector<Plugin> plugins, uint64_t generation);
		// Any thread: whether the audio thread runs no plugins of a generation before this one any more.
		bool retired(uint64_t generation) const;

		// Command thread, the audio engine's: the device's format, and whether the device runs blocks.
		void setFormat(double sampleRate, uint32_t blockSize);
		void setRunning(bool running);
		// Command thread: what the plugins have to be active for; a rate of 0 before there was a device.
		double sampleRate() const { return m_sampleRate; }
		uint32_t blockSize() const { return m_blockSize; }

		// Audio thread: adds what the plugins play in this block to the outputs.
		void process(
			float* const* outputs, int channels, uint32_t frames, const graph::TransportBlock& transport) noexcept;

	private:
		struct State
		{
			uint64_t generation = 0;
			std::vector<Plugin> plugins;
			uint32_t maxFrames = 0;
			std::vector<float> buffer;
			std::vector<float*> audio; // into buffer, per channel
		};

		const std::function<void()> m_released;
		double m_sampleRate = 0.0;
		uint32_t m_blockSize = 0;
		std::atomic<bool> m_running{false};
		std::atomic<uint64_t> m_playing{0}; // the generation the audio thread runs
		rt::SnapshotPublisher<State> m_states;
		// Audio thread.
		graph::EventBuffer m_eventsIn;
		graph::EventBuffer m_eventsOut;
	};
}
