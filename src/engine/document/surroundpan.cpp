// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/surroundpan.h"

#include <algorithm>
#include <cmath>
#include <tuple>

namespace gnubase::engine
{
	namespace
	{
		constexpr double g_pi = 3.14159265358979323846;

		using Gains = std::array<double, g_maxFormatSpeakers>;

		bool isTop(Speaker speaker)
		{
			return speakerPosition(speaker).z > 0.0;
		}

		// How a source between two neighbors is shared, with constant power: the gains at one and the other, for t from
		// 0 (at the first) to 1 (at the second). Divergence moves the power towards an even share of count places.
		struct Share
		{
			std::array<double, 3> power{};

			void place(double position, const std::array<bool, 3>& has) noexcept
			{
				// The places are at -1, 0 and 1.
				int first = -1;
				int last = -1;
				for (int i = 0; i < 3; ++i)
					if (has[static_cast<size_t>(i)])
					{
						first = first < 0 ? i : first;
						last = i;
					}
				if (first < 0)
					return;
				position = std::clamp(position, first - 1.0, last - 1.0);
				int below = first;
				for (int i = first; i <= last; ++i)
					if (has[static_cast<size_t>(i)] && i - 1.0 <= position)
						below = i;
				int above = last;
				for (int i = last; i >= first; --i)
					if (has[static_cast<size_t>(i)] && i - 1.0 >= position)
						above = i;
				if (above == below)
				{
					power[static_cast<size_t>(below)] = 1.0;
					return;
				}
				const double t = (position - (below - 1.0)) / (above - below);
				const double toAbove = std::sin(t * g_pi / 2.0);
				power[static_cast<size_t>(above)] = toAbove * toAbove;
				power[static_cast<size_t>(below)] = 1.0 - (toAbove * toAbove);
			}

			void diverge(double percent, const std::array<bool, 3>& has) noexcept
			{
				const auto count = static_cast<double>(std::count(has.begin(), has.end(), true));
				const double amount = percent / 100.0;
				for (size_t i = 0; i < power.size(); ++i)
					if (has[i])
						power[i] = (power[i] * (1.0 - amount)) + (amount / count);
			}
		};

		size_t place(double coordinate) noexcept
		{
			return static_cast<size_t>(std::lround(coordinate) + 1);
		}

		// The gains of a point in the room on a speaker layout: the height shares it between the bottom and the top,
		// then each of them between its rows from the rear to the front, and each row between its speakers from left to
		// right.
		void panToSpeakers(const std::vector<Speaker>& layout, const RoomPosition& at, const SurroundPan& settings,
			Gains& gains) noexcept
		{
			std::array<bool, 3> layers{};
			for (const Speaker speaker : layout)
				if (speaker != Speaker::Lfe)
					layers[isTop(speaker) ? 2 : 1] = true;
			Share height;
			// The bottom and the top are the neighbors 0 and 1; there is nothing below.
			height.place(at.z, layers);
			height.diverge(settings.heightDivergence, layers);
			for (const bool top : {false, true})
			{
				const double layerPower = height.power[top ? 2 : 1];
				if (layerPower <= 0.0)
					continue;
				std::array<std::array<bool, 3>, 3> speakers{}; // by row (rear, side, front) and place in it
				std::array<bool, 3> rows{};
				for (const Speaker speaker : layout)
					if (speaker != Speaker::Lfe && isTop(speaker) == top)
					{
						const RoomPosition position = speakerPosition(speaker);
						speakers[place(position.y)][place(position.x)] = true;
						rows[place(position.y)] = true;
					}
				Share depth;
				depth.place(at.y, rows);
				depth.diverge(settings.sideDivergence, rows);
				for (size_t row = 0; row < rows.size(); ++row)
				{
					if (!rows[row] || depth.power[row] <= 0.0)
						continue;
					Share across;
					across.place(at.x, speakers[row]);
					std::array<double, 3> amplitudes{};
					// Center distribution (p. 827): part of C comes from the phantom image between L and R.
					const bool distributes = row == 2 && !top && settings.centerDistribution > 0.0 &&
						speakers[row] == std::array<bool, 3>{true, true, true};
					if (distributes)
					{
						const double angle = settings.centerDistribution / 100.0 * g_pi / 2.0;
						const double center = std::sqrt(across.power[1]);
						const double side = center * std::sin(angle) * std::sqrt(0.5);
						amplitudes = {std::sqrt(across.power[0]) + side, center * std::cos(angle),
							std::sqrt(across.power[2]) + side};
						double sum = 0.0;
						for (const double amplitude : amplitudes)
							sum += amplitude * amplitude;
						for (size_t i = 0; i < amplitudes.size(); ++i)
							across.power[i] = amplitudes[i] * amplitudes[i] / sum;
					}
					// The side speakers between the front and the rear row diverge halfway between those.
					double divergence = (settings.frontDivergence + settings.rearDivergence) / 2.0;
					if (row != 1)
						divergence = row == 2 ? settings.frontDivergence : settings.rearDivergence;
					across.diverge(divergence, speakers[row]);
					for (size_t c = 0; c < layout.size(); ++c)
					{
						const Speaker speaker = layout[c];
						const RoomPosition position = speakerPosition(speaker);
						if (speaker != Speaker::Lfe && isTop(speaker) == top && place(position.y) == row)
							gains[c] = std::sqrt(layerPower * depth.power[row] * across.power[place(position.x)]);
					}
				}
			}
		}

		// The real spherical harmonics (ACN order, SN3D) up to the third order in the direction of a point.
		void encodeDirection(const RoomPosition& at, Gains& gains) noexcept
		{
			// Ambisonics' axes: x to the front, y to the left, z up.
			const double length = std::sqrt((at.x * at.x) + (at.y * at.y) + (at.z * at.z));
			const double scale = length > 0.0 ? 1.0 / length : 0.0;
			const double x = at.y * scale;
			const double y = -at.x * scale;
			const double z = at.z * scale;
			const double r3 = std::sqrt(3.0);
			gains = {1.0, y, z, x, r3 * x * y, r3 * y * z, ((3.0 * z * z) - 1.0) / 2.0, r3 * x * z,
				r3 / 2.0 * ((x * x) - (y * y)), std::sqrt(5.0 / 8.0) * y * ((3.0 * x * x) - (y * y)),
				std::sqrt(15.0) * x * y * z, std::sqrt(3.0 / 8.0) * y * ((5.0 * z * z) - 1.0),
				z * ((5.0 * z * z) - 3.0) / 2.0, std::sqrt(3.0 / 8.0) * x * ((5.0 * z * z) - 1.0),
				std::sqrt(15.0) / 2.0 * z * ((x * x) - (y * y)), std::sqrt(5.0 / 8.0) * x * ((x * x) - (3.0 * y * y))};
		}

		// The components of a source at a point in the room. Closer to the listener than the walls, its direction
		// fades, and at the listener only the first component is left.
		void encode(const RoomPosition& at, Gains& gains) noexcept
		{
			encodeDirection(at, gains);
			const double reach = std::min(1.0, std::max({std::abs(at.x), std::abs(at.y), std::abs(at.z)}));
			for (size_t i = 1; i < gains.size(); ++i)
				gains[i] *= reach;
		}

		// The order of an Ambisonics component.
		size_t orderOf(size_t component) noexcept
		{
			if (component == 0)
				return 0;
			if (component < 4)
				return 1;
			return component < 9 ? 2 : 3;
		}
	}

	bool operator==(const SurroundPan& a, const SurroundPan& b)
	{
		const auto tie = [](const SurroundPan& pan)
		{
			return std::tie(pan.front, pan.height, pan.width, pan.rotation, pan.centerDistribution, pan.frontDivergence,
				pan.sideDivergence, pan.rearDivergence, pan.heightDivergence, pan.lfe, pan.sourceSize);
		};
		return tie(a) == tie(b);
	}

	bool operator==(const SpeakerStates& a, const SpeakerStates& b)
	{
		return a.flags == b.flags;
	}

	namespace
	{
		// The speakers' states (p. 829) on one source's gains: a muted speaker, and every speaker but the soloed ones
		// while any is soloed, go silent; a disabled speaker's share is distributed to the speakers that still play, at
		// constant power, in proportion to what they already get, or evenly where none of them gets anything. LFE
		// takes no part in the power, as the panning itself doesn't.
		void applySpeakerStates(const std::vector<Speaker>& layout, const SpeakerStates& states, Gains& out) noexcept
		{
			const bool anySolo = states.anySolo(layout);
			const auto audible = [&](size_t c) noexcept
			{
				const uint8_t flags = states.at(layout[c]);
				return (flags & SpeakerStates::Mute) == 0 && (flags & SpeakerStates::Disabled) == 0 &&
					(!anySolo || (flags & SpeakerStates::Solo) != 0);
			};
			double disabledPower = 0.0;
			for (size_t c = 0; c < layout.size(); ++c)
				if (layout[c] != Speaker::Lfe && (states.at(layout[c]) & SpeakerStates::Disabled) != 0)
					disabledPower += static_cast<double>(out[c]) * out[c];
			double alivePower = 0.0;
			size_t aliveCount = 0;
			for (size_t c = 0; c < layout.size(); ++c)
			{
				if (!audible(c))
					out[c] = 0.0f;
				else if (layout[c] != Speaker::Lfe)
				{
					alivePower += static_cast<double>(out[c]) * out[c];
					++aliveCount;
				}
			}
			if (disabledPower <= 0.0 || aliveCount == 0)
				return;
			if (alivePower > 0.0)
			{
				const double scale = std::sqrt((alivePower + disabledPower) / alivePower);
				for (size_t c = 0; c < layout.size(); ++c)
					if (audible(c) && layout[c] != Speaker::Lfe)
						out[c] = static_cast<float>(out[c] * scale);
			}
			else
			{
				const double each = std::sqrt(disabledPower / static_cast<double>(aliveCount));
				for (size_t c = 0; c < layout.size(); ++c)
					if (audible(c) && layout[c] != Speaker::Lfe)
						out[c] = static_cast<float>(each);
			}
		}
	}

	RoomPosition speakerPosition(Speaker speaker)
	{
		switch (speaker)
		{
		case Speaker::M:
		case Speaker::C:
			return {0.0, 1.0, 0.0};
		case Speaker::L:
			return {-1.0, 1.0, 0.0};
		case Speaker::R:
			return {1.0, 1.0, 0.0};
		case Speaker::Ls:
			return {-1.0, -1.0, 0.0};
		case Speaker::Rs:
			return {1.0, -1.0, 0.0};
		case Speaker::Cs:
			return {0.0, -1.0, 0.0};
		case Speaker::Sl:
			return {-1.0, 0.0, 0.0};
		case Speaker::Sr:
			return {1.0, 0.0, 0.0};
		case Speaker::Tfl:
			return {-1.0, 1.0, 1.0};
		case Speaker::Tfr:
			return {1.0, 1.0, 1.0};
		case Speaker::Tsl:
			return {-1.0, 0.0, 1.0};
		case Speaker::Tsr:
			return {1.0, 0.0, 1.0};
		case Speaker::Tbl:
			return {-1.0, -1.0, 1.0};
		case Speaker::Tbr:
			return {1.0, -1.0, 1.0};
		default:
			return {};
		}
	}

	RoomPosition sourcePosition(int channels, int source, double pan, const SurroundPan& settings) noexcept
	{
		const double width = channels == 2 ? settings.width / 100.0 : 0.0;
		const double angle = settings.rotation * g_pi / 180.0;
		const double side = source == 0 ? -width : width;
		return {pan + (side * std::cos(angle)), settings.front - (side * std::sin(angle)), settings.height};
	}

	void surroundGains(ChannelFormat destination, int channels, double pan, const SurroundPan& settings,
		SurroundGains& gains, const SpeakerStates& speakerStates) noexcept
	{
		const std::vector<Speaker>& layout = speakers(destination);
		const bool ambisonics = ambisonicsOrder(destination) > 0;
		for (int source = 0; source < std::min(channels, 2); ++source)
		{
			std::array<float, g_maxFormatSpeakers>& out = gains[static_cast<size_t>(source)];
			const RoomPosition at = sourcePosition(channels, source, pan, settings);
			Gains found{};
			if (ambisonics)
			{
				encode(at, found);
				for (size_t c = 1; c < found.size(); ++c)
					found[c] *= std::pow(1.0 - (settings.sourceSize / 100.0), static_cast<double>(orderOf(c)));
			}
			else
			{
				panToSpeakers(layout, at, settings, found);
				for (size_t c = 0; c < layout.size(); ++c)
					if (layout[c] == Speaker::Lfe)
						found[c] = settings.lfe / 100.0 / std::sqrt(static_cast<double>(channels));
			}
			applySpeakerStates(layout, speakerStates, found);
			for (size_t c = 0; c < out.size(); ++c)
				out[c] = static_cast<float>(found[c]);
		}
	}


	std::vector<float> ambisonicsGains(ChannelFormat from, ChannelFormat to)
	{
		const std::vector<Speaker>& source = speakers(from);
		const std::vector<Speaker>& target = speakers(to);
		std::vector<float> gains(source.size() * target.size(), 0.0f);
		const auto gain = [&](size_t t, size_t s) -> float& { return gains[(t * source.size()) + s]; };
		const int order = ambisonicsOrder(from);
		if (order > 0 && ambisonicsOrder(to) > 0)
		{
			for (size_t c = 0; c < std::min(source.size(), target.size()); ++c)
				gain(c, c) = 1.0f;
			return gains;
		}
		if (order == 0)
		{
			for (size_t s = 0; s < source.size(); ++s)
			{
				Gains encoded{};
				encode(speakerPosition(source[s]), encoded);
				for (size_t t = 0; t < target.size(); ++t)
					gain(t, s) = static_cast<float>(encoded[t]);
			}
			return gains;
		}
		if (to == ChannelFormat::Mono)
		{
			gain(0, 0) = 1.0f;
			return gains;
		}

		// The max-rE weights: the Legendre polynomials at the cosine of 137.9 degrees / (order + 1.51).
		const double e = std::cos(137.9 / (order + 1.51) * g_pi / 180.0);
		const std::array<double, 4> weights = {
			1.0, e, ((3.0 * e * e) - 1.0) / 2.0, ((5.0 * e * e * e) - (3.0 * e)) / 2.0};
		constexpr int azimuths = 72;
		constexpr int elevations = 36;
		std::vector<double> decoder(gains.size(), 0.0);
		std::vector<std::pair<double, Gains>> directions; // with the share of the sphere each stands for
		directions.reserve(static_cast<size_t>(azimuths) * elevations);
		for (int e2 = 0; e2 < elevations; ++e2)
			for (int a = 0; a < azimuths; ++a)
			{
				const double elevation = ((e2 + 0.5) / elevations * g_pi) - (g_pi / 2.0);
				const double azimuth = (a + 0.5) / azimuths * 2.0 * g_pi;
				RoomPosition at{std::sin(azimuth) * std::cos(elevation), std::cos(azimuth) * std::cos(elevation),
					std::sin(elevation)};
				// Out to the wall of the room that the direction meets.
				const double reach = std::max({std::abs(at.x), std::abs(at.y), std::abs(at.z)});
				at = {at.x / reach, at.y / reach, at.z / reach};
				const double share =
					std::cos(elevation) * std::sin(g_pi / elevations / 2.0) / static_cast<double>(azimuths);
				Gains encoded{};
				encodeDirection(at, encoded);
				Gains panned{};
				panToSpeakers(target, at, {}, panned);
				for (size_t t = 0; t < target.size(); ++t)
					for (size_t s = 0; s < source.size(); ++s)
					{
						const size_t degree = orderOf(s);
						decoder[(t * source.size()) + s] += share * panned[t] * weights[degree] *
							((2.0 * static_cast<double>(degree)) + 1.0) * encoded[s];
					}
				directions.emplace_back(share, encoded);
			}
		double power = 0.0;
		for (const auto& [share, encoded] : directions)
			for (size_t t = 0; t < target.size(); ++t)
			{
				double sum = 0.0;
				for (size_t s = 0; s < source.size(); ++s)
					sum += decoder[(t * source.size()) + s] * encoded[s];
				power += share * sum * sum;
			}
		for (size_t i = 0; i < gains.size(); ++i)
			// Components that a symmetrical layout cancels are rounding errors.
			gains[i] = std::abs(decoder[i]) < 1e-9 ? 0.0f : static_cast<float>(decoder[i] / std::sqrt(power));
		return gains;
	}

	RotationGains ambisonicsRotation(double yaw, double pitch, double roll) noexcept
	{
		const double toRadians = g_pi / 180.0;
		// Where a direction of the room is for the head: the head's turns undone in their order.
		const auto turned = [&](RoomPosition at) noexcept
		{
			const auto turn = [](double& a, double& b, double angle)
			{
				const double old = a;
				a = (a * std::cos(angle)) - (b * std::sin(angle));
				b = (old * std::sin(angle)) + (b * std::cos(angle));
			};
			turn(at.x, at.y, yaw * toRadians);
			turn(at.z, at.y, pitch * toRadians);
			turn(at.z, at.x, -roll * toRadians);
			return at;
		};
		// The components are projected onto each other over directions that integrate products of the third order
		// exactly: Gauss-Legendre points in height, even steps around.
		constexpr std::array<double, 4> heights = {
			-0.8611363115940526, -0.3399810435848563, 0.3399810435848563, 0.8611363115940526};
		constexpr std::array<double, 4> shares = {
			0.3478548451374538, 0.6521451548625461, 0.6521451548625461, 0.3478548451374538};
		constexpr int steps = 8;
		std::array<std::array<double, g_maxFormatSpeakers>, g_maxFormatSpeakers> sums{};
		for (size_t h = 0; h < heights.size(); ++h)
			for (int step = 0; step < steps; ++step)
			{
				const double azimuth = (step + 0.5) / steps * 2.0 * g_pi;
				const double around = std::sqrt(1.0 - (heights[h] * heights[h]));
				const RoomPosition at{std::sin(azimuth) * around, std::cos(azimuth) * around, heights[h]};
				Gains before{};
				Gains after{};
				encodeDirection(at, before);
				encodeDirection(turned(at), after);
				for (size_t to = 0; to < sums.size(); ++to)
					for (size_t from = 0; from < sums.size(); ++from)
						if (orderOf(to) == orderOf(from))
							sums[to][from] += shares[h] / 2.0 / steps *
								((2.0 * static_cast<double>(orderOf(from))) + 1.0) * after[to] * before[from];
			}
		RotationGains gains{};
		for (size_t to = 0; to < sums.size(); ++to)
			for (size_t from = 0; from < sums.size(); ++from)
				gains[to][from] = std::abs(sums[to][from]) < 1e-9 ? 0.0f : static_cast<float>(sums[to][from]);
		return gains;
	}
}
