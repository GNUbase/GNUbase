// SPDX-License-Identifier: GPL-3.0-or-later
// The sampler panel's envelope editors (#1122, reference manual pp. 722-727): the pitch, filter and amp envelopes'
// nodes as dots in a graph of time and level, which a drag moves, a double-click on the curve adds and a double-click
// on a node takes away; the graph's context menu makes the sustain node. Each gesture is one sampler.envelope step.
#include "ui/samplerpanel.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Property.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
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
					showMessage("Edit envelope failed: " + result.error);
			},
			{{"nodes", nodes}, {"sustain", view.sustain}});
	}

	// Shows the envelope editors of the section headers' toggles that are on: a node per dot, at its time and level,
	// the sustain node with the class sustain and the one a drag moves with dragged (p. 726).
	void SamplerPanel::showEnvelopes()
	{
		const Rml::Element* root = m_root.get();
		Rml::ElementDocument* document = root == nullptr ? nullptr : root->GetOwnerDocument();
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
			while (graph->GetNumChildren() < static_cast<int>(view.nodes.size()))
			{
				Rml::ElementPtr node = document->CreateElement("div");
				node->SetClass("sampler-node", true);
				node->SetInnerRML(R"(<div class="sampler-node-stem"/><div class="sampler-node-dot" node=")" +
					std::to_string(graph->GetNumChildren()) + R"("/>)");
				graph->AppendChild(std::move(node));
			}
			for (int index = 0; index < graph->GetNumChildren(); ++index)
			{
				Rml::Element* node = graph->GetChild(index);
				const bool shown = index < static_cast<int>(view.nodes.size());
				setClass(node, "off", !shown);
				if (!shown)
					continue;
				const EnvelopeNode& values = view.nodes[static_cast<size_t>(index)];
				node->SetProperty(Rml::PropertyId::Left, percent(std::clamp(values.time / span, 0.0, 1.0)));
				setClass(node, "sustain", index == view.sustain);
				setClass(node, "dragged", envelope == m_envelope && index == m_node);
				Rml::Element* stem = node->GetChild(0);
				Rml::Element* dot = node->GetChild(1);
				stem->SetProperty(Rml::PropertyId::Top, percent(1.0 - values.level));
				dot->SetProperty(Rml::PropertyId::Top, percent(1.0 - values.level));
				dot->SetAttribute("time", decimals(values.time));
				dot->SetAttribute("level", decimals(values.level));
			}
		}
	}

	// The graph's time and level under the mouse.
	namespace
	{
		std::pair<double, double> mouseNode(Rml::Element& graph, const Rml::Event& event, double span)
		{
			const float width = graph.GetClientWidth();
			const float height = graph.GetClientHeight();
			const auto x = (event.GetParameter<float>("mouse_x", 0.0F) - graph.GetAbsoluteLeft());
			const auto y = (event.GetParameter<float>("mouse_y", 0.0F) - graph.GetAbsoluteTop());
			const double time = width > 0.0F ? std::clamp(static_cast<double>(x / width), 0.0, 1.0) * span : 0.0;
			const double level = height > 0.0F ? 1.0 - std::clamp(static_cast<double>(y / height), 0.0, 1.0) : 0.0;
			return {time, level};
		}
	}

	// Moves the node dragged to the mouse, in time not before the node before it and in level, as far as the envelope
	// lets it: all the nodes after it move by the same time (Fixed Mode off, p. 724), the amp envelope's first node
	// stays, and its attack, sustain and release nodes move as Attack, Decay, Sustain and Release do, with a stage of
	// at most ten seconds (p. 726).
	void SamplerPanel::dragNode(const Rml::Event& event)
	{
		Rml::Element* graph = find("sampler-envelope-plot-" + std::string(g_names.at(static_cast<size_t>(m_envelope))));
		EnvelopeView view = envelopeView(m_envelope);
		if (graph == nullptr || m_node < 0 || m_node >= static_cast<int>(view.nodes.size()))
			return;
		const bool amp = m_envelope == g_amp;
		const auto index = static_cast<size_t>(m_node);
		const auto [time, level] = mouseNode(*graph, event, m_nodeSpan);
		EnvelopeNode node = view.nodes[index];
		const bool fixed = amp && index < static_cast<size_t>(g_ampFixedNodes);
		if (index > 0)
			node.time = std::clamp(time, view.nodes[index - 1].time,
				std::min(g_maxTime, view.nodes[index - 1].time + (fixed ? g_maxAmpStage : g_maxTime)));
		if (!amp || index == 2)
			node.level = level; // the amp envelope's attack and release nodes keep their levels
		if (amp && index == 0)
			return;
		if (std::abs(node.time - view.nodes[index].time) <= 1e-9 &&
			std::abs(node.level - view.nodes[index].level) <= 1e-9)
			return;
		// The nodes after it follow by the same time, so that the amp envelope's stages keep their lengths too.
		const double delta = node.time - view.nodes[index].time;
		view.nodes[index] = node;
		for (size_t after = index + 1; after < view.nodes.size(); ++after)
		{
			double& later = view.nodes[after].time;
			later = std::max(later + delta, view.nodes[after - 1].time);
		}
		if (view.nodes.back().time > g_maxTime)
			return;
		sendEnvelope(m_envelope, view, m_gesture, "Move envelope node");
		showEnvelopes();
	}

	// The node that a right click in an envelope's graph is at, for its context menu's Set Sustain Node: the dot under
	// the mouse, else the node nearest in time.
	void SamplerPanel::pickNode(const Rml::Event& event, Rml::Element* target)
	{
		m_menuEnvelope = m_menuNode = -1;
		const Rml::Element* graph = withAttribute(target, "envelope-graph");
		if (graph == nullptr || graph->GetNumChildren() == 0)
			return;
		m_menuEnvelope = graph->GetAttribute<int>("envelope-graph", -1);
		if (m_menuEnvelope < 0 || m_menuEnvelope > g_amp)
		{
			m_menuEnvelope = -1;
			return;
		}
		if (const Rml::Element* dot = withAttribute(target, "node"); dot != nullptr)
		{
			m_menuNode = dot->GetAttribute<int>("node", -1);
			return;
		}
		const EnvelopeView view = envelopeView(m_menuEnvelope);
		const double time = mouseNode(*graph->GetChild(0), event, envelopeSpan(m_menuEnvelope, view)).first;
		double nearest = 0.0;
		for (size_t index = 0; index < view.nodes.size(); ++index)
			if (m_menuNode < 0 || std::abs(view.nodes[index].time - time) < nearest)
			{
				m_menuNode = static_cast<int>(index);
				nearest = std::abs(view.nodes[index].time - time);
			}
	}

	// Set Sustain Node in a graph's context menu (p. 725): the node picked by the right click becomes the sustain node.
	void SamplerPanel::setSustainNode()
	{
		if (m_menuEnvelope < 0 || m_menuNode < 0)
			return;
		EnvelopeView view = envelopeView(m_menuEnvelope);
		if (m_menuNode >= static_cast<int>(view.nodes.size()) || view.sustain == m_menuNode)
			return;
		view.sustain = m_menuNode;
		sendEnvelope(m_menuEnvelope, view, --m_gesture, "Set sustain node");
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
		const int envelope = graph->GetAttribute<int>("envelope-graph", -1);
		if (envelope < 0 || envelope > g_amp)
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
			description = "Delete envelope node";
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
			description = "Add envelope node";
		}
		sendEnvelope(envelope, view, --m_gesture, description);
		showEnvelopes();
		return true;
	}
}
