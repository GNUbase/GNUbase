// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/nudge.h"
#include "engine/document/snap.h"
#include "engine/engine.h"
#include "ui/autoscroll.h"
#include "ui/cursors.h"
#include "ui/editorgrid.h"
#include "ui/enginebinding.h"
#include "ui/midievents.h"
#include "ui/timeformat.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Rml
{
	class Context;
	class Element;
}

namespace gnubase::ui
{
	class ControllerLanes;
	class EditorRuler;
	enum class MarkerLineMode : uint8_t;
	class PartBorders;
	class StringTable;
	class Toolbox;
}

namespace gnubase::engine::midi
{
	struct StretchSpan;
}

// The key editor (#127, reference manual pp. 1189-1220): docs/features/key-editor.md describes it.
namespace gnubase::ui
{
	// The key editor's tools (pp. 1192-1193, 1211-1215), in the toolbar's order.
	enum class KeyTool : uint8_t
	{
		ObjectSelection,
		RangeSelection, // selects the notes in a time range (pp. 285-289, 1137)
		Draw,
		Erase,
		Trim,
		Split,
		Glue,
		Line,     // in the note display and on the controller lanes, in its mode (#128, #679)
		Mute,     // notes in the note display (#679), attributes on the Articulations lane (#1684)
		Zoom,     // horizontal zoom: a click zooms in, with Alt (Opt) out (pp. 101, 1193)
		TimeWarp, // adjusts musical positions of events to time positions (pp. 1193, 1465-1466)
	};

	// Fills an element of a MidiEditor with the key editor: its toolbar (tools, the transpose palette, step and MIDI
	// input, length quantize), the info line of the first selected note, the parts it shows by track (a click
	// activates one, as MidiEditor handles it), the note display, a piano keyboard beside a grid of 128 pitches
	// with the notes as boxes and the step input cursor, and below it the controller lanes (ControllerLanes). The
	// notes' time axis fits the parts' range into the width. A drag on the keyboard's left part zooms the pitches
	// vertically and scrolls the note display (reference manual p. 1261). For an in-place editor (a view named
	// inPlace:<track>) the keyboard sits in its track's row of the track list instead, beside the editor, which
	// setKeysHost gives it; the grid then takes the whole width. A right click in the note display opens
	// the toolbox #key-editor-toolbox, the toolbar's tools at the mouse, as in the event display (p. 65): with
	// the user setting ui.toolboxOnRightClick, else with a modifier key; the other right click opens the note context
	// menu #key-note-menu.
	// show() gives it the project and the engine's editor view
	// whenever they change; the selection is the view's (editor.set selection), and every edit goes to the engine as
	// note.* commands, those of several parts in one history.transaction. Use it on the UI thread; the binding must
	// outlive it.
	class KeyEditor final : private Rml::EventListener
	{
	public:
		// drum: the drum editor (#129, reference manual pp. 1221-1242): the active track's drum map's sound list
		// instead of the keyboard, its rows in the map's order, notes as diamonds and the drumstick instead of the draw
		// tool.
		KeyEditor(EngineBinding& binding, const StringTable& strings, Rml::Element& root, std::string view,
			bool drum = false);
		~KeyEditor() override;
		KeyEditor(const KeyEditor&) = delete;
		KeyEditor& operator=(const KeyEditor&) = delete;
		KeyEditor(KeyEditor&&) = delete;
		KeyEditor& operator=(KeyEditor&&) = delete;

		// read is EngineBinding::handed() when the answer that brought project was handed on, or 0 if unknown, which
		// counts as older than every edit that changed points: the expression editor asks whether its last edit that
		// changed points is in the project (#1795, #1831).
		void show(const engine::Json& project, const engine::Json& view, uint64_t read = 0);

		KeyTool tool() const { return m_tool; }
		bool drum() const { return m_drum; }
		// Runs when the drum editor's Map menu chooses Drum Map Setup.
		void setDrumMapSetup(std::function<void()> open) { m_drumMapSetup = std::move(open); }
		// What the controller lanes' values follow while playing (ControllerLanes::setPlaybackPosition).
		void setPlaybackPosition(std::function<int64_t()> read);
		void setTool(KeyTool tool);

		// The notes' time axis, project ticks across the grid, instead of the parts' range: the in-place editor's
		// (#131, ui/inplaceeditor.h) is the project window's timeline, linear in seconds on the tempo map, which must
		// outlive the editor or the next call. Without a range it fits the parts' range, linear in ticks.
		void setTimeRange(std::optional<std::pair<int64_t, int64_t>> range, const time::TempoMap* tempo = nullptr);

		// The in-place editor's keyboard sits in its track's row of the track list, beside the editor (reference
		// manual p. 1259, #1766), not at the start of the event display: host is the .track-keyboard element in the
		// row, which this fills with the piano keyboard and listens to, so that its presses play their pitches and a
		// drag on its left part zooms and scrolls as the keyboard beside the grid does. The host must outlive the
		// editor; null takes the keyboard back beside the grid, as the key editor's own. The same host again does
		// nothing.
		void setKeysHost(Rml::Element* host);
		// Places the keyboard in its host as the note display is now: the host's top and height in the row, as the
		// note display's, and the keys' height and scroll inside it, so that the keyboard follows the pitch zoom and
		// the scrolling. Call it once a frame while a host is set.
		void placeKeys();
		// The in-place editor's controller lane headers sit in the track's row under the keyboard (the row's
		// .track-lane-headers), as the keyboard does: host is that element, which the lanes fill with a header per
		// lane, and whose presses and menus are the lanes' (ui/controllerlanes.h).
		void setLaneHeaderHost(Rml::Element* host);
		// Places the lane headers in their host as the lane list is now. Call it once a frame while a host is set.
		void placeLaneHeaders();

		// After the update of a window's context, if the editor is in it: builds the notes' expression lines again
		// when a pixel has other ticks than they were built with, as after the editor's first layout and when its
		// window or zone changes its width (#1671). Lines that an update laid out with their own ticks only for a
		// quarter more or fewer (#1716), others for any other ticks (#1768). True when it built them, so that the
		// window updates again (Shell::afterUpdate). The first scroll to the notes waits for that layout too, and
		// is true when it scrolled. It places the expression editor again for a grid of another width, and is true
		// then. It also fits the lane list that the divider sized to what the editor leaves the note display's
		// minimum (ControllerLanes::fit, #2749), and is true when that changed the list's height. It hides the ruler in
		// an editor too low for it and shows it again (fitRuler), and the status line where the note display would lose
		// its row of notes to it (fitStatusLine), and is true then.
		bool fitLines(const Rml::Context& updated);

		// Scrolls the note display so that the pitch is in the middle; false before the display has its size. The
		// display scrolls to the middle of its notes, or to middle C, when it first has a size, unless it was
		// scrolled to a pitch before.
		bool scrollToPitch(int pitch);

		// The editor's element, its focus zone keyEditor: the key commands keyEditor.* act on the editor whose element
		// is the zone they were pressed in (app::AppUi::addMidiFunctions, #679). The controller lanes' element in it is
		// a zone of its own, controllerLanes, which is this editor's too (#2866).
		bool hasZone(const Rml::Element* zone) const;
		// Transposes the selected notes, all or none (the transpose palette, keyEditor.transposeUp and the others).
		void transpose(int semitones);
		// The Up and Down keys with the Dynamics lane focused: its selected symbols change
		// (ControllerLanes::stepDynamics). False with the keyboard focus elsewhere.
		bool stepDynamics(const Rml::Element* zone, int steps);
		// Delete (keyEditor.delete and the Edit menu's item) in a zone of the editor, null for the note display:
		// removes the selected notes, or in the controller lanes' while a controller lane or the Articulations lane has
		// the keyboard focus that lane's selected events (ControllerLanes::removeSelected, pp. 1139, 1289, #3004).
		void removeSelected(const Rml::Element* zone);
		bool canRemove(const Rml::Element* zone) const;
		// Cut, Copy and Paste (keyEditor.cut, copy and paste, Mod+X, Mod+C and Mod+V, and the Edit menu's items) in a
		// zone of the editor. In the controller lanes' while a controller lane has the keyboard focus, they act on the
		// selected controller events and paste the lane clipboard, notes as modulation, on that lane at the project
		// cursor (reference manual pp. 1160, 1180, 1189, #2866). Otherwise they act on the selected notes and paste the
		// clipboard's notes at the project cursor, into the editable part there (pp. 1133, 1189).
		void copySelected(const Rml::Element* zone);
		void cutSelected(const Rml::Element* zone);
		void paste(const Rml::Element* zone);
		// Whether Cut and Copy have anything selected there, and Paste anything to paste and an editable part at the
		// project cursor.
		bool canCopy(const Rml::Element* zone) const;
		bool canPaste(const Rml::Element* zone) const;
		// Mutes or unmutes the selected notes (edit.mute and edit.unmute, reference manual pp. 1139, 1243), the notes
		// of several parts in one undo step named as note.set's.
		void setMute(bool mute);
		// Whether any notes are selected, for commands that need selected notes (edit.mute and edit.unmute).
		bool hasSelection() const { return !m_selection.empty(); }
		// Edit > Select (reference manual p. 1138): selects the editable parts' notes that the filter takes, and no
		// others.
		void selectWhere(const EventFilter& filter);
		// Left and Right Arrow (p. 1137): selects the note before the first or after the last selected one, or with
		// extend adds it to the selection, and scrolls to it. With Acoustic Feedback it sounds until stopSound.
		void selectNeighbour(bool next, bool extend);
		void stopSound() { sound(std::nullopt); }
		// Duplicate and Repeat (p. 1141): count copies of the selected notes behind them as one unit, with the selected
		// controller events, in one undo step; the copies are selected.
		void repeatSelected(int64_t count);
		// Move Left and Right: moves the selected notes and controller events by a step of the nudge grid, not before
		// their parts' starts.
		void nudge(bool left);
		// The Zoom category's commands (pp. 101, 1133): in and out around the project cursor, or else the middle of
		// what shows, full, undo and redo. An in-place editor has no time axis of its own to zoom.
		bool zoomsTime() const { return !m_range.has_value(); }
		bool canZoom(const std::string& action) const;
		void zoom(const std::string& action);
		// Switches the editor's Snap on or off (p. 1141).
		void toggleSnap() { setView({{"snap", !m_view.value("snap", true)}}); }
		// Chooses a tool of the editor by the name after "tool." of its command, or the previous or next one in the
		// toolbar's order. A tool that the editor doesn't have, such as the comp tool, changes nothing.
		void chooseTool(const std::string& name);
		// Right and Left Arrow in step input (keyEditor.stepRight and stepLeft, p. 1220): moves the step input cursor
		// by steps of the quantize grid, or makes the chord whose keys are held that much longer or shorter
		// (editor.step). False while step input is off.
		bool step(int steps);
		// Auto-Scroll (view.autoScroll in the editor's zone, and its toolbar's button, pp. 316-317, 1192): switches it
		// for the key and drum editors, or on again while editing suspends it.
		void toggleAutoScroll();
		// Whether the editor has the ruler, the project cursor and Auto-Scroll: not the in-place editor, which the
		// project window's lie over.
		bool hasRuler() const { return m_ruler != nullptr; }
		// Link Project and Lower Zone Editor Cursors (reference manual p. 89): on tells whether it is on, toggle
		// switches it, changed runs when the editor's zoom or scroll moved the stretch shown, and shown runs after
		// show() so that the project window's stretch can be applied to the parts shown.
		void setLinkCursors(std::function<bool()> on, std::function<void()> toggle, std::function<void()> changed,
			std::function<void()> shown);
		void showLinkCursors();
		// The ticks the note display shows across, and setting them to the project window's as it changes.
		std::pair<int64_t, int64_t> shownTicks() const { return {m_from, m_to}; }
		void setLinkedRange(int64_t from, int64_t to);

	private:
		struct Note
		{
			uint64_t part = 0;
			uint64_t id = 0;
			int64_t start = 0; // project ticks
			int64_t length = 0;
			int pitch = 60;
			double velocity = 0.0;
			double releaseVelocity = 0.5;
			int channel = 0;
			bool editable = false;
			bool mute = false;                                // muted, dimmed (#679)
			std::vector<std::string> articulations;           // its attributes (#1112)
			engine::Json expressions = engine::Json::array(); // its expression points (#176), by position
			std::string lyric;                                // its syllable as it is typed (#1860), or empty
			int voice = -1;                                   // 0 soprano to 3 bass, -1 none (chord.assignVoices)
		};

		struct Part
		{
			uint64_t id = 0;
			uint64_t track = 0;
			int64_t start = 0; // project ticks
			int64_t end = 0;
			bool editable = false;
		};

		// What a press in the note display started.
		enum class Gesture : uint8_t
		{
			None,
			Move,
			ResizeStart,
			ResizeEnd,
			Draw,
			Erase,            // the drumstick's press on a note
			ZoomScroll,       // the press on the keyboard's left part (p. 1261)
			HorizontalScroll, // the press on the note display's horizontal scrollbar
			Expression,       // the draw or erase tool in the expression editor (pp. 1310-1311)
			ExpressionSelect, // selecting expression points with a rectangle
			ExpressionMove,   // moving the selected expression points
			ExpressionSmart,  // a smart control on the expression editor's border (p. 1310)
			Select,           // the object selection tool's rectangle, from a press off the notes
			Trim,             // the trim tool's click on a note or drag across several (p. 1215)
			Line,             // the line tool's drag (p. 1213)
			Range,            // the range selection tool's drag, a time range across the note display (pp. 285-289)
			TimeWarp,         // the time warp tool's drag (pp. 1193, 1465-1466)
			SoundOrder,       // the press on a drum sound's pitch moves the sound in the list's order (p. 1234)
		};

		void ProcessEvent(Rml::Event& event) override;
		void press(Rml::Event& event);
		// The note display's context menu, opened on the other right click (reference manual p. 65): it acts on the
		// note clicked (if it isn't selected) or on the selection, without changing the selection. rightPress records
		// what the right click was on and refreshes the menu; updateNoteMenu disables the items that cannot run now;
		// noteMenuAction runs an item's action, noteMenuNotes resolves the notes it acts on, and pastePart is the
		// editable part at the project cursor that Paste lands in. renderNoteMenu fills the Articulations submenu.
		void rightPress(Rml::Event& event);
		void renderNoteMenu();
		void updateNoteMenu();
		// Paste's item alone, for the cursor moving: only when whether Paste can run changes.
		void updatePasteItem();
		void noteMenuAction(const std::string& action, const std::string& value);
		std::vector<const Note*> noteMenuNotes() const;
		const Part* pastePart() const;
		void cutNotes(const std::vector<const Note*>& notes);
		void pasteNotes();
		bool canPasteNotes() const { return m_clipboardNotes > 0 && pastePart() != nullptr; }
		// Whether Delete in the zone acts on a controller lane or the Articulations lane, not on the notes.
		bool onLane(const Rml::Element* zone) const;
		// Whether Cut, Copy and Paste in the zone act on a controller lane, not on the notes.
		bool onControllerLane(const Rml::Element* zone) const;
		static engine::Json copyList(const std::vector<const Note*>& notes);
		void transposeNotes(const std::vector<const Note*>& notes, int semitones);
		void removeNotes(const std::vector<const Note*>& notes);
		void toggleAttributeOn(const std::vector<const Note*>& notes, const std::string& name);
		void askClipboard();
		// The index in m_order of the drum sound row under the mouse's y, the nearest at the ends; with highlight, that
		// row lit as the drop target (SoundOrder).
		int soundRowAt(float y, bool highlight);
		void drag(Rml::Event& event);
		// The selected notes where a move or resize has taken them, at the time and pitch now under m_draggedTo: after
		// every mouse move, when the display shows the project again during the gesture (#1789) and when an in-place
		// editor's range changes during it (#1808).
		void placeDragged();
		void release(Rml::Event& event);
		void doubleClick(Rml::Event& event);
		// The drag on the keyboard's left part (p. 1261): to the right or left it zooms the pitches vertically, up or
		// down it scrolls the note display.
		void zoomScroll(Rml::Event& event);
		// The mouse wheel over the note display scrolls the zoomed stretch horizontally: Shift turns a vertical wheel
		// into one across, a horizontal wheel works without Shift, and the plain vertical wheel scrolls the pitches.
		void wheel(Rml::Event& event);
		// The drag of the horizontal scrollbar's thumb or track moves the zoomed stretch across the parts' range.
		void dragScroll(const Rml::Event& event);
		// Shows and places the horizontal scrollbar: its thumb at the shown stretch's place and size while the view
		// is zoomed in, .off while the whole base range shows and in the in-place editor. Its start and end
		// attributes are the ticks the note display shows.
		void placeScroll();
		// Scales the pitch rows' height that the style sheet gives them by the zoom, and with them the keyboard; at 1
		// the rows have the style sheet's height itself. Without a length to scale the zoom stays 1.
		void setPitchZoom(float zoom);
		// Fills the keyboard element with the keys and the zoom strip, and places each key's top and height in percent
		// of it, wherever the element sits: beside the grid, or in the track list's row (setKeysHost).
		void buildKeys(Rml::Element& keys); // The button went up outside the editor (dragend): the draws, the
											// drumstick's deletion and the keyboard's drag
		// end as in it, a move over another in-place editor's grid drops the notes there, the others end without their
		// effect.
		void releaseOutside(Rml::Event& event);
		// Ends the gesture without its effect: the drawn note goes, the notes go back where they are.
		void cancelGesture();
		// During a gesture the grid and the keyboard's left part are RmlUi drag elements (.in-gesture), whose drag
		// events come wherever the mouse is, also outside the window, and whose dragend comes at the release.
		void dragDuringGesture();
		// The grid of another in-place editor under the element, and its track: where a move's release drops the
		// selected notes (p. 1261); null when the element isn't in one or this editor isn't an in-place one.
		std::pair<Rml::Element*, uint64_t> foreignInPlaceGrid(Rml::Element* hovered) const;
		// A move released over that grid: the selected notes and controller events go to the target track's part at
		// the drop's time, as note.move, which keeps their distances to the pressed note and everything they have;
		// one undo step. A part that gives only controller events sends a note.move with no notes.
		void moveToInPlace(const Rml::Event& event, Rml::Element& grid, uint64_t track);
		// What a press on a note's box starts: a resize near its ends, else a move.
		Gesture edgeGesture(Rml::Element* target, float mouseX) const;
		// The note display's pointer for where the mouse is (docs/features/pointers.md), over the element at the x in
		// the window, with the modifiers held: resize where a press resizes a note, else the tool's.
		void showPointer(Rml::Element& target, float mouseX, HeldModifiers keys);
		// The pitch row under the mouse in the note display (pp. 1203-1204), or -1 outside it or in the drum editor.
		int pitchUnder(const Rml::Element* target, float mouseX, float mouseY) const;
		// The key at the mouse's pitch in the piano keyboard is highlighted (.mouse-pitch), p. 1204.
		void showMousePitch(int pitch);
		void applyMousePitch();
		// Starts drawing a note at the snapped position under the press, as the draw tool's press does.
		void startDraw(double ticks);
		// Takes the drawn note out of the grid, into m_removedDrawn.
		void removeDrawn();
		// Where a note drawn from the ticks pressed starts: the grid's step it falls in, unsnapped with Snap off.
		int64_t drawStart(double ticks, int pitch) const;
		// The draw tool's or the drumstick's note as a drag changes it (pp. 1212, 1241): where it starts, its length,
		// pitch and velocity, and up to where the drumstick repeats it at the grid's lines.
		struct NoteDraw
		{
			int64_t start = 0;
			int64_t length = 0;
			int pitch = 0;
			double velocity = 0.0;
			int64_t repeatTo = 0; // project ticks
		};
		NoteDraw noteDraw(const Rml::Event& event) const;
		// Ends the draw: removes the drawn note and the velocity and inserts the draw's notes.
		void endDraw(const NoteDraw& draw);
		// The line tool in the note display (p. 1213): the press starts the line at the snapped position under it, a
		// note of the length quantize's length; followLine takes it to the mouse, a note every length quantize step
		// from the press to the mouse along the line mode's shape between their rows (with Ctrl or Cmd at the press's
		// row), or in Paint mode a note at the row under the mouse at every step it went over. placeLine shows its
		// notes (.key-note.drawing), endLine inserts them in the pressed part, in one note.add.
		void startLine(double ticks);
		void followLine(const Rml::Event& event);
		// It shows the copies that a move with Alt drags in the same way.
		void placeLine();
		void endLine();
		// Whether the mouse went past the drag threshold from the press.
		bool dragged(const Rml::Event& event) const;
		// The part of the grid the note display shows, its corners in absolute pixels.
		std::pair<Rml::Vector2f, Rml::Vector2f> shownArea() const;
		// The selection rectangle from the press to the mouse while it is dragged, and its release: the notes with any
		// part of their box in it are selected, with Shift at the press added, with Ctrl (Cmd) toggled; the mute tool's
		// rectangle toggles their mute instead.
		void dragRectangle(const Rml::Event& event);
		void selectRectangle(const Rml::Event& event);
		// The range selection tool (pp. 285-289): the band from the snapped press to the mouse while it is dragged,
		// across the whole note display, and its release: the range {start, end} goes to the view (setRange) and every
		// note intersecting it becomes the selection. A click defines the range's start, of length zero.
		void dragRange(const Rml::Event& event);
		void endRange(const Rml::Event& event);
		// Places the range band (.key-editor-range) where the given range lies across the note display, full height,
		// shown; the no-arg one where m_selectionRange is, hidden without one. In placeItems.
		void placeRange(Rml::Element& band, int64_t start, int64_t end);
		void placeRange();
		// The marker lines (#2727, reference manual pp. 422, 425-426): updateMarkers reads which markers the user
		// setting ui.markerLines shows from the project and hands their positions to the controller lanes too;
		// placeMarkers puts a line at each across the note display, in placeItems.
		void updateMarkers();
		void placeMarkers();
		// The time axis' furniture (keyeditortimeline.cpp). The vertical lines of bars, beats and the grid (#2895),
		// which the controller lanes show too; they keep a distance in dp, so they depend on the note display's width.
		void placeGrid();
		float gridWidth() const; // the note display's width in dp, 0 before its layout
		// Places the grid's lines again after snap or the metronome's click patterns changed, in the note display and
		// the controller lanes, and checks the ruler's menu.
		void refreshGrid();
		// The project's click patterns, from project.get's or metronome.changed's metronome settings.
		void takeClickPatterns(const engine::Json& metronome);
		// The ruler over the note display with the locators and the part borders' flags (#2883, #2900): showRuler gives
		// it the time format and the project's time, placeRuler the stretch shown. placeLocators places the locator
		// range in the note display, which shows it only without the part borders (p. 313) and not while the
		// independent track loop is on, which hides the locators in the ruler too (p. 1142).
		void addRuler(Rml::Element& root);
		void showRuler();
		void showRulerMenu();
		void placeRuler();
		void placeLocators();
		// The status line below the toolbar (pp. 1221, 1230): Track Loop Start and Track Loop End while the view's
		// independent track loop is on, in the ruler's time format.
		void showStatusLine();
		void setTimeFormat(const std::string& format, bool primary);
		void setUserFrames(int framesPerSecond);
		bool bordersShown() const { return !m_inPlace && m_view.value("showPartBorders", false); }
		// Where the project cursor and the locators go from the ticks: to the nearest line of the grid with the
		// project's Snap on.
		int64_t snapToProject(double ticks) const;
		// The project cursor (#2880), which the controller lanes follow, and Auto-Scroll.
		void cursorMoved();
		void placeCursor();
		void followCursor();
		void suspendAutoScroll(); // a press in the note display or the lanes while playing (p. 317)
		void chooseAutoScroll(const std::string& choice);
		void showAutoScroll();
		// Shows the ruler while the editor has room for it, a row of notes and the lanes' footer below the info line
		// and the parts' rows, whose number of rows a track's parts add to; true when it changed. Runs after
		// fitStatusLine, whose 20 dp it takes into account where the line shows.
		bool fitRuler();
		// Hides the status line in an editor too low for the note display's row of notes and the lanes' footer below
		// the info line and the parts' rows, and shows it again where the loop is on; true when it changed. As the
		// ruler gives way (fitRuler, #719), and before it, so that the line's room is taken before the ruler judges
		// its own.
		bool fitStatusLine();
		// Sends the selection range to the view (editor.set's range), keeping it shown until the answer comes, as
		// select() does the selection.
		void setRange(std::optional<std::pair<int64_t, int64_t>> range);
		// The view's selection range, or none.
		std::optional<std::pair<int64_t, int64_t>> viewRange() const;
		// The zoom tool (p. 1193, as p. 101) and the horizontal zoom it makes: the note display shows a stretch
		// m_viewLength long from m_viewStart within the base range m_baseFrom to m_baseTo, at least a sixteenth
		// note, and keeps it as the parts change. fitView computes m_from and m_to from them.
		void fitView();
		void showRange(double ticks, double fraction, double length);
		// Above 1 zooms out, so that the ticks stay at the fraction.
		void zoomAround(double factor, double ticks, double fraction);
		// showRange as a step of the zoom history, which scrolling isn't, as in the other editors.
		void zoomStep(double ticks, double fraction, double length);
		// Adds the stretch shown before a zoom, from where and how long, to the zoom history, if another one shows now.
		void recordZoom(const std::pair<int64_t, int64_t>& before);
		// Whether the editor has the tool: the drum editor and an in-place editor leave some out.
		bool hasTool(KeyTool tool) const;
		// Whether Snap is on: the editor's own (p. 1141), or in an in-place editor the project window's (p. 1261).
		bool snaps() const { return m_range ? m_snapSettings.on : m_view.value("snap", true); }
		// Whether positions are free with Ctrl (Cmd) held or not: it switches Snap over for the moment (p. 1213).
		bool snapOff(bool ctrl) const { return ctrl == snaps(); }
		// The selected notes and controller events, which move and copy together (p. 1188).
		std::vector<MidiEvent> selectedEvents() const;
		int64_t partStart(uint64_t part) const;
		// Alt and a drag (p. 1141): copies the selected events where a move would have taken them.
		void copyDragged(int64_t dt, int rows);
		// The time warp tool's release (pp. 1193, 1465-1466): the musical position pressed, snapped, plays at the time
		// under the mouse (tempo.warp), when the drag went past the threshold.
		void endTimeWarp(const Rml::Event& event);
		// A resize with Sizing Applies Time Stretch (pp. 266, 1214): the selected notes' span gets its end (or its
		// start) dt ticks later, and midi.stretch scales the notes, their expression and the selected controller events
		// in it with it, bent by the Stretch Curve setting (#1856). timeStretch gives the span for the selection, the
		// same as no change when nothing is selected or a note would land before its part's start.
		engine::midi::StretchSpan timeStretch(bool end, int64_t dt) const;
		bool stretching(Gesture gesture) const;
		void stretch(bool end, int64_t dt);
		// Sets the given notes' mute through note.set, one command per part, as a single undo step; muteFor gives the
		// mute state each note gets. The mute tool and Edit > Mute/Unmute (#2342) share it, so their note.set steps
		// and the step's undo name are written once.
		void setNotesMute(const std::vector<const Note*>& notes, const std::function<bool(const Note&)>& muteFor);
		// Mutes the unmuted notes and unmutes the muted ones, in one undo step (the mute tool, p. 1139).
		void toggleMute(const std::vector<const Note*>& notes);
		// The trim tool's line from the press to the mouse, with Ctrl (Cmd) vertical, while it is dragged, and its
		// release: a click cuts off the note pressed, a drag every note whose row the line crosses, where it crosses
		// the row's middle; from there on, with Alt up to there (p. 1215).
		void placeTrimLine(const Rml::Event& event);
		void trim(const Rml::Event& event);
		// Plays the pitch at the MIDI velocity on the active track's instrument, as a pressed key of the keyboard
		// does (p. 1204), after ending the pitch played before; without one only ends it.
		void sound(std::optional<int> pitch, int velocity = 100);
		void toolbar(Rml::Element& target);
		void render();
		// Places the parts' boxes, the notes, the step input cursor and the expression editor on the time axis m_from
		// to m_to.
		void placeItems();
		// The expression editor alone, as its gesture changes it.
		void placeExpression();
		// Where a time lies across the grid, 0 at its left edge and 1 at its right (axisFraction).
		double fraction(int64_t ticks) const;
		// The ticks of a pixel of the note display, or 0 before its layout.
		int64_t ticksPerPixel() const;
		// Whether the notes' expression lines or the expression editor show, whose lines fitLines fits.
		bool linesShown() const;
		// fitLines on the note display's box as it is: laidOut when its window's update has just laid it out, which
		// keeps the lines; not when placeItems() places what render() built, maybe for a box of an earlier layout.
		bool refitLines(bool laidOut);
		void renderInfo();
		// Per-note expression (#1512, pp. 1303-1313): the steps of a note's points of the type, as lines at their
		// values in percent of a span of ticks that starts offset ticks before the note. Steps narrower than minimum
		// ticks join the next ones. A color ("#rrggbb") is the expression's Parameter Color, empty for the theme's.
		// The positions in selected, if any, are the expression editor's selected points, marked .selected.
		std::string stepsRml(const engine::Json& points, const std::string& type, int64_t offset, int64_t span,
			int64_t length, int64_t minimum, const std::string& color,
			const std::set<int64_t>* selected = nullptr) const;
		// The label of an expression type: the known expressions' localized names, or a plugin instrument's own
		// name (#1516).
		std::string expressionLabel(const std::string& type) const;
		// The values an expression shows, from the bottom to the top: the known ones' unit, or the plugin's range.
		std::pair<double, double> expressionRange(const std::string& type) const;
		// The expression editor: open on the selected notes, from the first one's start to the last one's end, it
		// shows their points of the view's expressionType.
		void renderExpression();
		std::pair<int64_t, int64_t> expressionSpan() const;
		// Whether the note expression setup of a part's track hides an expression (#2120, p. 1301).
		bool expressionHidden(uint64_t part, const std::string& type) const;
		// The Parameter Color its track's setup gives the expression over a part's notes, or empty (#2120).
		std::string expressionColor(uint64_t part, const std::string& type) const;
		// The draw tool's points or the erase tool's sweep at the mouse in the expression editor.
		void paint(const Rml::Event& event);
		// Ends its gesture: the selected notes it reached get the points it drew in the range it swept, as
		// note.replaceExpression, which keeps the others as the engine has them (#1795).
		void endExpression();
		// A note's points as the gesture in the expression editor changes them: the swept range's points of the
		// type replaced by those drawn there.
		engine::Json edited(const Note& note) const;
		// The points the gesture drew on a note, {position, value} each from the note's start: one where the value
		// changes, not one per mouse position (#1655).
		engine::Json drawn(const Note& note) const;
		// The expression editor's selected points: its current expression's points of the selected notes, identified
		// by part, note and position from the note's start.
		using ExpressionPointKey = std::tuple<uint64_t, uint64_t, int64_t>;
		struct ExpressionBox
		{
			float x = 0.0F; // the area's corner in the window, in pixels
			float y = 0.0F;
			float width = 0.0F;
			float height = 0.0F;
			float ratio = 1.0F; // dp per pixel
			int64_t from = 0;   // the expression editor's span, project ticks
			int64_t to = 1;
		};
		// The points the expression editor's clipboard holds, by source note, in the order their notes appear.
		struct ExpressionClipPoint
		{
			int64_t position = 0;
			double value = 0.0;
		};
		enum class ExpressionSmart : uint8_t
		{
			None,
			TiltLeft,
			CompressLeft,
			ScaleVertically,
			MoveVertically,
			CompressRight,
			TiltRight,
			ScaleAroundRelative,
			ScaleAroundAbsolute,
			Stretch,
		};
		ExpressionBox expressionBox() const;
		bool expressionPointSelected(uint64_t part, uint64_t id, int64_t position) const;
		std::optional<ExpressionPointKey> expressionPointAt(float mouseX, float mouseY) const;
		// The smart control on the editor's border at a point of its area, or None inside it (p. 1310).
		static ExpressionSmart expressionSmartAt(float mouseX, float mouseY, const ExpressionBox& box, bool alt);
		// One-Shot Mode is on, or the edited expression is one-shot only in its plugin (#1516, p. 1309).
		bool oneShotOnly() const;
		bool oneShotActive() const;
		bool horizontalSnap() const { return m_view.value("expressionHorizontalSnap", false); }
		bool hasExpressionSelection() const { return m_expressionOpen && !m_expressionSelected.empty(); }
		bool hasExpressionClipboard() const;
		// Selection, deletion, copying and pasting of the expression editor's points.
		void expressionDragRect(const Rml::Event& event);
		void expressionSelectRect(const Rml::Event& event);
		void expressionMoveDrag(const Rml::Event& event);
		void expressionSmartDrag(const Rml::Event& event);
		void endExpressionSelection(const Rml::Event& event);
		void copyExpressionSelection();
		void deleteExpressionSelection();
		void pasteExpressionSelection();
		std::vector<ExpressionClipPoint> selectedExpressionPoints(const Note& note) const;
		// A note's points as a gesture other than the draw or erase tool in the expression editor changes them.
		engine::Json transformed(const Note& note) const;
		// How far a move of the selected expression points takes them: ticks in time and the change in value.
		std::pair<int64_t, double> expressionMoveDelta() const;
		// Sends one expression editor edit, counting it so that expressionBehind knows when the project lacks it.
		void sendExpressionEdit(const std::string& description, engine::Json commands);
		void scrollToNotes(); // the first scroll, to the middle of the notes, until one succeeds (m_scrolled)
		// The drum editor's: the active track's drum map, the rows' order from it, and the sound list and Map menu.
		const engine::Json* activeMap() const;
		engine::Json activeTrack() const; // as project.get lists it, or an empty object
		// The names of the active track's drum sounds, by pitch: its drum map's, else with the GM Default name list
		// (#1493, p. 1239) General MIDI's, else empty.
		std::vector<std::string> soundNames() const;
		// The drum editor shows its notes as diamonds, unless Show Note Length is on.
		bool diamonds() const { return m_drum && !m_view.value("showNoteLength", false); }
		void updateOrder();
		// Whether the drum sound list shows the pitch: Show Drum Sounds with Events and in Use by Instrument hide
		// sounds, and their notes.
		bool listed(int pitch) const { return m_rowOf.at(static_cast<size_t>(pitch)) >= 0; }
		std::string soundsRml() const;
		void renderDrumMap();
		void drumMapMenu(Rml::Element& target);
		void editSound(int pitch, const std::string& field, const std::string& text);
		// Asks midi.ports once, and again when the ports change (midi.changed), for the drum sound list's Output
		// chooser.
		void askPorts();
		void place(Rml::Element& element, int64_t start, int64_t length, int pitch) const;
		std::string partsRml() const;
		void showSchemeColors(const engine::Json& colors); // ui.eventColors, and the notes in them
		void openColorsSetup(); // the Event Colors menu's Setup (pp. 1134-1136): resources/ui/event-colors.rml
		void noteColors(const std::string& colors, const engine::Json& part, const engine::Json& track,
			int64_t partStart, const TimeContext& time, const std::map<uint64_t, const engine::Json*>& maps,
			const std::vector<std::pair<int64_t, const engine::Json*>>& chords);

		// The note display's point under the mouse: project ticks and pitch.
		std::pair<double, int> at(const Rml::Event& event) const;
		std::pair<double, int> at(float mouseX, float mouseY) const; // the mouse's point in the window, in pixels
		// With a pitch, the drum editor snaps it to its sound's snap while the grid type is drumMap.
		int64_t snap(double ticks, bool off, int pitch = -1) const;
		// How far a gesture moves the pressed note's edge, snapped; a move rows away in the display's order snaps to
		// the snap of the pitch it moves to.
		int64_t delta(Gesture gesture, double ticks, int rows = 0) const;
		int64_t grid(int pitch = -1) const;
		int64_t quantizeGrid() const;                                 // the project's quantize grid (quantize.set)
		static int64_t soundSnap(const engine::Json& map, int pitch); // a drum sound's snap, in ticks
		// The length of new notes of the pitch: with Drum-Map Link its sound's snap.
		int64_t lengthQuantize(int pitch) const;
		// Indicate Transpositions (#1766, reference manual pp. 419, 1260): the semitones the view's transpositions give
		// a part's notes at the ticks, 0 while it is off and in the drum editor. The note display shows each note at
		// its pitch shown, which a drawn note's pitch has under the mouse; edits move the pitch by the rows dragged.
		int transposition(uint64_t part, int64_t ticks) const;
		int shownPitch(const Note& note) const;
		// The pitch rows away from pitch in the display's order, or -1 beyond its ends.
		int shifted(int pitch, int rows) const;
		const Note* note(uint64_t part, uint64_t id) const;
		const Note* noteOf(Rml::Element* element) const;
		// The editable part at the ticks: the active one if it is there, else the first.
		const Part* partAt(int64_t ticks) const;
		bool selected(const Note& note) const;
		std::vector<const Note*> selectedNotes() const;
		// The notes the expression editor shows: the target notes the context menu opened it on, else the selection.
		std::vector<const Note*> expressionNotes() const;

		void select(std::vector<std::pair<uint64_t, uint64_t>> notes);
		// The view's selected notes, parts and notes.
		std::vector<std::pair<uint64_t, uint64_t>> viewSelection() const;
		// The notes the display shows selected as editor.set takes them: those that stay selected keep the view's
		// attributes selected of them on the Articulations lane (#1762).
		engine::Json selectionJson() const;
		// Shows the controller lanes for the view, with the notes the display shows selected: while a click's
		// selection is unanswered, the click's, so that a lane edit acts on those (#1897).
		void showLanes();
		void setView(engine::Json parameters);
		// Sends note.* commands, each {command, parameters}: one alone, several in a history.transaction. done, unless
		// empty, runs with the result. The description is the engine's name for the commands' undo step, such as
		// "Move notes", so that a gesture's step has one name whether it changes one part or several (#2014).
		void edit(const std::string& description, engine::Json commands,
			std::function<void(const engine::Result&)> done = {});
		// Whether the project shown may lack an edit that the expression editor sent: one is out, or the last one that
		// changed points was answered after the read of the project shown. An edit that changed nothing isn't missing.
		bool expressionBehind() const;
		// Notes at the starts and pitches, each of the length, at the view's insert velocity unless one is given.
		void addNotes(const Part& part, const std::vector<std::pair<int64_t, int>>& starts, int64_t length,
			std::optional<double> velocity = std::nullopt);
		void editInfo(const std::string& field, const std::string& text);
		void enterLyrics(const Note& first, const std::string& text);
		// The articulation map of a note's track, or null.
		const engine::Json* articulationMap(const Note& note) const;
		// The info line's pop-up menu of the attributes (#1580, p. 1290): an attribute chosen goes to every selected
		// note of a track with the first selected note's map in place of its group's, or goes from them where the first
		// selected note has it.
		void chooseAttribute(const std::string& name);

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_root;
		// The piano keyboard beside the grid, or in the track list's row for an in-place editor (setKeysHost), and
		// its host there: the .track-keyboard element in the track's row.
		Rml::ObserverPtr<Rml::Element> m_keys;
		Rml::ObserverPtr<Rml::Element> m_keysHost;
		std::string m_keysRml;                 // the keys and the zoom strip, for a host beside the grid
		std::pair<double, double> m_keysPlace; // the host's top and height as last set, dp
		std::string m_name;
		std::string m_menuSuffix; // menuIdSuffix's
		bool m_drum = false;
		bool m_inPlace = false;
		AutoScroll m_autoScroll; // the user setting ui.editorAutoScroll
		bool m_autoScrollSuspended = false;
		std::function<bool()> m_linkOn;
		std::function<void()> m_linkToggle;
		std::function<void()> m_viewChanged;
		std::function<void()> m_shown;
		bool m_linking = false; // applying the project window's range: don't report it back
		std::unique_ptr<EditorRuler> m_ruler;
		std::unique_ptr<PartBorders> m_borders;
		Rml::ObserverPtr<Rml::Element> m_statusLine; // the key and drum editors' status line
		TimeContext m_time;                          // the project's, read once per show
		float m_gridWidth = 0.0F; // the note display's width in dp that placeGrid placed the lines for
		std::function<void()> m_drumMapSetup;
		KeyTool m_tool = KeyTool::ObjectSelection;
		std::vector<int> m_order;                      // the pitches of the rows, from the top
		std::vector<int> m_rowOf;                      // each pitch's row, -1 for one the drum sound list doesn't show
		std::string m_soundsRml;                       // the drum sound list as last set
		engine::Json m_ports = engine::Json::object(); // the midi.ports answer, for the Output chooser
		bool m_portsAsked = false;
		engine::Json m_keyNames;           // the view's soundNames that the key editor's keys show
		std::string m_mapMenuRml;          // the Map menu as last set
		std::string m_articulationMenuRml; // the info line's attributes menu as last set
		engine::Json m_project = engine::Json::object();
		engine::Json m_view = engine::Json::object();
		std::vector<Part> m_parts;
		std::vector<Note> m_notes;
		std::vector<std::pair<uint64_t, uint64_t>> m_selection;
		// The info line's subject (renderInfo): whether it shows a selected controller event of a lane (p. 1181)
		// rather than the selected notes, told by which of the view's selections changed last.
		bool m_infoControllers = false;
		bool m_infoSeen = false;
		bool m_infoShowing = false; // renderInfo sets the fields, not the user changing them
		engine::Json m_infoLastNotes = engine::Json::array();
		engine::Json m_infoLastControllers = engine::Json::array();
		int m_selectionsOut = 0; // select()'s editor.set commands not answered yet: show() keeps m_selection then
		int64_t m_from = 0;      // the notes' time axis, project ticks: what the note display shows
		int64_t m_to = 1;
		int64_t m_baseFrom =
			0; // the range the note display fits before the zoom: the parts', or the in-place editor's given one
		int64_t m_baseTo = 1;
		int64_t m_viewStart = 0; // the horizontal zoom: from where, and how long, 0 for the whole base range
		int64_t m_viewLength = 0;
		std::vector<std::pair<int64_t, int64_t>> m_zoomUndo; // the zoom history: from where, and how long
		std::vector<std::pair<int64_t, int64_t>> m_zoomRedo;
		// The project's snap and nudge settings, from project.get or the events that change them, and
		// EngineBinding::handed() when the last of those came.
		engine::SnapSettings m_snapSettings; // for an in-place editor's Snap and a nudge grid linked to the snap grid
		engine::NudgeSettings m_nudgeSettings;
		engine::metronome::PatternTable m_clickPatterns; // the project's, for the grid line emphasis (p. 320)
		uint64_t m_snapHanded = 0;
		uint64_t m_nudgeHanded = 0;
		std::optional<std::pair<int64_t, int64_t>> m_range;          // setTimeRange's
		std::optional<std::pair<int64_t, int64_t>> m_selectionRange; // the view's range, as the range tool made it
		int m_rangesOut = 0;    // setRange's editor.set commands not answered yet: show() keeps m_selectionRange then
		int64_t m_warpFrom = 0; // the time warp tool's press, snapped, project ticks
		const time::TempoMap* m_tempo = nullptr; // and its tempo map
		bool m_scrolled = false;
		std::string m_notesRml; // the notes' elements as last set
		// The notes' colors that the Event Colors menu chooses (pp. 1133-1134), by part and note: none for the style
		// sheets' color.
		std::map<std::pair<uint64_t, uint64_t>, std::string> m_noteColors;
		engine::Json m_schemeColors = engine::Json::object(); // ui.eventColors: the schemes' color palettes
		// A plugin instrument's own note expression (#1516): its type name (plugin<id>), name and range.
		struct PluginExpression
		{
			std::string type;
			std::string name;
			std::string shortName;
			double minimum = 0.0;
			double maximum = 1.0;
			bool oneShot = false; // taken once for a note, so One-Shot Mode is always on for it
		};
		std::vector<PluginExpression> m_pluginExpressions;              // the view's noteExpressions
		std::string m_expressionRml;                                    // the expression editor's lines as last set
		std::set<std::pair<uint64_t, std::string>> m_hiddenExpressions; // by part, as its track's setup hides them
		// By part and expression, the Parameter Colors of its track's setup (#2120).
		std::map<std::pair<uint64_t, std::string>, std::string> m_expressionColors;
		std::string m_expressionItems; // Parameter Selection's items as last set

		Gesture m_gesture = Gesture::None;
		std::pair<double, int> m_pressedAt;
		float m_pressedX = 0.0F;                            // the mouse's x at the press, in pixels
		int m_orderPitch = 0;                               // the drum sound that SoundOrder moves
		float m_pressedY = 0.0F;                            // the mouse's y at the press, in pixels
		std::optional<Note> m_pressed;                      // the note pressed, as it was
		std::optional<std::pair<float, float>> m_draggedTo; // the mouse at a move's or resize's last move, in pixels
		bool m_snapOff = false;
		bool m_copy = false;            // Alt (Opt) held at a move's press: it copies the events
		std::vector<NoteDraw> m_copies; // the notes that such a drag shows at the mouse
		bool m_pressShift = false;      // Shift held at the press
		bool m_pressCtrl = false;       // Ctrl (Cmd) held at the press
		bool m_dragged = false;     // a drag event came since the press: the mouse leaving the window keeps the gesture
		float m_pitchZoom = 1.0F;   // the pitch rows' scale, which the keyboard's left part drags (p. 1261)
		float m_zoomStart = 1.0F;   // m_pitchZoom at the press
		float m_scrollStart = 0.0F; // the note display's scroll top at the press, in pixels
		bool m_zoomDrag = false;    // the drag went past the threshold
		int64_t m_hscrollFrom = 0;  // the shown ticks when a drag of the horizontal scrollbar started
		Rml::ObserverPtr<Rml::Element> m_drawn; // the note a draw drags out
		// The drawn note taken out of the grid, kept until the next one goes: the mouse event that ends the draw may
		// have it as its target, which the listeners after this one still read.
		Rml::ElementPtr m_removedDrawn;
		NoteDraw m_draw; // as the drag has it now; the line's start, step, pressed pitch and velocity
		// The line tool's notes as the drag has them: start and pitch; their rows by step from the line's start, and
		// the step the mouse was at last, for Paint mode.
		std::vector<std::pair<int64_t, int>> m_line;
		std::map<int64_t, int> m_lineRows;
		int64_t m_lineTo = 0;
		std::vector<Rml::ElementPtr> m_removedLine;         // the line's notes taken out, kept as m_removedDrawn
		double m_drawnFrom = 0.0;                           // the mouse's ticks at the press that started it
		std::optional<std::pair<uint64_t, int>> m_sounding; // the channel and pitch of the key pressed
		Rml::ObserverPtr<Rml::Element> m_document;          // ends the key's pitch on a release anywhere in it
		// the length quantize menu, the line tool's menu, the toolbox, then the drum editor's Map, Pitch Visibility
		// Options, Grid Type and Names menus
		std::vector<Rml::ObserverPtr<Rml::Element>> m_menus;
		Rml::ObserverPtr<Rml::Element> m_noteMenu;
		Rml::ObserverPtr<Rml::Element> m_noteArticulations;
		std::vector<std::pair<uint64_t, uint64_t>> m_noteMenuTarget; // part, note the menu acts on
		std::pair<double, int> m_noteMenuAt;                         // the right click's ticks and pitch
		std::optional<std::pair<uint64_t, uint64_t>> m_noteMenuNote; // the note clicked, for the expression editor
		int64_t m_clipboardNotes = 0;                                // the notes on the lane clipboard
		int64_t m_clipboardControllers = 0;                          // the controller events on it
		bool m_pasteEnabled = false;                                 // whether the note menu shows Paste enabled
		std::unique_ptr<Toolbox> m_toolbox;
		std::string m_lineMode = "line"; // the line tool's (#128)
		bool m_stretch = false;          // the object selection tool's Sizing Applies Time Stretch (#1856)
		double m_stretchCurve = 0.0;     // its accelerando (below 0) or ritardando, editing.stretchCurve
		std::unique_ptr<ControllerLanes> m_lanes;
		float m_mouseX = 0.0F; // the last mouse move's x in the window, for showPointer while the mouse rests
		int m_mousePitch = -1; // the note display's pitch under the mouse, for the keyboard's highlight (p. 1204)
		bool m_expressionOpen = false;                                 // the expression editor (p. 1308)
		std::pair<uint64_t, uint64_t> m_expressionNote;                // the note double-clicked to open it: part, id
		std::vector<std::pair<uint64_t, uint64_t>> m_expressionTarget; // the notes it edits, empty for the selection
		float m_expressionWide = 0.0F;       // the grid's width placeExpression placed it for, which fitLines follows
		std::map<int64_t, double> m_painted; // the draw tool's points in it, project ticks
		double m_paintedValue = 0.0;         // its last value drawn, for One-Shot Mode
		int64_t m_paintFrom = 0;             // the range it swept, project ticks
		int64_t m_paintTo = -1;
		std::set<ExpressionPointKey> m_expressionSelected;                   // the expression editor's selected points
		std::vector<std::vector<ExpressionClipPoint>> m_expressionClipboard; // copied points, by source note
		ExpressionSmart m_expressionSmart = ExpressionSmart::None;           // the smart control being dragged
		int64_t m_expressionAnchor = 0;     // the absolute tick of the point pressed, for Horizontal Snap
		bool m_expressionConstrain = false; // Ctrl/Cmd held while moving or smart-editing: one direction only
		uint64_t m_read = 0;                // show()'s read
		uint64_t m_expressionEdits = 0;     // the expression editor's edits sent
		uint64_t m_expressionAnswered = 0;  // and answered
		uint64_t m_expressionChanged = 0;   // EngineBinding::handed() at the last answer that changed points, 0 before
		int64_t m_linesPixel = -1;          // the ticks per pixel the notes' expression lines were built with
		bool m_linesKept = false;           // an update laid the notes' lines out with those ticks (refitLines)
		int m_userFramesPerSecond = 30;     // transport.userFramesPerSecond
		bool m_userFramesKnown = false;     // changed since it was asked for
		MarkerLineMode m_markerMode{};      // ui.markerLines, the active marker track's until read
		bool m_markerModeKnown = false;     // changed since it was asked for
		std::vector<int64_t> m_markerTicks; // where the marker lines are, project ticks in timeline order
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it's gone
	};

	const char* keyToolName(KeyTool tool);
	std::optional<KeyTool> keyToolFromName(const std::string& name);
	// What the ids of an editor view's menus end with, so that several editors share a document: nothing for lower
	// and window, -inPlace-<track> for an in-place editor (#131), whose menus are in the project window's document
	// with the lower zone's and each other's.
	std::string menuIdSuffix(const std::string& view);
}
