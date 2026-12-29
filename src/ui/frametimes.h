// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

// How long the UI's frames take, and what for (#3177): the shell keeps the last ones, and MCP's ui_frames reads them.
namespace gnubase::ui
{
	// The steps of the shell that drew at least one window.
	class FrameTimes
	{
	public:
		using Clock = std::chrono::steady_clock;

		// How long a frame spent on its parts, in milliseconds.
		struct Frame
		{
			double period = 0.0; // since the frame before it began; 0 for the first
			double input = 0.0;  // the window system's events and their listeners
			double tasks = 0.0;  // posted work, periodic and step tasks: engine events, watched values
			double update = 0.0; // RmlUi's style and layout, and the tasks after it
			double draw = 0.0;   // building and handing over the drawing, with the wait for vsync
		};

		static constexpr size_t g_kept = 600;

		void add(Clock::time_point begin, Frame frame)
		{
			if (m_count > 0)
				frame.period = std::chrono::duration<double, std::milli>(begin - m_last).count();
			m_last = begin;
			if (m_frames.size() < g_kept)
				m_frames.push_back(frame);
			else
				m_frames[m_count % g_kept] = frame;
			++m_count;
		}

		void clear()
		{
			m_frames.clear();
			m_count = 0;
		}

		// All since the start or clear.
		uint64_t count() const { return m_count; }
		// The last g_kept ones, in no order.
		const std::vector<Frame>& frames() const { return m_frames; }

	private:
		std::vector<Frame> m_frames;
		uint64_t m_count = 0;
		Clock::time_point m_last;
	};
}
