// SPDX-License-Identifier: GPL-3.0-or-later
// The sampler panel's envelope editors (#1122, reference manual pp. 722-727): the pitch, filter and amp envelopes'
// nodes as dots in a graph of time and level. A click selects a node (Shift adds, a rectangle or Ctrl/Cmd-A select
// several, the arrow keys step), a drag moves the selected nodes, a double-click on the curve adds a node and one on a
// node takes it away, Delete takes the selected ones away, the Time and Level fields set the focused node's, Fixed Mode
// decides whether the nodes after a moved or deleted one follow, and the graph's context menu copies, pastes,
// replaces, duplicates, flips and makes the sustain node. Each gesture is one sampler.envelope step.
#include "ui/samplerpanel.h"

#include "ui/widgetutils.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/Property.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <iterator>
#include <set>
#include <sstream>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr std::array<const char*, 3> g_names = {"pitch", "filter", "amp"};
		constexpr int g_amp = 2;
		constexpr int g_maxNodes = 512;
		constexpr double g_maxTime = 100.0;    // seconds, sampler.envelope's limit
		constexpr double g_maxAmpStage = 10.0; // seconds an attack, decay or release can last

		// The amp envelope's first four nodes are its attack, sustain and release nodes (p. 726).
		constexpr int g_ampFixedNodes = 4;

		void setClass(Rml::Element* element, const char* name, bool set)
		{
			if (element != nullptr && element->IsClassSet(name) != set)
				element->SetClass(name, set);
		}

		Rml::Property percent(double value)
		{
			return {static_cast<float>(value * 100.0), Rml::Unit::PERCENT};
		}

		Rml::Element* withAttribute(Rml::Element* element, const char* name)
		{
			for (; element != nullptr; element = element->GetParentNode())
				if (element->HasAttribute(name))
					return element;
			return nullptr;
		}

		// The graph's time and level at a point of the window.
		std::pair<double, double> pointIn(Rml::Element& plot, float mouseX, float mouseY, double span)
		{
			const float width = plot.GetClientWidth();
			const float height = plot.GetClientHeight();
			const auto x = mouseX - plot.GetAbsoluteLeft();
			const auto y = mouseY - plot.GetAbsoluteTop();
			const double time = width > 0.0F ? std::clamp(static_cast<double>(x / width), 0.0, 1.0) * span : 0.0;
			const double level = height > 0.0F ? 1.0 - std::clamp(static_cast<double>(y / height), 0.0, 1.0) : 0.0;
			return {time, level};
		}

		std::pair<double, double> mouseNode(Rml::Element& plot, const Rml::Event& event, double span)
		{
			return pointIn(
				plot, event.GetParameter<float>("mouse_x", 0.0F), event.GetParameter<float>("mouse_y", 0.0F), span);
		}

		// The graph an element is in, as the index of its envelope, or -1.
		int envelopeOf(Rml::Element* element)
		{
			const Rml::Element* graph = withAttribute(element, "envelope-graph");
			const int envelope = graph == nullptr ? -1 : graph->GetAttribute<int>("envelope-graph", -1);
			return envelope >= 0 && envelope <= g_amp ? envelope : -1;
		}

		std::string decimals(double value)
		{
			std::ostringstream text;
			text << std::fixed << std::setprecision(4) << value;
			return text.str();
		}
	}

	// A node parameter of an envelope: offset 0 is the node count, 1 the sustain node, then each node's time and level
	// (processor.list's "<Pitch|Filter|Amp> envelope node count" and the ids after it), what the panel shows while its
	// own step is on its way.
	double SamplerPanel::nodeValue(int envelope, int offset, double fallback) const
	{
		const uint32_t id = m_envelopeBase.at(static_cast<size_t>(envelope)) + static_cast<uint32_t>(offset);
		if (m_envelopeBase.at(static_cast<size_t>(envelope)) == 0)
			return fallback;
		if (const Json* shown = m_channel.is_object() ? m_binding.shown(stepKey(id), m_read) : nullptr)
			return shown->get<double>();
		const auto set = m_values.find(id);
		return set != m_values.end() ? set->second : fallback;
	}

	std::string SamplerPanel::envelopeKey(int envelope) const
	{
		return m_stepOwner + "channel " + m_channel.value("id", Json()).dump() + " envelope " +
			g_names.at(static_cast<size_t>(envelope));
	}

	SamplerPanel::EnvelopeView SamplerPanel::envelopeView(int envelope) const
	{
		EnvelopeView view;
		if (const Json* shown = m_channel.is_object() ? m_binding.shown(envelopeKey(envelope), m_read) : nullptr;
			shown != nullptr && shown->is_object())
		{
			for (const Json& node : shown->at("nodes"))
				view.nodes.push_back({node.at("time").get<double>(), node.at("level").get<double>()});
			view.sustain = shown->at("sustain").get<int>();
			return view;
		}
		const bool amp = envelope == g_amp;
		const int count = std::clamp(static_cast<int>(std::lround(nodeValue(envelope, 0, amp ? 4.0 : 2.0))),
			amp ? g_ampFixedNodes : 1, g_maxNodes);
		view.sustain = std::clamp(static_cast<int>(std::lround(nodeValue(envelope, 1, amp ? 2.0 : 1.0))), 0, count - 1);
		double last = 0.0;
		if (amp)
		{
			const double attack = value("Attack") / 1000.0;
			const double decay = value("Decay") / 1000.0;
			const double release = value("Release") / 1000.0;
			view.nodes = {{0.0, 0.0}, {attack, 1.0}, {attack + decay, std::clamp(value("Sustain") / 100.0, 0.0, 1.0)},
				{attack + decay + release, 0.0}};
			last = view.nodes.back().time;
		}
		for (int node = static_cast<int>(view.nodes.size()); node < count; ++node)
		{
			last = std::max(last, std::clamp(nodeValue(envelope, 2 + (2 * node), 0.0), 0.0, g_maxTime));
			view.nodes.push_back(
				{last, std::clamp(nodeValue(envelope, 3 + (2 * node), node == 0 ? 0.0 : 1.0), 0.0, 1.0)});
		}
		return view;
	}

	// The seconds the graph shows: the last node's time and a quarter more, at least one second, and the same while a
	// drag moves a node of it.
	double SamplerPanel::envelopeSpan(int envelope, const EnvelopeView& view) const
	{
		if (m_node >= 0 && m_envelope == envelope)
			return m_nodeSpan;
		return std::max(1.0, view.nodes.empty() ? 0.0 : view.nodes.back().time * 1.25);
	}

	void SamplerPanel::sendEnvelope(int envelope, const EnvelopeView& view, int gesture, const std::string& description)
	{
		if (!m_channel.is_object())
			return;
		Json nodes = Json::array();
		for (const EnvelopeNode& node : view.nodes)
			nodes.push_back({{"time", node.time}, {"level", node.level}});
		const Json command = {{"command", "sampler.envelope"},
			{"parameters",
				{{"track", m_track}, {"envelope", g_names.at(static_cast<size_t>(envelope))}, {"nodes", nodes},
					{"sustain", view.sustain}}}};
		m_binding.sendStep(gesture, envelopeKey(envelope), description, Json::array({command}),
			[this, alive = std::weak_ptr<bool>(m_alive), track = m_track](const engine::Result& result)
			{
				if (!alive.expired() && track == m_track && !result.ok())
					showError("sampler.editEnvelopeFailed", result.error);
			},
			{{"nodes", nodes}, {"sustain", view.sustain}});
	}

	// Shows the envelope editors of the section headers' toggles that are on: a node per dot, at its time and level,
	// the sustain node with the class sustain, the nodes selected with selected and the focused one with focused, the
	// one a drag moves with dragged, the rectangle that a drag in the graph draws and the focused node's Time and
	// Level in the fields above it (pp. 725-726). The plot's last child is the rectangle, the others are the nodes.
	void SamplerPanel::showEnvelopes()
	{
		const Rml::Element* root = m_root.get();
		Rml::ElementDocument* document = root == nullptr ? nullptr : root->GetOwnerDocument();
		const bool showing = m_showing;
		m_showing = true; // the fields' new values aren't changes
		for (int envelope = 0; envelope < 3; ++envelope)
		{
			const std::string name = g_names.at(static_cast<size_t>(envelope));
			Rml::Element* block = find("sampler-envelope-" + name);
			Rml::Element* graph = find("sampler-envelope-plot-" + name);
			const Rml::Element* toggle = find("sampler-envelope-toggle-" + name);
			if (block == nullptr || graph == nullptr || document == nullptr)
				continue;
			const bool open = m_track != 0 && toggle != nullptr && toggle->HasAttribute("checked");
			setClass(block, "off", !open);
			if (!open)
				continue;
			const EnvelopeView view = envelopeView(envelope);
			const double span = envelopeSpan(envelope, view);
			const auto count = static_cast<int>(view.nodes.size());
			std::set<int>& chosen = m_nodeSelection.at(static_cast<size_t>(envelope));
			chosen.erase(chosen.lower_bound(count), chosen.end());
			int& focus = m_nodeFocus.at(static_cast<size_t>(envelope));
			focus = focus < count ? focus : -1;
			Rml::Element* rectangle = graph->GetLastChild();
			const int shown = graph->GetNumChildren() - 1;
			for (int added = shown; added < count; ++added)
			{
				Rml::ElementPtr node = document->CreateElement("div");
				node->SetClass("sampler-node", true);
				node->SetInnerRML(R"(<div class="sampler-node-stem"/><div class="sampler-node-dot" node=")" +
					std::to_string(added) + R"("/>)");
				graph->InsertBefore(std::move(node), rectangle);
			}
			for (int index = 0; index < graph->GetNumChildren() - 1; ++index)
			{
				Rml::Element* node = graph->GetChild(index);
				const bool visible = index < count;
				setClass(node, "off", !visible);
				if (!visible)
				{
					for (const char* gone : {"sustain", "selected", "focused", "dragged"})
						setClass(node, gone, false);
					continue;
				}
				const EnvelopeNode& values = view.nodes[static_cast<size_t>(index)];
				node->SetProperty(Rml::PropertyId::Left, percent(std::clamp(values.time / span, 0.0, 1.0)));
				setClass(node, "sustain", index == view.sustain);
				setClass(node, "selected", chosen.count(index) != 0);
				setClass(node, "focused", index == focus);
				setClass(node, "dragged", envelope == m_envelope && index == m_node);
				Rml::Element* stem = node->GetChild(0);
				Rml::Element* dot = node->GetChild(1);
				stem->SetProperty(Rml::PropertyId::Top, percent(1.0 - values.level));
				dot->SetProperty(Rml::PropertyId::Top, percent(1.0 - values.level));
				dot->SetAttribute("time", decimals(values.time));
				dot->SetAttribute("level", decimals(values.level));
			}
			const bool drawn = m_rectangle && envelope == m_envelope;
			setClass(rectangle, "off", !drawn);
			if (drawn)
			{
				const double left = std::min(m_rectangleFrom.first, m_rectangleTo.first);
				const double top = 1.0 - std::max(m_rectangleFrom.second, m_rectangleTo.second);
				rectangle->SetProperty(Rml::PropertyId::Left, percent(left / span));
				rectangle->SetProperty(Rml::PropertyId::Top, percent(top));
				rectangle->SetProperty(
					Rml::PropertyId::Width, percent(std::abs(m_rectangleFrom.first - m_rectangleTo.first) / span));
				rectangle->SetProperty(
					Rml::PropertyId::Height, percent(std::abs(m_rectangleFrom.second - m_rectangleTo.second)));
			}
			EnvelopeNode focused = focus >= 0 ? view.nodes[static_cast<size_t>(focus)] : EnvelopeNode{};
			if (focus > 0)
				focused.time -=
					view.nodes[static_cast<size_t>(focus - 1)].time; // the time from the node before (p. 727)
			for (const auto& [id, shownValue] : {std::pair<const char*, double>{"time", focused.time},
					 std::pair<const char*, double>{"level", focused.level * 100.0}})
				if (Rml::Element* field = find(std::string("sampler-envelope-") + id + "-" + name); field != nullptr &&
					std::abs(widgets::number(*field, "value", static_cast<float>(shownValue) + 1.0F) - shownValue) >
						1e-4)
					field->SetAttribute("value", widgets::format(static_cast<float>(shownValue)));
		}
		m_showing = showing;
	}

	// The nodes selected in an envelope, the focused one among them.
	void SamplerPanel::selectNodes(int envelope, std::set<int> nodes, int focus)
	{
		m_nodeSelection.at(static_cast<size_t>(envelope)) = std::move(nodes);
		m_nodeFocus.at(static_cast<size_t>(envelope)) = focus;
		showEnvelopes();
	}

	// Moves the nodes selected in an envelope by a time and a level, as far as the envelope lets them: no node moves
	// before the one before it, the first node stays, the amp envelope's attack, sustain and release nodes keep
	// their levels and their stages last at most ten seconds, and no node goes past the longest time (pp. 724, 726).
	// With Fixed Mode off the nodes after the first moved one follow it in time; no node before `from` moves in time.
	// Returns whether anything changed.
	bool SamplerPanel::moveNodes(EnvelopeView& view, int envelope, double time, double level, int from) const
	{
		const bool amp = envelope == g_amp;
		const std::set<int>& chosen = m_nodeSelection.at(static_cast<size_t>(envelope));
		auto& nodes = view.nodes;
		const auto count = static_cast<int>(nodes.size());
		int first = count;
		for (const int index : chosen)
			if (index > 0 && index < count)
				first = std::min(first, index);
		const bool fixed = m_fixed.at(static_cast<size_t>(envelope));
		std::vector<bool> moves(nodes.size(), false);
		for (int index = 1; index < count; ++index)
			moves[static_cast<size_t>(index)] = index >= from && (fixed ? chosen.count(index) != 0 : index >= first);
		// The times that all the moved nodes can move by, from what lies before and after each run of them.
		double low = -g_maxTime;
		double high = g_maxTime;
		for (int index = 1; index < count; ++index)
		{
			const auto now = static_cast<size_t>(index);
			const double gap = nodes[now].time - nodes[now - 1].time;
			const double limit = amp && index < g_ampFixedNodes ? g_maxAmpStage : g_maxTime;
			if (moves[now] && !moves[now - 1])
			{
				low = std::max(low, -gap);
				high = std::min(high, limit - gap);
			}
			else if (!moves[now] && moves[now - 1])
			{
				low = std::max(low, gap - limit);
				high = std::min(high, gap);
			}
			if (moves[now])
				high = std::min(high, g_maxTime - nodes[now].time);
		}
		bool changed = false;
		const double by = low <= high ? std::clamp(time, low, high) : 0.0;
		for (size_t index = 1; index < nodes.size(); ++index)
			if (moves[index] && std::abs(by) > 1e-9)
			{
				nodes[index].time += by;
				changed = true;
			}
		for (const int index : chosen)
		{
			if (index < 0 || index >= count || (amp && index != 2 && index < g_ampFixedNodes))
				continue;
			EnvelopeNode& node = nodes[static_cast<size_t>(index)];
			const double moved = std::clamp(node.level + level, 0.0, 1.0);
			changed = changed || std::abs(moved - node.level) > 1e-9;
			node.level = moved;
		}
		return changed;
	}

	// Moves the nodes selected to where the mouse takes the one dragged (Fixed Mode, p. 724).
	void SamplerPanel::dragNode(const Rml::Event& event)
	{
		Rml::Element* graph = find("sampler-envelope-plot-" + std::string(g_names.at(static_cast<size_t>(m_envelope))));
		EnvelopeView view = envelopeView(m_envelope);
		if (graph == nullptr || m_node < 0 || m_node >= static_cast<int>(view.nodes.size()))
			return;
		const auto [time, level] = mouseNode(*graph, event, m_nodeSpan);
		const EnvelopeNode dragged = view.nodes[static_cast<size_t>(m_node)];
		if (!moveNodes(view, m_envelope, time - dragged.time, level - dragged.level))
			return;
		sendEnvelope(m_envelope, view, m_gesture, m_strings.text("undo.moveEnvelopeNode"));
		showEnvelopes();
	}

	// The press of the left button in a graph gives it the keyboard focus and selects the node under it: Shift adds
	// it, else it is the only one selected unless it is one of several that a drag then moves together; a click on
	// one of several leaves it alone, and a press on the curve selects nothing (p. 726).
	void SamplerPanel::pressNode(const Rml::Event& event, Rml::Element* target, bool click)
	{
		const int envelope = envelopeOf(target);
		if (envelope < 0)
			return;
		if (Rml::Element* graph = withAttribute(target, "envelope-graph"); graph != nullptr && !click)
			graph->Focus();
		const bool shift = event.GetParameter("shift_key", 0) != 0;
		std::set<int> nodes = m_nodeSelection.at(static_cast<size_t>(envelope));
		if (const Rml::Element* dot = withAttribute(target, "node"); dot != nullptr)
		{
			const int index = dot->GetAttribute<int>("node", -1);
			if (shift)
				nodes.insert(index);
			else if (click || nodes.count(index) == 0)
				nodes = {index};
			selectNodes(envelope, nodes, index);
		}
		else if (!shift && !click && !nodes.empty())
		{
			selectNodes(envelope, {}, -1);
		}
	}

	void SamplerPanel::beginRectangle(Rml::Element& plot)
	{
		m_envelope = std::clamp(plot.GetParentNode()->GetAttribute<int>("envelope-graph", 0), 0, g_amp);
		m_node = -1;
		m_nodeSpan = envelopeSpan(m_envelope, envelopeView(m_envelope));
		m_rectangleFrom = m_rectangleTo = pointIn(plot, m_pressX, m_pressY, m_nodeSpan);
		m_rectangleBase = m_nodeSelection.at(static_cast<size_t>(m_envelope));
		m_rectangle = true;
		showEnvelopes();
	}

	// A drag that began on the curve draws a rectangle, which selects the nodes in it, and those selected before with
	// Shift (p. 726).
	void SamplerPanel::dragRectangle(const Rml::Event& event)
	{
		const std::string name = g_names.at(static_cast<size_t>(m_envelope));
		Rml::Element* plot = find("sampler-envelope-plot-" + name);
		if (plot == nullptr)
			return;
		m_rectangleTo = mouseNode(*plot, event, m_nodeSpan);
		const EnvelopeView view = envelopeView(m_envelope);
		const auto [first, second] = std::minmax(m_rectangleFrom.first, m_rectangleTo.first);
		const auto [lower, upper] = std::minmax(m_rectangleFrom.second, m_rectangleTo.second);
		std::set<int> nodes = m_rectangleBase;
		for (size_t index = 0; index < view.nodes.size(); ++index)
		{
			const EnvelopeNode& node = view.nodes[index];
			if (node.time >= first && node.time <= second && node.level >= lower && node.level <= upper)
				nodes.insert(static_cast<int>(index));
		}
		selectNodes(m_envelope, nodes, nodes.empty() ? -1 : *nodes.begin());
	}

	// The keys of a focused graph (pp. 726-727): Ctrl/Cmd-A selects every node, the arrow keys the next or the
	// previous one, Delete and Backspace take the selected ones away. Returns whether it used the key.
	bool SamplerPanel::envelopeKeyDown(const Rml::Event& event, Rml::Element* target)
	{
		const int envelope = envelopeOf(target);
		if (envelope < 0 || m_track == 0)
			return false;
		const auto key = static_cast<Rml::Input::KeyIdentifier>(event.GetParameter<int>("key_identifier", 0));
		const bool command = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		const auto count = static_cast<int>(envelopeView(envelope).nodes.size());
		const int focus = m_nodeFocus.at(static_cast<size_t>(envelope));
		if (command && key == Rml::Input::KI_A)
		{
			std::set<int> all;
			for (int index = 0; index < count; ++index)
				all.insert(index);
			selectNodes(envelope, all, focus >= 0 ? focus : 0);
		}
		else if ((key == Rml::Input::KI_LEFT || key == Rml::Input::KI_RIGHT) && !command)
		{
			const int next = std::clamp(focus < 0 ? 0 : focus + (key == Rml::Input::KI_RIGHT ? 1 : -1), 0, count - 1);
			selectNodes(envelope, {next}, next);
		}
		else if (key == Rml::Input::KI_DELETE || key == Rml::Input::KI_BACK)
		{
			menuAction(envelope, "delete");
		}
		else
		{
			return false;
		}
		return true;
	}

	// The node that a right click in an envelope's graph is at, for its context menu: the dot under the mouse (which
	// is selected unless it is one of several), else the node nearest in time; and the time under the mouse, where
	// Paste puts nodes.
	void SamplerPanel::pickNode(const Rml::Event& event, Rml::Element* target)
	{
		m_menuEnvelope = m_menuNode = -1;
		const Rml::Element* graph = withAttribute(target, "envelope-graph");
		if (graph == nullptr || graph->GetNumChildren() == 0)
			return;
		m_menuEnvelope = envelopeOf(target);
		if (m_menuEnvelope < 0)
			return;
		const EnvelopeView view = envelopeView(m_menuEnvelope);
		m_menuTime = mouseNode(*graph->GetChild(0), event, envelopeSpan(m_menuEnvelope, view)).first;
		if (const Rml::Element* dot = withAttribute(target, "node"); dot != nullptr)
		{
			m_menuNode = dot->GetAttribute<int>("node", -1);
			if (m_nodeSelection.at(static_cast<size_t>(m_menuEnvelope)).count(m_menuNode) == 0)
				selectNodes(m_menuEnvelope, {m_menuNode}, m_menuNode);
			return;
		}
		double nearest = 0.0;
		for (size_t index = 0; index < view.nodes.size(); ++index)
			if (m_menuNode < 0 || std::abs(view.nodes[index].time - m_menuTime) < nearest)
			{
				m_menuNode = static_cast<int>(index);
				nearest = std::abs(view.nodes[index].time - m_menuTime);
			}
	}

	// Puts nodes (times from the notes' start, in order) into an envelope: how says whether the nodes after the first
	// one's time move later by the length of them, or those they cover go, or neither. The nodes of the envelope's
	// fixed start stay in front. Returns the indices of the new nodes, none (and the view as it was) if there is no
	// room or time for them.
	std::vector<int> SamplerPanel::insertNodes(
		EnvelopeView& view, int envelope, std::vector<EnvelopeNode> added, Insert how)
	{
		const auto kept = static_cast<size_t>(envelope == g_amp ? g_ampFixedNodes : 1);
		if (added.empty() || view.nodes.size() < kept)
			return {};
		const double lift = std::max(0.0, view.nodes[kept - 1].time - added.front().time);
		for (EnvelopeNode& node : added)
			node.time += lift;
		const double from = added.front().time;
		const double length = added.back().time - from;
		struct Placed
		{
			EnvelopeNode node;
			int origin; // the node's index before, -1 for a new one
		};
		std::vector<Placed> placed;
		for (size_t index = 0; index < view.nodes.size(); ++index)
		{
			EnvelopeNode node = view.nodes[index];
			if (index >= kept && how == Insert::Replace && static_cast<int>(index) != view.sustain &&
				node.time >= from && node.time <= from + length)
				continue;
			if (index >= kept && how == Insert::Shift && node.time >= from)
				node.time += length;
			placed.push_back({node, static_cast<int>(index)});
		}
		for (const EnvelopeNode& node : added)
			placed.push_back({node, -1});
		if (static_cast<int>(placed.size()) > g_maxNodes ||
			std::any_of(placed.begin(), placed.end(), [](const Placed& each) { return each.node.time > g_maxTime; }))
			return {};
		std::stable_sort(placed.begin(), placed.end(),
			[](const Placed& left, const Placed& right) { return left.node.time < right.node.time; });
		std::vector<int> fresh;
		const int sustain = view.sustain;
		view.nodes.clear();
		for (size_t index = 0; index < placed.size(); ++index)
		{
			view.nodes.push_back(placed[index].node);
			if (placed[index].origin < 0)
				fresh.push_back(static_cast<int>(index));
			else if (placed[index].origin == sustain)
				view.sustain = static_cast<int>(index);
		}
		return fresh;
	}

	// An item of the graphs' context menu, or Delete (p. 725-727), on the nodes selected: Copy takes them into the
	// clipboard, Paste puts them at the mouse, Replace in place of the selected ones, Duplicate after them, Invert
	// Levels flips their levels and Reverse Times their times around the middle of the selection, Set Sustain Node
	// makes the node the right click was at the sustain node, and Delete takes the selected ones away. The nodes of the
	// envelope's fixed start and the sustain node stay (p. 726).
	void SamplerPanel::menuAction(int envelope, const std::string& action)
	{
		if (envelope < 0 || envelope > g_amp || m_track == 0)
			return;
		const bool amp = envelope == g_amp;
		const auto kept = amp ? g_ampFixedNodes : 1;
		const bool fixed = m_fixed.at(static_cast<size_t>(envelope));
		EnvelopeView view = envelopeView(envelope);
		auto& nodes = view.nodes;
		std::vector<int> chosen;
		for (const int index : m_nodeSelection.at(static_cast<size_t>(envelope)))
			if (index >= 0 && index < static_cast<int>(nodes.size()))
				chosen.push_back(index);
		const auto movable = [&](int index) { return index >= kept && index != view.sustain; };
		std::string description;
		std::vector<int> selected;
		if (action == "sustain")
		{
			if (envelope != m_menuEnvelope || m_menuNode < 0 || m_menuNode >= static_cast<int>(nodes.size()) ||
				view.sustain == m_menuNode)
				return;
			view.sustain = m_menuNode;
			sendEnvelope(envelope, view, --m_gesture, "Set sustain node");
			showEnvelopes();
			return;
		}
		if (action == "copy")
		{
			if (chosen.empty())
				return;
			m_clipboard.clear();
			for (const int index : chosen)
			{
				const EnvelopeNode& node = nodes[static_cast<size_t>(index)];
				m_clipboard.push_back({node.time - nodes[static_cast<size_t>(chosen.front())].time, node.level});
			}
			return;
		}
		// What pasting, replacing and duplicating put in: the clipboard, or the selected nodes, from a time on.
		const auto copies = [&](const std::vector<EnvelopeNode>& source, double from)
		{
			std::vector<EnvelopeNode> result = source;
			for (EnvelopeNode& node : result)
				node.time += from;
			return result;
		};
		const Insert how = fixed ? Insert::Replace : Insert::Shift;
		if (action == "paste" || action == "replace" || action == "duplicate")
		{
			std::vector<EnvelopeNode> source = m_clipboard;
			double from = m_menuTime;
			Insert mode = how;
			if (action != "paste" && chosen.empty())
				return;
			if (action == "duplicate")
			{
				source.clear();
				for (const int index : chosen)
					source.push_back(
						{nodes[static_cast<size_t>(index)].time - nodes[static_cast<size_t>(chosen.front())].time,
							nodes[static_cast<size_t>(index)].level});
				const double length = source.back().time;
				from = nodes[static_cast<size_t>(chosen.back())].time + std::max(length, 0.1);
			}
			else if (action == "replace")
			{
				// The clipboard's nodes are stretched or compressed to the time range of the selection (p. 727).
				from = nodes[static_cast<size_t>(chosen.front())].time;
				const double range = nodes[static_cast<size_t>(chosen.back())].time - from;
				if (source.empty())
					return;
				if (const double length = source.back().time; range > 1e-9 && length > 1e-9)
					for (EnvelopeNode& node : source)
						node.time *= range / length;
				mode = Insert::Plain;
				for (auto at = chosen.rbegin(); at != chosen.rend(); ++at)
					if (movable(*at))
					{
						nodes.erase(nodes.begin() + *at);
						if (view.sustain > *at)
							--view.sustain;
					}
			}
			if (source.empty())
				return;
			selected = insertNodes(view, envelope, copies(source, from), mode);
			if (selected.empty())
			{
				showMessage(m_strings.text("sampler.noRoom"));
				return;
			}
			description = m_strings.text("undo.duplicateEnvelopeNodes");
			if (action != "duplicate")
				description =
					m_strings.text(action == "paste" ? "undo.pasteEnvelopeNodes" : "undo.replaceEnvelopeNodes");
		}
		else if (action == "invert")
		{
			std::vector<int> levels;
			for (const int index : chosen)
				if (!amp || index == 2 || index >= kept)
					levels.push_back(index);
			if (levels.empty())
				return;
			double lowest = 1.0;
			double highest = 0.0;
			for (const int index : levels)
			{
				lowest = std::min(lowest, nodes[static_cast<size_t>(index)].level);
				highest = std::max(highest, nodes[static_cast<size_t>(index)].level);
			}
			for (const int index : levels)
				nodes[static_cast<size_t>(index)].level = lowest + highest - nodes[static_cast<size_t>(index)].level;
			selected = chosen;
			description = m_strings.text("undo.invertEnvelopeLevels");
		}
		else if (action == "reverse")
		{
			std::vector<int> times;
			std::copy_if(chosen.begin(), chosen.end(), std::back_inserter(times), movable);
			if (times.size() < 2)
				return;
			const double sum =
				nodes[static_cast<size_t>(times.front())].time + nodes[static_cast<size_t>(times.back())].time;
			const std::vector<EnvelopeNode> before = nodes;
			for (size_t at = 0; at < times.size(); ++at)
			{
				EnvelopeNode node = before[static_cast<size_t>(times[times.size() - 1 - at])];
				node.time = sum - node.time;
				nodes[static_cast<size_t>(times[at])] = node;
			}
			const bool ordered = std::is_sorted(nodes.begin(), nodes.end(),
				[](const EnvelopeNode& left, const EnvelopeNode& right) { return left.time < right.time; });
			if (!ordered)
			{
				showMessage(m_strings.text("sampler.nodesChangePlaces"));
				return;
			}
			selected = chosen;
			description = m_strings.text("undo.reverseEnvelopeTimes");
		}
		else if (action == "delete")
		{
			std::vector<int> gone;
			std::copy_if(chosen.begin(), chosen.end(), std::back_inserter(gone), movable);
			if (gone.empty())
				return;
			// Fixed Mode off: the nodes after take the place of those that went.
			std::vector<EnvelopeNode> left;
			double closed = 0.0;
			int sustain = view.sustain;
			for (size_t index = 0; index < nodes.size(); ++index)
			{
				if (std::binary_search(gone.begin(), gone.end(), static_cast<int>(index)))
				{
					closed += nodes[index].time - nodes[index - 1].time;
					if (static_cast<int>(index) < view.sustain)
						--sustain;
					continue;
				}
				left.push_back({nodes[index].time - (fixed ? 0.0 : closed), nodes[index].level});
			}
			nodes = left;
			view.sustain = sustain;
			description = m_strings.text("undo.deleteEnvelopeNodes");
		}
		else
		{
			return;
		}
		m_nodeSelection.at(static_cast<size_t>(envelope)) = std::set<int>(selected.begin(), selected.end());
		m_nodeFocus.at(static_cast<size_t>(envelope)) = selected.empty() ? -1 : selected.front();
		sendEnvelope(envelope, view, --m_gesture, description);
		showEnvelopes();
	}

	// The Time (seconds, from the node before) or Level (percent) field of an envelope: the focused node gets the
	// value. The nodes after it in time follow it (the selected ones with Fixed Mode on, all with it off), so the
	// time from the node before is what was typed; Level moves the selected nodes by the same amount (pp. 725, 727).
	void SamplerPanel::changeNodeField(int envelope, bool time, double value, int gesture)
	{
		const int focus = m_nodeFocus.at(static_cast<size_t>(envelope));
		EnvelopeView view = envelopeView(envelope);
		if (focus >= 0 && focus < static_cast<int>(view.nodes.size()))
		{
			m_nodeSelection.at(static_cast<size_t>(envelope)).insert(focus);
			const EnvelopeNode node = view.nodes[static_cast<size_t>(focus)];
			const double before = focus > 0 ? view.nodes[static_cast<size_t>(focus - 1)].time : 0.0;
			if (time ? moveNodes(view, envelope, value - (node.time - before), 0.0, focus)
					 : moveNodes(view, envelope, 0.0, (value / 100.0) - node.level))
				sendEnvelope(envelope, view, gesture,
					m_strings.text(time ? "undo.changeEnvelopeNodeTime" : "undo.changeEnvelopeNodeLevel"));
		}
		showEnvelopes();
	}

	// A double-click in an envelope's graph: on a node it takes the node away, elsewhere it adds a node there
	// (pp. 726-727). Returns whether the double-click was in a graph.
	bool SamplerPanel::doubleClickEnvelope(const Rml::Event& event, Rml::Element* target)
	{
		const Rml::Element* graph = withAttribute(target, "envelope-graph");
		if (graph == nullptr || graph->GetNumChildren() == 0)
			return false;
		Rml::Element* plot = graph->GetChild(0);
		const int envelope = envelopeOf(target);
		if (envelope < 0)
			return true;
		const bool amp = envelope == g_amp;
		EnvelopeView view = envelopeView(envelope);
		std::string description;
		if (const Rml::Element* dot = withAttribute(target, "node"); dot != nullptr)
		{
			const int index = dot->GetAttribute<int>("node", -1);
			// The first node, the amp envelope's attack, sustain and release nodes and the sustain node stay (pp.
			// 726-727).
			if (index < (amp ? g_ampFixedNodes : 1) || index >= static_cast<int>(view.nodes.size()) ||
				index == view.sustain)
				return true;
			view.nodes.erase(view.nodes.begin() + index);
			if (view.sustain > index)
				--view.sustain;
			description = m_strings.text("undo.deleteEnvelopeNode");
		}
		else
		{
			if (static_cast<int>(view.nodes.size()) >= g_maxNodes)
				return true;
			const auto [time, level] = mouseNode(*plot, event, envelopeSpan(envelope, view));
			const auto after = std::find_if(view.nodes.begin(), view.nodes.end(),
				[time = time](const EnvelopeNode& node) { return node.time > time; });
			const auto index = static_cast<int>(after - view.nodes.begin());
			if (amp && index < g_ampFixedNodes)
				return true; // the first four nodes are the attack, sustain and release (p. 726)
			view.nodes.insert(after, {time, level});
			if (index <= view.sustain)
				++view.sustain;
			description = m_strings.text("undo.addEnvelopeNode");
		}
		selectNodes(envelope, {}, -1); // the indices of the nodes after it change
		sendEnvelope(envelope, view, --m_gesture, description);
		showEnvelopes();
		return true;
	}
}
