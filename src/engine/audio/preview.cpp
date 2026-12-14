// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/preview.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

namespace gnubase::engine
{
	Preview::Preview() : m_states(std::make_unique<const State>())
	{
	}

	Preview::~Preview() = default;

	void Preview::play(std::vector<float> samples, int channels, double sampleRate, std::string file)
	{
		auto state = std::make_unique<State>();
		state->serial = ++m_counter;
		state->samples = std::move(samples);
		state->channels = channels;
		state->sampleRate = sampleRate;
		state->file = std::move(file);
		m_announced = m_finished.load(std::memory_order_relaxed);
		m_states.publish(std::move(state));
	}

	void Preview::stop()
	{
		auto state = std::make_unique<State>();
		state->serial = ++m_counter;
		m_announced = m_finished.load(std::memory_order_relaxed);
		m_states.publish(std::move(state));
	}

	bool Preview::playing() const
	{
		const State& state = m_states.latest();
		return state.serial != 0 && state.channels > 0 && !state.samples.empty() &&
			m_finished.load(std::memory_order_relaxed) != state.serial;
	}

	bool Preview::takeEnded()
	{
		const std::uint64_t ended = m_finished.load(std::memory_order_relaxed);
		if (ended == 0 || ended == m_announced)
			return false;
		m_announced = ended;
		return true;
	}

	void Preview::process(float* const* outputs, int outputChannels, uint32_t frames, double deviceRate) noexcept
	{
		const State& state = m_states.acquire();
		if (state.serial != m_serial)
		{
			m_serial = state.serial;
			m_position = 0.0;
		}
		if (state.samples.empty() || state.channels <= 0 || state.sampleRate <= 0.0 || deviceRate <= 0.0 ||
			outputChannels < 2)
		{
			m_states.release();
			return;
		}
		const auto source = static_cast<double>(state.samples.size()) / static_cast<double>(state.channels);
		const double ratio = state.sampleRate / deviceRate;
		for (uint32_t i = 0; i < frames; ++i)
		{
			if (m_position >= source)
			{
				m_finished.store(state.serial, std::memory_order_relaxed);
				break;
			}
			const auto index = static_cast<size_t>(m_position);
			const double after = m_position - static_cast<double>(index);
			const size_t next = std::min(index + 1, static_cast<size_t>(source) - 1);
			const size_t channels = static_cast<size_t>(state.channels);
			for (int c = 0; c < 2; ++c)
			{
				const size_t channel = std::min(static_cast<size_t>(c), channels - 1);
				const float from = state.samples[(index * channels) + channel];
				const float to = state.samples[(next * channels) + channel];
				outputs[c][i] += static_cast<float>(from + ((static_cast<double>(to) - from) * after));
			}
			m_position += ratio;
		}
		if (m_position >= source)
			m_finished.store(state.serial, std::memory_order_relaxed);
		m_states.release();
	}
}
