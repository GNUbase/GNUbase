// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/partborders.h"

#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "ui/timeformat.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		constexpr std::array<Rml::EventId, 3> g_flagEvents = {
			Rml::EventId::Mousedown, Rml::EventId::Drag, Rml::EventId::Dragend};

		double ticksAt(const Rml::Event& event, Rml::Element& axis, int64_t from, int64_t to)
		{
			const float width = std::max(axis.GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F);
			const float x = event.GetParameter("mouse_x", 0.0F) - axis.GetAbsoluteOffset(Rml::BoxArea::Border).x;
			return static_cast<double>(from) + (static_cast<double>(x / width) * static_cast<double>(to - from));
		}

		Rml::Property percent(double value)
		{
			return {static_cast<float>(value * 100.0), Rml::Unit::PERCENT};
		}
	}

	PartBorders::PartBorders(
		EngineBinding& binding, Rml::Element& flags, Rml::Element& lines, std::function<int64_t(double ticks)> snap)
		: m_binding(binding), m_flags(flags.GetObserverPtr()), m_lines(lines.GetObserverPtr()), m_snap(std::move(snap))
	{
		flags.SetInnerRML(R"(<div class="part-border" edge="start"/><div class="part-border" edge="end"/>)");
		lines.SetInnerRML(R"(<div class="part-outside" edge="start"/><div class="part-outside" edge="end"/>)"
						  R"(<div class="part-border-line" edge="start"/><div class="part-border-line" edge="end"/>)");
		for (const Rml::EventId event : g_flagEvents)
			flags.AddEventListener(event, this);
	}

	PartBorders::~PartBorders()
	{
		if (Rml::Element* flags = m_flags.get())
			for (const Rml::EventId event : g_flagEvents)
				flags->RemoveEventListener(event, this);
	}

	int64_t PartBorders::room(int64_t from, int64_t to)
	{
		return std::max((to - from) / 4, 4 * time::g_ticksPerQuarter);
	}

	void PartBorders::show(const engine::Json& project, const engine::Json& view, bool on)
	{
		m_part.reset();
		std::string name;
		bool locked = false;
		if (on)
			for (const engine::Json& part : project.at("midiParts"))
			{
				if (part.at("id") != view.at("activePart"))
					continue;
				const auto position = part.at("position").get<int64_t>();
				m_part = {part.at("id").get<uint64_t>(), position, position + part.at("length").get<int64_t>()};
				locked = part.value("lock", false);
				for (const engine::Json& track : project.at("tracks"))
				{
					if (track.at("id") != part.at("track"))
						continue;
					locked = locked || track.value("lock", false); // a track's Lock locks its parts (p. 276)
					if (track.value("timeBase", std::string("musical")) == "linear")
					{
						const TimeContext time = projectTime(project);
						m_part->start = time.tempo.toTicks(m_part->start, time.sampleRate);
						m_part->end = time.tempo.toTicks(m_part->end, time.sampleRate);
					}
				}
				name = Rml::StringUtilities::EncodeRml(part.at("name").get<std::string>());
			}
		if (!m_part)
			m_dragging = false;
		if (const Rml::Element* flags = m_flags.get())
			for (int i = 0; i < flags->GetNumChildren(); ++i)
			{
				if (flags->GetChild(i)->GetInnerRML() != name)
					flags->GetChild(i)->SetInnerRML(name);
				flags->GetChild(i)->SetClass("locked", locked);
			}
	}

	void PartBorders::place(int64_t from, int64_t to)
	{
		m_from = from;
		m_to = std::max(to, from + 1);
		const auto at = [this](int64_t ticks)
		{ return axisFraction(static_cast<double>(ticks), m_from, m_to, nullptr); };
		const Part part = m_part.value_or(Part{});
		// The one dragged stays in view: at the display's edge while the mouse is beyond it.
		const double start = m_dragging && m_dragsStart ? std::clamp(at(m_edge), 0.0, 1.0) : at(part.start);
		const double end = m_dragging && !m_dragsStart ? std::clamp(at(m_edge), 0.0, 1.0) : at(part.end);
		for (const Rml::Element* host : {m_flags.get(), m_lines.get()})
			for (int i = 0; host != nullptr && i < host->GetNumChildren(); ++i)
			{
				Rml::Element* element = host->GetChild(i);
				const bool first = element->GetAttribute<Rml::String>("edge", "") == "start";
				if (element->IsClassSet("part-outside"))
				{
					element->SetClass("off", !m_part || (first ? start <= 0.0 : end >= 1.0));
					element->SetProperty(Rml::PropertyId::Left, percent(first ? 0.0 : std::clamp(end, 0.0, 1.0)));
					element->SetProperty(
						Rml::PropertyId::Right, percent(first ? 1.0 - std::clamp(start, 0.0, 1.0) : 0.0));
					continue;
				}
				const double edge = first ? start : end;
				element->SetClass("off", !m_part || edge < 0.0 || edge > 1.0);
				element->SetProperty(Rml::PropertyId::Left, percent(edge));
			}
	}

	void PartBorders::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		Rml::Element* flags = m_flags.get();
		if (target == nullptr || flags == nullptr)
			return;
		if (event.GetId() == Rml::EventId::Drag)
		{
			drag(event);
		}
		else if (event.GetId() == Rml::EventId::Dragend)
		{
			release();
		}
		else if (event.GetParameter("button", 0) == 0 && m_part && target->IsClassSet("part-border"))
		{
			// The border goes by as much as the mouse does, from the press; a click changes nothing.
			m_dragsStart = target->GetAttribute<Rml::String>("edge", "") == "start";
			m_edge = m_dragsStart ? m_part->start : m_part->end;
			m_grab = ticksAt(event, *flags, m_from, m_to) - static_cast<double>(m_edge);
			m_dragging = false;
		}
	}

	void PartBorders::drag(const Rml::Event& event)
	{
		if (!m_part)
			return;
		m_dragging = true;
		const int64_t to = std::max<int64_t>(m_snap(ticksAt(event, *m_flags.get(), m_from, m_to) - m_grab), 0);
		m_edge = m_dragsStart ? std::min(to, m_part->end - 1) : std::max(to, m_part->start + 1);
		place(m_from, m_to);
	}

	void PartBorders::release()
	{
		if (!std::exchange(m_dragging, false) || !m_part)
			return;
		const uint64_t part = m_part->id;
		int64_t& edge = m_dragsStart ? m_part->start : m_part->end;
		const int64_t before = std::exchange(edge, m_edge); // shown at once; the project's answer confirms it
		place(m_from, m_to);
		if (m_edge == before)
			return;
		m_binding.send("event.resize",
			{{"events", engine::Json::array({part})}, {"edge", m_dragsStart ? "start" : "end"},
				{"ticks", m_edge - before}},
			[this, alive = std::weak_ptr<bool>(m_alive), start = m_dragsStart, before](const engine::Result& result)
			{
				if (result.ok())
					return;
				logging::warning("The editor cannot resize the part: {}", result.error);
				if (alive.expired())
					return;
				if (m_part)
					(start ? m_part->start : m_part->end) = before;
				place(m_from, m_to);
			});
	}
}
