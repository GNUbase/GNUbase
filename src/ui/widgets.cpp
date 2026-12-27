// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/widgets.h"

#include "ui/eqdisplay.h"
#include "ui/rmlui.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/ElementUtilities.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Factory.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		// Whether no ancestor has display: none: what has is laid out once it shows.
		bool displayed(const Rml::Element& element)
		{
			const Rml::Element* up = &element;
			while (up != nullptr && up->GetComputedValues().display() != Rml::Style::Display::None)
				up = up->GetParentNode();
			return up == nullptr;
		}

		// <button>, and <menuitem> the same way: clicked with the mouse, or with Space or Enter while it has the focus
		// (RmlUi clicks the focused element). The disabled attribute gives it the :disabled state, and the shared style
		// sheet lets clicks pass through it and takes its focus. With type="toggle" a click turns it on or off: the
		// checked attribute, shown by the state class .checked, and a change event with the new state as a bool, so
		// data-checked binds it.
		class Button final : public Rml::Element
		{
		public:
			using Rml::Element::Element;

			void ProcessDefaultAction(Rml::Event& event) override
			{
				Rml::Element::ProcessDefaultAction(event);
				if (event == Rml::EventId::Click && !HasAttribute("disabled") &&
					GetAttribute<Rml::String>("type", "") == "toggle")
				{
					const bool checked = !HasAttribute("checked");
					if (checked)
						SetAttribute("checked", "");
					else
						RemoveAttribute("checked");
					Rml::Dictionary parameters;
					parameters["value"] = checked;
					DispatchEvent(Rml::EventId::Change, parameters);
				}
			}

		protected:
			void OnAttributeChange(const Rml::ElementAttributes& changed) override
			{
				Rml::Element::OnAttributeChange(changed);
				if (changed.count("disabled") != 0)
					SetPseudoClass("disabled", HasAttribute("disabled"));
				if (changed.count("checked") != 0)
					SetClass("checked", HasAttribute("checked"));
			}
		};
	}

	namespace widgets
	{
		std::optional<float> parse(const std::string& text)
		{
			std::istringstream in(text);
			in.imbue(std::locale::classic());
			float value = 0.0F;
			if (!(in >> value) || !std::isfinite(value))
				return std::nullopt;
			return value;
		}

		std::string format(float value, std::optional<int> decimals)
		{
			std::ostringstream out;
			out.imbue(std::locale::classic());
			if (decimals)
				out << std::fixed << std::setprecision(*decimals);
			else
				out << std::setprecision(7);
			out << value;
			return out.str();
		}

		float number(const Rml::Element& element, const std::string& attribute, float fallback)
		{
			return parse(element.GetAttribute<Rml::String>(attribute, "")).value_or(fallback);
		}

		namespace
		{
			// The volume scale's levels and their positions, straight lines between them; the maximum is at 1.
			constexpr std::array<std::pair<float, float>, 9> g_volumeScale = {
				{{g_silence, 0.0F}, {-60.0F, 0.03F}, {-48.0F, 0.08F}, {-36.0F, 0.15F}, {-24.0F, 0.25F}, {-18.0F, 0.32F},
					{-12.0F, 0.42F}, {-6.0F, 0.55F}, {0.0F, 0.75F}}};

			// Where x is on the line through two points.
			float between(float x, float fromX, float toX, float fromY, float toY)
			{
				return toX > fromX ? fromY + ((x - fromX) / (toX - fromX) * (toY - fromY)) : toY;
			}
		}

		float volumePosition(float decibels, float maximum)
		{
			if (decibels >= maximum)
				return 1.0F;
			std::pair<float, float> low = g_volumeScale.front();
			if (decibels <= low.first)
				return low.second;
			for (const auto& high : g_volumeScale)
			{
				if (decibels < high.first)
					return between(decibels, low.first, high.first, low.second, high.second);
				low = high;
			}
			return between(decibels, low.first, maximum, low.second, 1.0F);
		}

		float volumeAt(float position, float maximum)
		{
			if (position >= 1.0F)
				return maximum;
			std::pair<float, float> low = g_volumeScale.front();
			if (position <= low.second)
				return low.first;
			for (const auto& high : g_volumeScale)
			{
				if (position < high.second)
					return between(position, low.second, high.second, low.first, high.first);
				low = high;
			}
			return between(position, low.second, 1.0F, low.first, maximum);
		}

		int nextGesture()
		{
			static int last = 0;
			return ++last;
		}

		Rml::Element* appendPart(Rml::Element& parent, const std::string& className)
		{
			Rml::ElementPtr part = Rml::Factory::InstanceElement(&parent, "*", "div", Rml::XMLAttributes());
			part->SetClass(className, true);
			return parent.AppendChild(std::move(part));
		}

		void showText(Rml::Element& element, const std::string& text)
		{
			auto* shown =
				element.GetNumChildren() == 1 ? rmlui_dynamic_cast<Rml::ElementText*>(element.GetChild(0)) : nullptr;
			const auto oneLine = [](const std::string& line)
			{ return !line.empty() && line.find_first_of(" \t\n") == std::string::npos; };
			// Spaces may wrap or collapse, and a text-transform changes what shows: the layout does those.
			const bool lays = displayed(element);
			if (shown == nullptr || text.empty() ||
				(lays &&
					(!oneLine(text) || !oneLine(shown->GetText()) ||
						shown->GetComputedValues().text_transform() != Rml::Style::TextTransform::None)))
			{
				element.SetInnerRML(Rml::StringUtilities::EncodeRml(text));
				return;
			}
			const auto width = static_cast<float>(Rml::ElementUtilities::GetStringWidth(shown, text));
			const auto before = static_cast<float>(Rml::ElementUtilities::GetStringWidth(shown, shown->GetText()));
			float left = 0.0F; // of the line, from where the layout put the text
			if (lays && width != before)
			{
				// A block is as wide as what it is in, not as its text: a text that fits it aligns itself.
				const float space = element.GetBox().GetSize().x - width;
				if (element.GetComputedValues().display() != Rml::Style::Display::Block || space < 0.0F)
				{
					element.SetInnerRML(Rml::StringUtilities::EncodeRml(text));
					return;
				}
				const Rml::Style::TextAlign align = element.GetComputedValues().text_align();
				if (align == Rml::Style::TextAlign::Right)
					left = space;
				else if (align == Rml::Style::TextAlign::Center)
					left = space / 2.0F;
				left -= shown->GetAbsoluteOffset(Rml::BoxArea::Content).x -
					element.GetAbsoluteOffset(Rml::BoxArea::Content).x;
			}
			shown->SuppressAutoLayout(); // of this text only: the next one that needs a layout is a new element
			shown->SetText(text);
			shown->ClearLines();
			shown->AddLine({std::round(left), 0.0F}, text);
		}

		void fill(Rml::Element& element, const Options& options, const std::string& value)
		{
			auto* select = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(&element);
			if (select == nullptr)
				return;
			bool same = select->GetNumOptions() == static_cast<int>(options.size());
			for (int i = 0; same && i < select->GetNumOptions(); ++i)
			{
				const Rml::Element* option = select->GetOption(i);
				same = option->GetAttribute<Rml::String>("value", "") == options[static_cast<size_t>(i)].first &&
					option->GetInnerRML() == Rml::StringUtilities::EncodeRml(options[static_cast<size_t>(i)].second);
			}
			// A change that the selection below sends may fill the same list again: that fill is dropped, and the list
			// keeps this one's options. So is one from the change of another list that such a change fills, at any
			// depth: the lists being filled are kept until their fills end (#1748).
			static std::vector<const Rml::Element*> filling;
			if (std::find(filling.begin(), filling.end(), &element) != filling.end())
				return;
			if (!same)
			{
				// The new options come before the old ones go, with the value selected among them, so that the list
				// doesn't lose its selection in between: that would send a change to "", which a list of root keys
				// takes for a choice of none (#1644).
				filling.push_back(&element);
				const int old = select->GetNumOptions();
				int chosen = -1;
				for (const auto& [optionValue, text] : options)
				{
					const int index = select->Add(Rml::StringUtilities::EncodeRml(text), optionValue);
					if (chosen < 0 && optionValue == value)
						chosen = index;
				}
				if (chosen >= 0)
					select->SetSelection(chosen);
				for (int i = 0; i < old; ++i)
					select->Remove(0);
				filling.pop_back();
			}
			if (select->GetValue() != value)
				select->SetValue(value);
		}

		void markUserOptions(Rml::Element& element)
		{
			if (auto* list = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(&element))
				for (int i = 0; i < list->GetNumOptions(); ++i)
					if (Rml::Element* option = list->GetOption(i);
						option != nullptr && !option->GetAttribute<Rml::String>("value", "").empty())
						option->SetAttribute("data-i18n-user", "");
		}
	}

	namespace
	{
		// The text of the element's descendants, without the keys that a menu item shows (ui/mainmenu.h).
		void collectText(const Rml::Element& element, std::string& text)
		{
			if (const auto* node = rmlui_dynamic_cast<const Rml::ElementText*>(&element))
				text += node->GetText();
			// Not the menu of a submenu's item, which has items of its own.
			if (element.IsClassSet("menu-keys") || element.GetTagName() == "menu")
				return;
			for (int i = 0; i < element.GetNumChildren(); ++i)
				collectText(*element.GetChild(i), text);
		}
	}

	std::string labelOf(const Rml::Element& element)
	{
		std::string text;
		collectText(element, text);
		std::string result;
		bool space = false;
		for (const char c : text)
		{
			if (c == ' ' || c == '\n' || c == '\t' || c == '\r')
			{
				space = !result.empty();
				continue;
			}
			if (space)
				result += ' ';
			space = false;
			result += c;
		}
		return result;
	}

	bool inside(const Rml::Element* element, const Rml::Element* ancestor)
	{
		for (; element != nullptr; element = element->GetParentNode())
			if (element == ancestor)
				return true;
		return false;
	}

	void registerWidgets(RmlUi& rmlui, const StringTable& strings, const KeyCommands* keys)
	{
		rmlui.registerElement<Button>("button");
		rmlui.registerElement<Button>("menuitem");
		registerValueWidgets(rmlui);
		registerPopupWidgets(rmlui, keys);
		registerViewWidgets(rmlui);
		registerColorWidgets(rmlui, strings);
		registerFadeWidgets(rmlui);
		registerEqDisplay(rmlui);
	}
}
