// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/enginebinding.h"
#include "ui/stringtable.h"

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

// Colorizing tracks and events in the project window (#94, docs/features/colors.md).
namespace gnubase::ui
{
	class EventDisplay;
	class TrackList;

	// The toolbar's Select Color for Selected Tracks or Events (reference manual pp. 112-115): the button
	// #select-color opens #color-menu, which this fills with the project's color set when it opens. With events
	// selected in the display, a color goes to them and Set Event Color to Track makes them follow their track again;
	// otherwise a color goes to the selected tracks and Set Track Color to Default resets them. Each item has the
	// attribute color, the color it gives ("#rrggbb", or empty for the reset). An Alt-click on the left area of a track
	// in the track list (its color strip, or the row left of its name) or on the header of the inspector's Basics
	// section opens it at the mouse as the Choose Track Color pane (p. 113): its color goes to that one track, the
	// inspector's the first selected one. A document without #color-menu, such as that of an inspector in a window of
	// its own (#2026), gets one. It also shows the color tool's color in the toolbar's button[tool=color], in its
	// .tool-color, and the mouse wheel over that button steps it through the color set (pp. 114-115). With the user
	// setting ui.selectColorsByName it lists the colors with their names; otherwise the menu has the class swatches
	// and its items show swatches only, each with its name as its tooltip (p. 118). Use it on the UI thread; the
	// binding must outlive it.
	class ColorMenu final : private Rml::EventListener
	{
	public:
		// display and tracks give the project window's event display and track list, or null while there are none: a
		// panel window's menu can outlive them when the project window loads again.
		ColorMenu(std::function<EventDisplay*()> display, std::function<TrackList*()> tracks, EngineBinding& binding,
			const StringTable& strings, Rml::Element& document);
		// An editor's palette: its own button and menu, its current project and editable event selection. The
		// callbacks and elements must outlive the menu. An empty selection changes nothing, without a track fallback.
		ColorMenu(EngineBinding& binding, const StringTable& strings, Rml::Element& button, Rml::Element& menu,
			std::function<const engine::Json&()> project, std::function<std::vector<uint64_t>()> events);
		~ColorMenu() override;
		ColorMenu(const ColorMenu&) = delete;
		ColorMenu& operator=(const ColorMenu&) = delete;
		ColorMenu(ColorMenu&&) = delete;
		ColorMenu& operator=(ColorMenu&&) = delete;

		// Gives the selected events the color ("#rrggbb"; empty: their track's), or without selected events, the
		// selected tracks (empty: the default color); the pane's track alone while it's open for one.
		void apply(const std::string& color);

		// Fills the menu: the reset item, then the project's colors, by name or as swatches.
		void fill();

		// Opens the menu for the selected events at a point of the window (pixels), as the Choose Event Color pane of
		// the color tool's Ctrl/Cmd-click (EventDisplay::onChooseColor).
		void openAt(float x, float y);

		// Shows the color tool's color on its button (EventDisplay::onToolColor).
		void showToolColor();

	private:
		void ProcessEvent(Rml::Event& event) override;
		void watchSettings();

		// The track whose Choose Track Color pane an Alt-click on that element opens, or 0.
		uint64_t trackAt(Rml::Event& event) const;

		std::function<EventDisplay*()> m_display = []() -> EventDisplay* { return nullptr; };
		std::function<TrackList*()> m_tracks = []() -> TrackList* { return nullptr; };
		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_document;
		Rml::ObserverPtr<Rml::Element> m_button;
		Rml::ObserverPtr<Rml::Element> m_menu;
		Rml::ObserverPtr<Rml::Element> m_tool; // the color tool's button
		uint64_t m_track = 0;                  // the one track the menu is open for, or 0 for the selection
		bool m_byName = false;                 // ui.selectColorsByName
		bool m_byNameKnown = false;            // a settings.changed came, which wins over the first answer
		std::function<const engine::Json&()> m_projectProvider;
		std::function<std::vector<uint64_t>()> m_eventSelection;
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it's gone
	};
}
