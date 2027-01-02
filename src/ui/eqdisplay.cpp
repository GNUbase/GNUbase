// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/eqdisplay.h"

#include "engine/audio/eqresponse.h"
#include "engine/midi/chords.h"
#include "ui/canvas.h"
#include "ui/enginebinding.h"
#include "ui/rmlui.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Factory.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		constexpr double g_lowest = 20.0; // Hz, the left edge; the right one is g_decades higher
		constexpr double g_decades = 3.0;
		constexpr double g_top = 30.0; // dB, at the top, and as many below 0 at the bottom
		constexpr double g_highestGain = 24.0;
		constexpr double g_lowestQ = 0.1;
		constexpr double g_highestQ = 12.0;
		constexpr int g_pieces = 180;        // that the curve is drawn with
		constexpr float g_grabRadius = 8.0F; // dp around a point where a press takes it

		const StringTable* g_strings = nullptr;

		constexpr std::array<Rml::EventId, 7> g_events = {Rml::EventId::Mousedown, Rml::EventId::Drag,
			Rml::EventId::Dragend, Rml::EventId::Mouseup, Rml::EventId::Dblclick, Rml::EventId::Mousemove,
			Rml::EventId::Mouseout};

		double across(double frequency)
		{
			return std::log10(frequency / g_lowest) / g_decades;
		}

		double frequencyAt(double x)
		{
			return g_lowest * std::pow(10.0, std::clamp(x, 0.0, 1.0) * g_decades);
		}

		double up(double gain)
		{
			return 0.5 + (gain / (2.0 * g_top));
		}

		double gainAt(double y)
		{
			return std::clamp((y - 0.5) * 2.0 * g_top, -g_highestGain, g_highestGain);
		}

		std::string percent(double fraction)
		{
			return widgets::format(static_cast<float>(fraction * 100.0)) + "%";
		}

		// A cut has no gain and a fixed Q-factor.
		bool cuts(const engine::EqBand& band)
		{
			return band.type == engine::EqBandType::LowCut || band.type == engine::EqBandType::HighCut;
		}

		// Where a band's point is, 0 to 1 from the left and from the bottom.
		Rml::Vector2<double> pointOf(const engine::EqBand& band)
		{
			return {across(band.frequency), up(cuts(band) ? 0.0 : band.gain)};
		}

		bool anyOn(const engine::ChannelSections& sections)
		{
			return std::any_of(
				sections.eq.begin(), sections.eq.end(), [](const engine::EqBand& band) { return band.on; });
		}

		// The response's line, which leaves the display where it falls below it.
		std::vector<CurvePoint> lineOf(const engine::ChannelSections& sections, double sampleRate)
		{
			if (!sections.lowCut.on && !sections.highCut.on && (sections.eqBypass || !anyOn(sections)))
				return {{0.0, 0.5}, {1.0, 0.5}};
			std::vector<double> frequencies;
			for (int i = 0; i <= g_pieces; ++i)
				frequencies.push_back(frequencyAt(static_cast<double>(i) / g_pieces));
			const std::vector<double> gains = engine::eqResponse(sections, sampleRate, frequencies);
			std::vector<CurvePoint> line;
			for (size_t i = 0; i < gains.size(); ++i)
			{
				CurvePoint point;
				point.position = static_cast<double>(i) / g_pieces;
				point.value = up(gains[i]);
				point.terminator = i + 1 < gains.size() && point.value < 0.0 && up(gains[i + 1]) < 0.0;
				line.push_back(point);
			}
			return line;
		}

		// The 0 dB line, and lines at 100 Hz, 1 kHz and 10 kHz, in one stroke.
		std::vector<CurvePoint> grid()
		{
			std::vector<CurvePoint> lines{{0.0, 0.5}};
			for (const double frequency : {100.0, 1000.0, 10000.0})
				for (const double y : {0.5, 1.0, 0.0, 0.5})
					lines.push_back({across(frequency), y});
			lines.push_back({1.0, 0.5});
			return lines;
		}

		Curve* appendCurve(Rml::Element& parent, const char* classes)
		{
			Rml::XMLAttributes attributes;
			attributes["start"] = 0;
			attributes["end"] = 1;
			attributes["class"] = classes;
			return dynamic_cast<Curve*>(
				parent.AppendChild(Rml::Factory::InstanceElement(&parent, "curve", "curve", attributes)));
		}
	}

	EqDisplay::EqDisplay(const Rml::String& tag) : Rml::Element(tag)
	{
		if (Curve* lines = appendCurve(*this, "grid"))
			lines->setPoints(grid());
		m_bypassedLine = appendCurve(*this, "line bypassed");
		m_line = appendCurve(*this, "line");
		for (const Rml::EventId id : g_events)
			AddEventListener(id, &m_listener);
	}

	EqDisplay::~EqDisplay()
	{
		for (const Rml::EventId id : g_events)
			RemoveEventListener(id, &m_listener);
		if (m_gesture != 0) // it went in the middle of a drag
			EngineBinding::gestureEnded(m_gesture);
	}

	void EqDisplay::setSections(engine::ChannelSections sections, double sampleRate)
	{
		if (m_grabbed)
		{
			m_held = sections.eq.at(*m_grabbed);
			sections.eq.at(*m_grabbed) = m_sections.eq.at(*m_grabbed);
		}
		if (m_shown && sections == m_sections && sampleRate == m_sampleRate)
			return;
		m_sections = sections;
		m_sampleRate = sampleRate;
		show();
	}

	void EqDisplay::show()
	{
		if (m_line == nullptr || m_bypassedLine == nullptr)
			return;
		if (!m_shown && HasAttribute("labels"))
			showLabels();
		m_shown = true;
		m_line->setPoints(lineOf(m_sections, m_sampleRate));
		std::vector<CurvePoint> bypassed;
		if (m_sections.eqBypass && anyOn(m_sections))
		{
			engine::ChannelSections sections = m_sections;
			sections.eqBypass = false;
			bypassed = lineOf(sections, m_sampleRate);
		}
		m_bypassedLine->setPoints(std::move(bypassed));
		for (size_t i = 0; i < m_points.size(); ++i)
		{
			const engine::EqBand& band = m_sections.eq.at(i);
			Rml::Element*& point = m_points.at(i);
			if (point == nullptr)
			{
				if (!band.on) // most bands of a mixer's strips are never on
					continue;
				const std::string number = std::to_string(i + 1);
				point = widgets::appendPart(*this, "eq-point");
				point->SetAttribute("band", number);
				point->SetInnerRML(number);
			}
			// A point stays once it is there, as it may be under the mouse whose click turns its band off.
			point->SetClass("hidden", !band.on);
			point->SetClass("bypassed", m_sections.eqBypass);
			const Rml::Vector2<double> at = pointOf(band);
			point->SetProperty("left", percent(at.x));
			point->SetProperty("top", percent(1.0 - at.y));
		}
	}

	void EqDisplay::showLabels()
	{
		const auto kilo = [](const char* value)
		{
			return g_strings != nullptr ? g_strings->text("eqDisplay.kilo", {{"value", value}})
										: std::string(value) + "k";
		};
		for (const auto& [frequency, text] :
			{std::pair{100.0, std::string("100")}, std::pair{1000.0, kilo("1")}, std::pair{10000.0, kilo("10")}})
		{
			Rml::Element* label = widgets::appendPart(*this, "eq-frequency");
			label->SetInnerRML(Rml::StringUtilities::EncodeRml(text));
			label->SetProperty("left", percent(across(frequency)));
		}
		for (const auto& [gain, text] : {std::pair{20.0, "+20"}, {-20.0, "-20"}})
		{
			Rml::Element* label = widgets::appendPart(*this, "eq-gain");
			label->SetInnerRML(text);
			label->SetProperty("top", percent(1.0 - up(gain)));
		}
	}

	Rml::Vector2<double> EqDisplay::position(const Rml::Event& event)
	{
		const Rml::Vector2f origin = GetAbsoluteOffset(Rml::BoxArea::Content);
		const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
		return {static_cast<double>(event.GetParameter("mouse_x", 0.0F) - origin.x) / std::max(size.x, 1.0F),
			1.0 - (static_cast<double>(event.GetParameter("mouse_y", 0.0F) - origin.y) / std::max(size.y, 1.0F))};
	}

	void EqDisplay::showReadout(const Rml::Event* event)
	{
		if (event != nullptr && m_readout == nullptr)
			m_readout = widgets::appendPart(*this, "eq-readout");
		if (m_readout == nullptr)
			return;
		m_readout->SetClass("shown", event != nullptr);
		if (event == nullptr || g_strings == nullptr)
			return;
		const Rml::Vector2<double> at = position(*event);
		const double frequency = frequencyAt(at.x);
		m_readout->SetInnerRML(Rml::StringUtilities::EncodeRml(g_strings->text("eqDisplay.readout",
			{{"frequency", widgets::format(static_cast<float>(frequency), 0)},
				{"note", engine::midi::frequencyName(frequency)},
				{"gain", widgets::format(static_cast<float>((std::clamp(at.y, 0.0, 1.0) - 0.5) * 2.0 * g_top), 1)}})));
	}

	void EqDisplay::listen(Rml::Event& event)
	{
		switch (event.GetId())
		{
		case Rml::EventId::Mousedown:
			if (event.GetParameter("button", 0) == 0)
				press(event);
			break;
		case Rml::EventId::Drag:
			showReadout(&event);
			if (m_grabbed)
				drag(event);
			break;
		case Rml::EventId::Mousemove:
			showReadout(&event);
			break;
		case Rml::EventId::Mouseout:
			if (event.GetTargetElement() == this)
				showReadout(nullptr);
			break;
		case Rml::EventId::Dragend:
		case Rml::EventId::Mouseup:
			letGo();
			break;
		case Rml::EventId::Dblclick:
			// It comes after the second press, which took the point; one that this double click made stays.
			if (m_grabbed && !m_addedBefore)
			{
				const size_t band = *m_grabbed;
				engine::EqBand off = m_sections.eq.at(band);
				off.on = false;
				change(band, off);
				letGo();
			}
			break;
		default:
			break;
		}
	}

	void EqDisplay::press(const Rml::Event& event)
	{
		letGo();
		const Rml::Vector2<double> at = position(event);
		const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
		const float ratio = GetContext() != nullptr ? GetContext()->GetDensityIndependentPixelRatio() : 1.0F;
		// The nearest point, if the press is on it, or else the nearest band that is off.
		std::optional<size_t> nearest;
		std::optional<size_t> off;
		double distance = static_cast<double>(g_grabRadius) * ratio;
		double offDistance = 0.0;
		for (size_t i = 0; i < m_sections.eq.size(); ++i)
		{
			const engine::EqBand& band = m_sections.eq.at(i);
			const Rml::Vector2<double> point = pointOf(band);
			if (band.on)
			{
				if (const double from = std::hypot((point.x - at.x) * size.x, (point.y - at.y) * size.y);
					from <= distance)
				{
					nearest = i;
					distance = from;
				}
			}
			else if (const double from = std::abs(point.x - at.x); !off || from < offDistance)
			{
				off = i;
				offDistance = from;
			}
		}
		m_last = at;
		m_addedBefore = std::exchange(m_added, !nearest && off);
		m_grabbed = nearest ? nearest : off;
		if (nearest || !off)
			return;
		engine::EqBand band = m_sections.eq.at(*off);
		band.on = true;
		band.frequency = frequencyAt(at.x);
		if (!cuts(band))
			band.gain = gainAt(at.y);
		change(*off, band);
	}

	void EqDisplay::drag(const Rml::Event& event)
	{
		const Rml::Vector2<double> at = position(event);
		const Rml::Vector2<double> by = at - m_last;
		m_last = at;
		const auto held = [&event](const char* key) { return event.GetParameter(key, false); };
		const size_t index = m_grabbed.value_or(0);
		engine::EqBand band = m_sections.eq.at(index);
		if (held("shift_key"))
		{
			// The display's height is the whole range, on a logarithmic scale.
			if (!cuts(band))
				band.q = std::clamp(band.q * std::pow(g_highestQ / g_lowestQ, by.y), g_lowestQ, g_highestQ);
		}
		else
		{
			if (!held("ctrl_key") && !held("meta_key"))
				band.frequency = frequencyAt(across(band.frequency) + by.x);
			if (!held("alt_key") && !cuts(band))
				band.gain = gainAt(up(band.gain) + by.y);
		}
		change(index, band);
	}

	void EqDisplay::letGo()
	{
		if (m_held && m_grabbed)
		{
			m_sections.eq.at(*m_grabbed) = *m_held;
			show();
		}
		m_held.reset();
		m_grabbed.reset();
		if (const int gesture = std::exchange(m_gesture, 0); gesture != 0)
			EngineBinding::gestureEnded(gesture);
	}

	void EqDisplay::change(size_t index, const engine::EqBand& to)
	{
		engine::EqBand& band = m_sections.eq.at(index);
		if (band == to)
			return;
		Rml::Dictionary parameters;
		if (to.on != band.on)
			parameters["on"] = to.on;
		if (to.frequency != band.frequency)
			parameters["frequency"] = to.frequency;
		if (to.gain != band.gain)
			parameters["gain"] = to.gain;
		if (to.q != band.q)
			parameters["q"] = to.q;
		band = to;
		m_held.reset(); // what the mouse does now comes after it
		show();
		if (m_gesture == 0)
			m_gesture = widgets::nextGesture();
		parameters["band"] = static_cast<int>(index) + 1;
		parameters["gesture"] = m_gesture;
		DispatchEvent(Rml::EventId::Change, parameters);
	}

	void registerEqDisplay(RmlUi& rmlui, const StringTable& strings)
	{
		g_strings = &strings;
		rmlui.registerElement<EqDisplay>("eqdisplay");
	}
}
