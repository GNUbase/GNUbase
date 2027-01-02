// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/instrumentchoices.h"
#include "ui/mixer.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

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

// The track list (#81): the project window's tracks beside the event display's lanes, with their controls.
// docs/features/track-list.md describes it.
namespace gnubase::ui
{
	// The RML of a control of ui.trackControls as the track list draws it, for the track controls settings dialog's
	// preview, with its tooltip and shortcut from the string table. Throws std::out_of_range for a name that is no
	// control.
	std::string trackControlRml(const StringTable& strings, const std::string& control);

	class MeterReader;
	class TrackMeters;

	// Fills an element of a document with a row per track of the event display's project, at its lanes' heights and
	// scrolled with them: a <listview multiple> with a tree row (<listitem>) per track, whose value is the track's id,
	// with its name (.track-name) and its controls (button.toggle with a control attribute) in its controls area
	// (.track-controls), in the order and choice of the user setting ui.trackControls, and the name and the controls
	// area as wide as ui.trackWidths says. The controls send engine commands; whichever client changes the project,
	// the rows show it. Use it on the UI thread; the display and the binding must outlive it. If the element goes,
	// the list shows nothing more.
	//
	// The list view selects tracks (click, Ctrl-click, Shift-click, which deselects a selected track, the arrow keys)
	// and folds folders. A double click on a name renames the track, one in the empty area below the tracks adds a
	// track (addTrack); a drag of a row moves the selected tracks there, into a folder when dropped on the middle of
	// a folder's row; a drag of a row's lower edge sets its track's height, with Ctrl every track's; the wheel
	// scrolls the display.
	class TrackList final : private Rml::EventListener
	{
	public:
		TrackList(EventDisplay& display, EngineBinding& binding, MeterReader& meters, const StringTable& strings,
			Rml::Element& root);
		~TrackList() override;
		TrackList(const TrackList&) = delete;
		TrackList& operator=(const TrackList&) = delete;
		TrackList(TrackList&&) = delete;
		TrackList& operator=(TrackList&&) = delete;

		// The selected tracks, top to bottom, and selecting them (the list view's value).
		std::vector<uint64_t> selection() const;
		// The same with the selected rows of input and output busses (#2761), whose ids the automation functions take
		// as tracks'; everything else works on tracks only.
		std::vector<uint64_t> selectedRows() const;
		void select(const std::vector<uint64_t>& tracks);
		// Runs listener whenever tracks are selected, by select or by the user in the list, also the same ones again.
		void onSelected(std::function<void()> listener) { m_onSelected = std::move(listener); }
		// Selects tracks that the user just added in this window and scrolls them into view, opening the folders they
		// are in, once the display's project has them; another selection before that drops them.
		void selectAdded(const std::vector<uint64_t>& tracks);
		// Whether the track is in the list: not one that the track visibility hides (a folded folder's tracks are).
		bool shows(uint64_t track) const;
		// The selected automation tracks' lanes (#125): a click on an automation track's row, beside its buttons,
		// selects it, Ctrl or Shift adds or removes it, a click on a track's own row deselects them. So do presses in
		// the event display: one on an automation track selects it, a right click elsewhere deselects them. Unadded
		// lanes (#1918) only with unadded, for the paste, which adds them: they have no automation to copy.
		std::vector<uint64_t> selectedLanes(bool unadded = false) const;
		// Deselects them, as a click on a track's own row does: for the user selecting tracks elsewhere, e.g. in a
		// mixer.
		void deselectLanes();
		// The element in a track's row that hosts its in-place editor's keyboard (#1766, reference manual p. 1259):
		// the .track-keyboard at the row's right edge, while the track's in-place editor is open, else null. The
		// in-place editor fills it with the keyboard (ui/inplaceeditor.h, ui/keyeditor.h).
		Rml::Element* inPlaceKeyboard(uint64_t track) const;
		// The element in a track's row that hosts its in-place editor's controller lane headers, under the keyboard:
		// the .track-lane-headers at the row's right edge, while the track's in-place editor is open, else null.
		Rml::Element* inPlaceLaneHeaders(uint64_t track) const;
		// Whether automation.copy copied automation (its event automation.copied) since the project started: when the
		// Paste Automation commands have something to paste.
		bool automationCopied() const { return m_automationCopied; }
		// Whether a selected folder has a group channel (withGroupChannel) or has none: when Disable or Enable Group
		// Channel has something to do.
		bool selectsFolder(bool withGroupChannel) const;
		// Whether a selected track has a type, as track.add names them: e.g. when Set Root Key for Unassigned Events
		// is in the context menu of the transpose track.
		bool selectsType(const std::string& type) const;
		// Whether a selected track has versions: an audio, instrument or MIDI track (docs/features/track-versions.md).
		bool selectsVersions() const;

		// Folding (reference manual p. 225): the tracks inside a folded folder are hidden, in the event display too.
		// The heights and the folded folders are the project's (trackLayout.get, trackLayout.set), saved with it;
		// another project replaces them, and clears the selection.
		bool folded(uint64_t folder) const { return m_folded.count(folder) != 0; }
		void setFolded(uint64_t folder, bool folded);

		// Starts renaming a track: its name becomes a text field, which Enter or leaving it sends, Escape drops.
		void rename(uint64_t track);

		// The user settings as the list last heard of them: ui.removeTracksWarning (Remove Selected Tracks asks
		// before it removes tracks that aren't empty, in the document's remove-tracks.rml) and
		// ui.upDownSelectsTracksOnly (Up and Down leave the event display's selection alone).
		bool warnsBeforeRemoving() const { return m_warnBeforeRemoving; }
		bool upDownSelectsTracksOnly() const { return m_upDownTracksOnly; }
		// Whether the track picture squares show (Show Track Pictures, reference manual pp. 194-195): the user
		// setting ui.showTrackPictures.
		bool showsTrackPictures() const { return m_showPictures; }

		// The commands that key commands and menus bind to, by id: track.selectPrevious and track.selectNext (Up and
		// Down, in the list too, which also select the first event on the new track while the event display has one
		// selected, unless ui.upDownSelectsTracksOnly), track.rename (the first selected track),
		// track.removeSelected (asks first for tracks that aren't empty, see warnsBeforeRemoving),
		// track.muteSelected, track.soloSelected, track.recordEnableSelected, track.monitorSelected and
		// track.writeSelected (the selected tracks' switches, toggleSelected),
		// track.duplicateSelected, track.disableSelected, track.enableSelected, track.setRecordFolderSelected (asks for
		// the folder that the selected audio tracks record into), track.toggleFolding (the selected
		// folders), track.foldAll, track.unfoldAll and track.flipFolding; track.freezeSelected (freezes the selected
		// audio and instrument tracks, or unfreezes them if every one is frozen), track.freezeSelectedSettings (the
		// same, asking for its options first in the document's freeze-options.rml or unfreeze-options.rml),
		// track.renderSelected (renders them in place, or the event display's selected events and parts or selection
		// range) and track.renderSettings (the same, asking for the options first in the document's
		// render-settings.rml); and for folder tracks
		// track.enableSelectedGroupChannels, track.disableSelectedGroupChannels, track.moveSelectedToNewFolder and
		// track.moveSelectedToNewFolderWithGroupChannel; and for automation tracks
		// (#121) track.toggleAutomationSelected (shows the selected tracks' automation, or hides it if every one shows
		// it), track.showUsedAutomation and track.hideAllAutomation; and for copying automation to other tracks between
		// the locators (#125) track.copyAutomationAll, track.copyAutomationSelected,
		// track.copyAutomationSelectedParameters (the selected automation tracks), track.pasteAutomationAll,
		// track.pasteAutomationSelected and track.pasteAutomationSelectedParameters; and for the track versions
		// (docs/features/track-versions.md) of the selected audio, instrument and MIDI tracks trackVersions.new,
		// trackVersions.duplicate, trackVersions.rename (which asks in the document's rename-version.rml),
		// trackVersions.remove, trackVersions.selectSameId and trackVersions.assignCommonId.
		//
		// A track with a channel has Show/Hide Automation (.automation-toggle, .checked while shown) in its lower
		// left corner, and below its own row a .automation-row[lane] per automation track the event display shows:
		// its parameter (.automation-parameter), which opens the parameter selector #automation-parameter-menu of the
		// document with a search field, Remove Parameter, Remove Unused Parameters, Show Only Automation Tracks of a
		// plugin and the track's parameters; Read (.automation-read), Write (.automation-write: .checked while the lane
		// writes, .writing while a write pass runs on it) and Append Automation Track (.automation-append).
		const std::map<std::string, std::function<void()>>& actions() const { return m_actions; }
		// Whether track.removeSelected's question about tracks that aren't empty is open.
		bool asksToRemove() const { return m_removeDialog.get() != nullptr; }
		// A marker track's controls (reference manual pp. 422-423): Add Position Marker (addPositionMarker) at the
		// cursor, Add Cycle Marker (addCycleMarker) at the locators, Activate Track (activateMarkerTrack, .checked on
		// the active one), and the drop-down lists of its markers Locate (markerLocate), which locates to the marker
		// chosen, Cycle (markerCycle), which sets the locators to it, and Zoom (markerZoom), which zooms to it. The
		// listener hears of the marker that Locate chooses (rename false), to select it, and of the one that a
		// Shift-click on Add Cycle Marker adds (rename true), to name it.
		void onMarker(std::function<void(uint64_t marker, bool rename)> listener) { m_onMarker = std::move(listener); }
		// The arranger track's Open Arranger Editor (arrangerEditor, reference manual p. 164) calls the listener.
		void onArrangerEditor(std::function<void()> listener) { m_onArrangerEditor = std::move(listener); }
		// A double click on a track's picture square (reference manual p. 195): open the Track Pictures Browser for
		// the track, in the window of the element.
		void onChoosePicture(std::function<void(Rml::Element& from, uint64_t track)> listener)
		{
			m_onChoosePicture = std::move(listener);
		}
		// An instrument track's Edit Instrument (editInstrument, reference manual p. 194) calls the listener with its
		// channel.
		void onEditInstrument(std::function<void(uint64_t channel)> listener)
		{
			m_onEditInstrument = std::move(listener);
		}
		// Signature Track Options' click pattern items (reference manual p. 163) call the listener with
		// copyClickPattern, pasteClickPattern, applyClickPattern, resetClickPattern or showClickPatterns, which reads
		// Hide Click Patterns while they are shown (ui::SignatureLane).
		void onClickPatternOption(std::function<void(const std::string&)> listener)
		{
			m_onClickPatternOption = std::move(listener);
		}
		// How the render dialog's File Path and Set Record Folder choose a folder: in a file dialog with the title,
		// then calls back with it.
		using ChooseFolder =
			std::function<void(const std::string& title, std::function<void(const std::string& folder)> chosen)>;
		void onChooseFolder(ChooseFolder chooser) { m_chooseFolder = std::move(chooser); }
		// Freeze Channel in the inspector and the mixer (reference manual pp. 220, 991-993), for one track: opens
		// the document's freeze-options.rml for an audio or instrument track that isn't frozen, else
		// unfreeze-options.rml for a frozen one. The dialog loads into the window of from, or the track list's own
		// window for a null from, as the inspector's button asks.
		void freezeChannelSettings(Rml::Element* from, uint64_t track);

	private:
		// A track as the list shows it, from the event display's project.
		struct Row
		{
			uint64_t id = 0;
			std::string type;
			uint64_t parent = 0;
			int level = 0;
			uint64_t channel = 0;
			bool holds = false; // events, parts, markers or automation
		};

		enum class Drag : uint8_t
		{
			None,
			Pressed,          // on a row, not moved yet
			Move,             // moves the selected tracks
			Height,           // a row's lower edge
			AutomationHeight, // an automation track's lower edge
			LanePressed,      // on a lane's header, not moved yet
			LaneMove,         // moves the selected lanes of its track
			LaneHeight,       // a lane's lower edge
		};

		void ProcessEvent(Rml::Event& event) override;
		bool alive() const { return static_cast<bool>(m_root); }
		float dpRatio() const;

		void layout();
		void build();       // the rows, from the project
		void showState();   // names, controls and state classes
		void showInPlace(); // the rows of tracks with open in-place editors: Edit In-Place and the toolbar triangle
		bool showTempo();   // the tempo track's Current Tempo and Type of New Tempo Points; whether a text changed
		void followTransport(const engine::Json& status); // Current Tempo, also while playing (#831)
		// The cursor watch while playing, which Current Tempo follows (#831): only while the list has the field, so
		// that the frames of other projects cost nothing (#1338). Made and dropped as playback and the rows change.
		void followTempo();
		void place(); // heights and scrolling, from the display's lanes
		void hide();  // tells the display which tracks folded folders and the track visibility hide
		void fold(std::set<uint64_t> folders); // folds those folders, unfolds the others, and tells the engine
		// The heights and folded folders from trackLayout.get or trackLayout.changed; replace drops the other heights.
		void loadLayout(const engine::Json& layout, bool replace);
		void readLayout(bool replace); // trackLayout.get, into loadLayout
		// trackLayout.set; if it fails, the list reads the project's layout again.
		void setLayout(engine::Json parameters);
		void endHeightDrag(); // sends the heights the drag changed
		void loadControls(const engine::Json& value);
		// A tempo typed into the tempo track's Current Tempo, or the type chosen in Type of New Tempo Points.
		void tempoChanged(Rml::Element& field, const Rml::Event& event);
		void loadWidths(const engine::Json& value);
		// ui.trackControlGroups and ui.trackControlPresets, for the rows' groups and Switch Presets.
		void loadGroups(const engine::Json& value);
		void loadPresets(const engine::Json& value);
		// The three settings as a preset (a value of ui.trackControlPresets) sets them, by key.
		std::map<std::string, engine::Json> presetSettings(const engine::Json& preset) const;
		// Fills the document's #track-presets-menu and #track-preset-name from the presets and the settings.
		void showPresets();
		void presetsMenuEvent(Rml::Event& event);

		const Row* rowOf(Rml::Element* element) const;
		Rml::Element* rowElement(uint64_t track) const;
		const engine::Json* channelOf(const Row& row) const;
		// Whether it has automation tracks: a track with a channel, or a bus.
		static bool automatable(const Row& row) { return row.channel != 0 || row.type == "bus"; }
		std::vector<std::string> controlsOf(const Row& row) const;
		// A click on a track control, the button that was clicked; solo takes Ctrl (exclusive) and Alt (solo defeat),
		// see soloClick. A switch goes from what its button shows and shows what it sends at once (#1852).
		void control(Rml::Element& button, const Row& row, const std::string& name, bool exclusive = false,
			bool defeat = false, bool shift = false);
		struct PendingClick; // below, with m_pendingClicks
		// Shows a switch's click on its button, keeps it there while its command is out, and returns the command's
		// done: a refused command shows the engine's state again.
		std::function<void(const engine::Result&)> showClick(
			Rml::Element& button, uint64_t track, const std::string& name, bool checked, bool defeated = false);
		// The same without the button, for a switch that a command changed: showState shows it.
		std::function<void(const engine::Result&)> switchSent(
			uint64_t track, const std::string& name, bool checked, bool defeated);
		// Whether a track's switch is on, by the display's project: mute, solo, record, monitor, write and the other
		// channel switches, and the chord and transpose tracks' own.
		bool switchedOn(const Row& row, const engine::Json& track, const std::string& name) const;
		// Mute, Solo, Record Enable, Monitor and Write of the selected tracks (reference manual pp. 1562-1564): all on
		// if one of them is off, else all off, as one undo step. Tracks without the switch are left out.
		void toggleSelected(const std::string& name, const std::string& description);
		// The click a switch shows instead of the display's project, or null once the project has caught up with it.
		const PendingClick* pendingClick(uint64_t track, const std::string& name) const;
		// A marker chosen in a marker track's Locate, Cycle or Zoom list.
		void markerChange(Rml::Element& control, const std::string& value);
		// An option chosen in the signature track's Signature Track Options (reference manual pp. 163-164): clicked, or
		// the list closed on it with a click or Enter. Not the options the arrow keys move over while the list is open.
		void signatureOption(Rml::Element& control, const std::string& value);
		// A ruler track's time format chosen or time offset typed (reference manual p. 159).
		void rulerChange(Rml::Element& control, const std::string& value);
		// MIDI output choices follow port events and keep pending choices over older project reads.
		void readOutputPorts(const engine::Json& ports);
		engine::Json outputChannel(const engine::Json& channel) const;
		void outputChange(Rml::Element& control, const std::string& value);
		// The MIDI channel a MIDI track's row chose (channel.set midiChannel).
		void midiChannelChange(Rml::Element& control, const std::string& value);
		// The Volume and Pan sliders (reference manual pp. 192-193): a channel's volume and pan, or a MIDI channel's
		// midiVolume and midiPan, one undo step per gesture.
		void sliderChange(Rml::Element& control, const Rml::Event& event);
		void showLevel(Rml::Element& slider, const Row& row, const engine::Json* channel, const engine::Json& project);
		// The patch a MIDI track's Programs chose (channel.set program and bank), or the program an instrument track's
		// chose (instrument.loadProgram).
		void programChange(Rml::Element& control, const std::string& value);
		void instrumentChange(Rml::Element& control, const std::string& value); // channel.set instrument
		void step(int direction);
		void reveal(uint64_t track); // scrolls the display so that the track's lane shows
		void showAdded();            // selectAdded's tracks, if the project has them
		void finishRename(bool keep);

		void mouseDown(Rml::Event& event);
		// What a press on the target at y, in the window's pixels, sizes: the row of the lane or automation track or
		// the listitem of the track whose lower edge is there, null where a press does something else.
		Rml::Element* heightEdge(Rml::Element* target, float y) const;
		// Gives the element whose lower edge is under the mouse the resize cursor (setPointer).
		void showHeightEdge(Rml::Element* edge);
		void mouseMove(Rml::Event& event);
		void mouseUp(Rml::Event& event);
		// Where a drag at y (window pixels) drops: the folder to go into and the track to go before (0: the end).
		std::pair<uint64_t, uint64_t> dropAt(float y) const;
		void move(uint64_t parent, uint64_t before);

		// Whether a display lane is a track's own, not one of its lanes (#99) or automation tracks; the display lane
		// after a track's row, which reaches over its lanes and automation tracks.
		bool ownLane(size_t lane) const;
		size_t rowEnd(size_t lane) const;

		// Paste Automation of Selected Parameters, which adds the unadded lanes in its undo step (#1918).
		void pasteSelectedParameters();
		// Lanes (#99, reference manual p. 227): a header per lane below a track's own row, a .lane-row[take] with its
		// name (.lane-name) and Solo (.lane-solo, .checked while it is on: track.set soloLanes).
		// A press on a header selects its lane (.selected), which Create Versions from Lanes takes, and a drag moves
		// the selected lanes of its track (track.moveLanes) or, at its lower edge, sizes it (trackLayout.set
		// laneHeights).
		void showLaneRows(Rml::Element& row, size_t lane, size_t end); // display lanes lane+1 to end
		using Lane = std::pair<uint64_t, int>;                         // a track and its lane
		std::optional<Lane> headerAt(Rml::Element* element) const;     // the lane whose header it is in
		void headerDown(Rml::Event& event, const Lane& lane);          // a mouse press on it
		void headerMove(double dy, float y);                           // a drag from it
		void moveLanes();                                              // where the line shows
		void endLaneHeightDrag();
		std::vector<int> selectedLanesOf(uint64_t track) const; // those that show
		void createVersionsFromLanes();
		std::function<void(const engine::Result&)> refusal(); // shows why the engine refuses a command
		// Automation tracks (#121): the rows below a track's own, at its automation lanes' heights.
		void showAutomationRows(Rml::Element& row, size_t lane, size_t end); // display lanes lane+1 to end
		const engine::Json* laneOf(uint64_t lane) const;                     // as project.get has it, or unadded
		const engine::Json* targetOf(const engine::Json& lane) const;        // its automationLane.targets entry
		void openParameters(uint64_t lane);                // fills the parameter selector for the automation track
		uint64_t laneAt(Rml::Element* element) const;      // the lane of the automation row it is in, or 0
		void selectLane(Rml::Event& event, uint64_t lane); // a mouse press on an automation row, or a track's (0)
		void showLaneSelection();
		void parameterEvent(Rml::Event& event);

		// The selected tracks without those inside other selected folders.
		std::vector<uint64_t> topSelection() const;
		// Remove Selected Tracks: removes the tracks, after asking if they, or tracks inside them, hold anything.
		void removeSelected();
		// A double click in the list's empty area or below the event display's tracks (reference manual p. 198): a
		// track like the lowest selected audio or MIDI track, with its input and output, below it; a MIDI track below
		// another selected track; without one, a MIDI track at the end.
		void addTrack();
		void removeTracks(const std::vector<uint64_t>& tracks);
		void closedRemoveDialog(Rml::Event& event);
		// The chord track's dialogs (docs/features/chord-track.md): Create Chord Events (create-chord-events.rml) and
		// Map to Chord Track (map-to-chord-track.rml) for MIDI parts.
		void openChordDialog(const char* file, std::vector<uint64_t> parts);
		void closedChordDialog(Rml::Event& event);
		// Render in place and freeze (docs/features/render-in-place.md): the Render Tracks or Render Selection dialog
		// (render-settings.rml) for target, track.renderInPlace's tracks and selection, or Freeze Channel Options
		// (freeze-options.rml) for target's tracks, filled from options, render.options or track.freeze's tail and
		// includeInserts (render.freezeTail, render.freezeInserts), or Unfreeze Channel Options (unfreeze-options.rml)
		// with track.unfreeze's deleteFiles (render.deleteFreezeFiles). The dialog loads into the window of from,
		// the element that asked for it, or the track list's own window without one.
		void openRenderDialog(const char* file, engine::Json target, const engine::Json& options,
			const Rml::ObserverPtr<Rml::Element>& from = {});
		void closedRenderDialog(Rml::Event& event);
		// A user setting read with settings.get, then called back with its value.
		void readSetting(const char* key, std::function<void(const engine::Json&)> then);
		// track.freeze's tail and includeInserts from the user settings render.freezeTail and render.freezeInserts.
		void withFreezeOptions(std::function<void(const engine::Json&)> then);
		// track.unfreeze's deleteFiles from the user setting render.deleteFreezeFiles; ask opens unfreeze-options.rml.
		void unfreezeTracks(std::vector<uint64_t> tracks, bool ask, Rml::ObserverPtr<Rml::Element> from = {});
		// Freezes the tracks that aren't frozen, or unfreezes them when every one is; ask opens the freeze and unfreeze
		// dialogs, else the commands run with the saved settings. from is the element whose window the dialogs open
		// in, empty for the track list's own window.
		void freezeTracks(const std::vector<uint64_t>& tracks, bool ask, Rml::ObserverPtr<Rml::Element> from = {});
		// Runs the commands as one undo step; done, if any, gets its result.
		void transaction(const std::string& description, engine::Json commands,
			std::function<void(const engine::Result&)> done = {});
		// Track versions (docs/features/track-versions.md): the selected audio, instrument and MIDI tracks, and the
		// first one's versions in the Project menu's Track Versions, where a click activates one on them.
		std::vector<uint64_t> versioned() const;
		void showVersions();
		void versionEvent(Rml::Event& event);
		// The Track Versions pop-up menu (reference manual p. 231): the arrow at a track's name opens the document's
		// #track-versions-menu, which the list fills with that track's versions and its functions, and runs clicks on.
		void openVersionsMenu(uint64_t track);
		void versionsMenuEvent(Rml::Event& event);
		// Rename Version (p. 236): names the selected tracks' active version, asking in rename-version.rml.
		void openRenameDialog();
		void closedRenameDialog(Rml::Event& event);
		// The arranger the arranger track's controls show (arranger.get); the display's project must be read.
		const engine::Json& arranger() const;

		EventDisplay& m_display;
		EngineBinding& m_binding;
		const StringTable& m_strings;
		UserFramesSetting m_userFrames;
		InstrumentChoices m_instruments; // for instrument tracks' Instrument and Programs
		std::string m_stepOwner;
		std::string m_outputStep;
		widgets::Options m_outputPorts;
		bool m_portsKnown = false;
		bool m_shiftAlt = false;
		bool m_signatureOptionPressed = false; // the press on an option of Signature Track Options, whose click chooses
		bool m_showingOutput = false;
		std::set<uint64_t> m_rendering;
		std::map<uint64_t, std::set<uint64_t>> m_renderJobs;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::Element* m_document = nullptr;
		Rml::Element* m_rows = nullptr; // clips the list view
		Rml::Element* m_view = nullptr; // the <listview>
		Rml::Element* m_dropLine = nullptr;
		Rml::Element* m_parameterMenu = nullptr; // the document's #automation-parameter-menu
		uint64_t m_parameterLane = 0;            // the automation lane it was opened for
		Rml::Element* m_versionMenu = nullptr;   // the document's #track-versions-list
		std::string m_versionRml;                // what it shows
		Rml::Element* m_presetsMenu = nullptr;   // the document's #track-presets-menu
		Rml::Element* m_presetName = nullptr;    // its #track-preset-name
		Rml::Element* m_versionsMenu = nullptr;  // the document's #track-versions-menu
		std::set<uint64_t> m_selectedLanes;      // the selected automation tracks' lanes
		std::set<Lane> m_selectedHeaders;        // the selected lanes of tracks
		bool m_automationCopied = false;
		std::set<uint64_t>
			m_writing; // the automation lanes write passes run on (automation.writing), for the W buttons
		std::map<uint64_t, double> m_writingDeltas; // and their writing lanes' deviation from the previous curve
		std::vector<Row> m_tracks;                  // every track in the project's order
		std::map<uint64_t, size_t> m_index;
		std::set<uint64_t> m_folded;
		int m_foldsSent = 0; // the list's own changes of the folded folders that the engine hasn't answered yet
		std::set<uint64_t> m_filtered;                    // what the track visibility hides (#166)
		std::set<std::string> m_filteredTypes;            // the track types the track type filter hides (#166)
		engine::Json m_controls = engine::Json::object(); // ui.trackControls
		engine::Json m_widths = engine::Json::object();   // ui.trackWidths
		engine::Json m_groups = engine::Json::object();   // ui.trackControlGroups
		engine::Json m_presets = engine::Json::object();  // ui.trackControlPresets
		// ui.trackWidths defaults by type, from settings.list; until they arrive the rows keep their style sheet widths
		engine::Json m_defaultWidths = engine::Json::object();
		std::string m_tempoType = "auto";                // editing.tempoType
		engine::Json m_devices = engine::Json::object(); // midi.devices, for Programs
		bool m_devicesKnown = false;                     // settings.changed came before settings.get's answer
		// The rows' Current Tempo and Type of New Tempo Points, kept by showState so that a frame doesn't search for
		// them (#1406); one whose row went is null.
		std::vector<Rml::ObserverPtr<Rml::Element>> m_tempoFields;
		bool m_showingTempo = false;        // the tempo controls' change events aren't the user's
		uint64_t m_loads = 0;               // the display's, when the rows were last built
		std::set<uint64_t> m_inPlaceShown;  // the display's open in-place editors, as showInPlace showed them
		std::set<uint64_t> m_toolbarsShown; // and those of them that show their toolbars
		bool m_layingOut = false;
		uint64_t m_renaming = 0;
		std::string m_renamed;                         // the name before renaming
		bool m_warnBeforeRemoving = true;              // ui.removeTracksWarning
		bool m_upDownTracksOnly = false;               // ui.upDownSelectsTracksOnly
		bool m_selectOnSolo = false;                   // ui.selectOnSolo
		bool m_showVersionName = true;                 // ui.showVersionName
		bool m_colorizeTracks = false;                 // ui.colorizeTracks
		bool m_colorizeFolders = false;                // ui.colorizeFolderTracks
		bool m_showPictures = false;                   // ui.showTrackPictures
		int64_t m_colorStrength = 50;                  // ui.colorStrength
		Rml::ObserverPtr<Rml::Element> m_removeDialog; // remove-tracks.rml while open
		std::vector<uint64_t> m_removing;              // the tracks it asks about
		Rml::ObserverPtr<Rml::Element> m_chordDialog;  // a chord track dialog while open
		std::vector<uint64_t> m_chordParts;            // the MIDI parts it is for
		Rml::ObserverPtr<Rml::Element> m_renderDialog; // a render or freeze dialog while open
		engine::Json m_renderTarget;                   // what it renders, see openRenderDialog
		engine::Json m_renderOptions;                  // the options it opened with
		Rml::ObserverPtr<Rml::Element> m_renameDialog; // rename-version.rml while open

		Drag m_drag = Drag::None;
		uint64_t m_dragTrack = 0;
		float m_dragY = 0.0F;                     // where it started, in the window's pixels
		uint64_t m_dragLane = 0;                  // the automation track whose lower edge drags, its lane
		double m_dragHeight = 0.0;                // the track's height then, before zoom
		bool m_dragAll = false;                   // Ctrl: every track's height
		Rml::ObserverPtr<Rml::Element> m_edge;    // what showHeightEdge gave the resize cursor
		std::map<uint64_t, double> m_dragHeights; // the engine's heights, from when a height drag started and since
		std::set<uint64_t> m_dragTracks;          // the tracks whose heights it set; empty unless m_drag is Height
		int m_dragHeader = 0;                     // the lane of m_dragTrack that LanePressed to LaneHeight drag
		EventDisplay::LaneHeights m_laneHeights;  // the engine's, from when a lane's height drag started and since
		std::set<Lane> m_sizedLanes;              // the lanes whose heights it set; empty unless m_drag is LaneHeight
		int m_dropLane = 0;                       // the lane that lanes dropped go before
		uint64_t m_dropParent = 0;                // where a move drops
		uint64_t m_dropBefore = 0;

		// What the rows' switches show while their commands are out (#1852), by track (or automation lane) and control:
		// a project read from before a command doesn't take its click back. A click stays until the display has a read
		// that was handed on after its last command's answer, which shows what the engine made of it.
		struct PendingClick
		{
			int out = 0;           // its commands not answered yet
			uint64_t answered = 0; // when the last one's answer was handed on (EngineBinding::handed)
			bool checked = false;
			bool defeated = false; // solo defeat
		};
		std::map<std::pair<uint64_t, std::string>, PendingClick> m_pendingClicks;
		SoloHold m_soloHold;
		std::unique_ptr<TrackMeters> m_meters; // the rows' level meters (#2891)

		std::map<std::string, std::function<void()>> m_actions;
		std::function<void()> m_onSelected;
		std::function<void(uint64_t, bool)> m_onMarker;
		std::function<void()> m_onArrangerEditor;
		std::function<void(Rml::Element& from, uint64_t track)> m_onChoosePicture;
		std::function<void(uint64_t)> m_onEditInstrument;
		std::function<void(const std::string&)> m_onClickPatternOption;
		ChooseFolder m_chooseFolder;
		std::vector<Subscription> m_subscriptions;
		std::optional<Subscription> m_playback; // while playing, Current Tempo follows the cursor (#831)
		bool m_playing = false;                 // the transport status followTransport last heard
		engine::Json m_arrangerPlaying = engine::Json::object(); // its arranger: the step, repeat and event playing
		engine::Json m_arranger;       // the last arranger.changed (arranger.get), which arranger.setMode sends alone
		uint64_t m_arrangerHanded = 0; // when it was handed on (EngineBinding::handed)
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
		uint64_t m_addTrackMerges = 0; // addTrack's merge keys, one per double click
		std::vector<uint64_t> m_added; // selectAdded's tracks that wait for the project
	};
}
