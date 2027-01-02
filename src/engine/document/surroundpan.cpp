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

		// Whether a speaker is in one of the active Object Mode zones (p. 854); LFE is not in a zone and always
		// plays at its level.
		bool inActiveZone(Speaker speaker, uint8_t zones) noexcept
		{
			if (speaker == Speaker::Lfe)
				return true;
			const std::optional<ObjectZone> zone = objectZoneOf(speaker);
			return zone.has_value() && (zones & static_cast<uint8_t>(*zone)) != 0;
		}

		// The gains of a point in the room on a speaker layout: the height shares it between the bottom and the top,
		// then each of them between its rows from the rear to the front, and each row between its speakers from left to
		// right. Disabled speakers (p. 829) and those outside the active Object Mode zones (p. 854) are left out, so
		// the panning distributes their share over the others at constant power.
		void panToSpeakers(const std::vector<Speaker>& layout, const RoomPosition& at, const SurroundPan& settings,
			Gains& gains, const SpeakerStates& states) noexcept
		{
			const auto disabled = [&states, zones = settings.objectZones](Speaker speaker) noexcept
			{ return (states.at(speaker) & SpeakerStates::Disabled) != 0 || !inActiveZone(speaker, zones); };
			std::array<bool, 3> layers{};
			for (const Speaker speaker : layout)
				if (speaker != Speaker::Lfe && !disabled(speaker))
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
					if (speaker != Speaker::Lfe && !disabled(speaker) && isTop(speaker) == top)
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
						if (speaker != Speaker::Lfe && !disabled(speaker) && isTop(speaker) == top &&
							place(position.y) == row)
							gains[c] = std::sqrt(layerPower * depth.power[row] * across.power[place(position.x)]);
					}
				}
			}
		}

		// The real spherical harmonics (ACN order, SN3D) up to the fourth order in the direction of a point.
		void encodeDirection(const RoomPosition& at, Gains& gains) noexcept
		{
			// Ambisonics' axes: x to the front, y to the left, z up.
			const double length = std::sqrt((at.x * at.x) + (at.y * at.y) + (at.z * at.z));
			const double scale = length > 0.0 ? 1.0 / length : 0.0;
			const double x = at.y * scale;
			const double y = -at.x * scale;
			const double z = at.z * scale;
			const double r3 = std::sqrt(3.0);
			const double z2 = z * z;
			const double xy = x * y;
			const double xx = x * x;
			const double yy = y * y;
			gains = {1.0, y, z, x, r3 * xy, r3 * y * z, ((3.0 * z2) - 1.0) / 2.0, r3 * x * z, r3 / 2.0 * (xx - yy),
				std::sqrt(5.0 / 8.0) * y * ((3.0 * xx) - yy), std::sqrt(15.0) * xy * z,
				std::sqrt(3.0 / 8.0) * y * ((5.0 * z2) - 1.0), z * ((5.0 * z2) - 3.0) / 2.0,
				std::sqrt(3.0 / 8.0) * x * ((5.0 * z2) - 1.0), std::sqrt(15.0) / 2.0 * z * (xx - yy),
				std::sqrt(5.0 / 8.0) * x * (xx - (3.0 * yy)), std::sqrt(35.0) / 2.0 * xy * (xx - yy),
				std::sqrt(35.0 / 8.0) * z * y * ((3.0 * xx) - yy), std::sqrt(5.0) / 2.0 * xy * ((7.0 * z2) - 1.0),
				std::sqrt(5.0 / 8.0) * y * z * ((7.0 * z2) - 3.0), ((35.0 * z2 * z2) - (30.0 * z2) + 3.0) / 8.0,
				std::sqrt(5.0 / 8.0) * x * z * ((7.0 * z2) - 3.0),
				std::sqrt(5.0) / 4.0 * ((7.0 * z2) - 1.0) * (xx - yy),
				std::sqrt(35.0 / 8.0) * z * x * (xx - (3.0 * yy)),
				std::sqrt(35.0) / 8.0 * ((xx * xx) - (6.0 * xx * yy) + (yy * yy))};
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
			if (component < 9)
				return 2;
			return component < 16 ? 3 : 4;
		}
	}

	bool operator==(const SurroundPan& a, const SurroundPan& b)
	{
		const auto tie = [](const SurroundPan& pan)
		{
			return std::tie(pan.front, pan.height, pan.width, pan.rotation, pan.centerDistribution, pan.frontDivergence,
				pan.sideDivergence, pan.rearDivergence, pan.heightDivergence, pan.lfe, pan.sourceSize, pan.depth,
				pan.signalHeight, pan.tiltX, pan.tiltY, pan.elevation, pan.decoderFlipLeftRight,
				pan.decoderFlipFrontBack, pan.decoderFlipTopBottom, pan.decoderLfe, pan.decoderOutput,
				pan.decoderFrontFocus, pan.decoderOffFocus, pan.decoderSize, pan.decoderFollowHead, pan.decoderAzimuth,
				pan.decoderElevation, pan.decoderHeadphones, pan.decoderHeadTracking, pan.decoderYaw, pan.decoderPitch,
				pan.decoderRoll, pan.objectZones, pan.speakerSnap, pan.objectSize);
		};
		return tie(a) == tie(b);
	}

	bool operator==(const SpeakerStates& a, const SpeakerStates& b)
	{
		return a.flags == b.flags;
	}

	namespace
	{
		// The speakers' states (p. 829) on one source's gains: a muted or disabled speaker, and every speaker but the
		// soloed ones while any is soloed, go silent. Disabled speakers were left out of the panning already, and solo
		// and mute only silence, so the others keep their level.
		void applySpeakerStates(const std::vector<Speaker>& layout, const SpeakerStates& states, Gains& out) noexcept
		{
			const bool anySolo = states.anySolo(layout);
			for (size_t c = 0; c < layout.size(); ++c)
			{
				const uint8_t flags = states.at(layout[c]);
				if ((flags & (SpeakerStates::Mute | SpeakerStates::Disabled)) != 0 ||
					(anySolo && (flags & SpeakerStates::Solo) == 0))
					out[c] = 0.0;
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

	const char* objectZoneName(ObjectZone zone)
	{
		switch (zone)
		{
		case ObjectZone::Front:
			return "front";
		case ObjectZone::Rear:
			return "rear";
		case ObjectZone::Left:
			return "left";
		case ObjectZone::Right:
			return "right";
		}
		return "";
	}

	std::optional<ObjectZone> objectZoneFromName(const std::string& name)
	{
		for (const ObjectZone zone : {ObjectZone::Front, ObjectZone::Rear, ObjectZone::Left, ObjectZone::Right})
			if (name == objectZoneName(zone))
				return zone;
		return std::nullopt;
	}

	std::optional<ObjectZone> objectZoneOf(Speaker speaker)
	{
		if (speaker == Speaker::Lfe || static_cast<uint8_t>(speaker) >= static_cast<uint8_t>(Speaker::Acn0))
			return std::nullopt;
		const RoomPosition at = speakerPosition(speaker);
		if (at.y > 0.5)
			return ObjectZone::Front;
		if (at.y < -0.5)
			return ObjectZone::Rear;
		return at.x < 0.0 ? ObjectZone::Left : ObjectZone::Right;
	}

	RoomPosition sourcePosition(int channels, int source, double pan, const SurroundPan& settings) noexcept
	{
		// The source's extent along its own axes (pp. 817, 820): a mono source is a point, a stereo channel's sides
		// sit at opposite corners of it.
		double side = 0.0;
		if (channels == 2)
			side = source == 0 ? -1.0 : 1.0;
		double x = side * settings.width / 100.0;
		double y = side * settings.depth / 100.0;
		double z = side * settings.signalHeight / 100.0;
		// Rotate Signal turns it clockwise around the source's position (p. 823), then the two tilts turn it around
		// the source's own rear-front and left-right axes (p. 819).
		const double turn = settings.rotation * g_pi / 180.0;
		const double cosTurn = std::cos(turn);
		const double sinTurn = std::sin(turn);
		const double turnedX = (x * cosTurn) + (y * sinTurn);
		y = (y * cosTurn) - (x * sinTurn);
		x = turnedX;
		const double tiltY = settings.tiltY * g_pi / 180.0;
		const double tiltedX = (x * std::cos(tiltY)) - (z * std::sin(tiltY));
		z = (x * std::sin(tiltY)) + (z * std::cos(tiltY));
		x = tiltedX;
		const double tiltX = settings.tiltX * g_pi / 180.0;
		const double tiltedY = (y * std::cos(tiltX)) - (z * std::sin(tiltX));
		z = (y * std::sin(tiltX)) + (z * std::cos(tiltX));
		y = tiltedY;
		// Elevation off puts the source at the bottom, whatever its height says (p. 820).
		const double height = settings.elevation >= 0.5 ? settings.height : -1.0;
		return {pan + x, settings.front + y, height + z};
	}

	namespace
	{
		// Speaker Snap (p. 854): the closest active speaker to the source's position takes its whole power.
		void snapToClosestSpeaker(const std::vector<Speaker>& layout, const RoomPosition& at,
			const SurroundPan& settings, const SpeakerStates& states, Gains& gains) noexcept
		{
			const bool anySolo = states.anySolo(layout);
			size_t closest = layout.size();
			double closestDistance = 0.0;
			for (size_t c = 0; c < layout.size(); ++c)
			{
				const Speaker speaker = layout[c];
				if (speaker == Speaker::Lfe || !inActiveZone(speaker, settings.objectZones))
					continue;
				const uint8_t flags = states.at(speaker);
				if ((flags & (SpeakerStates::Mute | SpeakerStates::Disabled)) != 0 ||
					(anySolo && (flags & SpeakerStates::Solo) == 0))
					continue;
				const RoomPosition position = speakerPosition(speaker);
				const double dx = at.x - position.x;
				const double dy = at.y - position.y;
				const double dz = at.z - position.z;
				const double distance = (dx * dx) + (dy * dy) + (dz * dz);
				if (closest == layout.size() || distance < closestDistance)
				{
					closest = c;
					closestDistance = distance;
				}
			}
			if (closest < layout.size())
				gains[closest] = 1.0;
		}

		// Object Size (p. 854): shares the power between the point panning and an even share over the active
		// speakers, keeping the total power at 1.
		void spreadOverActiveSpeakers(const std::vector<Speaker>& layout, const SurroundPan& settings,
			const SpeakerStates& states, Gains& gains) noexcept
		{
			const double amount = std::clamp(settings.objectSize / 100.0, 0.0, 1.0);
			if (amount <= 0.0)
				return;
			size_t count = 0;
			for (const Speaker speaker : layout)
				if (speaker != Speaker::Lfe && inActiveZone(speaker, settings.objectZones) &&
					(states.at(speaker) & SpeakerStates::Disabled) == 0)
					++count;
			if (count == 0)
				return;
			const double share = 1.0 / static_cast<double>(count);
			for (size_t c = 0; c < layout.size(); ++c)
			{
				const Speaker speaker = layout[c];
				if (speaker == Speaker::Lfe || !inActiveZone(speaker, settings.objectZones) ||
					(states.at(speaker) & SpeakerStates::Disabled) != 0)
					continue;
				const double power = (gains[c] * gains[c] * (1.0 - amount)) + (amount * share);
				gains[c] = std::sqrt(power);
			}
		}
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
				// Ambisonics has no speakers to solo, mute or disable: the states don't apply.
				encode(at, found);
				for (size_t c = 1; c < found.size(); ++c)
					found[c] *= std::pow(1.0 - (settings.sourceSize / 100.0), static_cast<double>(orderOf(c)));
			}
			else
			{
				if (settings.speakerSnap)
				{
					snapToClosestSpeaker(layout, at, settings, speakerStates, found);
				}
				else
				{
					panToSpeakers(layout, at, settings, found, speakerStates);
					spreadOverActiveSpeakers(layout, settings, speakerStates, found);
				}
				for (size_t c = 0; c < layout.size(); ++c)
					if (layout[c] == Speaker::Lfe)
						found[c] = settings.lfe / 100.0 / std::sqrt(static_cast<double>(channels));
				applySpeakerStates(layout, speakerStates, found);
			}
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
		const double eSquared = e * e;
		const std::array<double, 5> weights = {1.0, e, ((3.0 * eSquared) - 1.0) / 2.0,
			e * ((5.0 * eSquared) - 3.0) / 2.0, ((35.0 * eSquared * eSquared) - (30.0 * eSquared) + 3.0) / 8.0};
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
				panToSpeakers(target, at, {}, panned, {});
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

	void ambisonicsFuMaGains(int order, bool toAmbiX, RotationGains& gains) noexcept
	{
		for (RotationGains::value_type& row : gains)
			row.fill(0.0f);
		if (order < 1 || order > 3)
		{
			for (size_t c = 0; c < gains.size(); ++c)
				gains[c][c] = 1.0f;
			return;
		}
		// FuMa channel order for orders 1 to 3: W X Y Z | R S T U V | K L M N O P Q, as ACN indices.
		constexpr std::array<size_t, 16> fuMaToAcn = {0, 3, 1, 2, 6, 7, 5, 8, 4, 12, 13, 11, 14, 10, 15, 9};
		// SN3D to FuMa (maxN, with W at -3 dB) per ACN component of orders 1 to 3: R (ACN 6) and K (ACN 12) are
		// already at their largest value, 1.
		const double sqrt8of5 = std::sqrt(8.0 / 5.0);
		const double threeOverSqrt5 = 3.0 / std::sqrt(5.0);
		const double threeSqrt10Over8 = 3.0 * std::sqrt(10.0) / 8.0;
		const std::array<double, 16> sn3dToFuMa = {1.0 / std::sqrt(2.0), 1.0, 1.0, 1.0, 2.0 / std::sqrt(3.0),
			2.0 / std::sqrt(3.0), 1.0, 2.0 / std::sqrt(3.0), 2.0 / std::sqrt(3.0), sqrt8of5, threeOverSqrt5,
			threeSqrt10Over8, 1.0, threeSqrt10Over8, threeOverSqrt5, sqrt8of5};
		const auto count = static_cast<size_t>(order + 1) * static_cast<size_t>(order + 1);
		for (size_t fuMa = 0; fuMa < count; ++fuMa)
		{
			const size_t acn = fuMaToAcn[fuMa];
			if (toAmbiX)
				gains[acn][fuMa] = static_cast<float>(1.0 / sn3dToFuMa[acn]);
			else
				gains[fuMa][acn] = static_cast<float>(sn3dToFuMa[acn]);
		}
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
		// The components are projected onto each other over directions that integrate products of the fourth order
		// exactly: Gauss-Legendre points in height, even steps around.
		constexpr std::array<double, 5> heights = {
			-0.906179845938664, -0.538469310105683, 0.0, 0.538469310105683, 0.906179845938664};
		constexpr std::array<double, 5> shares = {
			0.236926885056189, 0.478628670499366, 0.568888888888889, 0.478628670499366, 0.236926885056189};
		constexpr int steps = 10;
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

	RoomPosition ambisonicsHeadDirection(double yaw, double pitch, double roll) noexcept
	{
		const double toRadians = g_pi / 180.0;
		const auto turn = [](double& a, double& b, double angle) noexcept
		{
			const double old = a;
			a = (a * std::cos(angle)) - (b * std::sin(angle));
			b = (old * std::sin(angle)) + (b * std::cos(angle));
		};
		RoomPosition at{0.0, 1.0, 0.0};
		turn(at.z, at.x, roll * toRadians);
		turn(at.z, at.y, -pitch * toRadians);
		turn(at.x, at.y, -yaw * toRadians);
		return at;
	}

	RotationGains ambisonicsFocus(const RoomPosition& axis, double size, double offGain) noexcept
	{
		const double length = std::sqrt((axis.x * axis.x) + (axis.y * axis.y) + (axis.z * axis.z));
		const RoomPosition unit = length > 0.0 ? RoomPosition{axis.x / length, axis.y / length, axis.z / length}
											   : RoomPosition{0.0, 1.0, 0.0};
		const double cosine = std::cos(std::clamp(size, 0.0, 180.0) * g_pi / 180.0);
		// An orthonormal pair around the sector's axis, to walk the circles around it.
		const auto cross = [](RoomPosition a, RoomPosition b)
		{ return RoomPosition{(a.y * b.z) - (a.z * b.y), (a.z * b.x) - (a.x * b.z), (a.x * b.y) - (a.y * b.x)}; };
		const auto normalized = [](RoomPosition a)
		{
			const double len = std::sqrt((a.x * a.x) + (a.y * a.y) + (a.z * a.z));
			return RoomPosition{a.x / len, a.y / len, a.z / len};
		};
		const RoomPosition first =
			normalized(cross(unit, std::abs(unit.z) < 0.9 ? RoomPosition{0.0, 0.0, 1.0} : RoomPosition{1.0, 0.0, 0.0}));
		const RoomPosition second = cross(unit, first);
		// The sector alone: Gauss-Legendre points over its heights from cos(size) to 1, even steps around its axis.
		// Products of the fourth order's components are polynomials of degree 8, which five points and ten steps
		// integrate exactly.
		constexpr std::array<double, 5> heights = {
			-0.906179845938664, -0.538469310105683, 0.0, 0.538469310105683, 0.906179845938664};
		constexpr std::array<double, 5> shares = {
			0.236926885056189, 0.478628670499366, 0.568888888888889, 0.478628670499366, 0.236926885056189};
		constexpr int steps = 10;
		const double halfArc = (1.0 - cosine) / 2.0;
		std::array<std::array<double, g_maxFormatSpeakers>, g_maxFormatSpeakers> sums{};
		for (size_t h = 0; h < heights.size(); ++h)
		{
			const double height = (0.5 * (1.0 + cosine)) + (halfArc * heights[h]);
			const double around = std::sqrt(std::max(0.0, 1.0 - (height * height)));
			for (int step = 0; step < steps; ++step)
			{
				const double azimuth = (step + 0.5) / steps * 2.0 * g_pi;
				const double sideways = std::cos(azimuth) * around;
				const double forward = std::sin(azimuth) * around;
				const RoomPosition at{(sideways * first.x) + (forward * second.x) + (height * unit.x),
					(sideways * first.y) + (forward * second.y) + (height * unit.y),
					(sideways * first.z) + (forward * second.z) + (height * unit.z)};
				Gains encoded{};
				encodeDirection(at, encoded);
				for (size_t to = 0; to < sums.size(); ++to)
					for (size_t from = 0; from < sums.size(); ++from)
						sums[to][from] += shares[h] * halfArc / 2.0 / steps *
							((2.0 * static_cast<double>(orderOf(to))) + 1.0) * encoded[to] * encoded[from];
			}
		}
		// Off-Focus everywhere plus the sector raised from it to 1.
		RotationGains gains{};
		const double rest = 1.0 - offGain;
		for (size_t to = 0; to < gains.size(); ++to)
			for (size_t from = 0; from < gains.size(); ++from)
			{
				const double value = (to == from ? offGain : 0.0) + (rest * sums[to][from]);
				gains[to][from] = std::abs(value) < 1e-9 ? 0.0f : static_cast<float>(value);
			}
		return gains;
	}
}
