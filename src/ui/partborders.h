// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"

#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace Rml
{
	class Element;
}

// Show Part Borders in the key, drum and list editors (#2900, reference manual p. 1143): docs/features/midi-editors.md
// describes it.
namespace gnubase::ui
{
	// The active part's start and end on an editor's time axis, linear in project ticks: a flag at each with the part's
	// name, which a drag moves to resize the part as the project window does (event.resize), a line below each and the
	// time outside them dimmed. Use it on the UI thread; the binding must outlive it.
	class PartBorders final : private Rml::EventListener
	{
	public:
		// flags and lines are elements as wide as the time axis, which this fills. snap gives the grid line that a
		// border dragged to the ticks goes to.
		PartBorders(EngineBinding& binding, Rml::Element& flags, Rml::Element& lines,
			std::function<int64_t(double ticks)> snap);
		~PartBorders() override;
		PartBorders(const PartBorders&) = delete;
		PartBorders& operator=(const PartBorders&) = delete;
		PartBorders(PartBorders&&) = delete;
		PartBorders& operator=(PartBorders&&) = delete;

		// The room an editor shows after the last part while its borders show, so that the end can be dragged to the
		// right: a quarter of the parts' range, at least a whole note.
		static int64_t room(int64_t from, int64_t to);

		// Shows the view's active part of the project, or none.
		void show(const engine::Json& project, const engine::Json& view, bool on);
		// Places them for the stretch the time axis shows, in project ticks.
		void place(int64_t from, int64_t to);

	private:
		struct Part
		{
			uint64_t id = 0;
			int64_t start = 0; // project ticks
			int64_t end = 0;
		};

		void ProcessEvent(Rml::Event& event) override;
		void drag(const Rml::Event& event);
		void release();

		EngineBinding& m_binding;
		Rml::ObserverPtr<Rml::Element> m_flags;
		Rml::ObserverPtr<Rml::Element> m_lines;
		std::function<int64_t(double)> m_snap;
		std::optional<Part> m_part;
		int64_t m_from = 0;
		int64_t m_to = 1;
		bool m_dragging = false;
		bool m_dragsStart = false;
		double m_grab = 0.0; // how far right of the border the press was, ticks
		int64_t m_edge = 0;  // where the drag has the border
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
	};
}
