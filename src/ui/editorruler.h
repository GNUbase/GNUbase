// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/timeformat.h"

#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace Rml
{
	class Element;
}

namespace gnubase::ui
{
	class StringTable;
}

// The ruler over the key and drum editors' note display (#2883, reference manual pp. 313-315, 1132-1133):
// docs/features/key-editor.md describes it.
namespace gnubase::ui
{
	// A <ruler> on a time axis linear in project ticks, with the locators over its upper half. In its lower half a
	// click sets the project cursor and a drag down or up zooms. In its upper half a drag defines the locator range,
	// one on a locator's handle moves that locator and one inside the range moves the range; a click inside the range
	// switches cycle mode, one with Ctrl (Cmd) sets the left locator, one with Alt (Opt) the right one and one with
	// both keys both. A drag there starts once the mouse moved 3 dp, and changes the transport when it is released. The
	// locators follow transport.changed. Use it on the UI thread; the binding must outlive it.
	class EditorRuler final : private Rml::EventListener
	{
	public:
		struct Handlers
		{
			std::function<int64_t(double ticks)> snap; // where a position goes, with the project's Snap on or off
			// Shows a stretch length ticks long, with the ticks at the fraction of the width.
			std::function<void(double ticks, double fraction, double length)> zoom;
			// A drag that zoomed was released: from where and how long the stretch was at its press.
			std::function<void(int64_t from, int64_t length)> zoomed;
			std::function<void()> moved; // the locators or cycle mode changed, also while a drag goes on
			// The independent track loop's start (start true) or end, which Ctrl (Cmd) or Alt (Opt) and a click set
			// while it is on (p. 1142).
			std::function<void(bool start, int64_t ticks)> trackLoop;
		};

		// Fills the row with the ruler and the button at its end, which opens the menu of time formats, as a right
		// click in the ruler does.
		EditorRuler(EngineBinding& binding, Rml::Element& row, const std::string& formatMenu, Handlers handlers);
		~EditorRuler() override;
		EditorRuler(const EditorRuler&) = delete;
		EditorRuler& operator=(const EditorRuler&) = delete;
		EditorRuler(EditorRuler&&) = delete;
		EditorRuler& operator=(EditorRuler&&) = delete;

		// The time format menu's items (p. 69), with the format in the attribute ruler-time-format.
		static std::string formatItems(const StringTable& strings);

		void show(TimeFormat format, const TimeContext& time);
		// The stretch it shows, in project ticks.
		void place(int64_t from, int64_t to);
		// The editor's independent track loop (p. 1142): its bar along the ruler's upper edge while the loop is on and
		// in sight, in a color of its own, and, while it is on, what Ctrl (Cmd) and Alt (Opt) clicks set in place of
		// the locators, which the loop hides.
		void showTrackLoop(bool on, int64_t start, int64_t end);

		// The left and right locators in project ticks, as a drag has them.
		std::pair<int64_t, int64_t> locators() const { return m_dragging ? m_dragged : m_locators; }
		bool cycle() const { return m_cycle; }

	private:
		enum class Gesture : uint8_t
		{
			None,
			Zoom,
			Define, // the locator range
			Left,   // the left locator
			Right,
			Move, // the locator range
		};

		void ProcessEvent(Rml::Event& event) override;
		void follow(const engine::Json& status);
		void press(const Rml::Event& event);
		void drag(const Rml::Event& event);
		void release();
		void placeLocators();
		void placeLoop();
		// Where the mouse is across the ruler, 0 to 1, and the ticks there.
		double fractionAt(const Rml::Event& event) const;
		double ticksAt(const Rml::Event& event) const;
		void setTransport(engine::Json parameters);
		time::Samples samples(int64_t ticks) const { return m_time.tempo.toSamples(ticks, m_time.sampleRate); }

		EngineBinding& m_binding;
		Handlers m_handlers;
		Rml::ObserverPtr<Rml::Element> m_row;
		TimeContext m_time;
		int64_t m_from = 0;
		int64_t m_to = 1;
		std::pair<time::Samples, time::Samples> m_samples; // the transport's locators
		std::pair<int64_t, int64_t> m_locators;            // the same in project ticks
		bool m_cycle = false;
		bool m_loop = false;                           // the editor's independent track loop is on (p. 1142)
		std::pair<int64_t, int64_t> m_loopRange{0, 0}; // its start and end in project ticks
		Gesture m_gesture = Gesture::None;
		bool m_dragging = false;
		std::pair<int64_t, int64_t> m_dragged; // where the drag has the locators
		double m_pressedAt = 0.0;              // project ticks
		float m_pressedX = 0.0F;
		float m_pressedY = 0.0F;
		int64_t m_pressedFrom = 0; // the stretch shown at the press
		int64_t m_pressedLength = 0;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
		Subscription m_changed;
	};
}
