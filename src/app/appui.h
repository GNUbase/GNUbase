// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "scripting/runtime.h"
#include "ui/chordassistant.h"
#include "ui/colormenu.h"
#include "ui/docking.h"
#include "ui/drummachinepanel.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/extensionpanel.h"
#include "ui/extensionsmenu.h"
#include "ui/gpurenderer.h"
#include "ui/helppanel.h"
#include "ui/infoline.h"
#include "ui/inplaceeditor.h"
#include "ui/inspector.h"
#include "ui/instrumentrack.h"
#include "ui/joystickinput.h"
#include "ui/keycommands.h"
#include "ui/livereload.h"
#include "ui/mainmenu.h"
#include "ui/mappingassistant.h"
#include "ui/markers.h"
#include "ui/mediarack.h"
#include "ui/meterpanel.h"
#include "ui/midieditor.h"
#include "ui/midievents.h"
#include "ui/midiremotepanel.h"
#include "ui/mixer.h"
#include "ui/modulatorspanel.h"
#include "ui/onscreenkeyboard.h"
#include "ui/pannerview.h"
#include "ui/performancemonitor.h"
#include "ui/pluginproblems.h"
#include "ui/poolpanel.h"
#include "ui/projectfiles.h"
#include "ui/quantizepanel.h"
#include "ui/recentprojectsmenu.h"
#include "ui/remotecontroleditor.h"
#include "ui/rmlui.h"
#include "ui/rulertracks.h"
#include "ui/sampleeditor.h"
#include "ui/samplerpanel.h"
#include "ui/sdlwindowsystem.h"
#include "ui/shell.h"
#include "ui/signaturetrack.h"
#include "ui/statusline.h"
#include "ui/stringtable.h"
#include "ui/tempotrack.h"
#include "ui/themes.h"
#include "ui/tracklist.h"
#include "ui/trackvisibility.h"
#include "ui/transport.h"
#include "ui/transportpanelfit.h"
#include "ui/transposetrack.h"
#include "ui/uisettings.h"
#include "ui/videoplayer.h"
#include "ui/widgets.h"
#include "ui/workspacesmenu.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <set>
#include <streambuf>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
	class ElementDocument;
}

namespace gnubase::app
{
	// What the UI's Lua prints: to the app's output, and the last 64 KiB of it for the script console (#209).
	class ScriptOutput : public std::streambuf
	{
	public:
		explicit ScriptOutput(std::ostream& output) : m_output(output) {}

		const std::string& text() const { return m_text; }
		// Where the text starts in all that was printed: it grows when the oldest lines go and with clear.
		uint64_t start() const { return m_start; }
		// Grows with every change of the text.
		uint64_t version() const { return m_version; }
		void clear();

	protected:
		int_type overflow(int_type character) override;
		std::streamsize xsputn(const char* text, std::streamsize count) override;
		int sync() override;

	private:
		std::ostream& m_output;
		std::string m_text;
		uint64_t m_start = 0;
		uint64_t m_version = 0;
	};

	// GNUbase's UI for an engine: SDL3 windows drawn through SDL_GPU, RmlUi with GNUbase's fonts, themes and widgets,
	// and the shell, which follows the user settings and the engine's events and runs key commands, with the main
	// window open. runWindowed
	// runs it; UI tests (tests/uiapp.h) drive the same UI. Throws std::runtime_error if this machine can't show it
	// (ui::GpuUnavailable without an SDL_GPU device) or the fonts and themes in the resources can't be loaded.
	//
	// The UI's Lua (#208) runs on the UI thread, trusted: RmlUi's Lua plugin runs documents' scripts and event
	// handlers on it, with GNUbase's API (scripting/runtime.h) and the UI tools as gnubase.ui (app/uitools.h). Its
	// gnubase.on handlers get the engine's events in the shell's steps; print writes to output.
	class AppUi
	{
	public:
		AppUi(engine::Engine& engine, const std::filesystem::path& resources, const ui::WindowSpec& main,
			std::ostream& output, int msaaSamples = ui::g_defaultMsaaSamples, bool pseudoLocalized = false);
		AppUi(const AppUi&) = delete;
		AppUi& operator=(const AppUi&) = delete;
		AppUi(AppUi&&) = delete;
		AppUi& operator=(AppUi&&) = delete;
		~AppUi() = default;

		// Shows the project window in the main window (resources/ui/project.rml), a docking window with the main menu
		// bar (ui/mainmenu.h) and the track list beside the event display in its main zone, whose commands are key
		// commands in the focus zone "project". Throws std::runtime_error if the document can't be loaded.
		// Also displays the project markers and status line, and opens the Profile Manager if a profile switch is
		// unfinished (profile.list). When live reload (Debug builds) loads the document again, the window is filled
		// again, as it is here.
		ui::EventDisplay& showProject();
		// The project window's track list, null before showProject.
		ui::TrackList* trackList() { return m_trackList.get(); }

		// Opens the markers window in a window of its own (resources/ui/markers.rml), hidden like the main window, or
		// closes it if it is open: the UI command window.markers, Mod+M. Returns it, or null when it closed it.
		// Throws std::runtime_error if the document can't be loaded.
		ui::MarkersWindow* toggleMarkers();
		// The markers window while it is open, or null.
		ui::MarkersWindow* markers() { return m_shell.find(m_markersWindow) != nullptr ? m_markers.get() : nullptr; }
		ui::WindowId markersWindow() const { return m_markersWindow; }
		// Opens the MIDI Remote Mapping Assistant (#193, reference manual pp. 1033-1038) in a window of its own
		// (resources/ui/mapping-assistant.rml), or brings it to the front while it is open: the UI command
		// window.mappingAssistant, which the project window's toolbar runs, and the MIDI Remote tab's button and double
		// click. It shows the surface, or if its id is empty the one that the tab shows, with the control chosen unless
		// its name is empty. Throws std::runtime_error if the document can't be loaded.
		ui::MappingAssistant& openMappingAssistant(const std::string& surface = {}, const std::string& control = {});
		// The mapping assistant's window, 0 or one that is gone while it isn't open.
		ui::WindowId mappingAssistantWindow() const { return m_mappingAssistantWindow; }
		// Opens the Remote Control Editor's window (#194, reference manual pp. 1083-1087) for the plug-in in a slot
		// (resources/ui/remote-control-editor.rml), or shows that plug-in in it while it is open: the Remote Control
		// Editor entry of a plug-in panel's context menu. The window of the slot it already shows only comes to the
		// front, with the changes that it has, and project.reset closes it, as its slot may hold another plug-in then.
		// Throws std::runtime_error if the document can't be loaded.
		void openRemoteControlEditor(uint64_t slot);
		// The Remote Control Editor's window while it is open, or null, and its id (0 while it has none).
		ui::RemoteControlEditorWindow* remoteControlEditor()
		{
			if (m_shell.find(m_remoteControlEditorWindow) == nullptr)
				m_remoteEditor.reset();
			return m_remoteEditor.get();
		}
		ui::WindowId remoteControlEditorWindow() const { return m_remoteControlEditorWindow; }
		// Opens the video player window (#198, reference manual p. 1533) in a window of its own
		// (resources/ui/video-player.rml), hidden like the main window, or closes it if it is open: the UI command
		// window.videoPlayer, which the Studio menu runs. Returns it, or null when it closed it. Throws
		// std::runtime_error if the document can't be loaded.
		ui::VideoPlayer* toggleVideoPlayer();
		// The video player window while it is open, or null.
		ui::VideoPlayer* videoPlayer()
		{
			return m_shell.find(m_videoPlayerWindow) != nullptr ? m_videoPlayer.get() : nullptr;
		}
		ui::WindowId videoPlayerWindow() const { return m_videoPlayerWindow; }
		// Resizes the video player window to the video settings' playerSize (video.get), when a video plays and its
		// size is a scale of the video's own. Fullscreen Mode waits for a real full screen mode
		// (docs/features/video.md).
		void applyVideoPlayerSize();
		// Opens the on-screen keyboard (#103, docs/features/onscreen-keyboard.md) in a window of its own
		// (resources/ui/onscreen-keyboard.rml), hidden like the main window, or closes it if it is open: the UI
		// command window.onScreenKeyboard, Alt+K, which the Studio menu runs. While it is open, it takes the keys
		// that no element used before the key commands. Returns it, or null when it closed it. Throws
		// std::runtime_error if the document can't be loaded.
		ui::OnScreenKeyboard* toggleKeyboard();
		// The on-screen keyboard while it is open, or null.
		ui::OnScreenKeyboard* keyboard()
		{
			return m_shell.find(m_keyboardWindow) != nullptr ? m_keyboard.get() : nullptr;
		}
		ui::WindowId keyboardWindow() const { return m_keyboardWindow; }
		// The markers in the project window's event display, null before showProject.
		ui::MarkerLines* markerLines() { return m_markerLines.get(); }

		// Opens the tempo track editor in a window of its own (resources/ui/tempo-editor.rml), hidden like the main
		// window, or closes it if it is open: the UI command window.tempoTrack, Mod+T (reference manual p. 1447).
		// Returns it, or null when it closed it. Throws std::runtime_error if the document can't be loaded.
		ui::TempoEditor* toggleTempoEditor();
		ui::TempoEditor* tempoEditor()
		{
			return m_shell.find(m_tempoWindow) != nullptr ? m_tempoEditor.get() : nullptr;
		}
		ui::WindowId tempoWindow() const { return m_tempoWindow; }
		// Opens the arranger editor in a window of its own (resources/ui/arranger-editor.rml,
		// docs/features/arranger.md), or closes it if it is open: the UI command window.arranger. Its script follows
		// the engine on its own. Throws std::runtime_error if the document can't be loaded.
		void toggleArranger();
		// Opens the arranger editor, or brings it to the front if it is open: Open Arranger Editor in the track list
		// and on the inspector's Arranger Track section (reference manual pp. 164, 405).
		void openArranger();
		ui::WindowId arrangerWindow() const { return m_arrangerWindow; }
		// Opens the ADM authoring window (#189, resources/ui/adm-authoring.rml, docs/features/object-audio.md), or
		// closes it if it is open: the UI command window.admAuthoring. Its script follows the object structure through
		// the engine API.
		void toggleAdmAuthoring();
		ui::WindowId admAuthoringWindow() const { return m_admWindow; }
		// Opens the MMC Master Panel (#197, resources/ui/mmc-master.rml, docs/features/sync.md), or closes it if it is
		// open: the UI command window.mmcMaster. Its script follows the machine through the engine API.
		void toggleMmcMaster();
		ui::WindowId mmcMasterWindow() const { return m_mmcMasterWindow; }
		// Opens the Control Room window (#191, resources/ui/control-room.rml, docs/features/control-room.md), or closes
		// it if it is open: the UI command window.controlRoom.
		void toggleControlRoom();
		ui::WindowId controlRoomWindow() const { return m_controlRoomWindow; }
		// Opens the Head Tracking window (#190, resources/ui/head-tracking.rml, docs/features/head-tracking.md), or
		// closes it if it is open: the UI command window.headTracking. Its script follows the engine through the
		// engine API.
		void toggleHeadTracking();
		ui::WindowId headTrackingWindow() const { return m_headTrackingWindow; }
		// Opens the audio performance monitor (#3335, resources/ui/performance-monitor.rml,
		// docs/features/performance.md) or closes it if it is open: the UI command window.performanceMonitor. Returns
		// it, or null when it closed it. Throws std::runtime_error if the document can't be loaded.
		ui::PerformanceMonitor* togglePerformanceMonitor();
		// The performance monitor while its window is open, or null.
		ui::PerformanceMonitor* performanceMonitor()
		{
			return m_shell.find(m_performanceMonitorWindow) != nullptr ? m_performanceMonitor.get() : nullptr;
		}
		ui::WindowId performanceMonitorWindow() const { return m_performanceMonitorWindow; }
		// Shows a MIDI device's panels (#877, resources/ui/midi-device-panel.rml) in their window, which it opens or
		// brings to the front.
		void openDevicePanel(const std::string& device, const std::string& panel = std::string());
		ui::WindowId devicePanelWindow() const { return m_devicePanelWindow; }
		// Opens the offline processing window (resources/ui/offline-processing.rml,
		// docs/features/offline-processing.md) for the audio selected in window and its focus zone, or closes it if it
		// is open: the UI command window.offlineProcessing, F7. It then follows whatever audio is selected next. Throws
		// std::runtime_error if the document can't be loaded.
		void toggleOfflineProcessing(ui::Window& window, Rml::Element* zone);
		ui::WindowId offlineProcessingWindow() const { return m_offlineWindow; }
		// The tempo curve on the tempo track's lane in the project window, null before showProject.
		ui::TempoLane* tempoLane() { return m_tempoLane.get(); }
		// The time signature events on the signature track's lane in the project window, null before showProject.
		ui::SignatureLane* signatureLane() { return m_signatureLane.get(); }
		// The transpose events on the transpose track's lane in the project window, null before showProject.
		ui::GlobalEventLane* transposeLane() { return m_transposeLane.get(); }
		// The chord events on the chord track's lane, likewise.
		ui::GlobalEventLane* chordLane() { return m_chordLane.get(); }

		// The mixers (#106, docs/features/mixer-window.md): mixer window number 1 to 4 opens in a window of its own
		// (resources/ui/mixer.rml), hidden like the main window, or closes if it is open: the UI commands window.mixer
		// (F3), window.mixer2, window.mixer3 and window.mixer4. Returns it, or null when it closed it. Throws
		// std::runtime_error if the document can't be loaded. mixer is a window's mixer, or null: it goes in the step
		// after the user closed the window. lowerZoneMixer the project window's, while the docking system shows its
		// panel somewhere.
		ui::Mixer* toggleMixer(int number);
		ui::Mixer* mixer(int number);
		ui::WindowId mixerWindow(int number) const { return m_mixers.at(static_cast<size_t>(number - 1)).window; }
		ui::Mixer* lowerZoneMixer() { return m_lowerMixer.lock().get(); }
		// The channel settings window (#112, docs/features/channel-settings.md, resources/ui/channel-settings.rml):
		// Edit Channel Settings opens it for a track's channel and selects the track: a window that shows the channel
		// comes to the front, or else the first that follows shows it; with Follow off in every one, another window
		// opens (reference manual p. 499). While a window follows, it shows the first selected track's channel. The UI
		// command window.channelSettings opens it for the first selected track. Throws std::runtime_error if the
		// document can't be loaded. channelSettings is the first window's mixer while it is open, or null;
		// channelSettingsWindows are the open windows, the first one first.
		ui::Mixer* openChannelSettings(uint64_t track);
		// The Mackie Control's EDIT (reference manual p. 50): opens the channel settings window for the first
		// selected track's channel, or closes the open one.
		void toggleChannelSettings();
		// The panner's window for a channel, or one of its sends (1 to 16) or cue sends (the cue mix's slot) (reference
		// manual p. 815), opened by a double click on a panner miniature.
		ui::PannerPanel* openPanner(uint64_t channel, int send = 0, int cue = 0);
		ui::Mixer* channelSettings()
		{
			return m_shell.find(m_channelSettings.window) != nullptr ? m_channelSettings.mixer.get() : nullptr;
		}
		ui::WindowId channelSettingsWindow() const { return m_channelSettings.window; }
		std::vector<ui::WindowId> channelSettingsWindows();
		// The MIDI editors (#126, docs/features/midi-editors.md): the editor window (resources/ui/editor.rml), which
		// opens and closes as the engine's editor view window does (editor.open, editor.close), and the project
		// window's Editor panel in the lower zone, which shows as the view lower opens. Null while they don't show.
		ui::MidiEditor* editorWindow()
		{
			return m_shell.find(m_editor.window) != nullptr ? m_editor.editor.get() : nullptr;
		}
		ui::WindowId editorWindowId() const { return m_editor.window; }
		ui::MidiEditor* lowerZoneEditor() { return m_lowerEditor.lock().get(); }
		// The project window's in-place editors (#131, docs/features/in-place-editor.md), null without the window.
		ui::InPlaceEditors* inPlaceEditors() { return m_inPlace.get(); }
		// The sample editor window (#140, docs/features/sample-editor.md, resources/ui/sample-editor.rml), which opens
		// and closes as the engine's sampleEditor view does. Null while it doesn't show.
		ui::SampleEditor* sampleEditorWindow()
		{
			return m_shell.find(m_sampleEditor.window) != nullptr ? m_sampleEditor.editor.get() : nullptr;
		}
		ui::WindowId sampleEditorWindowId() const { return m_sampleEditor.window; }

		// The settings window (#1868, docs/features/settings-window.md, appsettings.cpp): the preferences, key
		// commands, project setup, audio connections and studio setup in a window of its own, with a search over all of
		// them. Opens it, in the next step, or brings it to the front, on the category (an id of g_categories, such as
		// preferences), or on the one it showed last: the UI commands window.settings, window.preferences,
		// window.keyCommands, window.projectSetup, window.audioConnections and window.studioSetup.
		void openSettings(const std::string& category = {});
		ui::WindowId settingsWindow() const { return m_settingsWindow; }
		// Opens a category as a modal dialog in the window instead, as the reference does: the UI commands
		// dialog.preferences and so on. There is one of each: while it is open, here or in the settings window, this
		// brings it to the front. Throws std::runtime_error if the document can't be loaded.
		Rml::ElementDocument& openSettingsDialog(ui::Window& window, const std::string& id);

		// Opens the start screen in the main window (ui/projectfiles.h, #77), as the app does when it starts without
		// a project.
		void openStartScreen() { m_files.openStartScreen(m_main); }
		// Opens the last project (user setting project.openLastProjectOnStartup) or the start screen in the main
		// window, as the app does when it starts without a project on the command line.
		void openStartup()
		{
			m_askPortsLater = true;
			m_files.openStartup(m_main);
		}
		// Opens the Resolve Missing Files dialog if the open project has missing media files (reference manual p. 750):
		// after every project.reset, and for a project loaded before the UI was there.
		void showMissingFiles();
		// Opens the Missing Ports dialog (resources/ui/missing-ports.rml, #2918, reference manual pp. 41, 132) if
		// busses or cue mixes use ports that the audio device doesn't have, and has others for: after every
		// project.reset and change of the device, and for a project loaded before the UI was there. Not while a
		// fallback stands in for a device that was lost or can't open, whose ports may come back, and under the start
		// screen, also one that is about to open, only once that is left with the project it opened over.
		void showMissingPorts();

		// The transport controls (#90, docs/features/transport-bar.md): the project window's transport bar, once it
		// shows, and the transport panel and the time display window, windows of their own that the UI commands
		// window.transportPanel (F2) and window.timeDisplay show and hide. Null or none while they don't show.
		ui::TransportControls* transportBar() { return m_transportBar.get(); }
		void toggleTransportPanel();
		void toggleTimeDisplay();
		void scaleTimeDisplay(float before, float after); // the UI scale changed
		void placeTimeDisplay();                          // another ui.layout placed the open window
		void scaleTimeDisplayBounds(const ui::Window& window, int size, float factor);
		// window.maxRecordTime: the Max. Record Time window (resources/ui/max-record-time.rml, #645).
		void toggleMaxRecordTime();
		ui::Window* transportPanel() { return m_transportPanel.shown(m_shell); }
		ui::Window* timeDisplay() { return m_timeDisplay.shown(m_shell); }

		// User scripts (#209, docs/features/scripts.md, appscripts.cpp): each Lua file in the user's script folder
		// (scripts in the settings folder, which starts with the examples of resources/scripts) is the UI command
		// script.<name>, which runs it in the UI's Lua as one undo step. The script console
		// (resources/ui/script-console.rml) opens in a window of its own, or closes: the UI command
		// window.scriptConsole.
		ui::WindowId scriptConsoleWindow() const { return m_scriptConsoleWindow; }
		// What opens files and folders with the OS for the console, and with edit a script in the user's editor: tests
		// catch them instead.
		void openExternallyWith(std::function<void(const std::filesystem::path&, bool edit)> open)
		{
			m_openExternally = std::move(open);
		}
		// What opens a link of the help panel in the browser (docs/features/context-help.md): tests catch it.
		void openUrlWith(std::function<void(const std::string& url)> open) { m_openUrl = std::move(open); }
		// What shows a file in its folder with the OS for the start screen's Show in File Explorer: tests catch it.
		void revealWith(std::function<void(const std::filesystem::path& file)> reveal)
		{
			m_files.revealWith(std::move(reveal));
		}
		// What asks whether a user script or a line of the console that has run longer than limit goes on (by default
		// 10 s and a message box, or stop with the windows hidden): tests answer instead.
		void keepScriptsRunningWith(
			std::chrono::milliseconds limit, std::function<bool(const std::string& script)> keepRunning)
		{
			m_scriptTimeLimit = limit;
			m_keepScriptRunning = std::move(keepRunning);
		}
		ui::EngineBinding& binding() { return m_binding; }
		const ui::StringTable& strings() const { return m_strings; }

		ui::Shell& shell() { return m_shell; }
		ui::SdlWindowSystem& windows() { return m_windows; }
		ui::Window& mainWindow() { return m_main; }
		ui::RmlUi& rmlui() { return m_rmlui; }
		scripting::Runtime& lua() { return m_lua; }
		ui::KeyCommands& keyCommands() { return m_keys; }
		// Shows the project window's menus in the OS's menu bar, for every window (macOS, reference manual p. 55), and
		// hides the windows' own menu bars. The windowed app calls it once the project window shows, where the window
		// system has such a menu bar (WindowSystem::hasSystemMenuBar); the UI tests' windows keep their menu bars, so
		// that the tests click the same menus on every platform.
		void useSystemMenuBar();
		// The project window's main menu, or null before the project window shows.
		ui::MainMenu* mainMenu() { return m_menu.get(); }
		ui::Docking& docking() { return m_docking; }
		const ui::GpuRenderer& renderer() const { return m_renderer; }

	private:
		// A window of its own with transport controls.
		struct TransportWindow
		{
			ui::WindowId window = 0;
			std::unique_ptr<ui::TransportControls> controls;

			// The window, or null if it is closed, also when the user closed it.
			ui::Window* shown(ui::Shell& shell) const { return window == 0 ? nullptr : shell.find(window); }
		};

		// Fills an element with the transport controls (resources/ui/transport.rml) and drives them.
		std::unique_ptr<ui::TransportControls> transportControls(Rml::Element& root, ui::Window& window, bool fill);
		// The controls of a transport window's document, made again when live reload loads the document again;
		// false if they don't fit it: the window closes when it opens, and after a live reload it stays open without
		// controls. fitTransportPanel makes the panel follow its sections.
		bool fillTransport(TransportWindow& shown, ui::Window& window, Rml::ElementDocument& document);
		void fitTransportPanel(TransportWindow& shown, ui::Window& window, Rml::Element& sections, bool centre);
		// Makes what a window's document holds again when live reload loads it again (ui::ReloadHook), for as long
		// as the document is there.
		ui::ReloadHook& hookReload(
			Rml::ElementDocument& document, ui::ReloadHook::Fill before, ui::ReloadHook::Fill after = {});
		// name is its window's in ui.layout (ui::Docking::addWindow).
		void toggle(TransportWindow& shown, const char* name, const char* file, const char* titleId, ui::Size size);
		// Edits a display of the transport bar, or of the transport panel, which opens if the bar doesn't show.
		void enter(const std::string& field);
		// File > Import: the OS's file dialog for the window, then the event display imports what the user chose;
		// with clipsOnly into the pool only (Media > Import Medium).
		void chooseImport(
			ui::Window& window, std::string title, std::vector<ui::FileFilter> filters, bool many, bool clipsOnly);
		// A filter of the OS's file dialog, which names the files it shows from the string table (#52):
		// fileFilter("fileDialog.audioFiles", "wav;aif").
		ui::FileFilter fileFilter(const char* nameId, std::string extensions) const;
		// The All files filter that most of those dialogs offer after their own.
		ui::FileFilter allFilesFilter() const;
		// File > Import > MIDI File, once asked whether to create a new project (import-midi.rml): the OS's file dialog
		// for the window, then the event display imports the file, with newProject into a new project once the user
		// agreed to drop the open one's unsaved changes.
		void chooseMidiImport(ui::Window& window, bool newProject);
		// The Resolve Missing Files dialog (resources/ui/missing-files.rml, #2823), in the window.
		void openMissingFiles(ui::Window& window);
		// audio.get's result or audio.changed: another device may miss other ports.
		void followAudioDevice(const engine::Json& status);
		// Its Browse for File (the media file, with its name) or Browse Folder (0): the OS's dialog, whose answer the
		// dialog hears as the event pathchosen (ui.chooseMissingPath).
		void chooseMissingPath(uint64_t media, const std::string& name);
		// Shows what a pool command did, or why it failed, in the pool, which opens for it.
		void reportInPool(const std::string& command, const engine::Result& result);
		// The lower zone's mixer panel, the mixer windows' Visibility tabs and their UI commands, and Edit Channel
		// Settings.
		void addMixers();
		void addInstruments(); // the instrument rack, its window and track creation commands (#118)
		void openInstrumentPanel(uint64_t channel);
		// A modulator's control panel (reference manual p. 1068, docs/features/modulators.md) in a window of its own,
		// or that window in front if it is open.
		void openModulatorPanel(uint64_t track, uint64_t modulator);
		// An insert effect's control panel: a hosted plugin's editor, or a built-in effect's in the channel settings.
		void openEffectPanel(uint64_t track, uint64_t slot);
		ui::ModulatorActions modulatorActions();
		// Updates the modulators' panels and closes those whose modulator is gone.
		void updateModulators(uint64_t track);
		// Edit Instrument on a channel: opens the instrument's own editor for a hosted plug-in, falling back to the
		// generic control panel when it has none, and the generic panel for a built-in instrument.
		void editInstrument(uint64_t channel);
		bool isHostedInstrument(uint64_t channel) const;
		void editorJobEnded(const engine::Json& job);
		// The header of a plugin editor in a frame window of its host process (plugin-editor-header.rml, #69,
		// docs/features/plugin-editor-windows.md): it opens with the editor, follows its frame, hides with the editor
		// and closes with it. Its window grows for a menu that opens in it, and gets its bounds back afterwards.
		struct PluginEditorHeader
		{
			std::string name; // the plugin's
			bool floating = false;
			bool shown = true;
			std::optional<ui::Rect> frame;  // the frame window's outer rectangle
			std::optional<ui::Rect> normal; // its bounds without the menu that grew its window, while that is open
			float bottom = 0.0F;            // how far the menu that grew it reaches, in the window's dp
			int width = 0;                  // the editor's size, in the editor's pixels
			int height = 0;
			ui::WindowId window = 0; // its window, while open and shown
		};
		void updatePluginEditorHeader(uint64_t slot);
		// The plugin host menu (plugin.hostMenu, docs/plugin-api.md, #2741): GNUbase's entries for a parameter and the
		// plugin's own below, in a window of its own at the click, which goes with the popup.
		struct HostMenuState
		{
			ui::WindowId window = 0;
			uint64_t slot = 0;
			uint32_t popup = 0;
			Rml::ObserverPtr<Rml::Element> menu;
			std::unique_ptr<Rml::EventListener> listener;
		};
		void showPluginHostMenu(const engine::Json& data);
		void closePluginHostMenu(bool informEngine);
		// On native Wayland, tells the engine which window the plugins' editors stay in front of: the one the user was
		// in last (plugin.setEditorOwner).
		void updateEditorOwner();
		// 'Edit Solo'/'Record in MIDI Editors' Follow Focus (reference manual p. 1595): suspends the MIDI editors' Solo
		// Editor and Record in Editor (editor.suspend) while the project window has the keyboard focus outside its
		// lower zone and the in-place editors.
		void updateEditorSuspension();
		ui::Rect pluginEditorHeaderBounds(const ui::Rect& frame) const;
		// The bounds the header's window needs for a menu that reaches bottom dp, from its bounds without one.
		ui::Rect pluginEditorHeaderMenuBounds(const ui::Rect& normal, float bottom, int pixels) const;
		// A menu opened in a header's window, which needs the window bottom pixels tall, as a floating strip's does
		// (#2443): the window grows for it, and gets its bounds back once no menu is open in it.
		void growPluginEditorHeader(Rml::ElementDocument& document, float bottom);
		// Closes the menus the headers' windows have open, as a click outside them would: the header never has the
		// keyboard focus, so a click into the editor or another window doesn't reach its document (#69). pressed is
		// the window of GNUbase's that the press went to, which keeps its own menus, or 0 for a press in an editor's
		// frame, which its host process reports.
		void closePluginEditorHeaderMenus(ui::WindowId pressed);
		// Opens a hosted plugin's own editor, or its generic control panel if it has none or can't open it: the
		// instrument's of the channel slot, or with effectOf, a track, the insert effect's.
		void openEditor(uint64_t slot, uint64_t effectOf);
		void openGenericPanel(uint64_t slot, uint64_t effectOf);
		// A key of a plugin's editor that the editor didn't handle: runs the key command bound to it or ends it.
		void editorKey(const engine::Json& data);
		// The open instrument panels, the plug-in windows of Window > Hide Plug-in Windows and Close All Plug-in
		// Windows (reference manual pp. 983-984), with their windows.
		std::vector<std::pair<ui::WindowId, Rml::ElementDocument*>> instrumentPanels();
		void addAudioConnections();
		// Project > Convert Tracks: the split to mono and merge to multi-channel dialogs (#169).
		void addConvertTracks();
		// Metronome Setup and the file picker that edits its custom click sound fields.
		void addMetronomeSetup();
		// Once a frame: lets go of the mixer windows the user closed, and the channel settings windows that follow show
		// the first selected track (reference manual p. 499).
		void updateMixerWindows();
		void updateMenus(); // the project window's and the other windows' (#444)
		// What the mixers ask of the app: pictures, Edit Channel Settings, Add Effect Track to Send, and the channel
		// settings window going to another track, which the track list then selects.
		ui::MixerActions mixerActions();
		// The editors' panels and UI commands, and the windows and zones that follow the engine's editor views.
		void addEditors();
		// Shows or closes the editor window or the lower zone's editor as the engine's view says.
		void followEditor(const engine::Json& view);
		// Link Project and Lower Zone Editor Cursors (reference manual p. 89): switches it, and keeps the lower zone
		// editor's stretch shown and the project window's in step.
		void toggleLinkCursors();
		void setLinkCursors(bool on);
		void followLinkedCursors();
		void lowerViewChanged();
		// Opens parts in the editor (window or lower) for the user, with that content if one is given: the lower
		// zone's brings its Editor tab forward and takes the keyboard focus (p. 100), and an editor window that is
		// open already comes to the front (#2962).
		void openEditor(
			const std::string& editor, const std::vector<uint64_t>& parts, const std::string& content = std::string());
		// Opens an audio event in the sample editor for the user, whose window comes to the front if it is open.
		void openSampleEditor(uint64_t event);
		// Where a double click on a part and Open/Close Editor open it: window or lower, by the preference
		// editing.doubleClickOpensEditorIn (p. 1603).
		std::string doubleClickEditor();
		// Closes the editor (window or lower) that the user closed, Keep Editor Contents with it (p. 1153).
		void closeEditor(const std::string& editor);
		// The selected MIDI parts, or else audio parts, open in the editors that follow the project window's
		// selection (p. 1153).
		void followSelection();
		// Sync Selection in Project Window and Mixer (reference manual p. 1600): selects the channels of the selected
		// tracks in the lower zone's mixer and the mixer windows when tracks were selected, but not in except, which
		// the change came from; and in a mixer that just opened. Only a bus's row selected leaves them as they are.
		void syncMixers(const ui::Mixer* except = nullptr);
		void syncNewMixer(ui::Mixer& mixer);
		// The channels and busses selected in the lower zone's mixer and the mixer windows.
		std::set<uint64_t> mixerSelection();
		// Sends the open Export Audio Mixdown dialog the event projectselection when the tracks or channels selected
		// change, for its Sync Selection to Channel/Track Selection (reference manual p. 1480).
		void tellMixdownSelection();
		// Opens the lower zone's editor with the project window's selected parts, if the engine says it is closed and
		// the Editor tab still shows then.
		void openLowerIfClosed();
		// What of a kind in project.get (midiParts, audioParts, audioEvents) is selected in the project window's event
		// display.
		std::vector<uint64_t> selected(const char* kind) const;
		// The ids of the MIDI and instrument tracks selected in the track list, in track order.
		engine::Json selectedNoteTracks() const;
		// The parts of what quantizeTarget gives, whose notes, or selected notes, the MIDI menu's functions change.
		std::vector<uint64_t> midiTargetParts(ui::Window& window, Rml::Element* zone) const;
		// The parts an editor opens: the selected MIDI parts, or else the selected audio parts.
		std::vector<uint64_t> selectedParts() const;
		// Shows or closes the sample editor window as the engine's sampleEditor view says.
		void followSampleEditor(const engine::Json& view);
		// Quantizing (#132, docs/features/quantize.md, appquantize.cpp): the quantize panel, the Edit menu's quantize
		// commands and what they quantize.
		void addPool();
		void addStrips();
		// Makes the floating info line's info line for the event display, if both are there.
		void fillFloatingInfoLine();
		// Fills a floating toolbar's controls, which look in the toolbar's own window's document (#1322), and gives
		// them to the event display.
		void fillFloatingToolbar();
		void updateInfoLines();   // the docked and the floating one, after the selection changed
		void updateStatusLines(); // their remaining record time, the Max. Record Time window's too
		void addQuantize();
		// The media rack (#196, appmedia.cpp): its panel and commands, what a double click on its items or its menu
		// adds to the project, what they do where they are dropped (x and y in the pixels of the rack's window), and
		// the dialog with the attributes of media files.
		void addMediaRack();
		void insertMedia(const std::vector<ui::MediaItem>& items);
		void dropMedia(const std::vector<ui::MediaItem>& items, float x, float y);
		void addMediaPlugin(const ui::MediaItem& item);
		// The dialog with the attributes of media files (resources/ui/media-attributes.rml), for those the rack
		// selected: the files, the values they share and the names of those they don't. The dialog reads the
		// user's own attributes, with their types, from the library itself.
		void editMediaAttributes(const std::vector<ui::MediaItem>& items);
		// The question before the rack deletes media files from the disk (resources/ui/media-delete.rml, reference
		// manual p. 779), for those it selected.
		void deleteMediaFiles(const std::vector<ui::MediaItem>& items);
		// The name that Add Favorite gives a folder (resources/ui/media-favorite.rml, reference manual p. 771).
		void nameMediaFavorite(const std::string& folder, bool unknownTypes);
		// Shows why a command of the media rack's failed.
		std::function<void(const engine::Result&)> mediaDone();
		// The commands that quantize what a command run in the window and zone takes: the notes of an editor, by part,
		// or all notes of each part (none), and the editor's length quantize (empty for the project window).
		struct QuantizeTarget
		{
			std::vector<std::pair<uint64_t, std::vector<uint64_t>>> parts;
			// The project window's selected audio events and parts (#145), for Quantize and Reset Quantize.
			std::vector<uint64_t> events;
			std::vector<uint64_t> audioParts;
			// The project window's selection range (#1579): the audio events on its tracks, which Quantize warp
			// quantizes between its start and end (project samples).
			std::optional<std::pair<int64_t, int64_t>> range;
			std::string lengthQuantize;
			double insertVelocity = 100.0 / 127.0; // the editor's, for Fixed Velocity
		};
		QuantizeTarget quantizeTarget(ui::Window& window, Rml::Element* zone) const;
		// With a merge key, as for the steps of a gesture of the quantize panel's Auto Apply, it is one undo step with
		// the last one of the same key (history.transaction's merge).
		void quantize(const std::string& command, const std::string& step, const QuantizeTarget& target,
			const std::string& merge = {});
		// The first part of the target with notes to make a groove of, or 0.
		uint64_t groovePart(const QuantizeTarget& target) const;
		// The quantize panel's commands for several audio tracks (#145): command with parameters on the audio part
		// editor's selected events, or else the project window's selected audio events and the events of its selected
		// audio parts.
		void quantizeAudioTracks(const std::string& command, engine::Json parameters);
		// The open audio part editor whose selected events the quantize panel's audio sections act on, "window" or
		// "lower" (only while its tab shows), and those events, or nothing when no open audio part editor has selected
		// events.
		std::optional<std::pair<std::string, std::vector<uint64_t>>> audioEditorSelection() const;
		// Refreshes the quantize panel's Hitpoint Tracks and cutting positions when the open audio part editor's
		// selected events changed, also when another tab of the lower zone came to the front or went back.
		void followQuantizeSelection();
		// The open audio part editor's selected events, or else the project window's selected audio events and the
		// events of its selected audio parts.
		std::vector<uint64_t> selectedAudioEvents() const;
		// The quantize panel's Hitpoint Tracks: [{track, name}] of the tracks of selectedAudioEvents whose clips have
		// hitpoints, in the project's track order.
		engine::Json hitpointTracks() const;
		// Tells the quantize panel and the floating toolbar's quantize section the Hitpoint Tracks of the selection,
		// which shows the cutting positions again too.
		void refreshHitpointTracks();
		// The MIDI menu (#133, docs/features/midi-functions.md, appmidifunctions.cpp): MIDI > Functions on what
		// quantizeTarget gives, and the dialogs of Transpose Setup, Merge MIDI in Loop, Dissolve Part and Restrict
		// Polyphony (resources/ui/midi-function.rml).
		void addMidiFunctions();
		// File > Import and File > Export of AAF files (#201, docs/features/aaf.md) and OMF files (#202,
		// docs/features/omf.md, appexchange.cpp).
		void addExchangeFiles();
		// The key editor (editor window, lower zone or in-place editor) whose focus zone is this element, null without
		// one: the key commands keyEditor.* and edit.mute/edit.unmute act on it (appmidifunctions.cpp, #679, #2342).
		ui::KeyEditor* keyEditorOf(Rml::Element* zone);
		ui::AudioPartEditor* audioPartEditorOf(Rml::Element* zone);
		ui::ListEditor* listEditorOf(const Rml::Element* zone);
		// What a project command does in a focused key, drum, in-place or list editor instead of the project window
		// (#2896, #2897, #2898, docs/features/key-commands.md), and whether it can; none for another zone and for a
		// command that those editors leave to the project window.
		struct EditorCommand
		{
			bool enabled = false;
			std::function<void()> run;
		};
		std::optional<EditorCommand> editorCommand(const std::string& id, ui::Window& window, Rml::Element* zone);
		// The events that a command of Edit > Select takes in those editors, null for another command.
		ui::EventFilter eventFilter(const std::string& id) const;
		// The Repeat Events dialog for the selected events of the editor whose zone it is.
		void openRepeatEvents(ui::Window& window, Rml::Element& zone);
		// Ends the notes that Left and Right Arrow play with Acoustic Feedback.
		void stopEditorSounds();
		// The MIDI editor the window and focus zone are in, for Activate Next Part, Activate Previous Part and Edit >
		// Delete, or null.
		ui::MidiEditor* midiEditorOf(ui::Window& window, Rml::Element* zone);
		// File > Import > Tracks, File > Export > Selected Tracks and the track preset commands (#164).
		void addTrackFileCommands();
		// gnubase.ui.openProject{path = file}, which opens a project file through the File menu's open path, for
		// documents' Lua such as the arranger editor's Open New Projects.
		void addOpenProjectFunction();
		// Lock Record's dialog for the stops that the engine refused (docs/features/recording.md).
		void watchLockRecord();
		// The OS's file dialog for objects of the project: chosen gets the file unless a project.reset came while it
		// was open, as the ids it acts on are the old project's then (#1586, #1648).
		void chooseProjectFile(const ui::FileDialog& dialog, std::function<void(const std::filesystem::path&)> chosen);
		// The OS's file dialog for the document of the calling window whose body has this id: it gets the file in its
		// attribute file, with the first filter's extension if a file to save has none, and then the event.
		void chooseDocumentFile(ui::FileDialog dialog, const std::string& document, const std::string& event);
		// What the generic remote's assignments do in the user interface (docs/features/generic-remote.md): run its
		// commands in the main window and, with Enable Auto Select, select the track of a control that moved. Runs the
		// controller surfaces' commands (controllerSurface.uiCommand, docs/features/controller-surfaces.md) too.
		void followGenericRemote();
		void runRemoteCommand(const engine::Event& event); // genericRemote.uiCommand and mackieControl.uiCommand
		// What a Mackie Control device's SELECT button or fader touch does (docs/features/mackie-control.md): select
		// the channel's track in the project window. The other way round, the track list's onSelected sends
		// mackieControl.select, so that the devices' SELECT LEDs follow the project window's selection.
		void followMackieControl();
		// The OS's file dialog for a track's picture in the mixer, in the window of the element, then track.set.
		void choosePicture(const Rml::Element& from, uint64_t track);
		// The drum map of the active track of an editor (window, else lower), then the OS's file dialog to save it in
		// and drumMap.export.
		void saveDrumMap(ui::WindowId parent, const std::string& editor = "window");
		void chooseDrumMapFile(ui::WindowId parent, uint64_t map);
		// The project window's inspector panel in the element, with a Choose Track Color pane of its own in a window of
		// its own (#2026).
		std::shared_ptr<void> createInspector(Rml::Element& element);
		// The automation panel (docs/features/automation-panel.md): in the right zone, or a window of its own; its
		// Automation Functions menu runs its UI commands in the project window, wherever it shows.
		std::shared_ptr<void> createAutomationPanel(Rml::Element& element);
		// The inspector's Load (save false) and Save Input Assignment (reference manual p. 1304): asks for the file in
		// the inspector's window, then runs noteExpression.loadInputs or noteExpression.saveInputs for the track.
		void chooseInputAssignment(uint64_t track, bool save);
		// The Drum Map Setup (resources/ui/drum-maps.rml, #882), showing the drum map of the editor window's active
		// track, else the lower zone's, if it has one.
		void openDrumMaps(ui::Window& window);
		// The active track of an editor (window, else lower), then the OS's file dialog for a pattern preset and
		// pattern.export (save) or pattern.import.
		void patternPreset(ui::WindowId parent, bool save, const std::string& editor = "window");
		// The window of the document whose Lua called the function that runs now (gnubase.ui.command), else the main
		// window.
		ui::Window& callingWindow();
		// Opens resources/ui/<name> in the window, modal. Throws std::runtime_error if it can't be loaded.
		// attributes go on the document before it shows, for its Lua. A dialog for objects of the project, with ids of
		// tracks, parts or notes in its attributes, closes when project.reset replaces the project (#1464).
		Rml::ElementDocument& openDialog(ui::Window& window, const char* name,
			const std::vector<std::pair<std::string, std::string>>& attributes = {});
		void openAudioFunction(const std::string& file, bool sampleEditor = false, const std::string& clips = {});
		void addAudioFunctions();
		bool runAudioFunction(const std::string& command, ui::Window& window, Rml::Element* zone);
		bool poolAudioTarget(ui::Window& window, Rml::Element* zone);
		// Audio > Processes (#2867, docs/features/offline-processing.md, appaudioprocesses.cpp): what they work on, the
		// sample editor's event with its range, the pool's selected clips, or the selected audio events of the focused
		// audio part editor or else of the project window.
		struct ProcessTarget
		{
			std::vector<uint64_t> events;
			std::vector<uint64_t> clips;
			std::pair<int64_t, int64_t> range; // clip frames, empty without one
			// A selection range's clip frames for each event it touches, by event id (reference manual p. 575).
			std::map<uint64_t, std::pair<int64_t, int64_t>> sections;

			bool operator==(const ProcessTarget& other) const
			{
				return std::tie(events, clips, range, sections) ==
					std::tie(other.events, other.clips, other.range, other.sections);
			}
		};
		// The project window's range sections as processTarget worked them out last, by the project answer and the
		// selection range: the main menu asks for them for each of its items in every frame.
		struct RangeSections
		{
			bool valid = false;
			uint64_t answers = 0;
			ui::RangeSelection range;
			std::map<uint64_t, std::pair<int64_t, int64_t>> sections;
		};
		RangeSections m_rangeSections;
		ProcessTarget processTarget(ui::Window& window, Rml::Element* zone);
		// The target's clips in the event display's project, each once.
		std::vector<const engine::Json*> processClips(const ProcessTarget& target) const;
		// Whether a process of clip.addProcess, or remove, applies to the target: Stereo Flip to stereo clips only,
		// remove when one of them is processed.
		bool canProcess(const std::string& process, const ProcessTarget& target) const;
		// The target as attributes of the documents that work on it: events, clips, and start and end with a range.
		static std::vector<std::pair<std::string, std::string>> processAttributes(const ProcessTarget& target);
		// What is selected in each window but the offline processing window, by the window's id.
		std::map<ui::WindowId, ProcessTarget> selectedAudio();
		void showInOfflineWindow(const ProcessTarget& target);
		// Hands the audio selected last to the offline processing window.
		void followSelectedAudio();
		void addAudioProcesses();
		// Audio > Extensions (#185, docs/features/extensions.md, appextensions.cpp) on the same target: activates the
		// plugin as the events' extension, or without one removes theirs, one event after the other, and then shows the
		// first one's editor in the Extension panel.
		void changeExtensions(const ui::Window& window, const ProcessTarget& target, const std::string& plugin);
		void nextExtensionStep();
		void extensionJobEnded(const engine::Json& job);
		// The extension of clip, or without one of event's clip.
		void openExtension(ui::WindowId window, uint64_t event, uint64_t clip = 0);
		bool anyExtension(ui::Window& window, Rml::Element* zone);
		void addExtensions();
		// Make Extension Permanent on the clips of audio events that have one, for all events that play them, or only
		// for these events where the extension is also that of a track that plays the clip.
		void makeExtensionsPermanent(ui::WindowId window, const ProcessTarget& target);
		// What the info line's Extension field and the inspector's Select Extension chose (ui::ExtensionChoices).
		void chooseEventExtension(const std::string& choice);
		void chooseTrackExtension(uint64_t track, const std::string& choice);
		// The Extension panel in the lower zone (ui::ExtensionPanel), and what it follows once per step: the selected
		// audio events that have the same extension, or else all those of the selected track.
		std::shared_ptr<void> createExtensionPanel(Rml::Element& element);
		std::optional<ui::EditorPlace> desktopArea(Rml::Element& element);
		void showExtensionPanel();
		// True while an editor lies over the panel, which has to follow the windows' order.
		bool followExtensions();
		// After a click into the editor there: brings its window to the front if the click doesn't.
		void raiseExtension();
		ui::SelectedExtension selectedExtension(const std::vector<uint64_t>& events) const;
		// After a drag took events from a track with an extension to one without: asks whether to bounce them (p. 707).
		void leftExtension(std::vector<uint64_t> events);
		void askExtensionBounce();
		struct ExtensionRun
		{
			ui::WindowId window = 0;
			std::vector<engine::Json> steps; // the parameters of extension.set or extension.remove for each event
			size_t next = 0;
			uint64_t job = 0;   // the running step's; 0: none runs
			uint64_t clip = 0;  // the first event's, once it has the extension
			uint64_t event = 0; // the first selected event's
			bool open = false;
			bool running = false;
		};
		// Audio > Generate Harmony Voices (#184, docs/features/harmony-voices.md).
		void addHarmonyVoices();
		// Runs a project command (g_projectCommands) where it was pressed: an audio function, the sample editor's
		// process commands, what a focused MIDI editor does itself (editorCommand), Delete on selected markers, time
		// signature or arranger events, Mute and Unmute on the focused key editor's selected notes (#2342), the event
		// display's actions otherwise.
		void runProjectCommand(const std::string& id, ui::Window& window, Rml::Element* zone);
		// Whether a project command can run where it was pressed: the focused key editor's selection enables Mute and
		// Unmute for its notes (#2342), the event display's otherwise (EventDisplay::canRun).
		ui::TempoEditor* tempoEditorIn(const ui::Window& window); // the tempo track editor if the window is its
		bool projectCommandEnabled(const std::string& id, ui::Window& window, Rml::Element* zone);
		void addSamplerKeys();
		// Whether what the mouse drags in the window can be dropped on another window, by one of the drops below.
		bool dragsToOtherWindow(const ui::Window& window);
		void dropSampleRegion(const engine::Json& region, float x, float y);
		// Pool clips dragged from the pool panel and dropped outside its window (#2721): x and y are in the pool
		// window's pixels, or the project window's while the pool is docked; shift replaces the event's clip.
		void dropPoolClips(const std::vector<uint64_t>& clips, float x, float y, bool shift);
		// Media > Select in Project, Empty Trash and Remove Unused Media, and Audio > Find Selected in Pool (#2888,
		// #2890, reference manual pp. 747-748).
		void addPoolCommands();
		// The clips of the focused audio part editor's selected events, or else of the project window's selected audio
		// events and those inside its selected audio parts, each once.
		std::vector<uint64_t> clipsOfSelection(Rml::Element* zone);
		// An audio event dragged from the event display and dropped on the sampler panel in a window of its own
		// (EventDisplay::onDropEventElsewhere, p. 710): x and y are in the project window's pixels.
		void dropAudioEventElsewhere(uint64_t event, float x, float y);
		// Drag MIDI Phrase to Project dropped outside the sampler panel's window (SamplerPanel::onPhraseDrop, pp. 720,
		// 735-736) on the project window: track is the sampler's, x and y are in the panel window's pixels.
		void dropSamplerPhrase(uint64_t track, float x, float y);
		// Arranger events dragged from the lane and dropped at a point of the project window outside it, on the
		// arranger editor's window (g_arrangerDrop, p. 409); whether its element there took them.
		bool dropArrangerEvents(const std::string& events, float x, float y);
		// The Auto Fades dialog (resources/ui/auto-fades.rml) for the project, or for a track (not 0).
		void openAutoFades(ui::Window& window, uint64_t track);
		// The UI's mixer snapshot recalls (the mixers' and Recall Snapshot 1 to 10), with mixer.recallSnapshot's
		// parameters: while Warn Before Deleting Plug-in Automation is on and mixer.snapshotAutomation names a recalled
		// channel, it first opens the warning (resources/ui/mixer-snapshot-warning.rml, reference manual p. 454) over
		// the window, and recalls only for its Recall. MCP and Lua recall at once.
		void recallSnapshot(ui::Window& window, engine::Json parameters);
		// The notice that plugins stopped working (resources/ui/plugin-failed.rml, #65): shows what the engine reports
		// and adds a failure that arrives meanwhile to it. Its Reload sends pluginhost.reload for every instance that
		// isn't blocklisted, with the last saved state the engine kept for it.
		void showPluginFailed(const engine::Json& failure);
		// The answer to pluginhost.reload: drops the instance from the notice on success, or if it is gone, and closes
		// the notice once none is left, shows why it failed otherwise, reopening the notice if it was closed meanwhile.
		void pluginReloaded(const engine::Json& recovery, bool recovered);
		// The articulation map setup (resources/ui/articulation-maps.rml, #175) for a MIDI or instrument track, or with
		// 0 for the first one selected in the track list, if any; one at a time (openOnce).
		void openArticulationMaps(ui::Window& window, uint64_t track);
		// Shows why an articulation map's import or export failed in the setup's message, if the setup is open.
		void showArticulationMapError(const engine::Result& result);
		// Tells which audio device couldn't be used and which device plays instead (audio.fallback, or audio.get's
		// failed when the app starts on a fallback), in a notice dialog.
		void showAudioFallback(const engine::Json& failure, const engine::Json& device);
		// Shows why a key commands file or the assignments list couldn't be exported or imported: in the key commands
		// dialog's message if it is open, in an error dialog of that title over the window otherwise. An empty error
		// takes the message away, as a command that worked does.
		void showKeyCommandsError(
			ui::WindowId window, const std::string& title, const std::string& titleId, const std::string& error);
		// Opens a window of its own with the document of resources/ui, which the caller shows, where the docking system
		// saved the window with this name, and sets id to it. Throws if the document can't be loaded.
		Rml::ElementDocument& openWindow(
			ui::WindowId& id, const char* name, std::string title, ui::Size size, const char* document);
		// openDialog for a dialog whose Lua keeps its state in a global table, so that there is only one: while open
		// is open, brings it and the window it is in to the front instead, as it is, and the attributes go unused.
		Rml::ElementDocument& openOnce(ui::Window& window, const char* name, Rml::ObserverPtr<Rml::Element>& open,
			const std::vector<std::pair<std::string, std::string>>& attributes = {});
		// Shows a controller surface in the MIDI Remote tab's surface editor, opening the tab in the project window.
		void showMidiRemoteEditor(const std::string& surface);
		// Imports a controller script through the OS's file dialog.
		void importMidiRemoteScript();

		// Made in this order and destroyed in the reverse: RmlUi releases its resources through the renderer and
		// its Lua plugin's in Lua, the shell's windows need all of them, the settings and the binding tell the shell,
		// key commands send through the binding, and the docking system follows the binding and opens windows.
		ScriptOutput m_scriptOutput;               // the Lua's print goes through it
		std::ostream m_luaOutput{&m_scriptOutput}; // so too
		ui::SdlWindowSystem m_windows;
		ui::GpuRenderer m_renderer;
		ui::StringTable m_strings; // outlives Lua callbacks and RmlUi's localization plugin
		scripting::Runtime m_lua;
		ui::RmlUi m_rmlui;
		ui::Themes m_themes;
		// The headers' menus that open (g_menuOpenEvent), made once: they ask their window for the room. Before the
		// shell, whose windows' documents hold it and detach their events as they go.
		std::unique_ptr<Rml::EventListener> m_headerMenus;
		Rml::String m_menuOpenEvent = ui::g_menuOpenEvent; // made once, so that removing the listener allocates nothing
		ui::Shell m_shell;
		ui::UiSettings m_settings;
		ui::EngineBinding m_binding;
		std::unique_ptr<ui::JoystickInput> m_joystickInput;
		// The views that read the whole project after a change share one project.get (ui::ProjectReads, #625, #378).
		ui::ProjectReads& m_projectReads = m_binding.projectReads();
		ui::KeyCommands m_keys;
		ui::ContextHelp m_contextHelp; // follows the mouse in every window for the help panel (#1869)
		ui::MeterReader m_meters;      // before the docking system, whose panels show meters, and the mixers
		ui::Window& m_main;
		ui::Docking m_docking;
		engine::Engine& m_engine;
		std::filesystem::path m_resources;
		bool m_hidden = false; // the main window, and so the others
		std::unique_ptr<ui::MarkersWindow> m_markers;
		ui::WindowId m_markersWindow = 0;
		std::unique_ptr<ui::MappingAssistant> m_mappingAssistant;
		ui::WindowId m_mappingAssistantWindow = 0;
		std::unique_ptr<ui::RemoteControlEditorWindow> m_remoteEditor;
		ui::WindowId m_remoteControlEditorWindow = 0;
		std::unique_ptr<ui::PerformanceMonitor> m_performanceMonitor;
		ui::WindowId m_performanceMonitorWindow = 0;
		std::unique_ptr<ui::VideoPlayer> m_videoPlayer;
		ui::WindowId m_videoPlayerWindow = 0;
		std::optional<ui::Subscription> m_videoSettingsChanged; // settings.changed of video.settings, while open
		engine::Json m_videoPlayerSettings; // video.get's answer while the window is open, for its size and check marks
		std::shared_ptr<ui::PannerPanel> m_pannerPanel;
		ui::WindowId m_pannerWindow = 0;
		ui::OnScreenKeyboard::Settings m_keyboardSettings; // kept while its window is closed
		std::unique_ptr<ui::OnScreenKeyboard> m_keyboard;
		ui::WindowId m_keyboardWindow = 0;
		std::unique_ptr<ui::EventDisplay> m_eventDisplay;     // goes before the binding
		std::unique_ptr<ui::MarkerLines> m_markerLines;       // and before the display
		std::unique_ptr<ui::TempoLane> m_tempoLane;           // as well
		std::unique_ptr<ui::SignatureLane> m_signatureLane;   // as well
		std::unique_ptr<ui::GlobalEventLane> m_transposeLane; // as well
		std::unique_ptr<ui::GlobalEventLane> m_chordLane;     // as well
		std::unique_ptr<ui::GlobalEventLane> m_scaleLane;     // as well
		std::unique_ptr<ui::GlobalEventLane> m_arrangerLane;  // as well
		std::unique_ptr<ui::RulerLanes> m_rulerLanes;         // as well
		std::unique_ptr<ui::InPlaceEditors> m_inPlace;        // as well
		std::unique_ptr<ui::TempoEditor> m_tempoEditor;
		ui::WindowId m_tempoWindow = 0;
		ui::WindowId m_arrangerWindow = 0;
		ui::WindowId m_admWindow = 0;
		ui::WindowId m_mmcMasterWindow = 0;
		ui::WindowId m_controlRoomWindow = 0;
		ui::WindowId m_headTrackingWindow = 0;
		ui::WindowId m_devicePanelWindow = 0;
		Rml::ObserverPtr<Rml::Element> m_devicePanel; // its document
		ui::WindowId m_offlineWindow = 0;
		Rml::ObserverPtr<Rml::Element> m_offlineDocument;
		std::map<ui::WindowId, ProcessTarget> m_selectedAudio; // as the last step saw it
		std::vector<uint64_t> m_eventSelection;                // the display's, as the last step saw it
		uint64_t m_eventSelectionsMade = 0;                    // as well
		bool m_followEvents = false; // the selected events' tracks are to be selected, once the project has them
		std::optional<ui::RangeSelection> m_eventRange; // as well
		ui::Winding m_winding{m_binding};               // Rewind and Forward held, which the transport controls end
		ui::WindowId m_maxRecordTimeWindow = 0;
		std::unique_ptr<ui::StatusLine> m_maxRecordTime; // the Max. Record Time window's
		std::unique_ptr<ui::TransportControls> m_transportBar;
		// The transport bar floated in a window of its own (#1322), while it floats there; the docking system owns it.
		std::weak_ptr<ui::TransportControls> m_floatingTransportBar;
		TransportWindow m_transportPanel;
		TransportWindow m_timeDisplay;
		ui::TransportPanelFit m_panelFit{m_shell, m_docking};   // the transport panel's width
		std::unique_ptr<ui::StatusLine> m_statusLine;           // too
		std::unique_ptr<ui::TrackList> m_trackList;             // and before the display
		std::unique_ptr<ui::ColorMenu> m_colorMenu;             // before the track list
		std::unique_ptr<ui::TrackVisibility> m_trackVisibility; // the project window's (#166)
		std::unique_ptr<ui::InfoLine> m_infoLine;               // and this too
		std::unique_ptr<ui::QuantizePanel> m_toolbarQuantize;   // the toolbar's quantize section
		std::weak_ptr<ui::QuantizePanel> m_quantizePanel;       // the quantize panel, while it is open
		// The info line and the status line floated in windows of their own (#1322), while they float there; the
		// docking system owns them. The floating info line's element, and its info line while there is an event
		// display.
		struct FloatingInfoLine
		{
			Rml::ObserverPtr<Rml::Element> element;
			std::unique_ptr<ui::InfoLine> line;
		};
		std::weak_ptr<FloatingInfoLine> m_floatingInfoLine;
		std::weak_ptr<ui::StatusLine> m_floatingStatusLine;
		// The toolbar in a window of its own (#1322), while it floats there: the docking system owns it, and the
		// quantize panel, the color menu and the track visibility configurations of its controls are the window's
		// own, as they look in their own document.
		struct FloatingToolbar
		{
			Rml::ObserverPtr<Rml::Element> element;
			std::unique_ptr<ui::QuantizePanel> quantize;
			std::unique_ptr<ui::ColorMenu> colorMenu;
			std::unique_ptr<ui::TrackVisibility> trackVisibility;
		};
		std::weak_ptr<FloatingToolbar> m_floatingToolbar;
		// What the undo history can undo and redo now, for the Edit menu's Undo and Redo.
		bool m_canUndo = false;
		bool m_canRedo = false;
		ui::Subscription m_history;
		// The transport's state, for the Transport menu's record modes, which show the one set as checked.
		engine::Json m_transport;
		engine::Json m_link = engine::Json::object(); // link.get, for the Transport menu
		std::optional<ui::Subscription> m_linkChanged;
		bool m_externalSync = false; // sync.get's sources.externalSync, for the same
		std::optional<ui::Subscription> m_syncChanged;
		Rml::ObserverPtr<Rml::Element> m_syncSetup; // the open project synchronization setup's document
		std::optional<ui::Subscription> m_transportChanged;
		// The dialogs openDialog opened for objects of the project, and project.reset, which closes them. An OS file
		// dialog's answer for objects of the project is dropped when m_resets has changed since it opened
		// (chooseProjectFile).
		std::vector<Rml::ObserverPtr<Rml::Element>> m_projectDialogs;
		uint64_t m_resets = 0;
		ui::Subscription m_projectReset;
		ui::Subscription m_pluginFailedEvent;         // plugin.failed
		ui::Subscription m_pluginRecoveredEvent;      // plugin.recovered
		ui::Subscription m_pluginReloadFailedEvent;   // plugin.reloadFailed
		ui::Subscription m_audioFallbackEvent;        // audio.fallback
		ui::Subscription m_pluginEditorOpened;        // plugin.editorOpened
		ui::Subscription m_pluginEditorClosed;        // plugin.editorClosed
		ui::Subscription m_pluginEditorShown;         // plugin.editorShown
		ui::Subscription m_pluginEditorHidden;        // plugin.editorHidden
		ui::Subscription m_pluginEditorFrame;         // plugin.editorFrame
		ui::Subscription m_pluginEditorPressed;       // plugin.editorPressed
		ui::Subscription m_extensionEditorPressed;    // extension.editorPressed
		ui::Subscription m_pluginEditorKey;           // plugin.editorKey
		ui::Subscription m_pluginEditorResized;       // plugin.editorResized
		ui::Subscription m_pluginHostMenuOpened;      // plugin.hostMenu
		ui::Subscription m_pluginHostMenuClosed;      // plugin.hostMenuClosed
		ui::Subscription m_remoteControlEditorOpen;   // remoteControlEditor.open
		ui::Subscription m_editInstrumentJobFinished; // job.finished of the edits editInstrument started
		ui::Subscription m_audioChangedEvent;         // audio.changed
		ui::Subscription m_externalEffectMeasuring;   // externalEffect.measuring
		std::optional<std::string> m_audioDevice;     // audio.get's device, as far as its ports depend on it
		bool m_audioStandsIn = false;                 // that device is a fallback for one lost or failed
		bool m_askPortsLater = false;                 // showMissingPorts waits for the start screen to be left
		ui::ProjectFiles m_files;                     // the File menu's project commands
		ui::PluginProblems m_pluginProblems;
		bool m_pluginsTried = false;          // the engine has tried to load all plugins of the project since it opened
		std::unique_ptr<ui::MainMenu> m_menu; // the project window's
		std::function<ui::Window&()> m_barWindow; // where its items run while the OS's menu bar has them
		// The mixer and editor windows' reduced menus (#444).
		std::map<ui::WindowId, std::unique_ptr<ui::MainMenu>> m_windowMenus;
		Rml::ObserverPtr<Rml::Element> m_audioConnections;
		Rml::ObserverPtr<Rml::Element> m_addBus;
		Rml::ObserverPtr<Rml::Element> m_createMidiDevice;

		Rml::ObserverPtr<Rml::Element> m_studioSetup; // the open studio setup dialog's document
		uint64_t m_quickControlRemoteFocus = 0;       // the track last sent to quickControl.remoteFocus
		// The tracks last sent to recording.followSelection; none to send them again.
		std::optional<std::vector<uint64_t>> m_recordFocus = std::vector<uint64_t>();
		Rml::ObserverPtr<Rml::Element> m_midiDevices;         // the open MIDI device manager's document
		Rml::ObserverPtr<Rml::Element> m_addMidiSurface;      // the open Add MIDI Controller Surface dialog's document
		std::weak_ptr<ui::MidiRemotePanel> m_midiRemotePanel; // the docking system owns it while it is there
		Rml::ObserverPtr<Rml::Element> m_pluginManager;       // the open plug-in manager's document
		Rml::ObserverPtr<Rml::Element> m_systemComponents;    // the open System Component Information's
		// Asks for the file to save under title, suggesting name (with its extension), and has the engine's command
		// write it (path). A failure shows as the notice.
		void exportFile(ui::Window& window, const std::string& title, const ui::FileFilter& filter,
			const std::string& name, const std::string& command, const std::string& notice);
		Rml::ObserverPtr<Rml::Element> m_projectSetup;      // the open project setup dialog's document
		Rml::ObserverPtr<Rml::Element> m_metronomeSetup;    // the open metronome setup dialog's document
		Rml::ObserverPtr<Rml::Element> m_preferences;       // the open preferences dialog's document
		std::weak_ptr<ui::PoolPanel> m_pool;                // the docking system owns it while it is there
		std::weak_ptr<ui::Inspector> m_inspector;           // so too
		std::weak_ptr<ui::ChordEditorPanel> m_chordEditor;  // the chord track's chord editor
		std::weak_ptr<ui::InstrumentRack> m_instrumentRack; // and the instrument rack
		std::weak_ptr<ui::SamplerPanel> m_sampler;          // so too
		std::weak_ptr<ui::DrumMachinePanel> m_drums;        // so too
		std::weak_ptr<ui::ModulatorsPanel> m_modulators;    // so too
		std::map<ui::WindowId, std::pair<uint64_t, std::unique_ptr<ui::ModulatorsPanel>>>
			m_modulatorPanels; // the control panels' windows with their modulators
		std::map<ui::WindowId, std::unique_ptr<ui::ModulationConnections>>
			m_instrumentModulation;                           // the instrument panels' connections
		std::vector<ui::Subscription> m_poolResults;          // what the pool commands did, for the pool
		std::vector<ui::Subscription> m_lockRecord;           // stops refused while recording is locked
		std::vector<ui::Subscription> m_genericRemote;        // followGenericRemote
		std::vector<ui::Subscription> m_mackieControl;        // followMackieControl
		Rml::ObserverPtr<Rml::Element> m_lockRecordDialog;    // the open lock record dialog's document
		Rml::ObserverPtr<Rml::Element> m_autoFades;           // the open auto fades dialog's document
		Rml::ObserverPtr<Rml::Element> m_missingFiles;        // the open Resolve Missing Files dialog's document
		Rml::ObserverPtr<Rml::Element> m_missingPorts;        // the open Missing Ports dialog's document
		Rml::ObserverPtr<Rml::Element> m_addTrack;            // the open add track dialog's document
		Rml::ObserverPtr<Rml::Element> m_audioProcess;        // the open audio process dialog's document
		Rml::ObserverPtr<Rml::Element> m_harmonyVoices;       // the open Generate Harmony Voices dialog's document
		Rml::ObserverPtr<Rml::Element> m_splitToMono;         // the open split to mono dialog's document
		Rml::ObserverPtr<Rml::Element> m_mergeToMultiChannel; // the open merge to multichannel dialog's document
		Rml::ObserverPtr<Rml::Element> m_addRack;             // the open rack instrument dialog
		std::weak_ptr<ui::MediaRack> m_mediaRack;             // so too
		uint64_t m_mediaEffectTracks = 0;                     // for the undo steps' merge keys
		Rml::ObserverPtr<Rml::Element> m_mediaAttributes;     // the media files' attributes dialog
		Rml::ObserverPtr<Rml::Element> m_mediaDelete;         // the question before deleting them
		Rml::ObserverPtr<Rml::Element> m_mediaFavorite;       // the name that Add Favorite gives a folder
		Rml::ObserverPtr<Rml::Element> m_instrumentPresets;   // the user sound preset browser
		Rml::ObserverPtr<Rml::Element> m_midiFunction;        // the open dialog of the MIDI menu's
		Rml::ObserverPtr<Rml::Element> m_ruleEditor;          // the open rule editor or input transformer
		Rml::ObserverPtr<Rml::Element> m_articulationMaps;    // the articulation map setup (openOnce)
		Rml::ObserverPtr<Rml::Element> m_drumMaps;            // the open drum map setup's document

		// A mixer window: open while the shell has it; the app lets go of the mixer once the user closed the window.
		struct MixerWindow
		{
			ui::WindowId window = 0;
			std::unique_ptr<ui::Mixer> mixer;
		};
		std::array<MixerWindow, 4> m_mixers;
		// The linked mixer windows (Link Mixer Windows, reference manual p. 462), which the windows' mixers share so
		// that they scroll one after another.
		std::shared_ptr<ui::MixerLink> m_mixerLink = std::make_shared<ui::MixerLink>();
		// The mixer snapshots' recall settings (reference manual pp. 453-454), which every mixer shares: the user
		// setting mixer.snapshotRecall, so they last across projects and restarts.
		std::shared_ptr<engine::Json> m_snapshotRecall = std::make_shared<engine::Json>(engine::Json::object());
		std::vector<ui::Subscription> m_snapshotRecallChanged;         // settings.changed of mixer.snapshotRecall
		Rml::ObserverPtr<Rml::Element> m_snapshotWarning;              // the automation warning's document
		std::unique_ptr<Rml::EventListener> m_snapshotWarningListener; // its Recall
		Rml::ObserverPtr<Rml::Element> m_repeatEvents;                 // the MIDI editors' Repeat Events dialog
		std::unique_ptr<Rml::EventListener> m_repeatEventsListener;    // its OK
		Rml::ObserverPtr<Rml::Element> m_pluginFailed;                 // the failed plugins notice's document
		std::unique_ptr<Rml::EventListener> m_pluginFailedListener;    // its Reload
		// One failed plugin in the notice: what it shows, and why reloading it failed last.
		struct PluginFailureNoticeEntry
		{
			uint64_t instance = 0;
			std::string name;
			std::string reason;
			bool blocklisted = false;
			std::string error;
		};
		std::vector<PluginFailureNoticeEntry> m_pluginFailures; // the instances the notice lists
		void updatePluginFailedNotice();
		// Lists the plugins that couldn't be loaded, once the engine tried all of a project that opened (#2933).
		void showPluginProblems();
		void reloadFailedPlugins();
		MixerWindow m_channelSettings;                    // the first channel settings window
		std::map<int, MixerWindow> m_moreChannelSettings; // the others, from 2 on, as Edit Channel Settings opened them
		// The last selection that the Export Audio Mixdown dialog was told of: tracks, and the mixers' channels.
		std::pair<std::vector<uint64_t>, std::set<uint64_t>> m_mixdownSelection;
		std::weak_ptr<ui::Mixer> m_lowerMixer;                    // the docking system owns it while it is there
		bool m_syncSelection = true;                              // the user setting ui.syncSelection
		bool m_trackSelectionFollowsEvents = false;               // ui.trackSelectionFollowsEvents
		bool m_soloRecordFollowFocus = false;                     // editing.soloRecordFollowFocus
		bool m_editorsSuspended = false;                          // what editor.suspend was told last
		ui::WindowId m_focusedWindow = 0;                         // the app's window that has or had the focus last
		std::vector<ui::Subscription> m_selectionSettingsChanged; // settings.changed of the three
		// The track selection the mixers took last; nothing before the first, after the setting changed and after
		// tracks were selected, also the same ones again: a mixer may show a bus instead.
		std::optional<std::vector<uint64_t>> m_syncedTracks;
		struct EditorWindow
		{
			ui::WindowId window = 0;
			std::unique_ptr<ui::MidiEditor> editor;
		};
		EditorWindow m_editor;
		struct SampleEditorWindow
		{
			ui::WindowId window = 0;
			std::unique_ptr<ui::SampleEditor> editor;
			std::unique_ptr<ui::QuantizePanel> quantize; // its toolbar's quantize functions (#1344)
		};
		SampleEditorWindow m_sampleEditor;
		struct AudioFunctionWindow
		{
			ui::WindowId window = 0;
			Rml::ObserverPtr<Rml::Element> document;
		};
		std::map<std::string, AudioFunctionWindow> m_audioFunctions;
		std::weak_ptr<ui::MidiEditor> m_lowerEditor;         // the docking system owns it while it is there
		engine::Json m_editorViews = engine::Json::object(); // the engine's, by editor
		bool m_linkCursors = false;                          // Link Project and Lower Zone Editor Cursors
		bool m_linkingCursors = false;                       // a sync one way, so that it doesn't come back
		std::optional<std::pair<std::string, std::vector<uint64_t>>> m_audioEditorSelection; // as last refreshed
		std::set<std::string> m_closing;  // the editors closeEditor closes, until the engine answers
		std::vector<uint64_t> m_followed; // the selection the editors last followed
		bool m_emptyEditorTab = false;    // the Editor tab in front with its view closed, in the last followSelection
		std::vector<ui::Subscription> m_editorSubscriptions;
		// The key commands dialog (#161) and the user's key commands and macros, ui.keyCommands and ui.macros.
		void addKeyCommandsDialog();
		void applyKeySettings();
		Rml::ObserverPtr<Rml::Element> m_keyDialog;    // the open key commands dialog's document
		Rml::ObserverPtr<Rml::Element> m_menuDocument; // the project window's, with the main menu
		engine::Json m_keySettings;
		std::vector<ui::Subscription> m_keySettingsChanged; // settings.changed
		// Workspaces (#163, appworkspaces.cpp): the windows that ui.layout keeps, and the Workspaces menu's commands
		// and dialogs.
		void addWorkspaces();
		// The automation commands for all tracks and Automation Follows Events (#2877, appautomation.cpp).
		void addAutomationCommands();
		std::unique_ptr<ui::WorkspacesMenu> m_workspacesMenu;               // the project window's Workspaces menu
		Rml::ObserverPtr<Rml::Element> m_workspaces;                        // the open workspaces organizer's document
		std::vector<std::unique_ptr<ui::ExtensionsMenu>> m_extensionsMenus; // the project window's Extensions submenus
		std::unique_ptr<ui::RecentProjectsMenu> m_recentProjectsMenu; // the project window's Recent Projects submenu
		Rml::ObserverPtr<Rml::Element> m_profiles;                    // the open profile manager's document
		Rml::ObserverPtr<Rml::Element> m_windowsDialog;               // the open Windows dialog's document
		// The constructor's setup steps, in the order it runs them.
		void setupShellHooks();
		void setupTempoKeys();
		void setupPanels();
		void setupFileCommands();
		void setupTrackCommands();
		void setupProjectCommands();
		void setupTrackKeys();
		void setupTransportKeys();
		// User scripts (#209).
		void addScripts();
		// Finds the scripts in the folder and makes their commands; returns whether they changed.
		bool scanScripts();
		std::filesystem::path scriptFolder() const;
		// Runs run, which runs Lua, as one undo step named action (history.join); prints its error.
		void runAsOneStep(const std::string& action, const std::function<std::optional<std::string>()>& run);
		void toggleScriptConsole();
		// The UI's language (docs/features/localization.md, "Translations"): the user setting ui.language when the app
		// starts, before any text shows. strings is the folder with the string tables.
		void chooseLanguage(const std::filesystem::path& strings);
		void addLocalizationFunctions();
		std::vector<ui::Language> m_languages;

		void addSettingsWindow();
		void toggleSettings();
		// The document of a category (its place in g_categories), open in the settings window or as a dialog.
		Rml::ObserverPtr<Rml::Element>& settingsDocument(size_t category);
		// The category's document in the settings window, loaded hidden if it isn't there yet; null while a dialog has
		// it or without the window.
		Rml::ElementDocument* loadSettings(size_t category);
		Rml::ElementDocument* showSettings(size_t category); // instead of the one shown; null as loadSettings
		// Keeps the category and its page in ui.layout, if it shows.
		void keepSettingsPage(size_t category);
		struct FoundSetting
		{
			Rml::ObserverPtr<Rml::Element> element;
			size_t category = 0;
			std::string text;
			std::string page; // the name of its page in the category, if it has pages
		};
		void findSettings(); // m_settingsFound for m_settingsSearch, highlighted
		void showSetting(size_t index);
		ui::WindowId m_settingsWindow = 0;
		Rml::ObserverPtr<Rml::Element> m_settingsDocument; // its document with the search and the categories
		// What hears of the changes in each category's document.
		std::array<std::unique_ptr<Rml::EventListener>, 5> m_settingsChanges;
		std::string m_settingsSearch;
		std::vector<FoundSetting> m_settingsFound;
		std::map<std::string, std::filesystem::path> m_scripts; // by name
		ui::WindowId m_scriptConsoleWindow = 0;
		Rml::ObserverPtr<Rml::Element> m_scriptConsole; // its document
		uint64_t m_shownOutput = 0;                     // the output's version it shows
		uint64_t m_shownEnd = 0;                        // where what it shows ends in the output (ScriptOutput::start)
		std::deque<uint64_t> m_shownChunks;             // where each of its text nodes ends there
		int m_scriptEnvironment = 0;                    // the scripts' globals (scripting::Runtime::newEnvironment)
		std::chrono::milliseconds m_scriptTimeLimit{10000};
		std::function<bool(const std::string& script)> m_keepScriptRunning;
		std::function<void(const std::filesystem::path&, bool edit)> m_openExternally;
		std::function<void(const std::string& url)> m_openUrl;
		// A quick export's job, if it is one that File > Export > Quick Audio Export started, ended or is reported by
		// job.get: once it is done, opens the file's folder, as the reference does (reference manual p. 1479).
		void quickExportEnded(const engine::Json& job);
		std::set<uint64_t> m_quickExports;                // the running quick exports it started, by job
		std::vector<ui::Subscription> m_quickExportEnded; // job.finished, for them
		ExtensionRun m_extensionRun;
		uint64_t m_trackExtensionJob = 0; // of chooseTrackExtension
		std::weak_ptr<ui::ExtensionPanel> m_extensionPanel;
		// The clip whose editor openExtension asked for, and the event it was opened for, while the same events and
		// tracks are selected.
		uint64_t m_wantedExtension = 0;
		uint64_t m_wantedExtensionEvent = 0;
		std::vector<uint64_t> m_extensionEvents;   // the selection followExtensions saw last
		std::vector<uint64_t> m_extensionTracks;   // and the tracks'
		uint64_t m_extensionAnswers = 0;           // and the display's project
		ui::SelectedExtension m_selectedExtension; // what they say
		std::vector<uint64_t> m_leftExtension;     // events to ask about, once the project shows them
		Rml::ObserverPtr<Rml::Element> m_bounceQuestion;
		std::unique_ptr<Rml::EventListener> m_bounceYes;
		std::unique_ptr<Rml::EventListener> m_bounceNo;
		std::vector<ui::Subscription> m_extensionSubscriptions; // job.finished, for it and the editors' edits
		// The instrument panels' Event Received Indicators (#118), while any panel is open, and whether Window > Hide
		// Plug-in Windows hid the panels and plugin editors.
		std::optional<ui::MidiActivityLights> m_panelLights;
		bool m_pluginWindowsHidden = false;
		std::pair<ui::WindowId, std::string> m_editorOwner;           // the window and its handle that the engine has
		std::set<uint64_t> m_openPluginEditors;                       // slots whose plugin's own editor is open
		std::map<uint64_t, PluginEditorHeader> m_pluginEditorHeaders; // per slot, while its editor is open
		std::unique_ptr<HostMenuState> m_pluginHostMenu;              // the open plugin host menu popup, if any
		// The plugin.openEditor jobs openEditor started, by job, with its parameters.
		std::map<uint64_t, std::pair<uint64_t, uint64_t>> m_editorJobs;
		// What fills the project window again when live reload loads its document again: the app lets go of what
		// filled the old document and makes the transport bar's sections and the track visibility in the new one
		// before the docking system attaches it, and the rest after.
		void releaseProject();
		// Deselects the arranger, chord and scale events on their lanes, but one lane's.
		void deselectLanes(const ui::GlobalEventLane* except = nullptr);
		// The chord or scale event selected on the chord track's lanes.
		std::vector<uint64_t> selectedChordEvents() const;
		void deselectTempoEvents(); // another selection takes over from the tempo lane's
		void prepareProject(Rml::ElementDocument& document);
		ui::EventDisplay& fillProject(Rml::ElementDocument& document);
		// Last, so that they come off the documents before anything else goes.
		std::unique_ptr<ui::ReloadHook> m_projectReload;
		std::vector<std::unique_ptr<ui::ReloadHook>> m_reloadHooks; // the other windows'
	};
}
