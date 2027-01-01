// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/widgets.h"

#include "ui/elementinfo.h"
#include "ui/eqdisplay.h"
#include "ui/midiremotepanel.h"
#include "ui/modulatorgraph.h"
#include "ui/pannerview.h"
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
			// A block is as wide as what it is in, not as its text: a text that fits it aligns itself.
			const float space = element.GetBox().GetSize().x - width;
			const bool fits = element.GetComputedValues().display() == Rml::Style::Display::Block && space >= 0.0F;
			if (lays && width != before && !fits)
			{
				element.SetInnerRML(Rml::StringUtilities::EncodeRml(text));
				return;
			}
			// The line's place, from where the last layout put the text. That was another text, perhaps of another
			// width, also when this one is as wide as the one before. The renderer rounds both places to pixels.
			float left = 0.0F;
			if (lays && fits)
			{
				const Rml::Style::TextAlign align = element.GetComputedValues().text_align();
				if (align == Rml::Style::TextAlign::Right)
					left = space;
				else if (align == Rml::Style::TextAlign::Center)
					left = space / 2.0F;
				left = std::round(element.GetAbsoluteOffset(Rml::BoxArea::Content).x + left) -
					std::round(shown->GetAbsoluteOffset(Rml::BoxArea::Content).x);
			}
			shown->SuppressAutoLayout(); // of this text only: the next one that needs a layout is a new element
			shown->SetText(text);
			shown->ClearLines();
			shown->AddLine({left, 0.0F}, text);
		}

		std::string tagRml(const std::string& text)
		{
			return text.empty()
				? std::string()
				: R"( <span class="name-tag" data-i18n-user="">)" + Rml::StringUtilities::EncodeRml(text) + "</span>";
		}

		void fill(Rml::Element& element, const Options& options, const std::string& value, const OptionTags& tags)
		{
			const auto tagOf = [&tags](const std::string& option)
			{
				const auto tag = tags.find(option);
				return tag != tags.end() ? tag->second : std::string();
			};
			auto* select = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(&element);
			if (select == nullptr)
				return;
			bool same = select->GetNumOptions() == static_cast<int>(options.size());
			for (int i = 0; same && i < select->GetNumOptions(); ++i)
			{
				Rml::Element* option = select->GetOption(i);
				const auto& [optionValue, text] = options[static_cast<size_t>(i)];
				const std::string tag = tagOf(optionValue);
				same = option->GetAttribute<Rml::String>("value", "") == optionValue &&
					(tag.empty() ? option->GetInnerRML() == Rml::StringUtilities::EncodeRml(text)
								 : elementText(*option) == collapsed(text).append(" ").append(tag));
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
					const int index =
						select->Add(Rml::StringUtilities::EncodeRml(text) + tagRml(tagOf(optionValue)), optionValue);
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

		void markUserOptions(Rml::Element* element, const std::function<bool(const std::string&)>& user)
		{
			if (element == nullptr)
				return;
			if (auto* list = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(element))
				for (int i = 0; i < list->GetNumOptions(); ++i)
					if (Rml::Element* option = list->GetOption(i); option != nullptr &&
						!option->HasAttribute("data-i18n-user") && user(option->GetAttribute<Rml::String>("value", "")))
						option->SetAttribute("data-i18n-user", "");
		}

		void markUserOptions(Rml::Element& element)
		{
			markUserOptions(&element, [](const std::string& value) { return !value.empty(); });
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
		registerEqDisplay(rmlui, strings);
		registerModulatorGraph(rmlui);
		registerPannerView(rmlui);
		registerMidiRemotePanel(rmlui);
	}
}
