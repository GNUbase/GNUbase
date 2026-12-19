// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/livereload.h"

#include "platform/log.h"
#include "ui/rmlui.h"
#include "ui/shell.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Factory.h>
#include <RmlUi/Core/StringUtilities.h>
#include <RmlUi/Core/Variant.h>

#include <exception>
#include <filesystem>
#include <vector>

namespace gnubase::ui
{
	size_t reloadChangedDocuments(FileInterface& files, Shell& shell)
	{
		const std::vector<std::filesystem::path> changed = files.changedFiles();
		if (changed.empty())
			return 0;
		for (const std::filesystem::path& file : changed)
			logging::info("{} changed; loading the documents again", file.u8string());
		Rml::Factory::ClearStyleSheetCache();
		Rml::Factory::ClearTemplateCache();

		size_t reloaded = 0;
		for (Window* window : shell.windows())
		{
			Rml::Context& context = window->context();
			std::vector<Rml::ElementDocument*> documents;
			documents.reserve(static_cast<size_t>(context.GetNumDocuments()));
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				documents.push_back(context.GetDocument(i));
			for (Rml::ElementDocument* document : documents)
			{
				// RmlUi writes a Windows drive's colon as | in source URLs.
				const Rml::String& source = document->GetSourceURL();
				if (!files.hasRead(std::filesystem::u8path(Rml::StringUtilities::Replace(source, '|', ':'))))
					continue; // not from a file
				Rml::ElementDocument* loaded = context.LoadDocument(source);
				if (loaded == nullptr)
				{
					logging::warning("{} couldn't be loaded again; the window keeps the old document", source);
					continue;
				}
				if (document->IsVisible())
					loaded->Show();
				// Code that filled the old document in fills the new one, while the old one is still there.
				document->DispatchEvent(
					g_documentReloadEvent, {{"document", Rml::Variant(static_cast<void*>(loaded))}});
				document->Close();
				++reloaded;
			}
			window->requestRender();
		}
		return reloaded;
	}

	ReloadHook::ReloadHook(Rml::ElementDocument& document, Fill before, Fill after)
		: m_before(*this, std::move(before)), m_after(*this, std::move(after)), m_event(g_documentReloadEvent)
	{
		m_before.document = document.GetObserverPtr();
		m_after.document = m_before.document;
		document.AddEventListener(m_event, &m_before);
		m_before.listening = true;
	}

	ReloadHook::~ReloadHook()
	{
		for (Phase* phase : {&m_before, &m_after})
			if (Rml::Element* document = phase->document.get(); document != nullptr && phase->listening)
				document->RemoveEventListener(m_event, phase);
	}

	void ReloadHook::afterAttach()
	{
		if (Rml::Element* document = m_after.document.get(); document != nullptr && m_after.fill && !m_after.listening)
		{
			document->AddEventListener(m_event, &m_after);
			m_after.listening = true;
		}
	}

	void ReloadHook::Phase::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* old = document.get();
		if (old == nullptr || event.GetTargetElement() != old)
			return;
		// Only another document of the same context takes its place, whatever pointer the event has.
		Rml::Context* context = old->GetContext();
		const void* named = event.GetParameter<void*>("document", nullptr);
		Rml::ElementDocument* loaded = nullptr;
		for (int i = 0; context != nullptr && i < context->GetNumDocuments(); ++i)
			if (Rml::ElementDocument* candidate = context->GetDocument(i); candidate != old && candidate == named)
				loaded = candidate;
		if (loaded == nullptr)
			return;
		old->RemoveEventListener(owner.m_event, this);
		loaded->AddEventListener(owner.m_event, this);
		document = loaded->GetObserverPtr();
		try
		{
			fill(*loaded);
		}
		catch (const std::exception& error)
		{
			logging::warning(
				"{} couldn't be filled again after it was loaded again: {}", loaded->GetSourceURL(), error.what());
		}
	}
}
