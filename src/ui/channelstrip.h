// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/stripparameters.h"
#include "engine/schema.h"
#include "platform/text.h"
#include "ui/stringtable.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Element.h>

#include <array>
#include <cstddef>
#include <string>

// The channel strip's Pre, Equalizer and Strip controls (reference manual pp. 473-489): their ranges, defaults and
// choices in one place, so that the mixer's sections and the inspector's show the same settings.
namespace gnubase::ui::channelstrip
{
	// A control's minimum and maximum, and the value its default attribute gives.
	struct Range
	{
		double minimum;
		double maximum;
		double fallback;
	};

	inline constexpr Range g_preGain{-24.0, 24.0, 0.0};
	inline constexpr Range g_lowCutFrequency{20.0, 20000.0, 20.0};
	inline constexpr Range g_highCutFrequency{50.0, 20000.0, 20000.0};
	inline constexpr Range g_eqGain{-24.0, 24.0, 0.0};
	inline constexpr std::array<double, 4> g_eqFrequencies{100.0, 500.0, 2000.0, 8000.0};
	inline constexpr std::array<double, 4> g_eqQs{0.71, 1.0, 1.0, 0.71};
	inline constexpr Range g_gateThreshold{-80.0, 0.0, -40.0};
	inline constexpr Range g_gateRange{-80.0, 0.0, -80.0};
	inline constexpr Range g_gateAttack{0.01, 100.0, 0.1};
	inline constexpr Range g_gateRelease{1.0, 4000.0, 100.0};
	inline constexpr Range g_compressorThreshold{-60.0, 0.0, -20.0};
	inline constexpr Range g_compressorRatio{1.0, 20.0, 4.0};
	inline constexpr Range g_compressorAttack{0.1, 100.0, 10.0};
	inline constexpr Range g_compressorRelease{10.0, 2000.0, 100.0};
	inline constexpr Range g_compressorMakeup{0.0, 24.0, 0.0};
	inline constexpr Range g_limiterThreshold{-30.0, 0.0, 0.0};
	inline constexpr Range g_limiterRelease{1.0, 1000.0, 50.0};

	// The controls of the settings in engine::g_stripFields but the modules' switches and types (reference manual pp.
	// 482-488, 505-508), slot after slot.
	struct ModuleControl
	{
		engine::StripParameter::Id id;
		const char* title;     // a text of the string table
		const char* label;     // a switch's text, null for a number and for a list of choices
		const char* shownWith; // the slot, and the types of its module that have the control unless all have it
	};

	inline constexpr std::array<ModuleControl, 74> g_moduleControls = {{
		{engine::StripParameter::GateAutoRelease, "channelStrip.autoRelease", "channelStrip.auto", "gate"},
		{engine::StripParameter::GateFilter, "channelStrip.filter", "channelStrip.filterShort", "gate"},
		{engine::StripParameter::GateFilterFrequency, "channelStrip.filterFrequency", nullptr, "gate"},
		{engine::StripParameter::GateFilterQ, "mixer.qFactor", nullptr, "gate"},
		{engine::StripParameter::GateListen, "channelStrip.listen", "channelStrip.listenShort", "gate"},
		{engine::StripParameter::GateSideChain, "channelStrip.sideChain", "channelStrip.sideChainShort", "gate"},
		{engine::StripParameter::CompressorAutoRelease, "channelStrip.autoRelease", "channelStrip.auto",
			"compressor.standard"},
		{engine::StripParameter::CompressorAutoMakeup, "channelStrip.autoMakeup", "channelStrip.autoGain",
			"compressor.standard"},
		{engine::StripParameter::CompressorSoftKnee, "channelStrip.softKnee", "channelStrip.softKneeShort",
			"compressor.standard"},
		{engine::StripParameter::CompressorHighRatio, "channelStrip.highRatioTip", "channelStrip.highRatioShort",
			"compressor.standard"},
		{engine::StripParameter::CompressorHold, "channelStrip.hold", nullptr, "compressor.standard"},
		{engine::StripParameter::CompressorAnalysis, "channelStrip.analysis", nullptr, "compressor.standard"},
		{engine::StripParameter::CompressorDryMix, "channelStrip.dryMix", nullptr, "compressor.standard"},
		{engine::StripParameter::TubeInput, "channelStrip.input", nullptr, "compressor.tube"},
		{engine::StripParameter::TubeDrive, "channelStrip.drive", nullptr, "compressor.tube"},
		{engine::StripParameter::TubeOutput, "channelStrip.output", nullptr, "compressor.tube"},
		{engine::StripParameter::TubeMix, "channelStrip.mix", nullptr, "compressor.tube"},
		{engine::StripParameter::TubeCharacter, "channelStrip.character", nullptr, "compressor.tube"},
		{engine::StripParameter::TubeAttack, "channelStrip.attack", nullptr, "compressor.tube"},
		{engine::StripParameter::TubeRelease, "channelStrip.release", nullptr, "compressor.tube"},
		{engine::StripParameter::TubeAutoRelease, "channelStrip.autoRelease", "channelStrip.auto", "compressor.tube"},
		{engine::StripParameter::TubeRatio, "mixer.ratio", nullptr, "compressor.tube"},
		{engine::StripParameter::TubeFilter, "channelStrip.filter", "channelStrip.filterShort", "compressor.tube"},
		{engine::StripParameter::TubeFilterType, "channelStrip.filterType", nullptr, "compressor.tube"},
		{engine::StripParameter::TubeFilterFrequency, "channelStrip.filterFrequency", nullptr, "compressor.tube"},
		{engine::StripParameter::TubeFilterQ, "mixer.qFactor", nullptr, "compressor.tube"},
		{engine::StripParameter::TubeListen, "channelStrip.listen", "channelStrip.listenShort", "compressor.tube"},
		{engine::StripParameter::VintageInput, "channelStrip.input", nullptr, "compressor.vintage"},
		{engine::StripParameter::VintageOutput, "channelStrip.output", nullptr, "compressor.vintage"},
		{engine::StripParameter::VintageMix, "channelStrip.mix", nullptr, "compressor.vintage"},
		{engine::StripParameter::VintageAttack, "channelStrip.attack", nullptr, "compressor.vintage"},
		{engine::StripParameter::VintageRelease, "channelStrip.release", nullptr, "compressor.vintage"},
		{engine::StripParameter::VintageAutoRelease, "channelStrip.autoRelease", "channelStrip.auto",
			"compressor.vintage"},
		{engine::StripParameter::VintagePunch, "channelStrip.punch", "channelStrip.punchShort", "compressor.vintage"},
		{engine::StripParameter::VintageRatio, "mixer.ratio", nullptr, "compressor.vintage"},
		{engine::StripParameter::CompressorSideChain, "channelStrip.sideChain", "channelStrip.sideChainShort",
			"compressor"},
		{engine::StripParameter::DeEsserThreshold, "channelStrip.deEsserThreshold", nullptr, "tools.deEsser"},
		{engine::StripParameter::DeEsserReduction, "channelStrip.deEsserReduction", nullptr, "tools.deEsser"},
		{engine::StripParameter::DeEsserRelease, "channelStrip.deEsserRelease", nullptr, "tools.deEsser"},
		{engine::StripParameter::DeEsserLow, "channelStrip.deEsserLow", nullptr, "tools.deEsser"},
		{engine::StripParameter::DeEsserHigh, "channelStrip.deEsserHigh", nullptr, "tools.deEsser"},
		{engine::StripParameter::DeEsserAuto, "channelStrip.deEsserAuto", "channelStrip.auto", "tools.deEsser"},
		{engine::StripParameter::DeEsserSolo, "channelStrip.deEsserSolo", "channelStrip.solo", "tools.deEsser"},
		{engine::StripParameter::DeEsserDiff, "channelStrip.deEsserDiff", "channelStrip.diff", "tools.deEsser"},
		{engine::StripParameter::ShaperAttack, "channelStrip.shaperAttack", nullptr, "tools.envelopeShaper"},
		{engine::StripParameter::ShaperLength, "channelStrip.shaperLength", nullptr, "tools.envelopeShaper"},
		{engine::StripParameter::ShaperRelease, "channelStrip.shaperRelease", nullptr, "tools.envelopeShaper"},
		{engine::StripParameter::ShaperOutput, "channelStrip.shaperOutput", nullptr, "tools.envelopeShaper"},
		{engine::StripParameter::ToolsSideChain, "channelStrip.sideChain", "channelStrip.sideChainShort", "tools"},
		{engine::StripParameter::SaturationDrive, "channelStrip.saturationDrive", nullptr, "saturation.tape|tube"},
		{engine::StripParameter::SaturationLow, "channelStrip.saturationLow", nullptr, "saturation.tape|tube"},
		{engine::StripParameter::SaturationOutput, "channelStrip.saturationOutput", nullptr, "saturation.tape|tube"},
		{engine::StripParameter::SaturationHigh, "channelStrip.saturationHigh", nullptr, "saturation.tape|tube"},
		{engine::StripParameter::SaturationDual, "channelStrip.saturationDual", "channelStrip.dual", "saturation.tape"},
		{engine::StripParameter::SaturationAutoGain, "channelStrip.saturationAutoGain", "channelStrip.autoGain",
			"saturation.tape"},
		{engine::StripParameter::TapeSaturation, "channelStrip.saturation", nullptr, "saturation.tapeMachine"},
		{engine::StripParameter::TapeHighAdjust, "channelStrip.tapeHighAdjust", nullptr, "saturation.tapeMachine"},
		{engine::StripParameter::TapeOutput, "channelStrip.saturationOutput", nullptr, "saturation.tapeMachine"},
		{engine::StripParameter::TapeLow, "channelStrip.tapeLow", nullptr, "saturation.tapeMachine"},
		{engine::StripParameter::TapeHigh, "channelStrip.tapeHigh", nullptr, "saturation.tapeMachine"},
		{engine::StripParameter::TapeHighAdjustOn, "channelStrip.tapeHighAdjustOn", "channelStrip.tapeHighAdjustShort",
			"saturation.tapeMachine"},
		{engine::StripParameter::TapeSolo, "channelStrip.tapeSolo", "channelStrip.solo", "saturation.tapeMachine"},
		{engine::StripParameter::LimiterAutoRelease, "channelStrip.autoRelease", "channelStrip.auto",
			"limiter.brickwall"},
		{engine::StripParameter::MaximizerOptimize, "channelStrip.maximizerOptimize", nullptr, "limiter.maximizer"},
		{engine::StripParameter::MaximizerMix, "channelStrip.maximizerMix", nullptr, "limiter.maximizer"},
		{engine::StripParameter::MaximizerOutput, "channelStrip.maximizerOutput", nullptr, "limiter.maximizer"},
		{engine::StripParameter::MaximizerSoftClip, "channelStrip.maximizerSoftClip", "channelStrip.softClip",
			"limiter.maximizer"},
		{engine::StripParameter::MaximizerMode, "channelStrip.maximizerMode", nullptr, "limiter.maximizer"},
		{engine::StripParameter::MaximizerRelease, "channelStrip.maximizerRelease", nullptr, "limiter.maximizer"},
		{engine::StripParameter::MaximizerRecover, "channelStrip.maximizerRecover", nullptr, "limiter.maximizer"},
		{engine::StripParameter::StandardLimiterInput, "channelStrip.input", nullptr, "limiter.standard"},
		{engine::StripParameter::StandardLimiterOutput, "channelStrip.output", nullptr, "limiter.standard"},
		{engine::StripParameter::StandardLimiterRelease, "channelStrip.release", nullptr, "limiter.standard"},
		{engine::StripParameter::StandardLimiterAutoRelease, "channelStrip.autoRelease", "channelStrip.auto",
			"limiter.standard"},
	}};

	// The RML of an element with the types of its slot's module that show it (ModuleControl::shownWith).
	inline std::string shownWith(std::string rml, const std::string& with)
	{
		if (with.find('.') != std::string::npos)
			rml.insert(rml.find(' '), " strip-module=\"" + with + "\"");
		return rml;
	}

	// The RML of a slot's controls: number, toggle and choice make one from its channel.set path, its title and its
	// range and unit or its label.
	template <typename Number, typename Toggle, typename Choice> std::string moduleControls(
		const std::string& slot, const Number& number, const Toggle& toggle, const Choice& choice)
	{
		std::string rml;
		for (const ModuleControl& control : g_moduleControls)
		{
			const std::string with = control.shownWith;
			const engine::StripField* field = engine::findStripField(control.id);
			const engine::processors::ParameterInfo* info = engine::findStripParameter(control.id);
			if (with.substr(0, with.find('.')) != slot || field == nullptr || info == nullptr)
				continue;
			const std::string path = std::string("strip.") + field->module + "." + field->key;
			if (control.label != nullptr)
				rml += shownWith(toggle(path, control.title, control.label), with);
			else if (engine::choiceCount(*field) != 0)
				rml += shownWith(choice(path, control.title), with);
			else
				rml += shownWith(
					number(path, control.title, Range{info->minimum, info->maximum, info->defaultValue}, info->unit),
					with);
		}
		return rml;
	}

	// A module of the strip with its controls (reference manual pp. 481, 504): dragging its grip moves it in the signal
	// flow (InsertRack).
	inline std::string moduleRml(engine::StripPlace place, const StringTable& strings, const std::string& controls)
	{
		const std::string name = engine::g_stripPlaces.at(static_cast<size_t>(place));
		return R"(<div class="strip-module" module=")" + name +
			R"("><div class="strip-module-grip" data-i18n-title="channelStrip.moveModule" title=")" +
			Rml::StringUtilities::EncodeRml(strings.text("channelStrip.moveModule")) + R"("/>)" + controls +
			R"(<div class="strip-module-line"/></div>)";
	}

	// The equalizer's place among them: its controls are in a section of their own.
	inline std::string equalizerModuleRml(const StringTable& strings)
	{
		return moduleRml(engine::StripPlace::Equalizer, strings,
			R"(<div class="strip-module-name" data-i18n="mixer.section.eq">)" +
				Rml::StringUtilities::EncodeRml(strings.text("mixer.section.eq")) + "</div>");
	}

	// Puts the modules in root into the order of strip, channel.set's object.
	inline void orderModules(Rml::Element& root, const engine::Json& strip)
	{
		const auto order = strip.find("order");
		Rml::ElementList modules;
		root.QuerySelectorAll(modules, ".strip-module");
		if (order == strip.end() || order->size() != modules.size())
			return;
		bool same = true;
		for (size_t i = 0; i < modules.size(); ++i)
			same = same && modules[i]->GetAttribute<Rml::String>("module", "") == order->at(i).get<std::string>();
		for (size_t i = 0; !same && i < order->size(); ++i)
			for (Rml::Element* module : modules)
				if (module->GetAttribute<Rml::String>("module", "") == order->at(i).get<std::string>())
					if (Rml::Element* parent = module->GetParentNode())
						parent->AppendChild(parent->RemoveChild(module));
	}

	// Sets hiddenClass on the elements in root whose slot has another type of module in strip, channel.set's object,
	// and puts the modules in their order.
	inline void showModules(Rml::Element& root, const engine::Json& strip, const char* hiddenClass)
	{
		orderModules(root, strip);
		Rml::ElementList elements;
		root.QuerySelectorAll(elements, "[strip-module]");
		for (Rml::Element* element : elements)
		{
			const auto with = element->GetAttribute<Rml::String>("strip-module", "");
			const size_t dot = with.find('.');
			const auto slot = strip.find(with.substr(0, dot));
			if (slot != strip.end())
				element->SetClass(hiddenClass,
					("|" + with.substr(dot + 1) + "|").find("|" + slot->value("type", std::string()) + "|") ==
						std::string::npos);
		}
	}

	inline Range eqFrequency(int band)
	{
		return {20.0, 20000.0, g_eqFrequencies.at(static_cast<size_t>(band - 1))};
	}

	inline Range eqQ(int band)
	{
		return {0.1, 12.0, g_eqQs.at(static_cast<size_t>(band - 1))};
	}

	// The choices of a section's drop-down list (reference manual pp. 474 and 480): a cut filter's slope, the type
	// of EQ band 1 or 4, or a send panner's mode.
	inline widgets::Options choices(const std::string& param)
	{
		if (text::endsWith(param, ".panner"))
			return {{"balance", "Balance"}, {"combined", "Combined"}};
		if (text::endsWith(param, ".slope"))
			return {{"6", "6 dB"}, {"12", "12 dB"}, {"24", "24 dB"}, {"36", "36 dB"}, {"48", "48 dB"}};
		if (param == "eq.bands.1.type")
			return {{"bell", "Parametric"}, {"lowShelf", "Low Shelf"}, {"lowCut", "Low Cut"}};
		if (param == "eq.bands.4.type")
			return {{"bell", "Parametric"}, {"highShelf", "High Shelf"}, {"highCut", "High Cut"}};
		return {};
	}

	// The same with the choices' texts from the string table (mixer strips and channel settings, #52).
	inline widgets::Options choices(const std::string& param, const StringTable& strings)
	{
		if (text::endsWith(param, ".panner"))
			return {
				{"balance", strings.text("channelStrip.balance")}, {"combined", strings.text("channelStrip.combined")}};
		if (text::endsWith(param, ".slope"))
			return {{"6", strings.text("channelStrip.db", {{"value", "6"}})},
				{"12", strings.text("channelStrip.db", {{"value", "12"}})},
				{"24", strings.text("channelStrip.db", {{"value", "24"}})},
				{"36", strings.text("channelStrip.db", {{"value", "36"}})},
				{"48", strings.text("channelStrip.db", {{"value", "48"}})}};
		if (param == "eq.bands.1.type")
			return {{"bell", strings.text("channelStrip.parametric")},
				{"lowShelf", strings.text("channelStrip.lowShelf")}, {"lowCut", strings.text("channelStrip.lowCut")}};
		if (param == "eq.bands.4.type")
			return {{"bell", strings.text("channelStrip.parametric")},
				{"highShelf", strings.text("channelStrip.highShelf")},
				{"highCut", strings.text("channelStrip.highCut")}};
		if (param == "strip.tools.type")
			return {{"deEsser", strings.text("channelStrip.deEsser")},
				{"envelopeShaper", strings.text("channelStrip.envelopeShaper")}};
		if (param == "strip.saturation.type")
			return {{"tape", strings.text("channelStrip.tape")}, {"tube", strings.text("channelStrip.tube")},
				{"tapeMachine", strings.text("channelStrip.tapeMachine")}};
		if (param == "strip.limiter.type")
			return {{"brickwall", strings.text("channelStrip.brickwall")},
				{"maximizer", strings.text("channelStrip.maximizer")},
				{"standard", strings.text("channelStrip.standardLimiter")}};
		if (param == "strip.maximizer.mode")
			return {{"classic", strings.text("channelStrip.classic")}, {"modern", strings.text("channelStrip.modern")}};
		if (param == "strip.compressor.type")
			return {{"standard", strings.text("channelStrip.standardCompressor")},
				{"tube", strings.text("channelStrip.tubeCompressor")},
				{"vintage", strings.text("channelStrip.vintageCompressor")}};
		if (param == "strip.tubeCompressor.ratio")
			return {{"low", strings.text("channelStrip.lowRatio")}, {"high", strings.text("channelStrip.highRatio")}};
		if (param == "strip.tubeCompressor.filterType")
			return {{"lowPass", strings.text("channelStrip.lowPass")},
				{"bandPass", strings.text("channelStrip.bandPass")},
				{"highPass", strings.text("channelStrip.highPass")}};
		if (param == "strip.vintageCompressor.ratio")
			return {{"2:1", "2:1"}, {"4:1", "4:1"}, {"8:1", "8:1"}, {"20:1", "20:1"}};
		return {};
	}
}
