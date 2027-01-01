// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/snap.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "ui/autoscroll.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/timeformat.h"
#include "ui/timelinezoom.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>
#include <RmlUi/Core/Types.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
	class ElementDocument;
}

// The tempo track in the UI (#155, reference manual pp. 162, 1447-1455): the tempo curve on the tempo track's lane in
// the event display and in the tempo track editor. The tempo is the engine's (tempo.* and project.set);
// docs/features/tempo-track.md describes both.
namespace gnubase::ui
{
	class Curve;
	class SignatureRow;

	// The project's tempo as project.get returns it.
	struct ProjectTempo
	{
		bool active = false;              // tempo track mode
		double fixed = 120.0;             // the fixed tempo, in BPM
		time::TempoMap tempo{120.0};      // what the project plays, which places everything on the timeline
		time::TempoMap tempoTrack{120.0}; // the tempo track's events
		uint64_t track = 0;               // the tempo track, 0 without one
		double length = 600.0;            // the project's, in seconds
		std::optional<double> lowerLimit; // the visible tempo limits, none for automatic
		std::optional<double> upperLimit;
		std::string lowerText; // as their fields show them (tempoLimitText)
		std::string upperText;
		TimeContext time; // for positions as text
	};

	ProjectTempo readTempo(const engine::Json& project);

	// The tempos a tempo curve shows, lower and upper bound in BPM: the project's visible tempo limits (reference
	// manual pp. 162-163), or without one from below the tempo track's slowest event or to above its fastest, in steps
	// of 10 BPM.
	std::pair<double, double> visibleTempo(const ProjectTempo& tempo);

	// Current Tempo (reference manual pp. 162, 1446, 1449), which the transport bar's tempo field, the tempo track's
	// control and the tempo track editor show: the tempo the project plays at the project cursor, a position in
	// samples. That is the fixed tempo in fixed tempo mode.
	double currentTempo(const TimeContext& context, int64_t cursor);
	// The command and parameters that change Current Tempo to bpm: project.set's tempo in fixed tempo mode, else
	// tempo.set on the tempo event at or before the cursor, which is the first one in a project without tempo changes.
	std::pair<std::string, engine::Json> currentTempoCommand(
		const TimeContext& context, bool tempoTrackActive, int64_t cursor, double bpm);
	// A tempo as the tempo fields show it, "120.000".
	std::string tempoText(double bpm);

	// The project's visible tempo limit "lower" or "upper" (project.get, reference manual pp. 162-163) as its fields
	// show it, empty for automatic; and tempo.setLimits' parameters for what is typed there, none for what isn't a
	// number.
	std::string tempoLimitText(const engine::Json& project, const char* limit);
	std::optional<engine::Json> tempoLimitParameters(const char* limit, const std::string& typed);

	// What a press on a tempo curve does (reference manual p. 1448).
	enum class TempoTool : uint8_t
	{
		Select, // selects and moves tempo events; a click on the curve adds one
		Draw,   // adds tempo events
		Erase,  // removes the tempo event clicked
		Zoom,   // zooms the tempo track editor in, with Alt (Opt) out
	};

	// A tempo curve in an element of its own (<div class="tempo-curve">, .inactive in fixed tempo mode) that fills its
	// parent: the tempo track's events as a <curve class="tempo-line">, ramps and jumps, and a .tempo-point per event
	// (.selected when selected, attribute position: its ticks). In fixed tempo mode a second <curve class="tempo-line
	// fixed-tempo"> draws the fixed tempo as a horizontal line over the inactive events (reference manual pp. 1447,
	// 1456); in tempo track mode it has no points. With the select tool a click on an event selects it (Ctrl or Shift
	// adds it, or a click without moving takes a selected one out) and a drag moves the selected ones (tempo.set); a
	// drag elsewhere selects the events in a rectangle (.tool-rectangle.shown while dragged; Ctrl or Shift adds them to
	// the selection), and a click there adds an event (tempo.add, whose type follows editing.tempoType) (p. 1450). The
	// draw tool adds an event where it clicks, and a drag draws several events along its path in one undo step
	// (history.transaction, "Draw Tempo Curve"), snapped horizontally when snap is on, the last tempo at a position
	// winning should a stroke return to it; the erase tool removes events, but never the first. Around two or more
	// selected events is the tempo event editor (.controller-event-editor.open, p. 1450) with its smart controls
	// (.smart-handle, attribute smart): a drag of one changes them all (tempo.set). The curve shows where a drag of
	// events or of a smart control takes them. Events beyond the visible tempos are at the curve's edge. The parent
	// places it; the curve follows the view it is given. Use it on the UI thread; the binding must outlive it.
	class TempoCurve final : private Rml::EventListener
	{
	public:
		TempoCurve(EngineBinding& binding, const StringTable& strings, Rml::Element& parent);
		~TempoCurve() override;
		TempoCurve(const TempoCurve&) = delete;
		TempoCurve& operator=(const TempoCurve&) = delete;
		TempoCurve(TempoCurve&&) = delete;
		TempoCurve& operator=(TempoCurve&&) = delete;

		Rml::Element* element() const { return m_element.get(); }
		const ProjectTempo& tempo() const { return m_tempo; }
		void setTempo(ProjectTempo tempo);
		// The time axis: seconds from the project start at the left edge, and seconds per dp.
		void setView(double start, double scale);
		void setTool(std::function<TempoTool()> tool) { m_tool = std::move(tool); }
		// Where a horizontal position in seconds snaps to, from where it was (for grid relative) and with the extra
		// magnets, as the event display snaps; without one positions go where the mouse is.
		using SnapFunction = std::function<double(
			double seconds, std::optional<double> from, const std::vector<time::Samples>& magnets)>;
		void setSnap(SnapFunction snap) { m_snap = std::move(snap); }
		// The selected tempo events, by position in ticks. onSelect is told of the user's changes.
		const std::vector<int64_t>& selection() const { return m_selection; }
		void setSelection(std::vector<int64_t> positions);
		void onSelect(std::function<void()> handler) { m_onSelect = std::move(handler); }
		// Selects every tempo event (Select All Events, reference manual p. 1450).
		void selectAll();
		// Removes the selected tempo events but the first (Backspace and Delete); whether any were selected.
		bool removeSelected();
		// Told why the engine refused an edit, such as while the tempo track is locked.
		void onRefusal(std::function<void(const std::string&)> handler) { m_onRefusal = std::move(handler); }
		// Told where a press with the zoom tool was, in pixels, and whether it had Alt (Opt).
		void onZoom(std::function<void(Rml::Vector2f mouse, bool out)> handler) { m_onZoom = std::move(handler); }

	private:
		// A point of a draw stroke: its time in seconds and its tempo in BPM.
		struct DrawnPoint
		{
			double seconds = 0.0;
			double bpm = 120.0;
		};

		// What a press does until the mouse button goes up.
		struct Drag
		{
			Rml::Vector2f from; // where the press was, in pixels
			std::pair<double, double> range;
			bool onEvent = false;           // moves the selected events; else drags a rectangle or adds an event
			bool draw = false;              // the draw tool's stroke
			int64_t pressed = 0;            // the event pressed, 0 if none
			std::optional<int64_t> toggled; // a selected event pressed with Ctrl or Shift, out if it doesn't move
			std::vector<int64_t> base;      // the selection that the rectangle adds to
			std::vector<DrawnPoint> drawn;  // the stroke's points, in the order the mouse went
			std::optional<EventDisplay::EditorControl> smart; // a smart control of the tempo event editor
			bool moved = false;                               // beyond g_dragStart
		};

		void ProcessEvent(Rml::Event& event) override;
		bool alive() const { return static_cast<bool>(m_element); }
		float ratio() const;
		double height() const; // dp
		void show();
		void place();
		void press(Rml::Event& event);
		void move(Rml::Event& event);
		void release(Rml::Event& event);
		void endDrag();
		// The tempo event a point in pixels stands for: its snapped time in seconds, and the tempo the height there
		// says.
		DrawnPoint drawnAt(Rml::Vector2f mouse) const;
		// Adds a tempo event at a point in pixels, with the tempo the height there says.
		void addAt(Rml::Vector2f mouse);
		// Adds the tempo events of a draw stroke as one undo step, the last tempo at a position winning.
		void addStroke(const std::vector<DrawnPoint>& drawn);
		// Where a drag of events or a smart control to a point in pixels takes the tempo track's events: all of them,
		// in m_tempo's order, with those that aren't selected as they are.
		std::vector<time::TempoPoint> dragged(const Drag& drag, Rml::Vector2f mouse) const;
		std::vector<time::TempoPoint> moved(const Drag& drag, double dx, double dv) const;
		std::vector<time::TempoPoint> reshaped(
			const Drag& drag, EventDisplay::EditorControl control, double dx, double dv) const;
		bool selected(int64_t position) const;
		void placeEditor(const std::vector<time::TempoPoint>& points); // around the selected events
		// The snapped horizontal position in seconds, with the other tempo events as magnets; moving leaves the
		// selected events out as magnets.
		double snapped(double seconds, std::optional<double> from, bool moving) const;
		// The tempo event within reach of a point in pixels, by position.
		std::optional<int64_t> hit(Rml::Vector2f mouse) const;
		void select(std::vector<int64_t> positions);
		// Sends an edit, telling onRefusal if the engine refuses it; done runs after one that went through.
		void send(const char* command, engine::Json parameters, std::function<void()> done = {});

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_element;
		Curve* m_line = nullptr;
		Curve* m_fixed = nullptr;
		Rml::Element* m_points = nullptr;
		Rml::Element* m_rectangle = nullptr;
		Rml::Element* m_editor = nullptr;          // the tempo event editor's box
		std::optional<Subscription> m_heightWatch; // while it has events to go around
		ProjectTempo m_tempo;
		// Where a drag takes the events (dragged), until the project's tempo is read again or the engine refuses it.
		std::optional<std::vector<time::TempoPoint>> m_preview;
		double m_start = 0.0;
		double m_scale = 0.01;
		std::function<TempoTool()> m_tool;
		SnapFunction m_snap;
		std::vector<int64_t> m_selection;
		std::function<void()> m_onSelect;
		std::function<void(const std::string&)> m_onRefusal;
		std::function<void(Rml::Vector2f, bool)> m_onZoom;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for the binding's answers after it went
		std::optional<Drag> m_drag;
	};

	// The tempo curve on the tempo track's lane in an event display, which follows the project and the display's view.
	// The curve takes the display's tools: draw draws, erase erases, the others select. Use it on the UI thread; the
	// display and the binding must outlive it.
	class TempoLane
	{
	public:
		TempoLane(EventDisplay& display, EngineBinding& binding);
		TempoLane(const TempoLane&) = delete;
		TempoLane& operator=(const TempoLane&) = delete;
		TempoLane(TempoLane&&) = delete;
		TempoLane& operator=(TempoLane&&) = delete;
		~TempoLane() = default;

		TempoCurve& curve() { return m_curve; }

	private:
		void requestProject();
		void place();

		EventDisplay& m_display;
		EngineBinding& m_binding;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for the binding's answers after it went
		TempoCurve m_curve;
		bool m_loading = false;
		bool m_stale = false;
		std::vector<Subscription> m_subscriptions;
	};

	// The tempo track editor (reference manual pp. 1447-1449, 1453, 1455): fills a document with the controls of
	// resources/ui/tempo-editor.rml and follows the project through the binding. #tempo-track-active switches the
	// tempo mode; the buttons [tempo-tool] pick the tool (select, draw, erase, zoom); #tempo-type is the type of new
	// tempo events (the user setting editing.tempoType); #current-tempo the fixed tempo, or in tempo track mode the
	// tempo at the project cursor, also while playing, when it follows the playback position once a frame.
	// #tempo-lower-limit and #tempo-upper-limit are the visible tempo limits (tempo.setLimits, pp. 162-163), empty for
	// automatic. #tempo-auto-scroll switches auto-scroll (the user setting ui.editorAutoScroll) and the menu items
	// [tempo-auto-scroll] its settings. Buttons with the attribute dialog open that dialog (onDialog).
	// #tempo-recording-open shows and hides the tempo recording panel #tempo-recording (p. 1453): #tempo-record starts
	// and stops recording, and while the project plays #tempo-record-slider then raises or lowers the tempo, whose
	// changes go on the tempo track as jumps at the cursor (tempo.add), one undo step per recording. In a ramp an event
	// a tick before each jump keeps the ramp up to there.
	// #tempo-curve-area holds the tempo curve, of the whole project or the stretch zoomed to, and the project cursor
	// #tempo-cursor, #tempo-ruler a bars and beats ruler over it and #tempo-scale the tempos, as .tempo-scale-label
	// elements. The wheel scrolls it, and with Ctrl (Cmd) zooms around the mouse. The info line shows the first
	// selected event: #tempo-position, #tempo-value (its tempo, typed) and #tempo-ramp (ramp or jump). #signature-area
	// under the ruler is the time signature display, a ui::SignatureRow with the editor's tools (pp. 1468-1469);
	// #signature-info shows its first selected event instead: #signature-position (its bar) and #signature-value (its
	// signature, typed); the notification #edit-refused says why the engine refused an edit of tempo or time signature
	// events. Backspace and Delete remove the selected events. Use it on the UI thread; the engine and the binding must
	// outlive it.
	class TempoEditor final : private Rml::EventListener
	{
	public:
		TempoEditor(
			engine::Engine& engine, EngineBinding& binding, const StringTable& strings, Rml::ElementDocument& document);
		~TempoEditor() override;
		TempoEditor(const TempoEditor&) = delete;
		TempoEditor& operator=(const TempoEditor&) = delete;
		TempoEditor(TempoEditor&&) = delete;
		TempoEditor& operator=(TempoEditor&&) = delete;

		TempoCurve* curve() { return m_curve.get(); }
		SignatureRow* signatures() { return m_signatures.get(); }
		TempoTool tool() const { return m_tool; }
		// The stretch that shows, in seconds from the project start.
		std::pair<double, double> shown() const { return {m_zoom.from(), m_zoom.to()}; }
		// Zoom In, Zoom Out and Zoom Full (in, out, full): around the project cursor if it shows, else the middle.
		// There is no zoom history to undo or redo.
		static bool canZoom(const std::string& action) { return action != "undo" && action != "redo"; }
		void zoom(const std::string& action);
		void toggleAutoScroll();
		// Opens a dialog of resources/ui in the editor's window, by file name.
		void onDialog(std::function<void(const std::string&)> open) { m_openDialog = std::move(open); }

	private:
		// A tempo recording (p. 1453).
		struct Recording
		{
			std::string key;           // the undo step its events share
			double base = 120.0;       // the tempo it started at, the slider's middle
			double last = 120.0;       // the tempo recorded last
			std::optional<int64_t> at; // the cursor then, in samples
			bool waiting = false;      // for the engine's answer
		};

		void ProcessEvent(Rml::Event& event) override;
		void requestProject();
		void followTransport(const engine::Json& status); // the cursor, also while playing (#831)
		void show();
		bool showCurrentTempo();  // #current-tempo; whether its text changed
		double areaWidth() const; // dp
		void place();
		void placeCursor();
		void followCursor();      // auto-scroll
		void suspendAutoScroll(); // an edit while playing (p. 317)
		void showAutoScroll();
		void click(const Rml::Element& target);
		void wheel(Rml::Event& event);
		// Zooms by the factor, above 1 out, around a point in pixels.
		void zoomAt(float x, double factor);
		double recordTarget() const; // the tempo the slider stands at
		void record(bool now);       // the slider's tempo, if it is time or at once
		void startRecording();
		void stopRecording();
		void showRecording();
		// Sends a typed edit; a refused one says why (refused).
		void send(const std::string& command, engine::Json parameters);
		void refused(const std::string& error); // #edit-refused says why, and the fields show the project's again
		engine::SnapGrid snapGrid() const;
		double snapped(double seconds, std::optional<double> from, const std::vector<time::Samples>& magnets) const;

		engine::Engine& m_engine;
		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_document;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
		std::unique_ptr<TempoCurve> m_curve;
		std::unique_ptr<SignatureRow> m_signatures;
		TempoTool m_tool = TempoTool::Select;
		std::string m_type = "auto";
		engine::SnapSettings m_snap;
		engine::midi::QuantizeSettings m_quantize;
		TimelineZoom<double> m_zoom; // the stretch of the project shown, in seconds
		double m_viewStart = 0.0;
		double m_viewScale = 0.01;
		AutoScroll m_autoScroll; // the user setting ui.editorAutoScroll
		bool m_autoScrollSuspended = false;
		std::optional<Recording> m_recording;
		std::function<void(const std::string&)> m_openDialog;
		std::vector<time::Samples> m_markers; // for snapping to events, in samples
		bool m_showing = false;               // setting the fields' values
		int64_t m_cursor = 0;                 // samples
		bool m_loading = false;
		bool m_stale = false;
		std::vector<Subscription> m_subscriptions;
		std::optional<Subscription> m_playback; // while playing
	};
}
