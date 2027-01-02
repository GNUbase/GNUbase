// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/processors/builtin.h"

#include <array>
#include <cstdint>
#include <string_view>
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
			GateAutoRelease = 55, // from here on to GateListen and from CompressorType on: see g_stripFields
			GateFilter = 56,
			GateFilterFrequency = 57,
			GateFilterQ = 58,
			GateListen = 59,
			CompressorOn = 60,
			CompressorThreshold = 61,
			CompressorRatio = 62,
			CompressorAttack = 63,
			CompressorRelease = 64,
			CompressorMakeup = 65,
			CompressorType = 66,
			CompressorAutoRelease = 67,
			CompressorAutoMakeup = 68,
			LimiterOn = 70,
			LimiterThreshold = 71,
			LimiterRelease = 72,
			LimiterType = 73, // from here on to MaximizerSoftClip and from ToolsOn on: see g_stripFields
			MaximizerOptimize = 74,
			MaximizerMix = 75,
			MaximizerOutput = 76,
			MaximizerSoftClip = 77,
			LimiterAutoRelease = 78,
			MaximizerMode = 79,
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
			// Whether the modules hear their side-chain sources.
			GateSideChain = 110,
			CompressorSideChain = 111,
			ToolsSideChain = 112,
			// The gain of the head-locked signal in the decoder's side-chain (pp. 861, 865), after the Object Mode's
			// and the side-chain switches of the strip's dynamics, so that the ids before it keep theirs.
			DecoderHeadLock = 113,
			// The Ambisonics panner's perceived size of the sound field (p. 857), after the head-locked signal's gain
			// for the same reason.
			FieldSize = 114,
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
			// More of the maximizer's, then the standard limiter's.
			MaximizerRelease = 150,
			MaximizerRecover = 151,
			StandardLimiterInput = 152,
			StandardLimiterOutput = 153,
			StandardLimiterRelease = 154,
			StandardLimiterAutoRelease = 155,
			TubeInput = 160,
			TubeDrive = 161,
			TubeOutput = 162,
			TubeAttack = 163,
			TubeRelease = 164,
			TubeAutoRelease = 165,
			TubeMix = 166,
			TubeCharacter = 167,
			TubeRatio = 168,
			TubeFilter = 169,
			TubeFilterType = 170,
			TubeFilterFrequency = 171,
			TubeFilterQ = 172,
			TubeListen = 173,
			VintageInput = 180,
			VintageOutput = 181,
			VintageAttack = 182,
			VintageRelease = 183,
			VintageAutoRelease = 184,
			VintagePunch = 185,
			VintageMix = 186,
			VintageRatio = 187,
			// More of the standard compressor's, then the tape machine's.
			CompressorSoftKnee = 190,
			CompressorHighRatio = 191,
			CompressorHold = 192,
			CompressorAnalysis = 193,
			CompressorDryMix = 194,
			TapeSaturation = 200,
			TapeLow = 201,
			TapeHigh = 202,
			TapeHighAdjust = 203,
			TapeHighAdjustOn = 204,
			TapeSolo = 205,
			TapeOutput = 206,
		};

		// The id of an EQ band's (1 to 4) parameter.
		static constexpr uint32_t band(int number, Id parameter)
		{
			return (10 * static_cast<uint32_t>(number)) + parameter;
		}
	};

	// The number of the surround panner's settings before the Ambisonics decoder's in g_surroundFields: the panner's
	// fields, from StripParameter::SurroundFront to StripParameter::FieldSize, whose id lies after the decoder's but
	// which the panner has (p. 857). A send's or cue send's panner has these and none of the decoder's.
	inline constexpr size_t g_pannerFieldCount = 12;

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
			id == StripParameter::DecoderHeadLock || id == StripParameter::FieldSize;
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

	// The surround panner's and Ambisonics decoder's settings by their keys in channel.set's surround, each with its
	// id: the panner's first, then the decoder's. flag marks a switch, which JSON has as a boolean.
	struct SurroundField
	{
		StripParameter::Id id;
		const char* key;
		double SurroundPan::* member;
		bool flag = false;
	};
	inline constexpr std::array<SurroundField, 29> g_surroundFields = {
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
			// The panner's own, before the decoder's that its id follows (p. 857): every place that works on a
			// panner's settings takes the first g_pannerFieldCount fields of this table.
			{StripParameter::FieldSize, "fieldSize", &SurroundPan::fieldSize},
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
		std::array<const char*, 4> choices{}; // as many as it has, then null
	};
	inline constexpr std::array<StripField, 80> g_stripFields = {{
		{StripParameter::GateAutoRelease, "gate", "autoRelease", &StripModules::gateAutoRelease, {}},
		{StripParameter::GateFilter, "gate", "filter", &StripModules::gateFilter, {}},
		{StripParameter::GateFilterFrequency, "gate", "filterFrequency", &StripModules::gateFilterFrequency, {}},
		{StripParameter::GateFilterQ, "gate", "filterQ", &StripModules::gateFilterQ, {}},
		{StripParameter::GateListen, "gate", "listen", &StripModules::gateListen, {}},
		{StripParameter::GateSideChain, "gate", "sideChain", &StripModules::gateSideChain, {}},
		{StripParameter::CompressorType, "compressor", "type", &StripModules::compressorType,
			{"standard", "tube", "vintage"}},
		{StripParameter::CompressorAutoRelease, "compressor", "autoRelease", &StripModules::compressorAutoRelease, {}},
		{StripParameter::CompressorAutoMakeup, "compressor", "autoMakeup", &StripModules::compressorAutoMakeup, {}},
		{StripParameter::CompressorSoftKnee, "compressor", "softKnee", &StripModules::compressorSoftKnee, {}},
		{StripParameter::CompressorHighRatio, "compressor", "highRatio", &StripModules::compressorHighRatio, {}},
		{StripParameter::CompressorHold, "compressor", "hold", &StripModules::compressorHold, {}},
		{StripParameter::CompressorAnalysis, "compressor", "analysis", &StripModules::compressorAnalysis, {}},
		{StripParameter::CompressorDryMix, "compressor", "dryMix", &StripModules::compressorDryMix, {}},
		{StripParameter::CompressorSideChain, "compressor", "sideChain", &StripModules::compressorSideChain, {}},
		{StripParameter::TubeInput, "tubeCompressor", "input", &StripModules::tubeInput, {}},
		{StripParameter::TubeDrive, "tubeCompressor", "drive", &StripModules::tubeDrive, {}},
		{StripParameter::TubeOutput, "tubeCompressor", "output", &StripModules::tubeOutput, {}},
		{StripParameter::TubeAttack, "tubeCompressor", "attack", &StripModules::tubeAttack, {}},
		{StripParameter::TubeRelease, "tubeCompressor", "release", &StripModules::tubeRelease, {}},
		{StripParameter::TubeAutoRelease, "tubeCompressor", "autoRelease", &StripModules::tubeAutoRelease, {}},
		{StripParameter::TubeMix, "tubeCompressor", "mix", &StripModules::tubeMix, {}},
		{StripParameter::TubeCharacter, "tubeCompressor", "character", &StripModules::tubeCharacter, {}},
		{StripParameter::TubeRatio, "tubeCompressor", "ratio", &StripModules::tubeRatio, {"low", "high"}},
		{StripParameter::TubeFilter, "tubeCompressor", "filter", &StripModules::tubeFilter, {}},
		{StripParameter::TubeFilterType, "tubeCompressor", "filterType", &StripModules::tubeFilterType,
			{"lowPass", "bandPass", "highPass"}},
		{StripParameter::TubeFilterFrequency, "tubeCompressor", "filterFrequency", &StripModules::tubeFilterFrequency,
			{}},
		{StripParameter::TubeFilterQ, "tubeCompressor", "filterQ", &StripModules::tubeFilterQ, {}},
		{StripParameter::TubeListen, "tubeCompressor", "listen", &StripModules::tubeListen, {}},
		{StripParameter::VintageInput, "vintageCompressor", "input", &StripModules::vintageInput, {}},
		{StripParameter::VintageOutput, "vintageCompressor", "output", &StripModules::vintageOutput, {}},
		{StripParameter::VintageAttack, "vintageCompressor", "attack", &StripModules::vintageAttack, {}},
		{StripParameter::VintageRelease, "vintageCompressor", "release", &StripModules::vintageRelease, {}},
		{StripParameter::VintageAutoRelease, "vintageCompressor", "autoRelease", &StripModules::vintageAutoRelease, {}},
		{StripParameter::VintagePunch, "vintageCompressor", "punch", &StripModules::vintagePunch, {}},
		{StripParameter::VintageMix, "vintageCompressor", "mix", &StripModules::vintageMix, {}},
		{StripParameter::VintageRatio, "vintageCompressor", "ratio", &StripModules::vintageRatio,
			{"2:1", "4:1", "8:1", "20:1"}},
		{StripParameter::ToolsOn, "tools", "on", &StripModules::toolsOn, {}},
		{StripParameter::ToolsType, "tools", "type", &StripModules::toolsType, {"deEsser", "envelopeShaper"}},
		{StripParameter::ToolsSideChain, "tools", "sideChain", &StripModules::toolsSideChain, {}},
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
		{StripParameter::SaturationType, "saturation", "type", &StripModules::saturationType,
			{"tape", "tube", "tapeMachine"}},
		{StripParameter::SaturationDrive, "saturation", "drive", &StripModules::saturationDrive, {}},
		{StripParameter::SaturationLow, "saturation", "lowFilter", &StripModules::saturationLow, {}},
		{StripParameter::SaturationHigh, "saturation", "highFilter", &StripModules::saturationHigh, {}},
		{StripParameter::SaturationDual, "saturation", "dual", &StripModules::saturationDual, {}},
		{StripParameter::SaturationAutoGain, "saturation", "autoGain", &StripModules::saturationAutoGain, {}},
		{StripParameter::SaturationOutput, "saturation", "output", &StripModules::saturationOutput, {}},
		{StripParameter::TapeSaturation, "tapeMachine", "saturation", &StripModules::tapeSaturation, {}},
		{StripParameter::TapeLow, "tapeMachine", "lowFrequency", &StripModules::tapeLow, {}},
		{StripParameter::TapeHigh, "tapeMachine", "highFrequency", &StripModules::tapeHigh, {}},
		{StripParameter::TapeHighAdjust, "tapeMachine", "highAdjust", &StripModules::tapeHighAdjust, {}},
		{StripParameter::TapeHighAdjustOn, "tapeMachine", "highAdjustOn", &StripModules::tapeHighAdjustOn, {}},
		{StripParameter::TapeSolo, "tapeMachine", "solo", &StripModules::tapeSolo, {}},
		{StripParameter::TapeOutput, "tapeMachine", "output", &StripModules::tapeOutput, {}},
		{StripParameter::LimiterType, "limiter", "type", &StripModules::limiterType,
			{"brickwall", "maximizer", "standard"}},
		{StripParameter::LimiterAutoRelease, "limiter", "autoRelease", &StripModules::limiterAutoRelease, {}},
		{StripParameter::MaximizerOptimize, "maximizer", "optimize", &StripModules::maximizerOptimize, {}},
		{StripParameter::MaximizerMix, "maximizer", "mix", &StripModules::maximizerMix, {}},
		{StripParameter::MaximizerOutput, "maximizer", "output", &StripModules::maximizerOutput, {}},
		{StripParameter::MaximizerSoftClip, "maximizer", "softClip", &StripModules::maximizerSoftClip, {}},
		{StripParameter::MaximizerMode, "maximizer", "mode", &StripModules::maximizerMode, {"classic", "modern"}},
		{StripParameter::MaximizerRelease, "maximizer", "release", &StripModules::maximizerRelease, {}},
		{StripParameter::MaximizerRecover, "maximizer", "recover", &StripModules::maximizerRecover, {}},
		{StripParameter::StandardLimiterInput, "standardLimiter", "input", &StripModules::standardInput, {}},
		{StripParameter::StandardLimiterOutput, "standardLimiter", "output", &StripModules::standardOutput, {}},
		{StripParameter::StandardLimiterRelease, "standardLimiter", "release", &StripModules::standardRelease, {}},
		{StripParameter::StandardLimiterAutoRelease, "standardLimiter", "autoRelease",
			&StripModules::standardAutoRelease, {}},
	}};

	// How many choices a field has, 0 for a number or a switch.
	inline size_t choiceCount(const StripField& field)
	{
		size_t count = 0;
		while (count < field.choices.size() && field.choices[count] != nullptr)
			++count;
		return count;
	}

	// The field of a parameter id, or null.
	inline const StripField* findStripField(uint32_t id)
	{
		for (const StripField& field : g_stripFields)
			if (static_cast<uint32_t>(field.id) == id)
				return &field;
		return nullptr;
	}

	// The switch of the module that a parameter of the strip's modules (from StripParameter::GateOn on) belongs to; the
	// envelope shaper's count as a module of their own.
	inline uint32_t stripModuleOn(uint32_t id)
	{
		if (id == StripParameter::GateSideChain)
			return StripParameter::GateOn;
		if (id >= StripParameter::TapeSaturation)
			return StripParameter::SaturationOn;
		if (id == StripParameter::CompressorSideChain || id >= StripParameter::TubeInput)
			return StripParameter::CompressorOn;
		if (id == StripParameter::ToolsSideChain)
			return StripParameter::ToolsOn;
		if (id >= StripParameter::MaximizerRelease)
			return StripParameter::LimiterOn;
		return id - (id % 10);
	}

	// Where the signal passes the module that a parameter after the plugin slots (not isPreSection) belongs to.
	inline StripPlace stripPlace(uint32_t id)
	{
		if (id < StripParameter::GateOn)
			return StripPlace::Equalizer;
		switch (stripModuleOn(id))
		{
		case StripParameter::GateOn:
			return StripPlace::Gate;
		case StripParameter::CompressorOn:
			return StripPlace::Compressor;
		case StripParameter::LimiterOn:
			return StripPlace::Limiter;
		case StripParameter::SaturationOn:
			return StripPlace::Saturation;
		default: // the de-esser and the envelope shaper
			return StripPlace::Tools;
		}
	}

	// The type of its module that a parameter of the compressor or the limiter is for, as the choice of CompressorType
	// or LimiterType, or -1 for one that every type has and for another module's.
	inline int stripParameterType(uint32_t id)
	{
		using P = StripParameter;
		if (id == P::CompressorOn || id == P::CompressorType || id == P::CompressorSideChain || id == P::LimiterOn ||
			id == P::LimiterType)
			return -1;
		const StripField* field = findStripField(id);
		const std::string_view module = field != nullptr ? field->module : "";
		if (module == "tubeCompressor" || module == "maximizer")
			return 1;
		if (module == "vintageCompressor" || module == "standardLimiter")
			return 2;
		const StripPlace place = stripPlace(id);
		return place == StripPlace::Compressor || place == StripPlace::Limiter ? 0 : -1;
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
