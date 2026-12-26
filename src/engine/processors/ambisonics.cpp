// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/processors/ambisonics.h"

#include "engine/processors/builtin.h"

#include <algorithm>

namespace gnubase::engine::processors
{
	void AmbisonicsRotator::process(const graph::ProcessContext& context) noexcept
	{
		const bool turns =
			context.channels == 4 || context.channels == 9 || context.channels == 16 || context.channels == 25;
		const auto channels = static_cast<size_t>(std::max(context.channels, 0));
		splitAtEvents(
			context,
			[this](const graph::ProcessEvent& event)
			{
				if (event.type != graph::ProcessEvent::Type::Parameter || event.parameter >= m_angles.size() ||
					m_angles[event.parameter] == event.parameterValue)
					return;
				m_angles[event.parameter] = event.parameterValue;
				// From where the last glide got to.
				const float done = static_cast<float>(m_done) / static_cast<float>(g_glide);
				for (size_t to = 0; to < m_to.size(); ++to)
					for (size_t from = 0; from < m_to.size(); ++from)
						m_from[to][from] += (m_to[to][from] - m_from[to][from]) * done;
				m_to = ambisonicsRotation(m_angles[Yaw], m_angles[Pitch], m_angles[Roll]);
				m_done = m_started ? 0 : g_glide;
			},
			[&](uint32_t begin, uint32_t end)
			{
				m_started = true;
				for (uint32_t i = begin; turns && i < end; ++i)
				{
					m_done = std::min(m_done + 1, g_glide);
					const float done = static_cast<float>(m_done) / static_cast<float>(g_glide);
					std::array<float, g_maxFormatSpeakers> in{};
					for (size_t c = 0; c < channels; ++c)
						in[c] = context.audio[c][i];
					// Only the components of one order turn into each other.
					for (size_t order = 0; order * order < channels; ++order)
					{
						const size_t first = order * order;
						const size_t last = (order + 1) * (order + 1);
						for (size_t to = first; to < last; ++to)
						{
							float sum = 0.0f;
							for (size_t from = first; from < last; ++from)
								sum += (m_from[to][from] + ((m_to[to][from] - m_from[to][from]) * done)) * in[from];
							context.audio[to][i] = sum;
						}
					}
				}
			});
	}

	namespace
	{
		void applyConversion(const graph::ProcessContext& context, const RotationGains& gains, size_t count,
			uint32_t begin, uint32_t end) noexcept
		{
			using Field = std::array<float, g_maxFormatSpeakers>;
			for (uint32_t i = begin; i < end; ++i)
			{
				Field input{};
				for (size_t c = 0; c < count; ++c)
					input[c] = context.audio[c][i];
				for (size_t to = 0; to < count; ++to)
				{
					float sum = 0.0f;
					for (size_t from = 0; from < count; ++from)
						sum += gains[to][from] * input[from];
					context.audio[to][i] = sum;
				}
			}
		}
	}

	void AmbisonicsConverter::process(const graph::ProcessContext& context) noexcept
	{
		const size_t channels = static_cast<size_t>(std::max(context.channels, 0));
		int order = 0;
		if (channels == 4)
			order = 1;
		else if (channels == 9)
			order = 2;
		else if (channels == 16)
			order = 3;
		splitAtEvents(
			context,
			[this](const graph::ProcessEvent& event)
			{
				if (event.type == graph::ProcessEvent::Type::Parameter && event.parameter == Direction)
					m_direction = event.parameterValue;
			},
			[&](uint32_t begin, uint32_t end)
			{
				if (order == 0)
					return;
				RotationGains gains{};
				ambisonicsFuMaGains(order, m_direction < 0.5, gains);
				applyConversion(context, gains, channels, begin, end);
			});
	}
}
