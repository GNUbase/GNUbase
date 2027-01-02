// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/modulatorslots.h"

#include "engine/document/modulators.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		Rml::String encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		// The array of a JSON object with that key, without copying it as value() would; an empty one if it has none.
		const engine::Json& listOf(const engine::Json& object, const char* key)
		{
			static const engine::Json none = engine::Json::array();
			const auto found = object.find(key);
			return found != object.end() && found->is_array() ? *found : none;
		}

		// The id of the modulator that a row or a button of one names.
		uint64_t idOf(const Rml::Element& element)
		{
			const auto text = element.GetAttribute<Rml::String>("modulator", "0");
			return std::strtoull(text.c_str(), nullptr, 10);
		}

		// The element, or the one around it: a button's text and its icon are children of it.
		Rml::Element* closest(Rml::Element& target, const std::string& selector)
		{
			return target.Matches(selector) ? &target : target.Closest(selector);
		}
	}

	void ModulatorSlots::show(
		Rml::Element& body, const engine::Json& project, uint64_t track, const std::string& prefix)
	{
		m_prefix = prefix;
		// The types are listed only once a free slot is clicked, and a view that never lists them asks for none.
		if (m_openTrack != 0 && !m_typesAsked)
			requestTypes();
		// The rows are built again only when what they show changes: RmlUi's own RML writes the attributes in another
		// order, so it differs every time, and a project change would then build them again and lose a click under way,
		// with the focus that it gave a button. A body that a view has let go leaves the list: a mixer that builds its
		// strips again makes new sections, which are empty.
		m_shown.erase(std::remove_if(m_shown.begin(), m_shown.end(), [](const Shown& shown) { return !shown.body; }),
			m_shown.end());
		std::string rml = rows(project, track);
		const auto shown =
			std::find_if(m_shown.begin(), m_shown.end(), [&body](const Shown& each) { return each.body == &body; });
		if (shown == m_shown.end() || shown->rows != rml)
		{
			body.SetInnerRML(rml);
			if (shown == m_shown.end())
				m_shown.push_back({body.GetObserverPtr(), std::move(rml)});
			else
				shown->rows = std::move(rml);
		}
		showBypass(body, project, track);
	}

	bool ModulatorSlots::click(Rml::Element& target, uint64_t track)
	{
		if (target.HasAttribute("disabled"))
			return false;
		// A modulator's name opens its control panel, and its Bypass button switches it off and on (p. 1068).
		if (const Rml::Element* name = closest(target, "." + m_prefix + "-modulator-name"); name != nullptr)
		{
			if (m_actions.openModulator)
				m_actions.openModulator(track, idOf(*name));
			return true;
		}
		if (Rml::Element* button = closest(target, ".modulator-bypass"); button != nullptr)
		{
			// What the button shows, not the project's copy of it: a click that follows this one, before the engine has
			// answered, takes the other state.
			const bool bypass = !button->IsClassSet("checked");
			button->SetClass("checked", bypass);
			m_binding.send("modulator.set", {{"modulator", idOf(*button)}, {"bypass", bypass}}, whenRefused());
			return true;
		}
		// A type adds a modulator of it in the free slot that listed it, and closes the list.
		if (const Rml::Element* type = closest(target, "." + m_prefix + "-modulator-type"); type != nullptr)
		{
			m_openTrack = 0;
			m_openSlot = -1;
			if (m_change)
				m_change();
			m_binding.send("modulator.add",
				{{"track", track}, {"type", type->GetAttribute<Rml::String>("data-type", "")}}, whenRefused());
			return true;
		}
		// A click on a free slot lists the types in it, and one on it again closes the list (p. 475).
		if (const Rml::Element* slot = closest(target, "." + m_prefix + "-modulator-slot"); slot != nullptr)
		{
			const int index = slot->GetAttribute<int>("slot", -1);
			if (m_openTrack == track && m_openSlot == index)
			{
				m_openTrack = 0;
				m_openSlot = -1;
			}
			else
			{
				m_openTrack = track;
				m_openSlot = index;
			}
			if (m_change)
				m_change();
			return true;
		}
		return false;
	}

	void ModulatorSlots::requestTypes()
	{
		m_typesAsked = true;
		m_binding.sendQuietly("modulator.types", engine::Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_types = result.value.at("types");
				if (m_change)
					m_change(); // the free rows list the types now
			});
	}

	std::string ModulatorSlots::rows(const engine::Json& project, uint64_t track) const
	{
		const std::string row = m_prefix + "-row ";
		std::string rml;
		size_t slots = 0;
		for (const engine::Json& modulator : listOf(project, "modulators"))
		{
			if (modulator.at("track") != track)
				continue;
			++slots;
			const std::string id = modulator.at("id").dump();
			// The modulator's own name, which the tab lets the user change and which tells two of a type apart; a click
			// on it opens its control panel (p. 1068). Its Bypass button carries the tab's short text, whose tooltip
			// says what it does, since the rows are narrow.
			rml += R"(<div class=")" + row + m_prefix;
			rml += R"(-modulator" modulator=")" + id + R"(">)";
			rml += R"(<button class=")" + m_prefix + R"(-modulator-name" modulator=")" + id +
				R"(" data-i18n-user="" title=")" + encode(m_strings.text("modulators.openTip")) + R"(">)" +
				encode(modulator.at("name").get<std::string>()) + R"(</button>)";
			rml += R"(<button type="toggle" class="toggle modulator-bypass" modulator=")" + id + R"(" title=")" +
				encode(m_strings.text("modulators.bypassTip")) + R"(">)" +
				encode(m_strings.text("inserts.bypassShort")) + R"(</button></div>)";
		}
		// The free slots: a click on one lists the types in it, and a click on a type adds a modulator of it (pp.
		// 475-476, 1070), as the Modulators tab's tiles do. The list takes a block of its own, since the rows are
		// narrow: the inspector's buttons wrap in its column, and a strip's take a class of their own, one type a row,
		// since .mixer-buttons is the row of the strip's M, S and L toggles.
		const std::string types = m_prefix == "mixer" ? "mixer-modulator-types" : m_prefix + "-buttons";
		for (size_t slot = slots; slot < engine::g_maxModulators; ++slot)
		{
			const std::string number = std::to_string(slot);
			rml += R"(<div class=")" + row + m_prefix;
			rml += R"(-modulator-slot" slot=")" + number + R"(">)";
			rml += R"(<button class=")" + m_prefix + R"(-modulator-empty" slot=")" + number + R"(" title=")" +
				encode(m_strings.text("modulators.addSlotTip")) + R"(">)" +
				encode(m_strings.text("modulators.addSlot")) + R"(</button></div>)";
			if (m_openTrack != track || m_openSlot != static_cast<int>(slot))
				continue;
			rml += R"(<div class=")" + types;
			rml += R"(" slot=")" + number + R"(">)";
			for (const engine::Json& type : m_types)
				rml += R"(<button class=")" + m_prefix + R"(-modulator-type" data-type=")" +
					type.at("id").get<std::string>() + R"(" title=")" +
					encode(type.at("description").get<std::string>()) + R"(">)" +
					encode(type.at("name").get<std::string>()) + R"(</button>)";
			rml += R"(</div>)";
		}
		return rml;
	}

	void ModulatorSlots::showBypass(Rml::Element& body, const engine::Json& project, uint64_t track)
	{
		if (m_binding.waiting("modulator.set") != 0)
			return;
		for (const engine::Json& modulator : listOf(project, "modulators"))
			if (modulator.at("track") == track)
				if (Rml::Element* button = body.QuerySelector("." + m_prefix + "-modulator[modulator=\"" +
						modulator.at("id").dump() + "\"] .modulator-bypass"))
					button->SetClass("checked", modulator.value("bypass", false));
	}

	std::function<void(const engine::Result&)> ModulatorSlots::whenRefused()
	{
		return [this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
		{
			if (!alive.expired() && !result.ok() && m_change)
				m_change();
		};
	}
}
