// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
}

// The pattern editor (#181, reference manual pp. 895-937): docs/features/pattern-editor.md describes it.
namespace gnubase::ui
{
	// Fills an element of a MidiEditor with the pattern editor of the view's active part: its toolbar (mode, tools,
	// pattern management, Number of Steps, Step Resolution, Pattern Play Direction and the edit functions), the step
	// display with a step lane per drum sound or pitch, and the parameter lane of the selected lane. show() gives it
	// the project and the engine's editor view whenever they change. A gesture edits a copy of the pattern, which goes
	// to the engine as one pattern.set when it ends, with the lanes it didn't edit as the project has them then; the
	// engine's pattern shows again if that is refused, or if the project changed while the gesture went on and it
	// changed nothing. A project read before the last pattern.set was answered shows that pattern with the lanes it
	// sent. Use it on the UI thread; the binding must outlive it.
	class PatternEditor final : private Rml::EventListener
	{
	public:
		PatternEditor(EngineBinding& binding, const StringTable& strings, Rml::Element& root, std::string view);
		~PatternEditor() override;
		PatternEditor(const PatternEditor&) = delete;
		PatternEditor& operator=(const PatternEditor&) = delete;
		PatternEditor(PatternEditor&&) = delete;
		PatternEditor& operator=(PatternEditor&&) = delete;

		// read is EngineBinding::handed() when the project's project.get was answered.
		void show(const engine::Json& project, const engine::Json& view, uint64_t read);
		// The project as show() gave it last.
		const engine::Json& project() const { return m_project; }
		// Deletes the selected steps (Delete, Backspace and the Edit menu's Delete), when canRemove.
		void removeSelected();
		bool canRemove() const { return !m_selection.empty() && m_pattern.is_object(); }
		// Edit > Cut, Copy, Paste, Duplicate, Select All and Select None while the pattern editor has the focus:
		// they act on the selected steps (p. 926).
		bool canEdit(const std::string& command) const;
		void edit(const std::string& command);

	private:
		enum class Gesture : uint8_t
		{
			None,
			Add,    // the draw tool's drag adds steps
			Remove, // or removes them
			Values, // a drag in the parameter lane
			Move,   // a drag of selected steps moves them, or with Alt copies them
			Tie,    // a drag of a step's end ties the steps it covers
		};

		struct CopiedStep
		{
			int pitch = 0;
			int indexOffset = 0;
			engine::Json step = engine::Json::object();
		};

		void ProcessEvent(Rml::Event& event) override;
		void press(Rml::Event& event);
		void drag(Rml::Event& event);
		void release();
		void click(Rml::Element& target);
		void change(Rml::Event& event);
		void choose(Rml::Element& item);
		void listen(bool document);
		// The context menu of a step lane or a step (pp. 901-904): right click selects the lane or step under it.
		void contextPress(Rml::Event& event);
		void contextAction(const std::string& action, const Rml::Element& item);
		void fillMenus();
		std::string contextMenuRml(bool stepMenu) const;
		// Whether the pointer is at a tie's end (to drag it) or over a tie's grid line (to cut it), by the mouse's x.
		std::pair<int, int> tieHandleAt(Rml::Element* target, float mouseX) const;
		std::optional<int> tieBoundaryAt(Rml::Element* target, float mouseX) const;
		void cutTiesAt(int pitch, int boundary, bool selectionOnly);
		void dragMove(Rml::Event& event);
		void dragTie(Rml::Event& event);
		void moveSelected(bool copy, int pitchDelta, int indexDelta);
		// The row of a pitch in the step display, -1 for none.
		int rowOf(int pitch) const;
		// Places one step on the lane of the pitch at the index and returns the index it went to, or nothing when it
		// couldn't be placed: the index wraps with the lane's length or is dropped, the length is capped at the lane's
		// and the steps the cell covers go. In mono mode a step covers its cells on every lane (p. 913).
		std::optional<int> placeStep(int pitch, int index, engine::Json step, bool wrap);
		void copySelection(bool cut);
		std::pair<int, int> pasteAnchor() const;
		void pasteSteps(int pitch, int index);
		void duplicateSelection();
		void applyLegato(bool remove);
		void copyStepsToLane(int fromPitch, int toPitch);
		void doubleLaneResolution(int pitch);
		void clearLane(int pitch);
		void clearPattern();
		void sortLanes();
		void startRename(int pitch);
		void finishRename(bool keep);
		void randomizeParameter();
		void updateRandomize(Rml::Element& root) const;
		void showStepInputCursor();
		void moveStepInputCursor(int index);
		void stepInputClear(int index);
		// The inspector's generator controls (pp. 905-912) and the command they send.
		std::string inspectorRml() const;
		std::string laneGeneratorRml() const;
		void generate(Rml::Element& target);
		void flushEuclidean();
		void sendGenerator(engine::Json parameters, int gesture = 0);
		void updateInspector(Rml::Element& inspector) const;
		int basePitch() const;
		// Takes the active part's pattern from the project shown and renders it.
		void load();
		void render();
		// Shows the steps' state, the selected lane and the parameter lane without making the step display's elements
		// anew, as a gesture changes them.
		void refresh();
		std::string barsRml() const;

		// The pitches of the step display's rows, from the top.
		std::vector<int> rows() const;
		int laneLength(int pitch) const;
		engine::Json* lane(int pitch);
		const engine::Json* lane(int pitch) const;
		// The step starting at the index, or with covering the step whose ties cover it.
		const engine::Json* step(int pitch, int index, bool covering = false) const;
		void addStep(int pitch, int index);
		void removeStep(int pitch, int index);
		void setValue(int index, double value);
		// The lanes a gesture didn't edit as the project has them now: a script, an MCP client or an undo may have
		// changed them while it went on.
		void takeOtherLanes();
		// Whether the project shown was read before the answer to the last pattern.set of the pattern shown, or while
		// it is on its way: it doesn't have the lanes sent (m_sent) yet (#1202).
		bool behind() const;
		// Whether a pattern.set of set() that changes the lanes in the engine, a mode switch or a shorter Number of
		// Steps, is on its way: the editor takes no edit of the lanes until its answer brings them (#1410), and shows a
		// project read before it as it is (#1532).
		bool waiting() const;
		// Sends the lanes as they are now in one pattern.set, an undo step named description, with changes of the
		// pattern's other fields, which the pattern shown gets too; if it is refused, the engine's pattern shows again.
		// Its callers ask waiting() first.
		void sendLanes(const std::string& description, engine::Json changes = engine::Json::object());
		// Sends changes of the pattern's other fields (mode, Number of Steps, Step Resolution, Play Direction); its
		// answer's pattern shows until the project does.
		void set(engine::Json changes);
		// Tie Adjacent Steps and Split Tied Steps (p. 910), of the selected steps or else of all.
		void tie(bool split);
		void doubleLength(bool resolution);

		EngineBinding& m_binding;
		const StringTable& m_strings;
		std::string m_stepOwner;
		Rml::ObserverPtr<Rml::Element> m_root;
		std::string m_name;
		engine::Json m_project = engine::Json::object();
		engine::Json m_pattern; // the active part's, as last shown or as a gesture changed it; null for none
		uint64_t m_part = 0;
		std::string m_tool = "draw";
		std::string m_parameter = "velocity";
		int m_lane = -1;                           // the selected lane's pitch
		std::set<std::pair<int, int>> m_selection; // the selected steps: pitch and index
		bool m_inspector = true;                   // the inspector shown (p. 897)
		std::string m_inspectorMode;               // the mode the inspector's controls were built for
		std::set<std::string> m_collapsed;         // the inspector sections closed
		int m_euclideanPulses = 4;
		int m_euclideanRotation = 0;
		std::optional<int> m_pendingPulses; // pulses to send once the answer out comes
		int m_pendingRotation = 0;          // rotation delta to send once the answer out comes
		int m_pendingGesture = 0;           // the gesture of the pending change
		int m_drumDensity = 50;
		std::string m_instrument = "kick";
		int m_shapeAmount = 8;
		int m_shapeSpread = 2;
		int m_ties = 0;
		int m_tieMin = 1;
		int m_tieMax = 1;
		int m_repeats = 0;
		int m_jumps = 4;
		double m_variation = 0.5;
		int m_densityAmount = 0;
		std::array<std::pair<double, double>, 6> m_randomize =
			{}; // Randomize Parameter's minimum and maximum per parameter, not saved (p. 929)
		bool m_stepInput = false;
		int m_stepPosition = 0; // the step input cursor's step index, in pattern content
		std::vector<CopiedStep> m_clipboard;
		int m_pressPitch = -1; // the cell a gesture started on
		int m_pressIndex = -1;
		bool m_pressShift = false; // the drag began with Shift or Ctrl
		bool m_dragged = false;    // the gesture's mouse moved
		int m_dragPitchDelta = 0;  // the drag's last delta: rows in drum mode, else semitones
		int m_dragIndexDelta = 0;
		int m_clipboardPitch = 0;                            // the pitch of the clipboard's first step
		std::set<std::pair<int, int>> m_pressSelection;      // the selected steps when a move or copy drag began
		engine::Json m_gestureLanes = engine::Json::array(); // the lanes when the gesture began
		bool m_gestureCopy = false;                          // the drag is copying the steps
		int m_contextPitch = -1;                             // the lane a right click opened the context menu on
		int m_contextIndex = -1;                             // and the step it clicked, or -1
		int m_renaming = -1;                                 // the pitch of the lane whose name field is open
		std::string m_renameInitial;                         // the name the field opened with
		std::tuple<uint64_t, uint64_t, std::string> m_shown; // the part, pattern and Step Resolution load() showed last
		Gesture m_gesture = Gesture::None;
		bool m_changed = false;  // by the gesture going on
		bool m_stale = false;    // the project changed while it went on
		std::set<int> m_edited;  // the pitches of the lanes it changed
		uint64_t m_read = 0;     // when the project shown was read (EngineBinding::handed)
		engine::Json m_sent;     // the pattern as the last pattern.set left it, as far as known; null if it was refused
		uint64_t m_answered = 0; // when its answer was handed on, 0 while it is on its way
		Rml::ObserverPtr<Rml::Element> m_document;
		Rml::ObserverPtr<Rml::Element> m_keys; // the document, for the modifier keys while the mouse rests (#1857)
		std::vector<Rml::ObserverPtr<Rml::Element>> m_menus;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it's gone
	};
}
