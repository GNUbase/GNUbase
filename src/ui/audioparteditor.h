// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/nudge.h"
#include "engine/document/warp.h"
#include "engine/engine.h"
#include "ui/autoscroll.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/eventwaveforms.h"
#include "ui/timeformat.h"
#include "ui/timelinezoom.h"
#include "ui/volumecurve.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Rml
{
	class Element;
}

// The audio part editor (#146, reference manual pp. 692-702): docs/features/audio-part-editor.md describes it.
namespace gnubase::ui
{
	class ColorMenu;
	class QuantizePanel;
	class StringTable;
	class Toolbox;

	// The audio part editor's tools (pp. 694-695), in the toolbar's order.
	enum class AudioPartTool : uint8_t
	{
		ObjectSelection,
		RangeSelection,
		Draw,
		Erase,
		Split,
		Glue,
		Mute,
		Zoom,
		Comp,
		Scrub,
		TimeWarp,
		Play,
	};

	// Fills an element of a MidiEditor with the audio part editor: its toolbar's tools, the info line of the first
	// selected audio event, the parts it shows by track (a click activates one, as MidiEditor handles it) and the part
	// display, the events of the parts on their lanes with their waveforms, cut at their part's edges. The time axis
	// fits the parts' range into the width. show() gives it the project and the engine's editor view whenever they
	// change; the selection is the view's (editor.set eventSelection), and every edit goes to the engine as event.*
	// commands, several in one history.transaction. Use it on the UI thread; the binding must outlive it.
	class AudioPartEditor final : private Rml::EventListener
	{
	public:
		// runCommand runs a UI command of the toolbar's Quantize section (edit.quantize, window.quantizePanel) with the
		// editor's zone as the command's, so that Apply Quantize takes the editor's selected events (p. 697).
		// openSample opens an event that is double-clicked in the sample editor, instead of the editor itself.
		AudioPartEditor(EngineBinding& binding, const StringTable& strings, Rml::Element& root, std::string view,
			std::function<void(const std::string&, Rml::Element*)> runCommand = {},
			std::function<void(uint64_t)> openSample = {});
		~AudioPartEditor() override;
		AudioPartEditor(const AudioPartEditor&) = delete;
		AudioPartEditor& operator=(const AudioPartEditor&) = delete;
		AudioPartEditor(AudioPartEditor&&) = delete;
		AudioPartEditor& operator=(AudioPartEditor&&) = delete;

		// read: EngineBinding::handed() when project came, so that an older project doesn't take back the nudge and
		// snap settings that a later nudge.changed or snap.changed brought; 0 for the project shown already.
		void show(const engine::Json& project, const engine::Json& view, uint64_t read = 0);

		AudioPartTool tool() const { return m_tool; }
		// The project as show() last had it.
		const engine::Json& project() const { return m_project; }
		void setTool(AudioPartTool tool);
		// The tool a key command names (tool.rangeSelection, tool.draw, ...) and tool.next and tool.previous.
		void chooseTool(const std::string& name);
		// The time warp tool's modes (pp. 1465-1466): Warp Grid, Warp Grid (musical events follow) and Free Warp.
		void setWarpMode(WarpMode mode);
		WarpMode warpMode() const { return m_warpMode; }
		// Combine Selection Tools (p. 253): the object selection tool selects ranges in the upper half of a lane and
		// events in its lower half.
		void toggleCombineSelection();
		bool combineSelectionTools() const { return m_combine; }
		// The editor's focus zone: the key commands bound to it act on this editor.
		Rml::Element* zone() const { return m_root.get(); }
		// The selected events, by id.
		const std::vector<uint64_t>& selection() const { return m_selection; }
		// Whether the range selection tool has a range with a length, and the clip frames of the editable events it
		// touches, by event id (reference manual p. 575).
		bool hasRangeSelection() const { return m_range && m_range->end > m_range->start; }
		std::map<uint64_t, std::pair<int64_t, int64_t>> rangedSelection() const;
		// The Nudge category's key command (edit.nudgeLeft, ...) as the toolbar button's action, or none.
		static std::optional<std::string> nudgeAction(const std::string& command);
		// Whether a nudge has something to act on: the range, or an editable event selected (the top and bottom
		// nudges act on the range only).
		bool canNudge(const std::string& action = {}) const;
		void nudge(const std::string& action);
		// The Zoom category's key command (zoom.in, zoom.out, zoom.full, zoom.undo, zoom.redo) as an action of zoom(),
		// or none; zoom() zooms the editor's time axis, canZoom() is false for an undo or redo with no step to take.
		static std::optional<std::string> zoomAction(const std::string& command);
		// Edit > Delete on the selected volume curve points (p. 400), which the editor's own selection has.
		bool canRemove() const;
		void removeSelected();
		// The Zoom category's vertical zoom commands (zoom.inVertically, zoom.outVertically) as actions of zoom(), or
		// none (p. 101).
		static std::optional<std::string> zoomVerticalAction(const std::string& command);
		bool canZoom(const std::string& action) const;
		void zoom(const std::string& action);
		// Whether the zoom tool's rectangle zooms the lanes too (the user setting ui.zoomToolHorizontalOnly, Zoom Tool
		// Standard Mode: Horizontal Zooming Only).
		bool zoomToolHorizontalOnly() const { return m_zoomHorizontalOnly; }
		// How the project cursor follows playback while it goes on (AudioPartEditor::followTransport).
		void setPlaybackPosition(std::function<int64_t()> read);
		// Auto-Scroll (view.autoScroll in the editor's zone, and its toolbar's button, pp. 316-317, 693-694): switches
		// it for the audio part editor, or on again while editing suspends it.
		void toggleAutoScroll();
		// Link Project and Lower Zone Editor Cursors (reference manual p. 89): on tells whether it is on, toggle
		// switches it, changed runs when the editor's zoom or scroll moved the stretch shown, and shown runs after
		// show() so that the project window's stretch can be applied to the parts shown.
		void setLinkCursors(std::function<bool()> on, std::function<void()> toggle, std::function<void()> changed,
			std::function<void()> shown);
		void showLinkCursors();
		// The seconds the display shows across, and setting them to the project window's as it changes.
		std::pair<double, double> shownRange() const { return {m_zoom.from(), m_zoom.to()}; }
		void setLinkedRange(double start, double length);

	private:
		struct Event
		{
			uint64_t id = 0;
			uint64_t part = 0;
			uint64_t track = 0;
			double start = 0.0; // seconds, the event's own
			double end = 0.0;
			double shownStart = 0.0; // what its part lets play of it, or all of it if its part hides it entirely
			double shownEnd = 0.0;
			int lane = 0;
			double volume = 0.0; // dB
			bool mute = false;
			bool editable = false;
			bool outside = false; // moved out of its part, which hides it entirely
			uint64_t clip = 0;
			int64_t offset = 0; // in the clip, its samples
			int64_t length = 0;
			double rate = 0.0; // the clip's samples per second
			bool locked = false;
			std::string color;               // own color, or the track color when there is no override
			time::Position position;         // in its track's time base
			double mediaLength = 0.0;        // the clip's media frames
			engine::ClipWarp warp;           // its clip's
			double definitionTempo = 0.0;    // its clip's definition tempo, from project.get
			std::optional<double> snapPoint; // where its clip's snap point plays, when inside the event
			std::vector<engine::VolumePoint> volumeCurve;
			double timeRate = 0.0; // clip frames per second the event plays at
		};

		// The Range Selection tool's range (pp. 285-289): seconds and the lanes it spans, both ends inside.
		struct Range
		{
			double start = 0.0;
			double end = 0.0;
			int topLane = 0;
			int bottomLane = 0;
		};

		// A part the editor shows: its time in seconds and track, and whether the editing mode reaches it.
		struct Part
		{
			double start = 0.0;
			double end = 0.0;
			uint64_t track = 0;
			bool editable = false;
			bool locked = false;
		};

		// A step of the zoom history: the time axis, the lanes' height scale and the lanes' scroll.
		struct ZoomState
		{
			double from = 0.0;
			double length = 0.0;
			double laneZoom = 1.0;
			double scrollTop = 0.0;
		};

		// What a press in the part display started.
		enum class Gesture : uint8_t
		{
			None,
			Move,         // in time and across lanes
			MoveVertical, // with Ctrl: across lanes only, or a click that toggles the event's selection (p. 699)
			Audition,     // the play or scrub tool
			ResizeStart,
			ResizeEnd,
			SelectRectangle,
			MuteRectangle,
			ZoomRectangle, // the Zoom tool: a click zooms by 2 at the release, a rectangle to its time
			Range,         // the Range Selection tool's drag
			Curve,         // the Draw tool's curve point, curve or click
			Comp,          // the Comp tool: a click brings a take to the front, a drag comps a lane's range
			TimeWarp,      // the Time Warp tool: warps the grid or inserts a warp marker
			Zoom,          // a drag in the ruler
			PartStart,     // a part border in the ruler
			PartEnd,
		};

		void ProcessEvent(Rml::Event& event) override;
		void press(Rml::Event& event);
		void begin(Rml::Event& event);
		// Ends a gesture without its effect, as when its mouseup never came; whether the events need placing again.
		bool cancel();
		// While a gesture goes on, the document's mouseups and (in the capture phase) presses.
		void listen(bool document);
		void drag(Rml::Event& event);
		// Shows the events a move moves m_moved further, also after a render during the drag.
		void preview();
		bool moving() const; // a press started a move that goes on
		// The project or view shown changed: a move follows its event, or ends if that went.
		void updateMove();
		void updateMoved();
		// The pressed event's move, from where it is now, for the mouse over seconds.
		double movedBy(const Event& pressed, double seconds) const;
		// The clip frame at secondsIntoEvent after the event's start, and the seconds after its start a clip frame
		// plays at, through its clip's warp.
		double clipFrameAt(const Event& event, double secondsIntoEvent) const;
		double timelineInto(const Event& event, double frame) const;
		// Works a dragged move out again on the display as it is now.
		void moveAgain(bool layout);
		void release(Rml::Event& event);
		void doubleClick(Rml::Event& event);
		bool rectangleGesture() const;
		void startRectangle(bool mute, bool add);
		std::pair<Rml::Vector2f, Rml::Vector2f> rectangleBounds() const;
		void renderRectangle();
		void renderRange();
		void releaseRectangle(Rml::Event& event);
		void startRange(Rml::Event& event);
		bool upperHalf(int lane, Rml::Vector2f mouse) const;
		void updateRange(Rml::Vector2f mouse);
		void finishRange(const Rml::Event& event);
		void selectRange();
		void renderVolumes();
		static VolumeCurveEvent curveEvent(const Event& event);
		VolumeCurvePlace curvePlace(const Event& event) const;
		std::pair<double, double> displayPoint(Rml::Vector2f mouse) const;
		double displayWidthDp() const;
		void curveDown(const Event& pressed, bool ctrl, bool shift);
		void curveMove(Rml::Vector2f mouse);
		void curveUp(Rml::Vector2f mouse);
		// The selected curve points of an event, which m_curvePoints holds by value: the indices of the curve now.
		std::vector<size_t> selectedCurvePoints(uint64_t event, const std::vector<engine::VolumePoint>& curve) const;
		// The bend handle between points x dp lies between of a selected event's curve (p. 400), and with y near
		// its square; none on a level line.
		std::optional<size_t> bendAt(const Event& event, double x, std::optional<double> y) const;
		void showBendHandle(Rml::Vector2f mouse);
		// Nudge Left and Right over selected curve points: moves them by a grid step, as one audioEvent.setVolumeCurve,
		// and returns true when there were points; none lets the events nudge instead.
		bool nudgeCurvePoints(const engine::SnapGrid& grid, engine::GridType type, int direction);
		std::vector<engine::VolumePoint> sentCurve(uint64_t event, const std::vector<engine::VolumePoint>& read) const;
		void sendCurve(uint64_t event, const std::vector<engine::VolumePoint>& curve);
		void compUp(Rml::Vector2f mouse, bool moved);
		void timeWarpUp(Rml::Vector2f mouse, bool moved);
		void makeWarpMenu();
		std::pair<Rml::Vector2f, Rml::Vector2f> compBounds() const;
		void releaseZoomRectangle(Rml::Event& event);
		bool resizing() const;
		void clearResize();
		engine::Json resizeParameters(Rml::Vector2f mouse) const;
		void resizeAgain();
		void askResize();
		void renderResize();
		void makeSizingMenu();

		void render();
		void renderEvents(Rml::Element& events);
		// Places the parts, lanes and events in the stretch shown, the waveforms over it, and sets the ruler to it:
		// all that a zoom or scroll changes.
		void placeRange();
		void placeParts();
		void renderInfo();
		void makeColorMenu();
		void renderColors();
		void renderRuler();
		void renderTrackLoop();
		// The display's zoom and scroll, TimelineZoom's: shows a stretch length long within the parts' range and at
		// least a sixteenth note, with the time at fraction of the width.
		bool showRange(double at, double fraction, double length);
		void zoomAround(double factor, double at, double fraction);
		void zoomStep(double at, double fraction, double length);
		// The lanes' height with the vertical zoom, and the body's vertical scroll.
		double laneHeight() const;
		double lanesScroll() const;
		void setLanesScroll(double top);
		ZoomState zoomState() const;
		void zoomVertically(double factor);
		void setZoomToolHorizontalOnly(bool horizontalOnly);
		// Horizontal zoom presets (p. 103): the user setting ui.zoomPresets shared with the project window, the menu
		// with Zoom Full, Add... and Organize..., and their dialogs.
		void makeZoomPresetsMenu();
		void requestZoomPresets();
		void showZoomPresets();
		bool applyZoomPreset(const std::string& name);
		void addZoomPreset(const std::string& name);
		void openZoomPresetDialog(const char* file);
		void zoomPresetMenuClick(Rml::Element& target);
		void zoomPresetDialogClick(Rml::Event& event);
		// Why the engine refused an edit, in #ape-refused for a moment (as EventDisplay::showRefusal).
		void showRefusal(const std::string& error);
		// Ctrl (Cmd) and the wheel over the display or the ruler zoom, Shift and the wheel scroll (p. 101).
		void wheel(Rml::Event& event);
		TimeFormat rulerFormat() const;
		void makeNudgeMenu();
		void makeSnapMenus();
		// Solo Editor and its mode (p. 693): editor.set soloEditor and soloEditorMode.
		void makeSoloMenu();
		void renderPartBorders();
		void setRange(); // the zoom's base range, from the shown parts'
		bool draggingBorder() const;
		double partEdgeAt(Rml::Vector2f mouse) const;
		void renderSolo();
		void renderNudge();
		void renderSnap();
		void rebuildGridTypeMenu(engine::GridFormat format);
		engine::GridFormat nudgeFormat() const;
		void takeGridSettings(bool nudge, const engine::Json& settings);
		void changeGridSettings(bool nudge, const engine::Json& settings);
		void nudgeSetting(Rml::Element& item);
		void snapSetting(Rml::Element& item);
		void followTransport(const engine::Json& status);
		void moveCursor(int64_t sample);
		void placeCursor();
		void followCursor();
		void suspendAutoScroll(); // a press in the part display while playing (p. 317)
		void chooseAutoScroll(const std::string& choice);
		void showAutoScroll();
		void makeAutoScrollMenu();
		void audition();
		void startAudition(const std::vector<uint64_t>& tracks, int64_t position, int64_t end);
		void renderAudition();
		bool zeroCrossing() const; // Snap to Zero Crossing is on
		std::string partsRml() const;
		void place(Rml::Element& element, double start, double end, int lane) const;
		int lanes() const;
		float dpRatio() const;

		// The part display's point under the mouse: seconds and lane.
		std::pair<double, int> at(const Rml::Event& event) const;
		std::pair<double, int> at(Rml::Vector2f mouse) const;
		// The seconds and lane a move reads under the mouse, with the press on its event's lane.
		std::pair<double, int> movedAt(Rml::Vector2f mouse) const;
		// To the project's snap settings (snap.set), from where it was for Grid Relative.
		double snap(double seconds, std::optional<double> from = std::nullopt) const;
		// Whether the mouse has moved past the drag threshold since the press: until then a press is a click.
		bool dragged(const Rml::Event& event);
		int64_t samples(double seconds) const;
		const Event* eventOf(Rml::Element* element) const;
		bool selected(const Event& event) const;
		// Whether next continues event in its clip, as after a split: event.glue makes them one event.
		bool continues(const Event& event, const Event& next) const;
		std::vector<const Event*> selectedEvents() const; // by start

		void select(std::vector<uint64_t> events);
		// Sends event.* commands, each {command, parameters}: one alone, several in a history.transaction.
		void edit(const std::string& description, engine::Json commands);
		void editInfo(const std::string& field, const std::string& text);

		EngineBinding& m_binding;
		const StringTable& m_strings;
		const std::string
			m_curveSteps; // what Nudge and Delete of selected curve points change (EngineBinding::sendStep)
		UserFramesSetting m_userFrames;
		uint64_t m_read = 0; // EngineBinding::handed() when the project shown came
		Rml::ObserverPtr<Rml::Element> m_root;
		std::string m_name;
		AudioPartTool m_tool = AudioPartTool::ObjectSelection;
		bool m_combine = false;
		engine::Json m_project = engine::Json::object();
		engine::Json m_view = engine::Json::object();
		std::vector<Event> m_events;
		std::map<uint64_t, Part> m_parts; // by id
		std::vector<EventWaveforms::Event> m_waves;
		std::vector<uint64_t> m_selection;
		int m_selecting = 0; // editor.set commands of select() that the engine hasn't answered
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it's gone
		TimelineZoom<double> m_zoom;                                  // the time axis, seconds
		std::string m_shownEvents;                                    // what the events' elements were last made from
		std::unique_ptr<EventWaveforms> m_waveforms;
		std::optional<TimeFormat> m_rulerFormat;   // no separate choice yet: follows the project's primary format
		std::optional<TimeFormat> m_primaryFormat; // project.changed reports primary changes without an undo step
		std::optional<Subscription> m_projectChanged;
		Rml::ObserverPtr<Rml::Element> m_formatMenu; // in the document, outside the editor's clipped zone
		Rml::ObserverPtr<Rml::Element> m_nudgeMenu;
		std::vector<Rml::ObserverPtr<Rml::Element>> m_setupPanes; // the toolbar's and the info line's
		Rml::ObserverPtr<Rml::Element> m_snapTypeMenu;
		Rml::ObserverPtr<Rml::Element> m_gridTypeMenu;
		std::optional<engine::GridFormat> m_gridMenuFormat; // the grid type menu's format
		Rml::ObserverPtr<Rml::Element> m_soloMenu;
		Rml::ObserverPtr<Rml::Element> m_warpMenu;
		WarpMode m_warpMode = WarpMode::Grid;
		double m_warpPress = 0.0;     // seconds where the Time Warp tool was pressed
		double m_compStart = 0.0;     // seconds where the Comp tool was pressed
		int m_compLane = 0;           // the lane the Comp tool drags on
		double m_auditionLevel = 1.0; // Audition Volume (p. 694), linear: the next auditions play at it
		std::optional<engine::NudgeSettings> m_nudge;
		std::optional<engine::SnapSettings> m_nudgeSnap;
		int64_t m_cursor = 0; // the project cursor, in samples
		std::array<int, 2>
			m_gridSettingsPending{}; // snap.set and nudge.set: keep the latest local choice until answered
		std::array<uint64_t, 2>
			m_gridHanded{}; // EngineBinding::handed() when the last snap.changed, nudge.changed came
		std::vector<Subscription> m_gridSubscriptions;
		std::optional<Subscription> m_transportSubscription;
		std::optional<Subscription> m_auditionSubscription;
		bool m_partBorders = false;                       // Show Part Borders
		bool m_auditioning = false;                       // the Audition button's audition goes on
		bool m_auditionLoop = false;                      // Audition Loop (p. 694): the next auditions loop
		uint64_t m_draggedPart = 0;                       // the part whose border is dragged
		double m_partEdge = 0.0;                          // where the border was at the press, in seconds
		std::pair<double, double> m_partsRange{0.0, 1.0}; // what the shown parts and their events cover, in seconds
		double m_minView = 0.0;                           // the least stretch to show, in seconds
		uint64_t m_auditionTrack = 0;                     // the track it auditions

		Gesture m_gesture = Gesture::None;
		// The press's clip frame, which a resize or a split of the event during the drag keeps; the clip's warp maps it
		// to where it plays now.
		double m_pressedInClip = 0.0;
		Rml::Vector2f m_pressedMouse; // px
		float m_zoomLeft = 0.0F;      // the ruler's left edge and width at a press in it, in px
		float m_zoomWidth = 1.0F;
		float m_zoomPressY = 0.0F;
		double m_zoomAnchor = 0.0; // seconds at the ruler drag's press, which stays at the fraction of the width
		double m_zoomLength = 1.0; // seconds the display showed at the press
		ZoomState m_zoomBefore;    // the time axis and lane height before a drag in the ruler
		std::vector<ZoomState> m_zoomUndo; // the zoom history
		std::vector<ZoomState> m_zoomRedo;
		double m_laneZoom = 1.0;          // the lanes' height scale: vertical zoom
		bool m_zoomHorizontalOnly = true; // ui.zoomToolHorizontalOnly
		bool m_zoomHorizontalOnlyKnown = false;
		engine::Json m_zoomPresets = engine::Json::array(); // ui.zoomPresets
		bool m_zoomPresetsKnown = false;
		engine::Json m_organizedPresets = engine::Json::array(); // the presets the organize dialog lists, by index
		Rml::ObserverPtr<Rml::Element> m_zoomPresetsMenu;
		Rml::ObserverPtr<Rml::Element> m_zoomPresetDialog;
		Rml::ObserverPtr<Rml::Element> m_refusal; // #ape-refused
		std::optional<Subscription> m_settingsSubscription;
		float m_intoEvent = 0.0F; // px that bring the press into its event's element (movedAt())
		// Seconds and lanes the pressed event's element shows on from the event in the project shown, by a move the
		// editor sent and doesn't show the engine's answer to yet; none once it does (updateMove()).
		std::pair<double, int> m_pressedAhead;
		// Seconds and lanes the last preview() moved these events' elements by, from where the project shown has them;
		// render() puts them back there.
		std::pair<double, int> m_ahead;
		std::vector<uint64_t> m_aheadEvents;
		bool m_dragged = false;
		Rml::Vector2f m_draggedTo;                 // px, the mouse's last place in a dragged move
		std::pair<double, int> m_moved;            // a dragged move's seconds and lanes
		std::optional<Event> m_pressed;            // the event pressed, as the project shown has it
		uint64_t m_auditioned = 0;                 // the track the play or scrub tool auditions
		Rml::ObserverPtr<Rml::Element> m_document; // whose resize fits the waveforms to the display again
		Rml::ObserverPtr<Rml::Element> m_listened; // the document listen() hears a gesture's mouse in
		Rml::ObserverPtr<Rml::Element> m_sizingMenu;
		std::string m_sizingMode = "normal";
		double m_resizeGrab = 0.0; // seconds from the pressed edge to the pointer
		engine::Json m_resizeWanted = engine::Json::object();
		engine::Json m_resizeAsked = engine::Json::object();
		engine::Json m_resizePreview = engine::Json::object();
		uint64_t m_resizeEpoch = 0; // rejects replies after cancellation or a newer gesture
		uint64_t m_projectVersion = 0;
		uint64_t m_resizeVersion = 0;
		bool m_resizePending = false;
		bool m_resizeCommitted = false;
		std::pair<double, double> m_rectangleStart;    // seconds and dp down the lanes, before scrolling
		std::vector<uint64_t> m_rectangleBase;         // the selection a rectangle with Shift or Ctrl adds to
		bool m_zoomOut = false;                        // the Zoom tool's click had Alt (Opt) down
		Rml::ObserverPtr<Rml::Element> m_colorPalette; // belongs to the document, outside the editor's clipped zone
		std::unique_ptr<ColorMenu> m_colorMenu;
		std::unique_ptr<Toolbox> m_toolbox;
		std::unique_ptr<QuantizePanel> m_quantizePanel; // the toolbar's Quantize section
		Rml::ObserverPtr<Rml::Element> m_volumeElement; // the <fade-lines> over the events
		std::optional<Range> m_range;
		double m_rangePress = 0.0;
		int m_rangeLane = 0;
		uint64_t m_curveEvent = 0;    // the event whose curve is dragged or edited
		uint64_t m_curveSelected = 0; // the event whose curve points are selected
		std::vector<engine::VolumePoint> m_curveBase;
		std::vector<engine::VolumePoint> m_curvePreview;
		std::optional<size_t> m_curvePoint;
		std::optional<size_t> m_curveBend; // the pressed bend handle: its segment's first point
		std::vector<engine::VolumePoint> m_curvePoints;
		bool m_curveShift = false;
		std::pair<uint64_t, std::optional<size_t>> m_bendShown{0, std::nullopt}; // under the mouse (p. 400)
		std::vector<std::pair<double, double>> m_drawnCurve;
		std::pair<double, double> m_curvePressDp;
		std::function<void(const std::string&, Rml::Element*)> m_runCommand;
		std::function<void(uint64_t)> m_openSample;
		AutoScroll m_autoScroll; // the user setting ui.editorAutoScroll
		bool m_autoScrollSuspended = false;
		std::function<bool()> m_linkOn;
		std::function<void()> m_linkToggle;
		std::function<void()> m_viewChanged;
		std::function<void()> m_shown;
		bool m_linking = false; // applying the project window's range: don't report it back
		std::function<int64_t()> m_playbackPosition;
		std::optional<Subscription> m_position; // m_playbackPosition while the project plays
		bool m_playing = false;
		Rml::ObserverPtr<Rml::Element> m_autoScrollMenu;
	};

	const char* audioPartToolName(AudioPartTool tool);
	std::optional<AudioPartTool> audioPartToolFromName(const std::string& name);
}
