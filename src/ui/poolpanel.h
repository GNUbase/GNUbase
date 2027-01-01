// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	// The pool (#93, docs/features/pool.md): a toolbar, a message line, the info line and a tree of the pool's folders
	// and clips from pool.get, with the columns Media, Used, Status, Key, Info and Path. The toolbar's View/Attributes
	// menu shows and hides the columns but Media (the user setting ui.poolColumns; the Key column only once its Root
	// Key turns it on, reference manual p. 417). The names of folders and clips are fields that rename them
	// (poolFolder.set, clip.set) with Enter or when they lose the focus; clips dragged onto a folder's row move there.
	// The toolbar's Import and Find Missing Files run the UI commands pool.import and pool.findMissing through run,
	// which own the file dialogs; its other buttons send engine commands. The Audition button and Space, while
	// transport.playbackToggleLocalPreview is on, play the selected clip through audition.start and audition.stop,
	// following audition.changed. It follows history.changed and project.saved, whichever client changed the pool, but
	// reads the pool only while shown says it shows: the app calls update in every step, which reads it once it shows
	// again. Its dialogs' text comes from the string table. Use it on the UI thread; the binding and the strings must
	// outlive it.
	class PoolPanel final : private Rml::EventListener
	{
	public:
		using Run = std::function<void(const std::string& command)>;

		PoolPanel(EngineBinding& binding, const StringTable& strings, Rml::Element& element, Run run,
			std::function<bool()> shown);
		~PoolPanel() override;
		PoolPanel(const PoolPanel&) = delete;
		PoolPanel& operator=(const PoolPanel&) = delete;
		PoolPanel(PoolPanel&&) = delete;
		PoolPanel& operator=(PoolPanel&&) = delete;

		// Reads the pool if it changed while the panel didn't show and it shows now.
		void update();
		// Selected clip ids for the audio functions, excluding folder rows.
		std::string analysisClips() const;
		// The selected clip ids, in the order the rows show them, excluding folders.
		std::vector<uint64_t> selectedClips() const;
		// Delete in the pool (edit.delete, #2885, #2890, reference manual pp. 746-747): remove-clips.rml asks whether
		// the selected clips go from the pool, with their media files unless other clips use them (pool.remove), or
		// into the Trash folder (pool.trash); events that play them go with them. Folders, and unused clips that are in
		// the Trash already, go without a question. canRemove: whether a clip or a folder but the Audio and the Trash
		// folder is selected.
		bool canRemove() const;
		void removeSelected();
		// Clips dragged out of the panel, with the release in the panel window's pixels and whether Shift is held
		// (#2721, reference manual pp. 745-746); the app drops them into the project window.
		void onClipDrop(std::function<void(const std::vector<uint64_t>&, float, float, bool)> drop)
		{
			m_clipDrop = std::move(drop);
		}
		// Whether clips are being dragged.
		bool draggingClips() const { return !m_draggedClips.empty(); }
		// A double click on a clip's row outside its fields (#2888): open opens the clip in the sample editor, or
		// returns false if no event plays it, which the message line then says.
		void onClipOpen(std::function<bool(uint64_t)> open) { m_clipOpen = std::move(open); }
		// Selects the clips and shows them, their folders unfolded (Audio > Find Selected in Pool, #2888, reference
		// manual p. 748), once the panel shows.
		void reveal(std::vector<uint64_t> clips);

		// Shows in the message line (#pool-message, with the class error for a failure) what a pool command did:
		// pool.removeUnused, media.removeMissing, media.conform or media.prepareArchive, wherever in the UI it was
		// sent, or media.cleanup, which the panel sends itself. media.conform and media.prepareArchive start jobs: the
		// line follows the job's progress and shows its result once it is done. While one runs, the line's row
		// (.pool-status) has the class running, which shows Stop (#pool-stop), and Stop cancels it (reference manual p.
		// 751).
		void report(const std::string& command, const engine::Result& result);

		// Shows text in the message line, a failure with the class error.
		void showMessage(const std::string& text, bool error);

		// Media > Prepare Archive (pool.prepareArchive): asks in the panel's window before media.prepareArchive copies
		// files from outside the project folder into it (prepare-archive.rml, reference manual p. 135), and sends it
		// at once if there are none, or if the project has no file, which the engine refuses.
		void prepareArchive();

		// Media > Clean Up Media Folders (pool.cleanup, #1827): lists the files media.cleanup finds unused in
		// cleanup.rml, which asks before media.cleanup removes them from the disk, or says there are none.
		void cleanup();

		// Media > Remove Unused Media (pool.removeUnusedMedia, #2890, reference manual p. 747): asks as Delete does
		// whether the clips that nothing uses go from the pool (pool.removeUnused) or into the Trash.
		void removeUnused();

		// Media > Empty Trash (pool.emptyTrash, #2890, reference manual p. 747): lists the files media.emptyTrash would
		// delete in empty-trash.rml, which asks before it does, or says that there is nothing to delete.
		void emptyTrash();

	private:
		void ProcessEvent(Rml::Event& event) override;
		void poolChanged();
		void request();
		void show(const engine::Json& pool);
		void rename(Rml::Element& field);
		// The Key column's change of a clip's row: clip.set rootKey, unless the clip shows that key.
		void setKey(const std::string& row, const std::string& key);
		// Gives a clip's Key list all its choices, when it gets the focus.
		void fillKey(Rml::Element& list);
		void toggleAudition();
		void showAudition();
		// Shows the columns the user setting ui.poolColumns shows (the root's state classes hide-used and so on) and
		// checks their items in the View/Attributes menu.
		void showColumns(const engine::Json& columns);
		// The View/Attributes menu's item of a column turned it on or off: ui.poolColumns.
		void setColumn(const std::string& column, bool shown);
		void drop(const std::string& folder);
		// Removes clips and folders from the pool, or with toTrash only into the Trash, after asking where needed.
		void remove(const std::set<uint64_t>& clips, const std::set<uint64_t>& folders, bool toTrash);
		// Selects and shows m_reveal's clips in the rows shown.
		void showRevealed();
		void addFolder();
		// Sends a command of the panel's own; a failure shows in the message line as the action's.
		// action is the id of the message that says what the command does, for when it fails.
		void send(const char* actionId, const std::string& command, const engine::Json& parameters);
		// Opens prepare-archive.rml, which asks whether to copy the external files that are there, as many as
		// external, and says how many others are missing.
		void askPrepareArchive(int external, int missing);
		// Opens the dialog file from the folder of the panel's document, modal, in the panel's window; proceed runs
		// with its result if it closes with another one than cancel. Null if it is asking already or the dialog can't
		// open.
		Rml::ElementDocument* ask(const char* file, std::function<void(const std::string& result)> proceed);
		// A job of a pool command ended (job.finished, or job.get for one that ended before report heard of it).
		void jobEnded(const engine::Json& job);
		// Cancels the jobs of pool commands that run.
		void stop();
		// Marks the message line's row running while a job of a pool command runs.
		void showRunning();
		std::vector<std::string> selection() const;

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Run m_run;
		std::function<bool()> m_shown;
		Rml::ObserverPtr<Rml::Element> m_root;
		const std::string m_closeEvent;
		const std::string m_treeEvent;
		Rml::ObserverPtr<Rml::Element> m_view;           // the <listview>
		Rml::ObserverPtr<Rml::Element> m_attributes;     // the View/Attributes menu, in the document's body
		engine::Json m_columns = engine::Json::object(); // which columns show, every one of ui.poolColumns
		engine::Json m_pool = engine::Json::object();
		bool m_stale = true;                  // the pool changed since it was last read
		std::vector<std::string> m_values;    // the rows' values as shown
		std::set<std::string> m_collapsed;    // folders the user closed
		std::vector<std::string> m_dragged;   // clips a mouse button went down on, until it goes up
		std::vector<uint64_t> m_draggedClips; // clip ids of a drag out of the panel, until it ends
		bool m_localPreview = true;           // transport.playbackToggleLocalPreview
		uint64_t m_auditionClip = 0;          // the clip auditioning while m_auditioning
		bool m_auditioning = false;
		std::function<void(const std::vector<uint64_t>&, float, float, bool)> m_clipDrop;
		std::function<bool(uint64_t)> m_clipOpen;                     // onClipOpen
		std::vector<uint64_t> m_reveal;                               // clips to select once the pool is read again
		Rml::ObserverPtr<Rml::Element> m_pressed;                     // what it went down on
		Rml::ObserverPtr<Rml::Element> m_question;                    // the dialog of ask while it asks
		std::function<void(const std::string&)> m_proceed;            // what its answer does
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
		std::map<uint64_t, std::string> m_jobs; // the running jobs of pool commands it reports, with their commands
		LevelSteps m_levelSteps;                // whether a step changed only channels' levels (#1881)
		Subscription m_changed;
		Subscription m_channelChanged;
		Subscription m_saved;
		Subscription m_reset; // project.reset
		Subscription m_settings;
		Subscription m_audition;
		Subscription m_jobProgress;
		Subscription m_jobFinished;
	};
}
