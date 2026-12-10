// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Rml
{
	class Element;
}

namespace gnubase::ui
{
	// The mixer's side of the snapshots (#542, docs/features/mixer-snapshots.md, reference manual pp. 444, 451-454),
	// which the engine keeps (mixer.snapshots): the toolbar's Save Mixer Snapshot (#mixer-save-snapshot) and Snapshot
	// Functions (#mixer-snapshot-functions, its menu #mixer-snapshot-menu: Update Selected Snapshot, a snapshot to
	// recall, the recall settings), and the Snapshots tab that showTab fills: the list (.mixer-snapshots, a listitem
	// per snapshot, its number in value, renamed with a double click, selected also with a right click, whose context
	// menu is a copy of #mixer-snapshot-menu in a window of its own), Recall Snapshot x (#mixer-snapshot-recall) and
	// the selected snapshot's notes (.mixer-snapshot-notes). The recall settings dialog
	// (mixer-snapshot-recall.rml) changes the user setting mixer.snapshotRecall, which every mixer of the app shares
	// and which lasts across projects and restarts: pre, inserts, eq, strip, sends, pan and volume, true unless false,
	// selectedOnly, which recalls only the channels selected gives, and warnBeforeDeletingPluginAutomation (p. 454).
	// A mixer.snapshotRecalled shows the message that the snapshot was recalled (pp. 452-453) in a notification over
	// the mixer. A recall goes through the app's function (recallSnapshot), which asks first when Warn Before
	// Deleting Plug-in Automation is on and a recalled channel has automation data (p. 454), before it sends
	// mixer.recallSnapshot. Use it on the UI thread; the binding must outlive it.
	class MixerSnapshots final : private Rml::EventListener
	{
	public:
		MixerSnapshots(EngineBinding& binding, Rml::Element& toolbar, std::function<std::vector<uint64_t>()> selected,
			std::shared_ptr<engine::Json> recall,
			std::function<void(const Rml::Element& from, const engine::Json& parameters)> recallSnapshot = {});
		~MixerSnapshots() override;
		MixerSnapshots(const MixerSnapshots&) = delete;
		MixerSnapshots& operator=(const MixerSnapshots&) = delete;
		MixerSnapshots(MixerSnapshots&&) = delete;
		MixerSnapshots& operator=(MixerSnapshots&&) = delete;

		// The toolbar's buttons, which the mixer puts into its toolbar before it makes this.
		static std::string toolbarRml();
		// Fills an element with the Snapshots tab. It shows nothing more once the element goes.
		void showTab(Rml::Element& element);

	private:
		void ProcessEvent(Rml::Event& event) override;
		void request();
		void show();
		void select(int number);
		void recall(int number, const Rml::Element& from);
		void openRecallSettings(const Rml::Element& from);
		void closeRecallSettings(const Rml::Event& event);
		void rename(int number);
		void finishRename(bool keep);
		void endRename(bool keep); // with Enter or Escape: the list takes the focus back
		void leaveNotes();
		// The message that a snapshot was recalled (pp. 452-453), over the mixer's top right corner.
		void notify(const std::string& text);

		EngineBinding& m_binding;
		std::function<std::vector<uint64_t>()> m_channels; // the selected channels
		std::shared_ptr<engine::Json> m_recall;
		// Recalls a snapshot as the UI does (pp. 452-454), asking first when Warn Before Deleting Plug-in Automation
		// is on and a recalled channel has automation data; empty: the binding sends mixer.recallSnapshot at once.
		std::function<void(const Rml::Element& from, const engine::Json& parameters)> m_recallSnapshot;
		Rml::ObserverPtr<Rml::Element> m_toolbar;
		Rml::ObserverPtr<Rml::Element> m_menu;    // in the toolbar's document's body
		Rml::ObserverPtr<Rml::Element> m_tabMenu; // its copy in the tab's document, while that is another one
		Rml::ObserverPtr<Rml::Element> m_tab;     // the Snapshots tab's element
		Rml::ObserverPtr<Rml::Element> m_dialog;  // mixer-snapshot-recall.rml while open
		Rml::ObserverPtr<Rml::Element> m_message; // the notification the recall message shows in
		engine::Json m_snapshots = engine::Json::array();
		int m_selected = 0; // the selected snapshot's number, or 0
		int m_renaming = 0; // the snapshot whose name is being typed, or 0
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
	};
}
