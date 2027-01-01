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
		constexpr double g_grabRadius = 8.0; // dp around a node where a press takes it
		constexpr double g_nodeGap = 0.005;  // how far a node keeps from its neighbours, of the cycle
		constexpr int g_segmentPoints = 16;  // curve points per segment of a Shaper's envelope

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

		// A level as Snap to Grid takes it: in twelfths of the range, as the manual says (p. 1053).
		double snapToTwelfth(double value)
		{
			return std::round(std::clamp(value, 0.0, 1.0) * 12.0) / 12.0;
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
		// The grid comes first, so that it stays behind the curve and the nodes.
		m_grid = widgets::appendPart(*this, "modulator-grid");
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

	void ModulatorGraph::setSnapToGrid(bool on)
	{
		m_snapToGrid = on;
	}

	void ModulatorGraph::setGridLines(int lines)
	{
		m_gridLines = std::clamp(lines, 0, 16);
		showGrid();
	}

	double ModulatorGraph::snapLevel(double value) const
	{
		return m_snapToGrid ? snapToTwelfth(value) : std::clamp(value, 0.0, 1.0);
	}

	double ModulatorGraph::snapAcross(double across) const
	{
		// A node that Snap to Grid adds goes on one of the lines; dragging still puts nodes in between them (p. 1055).
		if (!m_snapToGrid || m_gridLines <= 0)
			return across;
		const auto parts = static_cast<double>(m_gridLines + 1);
		return std::round(across * parts) / parts;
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
		// A side-chained Sample & Hold takes its input from the audio, not from its Input parameter.
		m_sideChained = !modulator.value("sideChain", Json::array()).empty();
		// What a press and its drag change stays theirs until they let go, so that what comes back meanwhile doesn't
		// take the node out from under the mouse.
		if (m_gesture == 0)
		{
			const Json parameters = modulator.value("parameters", Json::object());
			if (m_type == "step")
			{
				m_count = std::clamp(static_cast<int>(std::lround(parameters.value("numberOfSteps", 16.0))), 1, 32);
				// Slope and Slope Amount say which steps ramp, and how much of a step a ramp takes (p. 1053).
				m_slope = static_cast<engine::StepSlope>(
					std::clamp(static_cast<int>(std::lround(parameters.value("slope", 0.0))), 0, 3));
				m_slopeAmount = std::clamp(parameters.value("slopeAmount", 0.5), 0.0, 1.0);
				m_levels.assign(static_cast<size_t>(m_count), 0.0);
				for (int step = 0; step < m_count; ++step)
					m_levels.at(static_cast<size_t>(step)) =
						std::clamp(parameters.value(stepKey(static_cast<size_t>(step)), 0.0), 0.0, 1.0);
				m_pressLevels = m_levels;
				m_changed.assign(m_levels.size(), false);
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
			m_curve->setPoints(curvePoints());
		showNodes();
		showGrid();
	}

	void ModulatorGraph::showGrid()
	{
		// The Shaper's Grid Resolution: that many vertical lines over the envelope, and none elsewhere (p. 1055).
		const size_t count = m_type == "shaper" ? static_cast<size_t>(std::max(m_gridLines, 0)) : 0;
		while (m_gridShown.size() > count)
		{
			if (Rml::Element* element = m_gridShown.back().get())
				if (Rml::Element* parent = element->GetParentNode())
					parent->RemoveChild(element);
			m_gridShown.pop_back();
		}
		while (m_gridShown.size() < count)
			m_gridShown.push_back(widgets::appendPart(*m_grid, "modulator-grid-line")->GetObserverPtr());
		for (size_t i = 0; i < count; ++i)
			if (Rml::Element* element = m_gridShown.at(i).get())
				element->SetProperty("left", percent(static_cast<double>(i + 1) / static_cast<double>(count + 1)));
	}

	std::vector<CurvePoint> ModulatorGraph::curvePoints() const
	{
		std::vector<CurvePoint> points;
		// The two editors draw their own curve, without the phase the engine plays it with: their nodes, their steps
		// and the segment a press takes are at the curve's own positions, and a drag shows before the engine answers.
		if (m_type == "step")
		{
			const auto count = static_cast<size_t>(steps());
			if (count == 0 || m_levels.size() < count)
				return points;
			// A step whose edge rises or falls as Slope says starts at the level of the step before it and ramps to
			// its own over the first Slope Amount of it, as the engine plays it (p. 1053). A Slope Amount of 0 ramps
			// nowhere: the engine jumps to the step's own level at once, so the step is flat at that level.
			const double width = 1.0 / static_cast<double>(count);
			for (size_t step = 0; step < count; ++step)
			{
				const double now = std::clamp(m_levels.at(step), 0.0, 1.0);
				const double before = std::clamp(m_levels.at((step + count - 1) % count), 0.0, 1.0);
				const bool ramps = m_slopeAmount > 0.0 &&
					(m_slope == engine::StepSlope::All || (m_slope == engine::StepSlope::Rising && now > before) ||
						(m_slope == engine::StepSlope::Falling && now < before));
				const double start = static_cast<double>(step) * width;
				points.push_back({start, ramps ? before : now});
				if (ramps)
				{
					points.push_back({start + (width * m_slopeAmount * 0.5), (before + now) * 0.5});
					points.push_back({start + (width * m_slopeAmount), now});
				}
				points.push_back({start + width, now});
			}
			return points;
		}
		if (m_type == "shaper")
		{
			for (size_t index = 0; index + 1 < m_nodes.size(); ++index)
			{
				const engine::ModulatorNode& from = m_nodes.at(index);
				const engine::ModulatorNode& to = m_nodes.at(index + 1);
				for (int part = 0; part < g_segmentPoints; ++part)
				{
					const double share = static_cast<double>(part) / g_segmentPoints;
					points.push_back({from.position + ((to.position - from.position) * share),
						from.value + ((to.value - from.value) * engine::automationBend(share, from.curve))});
				}
			}
			if (!m_nodes.empty())
				points.push_back({m_nodes.back().position, m_nodes.back().value});
			return points;
		}
		// What the engine says the modulator plays, and nothing for one without a waveform: an Envelope Follower plays
		// the envelope of the audio it hears and a side-chained Sample & Hold its input, which only playback has.
		if (m_wave.empty() || (m_type == "sampleHold" && m_sideChained))
			return points;
		for (size_t i = 0; i < m_wave.size(); ++i)
			points.push_back({m_wave.size() > 1 ? static_cast<double>(i) / static_cast<double>(m_wave.size() - 1) : 0.5,
				m_wave.at(i)});
		return points;
	}

	void ModulatorGraph::showNodes()
	{
		size_t count = 0;
		if (m_type == "step")
			count = static_cast<size_t>(std::max(m_count, 0));
		else if (m_type == "shaper")
			count = m_nodes.size();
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
		m_press = position(event);
		const bool command = held(event, "ctrl_key") || held(event, "meta_key");
		m_last = m_press;
		// The press and its drag go from where they found the levels, not from where the drag left them: a step that
		// reached 0 or 1 gets its difference back, and a ramp drawn back gives the steps it no longer crosses their
		// levels again (p. 1054).
		m_pressLevels = m_levels;
		m_changed.assign(m_levels.size(), false);
		m_moveBy = 0.0;
		if (m_type == "step")
		{
			const auto step = stepAt(m_press.x);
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
				// Alt-drag draws a line over the steps it crosses, and Shift-Alt-drag a line that comes back at the
				// other end of the sequence, which makes the ramps there symmetric (p. 1054).
				m_rampFrom = step;
				m_rampSymmetric = held(event, "shift_key");
				m_rampLevel = snapLevel(m_press.y);
				setLevel(step, m_press.y);
				return;
			}
			// A Shift press changes nothing: its drag moves all of the steps from the levels it found (p. 1054).
			if (held(event, "shift_key"))
				return;
			setLevel(step, m_press.y);
			return;
		}
		// A Shaper's node, or the curve segment after it.
		if (const std::optional<size_t> node = nodeAt(m_press))
		{
			m_grabbed = node;
			return;
		}
		if (const std::optional<size_t> segment = segmentAt(m_press))
		{
			m_pressCurve = m_nodes.at(*segment).curve;
			if (command) // Ctrl-click makes the segment straight again (p. 1056)
			{
				// It lets the segment go once it is straight: RmlUi starts a drag with the first movement of the
				// mouse, however small, which would bend the segment again from the curve the press found.
				bendNode(*segment, 0.0);
				letGo();
				return;
			}
			m_grabbed = segment;
			m_segment = true;
		}
	}

	void ModulatorGraph::drag(const Rml::Event& event)
	{
		const std::optional<size_t> grabbed = m_grabbed;
		if (!grabbed || m_change == nullptr)
			return;
		const Rml::Vector2<double> at = position(event);
		const Rml::Vector2<double> by = at - m_last;
		m_last = at;
		if (m_type == "step")
		{
			if (m_rampFrom)
			{
				rampTo(*m_rampFrom, m_rampLevel, stepAt(at.x), snapLevel(at.y));
				return;
			}
			if (held(event, "shift_key"))
			{
				// Shift-drag moves all of them by as much, from the levels the press found (p. 1054).
				m_moveBy += by.y;
				moveLevelsBy(m_moveBy);
				return;
			}
			setLevel(*grabbed, at.y);
			return;
		}
		if (*grabbed >= m_nodes.size())
			return;
		if (m_segment)
		{
			bendNode(*grabbed, bentCurve(*grabbed, at.y - m_press.y));
			return;
		}
		const engine::ModulatorNode& node = m_nodes.at(*grabbed);
		// Shift makes the drag finer, Ctrl keeps it to the time axis and Alt to the level axis (p. 1056).
		const double scale = held(event, "shift_key") ? 0.25 : 1.0;
		double across = node.position;
		double up = node.value;
		if (!held(event, "alt_key"))
			across += by.x * scale;
		if (!held(event, "ctrl_key") && !held(event, "meta_key"))
			up += by.y * scale;
		moveNode(*grabbed, across, up);
	}

	double ModulatorGraph::bentCurve(size_t index, double moved) const
	{
		// As a curve point's handle does in the event display (ui/automationtracks.cpp): the segment's middle moves
		// with the mouse, by as much of the segment's rise as that is of the height, so a falling segment bends the way
		// the mouse goes too. A level segment has no rise to bend.
		if (index + 1 >= m_nodes.size())
			return m_pressCurve;
		const double rise = m_nodes.at(index + 1).value - m_nodes.at(index).value;
		if (rise == 0.0)
			return m_pressCurve;
		return engine::automationCurveAt(engine::automationBend(0.5, m_pressCurve) + (moved / rise));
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
		addNode(snapAcross(at.x), at.y);
		letGo();
	}

	void ModulatorGraph::letGo()
	{
		m_grabbed.reset();
		m_segment = false;
		m_rampFrom.reset();
		m_rampSymmetric = false;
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
		value = snapLevel(value);
		if (step >= m_levels.size() || m_levels.at(step) == value)
			return;
		m_levels.at(step) = value;
		m_changed.at(step) = true;
		showNodes();
		sendLevels();
	}

	void ModulatorGraph::resetLevels()
	{
		for (size_t step = 0; step < m_levels.size(); ++step)
		{
			if (m_levels.at(step) != 0.0)
				m_changed.at(step) = true;
			m_levels.at(step) = 0.0;
		}
		showNodes();
		sendLevels();
	}

	void ModulatorGraph::moveLevelsBy(double by)
	{
		// Shift-drag moves the steps from the levels the press found, so that one at 0 or 1 gets its difference back
		// when the drag returns. Snap to Grid holds the levels it moves to in twelfths as well (p. 1053).
		for (size_t step = 0; step < m_levels.size(); ++step)
		{
			const double value = snapLevel(std::clamp(m_pressLevels.at(step) + by, 0.0, 1.0));
			if (value == m_levels.at(step))
				continue;
			m_levels.at(step) = value;
			m_changed.at(step) = true;
		}
		showNodes();
		sendLevels();
	}

	void ModulatorGraph::rampTo(size_t fromStep, double fromLevel, size_t toStep, double toLevel)
	{
		const size_t low = std::min(fromStep, toStep);
		const size_t high = std::max(fromStep, toStep);
		const double lowLevel = fromStep <= toStep ? fromLevel : toLevel;
		const double highLevel = fromStep <= toStep ? toLevel : fromLevel;
		// The ramp's own levels, between the levels of its two ends.
		const auto ramped = [&](size_t step)
		{
			// Ramp and mouse on one step: it takes the mouse's level, which is both ends of the line then.
			const double part = high == low ? 1.0 : static_cast<double>(step - low) / static_cast<double>(high - low);
			return snapLevel(lowLevel + ((highLevel - lowLevel) * part));
		};
		// The steps that the ramp doesn't cross go back to the levels the press found.
		std::vector<double> values = m_pressLevels;
		if (m_rampSymmetric)
			for (size_t step = low; step <= high && step < values.size(); ++step)
			{
				const size_t mirrored = values.size() - 1 - step;
				values.at(mirrored) = ramped(step);
			}
		// The mirror is written first, so that the ramp's own levels win where the two cross.
		for (size_t step = low; step <= high && step < values.size(); ++step)
			values.at(step) = ramped(step);
		for (size_t step = 0; step < m_levels.size(); ++step)
		{
			if (values.at(step) == m_levels.at(step))
				continue;
			m_levels.at(step) = values.at(step);
			m_changed.at(step) = true;
		}
		showNodes();
		sendLevels();
	}

	void ModulatorGraph::sendLevels()
	{
		// Every level the press and its drag changed, each time: EngineBinding::sendStep keeps only the newer waiting
		// step of a gesture, so the levels that differ from the last step's alone would go missing (p. 1054).
		if (m_changed.size() != m_levels.size())
			return;
		Json parameters = Json::object();
		for (size_t step = 0; step < m_levels.size(); ++step)
			if (m_changed.at(step))
				parameters[stepKey(step)] = m_levels.at(step);
		if (parameters.empty())
			return;
		send({{"parameters", std::move(parameters)}});
	}

	void ModulatorGraph::moveNode(size_t index, double across, double value)
	{
		if (index >= m_nodes.size())
			return;
		engine::ModulatorNode& node = m_nodes.at(index);
		const double was = node.value;
		const double before = node.position;
		node.value = std::clamp(value, 0.0, 1.0);
		// The first and the last node stay at the ends of the cycle, their levels linked (p. 1055).
		if (index > 0 && index + 1 < m_nodes.size())
		{
			// A node keeps a gap to the ones beside it, which the engine needs to tell them apart; neighbours that
			// are closer than that leave it where it is.
			const double low = m_nodes.at(index - 1).position + g_nodeGap;
			const double high = m_nodes.at(index + 1).position - g_nodeGap;
			node.position = low > high ? before : std::clamp(across, low, high);
		}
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
