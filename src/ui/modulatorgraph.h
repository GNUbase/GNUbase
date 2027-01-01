// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/modulation.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Element.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace gnubase::ui
{
	class Curve;
	struct CurvePoint;
	class RmlUi;

	// <modulator-graph>: what a modulator plays over one cycle of its speed, drawn as its waveform display shows it
	// (reference manual pp. 1053-1056, docs/features/modulators.md): the values modulator.list's waveform has, as a
	// curve, with a node for each step of a Step Modulator and for each of a Shaper's envelope nodes. A Step
	// Modulator's levels and a Shaper's envelope are edited here: a press sets a step's level or takes a node, a drag
	// moves it, and what changes goes to the change the graph was given as the parameters of modulator.set, one
	// gesture for a press and its drag, which goes from the levels it found. The modifiers are the manual's: for a
	// step, Ctrl/Cmd-click resets it to 0 and Shift-Ctrl/Cmd-click resets all of them, Shift-drag moves all of them by
	// as much, and Alt-drag draws a ramp over the steps it crosses, or a symmetric one that comes back at the other
	// end of the sequence with Shift held as well; for a shaper, a double click adds a node, or on a node deletes it,
	// Shift makes a drag finer, Ctrl/Cmd keeps it to the time axis and Alt to the level axis, a drag between two nodes
	// bends their segment, and Ctrl/Cmd-click on the segment makes it straight again. A Step Modulator's steps are
	// drawn with the ramps that Slope and Slope Amount give them (p. 1053). Its steps and a Shaper's envelope are drawn
	// without the phase the engine plays them with, so that the nodes and the steps are where the curve is, and a drag
	// shows before the engine answers.
	class ModulatorGraph final : public Rml::Element
	{
	public:
		// What the graph changes, what modulator.set takes besides the modulator, with the gesture it belongs to.
		using Change = std::function<void(const engine::Json& parameters, int gesture)>;

		explicit ModulatorGraph(const Rml::String& tag);
		~ModulatorGraph() override;
		ModulatorGraph(const ModulatorGraph&) = delete;
		ModulatorGraph& operator=(const ModulatorGraph&) = delete;
		ModulatorGraph(ModulatorGraph&&) = delete;
		ModulatorGraph& operator=(ModulatorGraph&&) = delete;

		// Snap to Grid (pp. 1053, 1055): a Step Modulator's levels come in twelfths, and a node that a double click
		// adds goes on one of the grid's lines. The lines are the Shaper's Grid Resolution, drawn over the envelope;
		// 0 draws none. The panel's editors share both, as the manual's waveform displays share their time frame.
		void setSnapToGrid(bool on);
		void setGridLines(int lines);
		bool snapToGrid() const { return m_snapToGrid; }
		int gridLines() const { return m_gridLines; }
		// Shows a modulator as modulator.list has it, with what changes it. What a press and its drag change stays
		// theirs until they let go, so that what comes back meanwhile doesn't take the node from under the mouse.
		void setModulator(const engine::Json& modulator, Change change);
		// Whether a press that the graph is handling is still changing it: while it is, its slots stay as they are.
		bool changing() const { return m_gesture != 0; }
		// Whether the modulator's type is edited here: a Step Modulator's levels or a Shaper's envelope.
		bool editable() const { return m_type == "step" || m_type == "shaper"; }
		// The modulator the graph shows, 0 for none.
		uint64_t modulator() const { return m_modulator; }
		// The elements of the nodes it draws, one per step or node.
		const std::vector<Rml::ObserverPtr<Rml::Element>>& nodes() const { return m_nodesShown; }
		// The lines of a Shaper's grid, one per Grid Resolution.
		const std::vector<Rml::ObserverPtr<Rml::Element>>& gridLinesShown() const { return m_gridShown; }

	private:
		void listen(Rml::Event& event);
		void press(const Rml::Event& event);
		void drag(const Rml::Event& event);
		void doubleClick(const Rml::Event& event);
		void letGo();
		void show();
		// The curve: what the engine says the modulator plays, or, for the two editors, their own steps and nodes.
		std::vector<CurvePoint> curvePoints() const;
		void showNodes();
		// The Shaper's grid: as many lines as the Grid Resolution says, and none elsewhere.
		void showGrid();
		// A level as Snap to Grid takes it: a twelfth of the range, and a position on one of the grid's lines.
		double snapLevel(double value) const;
		double snapAcross(double across) const;
		// Where the mouse is: 0 to 1 from the left edge and from the bottom.
		Rml::Vector2<double> position(const Rml::Event& event);
		// The shaper's node that a press there takes, the segment after a node that it takes, and the step it is on.
		std::optional<size_t> nodeAt(const Rml::Vector2<double>& at);
		std::optional<size_t> segmentAt(const Rml::Vector2<double>& at);
		size_t stepAt(double across) const;
		int steps() const;
		double level(size_t step) const;
		// The changes the press and the drag make, each sent with the gesture.
		void setLevel(size_t step, double value);
		void resetLevels();
		void moveLevelsBy(double by);
		void rampTo(size_t fromStep, double fromLevel, size_t toStep, double toLevel);
		// Every level the press and its drag changed since the press, which goes with the gesture.
		void sendLevels();
		void moveNode(size_t index, double across, double value);
		void bendNode(size_t index, double curve);
		// What the segment after that node bends to when the mouse has moved that far from the press.
		double bentCurve(size_t index, double moved) const;
		void addNode(double across, double value);
		void removeNode(size_t index);
		void send(const engine::Json& parameters);

		widgets::Listener m_listener{[this](Rml::Event& event) { listen(event); }};
		Change m_change;
		uint64_t m_modulator = 0;
		std::string m_type;
		std::vector<double> m_wave;                          // modulator.list's waveform
		std::vector<double> m_levels;                        // the step modulator's, by step
		std::vector<double> m_pressLevels;                   // theirs at the press, which its drag goes from
		std::vector<bool> m_changed;                         // the steps the press and its drag changed
		int m_count = 16;                                    // its Number of Steps
		engine::StepSlope m_slope = engine::StepSlope::None; // which of its steps ramp
		double m_slopeAmount = 0.0;                          // how much of a step a ramp takes
		std::vector<engine::ModulatorNode> m_nodes;          // the shaper's
		std::vector<Rml::ObserverPtr<Rml::Element>> m_nodesShown;
		std::vector<Rml::ObserverPtr<Rml::Element>> m_gridShown;
		Rml::Element* m_grid = nullptr; // where the shaper's grid lines sit
		bool m_snapToGrid = false;
		int m_gridLines = 3; // a Shaper's Grid Resolution, as the panel's
		Curve* m_curve = nullptr;
		std::optional<size_t> m_grabbed;  // the step or the node the mouse holds
		bool m_segment = false;           // the press took the segment after the grabbed node
		std::optional<size_t> m_rampFrom; // Alt-drag: the step it started at
		bool m_rampSymmetric = false;     // Shift-Alt-drag: the ramp comes back at the other end of the sequence
		double m_rampLevel = 0.0;
		double m_pressCurve = 0.0;    // the curve the segment had at the press
		double m_moveBy = 0.0;        // Shift-drag: how far the press has moved the steps so far
		bool m_sideChained = false;   // the modulator takes its input from a side-chain source
		Rml::Vector2<double> m_press; // where the press was
		Rml::Vector2<double> m_last;
		int m_gesture = 0; // of the press, 0 until it changes something
	};

	void registerModulatorGraph(RmlUi& rmlui);
}
