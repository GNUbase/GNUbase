// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/modulation.h"

#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
}

// The modulator slots that the views list (#187, reference manual pp. 188, 475-476, 1068, docs/features/modulators.md):
// the inspector's Modulators section, the mixer's strips and the channel settings window. The Modulators tab and the
// control panel show one modulator each and are in ui/modulatorspanel.h.
namespace gnubase::ui
{
	class StringTable;

	// A track's slots: as many rows as the project has modulators of the track, and a free row for each slot it has
	// left. A used row shows the modulator's own name, which opens its control panel, and its Bypass button; a click on
	// a free row lists the types that modulator.types has in that row, and a click on a type adds a modulator of it
	// with modulator.add there (p. 1070). Use it on the UI thread; the binding and the strings must outlive it, and
	// change tells the view that what it shows changed, as a refused change does.
	class ModulatorSlots final
	{
	public:
		ModulatorSlots(EngineBinding& binding, const StringTable& strings, std::function<void()> change)
			: m_binding(binding), m_strings(strings), m_change(std::move(change))
		{
		}
		~ModulatorSlots() { *m_alive = false; }
		ModulatorSlots(const ModulatorSlots&) = delete;
		ModulatorSlots& operator=(const ModulatorSlots&) = delete;
		ModulatorSlots(ModulatorSlots&&) = delete;
		ModulatorSlots& operator=(ModulatorSlots&&) = delete;

		// What a modulator's name opens: its control panel.
		void setActions(ModulatorActions actions) { m_actions = std::move(actions); }

		// Shows the slots of the track's modulators in body, from project.get's project. prefix classes the rows, so
		// that each view keeps its own look: "inspector" gives inspector-row inspector-modulator and the classes within
		// them, "mixer" the mixer's. The rows are built again only when what they show changes, so that a change
		// elsewhere in the project keeps a button that is there, with the focus that a click gave it, and when body is
		// another element than the one they were built in, which is empty again: a mixer that builds its strips again
		// has new sections.
		void show(Rml::Element& body, const engine::Json& project, uint64_t track, const std::string& prefix);

		// Does what a click on an element of the rows asks for, on the slots of the track that the view passes in.
		// False for a click on anything else.
		bool click(Rml::Element& target, uint64_t track);

	private:
		// The types that a free row lists, which the first click on one asks modulator.types for.
		void requestTypes();
		std::string rows(const engine::Json& project, uint64_t track) const;
		// The Bypass buttons follow the project, except while a click's change waits: what a button shows is then what
		// a click that follows it takes, also before the engine has answered.
		void showBypass(Rml::Element& body, const engine::Json& project, uint64_t track);
		std::function<void(const engine::Result&)> whenRefused();

		EngineBinding& m_binding;
		const StringTable& m_strings;
		std::function<void()> m_change;
		ModulatorActions m_actions;
		engine::Json m_types = engine::Json::array(); // modulator.types, which the free rows list
		bool m_typesAsked = false;
		uint64_t m_openTrack = 0; // the track whose free slot lists its types
		int m_openSlot = -1;      // that slot, -1 for none
		std::string m_prefix;     // how the rows are classed: "inspector" or "mixer"
		// The rows of each body that holds some, and what they show, so that they are built again only when what they
		// show changes or when a view passes another body: a mixer whose strips are built again has new sections, which
		// are empty, while the inspector shows every track in one body, so that only what it shows tells its tracks
		// apart. An entry whose element is destroyed leaves the list again.
		struct Shown
		{
			Rml::ObserverPtr<Rml::Element> body;
			std::string rows;
		};
		std::vector<Shown> m_shown;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it's gone
	};
}
