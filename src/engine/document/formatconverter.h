// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/channelformat.h"
#include "engine/document/surroundpan.h"
#include "engine/schema.h"

#include <cstdint>
#include <string>
#include <vector>

namespace gnubase::engine
{
	// The format converter (#188, reference manual pp. 831-836): it mixes a channel's wider format down into the
	// destination's, in place of the channel's panner (p. 835). Its settings are the channel's, or a cue send's, and
	// the fixed downmix tables are their defaults, so a project that changes none of them sounds as before.
	// docs/features/surround.md.
	struct FormatConverter
	{
		// The levels, in dB, of the channels a downmix folds into others (p. 834). The front left and right channels
		// have none: globalGain scales every output channel.
		double centerLevel = 0.0;
		double lfeLevel = 0.0;
		double surroundLevel = 0.0;
		double sideLevel = 0.0;
		double topLevel = 0.0;
		double globalGain = 0.0;
		// The solo and mute states of the input and the output channels (p. 834), soloed and muted in the Input and
		// Output sections. While any of an input's channels is soloed, only the soloed ones play.
		SpeakerStates inputs;
		SpeakerStates outputs;
		// Soloing all front, surround, side or top channels, or the LFE channel, in one step (p. 834): they solo the
		// channels of that kind at the input and at the output. The front ones are L, R and the center channel.
		bool soloFront = false;
		bool soloSurround = false;
		bool soloSide = false;
		bool soloTop = false;
		bool soloLfe = false;
		// Listen to Solo Channels on Center Channel: routes the soloed channels to the center channel, or, where the
		// destination has none, in equal parts to its left and right speakers (p. 834).
		bool listenToCenter = false;
		// Listen to Surround Channels on Front Channels: solos the surround and side channels and downmixes them to
		// the front speakers (p. 834).
		bool listenSurroundFront = false;
		// The low-pass on the LFE channel, the Lt/Rt matrix encoding of a 5.1 mix into stereo and its 90-degree phase
		// shift (p. 834), which engine/audio/downmix.h holds for the Control Room's downmix too.
		bool lfeLowPass = false;
		bool ltRt = false;
		bool ltRtPhaseShift = false;
	};

	bool operator==(const FormatConverter& a, const FormatConverter& b);

	// The kind of a speaker in a downmix (p. 834): what its level scales and what the solo buttons of one kind take.
	enum class ConverterKind : uint8_t
	{
		Front, // L, R and the mono channel
		Center,
		Lfe,
		Surround, // Ls, Rs and Cs
		Side,
		Top,
	};
	ConverterKind converterKind(Speaker speaker) noexcept;

	// Whether the Lt/Rt matrix encoding applies to a conversion (p. 835): a 5.1 mix into stereo, the pair of the
	// encoding, so that the phase shift it may add turns those channels and no other ones. The settings' ltRt and
	// ltRtPhaseShift decide whether it plays.
	bool ltRtConversion(ChannelFormat from, ChannelFormat to) noexcept;

	// The gain of each source channel in each destination channel, gains[(to * channelCount(from)) + from], of a
	// conversion from the format from into the format to with the settings: the plain conversion (conversionGains)
	// scaled by the levels, without the inputs and outputs that are muted or, while one of them is soloed, not soloed,
	// and with the Lt/Rt encoding, the listens and the solo buttons as they are set. Off the audio thread, so it may
	// allocate; the defaults give conversionGains for the pair.
	std::vector<float> formatConverterGains(
		ChannelFormat from, ChannelFormat to, const FormatConverter& settings, double centerGain);

	// The settings' JSON, as channel.set takes it (the schema is in projectmodel.cpp) and the project file keeps.
	Json formatConverterToJson(const FormatConverter& converter);
	// Reads the settings of a converter, keeping what json leaves out; throws std::invalid_argument for a value out of
	// range or of the wrong type, naming what with name, e.g. "converter.centerLevel".
	FormatConverter formatConverterFromJson(const Json& json, const FormatConverter& fallback, const std::string& name);
}
