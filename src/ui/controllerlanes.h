// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/controllernames.h"
#include "ui/editorgrid.h"
#include "ui/enginebinding.h"
#include "ui/timeformat.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <array>
#include <bitset>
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

namespace gnubase::time
{
	class TempoMap;
}

// The controller lanes (#128, reference manual pp. 1157-1188): docs/features/controller-lanes.md describes them.
namespace gnubase::ui
{
	class StringTable;

	// A controller event's value 0-1 in MIDI 1.0's units, as the list editor's cells and the key editor's info line
	// show them (docs/features/list-editor.md): controllers and pressure 0-127, pitch bend -8192 to 8191, a
	// registered or assignable controller's 14-bit data entry 0-16383.
	int64_t controllerValueMidi1(double value);
	int64_t pitchBendValueMidi1(double value);
	int64_t parameterValueMidi1(double value);

	// Whether controller events of the type have a curve type, step or ramp (reference manual pp. 1181-1182): the
	// continuous controllers, pitch bend, channel pressure, poly pressure and registered and assignable controllers.
	bool controllerTypeCanCurve(const std::string& type);

	// Fills the key editor's controller display: a lane per entry of the editor view's lanes, each showing the notes'
	// velocities, off velocities, play probabilities or velocity variances as bars, or controller events of a type
	// as steps, under the note display and on its time axis; a menu per lane to change its type, select its events,
	// remove it and apply or reset play probability and velocity variance; a context menu that a right click below a
	// lane's name opens, to add lanes and remove that one (reference manual p. 1261); and buttons for the Create
	// Controller Lane
	// and Controller Lane Setup menus, with the lane presets of the user setting ui.controllerLanePresets. The key
	// editor's tool edits the lanes: Object Selection selects controller events and drags values, and drags a selection
	// rectangle on a lane that opens the controller event editor with its smart controls (p. 1187), Draw paints values
	// and events, Erase removes events, Line draws in its mode with controller.line. The context menu that a right
	// click below a lane's name opens also cuts, copies and pastes the selected events, with controller.cut,
	// controller.copy and controller.paste (reference manual p. 1160). Every edit goes to the engine.
	// Use it on the UI thread; the binding must outlive it.
	class ControllerLanes final : private Rml::EventListener
	{
	public:
		ControllerLanes(EngineBinding& binding, const StringTable& strings, Rml::Element& root, std::string view);
		~ControllerLanes() override;
		ControllerLanes(const ControllerLanes&) = delete;
		ControllerLanes& operator=(const ControllerLanes&) = delete;
		ControllerLanes(ControllerLanes&&) = delete;
		ControllerLanes& operator=(ControllerLanes&&) = delete;

		// The project, the editor view and the time axis of the note display, project ticks. Keeps the view and the
		// parts it shows, not the whole project. With shown, by pitch, only the notes of the pitches it has (the drum
		// sounds the drum editor's list shows).
		void show(const engine::Json& project, const engine::Json& view, int64_t from, int64_t to,
			const std::vector<bool>& shown = {});
		// Only another time axis: moves the bars and steps shown. With a tempo map, which must outlive the lanes or
		// the next call, the axis is linear in seconds (ui/timeformat.h, axisFraction).
		void setRange(int64_t from, int64_t to, const time::TempoMap* tempo = nullptr);
		// The marker lines across every lane (reference manual pp. 422, 425-426), at these project ticks: the key
		// editor tells the lanes where the markers its user setting ui.markerLines shows are, as it draws them in the
		// note display. They take no mouse input.
		void setMarkers(std::vector<int64_t> ticks);
		// The note display's lines of bars, beats and the grid (#2895), which the lanes show from the next show or
		// setRange on.
		void setGrid(EditorGrid grid) { m_gridLines = std::move(grid); }
		// The key editor's tool by name (keyToolName) and the line tool's mode: line, parabola, sine, triangle, square
		// or paint.
		void setTool(std::string tool, std::string lineMode);
		// Whether the editor's Snap is on, asked at a press: Ctrl (Cmd) held then switches it over, as in the note
		// display (reference manual pp. 1186, 1213). Without it Snap is on.
		void setSnap(std::function<bool()> on) { m_snaps = std::move(on); }
		// What the lanes' values at the project cursor follow while playing (Engine::playbackPosition, p. 1166).
		void setPlaybackPosition(std::function<int64_t()> read);
		// The project cursor in project ticks, as the lanes follow it (transport.changed, and the playback position
		// while playing): where the note context menu's Paste goes.
		int64_t cursorTicks() const { return m_time.tempo.toTicks(m_cursor, m_time.sampleRate); }
		bool playing() const { return m_playing; }
		// Called when the project cursor moves and when playback starts or stops.
		void setCursorChanged(std::function<void()> changed) { m_cursorChanged = std::move(changed); }
		// Acoustic Feedback for velocity edits (reference manual p. 1259): while the view has acousticFeedback on, a
		// gesture on the velocity lane calls it with the pitch and MIDI velocity of the note it edits, whenever they
		// change, and with no pitch once it ends. The key editor plays them as its own feedback.
		void setFeedback(std::function<void(std::optional<int> pitch, int velocity)> feedback)
		{
			m_feedback = std::move(feedback);
		}

		// The in-place editor's lane headers sit in its track's row of the track list, under the keyboard (#1766,
		// reference manual p. 1259), not in the editor: host is the row's .track-lane-headers, which this fills with a
		// header per lane, at its lane's height, and hears their presses and menus from. The headers in the editor
		// itself take no width then (headers-out), so that the lanes' areas span their lanes under the grid. null
		// takes the headers back into the editor. The host must outlive the lanes or be reset with null.
		void setHeaderHost(Rml::Element* host);
		// The name a lane's header shows for a controller type and number, such as "Modulation (CC 1)", "Vibrato (CC
		// 1)" for a controller the user named (#1870) or "Pitchbend" (p. 1161): the name of the MIDI device that the
		// active part's track names goes before the global one. The key editor's info line's Type field shows it too
		// (p. 1181).
		std::string displayName(const std::string& type, int number) const;
		// Places the headers in their host as the lane list is now: the host's top and height in the row, as the
		// list's, and each header at its lane's height, scrolled with the list. Call it once a frame while a host is
		// set.
		void placeHeaders();
		// The lanes' element, a focus zone in the key editor's: a press on a lane of controller events gives that lane
		// the keyboard focus, and Cut, Copy and Paste then act on its controller events, not the notes (reference
		// manual pp. 1160, 1189, #2866). A press on a note lane leaves the keys to the notes.
		const Rml::Element* zone() const { return m_root.get(); }
		// Whether the lane that a press gave the keyboard focus, now or before a menu took it, shows controller events
		// that Paste can put on it. Not the Articulations lane, on which nothing pastes.
		bool controllerLaneFocused() const { return pasteLane() != nullptr; }
		bool hasSelection() const { return !m_controllerSelection.empty(); }
		// Whether a lane has the keyboard focus so, a lane of controller events or the Articulations lane.
		bool laneFocused() const { return keyLane() != nullptr; }
		// Delete with a lane focused: removes the selected controller events of every part, or on the Articulations
		// lane its selected directions and attributes, not the notes (p. 1289), in one undo step.
		void removeSelected();
		bool canRemove() const;
		// With the Dynamics lane focused, moves the selected dynamics events through the list of symbols, up toward
		// louder ones (p. 1178). False with another lane or none.
		bool stepDynamics(int steps);
		// The selected controller events, to the lane clipboard.
		void cutSelected();
		void copySelected();
		// The lane clipboard, on the lane with the keyboard focus at the project cursor.
		void paste();
		// Whether an editable part is at the project cursor for paste.
		bool canPaste() const { return partAt(cursorTicks()) != nullptr; }
		// After the update of the root's window: keeps the lane list that the divider sized to what the editor now
		// leaves the note display's minimum (#2749), the view's lanesHeight unchanged. True when it changed the
		// list's height, so that the window updates again.
		bool fit();

	private:
		struct Part
		{
			uint64_t id = 0;
			int64_t start = 0; // project ticks
			int64_t end = 0;
			bool editable = false;
			engine::Json json;     // the part as project.get lists it
			uint64_t map = 0;      // its track's articulation map, 0 for none
			uint64_t track = 0;    // its track, for the pitchbend lane's grid settings (#737)
			engine::Json grid;     // the track's pitchbendGrid, as track.set takes it
			bool dynamics = false; // whether the track's dynamics mapping is active (#737)
		};

		// A bar or step of a lane: a note's value or a controller event's, 0 to 1 from the lane's bottom to its top.
		struct Item
		{
			uint64_t part = 0;
			uint64_t id = 0;
			int64_t start = 0; // project ticks
			int64_t end = 0;   // controller events: the next event of the lane, or the part's end
			double value = 0.0;
			int channel = 0; // controller events' MIDI channel
			bool editable = false;
			bool selected = false;
			std::string color;  // a sound slot's color, empty for the theme's
			bool muted = false; // a controller event's mute, which playback skips
			// A controller event that ramps from the one before it on its lane (reference manual pp. 1181-1182): that
			// event's start and value, for the line between them.
			bool ramp = false;
			int64_t rampFrom = 0;   // project ticks
			double rampValue = 0.0; // the value at rampFrom
			double bend = 0.0;      // the ramp's curve, -1 to 1 (p. 1182), which the handle bends
			bool dragged = false;   // its handle's drag previews a bend: its line is in pieces, also while straight
			// The handle between the event and the one before it that double-clicking changes the curve type of
			// (p. 1181): their positions and values place it halfway between them.
			bool curveHandle = false;
			int64_t curveFrom = 0;       // project ticks of the event before
			double curveFromValue = 0.0; // its value
			// What a SysEx or dynamics event shows: its bytes or its symbol. The braced inits that leave it out need
			// the initializer, or GCC and Clang warn. NOLINTNEXTLINE(readability-redundant-member-init): see above
			std::string text{};
		};

		struct Lane
		{
			std::string type;
			int number = 0;
		};

		enum class Gesture : uint8_t
		{
			None,
			Value,   // drags the values of the pressed item, and of the selected ones with it
			Paint,   // paints values or events
			Line,    // draws a line in the line tool's mode
			Range,   // drags the selection rectangle on a lane, which opens the controller event editor (p. 1187)
			Smart,   // drags one of the controller event editor's smart controls (p. 1187)
			Divider, // drags the divider between the note display and the lanes (p. 1158), which sizes the lanes
			Bend,    // drags the handle on a ramp, which bends it into a curve (p. 1182)
		};

		// A rectangle on a lane: positions in project ticks and values from 0 to 1, the lane's bottom to its top. The
		// selection rectangle a drag draws, and the range the controller event editor works on.
		struct Rectangle
		{
			int64_t from = 0;
			int64_t to = 0;
			double valueFrom = 0.0;
			double valueTo = 1.0;
		};

		void ProcessEvent(Rml::Event& event) override;
		void press(Rml::Event& event);
		void begin(Rml::Event& event);
		// Ends the gesture without its effect.
		void cancel();
		// Hears the mouseup and, in the capture phase, the mousedown in every document of the root's window while a
		// gesture goes on, or stops hearing them.
		void listen(bool on);
		void drag(Rml::Event& event);
		// The editable note that starts nearest to the ticks in their cell of the quantize grid: bars are thin.
		std::optional<Item> noteNear(const Lane& lane, double ticks) const;
		// Sounds the note at the velocity lane's value (setFeedback), or with no note nothing new.
		void feedback(const std::optional<Item>& note, double value);
		void endFeedback();
		void release(Rml::Event& event);
		void menuItem(Rml::Element& menu, Rml::Element& item);
		// The menus' ids and items, in m_menus' order; the setup and pitch menus' are render's.
		std::array<std::pair<const char*, std::string>, 7> menus() const;
		// The pitch of the first selected note, if it's in a part shown.
		std::optional<int> selectedPitch() const;
		// The menus without the controllers of ui.hiddenControllers and with those of ui.parameterControllers (p.
		// 1165), from the settings' values by key; a setting not among them stays.
		void setControllers(const engine::Json& values);
		// Fills the menus again, as the hidden controllers, the names or the track's device changed them.
		void refreshMenus();
		void followPlayback(); // watches the playback position while playing
		// A dialog of the resource folder, not shown yet, or null with a warning when it doesn't load.
		Rml::ElementDocument* loadDialog(const char* file) const;
		void placeCursor();    // the project cursor over the lanes (#2880), but in the in-place editor
		void openPresetDialog(const char* file);
		// Set up Dynamic Mapping (p. 1178) for the track whose settings the lanes show, and a SysEx event's MIDI SysEx
		// Editor (p. 1258): dialogs that send their changes themselves. A new project closes them, whose ids are
		// others.
		void openEventDialog(const char* file, const std::vector<std::pair<std::string, std::string>>& attributes);
		void openDynamicsSetup();
		void dialogEvent(Rml::Event& event);
		// The pitchbend lane's controls (reference manual pp. 1174-1175): Snap Pitchbend Events toggles the track's
		// snap with track.set, and Set up Grid opens the Grid Settings pane (pitchbend-grid-settings.rml) for the
		// track, whose OK sends its fields with track.set.
		void toggleSnap();
		void openGridDialog();

		void render();
		// The lane menus' rhombus (pp. 1161-1162): .has-events on the items of the controllers that have events in the
		// shown parts, and on the submenus' items that hold one.
		void markEvents();
		// Each lane's value at the project cursor under its name (p. 1166), as the info line shows values: the last
		// event or note at or before the cursor in the part there, none outside the parts.
		void showValues();
		std::string valueAt(size_t lane, int64_t cursor) const;
		// The lane list's height that the divider set (p. 1158), dp: the view's lanesHeight, 0 for the stylesheet's.
		void placeDivider(int height);
		// The lane list's height, dp, for a drag of the divider that is at the event's mouse now.
		int dividerHeight(const Rml::Event& event) const;
		// The most the lane list can have, dp: what the editor has less its other rows and the note display's minimum.
		int maxHeight() const;
		// What the editor leaves the lane list when the note display keeps its minimum, dp: below 1 when the editor
		// has no room for both that and the lanes' footer.
		int room() const;
		// The Articulations lane's area (#1112, pp. 1287-1289): the sound slots lane, then a row per articulation of
		// laneMap with its directions and attributes. Its items, in the order of the area's rows, go into items.
		std::string articulationArea(std::vector<Item>& items) const;
		// The map whose articulations the Articulations lane shows: the active part's track's, else the first one's.
		const engine::Json* laneMap() const;
		// A press on the Articulations lane: the object selection tool selects the direction or the attribute pressed
		// with its note, the draw tool adds the row's articulation where it is pressed or removes the one pressed, the
		// erase tool removes it, the mute tool mutes or unmutes it (#1684). The lane takes the keyboard focus.
		void pressArticulation(Rml::Event& event);
		void selectArticulation(const Rml::Element* item, bool add);
		void muteArticulation(const Rml::Element* item);
		// The mute tool on the lane (#2454, reference manual p. 1255): a click on an event, or a rectangle from beside
		// them, toggles the mute of the controller events it hits, the events of several parts in one undo step.
		void muteControllers(const std::vector<Item>& targets);
		// Whether a note's attribute shows selected on the lane: its note is selected, and the attribute is one pressed
		// on the lane, or none of the note's was.
		bool attributeSelected(uint64_t part, uint64_t note, const std::string& name) const;
		// The commands that remove the Articulations lane's selected directions and attributes, none without any.
		engine::Json articulationRemovals() const;
		// A press on a lane of events without a value, SysEx or dynamics (pp. 1158, 1177), after begin found the event
		// pressed: the draw tool adds one at the quantize grid, the others work as on the lanes with values.
		void addSymbol(const Lane& lane);
		// Moves a dynamics event through the list of symbols by steps, and with a selected one every selected one, each
		// from its own symbol (p. 1177).
		void moveDynamics(const Item& pressed, int steps);
		// The dynamics event that an element is or is in, on the Dynamics lane of an editable part.
		std::optional<Item> dynamicsAt(Rml::Element* element) const;
		// The direction or dynamics event whose pop-up menu opens (pp. 1177, 1290), none for another element.
		void directionMenu(const Rml::Element* direction);
		// The Articulations lane's controls: collapseGroups, expandGroups and soundSlots (pp. 1287-1288).
		void articulationControl(const std::string& action);
		// Gives the lane the keyboard focus, or no lane: none for a note lane.
		void focusLane(std::optional<size_t> lane);
		// The state class .focused of the lane that has the keyboard focus (p. 100), which the themes frame.
		void showKeyLane();
		// The groups of the lane's map collapsed into a row each (p. 1287), by index.
		std::set<int> collapsedGroups() const;
		void setCollapsedGroups(const std::set<int>& groups);
		void placeItems();                           // the bars and steps of m_items on the time axis
		void placeMarkers(Rml::Element& area) const; // and the marker lines across the lane
		std::vector<Item> items(const Lane& lane) const;
		// The lane under the event's target and the point in its area: project ticks and a value from 0 to 1.
		std::optional<size_t> laneAt(Rml::Element* target) const;
		std::pair<double, double> at(const Rml::Event& event, size_t lane) const;
		int64_t snap(double ticks, bool off) const;
		int64_t cell(double ticks, int64_t step) const; // the start of the step the ticks are in
		int64_t grid() const;
		int64_t lengthQuantize() const;
		// The editable part at the ticks, the active one first; with a map, only the parts whose track has it.
		const Part* partAt(int64_t ticks, const engine::Json* map = nullptr) const;
		const engine::Json* partJson(uint64_t id) const;
		bool noteSelected(uint64_t part, uint64_t note) const;
		// The MIDI channel that a lane's new events in a part get: that of its first event from one position to another
		// (project ticks), or else its first event in the part, or else 0. Lanes show the events of every channel.
		int laneChannel(const Lane& lane, const Part& part, int64_t from, int64_t to) const;

		// Edits: the field a note lane changes from a display value, and the change of a controller event to one.
		static engine::Json noteChange(const Lane& lane, uint64_t note, double value);
		static engine::Json controllerChange(const Lane& lane, uint64_t controller, double value);
		static engine::Json laneSpec(const Lane& lane);
		void edit(const std::string& description, engine::Json commands);
		engine::Json selectedCopies() const; // the selected controller events, as controller.copy takes them
		void pasteOn(const Lane& lane, bool origin);
		const Lane* keyLane() const;   // laneFocused's lane, or null
		const Lane* pasteLane() const; // controllerLaneFocused's lane, or null
		void setLanes(const std::vector<Lane>& lanes);
		void setView(engine::Json parameters);
		void finishValue(size_t lane, double value);
		// A ramp's line is one straight piece, or with a bend pieces along the curve; its value at a share of the way
		// from the event before it (p. 1182).
		static int rampSegments(const Item& item);
		static double rampAt(const Item& item, double share);
		// A drag of the handle on a ramp (p. 1182) moved its middle to where the mouse went: the event's bend.
		void finishBend(size_t lane, double value);
		std::optional<double> bentBy(double value) const; // the bend a drag to value gives the pressed ramp
		void showBend(std::optional<double> bend);
		void finishPaint(size_t lane);
		// The line tool (p. 1186): controller.line in its mode from where the drag started to where it ended, with
		// the modifier keys the drag held shaping the curve; reverse is Ctrl (Cmd) at the release, for the parabola.
		void finishLine(size_t lane, const std::pair<double, double>& end, bool snapOff, bool reverse);
		// Whether a move with these modifiers held shapes the line tool's curve (p. 1186), so that it doesn't set
		// the line's end: Alt (Opt) moves the whole curve, Shift the parabola's exponent, Ctrl (Cmd) a periodic
		// curve's phase and Shift+Ctrl its pulse. Shift alone on a periodic curve sets its period and still moves
		// the end.
		bool lineShapes(bool ctrl, bool alt, bool shift) const;
		// A drag from beside the events drew the selection rectangle (p. 1187): the lane's events inside it become the
		// controller selection, and with any of them the controller event editor opens over the rectangle. A click
		// beside the events deselects them.
		void finishRange(size_t lane, const std::pair<double, double>& end, bool snapOff);
		void openEditor(size_t lane, const Rectangle& rectangle);
		void closeEditor();
		// Whether the controller event editor still has selected events of its lane in its range: the selection or the
		// lanes may have changed under it.
		bool editorValid() const;
		// A drag of one of the editor's smart controls sends controller.transform for the selected events of the
		// editor's range, one command per part in one undo step.
		void finishSmart(size_t lane, const std::pair<double, double>& end);
		// The smart control a handle of the editor stands for, with Alt (Opt) as the manual has it (p. 1187).
		static std::string smartMode(const std::string& handle, bool alt);

		EngineBinding& m_binding;
		const StringTable& m_strings;
		ControllerNames m_names; // the names of MIDI controllers (#1870)
		std::string m_device;    // the MIDI device of the track whose names the lanes show: the active part's track's
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_headerHost; // the .track-lane-headers in the track list's row, if any
		std::string m_headersRml;                    // the headers as last set into the host
		std::pair<double, double> m_headersPlace;    // the host's top and height as last set, dp
		std::string m_name;
		std::string m_menuSuffix; // menuIdSuffix's (ui/keyeditor.h)
		std::string m_tool = "objectSelection";
		std::string m_lineMode = "line";
		engine::Json m_view = engine::Json::object();
		int64_t m_grid = 0; // the project's quantize grid, ticks
		// The pitchbend lane's semitones grid of the active part's track, else the first part's (#737, pp. 1173-1176).
		engine::Json m_pitchbendGrid = engine::Json::object();
		uint64_t m_gridTrack = 0;
		bool m_dynamicsActive = false; // whether that track's dynamics mapping is
		std::vector<Part> m_parts;
		std::map<uint64_t, engine::Json> m_maps;                 // the project's articulation maps by id
		std::map<uint64_t, size_t> m_partIndex;                  // m_parts by id
		std::set<std::pair<uint64_t, uint64_t>> m_noteSelection; // the view's selection: parts and notes
		std::set<std::pair<uint64_t, uint64_t>> m_controllerSelection;
		std::vector<Lane> m_lanes;
		int64_t m_from = 0;
		int64_t m_to = 1;
		const time::TempoMap* m_tempo = nullptr; // setRange's
		std::vector<int64_t> m_markers;          // setMarkers'
		EditorGrid m_gridLines;                  // setGrid's
		std::string m_rml;                       // the lanes' elements as last set
		std::vector<std::vector<Item>> m_items;  // each lane's bars or steps as last rendered
		engine::Json m_presets = engine::Json::array();
		bool m_presetsKnown = false;
		std::bitset<128> m_hidden; // the controllers ui.hiddenControllers hides
		bool m_hiddenKnown = false;
		engine::Json m_parameterControllers = engine::Json::object(); // ui.parameterControllers
		bool m_parametersKnown = false;
		std::string m_newControllerEvents = "step"; // midi.newControllerEvents (p. 1159)
		bool m_newControllerEventsKnown = false;
		std::vector<Subscription> m_subscriptions;
		TimeContext m_time;   // the project's, for the project cursor
		int64_t m_cursor = 0; // the project cursor, samples (transport.changed), or while playing the playback position
		bool m_playing = false; // transport.changed's
		std::function<int64_t()> m_playbackPosition;
		std::function<void()> m_cursorChanged;
		std::optional<Subscription> m_position; // while playing
		int m_placed = 0; // the lane list's height as placeDivider set it, dp, 0 for the stylesheet's
		// Where a drag of the divider started: the mouse's y, px, and the lane list's height, dp.
		std::pair<float, float> m_dividerFrom;
		std::vector<Rml::ObserverPtr<Rml::Element>> m_menus; // lane, create, setup, context, direction, pitch, dynamics
		std::optional<size_t> m_menuLane;                    // the lane whose menu opened
		// The direction or dynamics event whose pop-up menu opened: its part and id.
		std::optional<std::pair<uint64_t, uint64_t>> m_menuDirection;
		std::optional<size_t> m_keyLane; // the lane a press gave the keyboard focus, no note lane
		bool m_focused = false;          // the root has the keyboard focus, not a menu or anything else
		// The view's attributes selected on the Articulations lane, by part and note (its selection's articulations,
		// #1688): what Delete removes of a selected note. A selected note without them has all selected.
		std::map<std::pair<uint64_t, uint64_t>, std::set<std::string>> m_attributeSelection;
		Rml::ObserverPtr<Rml::Element> m_dialog;
		Rml::ObserverPtr<Rml::Element> m_eventDialog;                 // openEventDialog's
		engine::Json m_organized;                                     // the presets as Organize Presets listed them
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it's gone
		// The context's root element that a gesture hears the mouseup in, wherever in the window the mouse goes up.
		Rml::ObserverPtr<Rml::Element> m_listened;

		Gesture m_gesture = Gesture::None;
		size_t m_lane = 0;
		std::pair<double, double> m_pressedAt;
		std::optional<Item> m_pressed;
		std::optional<double> m_bendPreview; // the bend a handle drag shows before the release (p. 1182)
		std::function<bool()> m_snaps;
		bool m_ctrl = false;              // Ctrl (Cmd) held at the press: it adds to the selection
		bool m_snapOff = false;           // positions are free for the gesture: Ctrl (Cmd) switches Snap over
		engine::Json m_followedSelection; // the note selection whose pitch the topmost poly pressure lane took
		bool m_editExisting = false;      // the draw tool with Ctrl+Alt on a poly pressure lane (p. 1180)
		std::vector<std::pair<int64_t, double>> m_painted; // positions and values, as painted
		// The line tool's modifier keys (p. 1186) held while its drag goes on, accumulated: the whole curve's offset
		// (Alt), the parabola's exponent added to its default (Shift), the periodic modes' phase (Ctrl) and pulse
		// (Shift+Ctrl), and the period set freely by Shift, 0 for the quantize grid.
		double m_lineOffset = 0.0;
		double m_lineExponent = 0.0;
		double m_linePhase = 0.0;
		double m_linePulse = 0.0; // 0: unset
		int64_t m_linePeriod = 0;
		std::pair<double, double> m_lineLast; // where the drag last was: ticks and value
		std::pair<double, double> m_lineEnd;  // the line's end: the last move that didn't shape the curve
		// The selection rectangle being dragged, by lane, and the controller event editor's lane and range (p. 1187).
		std::optional<std::pair<size_t, Rectangle>> m_range;
		std::optional<std::pair<size_t, Rectangle>> m_editor;
		std::string m_smart;                 // the smart control being dragged
		std::pair<double, double> m_smartAt; // where its drag started: ticks and value
		std::function<void(std::optional<int>, int)> m_feedback;
		std::optional<std::pair<int, int>> m_sounding; // the pitch and velocity the feedback plays
	};
}
