// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Extensions of audio clips (#185, docs/features/extensions.md, reference manual pp. 703-709): a plugin with random
// access to audio (plugin::RandomAccess, ARA 2) edits a clip's audio in its own editor. The extension is the last
// process of the clip's offline processing, whose settings hold the plugin and its edits, so its result is a rendered
// file as well.
#include "engine/document/document.h"
#include "engine/plugins/slotinstances.h"
#include "engine/schema.h"
#include "plugin/extensions.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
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

	// The extensions whose editor is open, by clip. Each has a plugin instance of its own, apart from the rendering
	// ones, that lives while its editor is open: what the user edits there is saved into the clip's extension and
	// rendered, one edit after the other. Command thread, but for what the jobs call.
	class ExtensionEditors
	{
	public:
		ExtensionEditors(ProjectModel& model, Engine& engine);
		~ExtensionEditors();
		ExtensionEditors(const ExtensionEditors&) = delete;
		ExtensionEditors& operator=(const ExtensionEditors&) = delete;
		ExtensionEditors(ExtensionEditors&&) = delete;
		ExtensionEditors& operator=(ExtensionEditors&&) = delete;

		// Opens the editor of the clip's extension, or finds it open. The generation tells its plugin instance from
		// those of the clip's editors before and after it (has, finish).
		// With an area of the desktop, a new editor is docked over it if its host process can.
		plugins::SlotInstances::PendingEditor open(
			const Clip& clip, ObjectId event, double scale, const std::optional<plugin::EditorArea>& area);
		// Docks the clip's open editor over the area, or without one makes it a window of its own.
		void place(ObjectId clip, const std::optional<plugin::EditorArea>& area);
		// Another UI scale for the open editors of a plugin.
		void setScale(const std::string& plugin, double scale);
		// Whether that instance is still the clip's.
		bool has(ObjectId clip, uint64_t instance) const;
		// Why the clip's plugin couldn't be made, or an empty string.
		std::string problem(ObjectId clip) const;
		// Ends the clip's instance, after a last look for edits unless `discard`.
		void close(ObjectId clip, bool discard);
		// The edits that the plugins reported since: each starts a job.
		void update();
		// Announces the editors that closed since, also those whose plugin failed or whose extension is gone, and the
		// presses in editors. The
		// engine calls it after every command, so that none is mistaken for the clip's next editor.
		void announceClosed(CommandContext& context);
		// An edit's job for that instance is done.
		void finish(ObjectId clip, uint64_t instance);
		// The project changed: extensions that are gone close, and those that an undo or redo gave other edits get
		// them.
		void sync(const Project& project, uint64_t opened);

	private:
		struct Session;
		struct Inputs;

		void save(Session& session);
		void updateInstances();

		ProjectModel& m_model;
		Engine& m_engine;
		std::shared_ptr<Inputs> m_inputs;
		std::shared_ptr<std::atomic<bool>> m_posted = std::make_shared<std::atomic<bool>>(false);
		std::map<ObjectId, std::shared_ptr<Session>> m_sessions;
		uint64_t m_opened = 0; // the project they belong to
		uint64_t m_generation = 0;
		std::unique_ptr<plugins::SlotInstances> m_instances; // last: its plugins use the inputs
	};

	// extension.set, extension.remove, extension.openEditor, extension.closeEditor and what their jobs end with.
	void registerExtensionCommands(ProjectModel& model, Engine& engine);
}
