// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementInstancer.h>
#include <RmlUi/Core/Factory.h>

#include <stdexcept>
#include <string>
#include <utility>

namespace gnubase::test
{
	// Counts the layouts of the document it is put into: RmlUi lays out a document as a whole (#3177).
	class LayoutProbe
	{
	public:
		// Into the document of the window that has an element the selector matches.
		LayoutProbe(Rml::Context& context, const std::string& selector) : LayoutProbe(find(context, selector)) {}

		explicit LayoutProbe(Rml::ElementDocument& document)
		{
			static Rml::ElementInstancerGeneric<Counter> instancer;
			Rml::Factory::RegisterElementInstancer("layoutprobe", &instancer);
			document.AppendChild(document.CreateElement("layoutprobe"))->SetProperty("display", "block");
		}

		// The layouts since the last call.
		static int take() { return std::exchange(count(), 0); }

	private:
		static Rml::ElementDocument& find(Rml::Context& context, const std::string& selector)
		{
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				if (context.GetDocument(i)->QuerySelector(selector) != nullptr)
					return *context.GetDocument(i);
			throw std::invalid_argument("no document has " + selector);
		}

		static int& count()
		{
			static int layouts = 0;
			return layouts;
		}

		class Counter final : public Rml::Element
		{
		public:
			using Rml::Element::Element;

		protected:
			void OnLayout() override { ++count(); }
		};
	};
}
