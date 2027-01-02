// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/stripparameters.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace gnubase::engine
{
	namespace
	{
		using processors::ParameterInfo;

		constexpr std::array<int, 5> g_slopes = {6, 12, 24, 36, 48}; // dB per octave

		ParameterInfo number(
			uint32_t id, std::string name, double minimum, double maximum, double defaultValue, std::string unit = {})
		{
			return {id, std::move(name), minimum, maximum, defaultValue, std::move(unit), false, 0, {}};
		}

		ParameterInfo choice(uint32_t id, std::string name, double defaultValue, std::vector<std::string> options)
		{
			const auto maximum = static_cast<double>(options.size() - 1);
			return {id, std::move(name), 0.0, maximum, defaultValue, {}, true,
				static_cast<uint32_t>(options.size() - 1), std::move(options)};
		}

		ParameterInfo onOff(uint32_t id, std::string name, double defaultValue = 0.0)
		{
			return choice(id, std::move(name), defaultValue, {"Off", "On"});
		}

		ParameterInfo slope(uint32_t id, std::string name)
		{
			return choice(id, std::move(name), 1.0, {"6 dB/oct", "12 dB/oct", "24 dB/oct", "36 dB/oct", "48 dB/oct"});
		}

		std::vector<ParameterInfo> makeParameters()
		{
			using P = StripParameter;
			const ChannelSections defaults;
			std::vector<ParameterInfo> list = {number(P::PreGain, "Pre Gain", -24.0, 24.0, 0.0, "dB"),
				onOff(P::Phase, "Phase"), onOff(P::LowCutOn, "Low Cut"),
				number(P::LowCutFrequency, "Low Cut Frequency", 20.0, 20000.0, defaults.lowCut.frequency, "Hz"),
				slope(P::LowCutSlope, "Low Cut Slope"), onOff(P::HighCutOn, "High Cut"),
				number(P::HighCutFrequency, "High Cut Frequency", 50.0, 20000.0, defaults.highCut.frequency, "Hz"),
				slope(P::HighCutSlope, "High Cut Slope"), onOff(P::EqBypass, "EQ Bypass")};
			for (int band = 1; band <= 4; ++band)
			{
				const EqBand& settings = defaults.eq[static_cast<size_t>(band - 1)];
				const std::string prefix = "EQ " + std::to_string(band) + " ";
				list.push_back(onOff(P::band(band, P::BandOn), prefix + "On"));
				if (band == 1 || band == 4)
					list.push_back(choice(P::band(band, P::BandType), prefix + "Type", 1.0,
						{"Bell", band == 1 ? "Low Shelf" : "High Shelf", band == 1 ? "Low Cut" : "High Cut"}));
				list.push_back(number(
					P::band(band, P::BandFrequency), prefix + "Frequency", 20.0, 20000.0, settings.frequency, "Hz"));
				list.push_back(number(P::band(band, P::BandGain), prefix + "Gain", -24.0, 24.0, 0.0, "dB"));
				list.push_back(number(P::band(band, P::BandQ), prefix + "Q", 0.1, 12.0, settings.q));
			}
			const StripGate& gate = defaults.gate;
			const StripCompressor& compressor = defaults.compressor;
			const StripLimiter& limiter = defaults.limiter;
			list.insert(list.end(),
				{onOff(P::GateOn, "Gate"), number(P::GateThreshold, "Gate Threshold", -80.0, 0.0, gate.threshold, "dB"),
					number(P::GateRange, "Gate Range", -80.0, 0.0, gate.range, "dB"),
					number(P::GateAttack, "Gate Attack", 0.01, 100.0, gate.attack, "ms"),
					number(P::GateRelease, "Gate Release", 1.0, 4000.0, gate.release, "ms"),
					onOff(P::GateAutoRelease, "Gate Auto Release"), onOff(P::GateFilter, "Gate Filter"),
					number(P::GateFilterFrequency, "Gate Filter Frequency", 25.0, 20000.0,
						defaults.modules.gateFilterFrequency, "Hz"),
					number(P::GateFilterQ, "Gate Filter Q", 0.1, 12.0, defaults.modules.gateFilterQ),
					onOff(P::GateListen, "Gate Listen"), onOff(P::GateSideChain, "Gate Side-Chain"),
					onOff(P::CompressorOn, "Compressor"),
					number(P::CompressorThreshold, "Compressor Threshold", -60.0, 0.0, compressor.threshold, "dB"),
					number(P::CompressorRatio, "Compressor Ratio", 1.0, 20.0, compressor.ratio),
					number(P::CompressorAttack, "Compressor Attack", 0.1, 100.0, compressor.attack, "ms"),
					number(P::CompressorRelease, "Compressor Release", 10.0, 2000.0, compressor.release, "ms"),
					number(P::CompressorMakeup, "Compressor Makeup", 0.0, 24.0, compressor.makeup, "dB"),
					// after the others, so that a controller's V-pots keep theirs
					choice(P::CompressorType, "Compressor Type", defaults.modules.compressorType,
						{"Standard Compressor", "Tube Compressor", "Vintage Compressor"}),
					onOff(P::CompressorAutoRelease, "Compressor Auto Release"),
					onOff(P::CompressorAutoMakeup, "Compressor Auto Makeup"),
					onOff(P::CompressorSideChain, "Compressor Side-Chain")});
			const StripModules& modules = defaults.modules;
			list.insert(list.end(),
				{onOff(P::CompressorSoftKnee, "Compressor Soft Knee", modules.compressorSoftKnee),
					onOff(P::CompressorHighRatio, "Compressor High Ratio"),
					number(P::CompressorHold, "Compressor Hold", 0.0, 5000.0, modules.compressorHold, "ms"),
					number(P::CompressorAnalysis, "Compressor Analysis", 0.0, 100.0, modules.compressorAnalysis, "%"),
					number(P::CompressorDryMix, "Compressor Dry Mix", 0.0, 100.0, modules.compressorDryMix, "%")});
			list.insert(list.end(),
				{number(P::TubeInput, "Tube Compressor Input", -24.0, 48.0, modules.tubeInput, "dB"),
					number(P::TubeDrive, "Tube Compressor Drive", 0.0, 24.0, modules.tubeDrive, "dB"),
					number(P::TubeOutput, "Tube Compressor Output", -24.0, 24.0, modules.tubeOutput, "dB"),
					number(P::TubeAttack, "Tube Compressor Attack", 0.1, 100.0, modules.tubeAttack, "ms"),
					number(P::TubeRelease, "Tube Compressor Release", 10.0, 1000.0, modules.tubeRelease, "ms"),
					onOff(P::TubeAutoRelease, "Tube Compressor Auto Release"),
					number(P::TubeMix, "Tube Compressor Mix", 0.0, 100.0, modules.tubeMix, "%"),
					number(P::TubeCharacter, "Tube Compressor Character", 0.0, 100.0, modules.tubeCharacter, "%"),
					choice(P::TubeRatio, "Tube Compressor Ratio", modules.tubeRatio, {"Low", "High"}),
					onOff(P::TubeFilter, "Tube Compressor Filter"),
					choice(P::TubeFilterType, "Tube Compressor Filter Type", modules.tubeFilterType,
						{"Low-Pass", "Band-Pass", "High-Pass"}),
					number(P::TubeFilterFrequency, "Tube Compressor Filter Frequency", 25.0, 20000.0,
						modules.tubeFilterFrequency, "Hz"),
					number(P::TubeFilterQ, "Tube Compressor Filter Q", 0.1, 12.0, modules.tubeFilterQ),
					onOff(P::TubeListen, "Tube Compressor Listen")});
			list.insert(list.end(),
				{number(P::VintageInput, "Vintage Compressor Input", -24.0, 48.0, modules.vintageInput, "dB"),
					number(P::VintageOutput, "Vintage Compressor Output", -48.0, 24.0, modules.vintageOutput, "dB"),
					number(P::VintageAttack, "Vintage Compressor Attack", 0.1, 100.0, modules.vintageAttack, "ms"),
					number(P::VintageRelease, "Vintage Compressor Release", 10.0, 1000.0, modules.vintageRelease, "ms"),
					onOff(P::VintageAutoRelease, "Vintage Compressor Auto Release"),
					onOff(P::VintagePunch, "Vintage Compressor Punch"),
					number(P::VintageMix, "Vintage Compressor Mix", 0.0, 100.0, modules.vintageMix, "%"),
					choice(P::VintageRatio, "Vintage Compressor Ratio", modules.vintageRatio,
						{"2:1", "4:1", "8:1", "20:1"})});
			list.insert(list.end(),
				{onOff(P::ToolsOn, "Tools"),
					choice(P::ToolsType, "Tools Type", modules.toolsType, {"De-Esser", "Envelope Shaper"}),
					onOff(P::ToolsSideChain, "Tools Side-Chain"),
					number(P::DeEsserThreshold, "De-Esser Threshold", -50.0, 0.0, modules.deEsserThreshold, "dB"),
					number(P::DeEsserReduction, "De-Esser Reduction", 0.0, 100.0, modules.deEsserReduction, "%"),
					onOff(P::DeEsserAuto, "De-Esser Auto Threshold", modules.deEsserAuto),
					number(P::DeEsserRelease, "De-Esser Release", 1.0, 1000.0, modules.deEsserRelease, "ms"),
					number(P::DeEsserLow, "De-Esser Low Frequency", 100.0, 20000.0, modules.deEsserLow, "Hz"),
					number(P::DeEsserHigh, "De-Esser High Frequency", 100.0, 20000.0, modules.deEsserHigh, "Hz"),
					onOff(P::DeEsserSolo, "De-Esser Solo"), onOff(P::DeEsserDiff, "De-Esser Diff"),
					number(P::ShaperAttack, "Envelope Shaper Attack", -20.0, 20.0, modules.shaperAttack, "dB"),
					number(P::ShaperLength, "Envelope Shaper Attack Length", 5.0, 200.0, modules.shaperLength, "ms"),
					number(P::ShaperRelease, "Envelope Shaper Release", -20.0, 20.0, modules.shaperRelease, "dB"),
					number(P::ShaperOutput, "Envelope Shaper Output", -24.0, 24.0, modules.shaperOutput, "dB")});
			list.insert(list.end(),
				{onOff(P::SaturationOn, "Saturation"),
					choice(
						P::SaturationType, "Saturation Type", modules.saturationType, {"Tape", "Tube", "Tape Machine"}),
					number(P::SaturationDrive, "Saturation Drive", 0.0, 24.0, modules.saturationDrive, "dB"),
					number(P::SaturationLow, "Saturation Low Filter", -12.0, 12.0, modules.saturationLow, "dB"),
					number(P::SaturationHigh, "Saturation High Filter", 1000.0, 20000.0, modules.saturationHigh, "Hz"),
					onOff(P::SaturationDual, "Saturation Dual"),
					onOff(P::SaturationAutoGain, "Saturation Auto Gain", modules.saturationAutoGain),
					number(P::SaturationOutput, "Saturation Output", -24.0, 24.0, modules.saturationOutput, "dB")});
			list.insert(list.end(),
				{number(P::TapeSaturation, "Tape Machine Saturation", 0.0, 100.0, modules.tapeSaturation, "%"),
					number(P::TapeLow, "Tape Machine Low Frequency", 20.0, 20000.0, modules.tapeLow, "Hz"),
					number(P::TapeHigh, "Tape Machine High Frequency", 20.0, 20000.0, modules.tapeHigh, "Hz"),
					number(P::TapeHighAdjust, "Tape Machine HF Adjust", -12.0, 12.0, modules.tapeHighAdjust, "dB"),
					onOff(P::TapeHighAdjustOn, "Tape Machine HF Adjust On", modules.tapeHighAdjustOn),
					onOff(P::TapeSolo, "Tape Machine Solo"),
					number(P::TapeOutput, "Tape Machine Output", -24.0, 24.0, modules.tapeOutput, "dB")});
			list.insert(list.end(),
				{onOff(P::LimiterOn, "Limiter"),
					number(P::LimiterThreshold, "Limiter Threshold", -30.0, 0.0, limiter.threshold, "dB"),
					number(P::LimiterRelease, "Limiter Release", 1.0, 1000.0, limiter.release, "ms"),
					choice(P::LimiterType, "Limiter Type", modules.limiterType,
						{"Brickwall Limiter", "Maximizer", "Standard Limiter"}),
					number(P::MaximizerOptimize, "Maximizer Optimize", 0.0, 24.0, modules.maximizerOptimize, "dB"),
					number(P::MaximizerMix, "Maximizer Mix", 0.0, 100.0, modules.maximizerMix, "%"),
					number(P::MaximizerOutput, "Maximizer Output", -30.0, 0.0, modules.maximizerOutput, "dB"),
					onOff(P::MaximizerSoftClip, "Maximizer Soft Clip"),
					onOff(P::LimiterAutoRelease, "Limiter Auto Release"),
					choice(P::MaximizerMode, "Maximizer Mode", modules.maximizerMode, {"Classic", "Modern"}),
					number(P::MaximizerRelease, "Maximizer Release", 1.0, 1000.0, modules.maximizerRelease, "ms"),
					number(P::MaximizerRecover, "Maximizer Recover", 0.0, 100.0, modules.maximizerRecover, "%"),
					number(P::StandardLimiterInput, "Standard Limiter Input", -24.0, 24.0, modules.standardInput, "dB"),
					number(
						P::StandardLimiterOutput, "Standard Limiter Output", -30.0, 0.0, modules.standardOutput, "dB"),
					number(P::StandardLimiterRelease, "Standard Limiter Release", 0.1, 1000.0, modules.standardRelease,
						"ms"),
					onOff(P::StandardLimiterAutoRelease, "Standard Limiter Auto Release")});
			// The names are the reference's (pp. 816-817, 819-820, 857).
			const auto percent = [](P::Id id, const char* name, double defaultValue = 0.0)
			{ return number(id, name, 0.0, 100.0, defaultValue, "%"); };
			list.insert(list.end(),
				{number(P::SurroundFront, "Rear-Front Pan", -1.0, 1.0, defaults.surround.front),
					number(P::SurroundHeight, "Bottom-Top Pan", -1.0, 1.0, defaults.surround.height),
					percent(P::SurroundWidth, "Signal Width", defaults.surround.width),
					number(P::SurroundRotation, "Rotate Signal", -180.0, 180.0, defaults.surround.rotation, "°"),
					percent(P::SurroundCenterDistribution, "Center Distribution"),
					percent(P::SurroundFrontDivergence, "Front Divergence"),
					percent(P::SurroundSideDivergence, "Front/Rear Divergence"),
					percent(P::SurroundRearDivergence, "Rear Divergence"),
					percent(P::SurroundHeightDivergence, "Height Divergence"), percent(P::SurroundLfe, "LFE Level"),
					percent(P::SurroundSourceSize, "Source Size"),
					// The scale controls and the tilts (pp. 817, 819-820), then Elevation On/Off (p. 820).
					percent(P::SurroundDepth, "Signal Depth"), percent(P::SurroundSignalHeight, "Signal Height"),
					number(P::SurroundTiltY, "Tilt Signal around Y-Axis", -90.0, 90.0, 0.0, "°"),
					number(P::SurroundTiltX, "Tilt Signal around X-Axis", -90.0, 90.0, 0.0, "°"),
					onOff(P::SurroundElevation, "Elevation", 1.0)});
			list.insert(list.end(),
				{onOff(P::DecoderFlipLeftRight, "Flip L/R"), onOff(P::DecoderFlipFrontBack, "Flip F/B"),
					onOff(P::DecoderFlipTopBottom, "Flip T/B"), percent(P::DecoderLfe, "LFE"),
					number(P::DecoderOutput, "Output", -24.0, 24.0, 0.0, "dB"),
					onOff(P::DecoderFrontFocus, "Front Focus"),
					number(P::DecoderOffFocus, "Off-Focus", -60.0, 0.0, -6.0, "dB"),
					number(P::DecoderSize, "Size", 0.0, 180.0, 90.0, "°"), onOff(P::DecoderFollowHead, "Follow Head"),
					number(P::DecoderAzimuth, "Azimuth", -180.0, 180.0, 0.0, "°"),
					number(P::DecoderElevation, "Elevation", -90.0, 90.0, 0.0, "°"),
					onOff(P::DecoderHeadTracking, "Head Tracking"),
					number(P::DecoderYaw, "Yaw", -180.0, 180.0, 0.0, "°"),
					number(P::DecoderPitch, "Pitch", -180.0, 180.0, 0.0, "°"),
					number(P::DecoderRoll, "Roll", -180.0, 180.0, 0.0, "°"),
					onOff(P::DecoderHeadphones, "Headphones")});
			return list;
		}

		// A band type's value: 0 bell, 1 shelf, 2 cut.
		double typeValue(EqBandType type)
		{
			switch (type)
			{
			case EqBandType::LowShelf:
			case EqBandType::HighShelf:
				return 1.0;
			case EqBandType::LowCut:
			case EqBandType::HighCut:
				return 2.0;
			case EqBandType::Bell:
				break;
			}
			return 0.0;
		}

		EqBandType bandType(int band, double value)
		{
			const long index = std::lround(value);
			if (index == 1)
				return band == 1 ? EqBandType::LowShelf : EqBandType::HighShelf;
			if (index == 2)
				return band == 1 ? EqBandType::LowCut : EqBandType::HighCut;
			return EqBandType::Bell;
		}

		double slopeValue(int slope)
		{
			return static_cast<double>(std::find(g_slopes.begin(), g_slopes.end(), slope) - g_slopes.begin());
		}

		int slopeOf(double value)
		{
			return g_slopes[static_cast<size_t>(std::clamp(std::lround(value), 0L, 4L))];
		}

		// The band (1 to 4) of an EQ band's parameter, or 0.
		uint32_t bandOf(uint32_t id)
		{
			const uint32_t number = id / 10;
			const uint32_t parameter = id % 10;
			return number >= 1 && number <= 4 && parameter >= StripParameter::BandOn &&
					parameter <= StripParameter::BandQ
				? number
				: 0;
		}
	}

	const std::vector<processors::ParameterInfo>& stripParameters()
	{
		static const std::vector<processors::ParameterInfo> parameters = makeParameters();
		return parameters;
	}

	const char* automationGroup(const AutomationTarget& target)
	{
		switch (target.type)
		{
		case AutomationTargetType::Volume:
			return "volume";
		case AutomationTargetType::Pan:
		case AutomationTargetType::PanLeft:
		case AutomationTargetType::PanRight:
			return "pan";
		case AutomationTargetType::Mute:
			return "mute";
		case AutomationTargetType::SendLevel:
		case AutomationTargetType::SendOn:
		case AutomationTargetType::SendPreFader:
			return "sends";
		case AutomationTargetType::Plugin:
			return "inserts";
		case AutomationTargetType::Strip:
			if (isPreSection(target.parameter))
				return "others";
			if (isSurroundPan(target.parameter))
				return "pan";
			return target.parameter < StripParameter::GateOn ? "eq" : "dynamics";
		case AutomationTargetType::Instrument:
		case AutomationTargetType::MidiEffect:
		case AutomationTargetType::Controller:
		case AutomationTargetType::PitchBend:
		case AutomationTargetType::ChannelPressure:
		case AutomationTargetType::PolyPressure:
		case AutomationTargetType::DirectRoute:
			break;
		}
		return "others";
	}

	const processors::ParameterInfo* findStripParameter(uint32_t id)
	{
		const std::vector<processors::ParameterInfo>& list = stripParameters();
		const auto found = std::find_if(
			list.begin(), list.end(), [id](const processors::ParameterInfo& parameter) { return parameter.id == id; });
		return found != list.end() ? &*found : nullptr;
	}

	double stripValue(const ChannelSections& sections, uint32_t id) noexcept
	{
		using P = StripParameter;
		const auto flag = [](bool on) { return on ? 1.0 : 0.0; };
		if (isSurroundPan(id))
		{
			const SurroundField* field = findSurroundField(id);
			return field != nullptr ? sections.surround.*field->member : 0.0;
		}
		if (const StripField* field = findStripField(id))
			return sections.modules.*field->member;
		switch (id)
		{
		case P::PreGain:
			return sections.gain;
		case P::Phase:
			return flag(sections.phase);
		case P::LowCutOn:
			return flag(sections.lowCut.on);
		case P::LowCutFrequency:
			return sections.lowCut.frequency;
		case P::LowCutSlope:
			return slopeValue(sections.lowCut.slope);
		case P::HighCutOn:
			return flag(sections.highCut.on);
		case P::HighCutFrequency:
			return sections.highCut.frequency;
		case P::HighCutSlope:
			return slopeValue(sections.highCut.slope);
		case P::EqBypass:
			return flag(sections.eqBypass);
		case P::GateOn:
			return flag(sections.gate.on);
		case P::GateThreshold:
			return sections.gate.threshold;
		case P::GateRange:
			return sections.gate.range;
		case P::GateAttack:
			return sections.gate.attack;
		case P::GateRelease:
			return sections.gate.release;
		case P::CompressorOn:
			return flag(sections.compressor.on);
		case P::CompressorThreshold:
			return sections.compressor.threshold;
		case P::CompressorRatio:
			return sections.compressor.ratio;
		case P::CompressorAttack:
			return sections.compressor.attack;
		case P::CompressorRelease:
			return sections.compressor.release;
		case P::CompressorMakeup:
			return sections.compressor.makeup;
		case P::LimiterOn:
			return flag(sections.limiter.on);
		case P::LimiterThreshold:
			return sections.limiter.threshold;
		case P::LimiterRelease:
			return sections.limiter.release;
		default:
			break;
		}
		const uint32_t number = bandOf(id);
		if (number == 0)
			return 0.0;
		const EqBand& band = sections.eq[number - 1];
		switch (id % 10)
		{
		case P::BandOn:
			return flag(band.on);
		case P::BandType:
			return typeValue(band.type);
		case P::BandFrequency:
			return band.frequency;
		case P::BandGain:
			return band.gain;
		default:
			return band.q;
		}
	}

	void setStripValue(ChannelSections& sections, uint32_t id, double value) noexcept
	{
		using P = StripParameter;
		const bool on = value >= 0.5;
		if (isSurroundPan(id))
		{
			if (const SurroundField* field = findSurroundField(id))
				sections.surround.*field->member = value;
			return;
		}
		if (const StripField* field = findStripField(id))
		{
			sections.modules.*field->member = value;
			return;
		}
		switch (id)
		{
		case P::PreGain:
			sections.gain = value;
			return;
		case P::Phase:
			sections.phase = on;
			return;
		case P::LowCutOn:
			sections.lowCut.on = on;
			return;
		case P::LowCutFrequency:
			sections.lowCut.frequency = value;
			return;
		case P::LowCutSlope:
			sections.lowCut.slope = slopeOf(value);
			return;
		case P::HighCutOn:
			sections.highCut.on = on;
			return;
		case P::HighCutFrequency:
			sections.highCut.frequency = value;
			return;
		case P::HighCutSlope:
			sections.highCut.slope = slopeOf(value);
			return;
		case P::EqBypass:
			sections.eqBypass = on;
			return;
		case P::GateOn:
			sections.gate.on = on;
			return;
		case P::GateThreshold:
			sections.gate.threshold = value;
			return;
		case P::GateRange:
			sections.gate.range = value;
			return;
		case P::GateAttack:
			sections.gate.attack = value;
			return;
		case P::GateRelease:
			sections.gate.release = value;
			return;
		case P::CompressorOn:
			sections.compressor.on = on;
			return;
		case P::CompressorThreshold:
			sections.compressor.threshold = value;
			return;
		case P::CompressorRatio:
			sections.compressor.ratio = value;
			return;
		case P::CompressorAttack:
			sections.compressor.attack = value;
			return;
		case P::CompressorRelease:
			sections.compressor.release = value;
			return;
		case P::CompressorMakeup:
			sections.compressor.makeup = value;
			return;
		case P::LimiterOn:
			sections.limiter.on = on;
			return;
		case P::LimiterThreshold:
			sections.limiter.threshold = value;
			return;
		case P::LimiterRelease:
			sections.limiter.release = value;
			return;
		default:
			break;
		}
		const uint32_t number = bandOf(id);
		if (number == 0)
			return;
		EqBand& band = sections.eq[number - 1];
		switch (id % 10)
		{
		case P::BandOn:
			band.on = on;
			break;
		case P::BandType:
			if (number == 1 || number == 4) // bands 2 and 3 are bells
				band.type = bandType(static_cast<int>(number), value);
			break;
		case P::BandFrequency:
			band.frequency = value;
			break;
		case P::BandGain:
			band.gain = value;
			break;
		default:
			band.q = value;
			break;
		}
	}
}
