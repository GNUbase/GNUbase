// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>

#include "engine/document/volumescale.h"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// What the widget library's source files share (ui/widgets.h).
namespace gnubase::ui::widgets
{
	// A number as documents write it and users type it, "0.5" or "-6 dB", whatever the C locale is.
	std::optional<float> parse(const std::string& text);

	// The number with that many decimals, or as short as it goes without losing precision.
	std::string format(float value, std::optional<int> decimals = std::nullopt);

	// The attribute as a number, or the fallback if it's missing or not a number.
	float number(const Rml::Element& element, const std::string& attribute, float fallback);

	// The scale of volume faders and send levels (scale="volume"), from the engine (engine/document/volumescale.h):
	// where a level in dB is from the bottom, silence, to the top, the maximum, 0 to 1, and back. 0 dB is at three
	// quarters, and the scale is finest around it.
	inline constexpr float g_silence = static_cast<float>(engine::g_silence);
	inline float volumePosition(float decibels, float maximum)
	{
		return static_cast<float>(engine::volumePosition(decibels, maximum));
	}
	inline float volumeAt(float position, float maximum)
	{
		return static_cast<float>(engine::volumeAt(position, maximum));
	}

	// The number of the next gesture of any widget (the "gesture" of its change events): higher than all before. Only
	// on the UI thread.
	int nextGesture();

	// What other code asks of a widget with a number, a dynamic_cast from its element away.
	class NumberWidget
	{
	public:
		NumberWidget() = default;
		virtual ~NumberWidget() = default;
		NumberWidget(const NumberWidget&) = delete;
		NumberWidget& operator=(const NumberWidget&) = delete;
		NumberWidget(NumberWidget&&) = delete;
		NumberWidget& operator=(NumberWidget&&) = delete;

		// The value with its unit, which the widget's tooltip shows after its title, or empty: a value field shows
		// its value itself, and a widget without a unit or decimals attribute isn't meant to show one.
		virtual std::string readout() const = 0;
		// Takes a value the user typed, as one gesture of its own; false for text that isn't one.
		virtual bool enter(const std::string& typed) = 0;
	};

	// A part of a widget, which the themes draw by its class, e.g. a knob's pointer.
	Rml::Element* appendPart(Rml::Element& parent, const std::string& className);

	// Shows a text in an element that has no other content. A text without spaces that takes the space of the one
	// before, such as the time during playback, is changed in place: others have RmlUi lay out the whole document.
	void showText(Rml::Element& element, const std::string& text);

	// A drop-down list's choices: each option's value and text.
	using Options = std::vector<std::pair<std::string, std::string>>;

	// A tag beside a name, such as a plugin's format, as RML; nothing without a text.
	std::string tagRml(const std::string& text);

	// The texts of the tags beside the options with these values.
	using OptionTags = std::map<std::string, std::string>;

	// Fills a drop-down list (a select) with the options, unless it has them, and selects the value. A fill of the
	// same list from the change that this one sends is dropped.
	void fill(Rml::Element& element, const Options& options, const std::string& value, const OptionTags& tags = {});

	// Marks a drop-down list's options that have a value as user data, such as names, which the pseudo-localization
	// audit skips (docs/features/localization.md); an entry without one, such as "None", stays a fixed text.
	void markUserOptions(Rml::Element& element);

	// The same for the options whose value matches user, for example names among fixed entries. Options that are
	// marked already are left alone, since setting the attribute makes RmlUi restyle the option and its siblings.
	void markUserOptions(Rml::Element* element, const std::function<bool(const std::string&)>& user);

	// Hands events to a function: a widget listens with a member, since an element can't be its own listener
	// without a second base class. Listeners must go before the elements they listen to, so a widget removes them in
	// its destructor.
	class Listener final : public Rml::EventListener
	{
	public:
		explicit Listener(std::function<void(Rml::Event&)> handle) : m_handle(std::move(handle)) {}
		void ProcessEvent(Rml::Event& event) override { m_handle(event); }

	private:
		std::function<void(Rml::Event&)> m_handle;
	};
}
