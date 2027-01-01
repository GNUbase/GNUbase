// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "engine/metronome/metronomesettings.h"
#include "ui/clickpatterneditor.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/tempotrack.h"
#include "ui/timeformat.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
	class ElementFormControl;
}

// The signature track in the UI (#156, reference manual pp. 163, 1468-1470): the time signature events on the
// signature track's lane in the event display and in the tempo track editor. The signatures are the engine's
// (signature.*); docs/features/signature-track.md describes both.
namespace gnubase::ui
{
	// "3/4" as numerator and denominator; nothing for text that isn't a signature.
	std::optional<std::pair<int, int>> parseSignature(const std::string& text);

	// The time signature events in an element of its own (<div class="signature-row">) that fills its parent: a
	// .signature-event per event in a .signature-events, with its signature as text, attribute bar (zero-based) and
	// .selected when selected.
	// With the select tool a click on an event selects it (Ctrl adds or removes it) and a drag moves the selected ones
	// to the nearest bar (signature.set); the draw tool adds an event at the nearest bar with the signature there
	// (signature.add) and opens it for editing; the erase tool removes events, but never the first. A double click on
	// an event opens it for editing: the row's <input class="signature-field">, .shown over it, where Enter sets the
	// signature typed (signature.set). A press on empty space with the select tool deselects the events. The parent
	// places it; the row follows the view it is given. Use it on the UI thread; the binding must outlive it.
	class SignatureRow final : private Rml::EventListener
	{
	public:
		SignatureRow(EngineBinding& binding, const StringTable& strings, Rml::Element& parent);
		~SignatureRow() override;
		SignatureRow(const SignatureRow&) = delete;
		SignatureRow& operator=(const SignatureRow&) = delete;
		SignatureRow(SignatureRow&&) = delete;
		SignatureRow& operator=(SignatureRow&&) = delete;

		Rml::Element* element() const { return m_element.get(); }
		const TimeContext& time() const { return m_time; }
		void setTime(TimeContext time);
		// The time axis: seconds from the project start at the left edge, and seconds per dp.
		void setView(double start, double scale);
		void setTool(std::function<TempoTool()> tool) { m_tool = std::move(tool); }
		// The selected events, by bar. onSelect is told of the user's changes.
		const std::vector<int64_t>& selection() const { return m_selection; }
		void setSelection(std::vector<int64_t> bars);
		void onSelect(std::function<void()> handler) { m_onSelect = std::move(handler); }
		// Told why the engine refused a move or a typed signature, such as a drag onto a bar that has an event.
		void onRefusal(std::function<void(const std::string&)> handler) { m_onRefusal = std::move(handler); }
		// Removes the selected events but the first; false without a selection.
		bool removeSelected();
		// Opens the event at a bar for editing.
		void edit(int64_t bar);
		// Show Click Patterns (reference manual p. 163): with a function that gives an event's click pattern, each
		// event has a .click-pattern under it, as wide as its bar, with a .click per click and its accent as class
		// accent-1 to accent-4, accent-0 for a muted one, and a .click-pattern-open, the plus sign, which a double
		// click opens the event's pattern with (onOpenClickPattern, p. 322). Without one, neither.
		void setClickPatterns(std::function<std::vector<uint8_t>(const time::SignatureChange&)> pattern);
		void onOpenClickPattern(std::function<void(int64_t)> handler) { m_onOpenClickPattern = std::move(handler); }

	private:
		void ProcessEvent(Rml::Event& event) override;
		bool alive() const { return static_cast<bool>(m_element); }
		float ratio() const;
		void show();
		void place();
		void press(Rml::Event& event);
		void release(Rml::Event& event);
		void select(std::vector<int64_t> bars);
		void open(int64_t bar, const std::string& text);
		// signature.set, which the engine may refuse.
		void set(engine::Json events, std::function<void()> done = nullptr);
		// The bar start nearest to a time in seconds.
		int64_t nearestBar(double seconds) const;

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_element;
		Rml::Element* m_events = nullptr;           // a .signature-event per event
		Rml::ElementFormControl* m_field = nullptr; // .shown while an event is edited
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
		TimeContext m_time;
		double m_start = 0.0;
		double m_scale = 0.01;
		std::function<TempoTool()> m_tool;
		std::vector<int64_t> m_selection;
		std::function<void()> m_onSelect;
		std::function<void(const std::string&)> m_onRefusal;
		std::function<std::vector<uint8_t>(const time::SignatureChange&)> m_clickPattern;
		std::function<void(int64_t)> m_onOpenClickPattern;
		std::optional<float> m_dragFrom; // where a press on a selected event was, in pixels
		std::optional<int64_t> m_editing;
		std::optional<std::pair<int64_t, double>> m_lastPress; // the bar of an event pressed, and when
	};

	// The time signature events on the signature track's lane in an event display, which follow the project and the
	// display's view, over the bars in the lane's background (reference manual p. 163): a .signature-bar at the start
	// of each bar in view, or of every second, fourth and so on where they would be closer than 8 dp, in the row's
	// .signature-bars, whatever the ruler's time format. The row takes the display's tools: draw draws, erase erases,
	// the others select. The display selects events or time signature events: selecting either deselects the other
	// (see AppUi, which onSelect tells of time signature events selected), and the display shows the edits the engine
	// refuses (EventDisplay::showRefusal). A hidden lane has none selected. Use it on the UI thread; the display and
	// the binding must outlive it.
	class SignatureLane
	{
	public:
		SignatureLane(EventDisplay& display, EngineBinding& binding, const StringTable& strings);
		SignatureLane(const SignatureLane&) = delete;
		SignatureLane& operator=(const SignatureLane&) = delete;
		SignatureLane(SignatureLane&&) = delete;
		SignatureLane& operator=(SignatureLane&&) = delete;
		~SignatureLane() = default;

		SignatureRow& row() { return m_row; }
		// Told when the user selects time signature events, after the display's events are deselected.
		void onSelect(std::function<void()> handler) { m_onSelect = std::move(handler); }
		// The click pattern items of Signature Track Options (reference manual p. 163). copyClickPattern copies the
		// first selected event's pattern: its own, else the one it clicks (the project's for its signature, else the
		// default one). pasteClickPattern gives it to the selected events, which must all have the copied event's
		// signature; applyClickPattern to every event that has it, selected or not. resetClickPattern takes their own
		// patterns from the selected events, or without a selection from all, so that they click the project's
		// again. Each edit is one signature.set, which the engine refuses while the track is locked; the display
		// shows why, as it does for a copy without a selected event and a paste or apply with nothing copied.
		// showClickPatterns turns the track's Show Click Patterns on or off (track.set showClickPatterns), with which
		// the row shows the events' patterns; a double click on an event's plus sign opens the Click Pattern Editor
		// on its own pattern (p. 322), which closes when the event goes or changes its signature.
		void clickPatternOption(const std::string& option);

	private:
		void requestProject();
		void place();
		void placeBars();
		void showClickPatterns();
		void openClickPattern(int64_t bar);
		// What the event clicks: its own pattern, else the project's for its signature, else the default one.
		std::vector<uint8_t> clickPattern(const time::SignatureChange& change) const;

		EventDisplay& m_display;
		EngineBinding& m_binding;
		const StringTable& m_strings;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for the binding's answers after it went
		SignatureRow m_row;
		Rml::Element* m_bars = nullptr; // .signature-bars, behind the events
		std::function<void()> m_onSelect;
		uint64_t m_track = 0;                                   // the signature track, 0 without one
		bool m_showClickPatterns = false;                       // its Show Click Patterns
		ClickPatternEditor m_clickEditor{m_binding, m_strings}; // on a time signature event's own pattern
		engine::metronome::MetronomeSettings m_metronome;       // the project's click patterns, per signature
		std::optional<std::pair<time::TimeSignature, std::vector<uint8_t>>> m_copiedPattern;
		bool m_loading = false;
		bool m_stale = false;
		std::vector<Subscription> m_subscriptions;
	};
}
