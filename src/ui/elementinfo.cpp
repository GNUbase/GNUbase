// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/elementinfo.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>

#include <cctype>
#include <cmath>

namespace gnubase::ui
{
	namespace
	{
		void collectText(Rml::Element& element, bool own, std::string& text)
		{
			if (const auto* node = rmlui_dynamic_cast<Rml::ElementText*>(&element))
				text += node->GetText() + ' ';
			for (int i = 0; i < element.GetNumChildren(); ++i)
			{
				Rml::Element& child = *element.GetChild(i);
				if (own &&
					(!child.IsVisible() || rmlui_dynamic_cast<Rml::ElementFormControl*>(&child) != nullptr ||
						child.GetTagName() == "button" || child.GetTagName() == "menu" ||
						child.IsClassSet("menu-keys")))
					continue;
				collectText(child, own, text);
			}
		}
	}

	std::string collapsed(const std::string& text)
	{
		std::string result;
		bool space = false;
		for (const char c : text)
		{
			if (std::isspace(static_cast<unsigned char>(c)) != 0)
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

	std::string elementText(Rml::Element& element)
	{
		std::string text;
		collectText(element, false, text);
		return collapsed(text);
	}

	std::string ownText(Rml::Element& element)
	{
		std::string text;
		collectText(element, true, text);
		return collapsed(text);
	}

	Rect borderBox(Rml::Element& element)
	{
		const Rml::Vector2f offset = element.GetAbsoluteOffset(Rml::BoxArea::Border);
		const Rml::Vector2f size = element.GetBox().GetSize(Rml::BoxArea::Border);
		return {static_cast<int>(std::lround(offset.x)), static_cast<int>(std::lround(offset.y)),
			static_cast<int>(std::lround(size.x)), static_cast<int>(std::lround(size.y))};
	}
}
