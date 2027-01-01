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
	// 485-488), slot after slot.
	struct ModuleControl
	{
		engine::StripParameter::Id id;
		const char* title;     // a text of the string table
		const char* label;     // a switch's text, null for a number
		const char* shownWith; // the slot, and the type of its module that has the control unless all have it
	};

	inline constexpr std::array<ModuleControl, 22> g_moduleControls = {{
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
		{engine::StripParameter::SaturationDrive, "channelStrip.saturationDrive", nullptr, "saturation"},
		{engine::StripParameter::SaturationLow, "channelStrip.saturationLow", nullptr, "saturation"},
		{engine::StripParameter::SaturationOutput, "channelStrip.saturationOutput", nullptr, "saturation"},
		{engine::StripParameter::SaturationHigh, "channelStrip.saturationHigh", nullptr, "saturation"},
		{engine::StripParameter::SaturationDual, "channelStrip.saturationDual", "channelStrip.dual", "saturation.tape"},
		{engine::StripParameter::SaturationAutoGain, "channelStrip.saturationAutoGain", "channelStrip.autoGain",
			"saturation.tape"},
		{engine::StripParameter::MaximizerOptimize, "channelStrip.maximizerOptimize", nullptr, "limiter.maximizer"},
		{engine::StripParameter::MaximizerMix, "channelStrip.maximizerMix", nullptr, "limiter.maximizer"},
		{engine::StripParameter::MaximizerOutput, "channelStrip.maximizerOutput", nullptr, "limiter.maximizer"},
		{engine::StripParameter::MaximizerSoftClip, "channelStrip.maximizerSoftClip", "channelStrip.softClip",
			"limiter.maximizer"},
	}};

	// The RML of an element with the types of its slot's module that show it (ModuleControl::shownWith).
	inline std::string shownWith(std::string rml, const std::string& with)
	{
		if (with.find('.') != std::string::npos)
			rml.insert(rml.find(' '), " strip-module=\"" + with + "\"");
		return rml;
	}

	// The RML of a slot's controls: number and toggle make one from its channel.set path, its title and its range and
	// unit or its label.
	template <typename Number, typename Toggle>
	std::string moduleControls(const std::string& slot, const Number& number, const Toggle& toggle)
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
			rml += shownWith(control.label != nullptr
					? toggle(path, control.title, control.label)
					: number(path, control.title, Range{info->minimum, info->maximum, info->defaultValue}, info->unit),
				with);
		}
		return rml;
	}

	// Sets hiddenClass on the elements in root whose slot has another type of module in strip, channel.set's object.
	inline void showModules(Rml::Element& root, const engine::Json& strip, const char* hiddenClass)
	{
		Rml::ElementList elements;
		root.QuerySelectorAll(elements, "[strip-module]");
		for (Rml::Element* element : elements)
		{
			const auto with = element->GetAttribute<Rml::String>("strip-module", "");
			const size_t dot = with.find('.');
			const auto slot = strip.find(with.substr(0, dot));
			if (slot != strip.end())
				element->SetClass(hiddenClass, slot->value("type", std::string()) != with.substr(dot + 1));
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
			return {{"tape", strings.text("channelStrip.tape")}, {"tube", strings.text("channelStrip.tube")}};
		if (param == "strip.limiter.type")
			return {{"brickwall", strings.text("channelStrip.brickwall")},
				{"maximizer", strings.text("channelStrip.maximizer")}};
		return {};
	}
}
