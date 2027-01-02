// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Extensions of audio clips (#185, docs/features/extensions.md, reference manual pp. 703-709): a plugin with random
// access to audio (plugin::RandomAccess, ARA 2) edits a clip's audio in its own editor. The extension is the last
// process of the clip's offline processing, whose settings hold the plugin and its edits, so its result is a rendered
// file as well.
#include "engine/audio/extensionpreview.h"
#include "engine/document/document.h"
#include "engine/plugins/slotinstances.h"
#include "engine/schema.h"
#include "plugin/extensions.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	class CommandContext;
	class Engine;
	class ProjectModel;

	// The type of the offline process that is an extension; its settings are {plugin, name, state (base64)}.
	inline constexpr const char* g_extensionProcess = "extension";

	// The clip's extension, or none.
	const OfflineProcess* extensionOf(const Clip& clip);

	// The known plugin with this id as plugins.get has it; throws CommandError if it can't be an extension.
	Json extensionPlugin(Engine& engine, const std::string& id);

	// ---- Extensions of audio tracks (trackextensions.cpp, reference manual pp. 706-707) ----

	// Whether the event has its track's extension: it isn't in an audio part, and the track has one.
	bool hasTrackExtension(const Project& project, const AudioEvent& event);
	// Throws CommandError if the clip's extension is that of a track that plays it, which changes for the whole track
	// only; with an event given, only that one counts.
	void requireOwnExtension(const Project& project, const Clip& clip, ObjectId only);
	// After an edit: gives the clips of events that came to a track with an extension that extension, without edits. A
	// clip that others play too gets a new version. An event's own other extension stays.
	void extendTrackClips(Project& project, CommandContext& context);
	// extension.setTrack, extension.makeTrackPermanent and what the job ends with.
	void registerTrackExtensionCommands(ProjectModel& model, Engine& engine);

	// Extension settings with everything filled in; throws CommandError if they are none.
	Json normalizedExtensionSettings(const Json& given);

	// [job thread] Plays what the extension with these settings makes of the input's audio, all of it, to write
	// (interleaved frames in the input's channels, their count). The plugin runs offline in its host process and gets
	// musical, when given. Returns the plugin's edits, for settings without a state. Throws if the plugin is missing,
	// refuses the audio or fails.
	std::vector<uint8_t> playExtension(Engine& engine, const Json& settings, const MediaFile& input,
		const std::function<void(const float* frames, size_t count)>& write,
		const plugin::MusicalContent* musical = nullptr);

	// The project time in seconds where the clip's first frame plays: the start of the event the editor is for, or of
	// the first event that plays the clip, less the event's offset into the clip. 0 without an event.
	double clipStartSeconds(const Project& project, ObjectId clip, ObjectId event);
	// The project's musical context in project time, with startSeconds in the clip's place.
	plugin::MusicalContent musicalContentOf(const Project& project, double startSeconds);

	// The open extension editors. Each has a plugin instance of its own, apart from the rendering ones, that lives
	// while its editor is open and has the audio of one clip or of several, which the plugin edits together: what the
	// user edits there is saved into the clips' extensions and rendered, one edit after the other. Command thread, but
	// for what the jobs call.
	class ExtensionEditors
	{
	public:
		// A clip to edit, and the audio event that tells its place in the project, or 0 for the first one that plays
		// it.
		struct Audio
		{
			ObjectId clip = 0;
			ObjectId event = 0;
		};
		// The session tells the editor from those of the clips before and after it; clip is the editor's first one.
		struct Opening
		{
			uint64_t session = 0;
			ObjectId clip = 0;
			std::future<plugins::SlotInstances::EditorResult> result;
		};

		ExtensionEditors(ProjectModel& model, Engine& engine);
		~ExtensionEditors();
		ExtensionEditors(const ExtensionEditors&) = delete;
		ExtensionEditors& operator=(const ExtensionEditors&) = delete;
		ExtensionEditors(ExtensionEditors&&) = delete;
		ExtensionEditors& operator=(ExtensionEditors&&) = delete;

		// What runs the editors' plugins on the audio thread, for the audio engine.
		std::shared_ptr<ExtensionPreview> preview() const { return m_preview; }

		// Opens an editor of the clips, which have the same extension, or finds the one of just these clips open. Other
		// editors that have one of them close. With an area of the desktop, a new editor is docked over it if its host
		// process can.
		Opening open(const std::vector<Audio>& audio, double scale, const std::optional<plugin::EditorArea>& area);
		// Docks the clip's open editor over the area, or without one makes it a window of its own.
		void place(ObjectId clip, const std::optional<plugin::EditorArea>& area);
		// Another UI scale for the open editors of a plugin.
		void setScale(const std::string& plugin, double scale);
		// Closes the clip's editor, after a last look for edits.
		void close(ObjectId clip);
		// Whether that editor is still there.
		bool has(uint64_t session) const { return m_sessions.count(session) != 0; }
		// Why its plugin couldn't be made, or an empty string.
		std::string problem(uint64_t session) const;
		// Ends it, after a last look for edits unless `discard`.
		void end(uint64_t session, bool discard);
		// The edits that the plugins reported since: each starts a job.
		void update();
		// Announces the editors that closed since, also those whose plugin failed or whose extension is gone, and the
		// presses in editors. The
		// engine calls it after every command, so that none is mistaken for the clip's next editor.
		void announceClosed(CommandContext& context);
		// An edit's job of that editor is done.
		void finish(uint64_t session);
		// The project changed: editors whose extension is gone for one of their clips close, and those that an undo or
		// redo gave other edits get them.
		void sync(const Project& project, uint64_t opened);

	private:
		struct Session;
		struct Inputs;

		std::shared_ptr<Session> make(const std::vector<Audio>& audio);
		// The clip's editor, unless it closes.
		std::shared_ptr<Session> sessionOf(ObjectId clip) const;
		// Gives its plugin the project's musical context with the clips' places, if it changed.
		void follow(Session& session);
		void save(Session& session);
		// The same, and ends one that closes and has nothing to save.
		void saveLast(uint64_t session);
		// Gives its plugin the edits (base64) that some of its clips have now.
		void restore(Session& session, std::vector<std::optional<std::string>> states);
		void updateInstances();

		ProjectModel& m_model;
		Engine& m_engine;
		std::shared_ptr<Inputs> m_inputs;
		std::shared_ptr<std::atomic<bool>> m_posted = std::make_shared<std::atomic<bool>>(false);
		std::map<uint64_t, std::shared_ptr<Session>> m_sessions; // by the id of their plugin's slot, which counts up
		std::map<uint64_t, std::vector<ObjectId>> m_editorClips; // of each session whose editor isn't closed yet
		uint64_t m_lastSession = 0;
		uint64_t m_opened = 0; // the project they belong to
		uint64_t m_generation = 0;
		std::pair<double, uint32_t> m_format; // the device's that the plugins are active for
		std::shared_ptr<ExtensionPreview> m_preview;
		std::unique_ptr<plugins::SlotInstances> m_instances; // last: its plugins use the inputs
	};

	// extension.set, extension.remove, extension.openEditor, extension.closeEditor and what their jobs end with.
	void registerExtensionCommands(ProjectModel& model, Engine& engine);
}
