// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstddef>
#include <functional>

// Live reload: the UI's RML and RCSS files can be edited while GNUbase runs, and windows show the changes right away.
// Debug builds of the app check for changed files four times a second (GNUBASE_LIVE_RELOAD).
namespace gnubase::ui
{
	class FileInterface;
	class Shell;

	// The RmlUi event a document gets when live reload has loaded it again, just before it closes: its parameter
	// "document" (void*) is the Rml::ElementDocument that takes its place, already in the same context and shown if
	// it was. Code that filled the old document in, such as the docking system, fills the new one with it.
	inline constexpr const char* g_documentReloadEvent = "documentreload";

	// If a file that RmlUi read has changed since (FileInterface::changedFiles), loads every window's documents again
	// from their files: style sheets and templates are read afresh, documents that were shown are shown again, and
	// data models stay bound. Documents that weren't loaded from a file are left as they are. Elements made in code
	// are lost with the old document, so documents should get their data through data models, or listen for
	// g_documentReloadEvent. Returns how many documents were loaded again.
	size_t reloadChangedDocuments(FileInterface& files, Shell& shell);

	// Makes what code keeps in a window's document again when live reload loads the document again, e.g. the app's
	// transport bar, event display, mixers and editors. Both functions get the new document, which is in the same
	// context, and the old one is still there. They run only for the document the hook follows; afterwards it follows
	// the new one.
	//
	// before runs ahead of the docking system's handling of the event when the hook was made before Docking::attach:
	// it lets go of what the old document held and makes what the docking system reads at attach (sections). after
	// runs behind it if afterAttach was called after Docking::attach: it makes the rest.
	class ReloadHook
	{
	public:
		using Fill = std::function<void(Rml::ElementDocument& loaded)>;

		ReloadHook(Rml::ElementDocument& document, Fill before, Fill after = {});
		ReloadHook(const ReloadHook&) = delete;
		ReloadHook& operator=(const ReloadHook&) = delete;
		ReloadHook(ReloadHook&&) = delete;
		ReloadHook& operator=(ReloadHook&&) = delete;
		~ReloadHook();

		// Call after the docking system attached the document, so that after runs after its handling of the event.
		void afterAttach();
		// Whether the document it follows is still there.
		bool alive() const { return m_before.document.get() != nullptr; }

	private:
		struct Phase final : Rml::EventListener
		{
			Phase(ReloadHook& owner, Fill fill) : owner(owner), fill(std::move(fill)) {}
			void ProcessEvent(Rml::Event& event) override;

			ReloadHook& owner;
			Fill fill;
			Rml::ObserverPtr<Rml::Element> document;
			bool listening = false;
		};

		Phase m_before;
		Phase m_after;
		Rml::String m_event; // g_documentReloadEvent, made once: the destructor removes listeners without allocating
	};
}
