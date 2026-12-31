// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/nudge.h"
#include "engine/document/snap.h"
#include "engine/engine.h"
#include "ui/controllernames.h"
#include "ui/enginebinding.h"
#include "ui/midievents.h"
#include "ui/partborders.h"
#include "ui/quantizepanel.h"
#include "ui/timeformat.h"
#include "ui/timelinezoom.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
	class ElementDocument;
}

// The list editor (#130, reference manual pp. 1243-1258): docs/features/list-editor.md describes it.
namespace gnubase::ui
{
	class StringTable;

	// Fills an element of a MidiEditor with the list editor: its toolbar (tools, Insert Event Type, Length Quantize,
	// Insert Velocity, the Nudge section with its settings menu and buttons, the Snap On/Off and Snap Type, the
	// Quantize section, Event Colors, Show/Hide Value Display, Set up Window Layout), the filters bar, and a row per
	// event of the editor's parts in playback order: the event list's columns, the event in the event display at its
	// time and its value as a bar in the value display, and under them the status line (Mouse Time Position, Current
	// Chord Display); the filters bar, the value display and the status line as the view's showFilters,
	// showValueDisplay and showStatusLine say. The Nudge, Snap and Quantize controls change the project's nudge, snap
	// and quantize settings and nudge and quantize the selected events, through the engine's nudge.*, snap.* and
	// quantize.* commands (pp. 1246-1247); runCommand runs a UI command of the Quantize section's buttons, such as
	// edit.quantize of Apply Quantize.
	// The ruler over the event display shows the stretch it shows, in the view's time format (editor.set timeFormat,
	// pp. 1132, 69): the arrow button at its right end and a right click in it open its time format menu, which the
	// zoom tool, the wheel and a drag in the ruler zoom and scroll.
	// show() gives it the project and the engine's editor view whenever they change; the selection is the view's
	// (editor.set selection and controllerSelection), and every edit goes to the engine as note.* and controller.*
	// commands, those of several parts in one history.transaction. The auditioning column points at the event at the
	// project cursor, which playbackPosition (Engine::playbackPosition) gives while playing. Use it on the UI thread;
	// the binding and the strings must outlive it.
	class ListEditor final : private Rml::EventListener
	{
	public:
		ListEditor(EngineBinding& binding, const StringTable& strings, Rml::Element& root, std::string view,
			std::function<int64_t()> playbackPosition = {},
			std::function<void(const std::string&, Rml::Element*)> runCommand = {});
		~ListEditor() override;
		ListEditor(const ListEditor&) = delete;
		ListEditor& operator=(const ListEditor&) = delete;
		ListEditor(ListEditor&&) = delete;
		ListEditor& operator=(ListEditor&&) = delete;

		// read: EngineBinding::handed() when project came, so that an older project doesn't take back the snap and
		// nudge settings that a later snap.changed or nudge.changed brought; 0 for the project shown already.
		void show(const engine::Json& project, const engine::Json& view, uint64_t read = 0);
		// Deletes the selected events: Delete and Backspace anywhere in the editor (pp. 1255, 1258) and the Edit menu's
		// Delete (#3004).
		void eraseSelected();
		// Whether an event that eraseSelected deletes is selected.
		bool canErase() const;

		// Its element, the focus zone listEditor, where these commands and their keys act on the list's events (#2896,
		// #2897) instead of the project window's: Edit > Select's, on the editable parts' events that the list shows,
		// Left and Right Arrow, Duplicate and Repeat, the nudges (startLeft, startRight, left, right, endLeft or
		// endRight), as KeyEditor's.
		const Rml::Element* zone() const { return m_root.get(); }
		bool hasSelection() const { return !m_selection.empty(); }
		void selectWhere(const EventFilter& filter);
		void selectNeighbour(bool next, bool extend);
		void stopSound();
		void repeatSelected(int64_t count);
		void nudge(const std::string& action);
		// The Zoom category's key command (zoom.in, zoom.out, zoom.full, zoom.undo, zoom.redo) as an action of zoom(),
		// or none; zoom() zooms the event display's time axis, canZoom() is false for an undo or redo with no step to
		// take (pp. 101-104).
		static std::optional<std::string> zoomAction(const std::string& command);
		bool canZoom(const std::string& action) const;
		void zoom(const std::string& action);

	private:
		// An event of the list: a note or a controller event, with its values in MIDI 1.0's units as the list shows
		// them.
		struct Row
		{
			uint64_t part = 0;
			uint64_t track = 0; // the part's
			uint64_t id = 0;
			std::string type;      // note, or controller.add's type
			int64_t partStart = 0; // project ticks
			int64_t start = 0;
			int64_t length = 0;   // notes
			int number = 0;       // pitch, controller or program number
			double value = 0.0;   // 0-1: velocity, controller value, pressure, bend
			double release = 0.5; // notes: release velocity
			int channel = 0;
			int voice = -1;                         // notes: the assigned voice, -1 none (#553, p. 1342)
			std::optional<int> bank;                // program changes: the bank select, 0 to 16383
			std::vector<int> data;                  // SysEx and SMF events
			std::string articulation;               // a direction's name (#1112)
			std::string text;                       // text and lyrics events (#719), a dynamics symbol
			bool reset = false;                     // a direction that is a reset
			bool muted = false;                     // an event that doesn't play (p. 1255)
			std::vector<std::string> articulations; // a note's attributes
			bool unknown = false; // attributes or a direction that the track's articulation map doesn't have (#1580)
			bool editable = false;
			std::string color; // the Event Colors menu's, or empty for the style sheets' (eventColors)

			bool isNote() const { return type == "note"; }
			std::pair<uint64_t, uint64_t> key() const { return {part, id}; }
		};

		struct Part
		{
			uint64_t id = 0;
			int64_t start = 0; // project ticks
			int64_t end = 0;
			bool editable = false;
		};

		enum class Gesture : uint8_t
		{
			None,
			Move,
			Resize, // a note's end
			Draw,
			Values,
			Select,  // the selection rectangle in the event display
			Trim,    // the trim tool's click on a note or drag across rows (p. 1215)
			Zoom,    // a drag in the ruler
			ZoomBox, // the zoom tool's rectangle across the event display (p. 101)
		};

		void ProcessEvent(Rml::Event& event) override;
		void press(Rml::Event& event);
		void begin(Rml::Event& event);
		// Ends the gesture without its effect. Returns whether the value display showed values of it.
		bool cancel();
		// Hears the mouseup, the mouseout and, in the capture phase, the mousedown in the window's context while a
		// gesture goes on, or stops hearing them.
		void listen(bool on);
		// Makes the body a drag element while a gesture goes on, or stops doing so.
		void dragBody(bool on);
		void drag(Rml::Event& event);
		// The selection rectangle while it is dragged (p. 1255): shows .tool-rectangle where the press and the mouse
		// are in the rows.
		void dragSelect(Rml::Event& event);
		// The trim tool's line from the press to the mouse while it is dragged (p. 1215), with Ctrl (Cmd) vertical
		// at the press: .list-editor-trim-line in the rows, .shown while it goes on.
		void dragTrim(Rml::Event& event);
		// Its release: a click without a drag cuts off the pressed note's end at the press, with Alt (Opt) its start
		// up to it; a drag cuts each note whose row the line spans where the line passes the row's middle, within one
		// row at the release.
		void trim(const Rml::Event& event);
		// Its release: a drag selects the events the rectangle encloses, a click without one what a press in the
		// event display off the events does. With the mute tool a drag toggles the mute of the enclosed events, and a
		// click without one that of the row's event.
		void releaseSelect(Rml::Event& event);
		void release(Rml::Event& event);
		void click(Rml::Element& target, bool ctrl);

		void render();
		// The auditioning column's arrow (p. 1251): at the last row shown that starts at the cursor or before it, and
		// the status line's chord. Returns whether either changed.
		bool showCursor();
		// The project cursor's line over the event display (p. 1245), off it outside the stretch shown. Returns
		// whether it moved.
		bool placeCursor();
		// The status line (p. 1250), while it shows: Current Chord Display, the chord the notes at the cursor make
		// (returns whether it changed), and Mouse Time Position, where the mouse is in the event display, unsnapped.
		bool showChord(time::Ticks cursor);
		void showMouse(const Rml::Event& event);
		// The pointer over an event in the event display: a drag with Alt (Opt) copies it (reference manual p. 1255),
		// not at a note's end, where a drag resizes it. The style sheets choose the pointer by the element's pointer
		// attribute, which this names (docs/features/pointers.md).
		void showPointer(const Rml::Event& event);
		Rml::Element* statusField(const char* name) const;
		// A transport.changed or transport.get status: the cursor, and while playing the playback position.
		void followTransport(const engine::Json& status);
		bool shown(const Row& row, const Row* first) const;
		std::string text(const Row& row, const std::string& field) const;
		// The field's value as a whole number in the list's units, if the row's type has it.
		static std::optional<int64_t> number(const Row& row, const std::string& field);
		// A value typed for the field: spaces around it don't count, and a pitch name can be in either case.
		std::optional<int64_t> parse(const std::string& field, const std::string& text, const Row& row) const;
		// The value display's bar: 0-1, if the row's type has one.
		static std::optional<double> bar(const Row& row);

		const Row* rowOf(Rml::Element* element) const;
		// The Attributes column's pop-up menu (#1580, p. 1291), which a right click on a note's or a direction's
		// Attributes opens: the map's attributes, one chosen toggling on the note in place of its group's, or the
		// map's directions, one chosen renaming the direction.
		void openArticulationMenu(const Row& row);
		// The Event Colors menu (pp. 1133-1134, 1249): the colors of the part's rows from first on in the view's
		// eventColors. Velocity and pitch color notes, by the colors ui.eventColors gives their velocity range of 16
		// and pitch class; channel every event with a channel by its channel's; part every event in the part's own
		// color or else its track's; soundSlot notes in the color of the slot of the track's map that they play;
		// voice notes in their assigned voice's; scaleChords the notes by whether they match the chord event
		// playing at their start, its scale, both or neither.
		void eventColors(const engine::Json& part, const engine::Json& track, const engine::Json* map, size_t first,
			const std::vector<std::pair<int64_t, const engine::Json*>>& chords);
		// The menu's Setup: the scheme's setup dialog, event-colors.rml.
		void openColorsSetup();
		// The Focus menu's User Presets and Setup (pp. 1250-1251): the user's rule editor presets, as
		// midiRules.presets lists them, one item each in the submenu #list-focus-presets-menu.
		void showFocusPresets();
		// Asks the engine which events the applied preset's filters find (midi.findByRules, preset): only those
		// show while a preset is applied.
		void findPresetEvents();
		// The MIDI SysEx Editor (sysex-editor.rml, p. 1258) of a SysEx event, from a click on its Attributes column.
		void openSysexEditor(const Row& row);
		// A modal dialog of resources/ui, with its attributes, over the list editor's document; null if it can't load.
		Rml::ElementDocument* openDialog(
			const std::string& name, const std::vector<std::pair<std::string, std::string>>& attributes);
		void chooseArticulation(const std::string& name);
		bool selected(const Row& row) const;
		std::vector<const Row*> selectedRows() const;
		// The event display's zoom and scroll (#719): shows a stretch length long within the parts' range and at least
		// a sixteenth note, with the ticks at the fraction of its width, and keeps it as the parts change. The length
		// clamps first, so that the ticks stay in place also where it does.
		void showRange(double ticks, double fraction, double length);
		// Places the events in the stretch shown, and sets the ruler to it: all that a zoom or scroll changes.
		void placeEvents();
		// Zooms by the factor, above 1 out, so that the ticks stay at the fraction of the event display's width.
		void zoomAround(double factor, double ticks, double fraction);
		// Shows the stretch from ticks to to, as the zoom tool's rectangle does, and as one step of the zoom history.
		void zoomTo(double ticks, double to);
		// Adds the stretch shown before a zoom to the zoom history, if another one shows now: a drag in the ruler is
		// one step, however far it went, and scrolling is none (p. 104).
		void recordZoom(const std::pair<int64_t, int64_t>& before);
		// The stretch the parts span, from the first one's start to the last one's end, with the room Show Part
		// Borders adds after it.
		std::pair<int64_t, int64_t> partsRange() const;
		// The zoom tool's rectangle across the event display, from the press to the mouse: .tool-rectangle in the
		// rows, over the event display's part of their width.
		void dragZoomBox(Rml::Event& event);
		// The .tool-rectangle in the rows, in dp from their top left corner, .shown while it is dragged: the
		// selection rectangle's and the zoom tool's.
		void showRectangle(Rml::Element& rows, float left, float top, float width, float height);
		// Ctrl (Cmd) and the wheel over the event display or the ruler zoom, Shift and the wheel scroll (p. 101).
		void wheel(Rml::Event& event);
		double ticksAt(const Rml::Event& event, Rml::Element& lane) const;
		double ticksAt(const Rml::Event& event, float left, float width) const;
		double ticksAt(double x, float left, float width) const;
		int64_t snap(double ticks, std::optional<double> from = std::nullopt) const;
		// The grid step in use at a position, in ticks: the snap grid's while snap is on, else the quantize grid's.
		int64_t snapStep(double ticks) const;
		int64_t grid() const;
		int64_t lengthQuantize() const;
		const Part* partAt(int64_t ticks) const;

		// The toolbar's Nudge section (pp. 1246): the project's nudge settings (nudge.get, nudge.changed) and snap
		// settings (snap.get, snap.changed), the menu #list-nudge-settings-menu changes through nudge.set, the points
		// #list-nudge-show show the buttons #list-nudge-commands, and the buttons nudge the selected events by a
		// step of the nudge grid, as note.set and controller.set move and resize them.
		engine::SnapGrid snapGridOf(engine::GridFormat format) const;
		engine::GridFormat primaryFormat() const;
		engine::GridFormat nudgeFormat() const;
		engine::GridType nudgeGridType() const;
		int64_t nudgeStep(int64_t at) const;
		void setNudge(engine::Json parameters); // sends nudge.set
		void showNudgeButtons(bool shown);
		void showSnap();  // #list-snap and the snap type menu and button
		void showNudge(); // #list-nudge-settings-menu's items
		void runCommand(const std::string& command);

		// The view's selected notes and controller events.
		std::set<std::pair<uint64_t, uint64_t>> viewSelection() const;
		// show: whether the rows show the selection at once, or when editor.changed confirms it.
		void select(std::set<std::pair<uint64_t, uint64_t>> rows, bool show = true);
		void setView(engine::Json parameters);
		void edit(std::map<std::pair<uint64_t, std::string>, engine::Json> changes,
			std::function<void(const engine::Result&)> done = {});
		void editField(const Row& edited, const std::string& field, const std::string& typed);
		void editBank(const Row& edited, const std::string& typed);
		void add(int64_t start, int64_t length);
		void erase(const Row& row);
		// The mute tool (p. 1255): mutes the rows' events, or unmutes the muted ones, in one undo step.
		void toggleMute(const std::set<std::pair<uint64_t, uint64_t>>& rows);

		EngineBinding& m_binding;
		const StringTable& m_strings; // for the toolbar's quantize section; the rest is still English (#52)
		UserFramesSetting m_userFrames;
		ControllerNames m_names; // the names of MIDI controllers, which rows of controllers show (#1870)
		Rml::ObserverPtr<Rml::Element> m_root;
		std::string m_name;
		std::string m_tool = "objectSelection";
		std::string m_insertType = "note";
		std::string m_focus = "none";
		std::string m_focusPreset;     // the Focus menu's user preset applied as the filter, empty for none
		engine::SnapSettings m_snap;   // the project's, from project.get's snap or snap.changed
		engine::NudgeSettings m_nudge; // the project's, from project.get's nudge or nudge.changed
		uint64_t m_snapHanded = 0;     // EngineBinding::handed() when the last snap.changed came
		uint64_t m_nudgeHanded = 0;    // and the last nudge.changed
		// The start and length that the nudges sent gave each event, by id, until the rows show them: the next nudge
		// goes on from there, also while the rows still show the event as it was.
		std::map<uint64_t, std::pair<int64_t, int64_t>> m_nudged;
		int m_nudgesOut = 0;          // nudges sent and not answered
		uint64_t m_nudgeAnswered = 0; // EngineBinding::handed() when the last one answered
		bool m_nudgeButtonsShown = false;
		std::unique_ptr<QuantizePanel> m_quantizePanel; // the toolbar's Quantize section (#list-quantize)
		engine::Json m_presets = engine::Json::array(); // the user's rule editor presets, midiRules.presets
		std::set<uint64_t> m_presetEvents;              // the events the applied preset's filters find, by id
		std::set<std::string> m_hidden;                 // event types the filters bar hides
		engine::Json m_schemeColors;                    // ui.eventColors, null until it comes
		engine::Json m_project = engine::Json::object();
		engine::Json m_view = engine::Json::object();
		TimeContext m_time; // the project's, read once per show
		std::vector<Part> m_parts;
		std::vector<Row> m_rows;
		std::set<std::pair<uint64_t, uint64_t>> m_selection; // notes and controller events: ids are unique
		std::optional<std::pair<uint64_t, int>> m_sounding; // the channel and pitch of the note that an arrow key plays
		int m_selectionsOut = 0;      // select()'s editor.set commands not answered yet: show() keeps m_selection then
		TimelineZoom<int64_t> m_zoom; // the event display's time axis, project ticks: what it shows
		int64_t m_zoomLength = 0;     // what the event display showed at the press of a drag in the ruler
		// The zoom history: the stretch shown before each zoom, from where and how long, and the stretch before each
		// step undone. It is view state, as the zoom is: no undo step of the project's (p. 104).
		std::vector<std::pair<int64_t, int64_t>> m_zoomUndo;
		std::vector<std::pair<int64_t, int64_t>> m_zoomRedo;
		// The stretch, the redo history and the undo history's size before the zoom tool's last click, which a double
		// click with the tool takes back again (p. 104).
		std::pair<int64_t, int64_t> m_clickView;
		std::vector<std::pair<int64_t, int64_t>> m_clickRedo;
		size_t m_clickUndo = 0;
		std::pair<int64_t, int64_t> m_zoomBefore; // the stretch at the press of a drag in the ruler
		std::unique_ptr<PartBorders> m_borders;   // Show Part Borders (#2900)
		std::string m_rowsRml;                    // the rows' elements as last set
		bool m_ctrl = false; // Ctrl (Cmd) held at the last key press: an edit sets every selected event's value

		Gesture m_gesture = Gesture::None;
		std::optional<Row> m_pressed;
		double m_pressedAt = 0.0; // the press's place in the event display, project ticks
		// The pressed event lane's left edge and width: a move and the selection rectangle end wherever the mouse is,
		// and a Focus filter can rebuild the rows while they go on.
		float m_laneLeft = 0.0F;
		float m_laneWidth = 1.0F;
		bool m_copy = false; // Alt (Opt) held at a move's press: it copies the events
		std::map<std::pair<uint64_t, uint64_t>, double> m_values; // what a drag in the value display set
		// The selection rectangle's press (p. 1255): where it was in the window, the modifiers held, and whether it
		// was in the empty rest of the event display.
		float m_pressX = 0.0F;
		float m_pressY = 0.0F;
		bool m_pressCtrl = false;
		bool m_pressShift = false;
		bool m_pressAlt = false; // the zoom tool's click zooms out with it (p. 101)
		bool m_pressFiller = false;
		Rml::ObserverPtr<Rml::Element> m_rectangle; // .tool-rectangle in the rows, while a rectangle is dragged
		Rml::ObserverPtr<Rml::Element>
			m_trimLine; // .list-editor-trim-line in the rows, while the trim tool's line is dragged
		Rml::ObserverPtr<Rml::Element> m_pointerEvent; // the .list-event whose pointer attribute is set
		float m_mouseX = 0.0F;                         // the last mouse move's x, in the window's pixels
		bool m_dragged = false; // a drag event came since the press: the mouse leaving the window keeps the gesture
		// The context's root element that a gesture hears the mouseup, mouseout and press in, wherever in the window
		// they go up or down.
		Rml::ObserverPtr<Rml::Element> m_listened;
		// The same document, which hears the keys going down and up anywhere in the window while the mouse rests.
		Rml::ObserverPtr<Rml::Element> m_keyDocument;
		std::vector<Rml::ObserverPtr<Rml::Element>> m_menus;
		Rml::ObserverPtr<Rml::Element> m_sysexEditor; // the open MIDI SysEx Editor, which project.reset closes
		std::optional<std::pair<uint64_t, uint64_t>> m_menuRow; // the part and note or direction of the menu
		bool m_menuNote = false;
		std::function<int64_t()> m_playbackPosition;
		std::function<void(const std::string&, Rml::Element*)> m_runCommand; // runs a UI command of the toolbar
		int64_t m_cursor = 0;                                                // the project cursor, samples
		std::vector<time::Ticks> m_starts;                                   // the rows shown's starts, in their order
		std::vector<time::Ticks> m_lengths;  // and their notes' lengths, 0 for other events, which keep their width
		int m_atCursor = -1;                 // the row shown that the arrow is at, -1 for none
		std::optional<double> m_cursorShare; // where the cursor's line lies in the stretch shown, 0 to 1
		std::vector<Subscription> m_subscriptions;
		std::optional<Subscription> m_position; // while playing
		bool m_doubleClicked = false;           // the auditioning column's dblclick, until the click that ends it
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
	};
}
