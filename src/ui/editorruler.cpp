// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/editorruler.h"

#include "ui/canvas.h"
#include "ui/stringtable.h"
#include "ui/timelinezoom.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		constexpr float g_locatorDragStart = 3.0F; // dp a press in the upper half moves to be a drag

		constexpr std::array<Rml::EventId, 4> g_rowEvents = {
			Rml::EventId::Mousedown, Rml::EventId::Drag, Rml::EventId::Dragend, Rml::EventId::Click};

		constexpr std::array<std::pair<const char*, const char*>, 5> g_formats = {{
			{"barsBeats", "timeFormat.barsBeats"},
			{"seconds", "timeFormat.seconds"},
			{"timecode", "timeFormat.timecode"},
			{"samples", "timeFormat.samples"},
			{"userFrames", "timeFormat.userFrames"},
		}};

		void setText(Rml::Element& element, const char* name, const std::string& value)
		{
			if (element.GetAttribute<Rml::String>(name, "") != value)
				element.SetAttribute(name, value);
		}
	}

	EditorRuler::EditorRuler(
		EngineBinding& binding, Rml::Element& row, const std::string& formatMenu, Handlers handlers)
		: m_binding(binding), m_handlers(std::move(handlers)), m_row(row.GetObserverPtr()),
		  m_changed(binding.on("transport.changed", [this](const engine::Event& event) { follow(event.data); }))
	{
		// On the row, so that a right click on what lies over the ruler opens the menu too.
		row.SetAttribute("contextmenu", formatMenu);
		row.SetInnerRML(R"(<ruler/><div class="ruler-track-loop"/><div class="ruler-locators">)"
						R"(<div class="ruler-locator-range off"/>)"
						R"(<div class="ruler-locator" edge="left"/><div class="ruler-locator" edge="right"/></div>)"
						R"(<button class="ruler-format icon-only" menu=")" +
			formatMenu +
			R"(" title="Ruler Time Format" data-i18n-title="toolbar.rulerFormat">)"
			R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button>)");
		for (const Rml::EventId event : g_rowEvents)
			row.AddEventListener(event, this);
		binding.send("transport.get", engine::Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					follow(result.value);
			});
	}

	EditorRuler::~EditorRuler()
	{
		if (Rml::Element* row = m_row.get())
			for (const Rml::EventId event : g_rowEvents)
				row->RemoveEventListener(event, this);
	}

	std::string EditorRuler::formatItems(const StringTable& strings)
	{
		std::string items;
		for (const auto& [format, labelId] : g_formats)
			items += std::string(R"(<menuitem type="toggle" ruler-time-format=")") + format + R"(">)" +
				Rml::StringUtilities::EncodeRml(strings.text(labelId)) + "</menuitem>";
		// Use Metronome Click Pattern Level for Grid Line Emphasis (reference manual p. 320).
		return items + R"(<menuseparator/><menuitem type="toggle" click-emphasis="">)" +
			Rml::StringUtilities::EncodeRml(strings.text("timeFormat.clickEmphasis")) + "</menuitem>";
	}

	void EditorRuler::show(TimeFormat format, const TimeContext& time)
	{
		m_time = time;
		m_locators = {time.tempo.toTicks(m_samples.first, time.sampleRate),
			time.tempo.toTicks(m_samples.second, time.sampleRate)};
		if (auto* ruler = m_row ? dynamic_cast<Ruler*>(m_row->QuerySelector("ruler")) : nullptr)
		{
			ruler->setScale(rulerScaleInQuarters(format, time));
			setText(*ruler, "format", timeFormatName(format));
		}
		placeLocators();
	}

	void EditorRuler::place(int64_t from, int64_t to)
	{
		m_from = from;
		m_to = std::max(to, from + 1);
		if (Rml::Element* ruler = m_row ? m_row->QuerySelector("ruler") : nullptr)
		{
			constexpr auto quarter = static_cast<double>(time::g_ticksPerQuarter);
			setText(*ruler, "start", Rml::CreateString("%.17g", static_cast<double>(m_from) / quarter));
			setText(*ruler, "end", Rml::CreateString("%.17g", static_cast<double>(m_to) / quarter));
		}
		placeLocators();
		placeLoop();
	}

	void EditorRuler::showTrackLoop(bool on, int64_t start, int64_t end)
	{
		m_loop = on;
		m_loopRange = {start, end};
		placeLoop();
	}

	void EditorRuler::follow(const engine::Json& status)
	{
		m_samples = {status.value("left", m_samples.first), status.value("right", m_samples.second)};
		m_locators = {m_time.tempo.toTicks(m_samples.first, m_time.sampleRate),
			m_time.tempo.toTicks(m_samples.second, m_time.sampleRate)};
		m_cycle = status.value("cycle", m_cycle);
		placeLocators();
	}

	void EditorRuler::placeLocators()
	{
		const Rml::Element* layer = m_row ? m_row->QuerySelector(".ruler-locators") : nullptr;
		if (layer == nullptr)
			return;
		const auto at = [this](int64_t ticks)
		{ return axisFraction(static_cast<double>(ticks), m_from, m_to, nullptr) * 100.0; };
		const auto percent = [](double value) { return Rml::Property(static_cast<float>(value), Rml::Unit::PERCENT); };
		const auto [left, right] = locators();
		for (int i = 0; i < layer->GetNumChildren(); ++i)
		{
			Rml::Element* element = layer->GetChild(i);
			element->SetClass("cycle", m_cycle);
			element->SetClass("reversed", right < left);
			const auto edge = element->GetAttribute<Rml::String>("edge", "");
			if (edge.empty())
			{
				const double from = std::clamp(at(std::min(left, right)), 0.0, 100.0);
				const double to = std::clamp(at(std::max(left, right)), 0.0, 100.0);
				element->SetClass("off", !(to > from));
				element->SetProperty(Rml::PropertyId::Left, percent(from));
				element->SetProperty(Rml::PropertyId::Width, percent(to - from));
				continue;
			}
			const double place = at(edge == "left" ? left : right);
			element->SetClass("off", place < 0.0 || place > 100.0);
			element->SetProperty(Rml::PropertyId::Left, percent(place));
		}
		if (m_handlers.moved)
			m_handlers.moved();
	}

	// The loop's bar along the ruler's upper edge, in percent of the stretch shown, as far as it lies in it; the
	// locators give way to it while the loop is on (p. 1142, docs/features/midi-editors.md).
	void EditorRuler::placeLoop()
	{
		Rml::Element* row = m_row.get();
		Rml::Element* loop = row != nullptr ? row->QuerySelector(".ruler-track-loop") : nullptr;
		if (loop == nullptr)
			return;
		const auto at = [this](int64_t ticks)
		{ return std::clamp(axisFraction(static_cast<double>(ticks), m_from, m_to, nullptr), 0.0, 1.0); };
		const auto percent = [](double value) { return Rml::Property(static_cast<float>(value), Rml::Unit::PERCENT); };
		const double left = at(m_loopRange.first);
		const double right = at(m_loopRange.second);
		loop->SetClass("shown", m_loop && right > left);
		loop->SetProperty(Rml::PropertyId::Left, percent(left * 100.0));
		loop->SetProperty(Rml::PropertyId::Width, percent((right - left) * 100.0));
		if (Rml::Element* locators = row->QuerySelector(".ruler-locators"))
			locators->SetClass("track-loop", m_loop);
	}

	double EditorRuler::fractionAt(const Rml::Event& event) const
	{
		Rml::Element* row = m_row.get();
		return (event.GetParameter("mouse_x", 0.0F) - row->GetAbsoluteOffset(Rml::BoxArea::Border).x) /
			std::max(row->GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F);
	}

	double EditorRuler::ticksAt(const Rml::Event& event) const
	{
		return static_cast<double>(m_from) + (fractionAt(event) * static_cast<double>(m_to - m_from));
	}

	void EditorRuler::setTransport(engine::Json parameters)
	{
		m_binding.send("transport.set", std::move(parameters));
	}

	void EditorRuler::ProcessEvent(Rml::Event& event)
	{
		if (!m_row || event.GetTargetElement() == nullptr)
			return;
		switch (event.GetId())
		{
		case Rml::EventId::Mousedown:
			m_gesture = Gesture::None; // one whose release never came
			m_dragging = false;
			if (event.GetParameter("button", 0) == 0)
				press(event);
			break;
		case Rml::EventId::Drag:
			drag(event);
			break;
		case Rml::EventId::Dragend:
			release();
			break;
		case Rml::EventId::Click:
			// A click inside the locator range, which a drag there is not (p. 313). RmlUi sends it before the drag's
			// end.
			if (m_gesture == Gesture::Move && !m_dragging)
			{
				m_gesture = Gesture::None;
				setTransport({{"cycle", !m_cycle}});
			}
			break;
		default:
			break;
		}
	}

	void EditorRuler::press(const Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		const bool onRange = target->IsClassSet("ruler-locator-range");
		const bool onLocator = target->IsClassSet("ruler-locator");
		if (!onRange && !onLocator && target->GetTagName() != "ruler")
			return; // the button or a part border
		m_pressedAt = ticksAt(event);
		m_pressedX = event.GetParameter("mouse_x", 0.0F);
		m_pressedY = event.GetParameter("mouse_y", 0.0F);
		m_pressedFrom = m_from;
		m_pressedLength = m_to - m_from;
		const time::Samples position = samples(std::max<int64_t>(m_handlers.snap(m_pressedAt), 0));
		const float middle =
			m_row->GetAbsoluteOffset(Rml::BoxArea::Border).y + (m_row->GetBox().GetSize(Rml::BoxArea::Border).y / 2.0F);
		const bool setsLeft = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		const bool setsRight = event.GetParameter("alt_key", 0) != 0;
		// While the independent track loop is on, Ctrl (Cmd) and a click set its start, Alt (Opt) and a click its end
		// (p. 1142), wherever in the ruler they come.
		if (m_loop && (setsLeft || setsRight))
		{
			if (m_handlers.trackLoop)
				m_handlers.trackLoop(setsLeft, std::max<int64_t>(m_handlers.snap(m_pressedAt), 0));
			return;
		}
		if (!onRange && !onLocator && m_pressedY >= middle)
		{
			m_gesture = Gesture::Zoom;
			m_binding.send("transport.locate", {{"position", position}});
			return;
		}
		if (m_loop)
			return; // the loop hides the locators: its upper half drags neither them nor the range
		if (setsLeft || setsRight)
		{
			engine::Json changes = engine::Json::object();
			if (setsLeft)
				changes["left"] = position;
			if (setsRight)
				changes["right"] = position;
			setTransport(std::move(changes));
			return;
		}
		if (onLocator)
			m_gesture = target->GetAttribute<Rml::String>("edge", "") == "left" ? Gesture::Left : Gesture::Right;
		else
			m_gesture = onRange ? Gesture::Move : Gesture::Define;
	}

	void EditorRuler::drag(const Rml::Event& event)
	{
		if (m_gesture == Gesture::None)
			return;
		const Rml::Context* context = m_row->GetContext();
		const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		if (m_gesture == Gesture::Zoom)
		{
			const double down = (event.GetParameter("mouse_y", 0.0F) - m_pressedY) / ratio;
			m_handlers.zoom(m_pressedAt, fractionAt(event),
				static_cast<double>(m_pressedLength) * std::pow(2.0, -down / TimelineZoom<int64_t>::g_zoomDrag));
			return;
		}
		if (!m_dragging && std::abs(event.GetParameter("mouse_x", 0.0F) - m_pressedX) < g_locatorDragStart * ratio)
			return;
		const auto [left, right] = m_locators;
		const double ticks = ticksAt(event);
		const auto snapped = [this](double to) { return std::max<int64_t>(m_handlers.snap(to), 0); };
		if (m_gesture == Gesture::Define)
		{
			const int64_t from = snapped(m_pressedAt);
			const int64_t to = snapped(ticks);
			if (from == to) // no range yet
				return;
			m_dragged = {std::min(from, to), std::max(from, to)};
		}
		else if (m_gesture == Gesture::Move)
		{
			// The range's start snaps, its length stays; neither locator goes before the project start.
			const int64_t first = std::min(left, right);
			const int64_t by = snapped(static_cast<double>(first) + ticks - m_pressedAt) - first;
			m_dragged = {left + by, right + by};
		}
		else
		{
			m_dragged = m_locators;
			(m_gesture == Gesture::Left ? m_dragged.first : m_dragged.second) = snapped(ticks);
		}
		m_dragging = true;
		placeLocators();
	}

	void EditorRuler::release()
	{
		if (std::exchange(m_gesture, Gesture::None) == Gesture::Zoom)
			m_handlers.zoomed(m_pressedFrom, m_pressedLength);
		if (!std::exchange(m_dragging, false))
			return;
		engine::Json changes = engine::Json::object();
		if (m_dragged.first != m_locators.first)
			changes["left"] = samples(m_dragged.first);
		if (m_dragged.second != m_locators.second)
			changes["right"] = samples(m_dragged.second);
		m_locators = m_dragged; // at once; transport.changed confirms it
		placeLocators();
		if (!changes.empty())
			setTransport(std::move(changes));
	}
}
