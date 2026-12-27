// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/surroundpan.h"
#include "engine/graph/processor.h"

#include <array>
#include <cstdint>

namespace gnubase::engine::processors
{
	// Turns the sound field of an Ambisonics channel (#190, docs/features/surround.md, reference manual pp. 860-862):
	// yaw, pitch and roll are the directions the listener's head turns, so the field turns the other way. Changes glide
	// over g_glide frames. Channels that aren't Ambisonics' 4, 9, 16 or 25 pass unchanged.
	class AmbisonicsRotator : public graph::Processor
	{
	public:
		enum Parameter : uint8_t
		{
			Yaw,   // degrees, to the right
			Pitch, // degrees, up
			Roll,  // degrees, to the right shoulder
		};
		static constexpr uint32_t g_glide = 256;

		void process(const graph::ProcessContext& context) noexcept override;

	private:
		std::array<double, 3> m_angles{};
		RotationGains m_from = ambisonicsRotation(0.0, 0.0, 0.0);
		RotationGains m_to = m_from;
		uint32_t m_done = g_glide; // frames of the glide between them
		bool m_started = false;    // the first values apply at once
	};

	// Converts an Ambisonics channel between FuMa and AmbiX (#190, reference manual p. 869). Channels of the fourth
	// order, whose format has no FuMa channels, and others pass unchanged.
	class AmbisonicsConverter : public graph::Processor
	{
	public:
		enum Parameter : uint8_t
		{
			Direction, // 0: FuMa to AmbiX, 1: AmbiX to FuMa
		};

		void process(const graph::ProcessContext& context) noexcept override;

	private:
		double m_direction = 0.0;
	};
}
