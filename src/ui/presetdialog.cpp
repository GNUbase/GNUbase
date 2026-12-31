// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/presetdialog.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/StringUtilities.h>

#include <cstddef>

namespace gnubase::ui::presetdialog
{
	std::string rows(const engine::Json& presets, const std::string& deleteLabel)
	{
		std::string result;
		for (size_t i = 0; i < presets.size(); ++i)
			result += R"(<div class="preset" index=")" + std::to_string(i) + R"("><input type="text" value=")" +
				Rml::StringUtilities::EncodeRml(presets[i].value("name", std::string())) + R"("/><button>)" +
				Rml::StringUtilities::EncodeRml(deleteLabel) + "</button></div>";
		return result;
	}

	Changes read(Rml::Element& list, const engine::Json& organized)
	{
		Changes changes;
		Rml::ElementList rowElements;
		list.QuerySelectorAll(rowElements, ".preset");
		for (Rml::Element* row : rowElements)
		{
			const int index = row->GetAttribute<int>("index", -1);
			if (index < 0 || index >= static_cast<int>(organized.size()))
				continue;
			engine::Json preset = organized[static_cast<size_t>(index)];
			const std::string from = preset.at("name").get<std::string>();
			if (row->IsClassSet("deleted"))
			{
				changes.removed.push_back(from);
				continue;
			}
			const std::string text = valueOf(row->QuerySelector("input"));
			if (!text.empty() && text != from)
			{
				changes.renamed.emplace_back(from, text);
				preset["name"] = text;
			}
			changes.presets.push_back(std::move(preset));
		}
		return changes;
	}

	std::string resultOf(Rml::Element* element)
	{
		while (element != nullptr && !element->HasAttribute("result"))
			element = element->GetParentNode();
		return element != nullptr && !element->HasAttribute("disabled")
			? element->GetAttribute<Rml::String>("result", "")
			: std::string();
	}

	std::string valueOf(Rml::Element* field)
	{
		auto* control = dynamic_cast<Rml::ElementFormControl*>(field);
		return control != nullptr ? control->GetValue() : std::string();
	}
}
