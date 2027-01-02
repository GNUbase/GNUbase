// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/channelformat.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// The surround panner (#188, #190, docs/features/surround.md, reference manual pp. 814-829, 857): where in the room a
// mono or stereo channel plays, on a destination in a surround, 3D or Ambisonics format.
namespace gnubase::engine
{
	// The speaker zones of the panner's Object Mode (reference manual p. 854): the four walls of the room as seen from
	// above, which its speaker buttons and squares stand for. A zone is active when its bit is in
	// SurroundPan::objectZones.
	enum class ObjectZone : uint8_t
	{
		Front = 1 << 0,
		Rear = 1 << 1,
		Left = 1 << 2,
		Right = 1 << 3,
	};
	inline constexpr uint8_t g_objectZonesAll = 0x0f;

	// "front", "rear", "left" and "right"; null for another value.
	const char* objectZoneName(ObjectZone zone);
	std::optional<ObjectZone> objectZoneFromName(const std::string& name);
	// The zone a speaker belongs to; null for LFE, which is none.
	std::optional<ObjectZone> objectZoneOf(Speaker speaker);

	// The surround panner's settings; its left-right position is the channel's pan (Channel::pan). The room is a box:
	// left to right, rear to front and bottom to top from -1 to 1, with the listener at 0, 0, 0 and the speakers on its
	// walls. Percentages from 0 to 100.
	struct SurroundPan
	{
		double front = 1.0;    // -1 the rear, 1 the front
		double height = 0.0;   // 0 ear level, 1 the top speakers; below 0 only Ambisonics has anything
		double width = 100.0;  // how far apart a stereo channel's sides are
		double rotation = 0.0; // degrees, -180 to 180: turns a stereo channel's sides clockwise around its position
		double centerDistribution = 0.0; // how much of C goes to L and R instead
		double frontDivergence = 0.0;    // how evenly a source spreads over the front speakers, wherever it is,
		double sideDivergence = 0.0;     // over the front and the rear,
		double rearDivergence = 0.0;     // over the rear speakers
		double heightDivergence = 0.0;   // and over the bottom and the top
		double lfe = 0.0;                // the level of the LFE channel
		double sourceSize = 0.0;         // Ambisonics: how diffuse the source is
		// Ambisonics: the perceived size of the sound field (p. 857). The smaller it is, the farther the source plays
		// from the listener and the quieter, by the inverse of that distance, which pannerFieldDistance gives.
		double fieldSize = 100.0;
		// The Ambisonics decoder's settings, which decode an Ambisonics channel into a speaker destination
		// (reference manual pp. 858-861). Flags are 0 or 1.
		double decoderFlipLeftRight = 0.0;
		double decoderFlipFrontBack = 0.0;
		double decoderFlipTopBottom = 0.0;
		double decoderLfe = 0.0;        // % of the low-passed mean of the non-LFE channels into the LFE output
		double decoderOutput = 0.0;     // dB
		double decoderFrontFocus = 0.0; // Front Focus on
		double decoderOffFocus = -6.0;  // dB, for directions outside the sector
		double decoderSize = 90.0;      // degrees, the sector's half angle
		double decoderFollowHead = 0.0;
		double decoderAzimuth = 0.0;    // degrees, 0 front
		double decoderElevation = 0.0;  // degrees, 0 ear level
		double decoderHeadphones = 0.0; // binaural decoding with the built-in HRTF set on a stereo destination
		// The head-locked signal (reference manual pp. 861, 865): the gain in percent of what the channel's
		// decoderSideChain sends into the decoder's side-chain input, which the decoder adds to its output unturned.
		double decoderHeadLock = 100.0;
		// Head tracking (reference manual pp. 860-863): whether the decoder turns the field by the head tracking
		// orientation, and otherwise by its own yaw, pitch and roll in degrees.
		double decoderHeadTracking = 0.0;
		double decoderYaw = 0.0;
		double decoderPitch = 0.0;
		double decoderRoll = 0.0;
		// The Object Mode's settings (p. 854). objectZones is a mask of ObjectZone bits: only speakers in an active
		// zone play. speakerSnap puts each source on the closest active speaker, full on, and turns objectSize off; it
		// spreads the source over the active speakers, from point panning at 0 to an even share at 100 %.
		uint8_t objectZones = g_objectZonesAll;
		bool speakerSnap = false;
		double objectSize = 0.0;
	};

	bool operator==(const SurroundPan& a, const SurroundPan& b);

	// The room's radius in metres, which is the distance from the listener to a source that the panner's Field Size
	// of 100 % plays (p. 857).
	inline constexpr double g_pannerRoomRadius = 10.0;

	// The distance from the listener to a source of the panner, in metres (p. 857): the room's radius at a Field Size
	// of 100 %, and farther as the field shrinks, by the inverse of the field's size. Real-time safe.
	double pannerFieldDistance(const SurroundPan& settings) noexcept;

	// A destination speaker's state in the panner's window (reference manual p. 829): soloed, muted or disabled, as
	// flags, one per Speaker. Not automatable. A disabled speaker gets no audio; the panning leaves it out, so its
	// share goes to the other speakers at constant power. While any speaker is soloed, only the soloed ones play.
	// Ambisonics has no speakers: its states don't apply.
	struct SpeakerStates
	{
		enum Flag : uint8_t
		{
			Solo = 1,
			Mute = 2,
			Disabled = 4,
		};

		std::array<uint8_t, g_speakerCount> flags{};

		uint8_t& at(Speaker speaker) noexcept { return flags[static_cast<size_t>(speaker)]; }
		uint8_t at(Speaker speaker) const noexcept { return flags[static_cast<size_t>(speaker)]; }
		bool anySolo(const std::vector<Speaker>& layout) const noexcept
		{
			return std::any_of(
				layout.begin(), layout.end(), [this](Speaker speaker) { return (at(speaker) & Solo) != 0; });
		}
	};

	bool operator==(const SpeakerStates& a, const SpeakerStates& b);

	// The gains of up to two source channels in up to g_maxFormatSpeakers destination channels.
	using SurroundGains = std::array<std::array<float, g_maxFormatSpeakers>, 2>;

	// Where a speaker is in the room; the center of the front for M, nothing for LFE and Ambisonics components.
	struct RoomPosition
	{
		double x = 0.0;
		double y = 0.0;
		double z = 0.0;
	};
	RoomPosition speakerPosition(Speaker speaker);

	// Where a mono (channels 1) or stereo (2) channel's source, 0 or 1, is at pan with the settings; possibly outside
	// of the room, which plays on its wall.
	RoomPosition sourcePosition(int channels, int source, double pan, const SurroundPan& settings) noexcept;

	// The gains of a mono (channels 1) or stereo (2) channel at pan with the settings, in the destination's channels.
	// The power of a source over all speakers but LFE is 1 (constant power panning, p. 814) and in Ambisonics that of
	// the omnidirectional component. The speakers' states (p. 829) mute and solo destination speakers, and a disabled
	// speaker is left out of the panning so the others keep the power; Ambisonics ignores them. Real-time safe.
	void surroundGains(ChannelFormat destination, int channels, double pan, const SurroundPan& settings,
		SurroundGains& gains, const SpeakerStates& speakerStates = {}) noexcept;

	// Encodes and decodes Ambisonics (AmbiX: ACN order, SN3D) for conversionGains; one of the formats is Ambisonics.
	// Speakers are encoded where they are in the room, LFE without a direction. Decoding samples the sphere's
	// directions (max-rE weights) and pans each onto the destination's speakers, at the power that a source has on
	// average over all directions; LFE stays silent. An order meets another component by component.
	std::vector<float> ambisonicsGains(ChannelFormat from, ChannelFormat to);

	// The gains of a direction in Ambisonics' axes, x to the front, y to the left and z up and of any length, in the
	// components of the Ambisonics sound field: the real spherical harmonics (ACN order, SN3D) up to the fourth order
	// that encode a source there, as the panner does. All zero for a direction of no length, which has none.
	// Real-time safe; no allocations.
	void ambisonicsHarmonics(double x, double y, double z, std::array<double, g_maxFormatSpeakers>& gains) noexcept;

	// gains[to][from] for the components of a sound field as a listener hears it whose head turned to the right by yaw,
	// then up by pitch, then towards the right shoulder by roll, in degrees. Real-time safe.
	using RotationGains = std::array<std::array<float, g_maxFormatSpeakers>, g_maxFormatSpeakers>;
	RotationGains ambisonicsRotation(double yaw, double pitch, double roll) noexcept;

	// The direction in the room (x right, y front, z up) that a listener faces whose head turned by yaw, pitch and
	// roll as ambisonicsRotation takes them. Real-time safe.
	RoomPosition ambisonicsHeadDirection(double yaw, double pitch, double roll) noexcept;

	// gains[to][from] weighting an Ambisonics sound field toward a sector around a direction of the room (x right, y
	// front, z up): directions within size degrees of it stay at 1, the others are lowered to offGain, projected onto
	// the components of every order. Real-time safe.
	RotationGains ambisonicsFocus(const RoomPosition& axis, double size, double offGain) noexcept;

	// gains[to][from] converting an Ambisonics order's channels between FuMa and AmbiX (p. 869). FuMa is defined up
	// to the third order and uses its own channel order and maxN weighting (with W at -3 dB); the fourth order
	// passes unchanged. Real-time safe.
	void ambisonicsFuMaGains(int order, bool toAmbiX, RotationGains& gains) noexcept;
}
