// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/localization.h"

#include "ui/rmlui.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Plugin.h>

#include <memory>
#include <string>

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
				Rml::ElementList elements;
				document->QuerySelectorAll(elements, "[data-i18n], [data-i18n-title]");
				// Replacing a parent's contents removes its children, so handle descendants first.
				for (auto it = elements.rbegin(); it != elements.rend(); ++it)
				{
					Rml::Element* element = *it;
					if (element->HasAttribute("data-i18n"))
					{
						const std::string text = m_strings.text(element->GetAttribute<std::string>("data-i18n", ""));
						element->SetInnerRML("");
						element->AppendChild(document->CreateTextNode(text));
					}
					if (element->HasAttribute("data-i18n-title"))
						element->SetAttribute(
							"title", m_strings.text(element->GetAttribute<std::string>("data-i18n-title", "")));
				}
			}

		private:
			const StringTable& m_strings;
		};
	}

	void registerLocalization(RmlUi& rmlui, const StringTable& strings)
	{
		rmlui.registerPlugin(std::make_unique<Localization>(strings));
	}
}
