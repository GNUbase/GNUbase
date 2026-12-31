// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/localization.h"

#include "ui/rmlui.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Factory.h>
#include <RmlUi/Core/Plugin.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		class Localization final : public Rml::Plugin
		{
		public:
			explicit Localization(const StringTable& strings) : m_strings(strings) {}
			int GetEventClasses() override { return EVT_DOCUMENT; }

			void OnDocumentLoad(Rml::ElementDocument* document) override
			{
				if (document->HasAttribute("data-i18n-document-title"))
					document->SetTitle(
						m_strings.text(document->GetAttribute<std::string>("data-i18n-document-title", "")));
				// The query below finds the elements inside the document, not the document's own attributes.
				if (document->HasAttribute("data-i18n-help"))
					document->SetAttribute(
						"help", m_strings.text(document->GetAttribute<std::string>("data-i18n-help", "")));
				localize(*document, m_strings);
			}

		private:
			const StringTable& m_strings;
		};
	}

	void localize(Rml::Element& root, const StringTable& strings)
	{
		Rml::ElementList elements;
		root.QuerySelectorAll(elements, "[data-i18n], [data-i18n-title], [data-i18n-label], [data-i18n-help]");
		// A drop-down list's options aren't DOM children once the list took them in, which it may do while the
		// document loads, so the query doesn't find them: they come through the list.
		Rml::ElementList selects;
		root.GetElementsByTagName(selects, "select");
		for (Rml::Element* select : selects)
			if (auto* list = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(select))
				for (int i = 0; i < list->GetNumOptions(); ++i)
				{
					const Rml::Element* option = list->GetOption(i);
					if (option != nullptr && option->HasAttribute("data-i18n") &&
						std::find(elements.begin(), elements.end(), option) == elements.end())
						elements.push_back(list->GetOption(i));
				}
		// Replacing a parent's contents removes its children, so handle descendants first.
		for (auto it = elements.rbegin(); it != elements.rend(); ++it)
		{
			Rml::Element* element = *it;
			if (element->HasAttribute("data-i18n"))
			{
				const std::string text = strings.text(element->GetAttribute<std::string>("data-i18n", ""));
				element->SetInnerRML("");
				// Not through the document's CreateTextNode: root may not be in a document yet.
				Rml::ElementPtr node = Rml::Factory::InstanceElement(nullptr, "#text", "#text", Rml::XMLAttributes());
				if (auto* content = rmlui_dynamic_cast<Rml::ElementText*>(node.get()))
					content->SetText(text);
				element->AppendChild(std::move(node));
			}
			if (element->HasAttribute("data-i18n-title"))
				element->SetAttribute("title", strings.text(element->GetAttribute<std::string>("data-i18n-title", "")));
			if (element->HasAttribute("data-i18n-help"))
				element->SetAttribute("help", strings.text(element->GetAttribute<std::string>("data-i18n-help", "")));
			if (element->HasAttribute("data-i18n-label"))
				element->SetAttribute("label", strings.text(element->GetAttribute<std::string>("data-i18n-label", "")));
		}
	}

	void registerLocalization(RmlUi& rmlui, const StringTable& strings)
	{
		rmlui.registerPlugin(std::make_unique<Localization>(strings));
	}

	namespace
	{
		// Each argument goes in as a marker that neither the message nor encoding contains, and is then replaced with
		// its span: substitution takes one pass, so an argument's own text is never taken for a marker.
		StringTable::Arguments markerArguments(
			const StringTable::Arguments& arguments, std::vector<std::string>& markers)
		{
			auto marker = [](size_t index) { return "\x1F" + std::to_string(index) + "\x1F"; };
			StringTable::Arguments marked;
			size_t index = 0;
			for (const auto& argument : arguments)
			{
				markers.push_back(marker(index++));
				marked.emplace(argument.first, markers.back());
			}
			return marked;
		}

		std::string replaceMarkers(
			const std::string& rml, const StringTable::Arguments& arguments, const std::vector<std::string>& markers)
		{
			std::string encoded = Rml::StringUtilities::EncodeRml(rml);
			size_t index = 0;
			for (const auto& argument : arguments)
			{
				const std::string span =
					"<span data-i18n-user=\"\">" + Rml::StringUtilities::EncodeRml(argument.second) + "</span>";
				const std::string& found = markers.at(index++);
				for (size_t at = encoded.find(found); at != std::string::npos;
					at = encoded.find(found, at + span.size()))
					encoded.replace(at, found.size(), span);
			}
			return encoded;
		}
	}

	std::string localizedRml(const StringTable& strings, std::string_view id, const StringTable::Arguments& arguments)
	{
		std::vector<std::string> markers;
		const StringTable::Arguments marked = markerArguments(arguments, markers);
		return replaceMarkers(strings.text(id, marked), arguments, markers);
	}

	std::string localizedRml(
		const StringTable& strings, std::string_view id, uint64_t count, const StringTable::Arguments& arguments)
	{
		std::vector<std::string> markers;
		const StringTable::Arguments marked = markerArguments(arguments, markers);
		return replaceMarkers(strings.plural(id, count, marked), arguments, markers);
	}
}
