// SPDX-License-Identifier: GPL-3.0-or-later
// The waveform display and the graphical editors of a modulator (reference manual pp. 1053-1056,
// docs/features/modulators.md): what the modulator plays, a Step Modulator's levels and a Shaper's envelope.
#include "ui/modulatorgraph.h"

#include "engine/audio/automation.h"
#include "ui/canvas.h"
#include "ui/enginebinding.h"
#include "ui/rmlui.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Factory.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr double g_grabRadius = 8.0;     // dp around a node where a press takes it
		constexpr double g_curvePerHeight = 2.0; // what a drag over the height adds to a segment's curve, -1 to 1

		constexpr std::array<Rml::EventId, 5> g_events = {Rml::EventId::Mousedown, Rml::EventId::Drag,
			Rml::EventId::Dragend, Rml::EventId::Mouseup, Rml::EventId::Dblclick};

		std::string percent(double fraction)
		{
			return std::to_string(fraction * 100.0) + "%";
		}

		std::string stepKey(size_t step)
		{
			return "step" + std::to_string(step + 1);
		}

		bool held(const Rml::Event& event, const char* key)
		{
			return event.GetParameter(key, false);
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

		Json nodesJson(const std::vector<engine::ModulatorNode>& nodes)
		{
			Json list = Json::array();
			for (const engine::ModulatorNode& node : nodes)
				list.push_back({{"position", node.position}, {"value", node.value}, {"curve", node.curve}});
			return list;
		}
	}

	ModulatorGraph::ModulatorGraph(const Rml::String& tag) : Rml::Element(tag)
	{
		m_curve = appendCurve(*this, "wave");
		for (const Rml::EventId id : g_events)
			AddEventListener(id, &m_listener);
	}

	ModulatorGraph::~ModulatorGraph()
	{
		for (const Rml::EventId id : g_events)
			RemoveEventListener(id, &m_listener);
		if (m_gesture != 0) // it went in the middle of a drag
			EngineBinding::gestureEnded(m_gesture);
	}

	void ModulatorGraph::setModulator(const engine::Json& modulator, Change change)
	{
		m_change = std::move(change);
		const auto id = modulator.value("id", uint64_t{0});
		const std::string type = modulator.value("type", std::string());
		if (id != m_modulator || type != m_type)
		{
			m_levels.clear();
			m_nodes.clear();
			m_grabbed.reset();
			m_segment = false;
		}
		m_modulator = id;
		m_type = type;
		m_wave = modulator.value("waveform", Json::array()).get<std::vector<double>>();
		// What a press and its drag change stays theirs until they let go, so that what comes back meanwhile doesn't
		// take the node out from under the mouse.
		if (m_gesture == 0)
		{
			const Json parameters = modulator.value("parameters", Json::object());
			if (m_type == "step")
			{
				m_count = std::clamp(static_cast<int>(std::lround(parameters.value("numberOfSteps", 16.0))), 1, 32);
				m_levels.assign(static_cast<size_t>(m_count), 0.0);
				for (int step = 0; step < m_count; ++step)
					m_levels.at(static_cast<size_t>(step)) =
						std::clamp(parameters.value(stepKey(static_cast<size_t>(step)), 0.0), 0.0, 1.0);
			}
			else if (m_type == "shaper")
			{
				m_nodes.clear();
				for (const Json& node : modulator.value("nodes", Json::array()))
					m_nodes.push_back(
						{node.value("position", 0.0), node.value("value", 0.0), node.value("curve", 0.0)});
			}
		}
		show();
	}

	void ModulatorGraph::show()
	{
		if (m_curve != nullptr)
		{
			std::vector<CurvePoint> points;
			if (m_wave.empty())
				points = {{0.0, 0.5}, {1.0, 0.5}}; // nothing plays, as an Envelope Follower's output says
			for (size_t i = 0; i < m_wave.size(); ++i)
			{
				CurvePoint point;
				point.position =
					m_wave.size() > 1 ? static_cast<double>(i) / static_cast<double>(m_wave.size() - 1) : 0.5;
				point.value = m_wave.at(i);
				points.push_back(point);
			}
			m_curve->setPoints(std::move(points));
		}
		showNodes();
	}

	void ModulatorGraph::showNodes()
	{
		const size_t count =
			m_type == "step" ? static_cast<size_t>(std::max(m_count, 0)) : (m_type == "shaper" ? m_nodes.size() : 0);
		while (m_nodesShown.size() > count)
		{
			if (Rml::Element* element = m_nodesShown.back().get())
				if (Rml::Element* parent = element->GetParentNode())
					parent->RemoveChild(element);
			m_nodesShown.pop_back();
		}
		while (m_nodesShown.size() < count)
			m_nodesShown.push_back(widgets::appendPart(*this, "modulator-node")->GetObserverPtr());
		for (size_t i = 0; i < count; ++i)
		{
			Rml::Element* element = m_nodesShown.at(i).get();
			if (element == nullptr)
				continue;
			const double across =
				m_type == "step" ? (static_cast<double>(i) + 0.5) / static_cast<double>(count) : m_nodes.at(i).position;
			const double level = m_type == "step" ? m_levels.at(i) : m_nodes.at(i).value;
			element->SetProperty("left", percent(across));
			element->SetProperty("top", percent(1.0 - level));
		}
	}

	Rml::Vector2<double> ModulatorGraph::position(const Rml::Event& event)
	{
		const Rml::Vector2f origin = GetAbsoluteOffset(Rml::BoxArea::Content);
		const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
		return {std::clamp((static_cast<double>(event.GetParameter("mouse_x", 0.0F)) - origin.x) /
						std::max(static_cast<double>(size.x), 1.0),
					0.0, 1.0),
			1.0 -
				std::clamp((static_cast<double>(event.GetParameter("mouse_y", 0.0F)) - origin.y) /
						std::max(static_cast<double>(size.y), 1.0),
					0.0, 1.0)};
	}

	int ModulatorGraph::steps() const
	{
		return m_type == "step" ? std::clamp(m_count, 1, 32) : 0;
	}

	size_t ModulatorGraph::stepAt(double across) const
	{
		const int count = steps();
		if (count <= 0)
			return 0;
		const auto step = static_cast<size_t>(std::floor(across * static_cast<double>(count)));
		return std::min(step, static_cast<size_t>(count) - 1);
	}

	double ModulatorGraph::level(size_t step) const
	{
		return step < m_levels.size() ? m_levels.at(step) : 0.0;
	}

	std::optional<size_t> ModulatorGraph::nodeAt(const Rml::Vector2<double>& at)
	{
		const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
		const float ratio = GetContext() != nullptr ? GetContext()->GetDensityIndependentPixelRatio() : 1.0F;
		double distance = g_grabRadius * ratio;
		std::optional<size_t> nearest;
		for (size_t i = 0; i < m_nodes.size(); ++i)
		{
			const double from =
				std::hypot((m_nodes.at(i).position - at.x) * size.x, (m_nodes.at(i).value - at.y) * size.y);
			if (from > distance)
				continue;
			nearest = i;
			distance = from;
		}
		return nearest;
	}

	std::optional<size_t> ModulatorGraph::segmentAt(const Rml::Vector2<double>& at)
	{
		const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
		const float ratio = GetContext() != nullptr ? GetContext()->GetDensityIndependentPixelRatio() : 1.0F;
		for (size_t i = 0; i + 1 < m_nodes.size(); ++i)
		{
			const engine::ModulatorNode& from = m_nodes.at(i);
			const engine::ModulatorNode& to = m_nodes.at(i + 1);
			if (at.x < from.position || at.x > to.position)
				continue;
			const double part = (at.x - from.position) / (to.position - from.position);
			const double value = from.value + ((to.value - from.value) * engine::automationBend(part, from.curve));
			if (std::abs(value - at.y) * size.y <= g_grabRadius * ratio)
				return i;
		}
		return std::nullopt;
	}

	void ModulatorGraph::listen(Rml::Event& event)
	{
		switch (event.GetId())
		{
		case Rml::EventId::Mousedown:
			if (event.GetParameter("button", 0) == 0)
				press(event);
			break;
		case Rml::EventId::Drag:
			drag(event);
			break;
		case Rml::EventId::Dragend:
		case Rml::EventId::Mouseup:
			letGo();
			break;
		case Rml::EventId::Dblclick:
			if (editable())
				doubleClick(event);
			break;
		default:
			break;
		}
	}

	void ModulatorGraph::press(const Rml::Event& event)
	{
		letGo();
		if (!editable() || m_change == nullptr)
			return;
		const Rml::Vector2<double> at = position(event);
		const bool command = held(event, "ctrl_key") || held(event, "meta_key");
		m_last = at;
		if (m_type == "step")
		{
			const auto step = stepAt(at.x);
			m_grabbed = step;
			if (command)
			{
				// Ctrl-click resets the step's level to 0, all of them with Shift as well (p. 1054).
				if (held(event, "shift_key"))
					resetLevels();
				else
					setLevel(step, 0.0);
				return;
			}
			if (held(event, "alt_key"))
			{
				// Alt-drag draws a line over the steps it crosses.
				m_rampFrom = step;
				m_rampLevel = at.y;
			}
			setLevel(step, at.y);
			return;
		}
		// A Shaper's node, the curve segment after it, or nothing.
		if (const std::optional<size_t> node = nodeAt(at))
		{
			m_grabbed = node;
			if (command) // Ctrl-click makes the segment after it straight again (p. 1056)
				bendNode(*node, 0.0);
			return;
		}
		if (const std::optional<size_t> segment = segmentAt(at))
		{
			m_grabbed = segment;
			m_segment = true;
		}
	}

	void ModulatorGraph::drag(const Rml::Event& event)
	{
		if (!m_grabbed || m_change == nullptr)
			return;
		const Rml::Vector2<double> at = position(event);
		const Rml::Vector2<double> by = at - m_last;
		m_last = at;
		if (m_type == "step")
		{
			if (m_rampFrom)
			{
				rampTo(*m_rampFrom, m_rampLevel, stepAt(at.x), at.y);
				return;
			}
			if (held(event, "shift_key"))
			{
				// Shift-drag moves all of them by as much (p. 1054).
				if (by.y == 0.0)
					return;
				moveLevelsBy(by.y);
				return;
			}
			setLevel(*m_grabbed, at.y);
			return;
		}
		if (m_nodes.empty())
			return;
		if (m_segment)
		{
			if (by.y == 0.0)
				return;
			bendNode(*m_grabbed, m_nodes.at(*m_grabbed).curve + (by.y * g_curvePerHeight));
			return;
		}
		engine::ModulatorNode& node = m_nodes.at(*m_grabbed);
		// Shift makes the drag finer, Ctrl keeps it to the time axis and Alt to the level axis (p. 1056).
		const double scale = held(event, "shift_key") ? 0.25 : 1.0;
		double across = node.position;
		double up = node.value;
		if (!held(event, "alt_key"))
			across += by.x * scale;
		if (!held(event, "ctrl_key") && !held(event, "meta_key"))
			up += by.y * scale;
		moveNode(*m_grabbed, across, up);
	}

	void ModulatorGraph::doubleClick(const Rml::Event& event)
	{
		if (m_type != "shaper" || m_change == nullptr)
			return;
		const Rml::Vector2<double> at = position(event);
		if (const std::optional<size_t> node = nodeAt(at))
		{
			removeNode(*node);
			letGo();
			return;
		}
		addNode(at.x, at.y);
		letGo();
	}

	void ModulatorGraph::letGo()
	{
		m_grabbed.reset();
		m_segment = false;
		m_rampFrom.reset();
		if (const int gesture = std::exchange(m_gesture, 0); gesture != 0)
			EngineBinding::gestureEnded(gesture);
	}

	void ModulatorGraph::send(const engine::Json& parameters)
	{
		if (m_change == nullptr || parameters.empty())
			return;
		if (m_gesture == 0)
			m_gesture = widgets::nextGesture();
		m_change(parameters, m_gesture);
	}

	void ModulatorGraph::setLevel(size_t step, double value)
	{
		value = std::clamp(value, 0.0, 1.0);
		if (step >= m_levels.size() || m_levels.at(step) == value)
			return;
		m_levels.at(step) = value;
		showNodes();
		send({{"parameters", {{stepKey(step), value}}}});
	}

	void ModulatorGraph::resetLevels()
	{
		Json parameters = Json::object();
		for (size_t step = 0; step < m_levels.size(); ++step)
		{
			m_levels.at(step) = 0.0;
			parameters[stepKey(step)] = 0.0;
		}
		showNodes();
		send({{"parameters", std::move(parameters)}});
	}

	void ModulatorGraph::moveLevelsBy(double by)
	{
		Json parameters = Json::object();
		for (size_t step = 0; step < m_levels.size(); ++step)
		{
			const double value = std::clamp(m_levels.at(step) + by, 0.0, 1.0);
			if (value == m_levels.at(step))
				continue;
			m_levels.at(step) = value;
			parameters[stepKey(step)] = value;
		}
		showNodes();
		send({{"parameters", std::move(parameters)}});
	}

	void ModulatorGraph::rampTo(size_t fromStep, double fromLevel, size_t toStep, double toLevel)
	{
		const size_t low = std::min(fromStep, toStep);
		const size_t high = std::max(fromStep, toStep);
		const double lowLevel = fromStep <= toStep ? fromLevel : toLevel;
		const double highLevel = fromStep <= toStep ? toLevel : fromLevel;
		Json parameters = Json::object();
		for (size_t step = low; step <= high && step < m_levels.size(); ++step)
		{
			const double part =
				high == low ? lowLevel : static_cast<double>(step - low) / static_cast<double>(high - low);
			const double value = std::clamp(lowLevel + ((highLevel - lowLevel) * part), 0.0, 1.0);
			if (value == m_levels.at(step))
				continue;
			m_levels.at(step) = value;
			parameters[stepKey(step)] = value;
		}
		showNodes();
		send({{"parameters", std::move(parameters)}});
	}

	void ModulatorGraph::moveNode(size_t index, double across, double value)
	{
		if (index >= m_nodes.size())
			return;
		engine::ModulatorNode& node = m_nodes.at(index);
		const double before = node.position;
		const double was = node.value;
		node.value = std::clamp(value, 0.0, 1.0);
		// The first and the last node stay at the ends of the cycle, their levels linked (p. 1055).
		if (index > 0 && index + 1 < m_nodes.size())
			node.position = std::clamp(across, m_nodes.at(index - 1).position, m_nodes.at(index + 1).position);
		if (index == 0)
			m_nodes.back().value = node.value;
		else if (index + 1 == m_nodes.size())
			m_nodes.front().value = node.value;
		if (node.position == before && node.value == was)
			return;
		show();
		send({{"nodes", nodesJson(m_nodes)}});
	}

	void ModulatorGraph::bendNode(size_t index, double curve)
	{
		if (index >= m_nodes.size() || index + 1 >= m_nodes.size())
			return; // the last node has no segment after it
		curve = std::clamp(curve, -1.0, 1.0);
		if (m_nodes.at(index).curve == curve)
			return;
		m_nodes.at(index).curve = curve;
		show();
		send({{"nodes", nodesJson(m_nodes)}});
	}

	void ModulatorGraph::addNode(double across, double value)
	{
		if (m_nodes.size() < 2 || m_nodes.size() >= engine::g_maxModulatorNodes)
			return;
		// Between the first and the last node only, each of which stays where it is.
		const double end = m_nodes.back().position;
		across = std::clamp(across, 0.0, end);
		const auto after = std::lower_bound(m_nodes.begin(), m_nodes.end(), across,
			[](const engine::ModulatorNode& node, double at) { return node.position < at; });
		const auto index = static_cast<size_t>(after - m_nodes.begin());
		if (index == 0 || index >= m_nodes.size() || m_nodes.at(index).position == across)
			return;
		m_nodes.insert(after, engine::ModulatorNode{across, std::clamp(value, 0.0, 1.0), 0.0});
		show();
		send({{"nodes", nodesJson(m_nodes)}});
	}

	void ModulatorGraph::removeNode(size_t index)
	{
		// A shaper keeps at least two nodes, and the first and the last are the cycle's ends.
		if (m_nodes.size() <= 2 || index == 0 || index + 1 >= m_nodes.size())
			return;
		m_nodes.erase(m_nodes.begin() + static_cast<ptrdiff_t>(index));
		show();
		send({{"nodes", nodesJson(m_nodes)}});
	}

	void registerModulatorGraph(RmlUi& rmlui)
	{
		rmlui.registerElement<ModulatorGraph>("modulator-graph");
	}
}
