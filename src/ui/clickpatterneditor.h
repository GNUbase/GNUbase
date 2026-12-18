// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "engine/metronome/metronomesettings.h"
#include "engine/time/signaturemap.h"
#include "ui/enginebinding.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Rml
{
	class Element;
	class ElementDocument;
}

namespace gnubase::ui
{
	class StringTable;

	// The project's click patterns from metronome settings as metronome.get has them; nothing else counts.
	engine::metronome::MetronomeSettings readClickPatterns(const engine::Json& metronome);
	// A pattern's accents as text, such as "1 2 2 2", with "-" for a muted click.
	std::string clickPatternText(const std::vector<uint8_t>& accents);

	// The Click Pattern Editor (reference manual pp. 321-322), resources/ui/click-pattern.rml, which the transport bar
	// opens at the cursor and the signature track on a time signature event (docs/features/metronome.md). It edits
	// the click pattern of one time signature: with an event's bar that time signature event's own pattern
	// (signature.set clickPattern, one undo step per edit), else the signature's for the whole project
	// (metronome.setPattern, none). Clicks sets 1-64 clicks, each click an accent 1-4 or Mute, the pattern menu takes
	// one of the library's patterns for the signature (metronome.patternLibrary) and Store Pattern saves the pattern
	// in it. Close, Escape or a click outside closes it. Use it on the UI thread; the binding must outlive it.
	class ClickPatternEditor final : private Rml::EventListener
	{
	public:
		ClickPatternEditor(EngineBinding& binding, const StringTable& strings);
		~ClickPatternEditor() override;
		ClickPatternEditor(const ClickPatternEditor&) = delete;
		ClickPatternEditor& operator=(const ClickPatternEditor&) = delete;
		ClickPatternEditor(ClickPatternEditor&&) = delete;
		ClickPatternEditor& operator=(ClickPatternEditor&&) = delete;

		// Opens it, modal, in the context of a document in resources/ui, for a signature of up to 64 beats and the
		// accents it clicks now; nothing while it is open.
		void open(Rml::ElementDocument& document, time::TimeSignature signature, std::optional<int64_t> bar,
			std::vector<int> accents);
		void close();
		bool isOpen() const { return static_cast<bool>(m_dialog); }
		time::TimeSignature signature() const { return m_signature; }
		std::optional<int64_t> bar() const { return m_bar; }
		// What it edits as it is now, after an undo, a refused edit or another client's change.
		void setAccents(std::vector<int> accents);
		// Told when the engine refuses an edit, so that the owner reads what it edits again (setAccents).
		void onRefusal(std::function<void()> handler) { m_onRefusal = std::move(handler); }

	private:
		void ProcessEvent(Rml::Event& event) override;
		void requestLibrary();
		void show();
		void set(std::vector<int> accents);
		void send(const std::string& command, const engine::Json& parameters);

		EngineBinding& m_binding;
		const StringTable& m_strings;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for the binding's answers after it went
		Rml::ObserverPtr<Rml::Element> m_dialog;
		time::TimeSignature m_signature;
		std::optional<int64_t> m_bar; // the time signature event whose own pattern it edits, if any
		std::vector<int> m_accents;
		engine::Json m_presets = engine::Json::array(); // the library's patterns for the signature
		size_t m_gridSize = 0;
		bool m_filling = false;
		std::function<void()> m_onRefusal;
		std::vector<Subscription> m_subscriptions;
	};
}
