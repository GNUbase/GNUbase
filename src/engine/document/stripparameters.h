// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/processors/builtin.h"

#include <array>
#include <cstdint>
#include <vector>

// The channel strip's section parameters as parameters (#658, docs/features/channel-strip.md): what automation lanes
// of type strip and parameter.list name by their ids, with their ranges, units and options.
namespace gnubase::engine
{
	// The ids of the section parameters. Switches are 0 or 1, slopes and band types stepped choices (see
	// stripParameters' options); the others are in the unit of the ChannelSections field they stand for.
	struct StripParameter
	{
		enum Id : uint8_t
		{
			PreGain = 0,
			Phase = 1,
			LowCutOn = 2,
			LowCutFrequency = 3,
			LowCutSlope = 4,
			HighCutOn = 5,
			HighCutFrequency = 6,
			HighCutSlope = 7,
			EqBypass = 10,
			// EQ band n (1 to 4): 10 * n + one of these. Only bands 1 and 4 have a type.
			BandOn = 1,
			BandType = 2,
			BandFrequency = 3,
			BandGain = 4,
			BandQ = 5,
			GateOn = 50,
			GateThreshold = 51,
			GateRange = 52,
			GateAttack = 53,
			GateRelease = 54,
			CompressorOn = 60,
			CompressorThreshold = 61,
			CompressorRatio = 62,
			CompressorAttack = 63,
			CompressorRelease = 64,
			CompressorMakeup = 65,
			LimiterOn = 70,
			LimiterThreshold = 71,
			LimiterRelease = 72,
			LimiterType = 73, // from here on to MaximizerSoftClip and from ToolsOn on: see g_stripFields
			MaximizerOptimize = 74,
			MaximizerMix = 75,
			MaximizerOutput = 76,
			MaximizerSoftClip = 77,
			// The surround panner's (SurroundPan), in the order of g_surroundFields.
			SurroundFront = 80,
			SurroundHeight = 81,
			SurroundWidth = 82,
			SurroundRotation = 83,
			SurroundCenterDistribution = 84,
			SurroundFrontDivergence = 85,
			SurroundSideDivergence = 86,
			SurroundRearDivergence = 87,
			SurroundHeightDivergence = 88,
			SurroundLfe = 89,
			SurroundSourceSize = 90,
			// The Ambisonics decoder's (SurroundPan's decoder settings), in the order of g_surroundFields.
			DecoderFlipLeftRight = 91,
			DecoderFlipFrontBack = 92,
			DecoderFlipTopBottom = 93,
			DecoderLfe = 94,
			DecoderOutput = 95,
			DecoderFrontFocus = 96,
			DecoderOffFocus = 97,
			DecoderSize = 98,
			DecoderFollowHead = 99,
			DecoderAzimuth = 100,
			DecoderElevation = 101,
			DecoderHeadTracking = 102,
			DecoderYaw = 103,
			DecoderPitch = 104,
			DecoderRoll = 105,
			DecoderHeadphones = 106,
			// The Object Mode's settings (p. 854), which reach the fader as events.
			ObjectZones = 107,
			SpeakerSnap = 108,
			ObjectSize = 109,
			// The gain of the head-locked signal in the decoder's side-chain (pp. 861, 865), after the Object Mode's
			// and past the side-chain switches of the strip's dynamics, so that the ids before it keep theirs.
			DecoderHeadLock = 113,
			// The strip's tools: the de-esser and the envelope shaper.
			ToolsOn = 120,
			ToolsType = 121,
			DeEsserThreshold = 122,
			DeEsserReduction = 123,
			DeEsserAuto = 124,
			DeEsserRelease = 125,
			DeEsserLow = 126,
			DeEsserHigh = 127,
			DeEsserSolo = 128,
			DeEsserDiff = 129,
			ShaperAttack = 130,
			ShaperLength = 131,
			ShaperRelease = 132,
			ShaperOutput = 133,
			SaturationOn = 140,
			SaturationType = 141,
			SaturationDrive = 142,
			SaturationLow = 143,
			SaturationHigh = 144,
			SaturationDual = 145,
			SaturationAutoGain = 146,
			SaturationOutput = 147,
		};

		// The id of an EQ band's (1 to 4) parameter.
		static constexpr uint32_t band(int number, Id parameter)
		{
			return (10 * static_cast<uint32_t>(number)) + parameter;
		}
	};

	// The number of the surround panner's settings before the Ambisonics decoder's in g_surroundFields: the panner's
	// fields, from StripParameter::SurroundFront to StripParameter::SurroundSourceSize.
	inline constexpr size_t g_pannerFieldCount =
		static_cast<size_t>(StripParameter::DecoderFlipLeftRight - StripParameter::SurroundFront);

	// Every section parameter of an audio channel, in the order the mixer shows them: the pre section, the equalizer,
	// then the gate, the compressor, the tools, the saturation and the limiter, then the surround panner, which busses
	// don't have. Each one's id is its ParameterInfo::id. A band type's values are bell, shelf and cut.
	const std::vector<processors::ParameterInfo>& stripParameters();

	// The parameter with an id, or null.
	const processors::ParameterInfo* findStripParameter(uint32_t id);

	// Whether a parameter is in the pre section, before the plugin slots (the others come after them).
	inline bool isPreSection(uint32_t id)
	{
		return id < StripParameter::EqBypass;
	}

	// Whether a parameter is the surround panner's or the Ambisonics decoder's, which the fader applies.
	inline bool isSurroundPan(uint32_t id)
	{
		return (id >= StripParameter::SurroundFront && id <= StripParameter::ObjectSize) ||
			id == StripParameter::DecoderHeadLock;
	}

	// Whether a parameter is the Ambisonics decoder's, which decodes an Ambisonics channel into a speaker destination.
	inline bool isSurroundDecoder(uint32_t id)
	{
		return (id >= StripParameter::DecoderFlipLeftRight && id <= StripParameter::DecoderHeadphones) ||
			id == StripParameter::DecoderHeadLock;
	}

	// Whether a parameter is the Object Mode's speaker zones, Speaker Snap or Object Size.
	inline bool isObjectModeParameter(uint32_t id)
	{
		return id >= StripParameter::ObjectZones && id <= StripParameter::ObjectSize;
	}

	// Whether a panner has a parameter: the surround panner its encoder settings and the Ambisonics decoder its decoder
	// settings; all other parameters belong to every channel.
	inline bool pannerHasParameter(Panner panner, uint32_t id)
	{
		if (!isSurroundPan(id))
			return true;
		return isSurroundDecoder(id) ? panner == Panner::Decoder : panner == Panner::Surround;
	}

	// The surround panner's and Ambisonics decoder's settings by their keys in channel.set's surround, with the ids
	// SurroundFront and up. flag marks a switch, which JSON has as a boolean.
	struct SurroundField
	{
		StripParameter::Id id;
		const char* key;
		double SurroundPan::* member;
		bool flag = false;
	};
	inline constexpr std::array<SurroundField, 28> g_surroundFields = {
		{{StripParameter::SurroundFront, "front", &SurroundPan::front},
			{StripParameter::SurroundHeight, "height", &SurroundPan::height},
			{StripParameter::SurroundWidth, "width", &SurroundPan::width},
			{StripParameter::SurroundRotation, "rotation", &SurroundPan::rotation},
			{StripParameter::SurroundCenterDistribution, "centerDistribution", &SurroundPan::centerDistribution},
			{StripParameter::SurroundFrontDivergence, "frontDivergence", &SurroundPan::frontDivergence},
			{StripParameter::SurroundSideDivergence, "sideDivergence", &SurroundPan::sideDivergence},
			{StripParameter::SurroundRearDivergence, "rearDivergence", &SurroundPan::rearDivergence},
			{StripParameter::SurroundHeightDivergence, "heightDivergence", &SurroundPan::heightDivergence},
			{StripParameter::SurroundLfe, "lfe", &SurroundPan::lfe},
			{StripParameter::SurroundSourceSize, "sourceSize", &SurroundPan::sourceSize},
			{StripParameter::DecoderFlipLeftRight, "decoderFlipLeftRight", &SurroundPan::decoderFlipLeftRight, true},
			{StripParameter::DecoderFlipFrontBack, "decoderFlipFrontBack", &SurroundPan::decoderFlipFrontBack, true},
			{StripParameter::DecoderFlipTopBottom, "decoderFlipTopBottom", &SurroundPan::decoderFlipTopBottom, true},
			{StripParameter::DecoderLfe, "decoderLfe", &SurroundPan::decoderLfe},
			{StripParameter::DecoderOutput, "decoderOutput", &SurroundPan::decoderOutput},
			{StripParameter::DecoderFrontFocus, "decoderFrontFocus", &SurroundPan::decoderFrontFocus, true},
			{StripParameter::DecoderOffFocus, "decoderOffFocus", &SurroundPan::decoderOffFocus},
			{StripParameter::DecoderSize, "decoderSize", &SurroundPan::decoderSize},
			{StripParameter::DecoderFollowHead, "decoderFollowHead", &SurroundPan::decoderFollowHead, true},
			{StripParameter::DecoderAzimuth, "decoderAzimuth", &SurroundPan::decoderAzimuth},
			{StripParameter::DecoderElevation, "decoderElevation", &SurroundPan::decoderElevation},
			{StripParameter::DecoderHeadTracking, "decoderHeadTracking", &SurroundPan::decoderHeadTracking, true},
			{StripParameter::DecoderYaw, "decoderYaw", &SurroundPan::decoderYaw},
			{StripParameter::DecoderPitch, "decoderPitch", &SurroundPan::decoderPitch},
			{StripParameter::DecoderRoll, "decoderRoll", &SurroundPan::decoderRoll},
			{StripParameter::DecoderHeadphones, "decoderHeadphones", &SurroundPan::decoderHeadphones, true},
			{StripParameter::DecoderHeadLock, "decoderHeadLock", &SurroundPan::decoderHeadLock}}};

	// The field of a parameter id, or null.
	inline const SurroundField* findSurroundField(uint32_t id)
	{
		for (const SurroundField& field : g_surroundFields)
			if (static_cast<uint32_t>(field.id) == id)
				return &field;
		return nullptr;
	}

	// Its place in g_surroundFields, which the fader's surround ramps follow; g_surroundFields.size() for no field.
	inline size_t surroundFieldIndex(uint32_t id)
	{
		for (size_t i = 0; i < g_surroundFields.size(); ++i)
			if (static_cast<uint32_t>(g_surroundFields[i].id) == id)
				return i;
		return g_surroundFields.size();
	}

	// The settings in StripModules by their places in channel.set's strip: the module's object and the key in it. A
	// parameter with the choices Off and On is a boolean there, one with others has a name for each in choices.
	struct StripField
	{
		StripParameter::Id id;
		const char* module;
		const char* key;
		double StripModules::* member;
		std::array<const char*, 2> choices{};
	};
	inline constexpr std::array<StripField, 27> g_stripFields = {{
		{StripParameter::ToolsOn, "tools", "on", &StripModules::toolsOn, {}},
		{StripParameter::ToolsType, "tools", "type", &StripModules::toolsType, {"deEsser", "envelopeShaper"}},
		{StripParameter::DeEsserThreshold, "deEsser", "threshold", &StripModules::deEsserThreshold, {}},
		{StripParameter::DeEsserReduction, "deEsser", "reduction", &StripModules::deEsserReduction, {}},
		{StripParameter::DeEsserAuto, "deEsser", "autoThreshold", &StripModules::deEsserAuto, {}},
		{StripParameter::DeEsserRelease, "deEsser", "release", &StripModules::deEsserRelease, {}},
		{StripParameter::DeEsserLow, "deEsser", "lowFrequency", &StripModules::deEsserLow, {}},
		{StripParameter::DeEsserHigh, "deEsser", "highFrequency", &StripModules::deEsserHigh, {}},
		{StripParameter::DeEsserSolo, "deEsser", "solo", &StripModules::deEsserSolo, {}},
		{StripParameter::DeEsserDiff, "deEsser", "diff", &StripModules::deEsserDiff, {}},
		{StripParameter::ShaperAttack, "envelopeShaper", "attack", &StripModules::shaperAttack, {}},
		{StripParameter::ShaperLength, "envelopeShaper", "attackLength", &StripModules::shaperLength, {}},
		{StripParameter::ShaperRelease, "envelopeShaper", "release", &StripModules::shaperRelease, {}},
		{StripParameter::ShaperOutput, "envelopeShaper", "output", &StripModules::shaperOutput, {}},
		{StripParameter::SaturationOn, "saturation", "on", &StripModules::saturationOn, {}},
		{StripParameter::SaturationType, "saturation", "type", &StripModules::saturationType, {"tape", "tube"}},
		{StripParameter::SaturationDrive, "saturation", "drive", &StripModules::saturationDrive, {}},
		{StripParameter::SaturationLow, "saturation", "lowFilter", &StripModules::saturationLow, {}},
		{StripParameter::SaturationHigh, "saturation", "highFilter", &StripModules::saturationHigh, {}},
		{StripParameter::SaturationDual, "saturation", "dual", &StripModules::saturationDual, {}},
		{StripParameter::SaturationAutoGain, "saturation", "autoGain", &StripModules::saturationAutoGain, {}},
		{StripParameter::SaturationOutput, "saturation", "output", &StripModules::saturationOutput, {}},
		{StripParameter::LimiterType, "limiter", "type", &StripModules::limiterType, {"brickwall", "maximizer"}},
		{StripParameter::MaximizerOptimize, "maximizer", "optimize", &StripModules::maximizerOptimize, {}},
		{StripParameter::MaximizerMix, "maximizer", "mix", &StripModules::maximizerMix, {}},
		{StripParameter::MaximizerOutput, "maximizer", "output", &StripModules::maximizerOutput, {}},
		{StripParameter::MaximizerSoftClip, "maximizer", "softClip", &StripModules::maximizerSoftClip, {}},
	}};

	// The field of a parameter id, or null.
	inline const StripField* findStripField(uint32_t id)
	{
		for (const StripField& field : g_stripFields)
			if (static_cast<uint32_t>(field.id) == id)
				return &field;
		return nullptr;
	}

	// The channel.set key a parameter's section is under: pre, eq, strip (the gate, compressor, tools, saturation and
	// limiter) or surround.
	inline const char* stripKey(uint32_t id)
	{
		if (isPreSection(id))
			return "pre";
		if (isSurroundPan(id))
			return "surround";
		return id < StripParameter::GateOn ? "eq" : "strip";
	}

	// A parameter's value in sections, in its unit.
	double stripValue(const ChannelSections& sections, uint32_t id) noexcept;

	// Sets a parameter in sections to a value in its range; real-time safe. Unknown ids change nothing.
	void setStripValue(ChannelSections& sections, uint32_t id, double value) noexcept;
}
