// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/preview.h"
#include "engine/automationstamp.h"
#include "engine/controllerautomation.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/document.h"
#include "engine/document/history.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "platform/audio/device.h"
#include "platform/files.h"
#include "platform/rt/snapshotpublisher.h"
#include "plugin/extensions.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace settings
	{
		class Store;
	}

	// The automation settings that are the user's, not the project's (automation.get and automation.set): they stay
	// when a new project starts and are not saved with it. virginTerritory and the automation panel's Settings page
	// (Project::automationSettings) are the project's. The write mode and fill options are the Operations page's (#122,
	// reference manual pp. 884-891).
	struct AutomationUserSettings
	{
		bool followsEvents = false;                                 // automation follows moved events and parts
		AutomationWriteMode writeMode = AutomationWriteMode::Latch; // the global write mode (#122)
		// Trim mode: write passes on volume lanes trim the curve (#122, reference manual p. 888).
		bool trim = false;
		bool fillToPunch = false; // the fill options (#122)
		bool fillToStart = false;
		bool fillToEnd = false;
		bool fillLoop = false;
		bool fillGaps = false;
		// Which of them are on for the next pass only (one shot, pp. 891-892): off once that pass ends.
		bool fillToPunchOnce = false;
		bool fillToStartOnce = false;
		bool fillToEndOnce = false;
		bool fillLoopOnce = false;
		bool fillGapsOnce = false;
	};

	// The fill options by the names automation.set takes, with their one-shot flags.
	struct FillSetting
	{
		const char* name;
		const char* onceName;
		bool AutomationUserSettings::* on;
		bool AutomationUserSettings::* once;
	};
	inline constexpr std::array<FillSetting, 5> g_fillSettings = {{
		{"fillToPunch", "fillToPunchOnce", &AutomationUserSettings::fillToPunch,
			&AutomationUserSettings::fillToPunchOnce},
		{"fillToStart", "fillToStartOnce", &AutomationUserSettings::fillToStart,
			&AutomationUserSettings::fillToStartOnce},
		{"fillToEnd", "fillToEndOnce", &AutomationUserSettings::fillToEnd, &AutomationUserSettings::fillToEndOnce},
		{"fillLoop", "fillLoopOnce", &AutomationUserSettings::fillLoop, &AutomationUserSettings::fillLoopOnce},
		{"fillGaps", "fillGapsOnce", &AutomationUserSettings::fillGaps, &AutomationUserSettings::fillGapsOnce},
	}};

	inline const char* automationWriteModeName(AutomationWriteMode mode)
	{
		switch (mode)
		{
		case AutomationWriteMode::Touch:
			return "touch";
		case AutomationWriteMode::Crossover:
			return "crossover";
		case AutomationWriteMode::Latch:
			return "latch";
		}
		return "latch";
	}

	inline AutomationWriteMode automationWriteModeFromName(const std::string& name)
	{
		if (name == "touch")
			return AutomationWriteMode::Touch;
		if (name == "crossover")
			return AutomationWriteMode::Crossover;
		return AutomationWriteMode::Latch;
	}

	// A parameter as a remote control's display and controls show it (ProjectModel::controlledParameters).
	struct ControlledParameter
	{
		AutomationTarget target;
		std::string name;
		std::string unit;
		double minimum = 0.0;
		double maximum = 1.0;
		double value = 0.0;  // what the automation plays, else the static value
		bool played = false; // value is what the automation plays
	};

	// How many parameters automation.touched lists at most.
	inline constexpr size_t g_maxTouchedParameters = 16;

	// A controller event from controller.add or controller.set, checked against its type: what the type uses must be
	// there and valid, the rest is left zero (controllerFromJson). Its id is left to the caller. Throws CommandError
	// with messages that start with name, e.g. "controllers[0]".
	Controller controllerFrom(const Json& item, const std::string& name);

	// A note's muted attributes from note.add or note.set (#1684): item's mutedArticulations, else those of the note's
	// that it still has, as a loaded project's (#1762); only its own attributes, each once. Throws CommandError with
	// messages that start with name.
	std::vector<std::string> mutedArticulationsFrom(const Json& item, const Note& note, const std::string& name);

	// Automation follows events (projectmodel.cpp): moves the automation of a track from where an event or part was
	// (from to end) to where it is now (to), if automation follows events.
	void followAutomation(Project& project, ObjectId track, const time::Position& from, const time::Position& end,
		const time::Position& to, CommandContext& context);

	// Whether an automation lane has a step curve (reference manual p. 870): mute and the stepped parameters of
	// instruments, plugins and the channel strip, whose points are steps with whole values (projectmodel.cpp).
	bool hasStepCurve(const Project& project, const AutomationLane& lane);

	// The schema of an automation target as automationLane.add and automation.paste's targets take it
	// (projectmodel.cpp).
	Json automationTargetSchema();

	// The files that the project files refer to without embedding them, of those that are there (pool.cpp). Throws
	// CommandError if one can't be read.
	std::set<files::FileIdentity> filesReferredBy(const std::vector<std::filesystem::path>& projectFiles);

	// The project files in folder and the auto saves in its Auto Saves, which may refer to the media there (pool.cpp).
	std::vector<std::filesystem::path> projectFilesIn(const std::filesystem::path& folder);

	// After media files were pointed at shorter files (pool.cpp): trims the fades of their clips and the audio events
	// that play them, in every track version, to their new lengths, which must be positive (media.relink, #506).
	void trimUsesToMedia(Project& project, CommandContext& context, const std::set<ObjectId>& media);

	// Processed clips render from their source media file, so after a relink its length and sample rate must still
	// match the rendered file the clip plays (pool.cpp).
	void requireProcessedSourcesMatch(const Project& project);

	// Changes the project's sample rate (projectmodel.cpp). Linear positions are in samples, so they are rescaled to
	// keep their time, bounded to plus or minus time::g_maxPosition. Without context no events are emitted, for
	// repairing a loaded project. The old rate must be finite and positive.
	void changeSampleRate(Project& project, double sampleRate, CommandContext* context = nullptr);
	inline void changeSampleRate(Project& project, double sampleRate, CommandContext& context)
	{
		changeSampleRate(project, sampleRate, &context);
	}

	// Changes a track's time base (projectmodel.cpp): its events, parts, markers, automation points and other
	// versions' events and parts keep their place in the new one.
	void rebaseTrack(Project& project, Track& track, time::TimeBase base, CommandContext& context);

	// The color a track added at index among parent's tracks (0: the top level) gets without a color of its own
	// (docs/features/colors.md): its folder's with the user setting editing.applyFolderColor, else the one
	// editing.autoTrackColor chooses. Every way to add a track gives it this color.
	std::string newTrackColor(const Project& project, ObjectId parent, size_t index, CommandContext& context);

	// The project's tempo as project.get and the tempo.changed event report it (tempo.cpp): the tempo it plays, whether
	// the tempo track is active, the tempo track's events and the fixed tempo.
	Json tempoJson(const Project& project);

	// The project's time signature events as project.get and the signature.changed event report them (signature.cpp).
	Json signaturesJson(const Project& project);

	// After the tempo or the tempo mode changed from before (tempo.cpp): keeps the notes and controllers of MIDI parts
	// on linear tracks at their time, lengthens cycle markers that got shorter than a sample and announces
	// tempo.changed.
	void tempoChanged(Project& project, const time::TempoMap& before, CommandContext& context);

	// What syncSharedParts needs of the parts before a command (eventedits.cpp): copies of the shared ones only, and
	// of the shared audio parts' events. It compares a part with its earlier self only if that was in the same group,
	// so a part that isn't shared yet needn't be copied: one that becomes shared in the command gives no edit to its
	// new group either way.
	struct SharedParts
	{
		std::map<ObjectId, MidiPart> midiParts;
		std::map<ObjectId, AudioPart> audioParts;
		std::map<ObjectId, AudioEvent> audioEvents;
	};

	SharedParts sharedPartsOf(const Project& project);

	// After a command, and after each command of a transaction (eventedits.cpp): the first shared copy of a part whose
	// contents changed since before gives them to its other copies, a MIDI part its notes and controllers, an audio
	// part copies of its events, and a copy without others is no longer shared.
	void syncSharedParts(const SharedParts& before, Project& project, CommandContext& context);

	// Removes audio events and parts, as event.remove does, for a command that puts others in their place
	// (eventedits.cpp): unlike a nested event.remove, it leaves the shared copies of the part they are in to the sync
	// after that command.
	void removeEvents(Project& project, const std::vector<ObjectId>& events, CommandContext& context);

	// After a rewrite of every position, such as a new time base or sample rate, which rounds each one by itself
	// (eventedits.cpp): the shared audio copies an inactive version of the track holds become alike again, as
	// syncSharedParts makes those that play, each copy's events where the first copy's are from its start (#2148).
	void syncStashedSharedParts(Track& track);

	// What range.copy and range.cut keep for range.paste (eventedits.cpp): the events, parts and automation of a
	// selection range, cut at its edges, or the events and parts they name whole, where they were. Not part of the
	// project or of undo.
	struct RangeClipboard
	{
		time::Samples start = 0; // the range, in project samples and in ticks
		time::Samples end = 0;
		time::Ticks startTicks = 0;
		time::Ticks endTicks = 0;
		double sampleRate = 0.0;             // the project's when it was copied, which its samples count in
		time::Samples cursor = 0;            // the project cursor when it was copied, for range.paste relative
		std::vector<ObjectId> tracks;        // the tracks it was copied from, from top to bottom
		std::vector<ObjectId> busses;        // the busses whose automation it was copied from (#2761)
		bool events = false;                 // copied as events (range.copy with events), not as a range
		std::vector<AudioEvent> audioEvents; // with those of the audio parts
		std::vector<AudioPart> audioParts;
		std::vector<MidiPart> midiParts;
		std::vector<VideoEvent> videoEvents;    // on video tracks (#198)
		std::vector<AutomationLane> automation; // the points in the range, with the curve's values at its edges
		// Each copied track's lane, counted from the first of the copied lanes, and its place in it, 0 for the lane's
		// own track and from 1 the tracks of a folded folder's lane (#1978).
		std::vector<std::pair<size_t, size_t>> lanes;
	};

	// What the controller lane context menu's Cut and Copy keep for controller.paste, and what range.copy and
	// range.cut keep of the notes they copy, so that pasting on a lane can make modulation of them
	// (controllerlanes.cpp, eventedits.cpp, reference manual pp. 1160, 1180): whichever was copied last. Not part of
	// the project or of undo.
	struct LaneClipboard
	{
		// The events cut or copied on a lane, of every part they came from, with their positions in project
		// ticks as they were when copied, so that a paste doesn't depend on the source part still existing or
		// staying where it was.
		std::vector<Controller> controllers;
		// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
		std::vector<MidiPart> midiParts; // the notes an editor copied, as the range clipboard holds them whole
	};

	// What automation.copy keeps for automation.paste (eventedits.cpp, reference manual pp. 878-879): the automation
	// of lanes in a range as range.copy keeps it, with what finds a lane's parameter on other tracks. Not part of the
	// project or of undo.
	struct AutomationClipboard
	{
		// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
		struct Lane
		{
			AutomationLane lane;
			size_t slot = 0;       // a plugin's lane: the slot's place in its channel
			std::string processor; // a plugin's lane: the plugin; an instrument's: the instrument
		};

		time::Samples start = 0; // the range's start, in project samples and in ticks
		time::Ticks startTicks = 0;
		double sampleRate = 0.0;      // the project's when it was copied, which its samples count in
		std::vector<ObjectId> tracks; // from top to bottom: the given tracks, or else those of the copied lanes
		std::vector<Lane> lanes;      // in the order of their tracks
	};

	// What automationPoint.copy and automationPoint.cut keep for automationPoint.paste (#2876, projectmodel.cpp): the
	// points of lanes, or of their trim curves, as they are, in their lanes' time bases. Not part of the project or of
	// undo.
	struct AutomationPointClipboard
	{
		struct Lane
		{
			ObjectId owner = 0; // the track or bus
			AutomationTarget target;
			bool trim = false;    // the points are the trim curve's
			bool stepped = false; // or those of a step curve
			double minimum = 0.0; // the values they could have
			double maximum = 1.0;
			std::vector<AutomationPoint> points; // as the curve plays them, at least one
		};

		time::Samples start = 0; // the earliest point, in project samples and in ticks
		time::Ticks startTicks = 0;
		double sampleRate = 0.0; // the project's when they were copied, which their samples count in
		std::vector<Lane> lanes;
	};

	// The project document, its commands, its undo history and its render snapshots. The commands run on the engine's
	// command thread, the only thread that touches the document; every command that changes it records an undo step
	// and publishes a new render snapshot for the audio thread.
	class ExtensionEditors;
	class Jobs;
	struct ChordPadRemote; // chordpads.cpp: what the remote's input and chordPads.listen keep

	// The target of a channel's parameter that a command names, as parameter.list has it. Throws a CommandError for one
	// the channel doesn't have.
	AutomationTarget channelTarget(const Project& project, const Channel& channel, const Json& json);

	// For the descriptions of the remote controls' input commands (ProjectModel::remoteMovement).
	constexpr const char* g_remoteMovementText =
		"One movement is one undo step, also of several controls at once and of the track and global quick controls' "
		"and the generic remote's inputs together: a call joins the last call's step unless something else changed "
		"the project since or its time, when its messages came in, in ms on any steady clock (left out, now), is more "
		"than 500 ms later.";

	// The pause that ends a movement of the remote controls (ProjectModel::remoteMovement), in ms.
	constexpr double g_remoteMovementPause = 500.0;

	class ProjectModel
	{
	public:
		using Handler = std::function<Json(Project& project, CommandContext& context)>;

		// The first project is a new empty one that gets the last used bus configuration
		// (audio.lastBusConfiguration), as project.new gives it (#2218); without one, the standard busses.
		explicit ProjectModel(const Json& lastBusConfiguration = Json::object());
		// Closes the project: deletes the freeze files of its unfreezes with deleteFiles (deleteUnfrozenFiles).
		~ProjectModel();

		// Backups run as jobs.
		void registerCommands(Engine& engine, Jobs& jobs);

		// Registers a command defined in another file, such as quantize.* (#132). A command that changes the project
		// is one undo step named action, like the commands here, and transactions can run it. merge, given, says which
		// step the change joins when a command like a plugin's gesture writes over several calls (#70).
		void addEdit(Engine& engine, CommandInfo info, std::string action, Handler handler,
			std::function<std::string(const Json& parameters)> merge = {});
		// Registers a command that manages the project or its history and records no undo step, such as the clipboards'
		// copies.
		static void addControl(Engine& engine, CommandInfo info, std::function<Json(CommandContext& context)> handler);
		// The merge key of the undo steps that the remote controls' input makes (#2936): the same for the calls of one
		// movement, a new one after a pause. joinsRunning keeps the movement that ran before, for a call that only
		// lets go of controls, which then joins the step of the drag that wrote them. Only on the command thread, for
		// each call that changed something or turned a control by less than a step.
		std::string remoteMovement(const Json& parameters, bool joinsRunning = false);
		// Runs a command registered with addEdit as part of the command running: on its project, with its events
		// going out with that command's and its changes in that command's undo step. Checks parameter and result
		// schemas and synchronizes shared parts before returning, so the next edit sees their current contents.
		Json runEdit(const std::string& command, Project& project, const Json& parameters, CommandContext& context);

		// The project, for commands defined in other files that read it. Only on the command thread.
		const Project& project() const { return m_project; }
		// Records the parameter a parameter.set call set, or a channel.set key that automates one, as the last
		// touched one and emits automation.touched with the whole list (the automation panel's Last Touched
		// Parameter, reference manual p. 894). Only on the command thread.
		void touchParameter(const Project& project, CommandContext& context);
		void touchParameter(const Project& project, ObjectId channel, const Json& target, CommandContext& context);
		// Records one without announcing: channel.set already announces channel.changed with its result, and the
		// views read the list anew with the project. Only on the command thread.
		void recordTouchedParameter(const Project& project, ObjectId channel, const Json& target);
		// {"touched": [...]}, the last touched parameters, most recent first, as automation.touched returns them.
		Json touchedParametersJson() const { return {{"touched", m_touchedParameters}}; }
		// Sets the history's maximum number of undo steps from the user setting editing.maxUndoSteps (reference manual
		// p. 112): trims the history, drops the files of unfreezes it drops, and with context emits history.changed.
		void setMaxUndoSteps(size_t maxSteps, CommandContext* context = nullptr);
		// Takes the user's own scales and the scales in use from the user setting midi.scales (midi::setUserScales,
		// reference manual p. 1332), chordtrack.cpp. With context, what plays and the chord track follow a change.
		void setScales(const Json& setting, CommandContext* context = nullptr);
		// Takes the user settings editing.automationFollowsEvents and editing.automationWriteMode, which automation.get
		// and automation.set carry too, none for one that stays; with context emits automation.changed if they changed.
		void setAutomationUserSettings(std::optional<bool> followsEvents, std::optional<AutomationWriteMode> writeMode,
			CommandContext* context = nullptr);
		// Sets Project::quantizePreset, for the quantize preset commands, which change presets, not the project's
		// content, so they aren't edits. The project file saves the name, though: a new one advances the revision, so
		// that the project counts as modified and is auto saved. Only on the command thread.
		void setQuantizePreset(std::string name)
		{
			if (name == m_project.quantizePreset)
				return;
			m_project.quantizePreset = std::move(name);
			publish();
		}
		// What Project::soloNotes is, from the editor views (editors.cpp) and the project now. Every render snapshot
		// takes it, so that a change of the project that hides selected notes (Show Drum Sounds in Use by Instrument)
		// stops soloing their sounds too.
		void setSoloNotesSource(std::function<std::vector<std::pair<ObjectId, ObjectId>>()> source)
		{
			m_soloNotesSource = std::move(source);
		}
		// The same for Project::soloParts, the editors' Solo Editor.
		void setSoloPartsSource(std::function<std::optional<std::vector<ObjectId>>()> source)
		{
			m_soloPartsSource = std::move(source);
		}
		// The same for Project::trackLoops, the editors' Independent Track Loop.
		void setTrackLoopsSource(std::function<std::vector<TrackLoop>()> source)
		{
			m_trackLoopsSource = std::move(source);
		}
		// The same for Project::recordParts, the editors' Record in Editor.
		void setRecordPartsSource(std::function<std::vector<ObjectId>()> source)
		{
			m_recordPartsSource = std::move(source);
		}
		// Project::cycle, from the transport: the project cycle's start and end, or none while it is off. A loop that
		// plays starts anew with it, so a render snapshot is published then. Only on the command thread.
		void setCycle(std::optional<std::pair<time::Samples, time::Samples>> cycle);
		// Runs after every change of the project: an edit, an undo or redo, another project opened. For view state kept
		// outside the project, such as the editor views (editors.cpp), to announce what the change did to it.
		void setChangeFollower(std::function<void(CommandContext& context)> follower)
		{
			m_changeFollower = std::move(follower);
		}
		// Whether the transport records: recording.followSelection waits for the recording's end.
		void setRecords(std::function<bool()> records) { m_records = std::move(records); }
		// Sets Project::soloNotes, Project::soloParts, Project::trackLoops and Project::recordParts from their sources,
		// for the editor views when they change: Solo Instrument, Solo Editor and Independent Track Loop change what
		// plays, and Record in Editor what records, not the project, so it publishes a render snapshot but leaves the
		// project as saved and auto saved as it was. Only on the command thread.
		void updateSoloNotes();
		// Sets Project::workspaces, for the workspace commands (#163), which aren't edits either: the project file
		// saves the project workspaces and the active one, so a change advances the revision as setQuantizePreset's
		// does. Only on the command thread.
		void setWorkspaces(ProjectWorkspaces workspaces);
		// Export configuration changes only the saved project revision, never the audio graph or musical undo.
		void setExportQueue(std::vector<std::string> entries)
		{
			if (entries == m_project.exportQueue)
				return;
			m_project.exportQueue = std::move(entries);
			++m_revision;
		}
		void setLastExport(std::string settings)
		{
			if (settings == m_project.lastExport)
				return;
			m_project.lastExport = std::move(settings);
			++m_revision;
		}
		// The project file it was last saved as or loaded from, absolute; empty for none. Only on the command thread.
		const std::string& file() const { return m_file; }
		// The project folder: that of the project's file, or for a project without a file the one project.new made it
		// in; empty for neither. The media folder Audio in it, empty without one. And where the project's new audio
		// files go: into the media folder, or without one the unsaved media folder, which may be empty too. Only on
		// the command thread.
		std::filesystem::path projectFolder() const;
		std::filesystem::path mediaFolder() const;
		std::filesystem::path writeFolder() const;
		// The folder of its own that recordings of the audio track go into (Track::recordFolder), or empty for
		// writeFolder: also if it isn't one on this system, as in a project from another one.
		std::filesystem::path recordFolder(const Track& track) const;
		// Announces project.titleChanged with the project's name, as project.location gives it, and whether it has
		// unsaved changes, if either changed since the last announcement: Engine calls it after every command (#2932).
		void announceTitle(CommandContext& context);
		// Identifies the open project: the revision at which it was loaded or started (project.revision's project).
		uint64_t openedRevision() const { return m_openedRevision; }
		// The open editors of clips' extensions (#185), once the commands are registered.
		ExtensionEditors& extensionEditors() { return *m_extensionEditors; }

		rt::SnapshotPublisher<RenderSnapshot>& snapshots() { return m_snapshots; }

		// What the plugin.* commands report as a slot's status: the audio engine's (AudioEngine::slotStatus).
		void setSlotStatus(std::function<std::string(ObjectId slot)> status) { m_slotStatus = std::move(status); }
		// The plugins that couldn't be loaded, for plugin.problems: AudioEngine::pluginProblems.
		void setPluginProblems(std::function<Json()> problems) { m_pluginProblems = std::move(problems); }
		// The plugin's own value texts (Params::paramValueToText and paramTextToValue), wired by Engine to
		// AudioEngine::slotParameterValueToText and slotParameterTextToValue. Optional for commands without a live
		// plugin: then the generic number texts are used.
		struct SlotParameterText
		{
			struct ValueText
			{
				std::optional<std::string> text;
				bool unanswered = false;
			};
			struct TextValue
			{
				std::optional<double> value;
				bool unanswered = false;
			};
			std::function<ValueText(ObjectId slot, uint32_t parameter, double value)> valueToText;
			std::function<TextValue(ObjectId slot, uint32_t parameter, const std::string& text)> textToValue;
		};
		void setSlotParameterText(SlotParameterText text) { m_slotParameterText = std::move(text); }
		const SlotParameterText& slotParameterText() const { return m_slotParameterText; }
		// The audio output ports of a slot's plugin, wired here (AudioEngine::slotOutputs); none while it isn't made.
		void setSlotOutputs(std::function<std::vector<plugin::AudioPortInfo>(ObjectId slot)> outputs)
		{
			m_slotOutputs = std::move(outputs);
		}
		void setSlotSideChainInputs(std::function<std::vector<plugin::AudioPortInfo>(ObjectId slot)> inputs)
		{
			m_slotSideChainInputs = std::move(inputs);
		}
		// The audio engine's remote control pages of a slot's plugin (RemoteControls::remoteControlsPages), wired here
		// (AudioEngine::slotRemoteControls). Optional for commands without a live plugin: a hosted instrument's global
		// quick controls then use its reported parameters.
		void setSlotRemoteControls(std::function<std::vector<plugin::RemoteControlsPage>(ObjectId slot)> pages)
		{
			m_slotRemoteControls = std::move(pages);
		}
		const std::function<std::vector<plugin::RemoteControlsPage>(ObjectId slot)>& slotRemoteControls() const
		{
			return m_slotRemoteControls;
		}
		// The key switches of the preset a slot's running plugin has loaded, none while it isn't this one, wired here
		// (AudioEngine::slotKeySwitches): Import Key Switches asks a hosted instrument for them. Only on the command
		// thread.
		void setSlotKeySwitches(
			std::function<std::vector<plugin::KeySwitch>(ObjectId slot, const std::string& plugin)> keySwitches)
		{
			m_slotKeySwitches = std::move(keySwitches);
		}
		const std::function<std::vector<plugin::KeySwitch>(ObjectId slot, const std::string& plugin)>&
		slotKeySwitches() const
		{
			return m_slotKeySwitches;
		}
		// The note expressions a slot's running plugin lists (AudioEngine::slotNoteExpressions), wired here:
		// plugin.noteExpressions asks a hosted instrument for them. Only on the command thread.
		void setSlotNoteExpressions(std::function<std::vector<plugin::NoteExpressionInfo>(
				ObjectId slot, const std::string& plugin, uint32_t port, uint32_t channel)>
				expressions)
		{
			m_slotNoteExpressions = std::move(expressions);
		}
		const std::function<std::vector<plugin::NoteExpressionInfo>(
			ObjectId slot, const std::string& plugin, uint32_t port, uint32_t channel)>&
		slotNoteExpressions() const
		{
			return m_slotNoteExpressions;
		}
		// A new track that plays a hosted instrument gets its default quick controls once the audio engine's plugin
		// reports its parameters (plugin.parameters): track.add marks it, plugin.parameters gives them and clears the
		// mark. Changing the track's quick controls cancels it. Only on the command thread.
		void markDefaultQuickControlsPending(ObjectId track);
		void cancelDefaultQuickControls(ObjectId track);
		// Engine wires the audio engine's queue of controller input here: the command thread drains it and writes the
		// controllers onto their automation tracks (automation.writeInput, reference manual pp. 1183-1185).
		void setControllerAutomationInput(std::function<std::vector<ControllerAutomationInput>()> take)
		{
			m_controllerAutomationInput = std::move(take);
		}
		// Engine wires the audio engine's queue of plugin parameter changes here: the command thread drains it before a
		// stop or jump punches the write passes out, so that changes playback made just before it join the pass that
		// command ends (#70). Each item is an automation.pluginChanges parameter object.
		void setPluginChangesInput(std::function<std::vector<Json>()> take) { m_pluginChangesInput = std::move(take); }
		// Announces automation.values if what the automation plays at the project cursor changed since the last
		// announcement (#2874): after edits and transport commands, and from automation.syncValues while the device
		// plays.
		void announceAutomationValues(CommandContext& context);
		// Any thread: whether a lane plays, so that the values are worth announcing while playback runs.
		bool playsAutomation() const { return m_playsAutomation; }
		bool waitsForFaderWrites() const { return m_waitsForFaderWrites; }
		void setFaderWritePosition(std::function<FaderWritePosition(ObjectId, const Json&)> position)
		{
			m_faderWritePosition = std::move(position);
		}
		// Engine wires the audio engine's MIDI remote control input here: the track quick controls' remote control
		// listens on the input port with this key (backend/in/id), or on none for "" (#195).
		void setQuickControlRemoteInput(std::function<void(const std::string&)> setter)
		{
			m_quickControlRemoteInput = std::move(setter);
			if (m_quickControlRemoteInput)
				m_quickControlRemoteInput(m_quickControlRemoteInputKey);
		}
		// The quickControl.* commands change the remote input port with this.
		void setQuickControlRemoteInputKey(const std::string& key)
		{
			m_quickControlRemoteInputKey = key;
			if (m_quickControlRemoteInput)
				m_quickControlRemoteInput(key);
		}
		// Engine wires the audio engine's MIDI remote control input here: the global (VST) quick controls' remote
		// control listens on the input port with this key (backend/in/id), or on none for "" (#195).
		void setQuickControlGlobalRemoteInput(std::function<void(const std::string&)> setter)
		{
			m_quickControlGlobalRemoteInput = std::move(setter);
			if (m_quickControlGlobalRemoteInput)
				m_quickControlGlobalRemoteInput(m_quickControlGlobalRemoteInputKey);
		}
		// The quickControl.* commands change the global remote input port with this.
		void setQuickControlGlobalRemoteInputKey(const std::string& key)
		{
			m_quickControlGlobalRemoteInputKey = key;
			if (m_quickControlGlobalRemoteInput)
				m_quickControlGlobalRemoteInput(key);
		}
		// Engine wires the audio engine's MIDI outputs here (AudioEngine::playMidiOutput), for the feedback of the
		// remote controls: plays a message on the output port with this key (backend/out/id) now.
		void setMidiOutput(std::function<bool(const std::string& key, const audio::MidiMessage& message)> play)
		{
			m_midiOutput = std::move(play);
		}
		// Engine wires the media library here: says whether a file's media library tag makes audio events from it start
		// with Global Transpose Independent (drums or effects, reference manual p. 421).
		void setMediaTagCheck(std::function<bool(const std::string& file)> tagged)
		{
			m_mediaTagCheck = std::move(tagged);
		}
		bool mediaTaggedDrumsOrEffects(const std::string& file) const
		{
			return m_mediaTagCheck && m_mediaTagCheck(file);
		}
		// False if no such port is present.
		bool playMidiOutput(const std::string& key, const audio::MidiMessage& message) const
		{
			return m_midiOutput && m_midiOutput(key, message);
		}
		// Feedback to the remote controls' devices (#194, #195), such as motor faders and LED rings: send runs after
		// every command that announced something, with that command's context, and sends what changed.
		void addRemoteFeedback(std::function<void(CommandContext& context)> send)
		{
			m_remoteFeedback.push_back(std::move(send));
		}
		void sendRemoteFeedback(CommandContext& context) const;
		// The track that the remote controls' functions of the focused track act on (genericRemote.focus), 0 for none.
		// It may be gone.
		void setRemoteFocus(ObjectId track) { m_remoteFocus = track; }
		ObjectId remoteFocus() const { return m_remoteFocus; }
		// What the automation plays of a channel's parameter, as automation.values last announced it, or nothing.
		std::optional<double> playedValue(ObjectId channel, const Json& target) const;
		// Where a channel parameter's control stands in its range, 0 to 1: what the automation plays, as
		// automation.values last announced it, else the static value. named is the parameter's target as
		// parameter.list names it; nothing for one the channel lacks, such as a MIDI channel's volume and pan.
		std::optional<double> controlPosition(const Channel& channel, const Json& named) const;
		// Every parameter of a channel, or of the plugins on a bus, that has a range, in parameter.list's order, with
		// the value its control shows, as controlPosition has it; none for an id that is neither.
		std::vector<ControlledParameter> controlledParameters(ObjectId id) const;
		// The value of one of them as parameter.get would display it; empty when it is gone.
		std::string controlText(ObjectId id, const ControlledParameter& control) const;
		// The same for a MIDI channel's volume and pan (MidiFader), as a share of 0 to 127: not a share of the volume
		// parameter's decibels, so only for a control that shows shares of any range. Nothing for other targets.
		std::optional<double> midiFaderPosition(const Channel& channel, const Json& named) const;

		// The project's preview (reference manual pp. 132-133): project.createPreview renders it through the audio
		// engine, offline, or in real time as a job's work where external hardware is on the way (AudioEngine::
		// previewWork, empty for none; waiting: the command thread runs it), project.save writes it into the project
		// file and project.playPreview plays one from a file without opening its project. The audio engine wires these.
		struct PreviewPlayback
		{
			std::function<void(std::vector<float> samples, int channels, double sampleRate, std::string file)> play;
			std::function<void()> stop;
			std::function<bool()> playing;
			std::function<std::string()> file;
		};
		// The audio engine's transport, as project files keep it (#2881): what a save writes, and what a project that
		// opens gives it.
		void setTransportState(
			std::function<TransportState()> current, std::function<void(const TransportState& state)> restore)
		{
			m_transportState = std::move(current);
			m_restoreTransport = std::move(restore);
		}
		void setPreviewRenderer(std::function<PreviewAudio(double seconds, std::optional<time::Samples> start)> render,
			std::function<Jobs::Work(double seconds, std::optional<time::Samples> start, bool waiting)> work)
		{
			m_renderPreview = std::move(render);
			m_previewWork = std::move(work);
		}
		void setPreviewPlayback(PreviewPlayback playback) { m_previewPlayback = std::move(playback); }
		// What the channel.latency command reports for a slot's plugin: its latency in samples and what latency
		// constraining does with it, the audio engine's (AudioEngine::slotLatency).
		void setSlotLatency(std::function<Json(ObjectId slot)> latency) { m_slotLatency = std::move(latency); }
		const std::function<Json(ObjectId slot)>& slotLatency() const { return m_slotLatency; }
		// The audio engine's plugin preset operations, wired here (AudioEngine::pluginPresets and the slot instance
		// jobs). The engine always wires them; each runs on the command thread.
		struct SlotPresets
		{
			struct List
			{
				std::vector<plugin::PresetInfo> presets;
				bool pending = false;
			};
			std::function<List(const std::string& plugin)> list;
			std::function<plugins::SlotInstances::PendingLoad(
				ObjectId slot, std::function<bool(plugins::PluginSlot&)> action)>
				load;
			std::function<plugins::SlotInstances::PendingSave(
				ObjectId slot, plugin::StateContext context, const std::map<uint32_t, double>& own)>
				saveState;
			std::function<uint64_t(ObjectId slot)> generation;
			std::function<void(ObjectId, std::shared_ptr<const std::vector<uint8_t>>)> adoptState;
			// Gives the slot's plugin the state back that it had before the last load.
			std::function<void(ObjectId, std::shared_ptr<const std::vector<uint8_t>>)> restoreState;
			// Of these slots, or of all.
			std::function<plugins::SlotInstances::PendingStates(const std::optional<std::vector<ObjectId>>& slots)>
				saveStates;
		};
		void setSlotPresets(SlotPresets presets) { m_slotPresets = std::move(presets); }
		// The audio engine's plugin editor operations, wired here (AudioEngine::openSlotEditor,
		// setSlotEditorScale, closeSlotEditor, resizeSlotEditor and captureSlotEditor). The engine always wires them;
		// each runs on the plugin job thread.
		struct SlotEditors
		{
			// scale is without the monitor's; allowWindowResize is the slot plugin's Allow Window to be Resized
			// setting, from plugins.allowWindowResize
			std::function<plugins::SlotInstances::PendingEditor(
				ObjectId slot, bool floating, double scale, bool allowWindowResize)>
				open;
			// The open editors of every slot with this plugin.
			std::function<void(const std::string& plugin, double scale)> setScale;
			std::function<plugins::SlotInstances::PendingEditor(ObjectId slot)> close;
			std::function<plugins::SlotInstances::PendingEditor(ObjectId slot, bool shown)> setShown;
			std::function<plugins::SlotInstances::PendingEditor(ObjectId slot, uint32_t width, uint32_t height)> resize;
			std::function<uint64_t(ObjectId slot)> generation;
			std::function<std::future<plugins::SlotInstances::EditorCapture>(ObjectId slot)> capture;
		};
		void setSlotEditors(SlotEditors editors) { m_slotEditors = std::move(editors); }
		// Tells the slot's plugin that its menu popup closed, chosen with that action of the plugin's or not. The
		// engine always wires it (AudioEngine::slotHostMenuClosed).
		void setHostMenuClosed(std::function<void(ObjectId slot, uint32_t popup, bool chosen, uint32_t action)> closed)
		{
			m_hostMenuClosed = std::move(closed);
		}
		// The engine announces a popup that a plugin opened; its entries are in the event's data. Only on the command
		// thread.
		void noteHostMenuOpened(ObjectId slot, uint32_t popup, bool hasParameter, uint32_t parameter,
			std::vector<uint32_t> pluginActions, bool pluginPopup);
		void noteHostMenuClosed(ObjectId slot, uint32_t popup);
		// The project's revision, which counts every change, also of the plugins' reported parameters
		// (plugin.revision).
		uint64_t revision() const { return m_revision; }
		// Called in track.add, channel.set and instrument.createRack, also inside history.transaction, for each
		// channel that a different built-in instrument was loaded into, after the command's own changes and in its
		// undo step: the default sound preset (instrument.setDefaultPreset, reference manual p. 988). Not when another
		// command runs them (runEdit), as sampler.create and drum.create do. Only on the command thread.
		void setInstrumentLoaded(std::function<void(Project&, ObjectId channel, CommandContext&)> loaded)
		{
			m_instrumentLoaded = std::move(loaded);
		}
		// The project as a file gets it: with what the hosted plugins hold now (#2937) and the transport's state
		// (#2881), and without a running selection solo (#2747). Waits for the plugins. The project itself stays as it
		// is, so a plugin's state that a file gets is no undo step and makes no plugin again. outdated gets the slots,
		// a hosted instrument's as its channel's id, whose plugin runs but didn't tell its state in time: the file may
		// lack what they changed. Only on the command thread.
		Project asSaved(std::vector<ObjectId>* outdated = nullptr) const;
		// A plugin changed its state by itself, so the project isn't as saved any more. Only on the command thread.
		void pluginStateChanged() { m_savedRevision = m_autoSavedRevision = 0; } // no revision: the first is 1
		// The state of a plugin's default preset (plugin.setDefaultPreset), which a new slot or hosted instrument
		// starts with; none without a default preset or with an unreadable file.
		static std::shared_ptr<const std::vector<uint8_t>> defaultPluginState(
			const Engine& engine, const std::string& plugin);
		// The project the commands run on, and the lane clipboard of the controller lanes (#128): controller.copy,
		// controller.cut, note.copy and range.copy set it. Only on the command thread.
		Project& project() { return m_project; }
		// The media and freeze files that the project uses, there or not (projectfiles.cpp): what deletes a file from
		// the disk leaves them alone, so that the project doesn't lose its audio (mediaLibrary.deleteFiles).
		std::vector<std::string> usedFilePaths() const;
		// Opens project as the project now, without a file, clearing the undo history and announcing project.reset,
		// as project.new does with an empty project: for a command that creates a new project out of the current
		// one, such as the Convert Tracks dialogs' Create New Project (#169). The command that calls this marks its
		// context with CommandContext::markProjectOpened, so that addEdit records no undo step for it. Only on the
		// command thread.
		void openUnsaved(Project project, CommandContext& context) { opened(std::move(project), {}, context); }
		// Makes clipboard, with the project cursor, the range clipboard for range.paste and its notes the lane
		// clipboard's, as range.copy does (eventedits.cpp), and announces rangeClipboard.changed with how many events
		// and parts and automation lanes it holds, which it returns. Only on the command thread.
		Json setRangeClipboard(RangeClipboard clipboard, CommandContext& context);
		const std::shared_ptr<const LaneClipboard>& laneClipboard() const { return m_laneClipboard; }
		void setLaneClipboard(std::shared_ptr<const LaneClipboard> clipboard)
		{
			m_laneClipboard = std::move(clipboard);
		}
		// A slot of the project as the plugin.* commands and their plugin.changed events describe it, with its index
		// and status; null for no such slot. Only on the command thread.
		Json describeSlot(const Project& project, ObjectId slot) const;
		// What the hosted plugins of these slots, a hosted instrument's as its channel's id, or of all hold now, for
		// what stores or copies them (LiveState::store). Waits for them, but not for good: one that doesn't answer has
		// what it saved last, if anything, and is among outdated (asSaved). project: the one that has their automation
		// lanes, if not the project now. Only on the command thread.
		plugins::SlotInstances::LiveStates liveStates(const std::optional<std::vector<ObjectId>>& slots = std::nullopt,
			std::vector<ObjectId>* outdated = nullptr, const Project* project = nullptr) const;
		// The name of a plugin instrument: the plugin manager's, else the project file's, else the id.
		std::string instrumentName(const std::string& plugin) const;
		// Announces what changed from before to after with the events that redoing it would send, for an edit that
		// changes much at once, such as track.import.
		void announceChange(const Project& before, const Project& after, CommandContext& context) const;

		// Called after every transport command ran (Engine wires the audio engine's hook to this), with its name and
		// the transport's status before and after it: a write pass punches out when playback stops or a locate jumps
		// while playing (reference manual p. 885). Only on the command thread, as part of that transport command.
		void transportCommandRan(
			CommandContext& context, const std::string& command, const Json& before, const Json& transport);
		// Play Selection Solo and Loop Selection Solo: solos the channels of the selected tracks for playback, keeping
		// the channels' solo states, and restores them when playback stops. Temporary view state, not an undo step: the
		// project stays as saved and auto saved. Only on the command thread.
		void beginSelectionSolo(const std::vector<ObjectId>& tracks, CommandContext& context);
		void restoreSelectionSolo(CommandContext& context);
		// Makes what project uses no new files (project.newFiles), as a file that refers to them where they are is
		// saved, such as a track archive. Only on the command thread.
		void keepUsedFiles(const Project& project);
		// Makes these files no new files, as a file that refers to them where they are was written, such as an
		// exchange file that exported some of the project's media. Only on the command thread.
		void keepFiles(const std::vector<std::string>& files);

	private:
		// Makes a copy of the project what asSaved returns.
		void useSaved(Project& project, std::vector<ObjectId>* outdated = nullptr) const;
		// The static values of the hosted plugins' parameters that automation lanes with points play or modulators
		// move, by slot, a hosted instrument's by its channel's id: what the lanes' gaps play and what the parameters
		// have without the lanes and the modulators. A live plugin's state has the values that these gave them last.
		using StaticValues = std::map<ObjectId, std::map<uint32_t, double>>;
		static StaticValues automatedStaticValues(const Project& project);
		// As the public liveStates, with these static values.
		plugins::SlotInstances::LiveStates liveStates(const std::optional<std::vector<ObjectId>>& slots,
			StaticValues automated, std::vector<ObjectId>* outdated) const;
		// After an edit that changed the project from before: keeps what the hosted plugins hold that it stops, as
		// their slot went, their track was frozen or their channel got another format, in the project, for the plugins
		// that are made anew, and returns it for before, for undo, once nothing refuses the edit any more (#3038).
		plugins::SlotInstances::LiveStates keepStoppedPlugins(const Project& before, CommandContext& context);
		// The same for a step that undo or redo applies: a plugin that goes with it comes back as it is now.
		void applyStep(HistoryStep& step, Direction direction, CommandContext& context);
		// Announces a slot, or a hosted instrument's channel, whose set values its plugin's state took over.
		void announceStored(ObjectId id, CommandContext& context) const;

		// Enable Record on Selected MIDI/Audio Track (recording.followSelection, reference manual pp. 336, 1600).
		void registerSelectionCommands(Engine& engine);
		void followSelection(const std::set<ObjectId>& tracks, CommandContext& context);
		// Puts m_followedTracks into the channels (Channel::recordFollows), announcing them with a context; whether
		// a channel's record enable changed.
		bool showFollowed(CommandContext* context);

		// Registers a query, or a command that changes the project. Such a command runs on the project, and if it
		// fails the project is restored from a copy, so a failed command changes nothing. If it succeeds, what it
		// changed becomes an undo step, named after the command (see g_actions in the .cpp) or, for a
		// transaction, after its description, and a new render snapshot is published.
		void add(Engine& engine, CommandInfo info, Handler handler);

		void registerAutomationCommands(Engine& engine);
		void registerHistoryCommands(Engine& engine);
		void registerMediaFolderCommands(Engine& engine, Jobs& jobs); // project.backup, media.prepareArchive and more
		// What project.backup names the backup by default: after the project file, or else the project.
		std::string backupName() const;
		void registerMidiEditCommands(Engine& engine);               // midiedits.cpp: note.set and controller.set
		void registerMarkerCommands(Engine& engine);                 // markers.cpp: marker.*
		void registerVideoCommands(Engine& engine);                  // videotrack.cpp: videoEvent.*, video.* (#198)
		void registerArrangerCommands(Engine& engine);               // arranger.cpp: arranger.* (#167)
		void registerTransposeCommands(Engine& engine);              // transpose.cpp: transpose.* (#168)
		void registerChordCommands(Engine& engine);                  // chordtrack.cpp: chord.* (#173), midi.scales
		void registerChordPadCommands(Engine& engine);               // chordpads.cpp: chordPads.* (#174)
		void registerTempoCommands(Engine& engine);                  // tempo.cpp: tempo.*
		Json detectTempo(Project& project, CommandContext& context); // tempo.cpp: tempo.detect
		void registerSignatureCommands(Engine& engine);              // signature.cpp: signature.*
		void registerMidiFileCommands(Engine& engine); // midifilecommands.cpp: midiFile.export and midiFile.import
		Json importMidiFile(Project& project, CommandContext& context);
		void registerAudioFileCommands(Engine& engine, Jobs& jobs); // audiofilecommands.cpp: audioFile.import
		Json importAudioFiles(Project& project, CommandContext& context, Jobs& jobs);
		void registerRecordingCommands(Engine& engine, Jobs& jobs); // recording.cpp: recording.add
		void registerRenderCommands(Engine& engine); // renderinplace.cpp: track.freeze, track.renderInPlace
		Json addRecording(Project& project, CommandContext& context, Jobs& jobs);
		void registerPoolCommands(Engine& engine, Jobs& jobs); // pool.cpp: pool.*, poolFolder.*, clip.set, media (#93)
		Json insertClips(Project& project, CommandContext& context); // pool.insert (#2721)
		void registerFadeCommands(Engine& engine);                   // fadeedits.cpp: fades, crossfades and auto fades
		void registerWarpCommands(Engine& engine);      // warp.cpp: musical mode, definition grid, warp markers (#144)
		void registerParameterCommands(Engine& engine); // parameters.cpp: parameter.list, parameter.get, parameter.set
		void registerAutomationValueCommands(Engine& engine); // automationvalues.cpp
		// automation.values' channels, as its description says.
		Json automationValues(CommandContext& context) const;
		// What a lane of a track's channel or of a bus plays at a position (samples); none where it plays nothing.
		std::optional<double> playedValue(ObjectId owner, const AutomationTarget& target, int64_t at) const;
		Json m_announcedValues = Json::array(); // as automation.values last announced them
		double m_remoteTime = 0.0;              // when the remote controls last changed something, see remoteMovement
		uint64_t m_remoteMovement = 0;
		std::atomic<bool> m_playsAutomation{false};
		void registerQuickControlCommands(Engine& engine);   // parameters.cpp: quickControl.* (#195)
		void registerSlotCommands(Engine& engine);           // slotcommands.cpp: plugin.*
		void registerHostMenuCommands(Engine& engine);       // hostmenucommands.cpp: plugin.hostMenu*
		void registerNoteExpressionCommands(Engine& engine); // slotcommands.cpp: plugin.noteExpressions (#1516)
		void registerSlotEditorCommands(Engine& engine); // slotcommands.cpp: the plugin.* commands of plugin editors
		void registerEventEditCommands(Engine& engine);  // eventedits.cpp: event.*, parts and events (#85)
		void registerRangeEditCommands(Engine& engine);  // eventedits.cpp: range.*, range editing (#88)
		// projectfiles.cpp (#77): save new version, revert, auto save, recent projects and templates.
		void registerProjectFileCommands(Engine& engine, Jobs& jobs);
		// chordpads.cpp, the rest of chordPads.* by topic (#1585): the pads' chords, patterns and presets; step input
		// and pads dragged onto tracks; and what plays the pads: the mouse, the remote's input and chordPads.listen.
		void registerChordPadEditCommands(Engine& engine);
		void registerChordPadStepCommands(Engine& engine);
		void registerChordPadPlayCommands(Engine& engine, const std::shared_ptr<ChordPadRemote>& remote);
		// After the project was replaced by a new or loaded one (from file, or none, then maybe in a project folder):
		// clears the undo history, announces project.reset with the file, folder, autoSaveOf and warnings (as
		// project.location has them), counts as saved and adds the file to the recent projects. An auto save (a .bak in
		// an Auto Saves folder) opens without a file instead, as unsaved and not a recent project. warnings and unread
		// are loadDawProject's.
		void opened(Project project, const std::string& file, CommandContext& context,
			const std::filesystem::path& folder = {}, const std::vector<std::string>& warnings = {},
			bool unread = false);
		// Before a save to target: if that is the project's file and its GNUbase data couldn't be read (m_fileUnread),
		// copies the file to "<name> original.dawproject" next to it, or a free name like it, so that the save loses
		// nothing. Returns the copy's path, empty for none. Throws std::runtime_error if it can't be copied.
		std::string keepUnreadFile(const std::filesystem::path& target) const;
		// After the project was saved as file: it is the project's file now and a recent project. Announces
		// project.saved. With outdated plugins (asSaved) it stays modified and due for an auto save.
		void saved(const std::string& file, const std::vector<ObjectId>& outdated, CommandContext& context);
		// Saves the project as path (project.save and project.saveNewVersion) and returns the media and freeze files
		// that are missing, in outdated the slots of outdated plugins (asSaved) and in original the copy of a file it
		// couldn't read (keepUnreadFile). Without embedMedia, remembers the save if the file refers to media that are
		// still to be gathered (mediaToGather). Throws CommandError.
		std::vector<std::string> writeProject(const std::string& path, bool embedMedia, std::vector<ObjectId>& outdated,
			std::string& original, CommandContext& context);
		// The media, freeze files and track pictures in folder that the project uses; none for no folder.
		std::vector<MediaCopy> mediaIn(const std::filesystem::path& folder) const;
		// Of those in the project folder that project.new made it in, the ones that a save as file leaves behind.
		std::vector<MediaCopy> mediaInNewFolder(const std::string& file) const;
		// What a save as file gathers into its project folder: what the project got while it had no file (reference
		// manual p. 360), in the unsaved media folder or, saved elsewhere, in the project folder it was made in; and
		// without embedMedia the samples of track presets, which media.cleanup in another project would remove.
		std::vector<MediaCopy> mediaToGather(const std::string& file, bool embedMedia) const;
		// Starts the job that copies what the save just made gathers. Null if there is nothing or one runs already.
		Json startGathering(Jobs& jobs, bool embedMedia);
		// Points the project file that the last save wrote at the copies its job made (project.saveCopies). False if it
		// was saved again or changed since.
		bool saveCopies(const Json& files, uint64_t project, CommandContext& context);
		// project.newFiles: those of the files brought in (noteNewFiles) that are in the project folder's Audio or
		// Freeze folder and are no kept files, sorted. None for a project without a project folder.
		std::vector<std::string> newFiles() const;
		// The new files, only those among files if given: what deleteNewFiles deletes for project.revert and
		// project.close.
		std::vector<std::string> chosenNewFiles(const Json& parameters) const;
		// Deletes the files, but none that the open project uses, with their peak files; returns the files deleted and
		// those that couldn't be removed (failed).
		Json deleteNewFiles(const std::vector<std::string>& files) const;
		// Remembers the media and freeze files that a recorded change brings into the project, if GNUbase wrote them
		// (takeWrittenFile): a file that something else made is none of them. One written before the save or open is
		// one only with a step the engine posted itself (internal), whose job or recorder may have written it.
		void noteNewFiles(const ProjectChange& change, bool internal);
		// Starts the new files over, as the project was saved or opened: none has been brought in since, and what the
		// project uses is kept.
		void resetNewFiles();
		// Makes what the project uses now no new files, as a template that refers to them is saved.
		void keepUsedFiles() { keepUsedFiles(m_project); }
		// Makes the file the first of the recent projects. False if the recent list couldn't be written.
		bool remember(const std::string& file);
		// The project of the template with this name. Throws CommandError if there is none or the name isn't a file
		// name. warnings gets loadDawProject's.
		Project loadTemplate(const std::string& name, std::vector<std::string>& warnings) const;
		// Records what changed since before as a step; one with a merge key joins the last step if that has the key.
		// known is that change if the caller computed it already, else record does.
		void record(std::string action, const Project& before, std::optional<ProjectChange> known,
			CommandContext& context, std::string merge = {});
		// only: the history of a mixer or a sampler panel, which move only their own steps (Only::None: any).
		enum class Only : uint8_t
		{
			None,
			Mixer,
			Sampler,
		};
		Json undoOrRedo(CommandContext& context, Direction direction, Only only = Only::None);
		Json transaction(Project& project, CommandContext& context);
		Json join(CommandContext& context);
		// Emits history.changed; for a step that a command made or joined (step), with the names of the events the
		// command announced, which describe the step's change, so that clients that follow them needn't read the
		// project.
		void announceHistory(CommandContext& context, bool step = false) const;
		// Publishes a render snapshot of the project, with Project::soloNotes and Project::soloParts from their
		// sources first.
		void publish();
		// The same with them as they are.
		void compileAndPublish();
		// compileAndPublish for what changes how the project plays, not the project: it stays saved and auto saved.
		void publishAsSaved();

		struct TrackRender;
		static Json renderInput(const Project& edited, const TrackRender& render);
		void checkRenderLocks(const Project& project, const std::vector<const ProjectChange*>& changes) const;
		static bool affectsRender(const ProjectChange& change, const TrackRender& render);
		std::string renderAction(uint64_t token) const;
		void checkRenderMove(ObjectId track) const;
		Json startTrackRender(Engine& engine, const std::shared_ptr<TrackRender>& render, CommandContext& context);
		void endTrackRender(uint64_t token, CommandContext& context);
		std::map<uint64_t, std::shared_ptr<TrackRender>> m_trackRenders;
		// The freeze files of track.unfreeze with deleteFiles (reference manual p. 993), each with the undo step of its
		// unfreeze (0 until the step is recorded) and whether that step is done. A file goes when its step leaves the
		// history done, or the project closes (closing) with it done, unless the project, the one opened next
		// (opening) or the history still play it; a step undone and then dropped keeps its file.
		struct UnfrozenFile
		{
			std::string path;
			uint64_t step = 0;
			bool done = true;
		};
		std::vector<UnfrozenFile> m_unfrozenFiles;
		void deleteUnfrozenFiles(bool closing, const Project* opening = nullptr);
		// Ties the unfreezes not yet in a step to this one, or forgets them for 0 (the edit failed or changed nothing).
		void tieUnfrozenFiles(uint64_t step);

		// poolfiles.cpp: what the pool does to files on the disk (#2892, #2890).
		// Renames clip's media file after the clip, under a free name, if it is in the project folder and nothing else
		// uses it. Throws CommandError if the file is missing or can't be renamed.
		void renameClipFile(Project& project, const Clip& clip, CommandContext& context);
		// Keeps the names that a rename on the disk changes: the new and the kept files' and the ones as saved.
		void followRename(const std::string& from, const std::string& to);
		// Renames a media file on the disk if no other file has the name to; whether it did.
		bool moveMediaFile(const std::string& from, const std::string& to);
		// Renames the files of the running command (m_renamedFiles) back, as it failed.
		void takeBackRenames();
		// Renames the files of a step back or again. One that can't be, such as a missing or locked file or one whose
		// name another file took, keeps its name, and so do the steps: undo and redo never fail for a file.
		void renameStepFiles(size_t step, Direction direction);
		// The project closes without its unsaved changes: the files that its project file, or the templates and auto
		// saves made of it, refer to get the names back that they had when it was saved, except those opening uses. A
		// file that took such a name since, as a new recording can, makes way for it.
		void restoreFileNames(const Project* opening = nullptr);
		// Throws CommandError if the project can't close now, as it has names to give back (restoreFileNames) while an
		// export, a render or a backup reads its files, another job writes files or a recording runs.
		void requireFileNamesRestorable(CommandContext& context) const;
		// Renames the file that has the name to, which file is to get, to a free name; whether it did.
		bool makeWay(const std::filesystem::path& file, const std::filesystem::path& to);
		// The running job that reads the project's files by their names, such as an export, which must keep them; empty
		// for none. It leaves out that many running backups.
		std::string fileReader(int backups = 0) const;
		void registerPoolFileCommands(Engine& engine, const Jobs& jobs);
		Json emptyTrash(CommandContext& context);
		std::vector<FileRename> m_renamedFiles;              // by the command being recorded
		std::map<std::string, std::string> m_savedFileNames; // by the name now, the name when the project was saved
		std::map<std::string, std::string> m_movedAside; // the new files that made way (makeWay), by the name before
		const Jobs* m_jobs = nullptr;                    // the engine's, for fileReader
		uint64_t m_nextRender = 0;
		uint64_t m_applyingRender = 0;
		std::vector<ObjectId> m_movingTracks; // explicit moves made by the command being recorded
		std::function<void(Project&, ObjectId channel, CommandContext&)> m_instrumentLoaded; // setInstrumentLoaded
		int m_runningEdits = 0; // runEdit calls in progress, which don't load default presets

		struct Edit
		{
			CommandInfo info;
			Handler handler;
		};

		Project m_project;
		std::string m_file; // the project file it was last saved as or loaded from, absolute; empty for none
		// The project folder that project.new made it in, absolute, until a save leaves no media there; empty for none.
		std::filesystem::path m_newFolder;
		// m_file holds GNUbase data that the project, opened from its project.xml, lacks (#2955).
		bool m_fileUnread = false;
		std::vector<std::string> m_loadWarnings; // project.load's, until the project is saved
		// The project's preview, which project.save writes into the file; none if it has none.
		std::optional<DawProjectPreview> m_preview;
		std::function<PreviewAudio(double seconds, std::optional<time::Samples> start)> m_renderPreview;
		std::function<Jobs::Work(double seconds, std::optional<time::Samples> start, bool waiting)> m_previewWork;
		std::function<TransportState()> m_transportState;
		std::function<void(const TransportState& state)> m_restoreTransport;
		PreviewPlayback m_previewPlayback;
		History m_history;
		std::map<std::string, Edit> m_edits; // the commands a transaction can run
		uint64_t m_revision = 0;
		uint64_t m_savedRevision = 0;     // when it was last saved, loaded or made: unchanged since if m_revision
		uint64_t m_autoSavedRevision = 0; // when it was last saved or auto saved
		uint64_t m_openedRevision = 0;    // when it was loaded or made: openedRevision
		const Clock* m_clock = nullptr;   // the engine's, which auto saves go by
		Clock::TimePoint m_lastSave;      // or auto save, or failed auto save
		// Why the last auto save failed, without its file, if it did since one succeeded or the project was saved or
		// opened: a due auto save that fails for the same reason again is quiet.
		std::optional<std::string> m_autoSaveFailure;
		// The series an untitled project's auto saves are numbered in, "Untitled2" for Untitled2-01.bak, chosen at its
		// first auto save, and the project name, as a file name, that it was chosen for; empty until then (#635).
		std::string m_autoSaveSeries;
		std::string m_autoSaveSeriesName;
		// For a project opened from the auto save of a project file, that file (project.location's autoSaveOf).
		std::string m_autoSaveOf;
		// The last save, if its file refers to media that its job still copies into the project folder: what it wrote,
		// for saveCopies to write again with the copies.
		struct UngatheredSave
		{
			Project project;
			DawProjectSaveOptions options;
			std::string file;
			std::filesystem::file_time_type written;
			uint64_t opened = 0;   // the project (openedRevision)
			uint64_t revision = 0; // its revision when it was saved
		};
		std::optional<UngatheredSave> m_ungathered;
		// project.titleChanged's name and modified, as last announced; a listener starts from project.location and
		// project.revision.
		std::pair<std::string, bool> m_announcedTitle{"Untitled", false};
		std::set<std::string> m_newFiles;            // brought in since the save or open (noteNewFiles), by path
		std::set<std::string> m_keptFiles;           // no new files (keepUsedFiles), as fileKey names them
		std::filesystem::path m_settingsDirectory;   // the user settings' folder, empty without one
		std::shared_ptr<settings::Store> m_recent;   // the recent projects
		AutomationUserSettings m_automationSettings; // the user's automation settings, not part of the project
		Json m_scales;                               // the user setting midi.scales (setScales)
		// The audio engine's controller input queue, drained by automation.writeInput.
		std::function<std::vector<ControllerAutomationInput>()> m_controllerAutomationInput;
		// The audio engine's plugin parameter change queue, drained before a stop or jump punches the passes out (#70).
		std::function<std::vector<Json>()> m_pluginChangesInput;
		std::function<void(const std::string&)> m_quickControlRemoteInput; // sets the MIDI remote input port
		std::string m_quickControlRemoteInputKey;
		std::function<void(const std::string&)> m_quickControlGlobalRemoteInput; // the global quick controls' input
		std::string m_quickControlGlobalRemoteInputKey;
		std::function<bool(const std::string&, const audio::MidiMessage&)> m_midiOutput; // setMidiOutput
		std::function<bool(const std::string&)> m_mediaTagCheck;                         // setMediaTagCheck
		std::vector<std::function<void(CommandContext&)>> m_remoteFeedback;              // addRemoteFeedback
		ObjectId m_remoteFocus = 0;                                                      // setRemoteFocus
		// The parameters the last parameter.set and channel.set calls set, most recent first, at most
		// g_maxTouchedParameters, each {track, channel, target} as parameter.list names the target; cleared when
		// another project opens.
		std::vector<Json> m_touchedParameters;
		// The write pass of a lane while playback runs, by lane id; command thread only, not part of the project.
		struct AutomationPass
		{
			bool active = false;
			std::map<ObjectId, AutomationPoint> before; // the lane's points when the pass started
			int64_t punchIn = 0;                        // where the pass started, in the lane's track time base
			int64_t lastAt = -1;                        // where the last value was written, -1 before the first
			double lastValue = 0.0;                     // the last value written
			uint64_t lap = 0; // transport.get's laps at the last write: a cycle jump since punched the pass out
			uint64_t arrangerJumps = 0; // transport.get's arrangerJumps at the last write: an arranger turn since
			// punched the pass out
			// Whether the pass's control is held: set on every parameter write, cleared by a release (channel.set's or
			// parameter.set's released) in latch and cross-over mode, which doesn't punch the pass out. MIDI controller
			// input has no release, so it never holds the pass. A jump of playback blocks only a held pass (p. 894).
			bool held = true;
			// Trim mode (p. 888): the pass writes the change to the curve it started with (before) as a trim curve,
			// over the trim curve the lane kept apart when the pass started (trimBefore). The lane keeps it apart,
			// or with Freeze Trim On Pass End its points are that curve trimmed by it (pp. 889, 894).
			bool trim = false;
			std::map<ObjectId, AutomationPoint> trimCurve;
			std::map<ObjectId, AutomationPoint> trimBefore;
			double lastTrim = 0.0; // the last change written
			// How far the last value written is from the one the previous curve had there (what the automation track's
			// delta indicator shows, reference manual p. 872), none where there was no automation.
			std::optional<double> delta;
			bool first = false; // the previous curve is only the value from before the pass, no earlier automation
			// Punched out by a jump of playback while the control was held (p. 894): the lane writes nothing until
			// it is released (channel.set's or parameter.set's released, or automation.punchOut) or playback stops.
			// Not active then.
			bool blocked = false;
		};
		std::map<ObjectId, AutomationPass> m_automationPasses;
		struct PendingFaderWrite
		{
			TransportStamp stamp;
			AutomationWrite write;
			double value = 0.0;
			bool resume = false;
		};
		std::map<ObjectId, PendingFaderWrite> m_pendingFaderWrites;
		std::atomic<bool> m_waitsForFaderWrites{false};
		std::function<FaderWritePosition(ObjectId, const Json&)> m_faderWritePosition;
		FaderWritePosition faderWritePosition(const Project& project, ObjectId owner, const Json& transport) const;
		void deferFaderWrite(
			ObjectId lane, double value, const Json& transport, const AutomationWrite& write, bool resume);
		bool resumeFaderWrites(Project& project, CommandContext& context, const Json& transport);
		void punchOutJumpedFader(Project& project, CommandContext& context, AutomationLane& lane, const Json& where,
			const Json& destination, bool resumes);
		// Announces automation.writing with automation.get's writingLanes when the lanes a write pass runs on changed
		// since the last announcement: the W buttons show which lanes write (reference manual p. 871).
		void announceWriting(CommandContext& context);
		// What automation.get returns and automation.changed carries.
		Json automationSettingsJson() const;
		// Saves followsEvents and the write mode as user settings if a command changed them from before.
		void keepAutomationUserSettings(
			Engine& engine, CommandContext& context, const AutomationUserSettings& before) const;
		Json switchAllAutomation(Project& project, CommandContext& context); // automation.switchAll
		std::vector<ObjectId> m_announcedWriting;
		// The writing lanes' deviations from their previous curves, as automation.get's writingDeltas, which the same
		// announcement carries.
		Json writingDeltas() const;
		Json m_announcedDeltas = Json::array();
		// Punches out the passes that a cycle lap or an arranger turn ended since their last write, as their next
		// write would (automation.syncLaps); returns whether a lane changed.
		bool endLappedPasses(Project& project, CommandContext& context, const Json& transport, ObjectId only = 0);
		// Whether a write can happen: a lane or a track writes, or a pass runs or is blocked.
		bool writesAutomation(const Project& project) const;
		// Writes the parameters channel.set changed as points of their lanes' write passes, if the lanes write;
		// before: the channel before the command.
		void writeChangedChannelAutomation(
			Project& project, CommandContext& context, const Json& parameters, const Channel& before);
		// Writes the section parameters that the running command's pre, eq and strip keys changed on a track's channel
		// or on a bus, and those it names whose lanes play another value than the one it sets.
		void writeChangedSections(Project& project, CommandContext& context, ObjectId owner,
			const ChannelSections& before, const ChannelSections& after, const Json& transport);
		// Writes a direct routing switch of channel.set or parameter.set as points of the slots' lanes, on every
		// channel the switch goes on to (reference manual p. 493). actives has each channel's active slots before the
		// command, named the slots the command switches, on those of them it switches on.
		void writeDirectRouteSwitches(Project& project, CommandContext& context,
			const std::map<ObjectId, uint8_t>& actives, uint8_t named, uint8_t on);
		// The switches of one owner, a track or a bus, whose slots are bits: the active ones before and after the
		// command, those with a destination, and those the command names.
		struct RouteSwitches
		{
			uint8_t before = 0;
			uint8_t after = 0;
			uint8_t configured = 0;
			uint8_t named = 0;
			bool summing = false;
		};
		void writeRouteSwitches(Project& project, CommandContext& context, ObjectId owner,
			const RouteSwitches& switches, const Json& transport);
		// The same for bus.set's volume, pre, eq, strip and directRouting keys (#2339, #108): before and its sections
		// and actives are the bus's before the command.
		void writeChangedBusAutomation(Project& project, CommandContext& context, const Json& parameters,
			const Bus& before, const ChannelSections& sections, uint8_t actives);
		// Releases the lanes of the sections bus.set names, as releaseChangedChannelAutomation does.
		void releaseChangedBusAutomation(Project& project, CommandContext& context, const Json& parameters);
		// Writes the controller input that waited on the audio thread onto the controllers' automation tracks, at the
		// positions playback played them (automation.writeInput, reference manual p. 1184). transport is the state to
		// punch a pass out by; returns whether any lane changed. Does nothing and returns false without new input.
		bool writeControllerAutomation(Project& project, CommandContext& context, const Json& transport);
		bool writeControllerAutomation(Project& project, CommandContext& context)
		{
			return writeControllerAutomation(project, context, context.call("transport.get"));
		}
		// Applies one automation.pluginChanges parameter object: the values follow the plugin and a value on a listed,
		// write-enabled lane is written at its stamp's position (a gesture's begin and end touch and release the lane).
		// transport is the state to judge a write against; null when the slot or a listed parameter isn't there, false
		// when nothing changed, true when a lane did.
		std::optional<bool> applyPluginChanges(
			Project& project, CommandContext& context, const Json& parameters, const Json& transport);
		// The same for one parameter of the slot, with its changes.
		std::optional<bool> applyParameterChanges(Project& project, CommandContext& context, ObjectId slotId,
			uint32_t parameter, const Json& changes, const Json& transport);
		// Applies the plugin changes that waited on the audio thread, before a stop or jump punches the passes out, so
		// that they join the pass that command ends (#70). transport is the state to punch a pass out by; returns
		// whether any lane changed. Does nothing and returns false without new changes.
		bool flushPluginChanges(Project& project, CommandContext& context, const Json& transport);
		// Releases the control of one of a track's lanes (the mouse button up, channel.set's and parameter.set's
		// released): a lane that a jump punched out while its control was held writes again from the next touch,
		// and in touch mode the release is the punch out of a running pass; in latch and cross-over mode it doesn't
		// punch a running pass out, it only says the control is no longer held (reference manual pp. 885, 894). write,
		// given, is a queued plugin gesture's end, which punches out where it happened (#70).
		void releaseAutomationLane(Project& project, CommandContext& context, ObjectId track,
			const AutomationTarget& target, const AutomationWrite* write = nullptr);
		// Releases the controls channel.set names (volume, pan, panLeft, panRight, mute, sends' levels, direct
		// routing), or all of the channel's track's lanes when it names none.
		void releaseChangedChannelAutomation(Project& project, CommandContext& context, const Json& parameters);
		// Whether a queued write's stamp is from before a locate or arranger jump the transport has since made:
		// such a write is dropped before it opens or extends a pass (#2541).
		static bool isStaleStamp(const TransportStamp& stamp, const Json& transport);
		// Writes one parameter change as a point of its lane's write pass, starting the pass if none runs; punches out
		// if playback doesn't run. A pass the cycle jumped or the arranger chain turned out of since its last write
		// punches out where playback was first (reference manual p. 885), and then, as a lane a locate punched out, the
		// lane writes nothing until the control is released or playback stops, unless Continue Writing on Transport
		// Jump is on or the control was released before the jump (p. 894). transport is the transport.get result to
		// use. write, given, is a queued write whose position, lap, arranger turns and whether it played are judged by
		// what playback had when it happened, not by the transport now (a plugin's own gesture, #70; controller input,
		// #2502); returns whether a lane changed.
		bool writeAutomationPoint(Project& project, CommandContext& context, ObjectId track,
			const AutomationTarget& target, double value, const Json& transport, const AutomationWrite& write = {});
		// Ends a lane's write pass at the project cursor, per the write mode and the fill options, at the right
		// locator if the cycle jumped since the pass's last write, or where the arranger's turn jumped from if the
		// chain turned. transport is the transport.get result to take the cursor, the locators and the arranger's
		// jumps from. write, given, says where a queued write happened (#70). held: the control is still held where
		// playback jumped with Continue Writing on Transport Jump, so the pass ends keeping the last value, without the
		// fill options.
		void punchOutLane(Project& project, CommandContext& context, AutomationLane& lane, AutomationPass& pass,
			const Json& transport, bool held = false, const AutomationWrite* write = nullptr, bool keepLast = false);
		// Ends a lane's write pass at the project cursor, if one runs: write turned off, or the lane's writing
		// suspended, punches a running pass out (reference manual pp. 885, 892-893).
		void endPassOfLane(Project& project, CommandContext& context, ObjectId lane);
		// Freezes the trim curves of the lanes which picks (automation.freezeTrim, reference manual p. 889), punching
		// out their running passes first; the lanes it froze.
		Json freezeTrims(
			Project& project, CommandContext& context, const std::function<bool(const AutomationLane&)>& which);
		// Whether write passes on a track's volume lanes trim them: the automation panel's Trim, or the track's own.
		bool inTrimMode(const Track& track) const { return m_automationSettings.trim || track.trimAutomation; }
		// Ends every running write pass at the project cursor (see punchOutLane), as part of the command that called
		// this; the lanes whose passes ended.
		std::vector<ObjectId> punchOutPasses(Project& project, CommandContext& context, const Json& transport,
			bool held = false, const Json* destination = nullptr);
		std::shared_ptr<const RangeClipboard> m_clipboard;
		// The controller lanes' clipboard: controller.copy and controller.cut, and the notes range.copy and range.cut
		// copy. Shared like m_clipboard, so that an edit can keep the one before it and put it back if it fails.
		std::shared_ptr<const LaneClipboard> m_laneClipboard;
		std::function<std::string(ObjectId)> m_slotStatus;
		std::function<Json()> m_pluginProblems;
		// A plugin's name by its id, as the plugin manager knows it; empty for one it doesn't.
		std::function<std::string(const std::string&)> m_pluginName;
		SlotParameterText m_slotParameterText;
		std::function<std::vector<plugin::RemoteControlsPage>(ObjectId slot)> m_slotRemoteControls;
		std::function<std::vector<plugin::KeySwitch>(ObjectId slot, const std::string& plugin)> m_slotKeySwitches;
		std::function<std::vector<plugin::NoteExpressionInfo>(
			ObjectId slot, const std::string& plugin, uint32_t port, uint32_t channel)>
			m_slotNoteExpressions;
		std::function<std::vector<plugin::AudioPortInfo>(ObjectId slot)> m_slotOutputs;
		std::function<std::vector<plugin::AudioPortInfo>(ObjectId slot)> m_slotSideChainInputs;
		struct PendingDefaultQuickControls
		{
			ObjectId channel = 0;
			std::string instrument;
		};
		// By track id: new tracks whose hosted instrument had not reported its parameters yet when they were added.
		std::map<ObjectId, PendingDefaultQuickControls> m_pendingDefaultQuickControls;
		// Gives the pending tracks their defaults whose hosted instrument reported its parameters; whether any track
		// changed.
		bool resolvePendingDefaultQuickControls(Project& project, CommandContext& context);
		// The settings that the running plugin of a slot, or of a hosted instrument's channel, has right before a
		// command replaces them, as its saved state: they go into the project and into what undoing the command
		// restores, so that the plugin's own changes since GNUbase last stored its state aren't lost (#2986). A value
		// set with parameter.set that the plugin changed itself since becomes the plugin's (#2973). loaded: the plugin
		// has loaded others already.
		void keepLiveSettings(
			Project& project, ObjectId id, std::shared_ptr<const std::vector<uint8_t>> state, bool loaded);
		static void takeLiveSettings(
			Project& project, ObjectId id, const std::shared_ptr<const std::vector<uint8_t>>& state);
		// After a command that called keepLiveSettings failed and the project is as before: gives the running plugin
		// the settings back that it had before it loaded others, without making it again.
		void giveBackLiveSettings();
		// What the command running gave keepLiveSettings, for its undo step.
		std::optional<std::pair<ObjectId, std::shared_ptr<const std::vector<uint8_t>>>> m_liveSettings;
		bool m_liveSettingsLoaded = false; // the plugin of m_liveSettings has loaded others already
		std::function<Json(ObjectId slot)> m_slotLatency;
		SlotPresets m_slotPresets;
		SlotEditors m_slotEditors;
		struct HostMenuPopup
		{
			uint32_t popup = 0;
			bool hasParameter = false;
			uint32_t parameter = 0;
			bool pluginPopup = false;         // HostMenuPopup::popUpHostMenu, which hears when it closes
			std::set<uint32_t> pluginActions; // the plugin's enabled entries in it
		};
		std::function<void(ObjectId slot, uint32_t popup, bool chosen, uint32_t action)> m_hostMenuClosed;
		std::map<ObjectId, HostMenuPopup> m_hostMenus; // the open popup of each slot, by slot
		// Per slot, when its last plugin.openEditor or plugin.closeEditor job is done, so the next one announces after
		// it.
		std::map<ObjectId, std::shared_future<void>> m_editorJobs;
		// What the chord pads' remote keys and chordPads.listen keep about the project, cleared when another one opens.
		std::function<void(CommandContext& context)> m_chordPadsOpened;
		// what automation.copy copied, for automation.paste
		std::optional<AutomationClipboard> m_automationClipboard;
		// What automationPoint.copy or cut copied, for automationPoint.paste. Shared like m_clipboard.
		std::shared_ptr<const AutomationPointClipboard> m_pointClipboard;
		std::function<std::vector<std::pair<ObjectId, ObjectId>>()> m_soloNotesSource;
		std::function<std::optional<std::vector<ObjectId>>()> m_soloPartsSource;
		std::function<std::vector<TrackLoop>()> m_trackLoopsSource;
		std::function<std::vector<ObjectId>()> m_recordPartsSource;
		std::optional<std::pair<time::Samples, time::Samples>> m_cycle; // setCycle's, also for the next project
		// The channels' solo states before Play Selection Solo or Loop Selection Solo, while it runs; empty otherwise.
		std::map<ObjectId, bool> m_selectionSoloBefore;
		bool m_selectionSoloActive = false;
		// recording.followSelection: the tracks selected, those of them that it record-enabled, whether each kind
		// followed then, and the selection that waits for a recording to end.
		std::set<ObjectId> m_selectedTracks;
		std::set<ObjectId> m_followedTracks;
		bool m_midiFollows = false;
		bool m_audioFollows = false;
		std::optional<std::set<ObjectId>> m_waitingSelection;
		std::function<bool()> m_records; // setRecords
		std::function<void(CommandContext& context)> m_changeFollower;
		rt::SnapshotPublisher<RenderSnapshot> m_snapshots;
		std::unique_ptr<ExtensionEditors> m_extensionEditors; // last: it uses the project
	};
}
