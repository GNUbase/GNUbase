// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/extensionpreview.h"

#include <algorithm>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr int g_channels = 2;
	}

	ExtensionPreview::ExtensionPreview(std::function<void()> released)
		: m_released(std::move(released)), m_states(std::make_unique<State>())
	{
	}

	void ExtensionPreview::play(std::vector<Plugin> plugins, uint64_t generation)
	{
		auto state = std::make_unique<State>();
		state->generation = generation;
		state->plugins = std::move(plugins);
		state->maxFrames = m_blockSize;
		state->buffer.resize(size_t{g_channels} * m_blockSize);
		for (int c = 0; c < g_channels; ++c)
			state->audio.push_back(state->buffer.data() + (static_cast<size_t>(c) * m_blockSize));
		m_states.publish(std::move(state));
	}

	bool ExtensionPreview::retired(uint64_t generation) const
	{
		return m_playing.load(std::memory_order_acquire) >= generation || !m_running.load(std::memory_order_acquire);
	}

	void ExtensionPreview::setFormat(double sampleRate, uint32_t blockSize)
	{
		m_sampleRate = sampleRate;
		m_blockSize = blockSize;
	}

	void ExtensionPreview::setRunning(bool running)
	{
		m_running.store(running, std::memory_order_release);
		if (!running)
			m_released();
	}

	void ExtensionPreview::process(
		float* const* outputs, int channels, uint32_t frames, const graph::TransportBlock& transport) noexcept
	{
		const State& state = m_states.acquire();
		if (state.generation != m_playing.load(std::memory_order_relaxed))
		{
			m_playing.store(state.generation, std::memory_order_release);
			m_released();
		}
		// A block of another device than they are for plays without them.
		for (size_t p = 0; p < state.plugins.size() && frames <= state.maxFrames; ++p)
		{
			const Plugin& plugin = state.plugins[p];
			graph::TransportBlock shifted = transport;
			shifted.origin = plugin.start;
			for (float* channel : state.audio)
				std::fill_n(channel, frames, 0.0f);
			m_eventsOut.clear();
			plugin.slot->process({state.audio.data(), g_channels, frames, m_eventsIn, m_eventsOut, shifted});
			if (channels == 1)
			{
				for (uint32_t i = 0; i < frames; ++i)
					outputs[0][i] += 0.5f * (state.audio[0][i] + state.audio[1][i]);
				continue;
			}
			for (int c = 0; c < std::min(channels, g_channels); ++c)
				for (uint32_t i = 0; i < frames; ++i)
					outputs[c][i] += state.audio[static_cast<size_t>(c)][i];
		}
		m_states.release();
	}
}
