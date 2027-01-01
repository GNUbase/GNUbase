// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/keycommands.h"
#include "ui/shell.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Rml
{
	class Context;
	class ElementDocument;
}

// Project handling in the UI (#77). docs/features/project-files.md describes it.
namespace gnubase::ui
{
	class MeterReader;

	// What a save's result (project.save, track.export and the like) says of the media files that were missing, which
	// the file refers to where they were instead of having them in it (#1614): a message for the user, the table's
	// notices.missingMediaFiles with each file's name as user data in a span of its own, or empty if none was missing.
	std::string missingMedia(const StringTable& strings, const engine::Json& result);

	// The File menu's project commands as UI commands with the reference's keys: file.new (the start screen),
	// file.open, file.save, file.saveAs, file.saveNewVersion, file.saveTemplate, file.backup, file.revert and
	// file.close, plus file.quit. They ask through the OS's file dialogs (Shell::showFileDialog) and GNUbase's own
	// (the documents start-screen.rml, save-template.rml, delete-template.rml, backup-project.rml,
	// backup-progress.rml, discard-changes.rml, revert-files.rml, load-warnings.rml, replace-file.rml and
	// project-error.rml in folder), and do everything with engine commands. Opening another project, closing, reverting
	// and quitting ask first if the project has unsaved changes, saving first leaves the text fields being typed in, so
	// that what they send on blur is saved too, and a command that fails shows its error, as does an auto save that
	// fails. A dialog that comes while another is open, such as the unsaved changes question or an error, waits for it
	// instead of being dropped; an error, and the question before Save As replaces a file, whose window went while it
	// waited shows in the main window. A backup shows its progress, which Cancel stops, and whether it couldn't read
	// files or open the backup. Quitting asks however it is asked for: File > Quit, the main window's close button or
	// the OS (Shell::onQuitRequest). The dialogs' text that it writes comes from the string table. Use it on the UI
	// thread; the key commands, the binding, the meter reader, the shell and the strings must outlive it.
	class ProjectFiles final : private Rml::EventListener
	{
	public:
		ProjectFiles(KeyCommands& keys, EngineBinding& binding, MeterReader& meters, Shell& shell,
			const StringTable& strings, std::filesystem::path folder);
		~ProjectFiles() override;
		ProjectFiles(const ProjectFiles&) = delete;
		ProjectFiles& operator=(const ProjectFiles&) = delete;
		ProjectFiles(ProjectFiles&&) = delete;
		ProjectFiles& operator=(ProjectFiles&&) = delete;

		// Opens the start screen in the window, modal: Create Empty Project, the templates, the recent projects, the
		// projects in the user locations and Open Other, and the lists' context menus. File > New Project opens it, and
		// the app at its start.
		void openStartScreen(Window& window);
		// Opens the last project (project.openLastProjectOnStartup) or the start screen in the window, as the app does
		// when it starts without a project on the command line.
		void openStartup(Window& window);
		// Starts a new empty project unless the user wants to keep unsaved changes, asking in the window, then runs
		// then (File > Import > MIDI File into a new project, #478). A failure shows its error instead.
		void newProject(Window& window, std::function<void()> then);
		// Opens a project file as File > Open's chosen file and the start screen's recent projects do: unlessUnsaved
		// asks about unsaved changes first. For a document's Lua, gnubase.ui.openProject{path = file}, such as the
		// arranger editor's Open New Projects after arranger.flatten wrote the new projects.
		void openFile(Window& window, const std::string& file);
		// Opens the first project file (.dawproject) dropped on the main window, wherever in it, as openFile does,
		// instead of what the drop would do there: the other files of the drop aren't imported. The start screen closes
		// for it; while another project dialog is open, nothing happens (#2931).
		void takeDrops();
		// Sends command with parameters once the user agreed to discard the project's unsaved changes, asking in
		// the window as File > New Project does (unlessUnsaved): for a command that replaces the open project, such
		// as the Convert Tracks dialogs' Create New Project, so that unsaved edits aren't lost without a question.
		// Cancel sends nothing; a failure of the command shows as the window's error (reportFailure). For a
		// document's Lua, gnubase.ui.commandUnlessUnsaved{command = ..., parameters = {...}}.
		void commandUnlessUnsaved(Window& window, const std::string& command, engine::Json parameters);
		// Logs the error and shows it in a dialog in the window (project-error.rml): also for the File menu's other
		// commands that read or write files, such as importing and exporting tracks. then runs once the user closed it.
		void showError(WindowId window, const std::string& error, std::function<void()> then = {});
		// Shows a message in the same dialog under another title, for a command that worked but left something out,
		// such as File > Export > Selected Tracks. The message is plain text, unless markup says that it is RML
		// already, such as localizedRml's, which puts user data in spans of its own.
		void showNotice(WindowId window, const std::string& titleId, const std::string& message, bool markup = false);
		// What shows a file in its folder with the OS for the start screen's Show in File Explorer (AppUi's
		// revealWith).
		void revealWith(std::function<void(const std::filesystem::path& file)> reveal) { m_reveal = std::move(reveal); }
		// Shows a file in its folder with the OS: the start screen's Show in File Explorer uses it, and the media
		// rack's results (reference manual p. 779).
		void reveal(const std::filesystem::path& file) const
		{
			if (m_reveal)
				m_reveal(file);
		}
		// Opens the Project Setup dialog after creating a new project when the user setting
		// project.runSetupOnCreateNewProject is on (AppUi's openProjectSetup).
		void setProjectSetupOpener(std::function<void(Window&)> open) { m_openProjectSetup = std::move(open); }
		// Calls the listener when the start screen may have been left with the open project kept: closed without
		// choosing anything, or its choice cancelled in the file dialog or the unsaved changes question, or failed. The
		// same dialogs of the File menu call it too, so the listener checks whether it waits for that.
		void onStartScreenLeft(std::function<void()> listener) { m_startScreenLeft = std::move(listener); }
		// Whether the start screen is about to open without showing yet: File > Close Project closes the project first,
		// it waits for another dialog, or one that it opened in its place, such as Rename's, leads back to it. Also
		// while a discarded project closes to delete its new files, before what replaces it opens (discardProject).
		[[nodiscard]] bool startScreenComing() const;

	private:
		using Closed = std::function<void(Rml::ElementDocument& dialog, const std::string& result)>;
		using Shown = std::function<void(Rml::ElementDocument* dialog)>;
		struct WaitingError
		{
			WindowId window = 0;
			std::string error;
			uint64_t failure = 0; // m_autoSaveFailures when the UI heard of it
		};
		struct WaitingDialog
		{
			WindowId window = 0;
			const char* file = nullptr;
			// An error or notice, which stays queued while quitting, as what it says may bear on the quit question's
			// answer.
			bool error = false;
			// It shows in the main window if its window went: an error, a notice or the question before Save As
			// replaces a file (#798).
			bool mainIfGone = false;
			Shown shown;
			Closed closed;
		};
		// A running backup that it started: where it was asked for, and its progress there, if it shows.
		struct Backup
		{
			WindowId window = 0;
			Rml::ObserverPtr<Rml::Element> progress;
			bool rendering = false;
			double started = 0;
			// A job.progress came since backupStarted: newer than what the job.get sent there answers, which may come
			// after it (#2172).
			bool progressed = false;
		};

		void ProcessEvent(Rml::Event& event) override;
		void dropped(Rml::Event& event); // files, on the main window
		// Opens one of the dialogs in the window, modal: shown runs with its document once it opened, or with null if
		// it can't, and closed when it closes, with its result. One at a time: while another one is open it waits until
		// that closed or went with its window (openWaiting), unless that is a failed auto save's error, which makes
		// way; with wait false it doesn't open then.
		void openDialog(WindowId window, const char* file, Shown shown, Closed closed, bool wait = true);
		// Loads one of the dialogs into the window and shows it, modal, with ProcessEvent hearing it close; null, with
		// a warning if the window is there, if it can't.
		Rml::ElementDocument* loadDialog(WindowId window, const char* file);
		// Opens the dialogs that wait, in order, once no dialog is open; those whose window is gone don't open,
		// unless they show in the main window instead (mainIfGone).
		void openWaiting();
		// The main window, or null once it is gone.
		Window* mainWindow();
		// Closes the open dialog, if any, with the result.
		void closeDialog(const std::string& result);
		// Asks the engine for the project's file, and for the file an auto save was made of (project.location).
		void readLocation();
		// Shows the project's name in the titles of the main window and the others, with * while it has unsaved changes
		// (project.titleChanged, #2932).
		void showTitle(const std::string& name, bool modified);
		// Takes file, folder and autoSaveOf from project.location's result or project.reset's data, and shows its
		// warnings.
		void takeLocation(const engine::Json& location);
		// Lists what couldn't be opened as it was saved in a dialog in the main window (load-warnings.rml), whichever
		// client opened the project.
		void showLoadWarnings(const engine::Json& warnings);
		// A command's done that shows its error in a dialog in the window if it failed (project-error.rml), so that a
		// failed save isn't taken for done, and which media files a save found missing (missingMedia).
		std::function<void(const engine::Result&)> reportFailure(Window& window);
		// Shows the error in project-error.rml in the window once the event that asked is done. A failed auto save's
		// error (autoSave) takes the place of an earlier one's but doesn't open over any other modal dialog in the
		// window: it waits for them to close (waitForDialogs). It counts as shown only once it opened and while no
		// other dialog took its place. failure is the auto save's number (m_autoSaveFailures): its error doesn't open
		// once a newer failure came, which shows its own (#859).
		void openError(WindowId window, const std::string& error, bool autoSave, uint64_t failure = 0,
			std::function<void()> then = {});
		// Keeps a failed auto save's error for the window until the modal dialogs in the context other than m_dialog,
		// which keep it from opening, closed: they tell ProcessEvent when one hides or unloads. It replaces the error
		// that waited before.
		void waitForDialogs(Rml::Context& context, WindowId window, const std::string& error, uint64_t failure);
		// Opens the error that waited, if any, once the dialog that closed is gone; it waits again for dialogs that
		// are still open.
		void showWaitingError();
		// Forgets the error that waited and stops watching the dialogs.
		void dropWaitingError();
		// An auto save succeeded or the project was saved or opened: a failed auto save's error that waits, or that
		// openError is still to open, is out of date.
		void autoSaveWorks();
		// Tells the user in the main window that the project can't be auto saved (project.autoSaveFailed): once, not
		// at every interval, until it fails for another reason or after an auto save succeeded or the project was
		// saved or opened, as the engine says with repeated.
		void autoSaveFailed(const engine::Json& failure);
		// Runs action now if the project has no unsaved changes, or else once the user agreed to discard them. A
		// question that waited asks the engine again once it opens: if the project was saved meanwhile, it closes
		// unanswered and action runs at once. A recording ends first, and its takes come into the project, so that the
		// question is about them too (recording.finish, #3289): a locked one doesn't, which shows as an error and keeps
		// the project, and a message about the recording is read first (recordingProblem). asked, if given, runs once
		// the engine said whether to ask: with the question's document as it opens, before that second look, else null.
		void unlessUnsaved(Window& window, std::function<void()> action,
			std::function<void(Rml::ElementDocument* question)> asked = {});
		// The same once no recording runs. question is this one's number (m_questions).
		void askUnsaved(uint64_t question, WindowId id, std::function<void()> action,
			std::function<void(Rml::ElementDocument* question)> asked);
		// Tells the user in the main window what went wrong with a recording: a write that failed (recording.failed) or
		// lost input (recording.inputLost), #3288. Messages that come before the user closed the one before join it.
		void recordingProblem(const std::string& message);
		// Quits GNUbase unless the user wants to keep unsaved changes, asking in the window. A dialog that is open
		// closes as cancelled first (closeDialog), but not a backup's progress: the backup runs on unless GNUbase
		// quits, and not the dialogs that wait, unless they are errors: the questions and start screens that wait go,
		// so that the quit question is next. Further quit requests while the question is coming or open do nothing,
		// so that one question answers them; once it is answered or gone, the next one asks again.
		void quit(Window& window);
		// Quits GNUbase when a signal asks it to (SIGINT or SIGTERM): it doesn't ask, as nobody may answer, but auto
		// saves unsaved changes first, with the take of a recording that runs, as a timed auto save does, never over
		// the project file.
		void quitOnSignal();
		void open(Window& window);
		// File > Close Project, once unsaved changes are dealt with: project.close, then the start screen in the main
		// window.
		void closeProject(WindowId window);
		// File > Revert, once unsaved changes are dealt with (reference manual p. 135): asks whether to delete or keep
		// the new files (project.newFiles, revert-files.rml) if there are any, and reverts with sendRevert, which shows
		// in the window why it failed or which files couldn't be deleted.
		void revert(WindowId window);
		// Asks in the window whether to delete or keep the new files (revert-files.rml): answered runs with whether to
		// delete them, not after Cancel. ofUnsaved: the files of a project that was never saved, which goes.
		void askNewFiles(
			WindowId window, const engine::Json& files, bool ofUnsaved, std::function<void(bool deleteThem)> answered);
		// Runs action, which discards the project's unsaved changes. The new files of a project that was never saved
		// go with it if the user agrees (askNewFiles, project.close), and those that couldn't be deleted show in the
		// window before action runs; Cancel keeps the project.
		void discardProject(WindowId window, const std::function<void()>& action);
		void sendRevert(WindowId window, bool deleteNewFiles, const engine::Json& files);
		void saveAs(Window& window);
		// Asks for the backup's options in the window (backup-project.rml) and backs the project up into folder.
		void backup(Window& window, const std::string& folder);
		// Shows backup-project.rml in the window, with name as the Project Name, and backs up with its options on OK.
		void askBackupOptions(Window& window, const std::string& folder, const std::string& name);
		// project.backup, asked for in the window, returned: shows its error, or the job's progress in a dialog
		// (backup-progress.rml) whose Cancel stops it. That dialog is outside openDialog's turns, so that it keeps no
		// other dialog waiting. Each window shows one backup's progress at a time: a second backup asked for in a
		// window that shows one already runs without; one whose window went before it started shows in the main window.
		// Its progress closed or gone with its window, it is cancelled.
		void backupStarted(WindowId window, const engine::Result& result);
		// Updates a tracked job's progress and detail in its backup or render dialog, if that dialog still exists.
		void backupProgress(uint64_t job, double progress, const std::string& detail);
		// A backup's job ended (job.finished, or job.get for one that ended before backupStarted heard of it): if it is
		// one of those this UI started, closes its progress and shows in its window, or in the main window if that
		// went, why it failed, which files it couldn't read and why the backup wasn't opened, if it was to be. Other
		// clients' backups show nothing (#944). Failed event.closeGaps and event.bounce jobs show no error here: the
		// event display reports those failures in its edit-refused notification.
		void backupEnded(const engine::Json& job);
		// A backup's progress closed, or unloaded with its window, before the backup ended: cancels the backup, which
		// then shows nothing more. False if progress isn't a running backup's progress.
		bool cancelBackupOf(Rml::Element* progress);
		void showStartScreen(Rml::ElementDocument& dialog, const engine::Json& templates, const engine::Json& recent,
			const engine::Json& inLocations);
		// The start screen's Sorting Options (reference manual pp. 122-123): fillStartLists fills its lists from
		// m_startLists as the hub's settings sort and filter them, and sortStartLists sets the setting that one of its
		// Sorting Options selects chose and fills them again.
		void fillStartLists(Rml::ElementDocument& dialog);
		void sortStartLists(Rml::ElementDocument& dialog, const Rml::Element& select);
		// The start screen's audio settings section (reference manual p. 121): showAudioDriver fills the Audio Driver
		// select from audio.devices, and selectAudioDriver selects the current device of audio.get in it and sets the
		// Control Panel button for whether its driver has one. setAudioDriver sends audio.setDevice for the device the
		// select chose, remembering it as the settings audio.backend and audio.device.
		void showAudioDriver(Rml::ElementDocument& dialog, const engine::Json& devices, const engine::Json& current);
		void selectAudioDriver(Rml::ElementDocument& dialog, const engine::Json& current);
		void setAudioDriver(Rml::ElementDocument& dialog, const Rml::Element* select);
		// Play Test Signal and the Output Level meter (p. 122): showTestSignal sets the button from audio.get's
		// testSignal, checked while it plays and disabled while it isn't available, and shows the main mix's levels
		// in the meter while it plays. toggleTestSignal switches it with audio.testSignal, and stopTestSignal switches
		// it off as the start screen closes.
		void showTestSignal(Rml::ElementDocument& dialog, const engine::Json& current);
		void toggleTestSignal(Rml::ElementDocument& dialog);
		void stopTestSignal();
		// Select Stereo Output (pp. 121-122): showStereoOutput fills it with the device's output ports in pairs from
		// audio.ports, selects the main mix's pair and disables it, as Play Test Signal, while audio.get's testSignal
		// isn't available. setStereoOutput gives the main mix the pair the select chose (bus.set): one undo step of
		// the open project or, while no project is open, the output that new empty projects take (p. 120). No project
		// is open, as at GNUbase's start, while the engine's project is still the one the UI started with
		// (m_startProject), without a file or changes: then the change also goes into the Default output preset, if
		// the user has one, and project.new starts that project over with it, so that it stays unchanged.
		void showStereoOutput(Rml::ElementDocument& dialog, const engine::Json& current);
		void setStereoOutput(Rml::ElementDocument& dialog, const Rml::Element* select);
		// The hub (reference manual pp. 120-125): createProject runs project.new with the parameters once it knows the
		// project's folder, from the hub.* settings in m_hub or a folder dialog, which the engine makes; Save proposes
		// it until the project has a file. openHubSettings opens the Hub Settings dialog, then the start screen again.
		// browseDefaultLocation asks for the Default Location of a dialog with the hub's fields.
		void createProject(Window& window, const engine::Json& parameters);
		void openHubSettings(Window& window);
		void browseDefaultLocation(Rml::ElementDocument& dialog);
		// The Hub Settings dialog's Add User Location: asks for a folder and adds it to the dialog's list of the
		// Projects page's lists, and selects it.
		void addUserLocation(Rml::ElementDocument& dialog);
		// The start screen's context menus (reference manual pp. 122-123) close it and act on the row it selected:
		// askRename asks for the new name of a template or a project file (save-template.rml under the title, its field
		// under the label, starting with name) and sends command with the parameters and the new name as nameKey;
		// askDelete asks whether to delete it (delete-template.rml under the title, with the message, RML) and sends
		// command with the parameters. Afterwards, also after Cancel or a failure, reopenStartScreen opens the start
		// screen in the window again, unless quitting closed the dialog or the window went. thenStartScreen is a
		// command's done that shows its error (reportFailure) and then reopens the start screen.
		void askRename(Window& window, const std::string& title, const std::string& label, const std::string& name,
			const char* command, engine::Json parameters, const char* nameKey);
		void askDelete(Window& window, const std::string& title, const std::string& message, const char* command,
			engine::Json parameters);
		void reopenStartScreen(WindowId id);
		void projectKept(); // calls onStartScreenLeft's listener
		// For the shown of a dialog that reopenStartScreen follows: no start screen comes once it goes with its window,
		// or if it can't open (null).
		void leadsToStartScreen(const Rml::ElementDocument* dialog);
		std::function<void(const engine::Result&)> thenStartScreen(Window& window);

		EngineBinding& m_binding;
		MeterReader& m_meters;
		Shell& m_shell;
		const StringTable& m_strings;
		std::filesystem::path m_folder;
		std::string m_file; // the project's file (project.location), empty for none
		// For a project opened from an auto save, the project file it was made of, which Save proposes (#635).
		std::string m_autoSaveOf;
		Subscription m_saved;
		Subscription m_reset;
		Subscription m_jobStarted;
		Subscription m_sliceStarted;
		Subscription m_bounceStarted;
		Subscription m_jobProgress;
		Subscription m_jobFinished;
		Subscription m_titleChanged;
		Subscription m_autoSaveFailed;
		Subscription m_autoSaved;
		Subscription m_recordingFailed;
		Subscription m_recordingLost;
		Subscription m_previewChanged;
		Subscription m_settingsChanged;
		bool m_previewPlaying = false;                  // a project preview plays (project.previewChanged)
		bool m_previewRequested = false;                // the start screen asked for one, whose answer may still be out
		bool m_previewAvailable = false;                // the open project has a preview (project.preview)
		bool m_createPreviewWhenClosing = false;        // the user setting project.createPreviewWhenClosing
		bool m_createPreviewWhenClosingKnown = false;   // settings.changed gave it, which an older answer doesn't undo
		bool m_titleKnown = false;                      // project.titleChanged came
		bool m_embedMedia = false;                      // the user setting project.embedMedia
		bool m_embedMediaKnown = false;                 // settings.changed gave it
		bool m_runSetupOnCreateNewProject = false;      // the user setting project.runSetupOnCreateNewProject
		bool m_runSetupOnCreateNewProjectKnown = false; // settings.changed gave it, which an older answer doesn't undo
		bool m_autoSaveFailureShown = false;            // since the last auto save that failed for a new reason
		bool m_autoSaveErrorOpen = false;               // the open dialog is a failed auto save's error
		std::map<uint64_t, Backup> m_backups;           // the running backups it started, by job
		Rml::ObserverPtr<Rml::Element> m_dialog;        // the open dialog's document
		Closed m_closed;
		std::deque<WaitingDialog> m_waitingDialogs; // the dialogs that wait for it, oldest first
		uint64_t m_questions = 0; // how often unlessUnsaved asked the engine, so that a question knows a newer one came
		std::function<void()> m_startScreenLeft;
		bool m_startScreenComing = false;              // startScreenComing, unless it waits in m_waitingDialogs
		bool m_leadsToStartScreen = false;             // the open dialog does (leadsToStartScreen)
		bool m_quitting = false;                       // a quit request waits for the engine to say whether to ask
		bool m_signalQuitting = false;                 // a signal's auto save is on its way, and GNUbase quits after it
		Rml::ObserverPtr<Rml::Element> m_quitQuestion; // and then for the question, while it is m_dialog
		WindowId m_quitQuestionWindow = 0;             // the window it opens in
		std::vector<std::string> m_templates;          // the start screen's templates, by name
		std::vector<std::string> m_recent;             // and its recent projects, by file, as the lists show them
		// The project.templates, project.recent and project.inLocations results that the start screen's lists show.
		engine::Json m_startLists = engine::Json::object();
		// The start screen's Audio Driver select's options, by backend and device id, in their order; and the current
		// device (audio.get), which setAudioDriver doesn't send again.
		std::vector<std::pair<std::string, std::string>> m_audioDevices;
		std::pair<std::string, std::string> m_audioDevice;
		bool m_testSignal = false;         // the test signal plays, as the start screen last asked for or heard
		bool m_testSignalAsked = false;    // the last click's answer is still out, so audio.get's don't show
		uint64_t m_testSignalRequests = 0; // the toggles sent and the closes, so that only the last answer shows
		// Select Stereo Output's options, the output port pairs by name; the main mix (bus id) and its ports.
		engine::Json m_stereoOutputs = engine::Json::array();
		engine::Json m_mainMix;
		engine::Json m_mainMixPorts;
		// project.revision's project at the UI's start, and after setStereoOutput's project.new
		engine::Json m_startProject;
		std::shared_ptr<std::vector<uint64_t>> m_outputShows; // while the Output Level meter shows the main mix
		std::optional<Subscription> m_outputLevel;
		engine::Json m_hub = engine::Json::object(); // the hub.* settings, by key, as the start screen last read them
		std::filesystem::path m_newProjectFolder;    // the folder a project without a file was made in
		std::function<void(const std::filesystem::path&)> m_reveal; // revealWith
		std::function<void(Window&)> m_openProjectSetup;            // setProjectSetupOpener

		// A failed auto save's error that modal dialogs keep away, and those dialogs, which ProcessEvent hears close.
		std::optional<WaitingError> m_waitingError;
		std::vector<Rml::ObserverPtr<Rml::Element>> m_keptAwayBy;
		// recordingProblem's messages, a line each, until the user closed them; the dialog that shows them, and what
		// waits for that.
		std::string m_recordingProblems;
		Rml::ObserverPtr<Rml::Element> m_recordingNotice;
		std::vector<std::function<void()>> m_afterRecordingNotice;
		uint64_t m_autoSaveWorked = 0; // how often autoSaveWorks ran, so that openError knows an error is out of date
		// How many failed auto saves had an error to show, so that openError knows a newer one came (#859).
		uint64_t m_autoSaveFailures = 0;
	};
}
