// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <type_traits>
#include <utility>

// The horizontal zoom and scroll of an editor's timeline, as the project window's (reference manual p. 101): the
// list editor (#719, #2321) and the audio part editor (#146). It shows a stretch within the base range, at least the
// minimum length and at most the whole range; a length of 0 shows the whole base range and follows it as it grows.
// Positions are in the caller's units: ticks (integers) or seconds (doubles).
namespace gnubase::ui
{
	template <typename T> class TimelineZoom
	{
	public:
		// A drag down or up in the ruler zooms by 2 per this many dp; Ctrl (Cmd) and the wheel zoom by this factor per
		// line, Shift and the wheel scroll by this fraction of what shows per line.
		static constexpr double g_zoomDrag = 40.0;
		static constexpr double g_wheelZoom = 1.25;
		static constexpr double g_wheelScroll = 0.1;

		// The base range to show from, and the least stretch, within it.
		void setRange(T baseFrom, T baseTo, T minLength)
		{
			m_baseFrom = baseFrom;
			constexpr T smallest = std::is_integral_v<T> ? T{1} : static_cast<T>(0.001);
			m_baseTo = std::max(baseTo, baseFrom + smallest);
			m_minLength = minLength;
			fit();
		}

		// Recomputes the shown stretch from the view and the base range, as when the base range changes.
		void fit()
		{
			const T whole = m_baseTo - m_baseFrom;
			T length = whole;
			if (m_viewLength > T{0})
				length = std::clamp(m_viewLength, std::min(m_minLength, whole), whole);
			m_from = std::clamp(m_viewStart, m_baseFrom, m_baseTo - length);
			m_to = m_from + length;
		}

		// Shows length long from at placed at fraction of the width, within the base range; returns whether the shown
		// stretch changed.
		bool showRange(double at, double fraction, double length)
		{
			const double whole = static_cast<double>(m_baseTo - m_baseFrom);
			const double minimum = std::min(static_cast<double>(m_minLength), whole);
			m_viewLength = rounded(std::clamp(length, minimum, whole));
			m_viewStart = rounded(at - (fraction * static_cast<double>(m_viewLength)));
			if (m_viewLength >= m_baseTo - m_baseFrom)
				m_viewLength = T{0}; // the whole base range, also once it grows
			const std::pair<T, T> before{m_from, m_to};
			fit();
			return before != std::pair<T, T>{m_from, m_to};
		}

		// Zooms by the factor, above 1 out, so that at stays at fraction of the width; returns whether the shown
		// stretch changed.
		bool zoomAround(double factor, double at, double fraction)
		{
			return showRange(at, fraction, static_cast<double>(m_to - m_from) * factor);
		}

		T from() const { return m_from; }
		T to() const { return m_to; }
		T length() const { return m_to - m_from; }

	private:
		static T rounded(double value)
		{
			if constexpr (std::is_integral_v<T>)
				return static_cast<T>(std::llround(value));
			else
				return static_cast<T>(value);
		}

		T m_baseFrom{};
		T m_baseTo{1};
		T m_minLength{};
		T m_viewStart{}; // from where, and how long the view shows, 0 for the whole base range
		T m_viewLength{};
		T m_from{};
		T m_to{1};
	};
}
