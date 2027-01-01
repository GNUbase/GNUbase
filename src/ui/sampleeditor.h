// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/document/snap.h"
#include "engine/engine.h"
#include "ui/cursors.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"
#include "ui/timeformat.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <array>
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
}

// The sample editor (#140, reference manual pp. 613-635): docs/features/sample-editor.md describes it.
namespace gnubase::ui
{
	class Toolbox;

	// The sample editor's tools (pp. 629-630, 634-635), in the toolbar's order.
	enum class SampleTool : uint8_t
	{
		Range,
		Draw,
		Zoom,
		Play,
		Scrub,
	};

	// Fills an element with the sample editor of the engine's sampleEditor view: the toolbar with the tools, Snap to
	// Zero Crossing, an element for the quantize functions (#toolbar-quantize, which app::AppUi fills with a
	// ui::QuantizePanel, reference manual p. 367) and the window layout's switches, the info line, the overview of the
	// whole clip, the inspector's Range, Process, Hitpoints, Warp and Pitch sections, the waveform display with the
	// event's edges, the selection range, the snap point, the hitpoints and the pitch segments, and the regions list.
	// Its time axis is the clip's sample frames; the display shows m_start on from the left at m_scale frames per dp,
	// and first fits the whole clip. Every change goes to the engine (sampleEditor.set, clip.*Region, clip.*Hitpoint*,
	// event.fromHitpoints, event.setSnapPoint, audition.*, transport.*). While the project plays, its cursor is where
	// playbackPosition (Engine::playbackPosition) says. Use it on the UI thread; the binding must outlive it.
	class SampleEditor final : private Rml::EventListener
	{
	public:
		SampleEditor(EngineBinding& binding, const StringTable& strings, Rml::Element& root,
			std::function<int64_t()> playbackPosition = {});
		~SampleEditor() override;
		SampleEditor(const SampleEditor&) = delete;
		SampleEditor& operator=(const SampleEditor&) = delete;
		SampleEditor(SampleEditor&&) = delete;
		SampleEditor& operator=(SampleEditor&&) = delete;

		SampleTool tool() const { return m_tool; }
		// The audio event it edits, or 0 for none.
		uint64_t event() const { return hasEvent() ? m_event : 0; }
		std::pair<int64_t, int64_t> analysisRange() const { return rangeOrEvent(); }
		void setTool(SampleTool tool);
		// The Zoom submenu's actions (p. 623): in, out, full, undo, redo and the others of the Zoom menu's items.
		// canZoom is false without an event, and for an undo or redo with no step to take.
		void zoomAction(const std::string& action);
		bool canZoom(const std::string& action) const;
		static bool isProcessCommand(const std::string& command);
		bool canProcess() const;
		void process(const std::string& operation);
		// A region dragged out of this window, with the release in its client pixels (reference manual p. 626).
		void onRegionDrop(std::function<void(const engine::Json&, float, float)> drop)
		{
			m_regionDrop = std::move(drop);
		}
		// Whether a region is being dragged.
		bool draggingRegion() const { return !m_draggedRegion.is_null(); }
		// The tracks selected in the project window, for Convert Hitpoints to MIDI Notes' First Selected Track (p.
		// 647).
		void onSelectedTracks(std::function<std::vector<uint64_t>()> tracks) { m_selectedTracks = std::move(tracks); }

		// The display's view: the clip frame at its left edge and frames per dp.
		double start() const { return m_start; }
		double scale() const { return m_scale; }

	private:
		enum class Drag : uint8_t
		{
			None,
			Range,
			Draw,
			VolumeCurve,
			SnapPoint,
			Play,
			Scrub,
			Overview,
			Hitpoint,
			WarpMarker,
			Region,
			Pitch,
		};

		void ProcessEvent(Rml::Event& event) override;
		void click(Rml::Element& target);
		void press(Rml::Event& event, Rml::Element& target);
		void move(Rml::Event& event);
		void release(Rml::Event& event);
		void drawSamples(const Rml::Event& event);
		void renderDraw();
		const engine::Json* audioEvent() const;
		void pressVolume(const Rml::Event& event);
		void moveVolume(const Rml::Event& event, bool release = false);
		void renderVolume();

		void requestProject();
		void requestView();
		void show();
		void render();
		void renderAxes();
		void renderRegions();
		void renderHitpoints();
		bool clickHitpoints(Rml::Element& target, const std::string& id);
		void pressHitpoint(Rml::Event& event, Rml::Element& target, double frame);
		void playSlice(double frame);
		// Tab while Edit Hitpoints is on (reference manual p. 640): plays the slice after the one played last, or the
		// first one; nothing after the last one.
		void playNextSlice();
		bool clickWarp(const std::string& id);
		void renderWarp();
		void pressWarp(Rml::Event& event, Rml::Element& target);
		// Audio pitch editing (docs/features/pitch-editing.md).
		std::vector<engine::ClipPitchSegment> clipPitchSegments() const; // all of the clip's
		std::vector<engine::ClipPitchSegment> pitchSegments() const;     // the clip's that the event reaches
		void detectPitch();
		bool clickPitch(Rml::Element& target, const std::string& id);
		// Sends a command for the segments selected, or without one for all that the event reaches.
		void sendPitch(const char* command, engine::Json parameters = engine::Json::object());
		std::optional<engine::Json> withPitchSelection(engine::Json parameters, bool byEvent = false) const;
		bool pressPitch(const Rml::Event& event, Rml::Element& target); // false beside the segments
		void movePitch(const Rml::Event& event);
		void movePitchHandle(const Rml::Event& event);
		void resizePitch(const Rml::Event& event);
		std::vector<int64_t> selectedPitchStarts() const;
		void selectPitch(int64_t start);
		void splitPitch(int64_t frame);
		void gluePitch(int64_t start, const std::string& direction);
		void deletePitch();
		bool pressPitchKey(const Rml::Event& event);
		void renderPitch();
		void renderPitchGuides(Rml::Element& guides, double range);
		void renderScaleAssistant();
		void askScaleSuggestions();
		std::vector<int> scaleNotesAt(int64_t frame) const;
		double snapToScale(double pitch, int64_t frame, const std::string& snapMode) const;
		engine::Json scaleTargetParameters() const;
		bool useEditorScale() const;
		bool useChordTrack() const;
		bool showScaleNoteGuides() const;
		bool snapPitchEditing() const;
		bool scaleAssistantActive() const;
		int scaleRoot() const;
		std::string scaleType() const;
		std::string chordTrackMode() const;
		// The pointer for what a press with the modifiers held does there (docs/features/pointers.md).
		void showPointer(HeldModifiers keys, Rml::Element& target);
		void changed(Rml::Event& event, Rml::Element& target);
		void ask(bool overview);
		void zoom(double factor, double around);
		// The wheel over the display or the ruler scrolls, with Ctrl (Cmd) it zooms around the mouse (p. 101).
		void wheel(Rml::Event& event);
		void setZoom(std::array<double, 3> view, bool remember = true);
		void fit(double from, double to);
		void reveal(double from, double to); // scrolls the display to show these frames, at the same zoom
		void editRegion(Rml::Element& cell); // a field instead of a region's name, start or end in the list
		void finishEditing(bool keep);       // Enter (and leaving the field) or Escape
		// Plays the clip, in its frames; loop: from to back to from, on and on.
		void auditionClip(int64_t from, std::optional<int64_t> to, bool loop = false);
		void audition(); // the Audition button
		bool auditioning() const { return m_auditioned != 0 && m_auditioned == m_clip; }
		void stopAudition(); // if the clip shown is auditioned
		void renderAudition();
		void followTransport(const engine::Json& status); // transport.changed's or transport.get's
		void moveCursor(int64_t sample);                  // the project cursor, and the view with Auto-Scroll
		void renderCursor();
		void scrub(double frame);
		void sendProcess(const engine::Json& parameters);
		void sendFromHitpoints(const engine::Json& parameters); // event.fromHitpoints, a failure in the message
		void cancelQuestion();
		void takeSharedCopies(const engine::Json& value, bool fromChange);

		float dpRatio() const;
		double displayWidth() const; // dp
		double frameAt(const Rml::Event& event) const;
		double draggedFrame(const Rml::Event& event, Drag drag) const; // frameAt, on the grid for some drags
		engine::SnapSettings snapSettings() const;
		engine::SnapGrid snapGrid(engine::GridFormat format) const;
		double snapFrame(double frame) const; // with Snap On, the grid line nearest to a clip frame
		void renderSnap();                    // Snap On/Off, Show/Hide Grid and Grid Type
		void renderGrid();                    // the grid in the waveform display
		int64_t projectSample(double frame) const;
		bool hasEvent() const { return m_length > 0; }
		std::pair<int64_t, int64_t> rangeOrEvent() const; // the selection range, or the event's section
		const engine::Json* region(uint64_t id) const;
		const engine::Json* clip() const;
		uint64_t firstSelectedMidiTrack() const; // 0 for none
		double sampleRate() const;

		EngineBinding& m_binding;
		const StringTable& m_strings;
		UserFramesSetting m_userFrames;
		Rml::ObserverPtr<Rml::Element> m_root;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers after it went
		engine::Json m_project = engine::Json::object();
		engine::Json m_view = engine::Json::object();
		bool m_showGrid = true;                             // Show/Hide Grid (p. 630)
		std::string m_gridRows;                             // the grid lines shown, as last built
		std::optional<engine::GridFormat> m_gridMenuFormat; // the format the grid type menu lists
		bool m_loading = false;
		bool m_stale = false;
		SampleTool m_tool = SampleTool::Range;

		// What the view shows, from m_view and the project.
		uint64_t m_event = 0;
		uint64_t m_clip = 0;
		uint64_t m_media = 0;
		int64_t m_length = 0; // the clip's frames
		int64_t m_offset = 0;
		int64_t m_eventLength = 0;
		int64_t m_clipStart = 0; // project samples
		double m_ratio = 1.0;
		int64_t m_selectionStart = 0;
		int64_t m_selectionEnd = 0;
		double m_snapPoint = 0.0; // clip frames, where the event snaps

		double m_start = 0.0;
		double m_scale = 0.0;                          // 0 until it has fitted the clip
		uint64_t m_fitted = 0;                         // the event it fitted
		uint64_t m_region = 0;                         // the region selected in the list
		std::string m_regionRows;                      // the regions list's rows, as last built
		bool m_editHitpoints = false;                  // Edit Hitpoints: the display's gestures edit them
		std::string m_hitpointRows;                    // the hitpoints shown, as last built
		int64_t m_hitpoint = 0;                        // the hitpoint dragged, by position
		int64_t m_sliceEnd = 0;                        // where the slice played last ends, in clip frames
		bool m_freeWarp = false;                       // Free Warp: the display's gestures edit warp markers
		std::string m_markerRows;                      // the warp markers shown, as last built
		int64_t m_marker = -1;                         // the warp marker dragged, by position; -1 for a new one
		bool m_editPitch = false;                      // Edit Pitch: the segments show, and drags move them
		std::string m_pitchSnap = "absolute";          // Pitch Snap Mode, as clip.movePitchSegments names it
		std::set<int64_t> m_pitchSelection;            // the segments selected, by start
		std::optional<std::set<int64_t>> m_pitchClick; // those a press selects if no drag comes of it
		std::string m_pitchRows;                       // the segments shown, as last built
		double m_pitchLow = 48.0;                      // the MIDI notes at the display's bottom and top
		double m_pitchHigh = 72.0;                     //
		double m_pitchPressY = 0.0;                    // where the drag of segments started, in pixels
		double m_pitchMoved = 0.0;                     // semitones it goes, before snapping
		std::string m_pitchDragSnap;                   // the snap mode it has with the modifier keys held
		std::string m_pitchHandle;                     // the control dragged: resize, warp, tilt, rotate, anchor, range
		std::string m_pitchEdge;                       // "start" or "end" while a segment's edge is dragged
		int64_t m_pitchEdgeSegment = 0;                // the segment whose edge is dragged, by start
		double m_pitchHandleStart = 0.0;               // where the control's drag started: mouse y or a clip frame
		double m_pitchHandlePressX = 0.0;              // where the control's drag started across, in pixels
		double m_pitchHandleValue = 0.0;               // how far it moved it: semitones, frames or a fraction
		bool m_pitchHandleActive = false;              // the drag passed the drag threshold; a click selects instead
		std::optional<int64_t> m_pitchSplitAt;         // the frame clicked to split on release if no drag
		std::string m_pitchGlue;                       // "previous" or "next": gluing clicked on release if no drag
		bool m_pitchControl = false;                   // the press was on a segment's split or glue control
		std::optional<std::pair<int64_t, int64_t>> m_pitchPendingStart; // a resized segment's old and new start
																		// until the project shows it
		engine::Json m_scaleSuggestions = engine::Json::array();        // the Scale Assistant's suggestions
		std::string m_scaleSuggestionKey;                               // what they were asked for
		std::string m_scaleSuggestionRows;                              // the suggestions menu, as last built
		std::array<bool, 2> m_asking = {false, false}; // media.peaks in flight: the display's, the overview's
		std::array<bool, 2> m_again = {false, false};  // asked again meanwhile

		// The field a region's name, start or end is typed in, in the regions list.
		Rml::ObserverPtr<Rml::Element> m_editing;
		uint64_t m_editedRegion = 0;
		std::string m_editedField; // name, start or end
		std::string m_edited;      // what it showed

		Drag m_drag = Drag::None;
		double m_pressed = 0.0; // clip frames
		double m_dragged = 0.0;
		uint64_t m_auditioned = 0;    // the clip that audition.changed says plays, 0 for none
		bool m_auditionLoop = false;  // Audition Loop, for the next audition
		double m_auditionLevel = 1.0; // Audition Volume, linear, for the next auditions
		bool m_autoScroll = false;
		bool m_playing = false;
		int64_t m_cursor = 0; // the project cursor, project samples
		std::function<int64_t()> m_playbackPosition;
		std::optional<Subscription> m_position; // m_playbackPosition while the project plays
		std::vector<Subscription> m_subscriptions;
		Rml::ObserverPtr<Rml::Element> m_question;
		engine::Json m_processParameters;
		uint64_t m_processEpoch = 0; // invalidates answers after the view or project changed
		uint64_t m_processJob = 0;
		bool m_processPending = false;
		std::string m_sharedCopies = "openOptionsDialog"; // editing.onProcessingSharedClips
		bool m_sharedCopiesKnown = false;                 // settings.changed came before settings.get's answer
		bool m_levelDb = false;
		bool m_halfAxis = false;
		std::map<int64_t, float> m_drawSamples;
		int m_drawChannel = 0;
		int64_t m_drawLast = 0;
		engine::Json m_curveBefore;
		engine::Json m_curvePoints;
		engine::Json m_curveSeed;
		std::optional<size_t> m_curvePoint;
		std::map<int64_t, double> m_curveDrawn;
		double m_curvePressY = 0.0;
		double m_curveGain = 1.0;
		bool m_curveFreehand = false;
		TimeContext m_time;
		double m_gain = 1.0;
		std::vector<std::array<double, 3>> m_zoomUndo;
		std::vector<std::array<double, 3>> m_zoomRedo;
		int m_zoomGesture = 0;
		std::string m_regionEdge;
		engine::Json m_draggedRegion;
		std::function<void(const engine::Json&, float, float)> m_regionDrop;
		std::function<std::vector<uint64_t>()> m_selectedTracks;
		std::unique_ptr<Toolbox> m_toolbox;
		const std::string m_closeEvent;
	};
}
