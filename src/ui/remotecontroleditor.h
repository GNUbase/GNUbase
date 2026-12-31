// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/helppanel.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace Rml
{
	class Element;
	class ElementDocument;
}

// The Remote Control Editor's window (#194, docs/features/remote-control-editor.md, reference manual pp. 1083-1087), on
// the engine's model (#3262): a plug-in's layouts map the controls of a hardware controller type to its parameters.
namespace gnubase::ui
{
	class StringTable;

	// The window that a plug-in panel's Remote Control Editor entry opens. It shows the editor of resources/ui/
	// remote-control-editor.rml: the plug-in's name and the layout selection (#remote-layouts), Set up Cell Layout
	// (#remote-cell-layout), Get Default Factory Layout (#remote-factory), Remove All Assignments (#remote-remove),
	// Activate/Deactivate Learn Mode (#remote-learn), Activate/Deactivate Assignment Inspection View (#remote-inspect)
	// and Apply Current Layout (#remote-apply) in the toolbar, the Cell Layout Configuration that Set up Cell Layout
	// opens (#remote-cell-configuration: the number of cells that a page has, #remote-cells-per-page, and a
	// .remote-config-cell per cell of the page with a .remote-config-switch per switch of it, #remote-cell-switches),
	// the layout section with the cells of the page that the editor shows (#remote-cells, a .remote-cell with the
	// cell's index and its long label and assigned parameter's name, .selected on the cell the inspector shows,
	// .dragging on the cell that a drag takes and .drop-target on the cell that it would go to, and
	// #remote-page-previous, #remote-page, #remote-page-next, #remote-page-add and #remote-page-remove below it), the
	// Assignment Inspection View of every page (#remote-inspection, a .remote-inspected-page per page with a
	// .remote-inspected-cell per cell that names the label and the parameter of each control it assigns), the
	// inspector (#remote-inspector: the long, short and tiny labels, the knob's parameter and type with Invert Control
	// Value and Hide When Inactive, and a row per switch of the cell, the one that Learn mode assigns to .selected),
	// and the status bar (#remote-status) with the help for the element under the mouse. A click selects a cell, the
	// cursor keys move the selection, and a drag moves a cell to an unassigned one, copies it with Alt or swaps two
	// with Ctrl, also to another page, which the page buttons turn while the drag goes on, and a double-click on a
	// cell selects it and gives the keys to the list of the plug-in's parameters of its knob. Learn mode assigns the
	// parameter that the plug-in panel touches to the control that the inspector marks, Shift and the cursor keys step
	// between the controls of the cell, Delete clears the assignment of the one it marks and Esc ends the mode, also
	// after a parameter that the user chose from a list. The Cell Layout Configuration sets how many cells every page
	// of the layout has and how many switches each cell of a page has, a cell gaining the switches that it has fewer of
	// and losing the ones after the switch that turns off; Esc closes it too, also after the number of cells, and the
	// Assignment Inspection View sends it away. The window edits a copy of the plug-in's layouts, which Apply Current
	// Layout saves with remoteControlEditor.set: the factory layouts are what it shows until the plug-in has saved
	// ones, and Get Default Factory Layout puts them back in the copy. A parameter that the plug-in doesn't have now,
	// such as a hidden one or one of a plug-in that isn't loaded, keeps its assignment as an option of its own, Not
	// Available; a refused Apply keeps the copy and its changes, and its message stays in the status bar until the user
	// acts on the window again, while a refused read leaves nothing to show. A remoteControlEditor.changed of another
	// client that the window hasn't edited follows. Use it on the UI thread; the binding, the strings, the help and the
	// document must outlive it, and it shows nothing more once the document goes.
	class RemoteControlEditorWindow final : private Rml::EventListener
	{
	public:
		RemoteControlEditorWindow(
			EngineBinding& binding, const StringTable& strings, ContextHelp& help, Rml::ElementDocument& document);
		~RemoteControlEditorWindow() override;
		RemoteControlEditorWindow(const RemoteControlEditorWindow&) = delete;
		RemoteControlEditorWindow& operator=(const RemoteControlEditorWindow&) = delete;
		RemoteControlEditorWindow(RemoteControlEditorWindow&&) = delete;
		RemoteControlEditorWindow& operator=(RemoteControlEditorWindow&&) = delete;

		// Shows the plug-in of an insert slot, or of a hosted instrument's channel, reading its layouts with
		// remoteControlEditor.get. The slot whose plug-in the window already shows keeps its layouts and the changes
		// in them: the window only comes to the front. Another slot drops the message of a refusal that the window
		// showed, which would hide the help of the plug-in that it reads now.
		void show(uint64_t slot);
		// The slot whose plug-in the window shows, or 0.
		uint64_t slot() const { return m_slot; }
		// Whether the editor has a layout to show.
		bool loaded() const { return !m_layouts.is_null(); }

	private:
		void ProcessEvent(Rml::Event& event) override;
		void request();
		void taken(const engine::Json& state);
		void changed(const engine::Event& event);
		// A parameter that the plug-in panel touched, which Learn mode assigns to the control that it edits.
		void touched(const engine::Event& event);
		void showToolbar();
		void showCells();
		void showInspection();
		void showInspector();
		void showActions();
		void showDrag();
		void showStatus(const Help& help);
		// A refused get, which leaves nothing to show, and a refused set, which keeps the copy and its changes.
		void refuse(const std::string& message);
		void failed(const std::string& message);
		// A refusal's message, which the status bar keeps until the user acts on the window again.
		void showError(const std::string& message);
		void dismissError();
		void select(int chosen);
		void step(int by);
		// Learn mode: on or off, and the Assignment Inspection View, of which only one can be on.
		void setLearning(bool on);
		void setInspecting(bool on);
		// Moves the control that Learn mode edits between the knob and the switches of the selected cell, and clears
		// the assignment of the one that it edits.
		void stepControl(int by);
		void clearControl();
		void turnPage(int by);
		void addPage();
		void removePage();
		// The Cell Layout Configuration: shows or hides it, and sets what it changes in the copy of the layouts that
		// the editor edits, which is every page of the layout.
		void setConfiguring(bool on);
		void showConfiguration();
		void setCellCount(int count);
		void setSwitches(int index, int which);
		void dropCell(int to, bool copy, bool swap);
		void editLabel(const std::string& which, Rml::Element& field);
		void editControl(Rml::Element& target, const std::string& value);
		// How many cells the layout section shows in one row, which Up and Down move the selection by.
		int rowLength();
		// A cell of the layout that assigns no parameter to its knob or to any of its switches.
		static bool unassigned(const engine::Json& cell);
		// A cell that assigns no parameter, with as many switches as the cell that it takes the place of has, which
		// the Cell Layout Configuration sets.
		static engine::Json emptyCell(size_t switches = 0);
		// A switch that assigns no parameter, as the cells that the Cell Layout Configuration gives switches to have.
		static engine::Json emptySwitch();
		// The layout of the hardware type that the editor shows, in the copy that it edits.
		engine::Json* working();
		// The page of that layout that the editor shows, and the cell of it that the inspector shows.
		engine::Json* page();
		engine::Json* cell();
		engine::Json* switched(size_t index);
		// The control of the selected cell that Learn mode edits: its knob, or the switch that m_control counts.
		engine::Json* learned();
		// The name of the parameter, or empty for none and the string for one that the plug-in doesn't have now.
		std::string parameterName(const engine::Json& parameter) const;
		// The options of a drop-down list: the plug-in's parameters with None first, or the control types.
		std::string parameterOptions(const engine::Json& selected) const;
		std::string typeOptions(bool knob, const std::string& selected) const;

		EngineBinding& m_binding;
		const StringTable& m_strings;
		ContextHelp* m_help = nullptr;
		uint64_t m_statusSubscription = 0;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_document; // where the cursor keys and a drag's mouse events come from
		engine::Json m_state;                      // remoteControlEditor.get's answer
		engine::Json m_layouts;  // the copy of the layouts that the editor edits, null while none read
		engine::Json m_original; // the copy as it was read or saved, to tell what Apply saves
		std::string m_hardware;  // the hardware type whose layout the editor shows
		std::string m_error;     // the last refusal's message, empty while none shows
		uint64_t m_slot = 0;
		int m_page = 0;
		int m_cell = 0;
		int m_pressed = -1;         // the cell that the mouse button holds down, while a drag may start
		int m_pressedPage = 0;      // the page that cell is on
		int m_mouseX = -1;          // where the mouse moved last, which a page button turns a page for by an entry
		int m_mouseY = -1;          // from outside it: a page turn moves the buttons under a mouse that stands still
		int m_dropTarget = -1;      // the cell that the drag would drop on
		bool m_dragMoved = false;   // whether the mouse moved while it held the cell
		uint64_t m_edits = 0;       // how many changes the editor made since it read the layouts
		int m_applying = 0;         // Applies whose answer is on its way
		bool m_learning = false;    // Learn mode is on
		bool m_inspecting = false;  // the Assignment Inspection View shows every page instead of one
		bool m_configuring = false; // the Cell Layout Configuration shows
		bool m_filling = false;     // while showing the configuration sets its list, whose change isn't the user's
		int m_control = 0;          // the control that Learn mode edits: 0 the knob, n the nth switch of the cell
		Subscription m_changed;
		Subscription m_touched; // automation.touched, for Learn mode
	};
}
