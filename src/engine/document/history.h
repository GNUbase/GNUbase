// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

// Undo: every command that changes the project records the objects it changed, before and after, as one step in the
// History. Undo and redo put the recorded states back, so they restore the project exactly.
namespace gnubase::engine
{
	// One object before and after a change. Without before it was added; without after it was removed.
	// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
	template <typename T> struct ObjectChange
	{
		ObjectId id = 0;
		std::optional<T> before;
		std::optional<T> after;
	};

	// A MIDI part's own properties (with its notes and controllers left out) and its changed notes and controllers,
	// so that editing one note doesn't store the whole part.
	// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
	struct MidiPartChange
	{
		ObjectId id = 0;
		std::optional<MidiPart> before;
		std::optional<MidiPart> after;
		std::vector<ObjectChange<Note>> notes;
		std::vector<ObjectChange<Controller>> controllers;
		std::vector<ObjectChange<Note>> hiddenNotes;
		std::vector<ObjectChange<Controller>> hiddenControllers;
	};

	// An automation lane's own properties (with its points left out) and its changed points.
	// NOLINTNEXTLINE(bugprone-exception-escape): MSVC's std::map allocates when moved; only out of memory throws
	struct AutomationLaneChange
	{
		ObjectId id = 0;
		std::optional<AutomationLane> before;
		std::optional<AutomationLane> after;
		std::vector<ObjectChange<AutomationPoint>> points;
		std::vector<ObjectChange<AutomationPoint>> trim;
	};

	// The parts of a project that are not objects with ids, or keep their order: name, sample rate, tempo and tempo
	// mode, time signatures, auto fades, the color set, busses, cue mixes, the top-level tracks and the active marker
	// track.
	struct ProjectSettings
	{
		std::string name;
		double sampleRate = 48000.0;
		time::TempoMap tempo{120.0};
		bool tempoTrackActive = false;
		time::TempoMap otherTempo{120.0};
		time::SignatureMap signatures;
		AutoFades autoFades;
		PanLaw panLaw = PanLaw::Minus3;
		double maxVolume = 6.0;
		std::vector<ProjectColor> colors;
		ProjectSetup setup; // timeFormat is excluded; ProjectChange records actual format edits separately
		std::vector<Bus> busses;
		std::vector<CueMix> cueMixes;
		std::vector<ObjectId> tracks;
		ObjectId activeMarkerTrack = 0;
		Arranger arranger;
		int rootKey = -1;
		TransposeTrack transpose;
		ChordTrack chords;
		ChordPads chordPads; // stepPosition is excluded; ProjectChange records it separately
		midi::InputTransformerModules inputTransformer;
		std::vector<LayeredInstrument> layered;
		std::vector<Modulator> modulators;
		AdmStructure adm;
	};

	// How a project changed, object by object. The id counter is left out on purpose: undoing an addition doesn't
	// make its ids available again, so ids stay unique.
	struct ProjectChange
	{
		std::optional<ProjectSettings> settingsBefore; // both set if the settings changed
		std::optional<ProjectSettings> settingsAfter;
		std::optional<std::string> timeFormatBefore; // both set only when the edit changed the format
		std::optional<std::string> timeFormatAfter;
		// The chord pads' step input position, which ProjectSettings leave out too: both set when the edit moved it.
		// Moving it is navigation, so a change of nothing else is no undo step (empty), but an edit that moves it, such
		// as chordPads.step, takes it back on undo (#1089).
		std::optional<time::Ticks> stepPositionBefore;
		std::optional<time::Ticks> stepPositionAfter;
		std::vector<ObjectChange<Track>> tracks;
		std::vector<ObjectChange<Channel>> channels;
		std::vector<ObjectChange<Slot>> slots;
		std::vector<ObjectChange<std::vector<PluginParameter>>> pluginParameters;
		std::vector<ObjectChange<MediaFile>> media;
		std::vector<ObjectChange<Clip>> clips;
		std::vector<ObjectChange<PoolFolder>> poolFolders;
		std::vector<ObjectChange<AudioEvent>> audioEvents;
		std::vector<ObjectChange<AudioPart>> audioParts;
		std::vector<MidiPartChange> midiParts;
		std::vector<ObjectChange<Marker>> markers;
		std::vector<ObjectChange<VideoEvent>> videoEvents;
		std::vector<AutomationLaneChange> automation;
		std::vector<ObjectChange<LinkGroup>> linkGroups;
		std::vector<ObjectChange<DrumMap>> drumMaps;
		std::vector<ObjectChange<ArticulationMap>> articulationMaps;
		std::vector<ObjectChange<Pattern>> patterns;
		// The transport's cursor, locators and punch points, when the edit moved them: undo and redo put them back
		// with the project.
		std::optional<TransportState> transportBefore;
		std::optional<TransportState> transportAfter;
		// The slots, or channels with their hosted instrument, whose running plugin's settings the edit stored
		// (ProjectModel::keepLiveSettings): redo gives them what it stored.
		std::set<ObjectId> liveSettings;

		bool empty() const;
	};

	ProjectChange difference(const Project& before, const Project& after);

	// Marks a change of a slot, or of a hosted instrument's channel, as one that stored its running plugin's settings
	// (ProjectChange::liveSettings), and adds the values the plugin reported, also if they are equal before and after:
	// the plugin changes them itself without an undo step, and undo and redo must report the values of the settings
	// they load (#2986).
	void markLiveSettings(ProjectChange& change, ObjectId id, const Project& before, const Project& after);

	enum class Direction : uint8_t
	{
		Undo, // back to the state before
		Redo, // forward to the state after
	};

	void apply(Project& project, const ProjectChange& change, Direction direction);

	// A media file that renaming its clip renamed on the disk (#2892), from and to as MediaFile::path has them.
	struct FileRename
	{
		ObjectId media = 0;
		std::string from;
		std::string to;
	};

	struct HistoryStep
	{
		std::string action;  // what was done, e.g. "Add track"
		std::string time;    // when, ISO 8601 in UTC
		std::string details; // notes the user can add
		ProjectChange change;
		std::string merge; // a transaction's merge key: later transactions with the same key join this step
		uint64_t id = 0;   // given by History::record, growing with each step
		// Whether it changed mixer parameters (volume, pan, routing, the pre section, EQ, the strip, sends, inserts or
		// a bus's fader, reference manual p. 450): what a mixer's History tab lists (pp. 443-444).
		bool mixer = false;
		// The sampler track whose sample or settings it changed and nothing else, what the sampler panel's own undo
		// history lists (reference manual p. 730); 0: no such step.
		ObjectId samplerTrack = 0;
		// NOLINTNEXTLINE(readability-redundant-member-init): aggregate callers may omit this field, also with GCC
		std::vector<ObjectId> movedTracks{}; // explicit track moves, including moves within one folder
		// The files it renamed, in order: undo renames them back and redo again.
		// NOLINTNEXTLINE(readability-redundant-member-init): aggregate callers may omit this field, also with GCC
		std::vector<FileRename> renamedFiles{};
	};

	// Whether a change is a mixer parameter change (reference manual p. 450): a change of channels, slots or busses
	// and nothing else, so that what a track, an event or an automation lane changed is no mixer parameter change.
	bool mixerParameterChange(const ProjectChange& change);

	// The sampler track whose sample or settings a change changed (reference manual p. 730): its channel's sample,
	// parameters and A/B settings, and the pool's folders, files and clips that loading a sample adds, and nothing
	// else. 0: it is no such change, or it changed more than one sampler track.
	ObjectId samplerChange(const ProjectChange& change);

	// How many of the last steps the sampler panel's own history keeps (reference manual p. 730).
	inline constexpr size_t g_samplerHistorySteps = 20;

	// The steps before position() are done; the ones after it were undone and can be redone.
	class History
	{
	public:
		// Adds a done step. Steps that could be redone are discarded, the oldest ones beyond the limit dropped.
		void record(HistoryStep step);

		// Moves the position back and returns the step to undo, whose merge key it clears. Requires position() > 0.
		const HistoryStep& undo();

		// Moves the position forward and returns the step to redo. Requires position() < steps().size().
		const HistoryStep& redo();

		void clear();

		// Removes the last step. Requires that it is done: position() == steps().size() > 0.
		void removeLast();

		// Replaces the done steps from first to the position with step, or removes them without one. The steps after
		// the position stay. Requires first <= position().
		void join(size_t first, std::optional<HistoryStep> step);

		// 0 means no limit. Drops the oldest steps beyond a new limit.
		void setMaxSteps(size_t maxSteps);
		size_t maxSteps() const { return m_maxSteps; }

		size_t position() const { return m_position; }
		const std::vector<HistoryStep>& steps() const { return m_steps; }
		HistoryStep& step(size_t index) { return m_steps.at(index); }

	private:
		void trim();

		std::vector<HistoryStep> m_steps;
		size_t m_position = 0;
		size_t m_maxSteps = 0;
		uint64_t m_lastId = 0;
	};
}
