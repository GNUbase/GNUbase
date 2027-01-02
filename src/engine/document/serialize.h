// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/schema.h"
#include "plugin/extensions.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// The project document as JSON: what project.get returns and the events carry, and what the DAWproject extension
// entry stores. projectFromJson(toJson(project)) gives back the same project, except for the newer build's grid types
// in its snap settings (SnapSettings::newerGrids), which only saving writes (saveDawProject), and the heights and
// fold states that the track layout keeps of removed tracks for undo, which projectFromJson leaves out (#1131).
namespace gnubase::engine
{
	// Note velocities and controller values are 0 to 1 in JSON, whatever the internal resolution.
	inline constexpr double g_maxVelocity = 65535.0;
	inline constexpr double g_maxControllerValue = 4294967295.0;

	const char* trackTypeName(TrackType type);
	std::optional<TrackType> trackTypeFromName(const std::string& name);
	const char* controllerTypeName(ControllerType type);
	std::optional<ControllerType> controllerTypeFromName(const std::string& name);
	const char* controllerCurveName(ControllerCurve curve);
	std::optional<ControllerCurve> controllerCurveFromName(const std::string& name);
	const char* timeBaseName(time::TimeBase base);
	time::TimeBase timeBaseFromName(const std::string& name);
	const char* directionName(BusDirection direction);
	// A child bus's parentChannels. Numbers beyond int are -1, which busProblem refuses, rather than wrapping around
	// to channels that exist.
	std::vector<int> parentChannelsFromJson(const Json& json);
	const char* fadeShapeName(FadeShape shape);
	std::optional<FadeShape> fadeShapeFromName(const std::string& name);
	const char* fadeInterpolationName(FadeInterpolation interpolation);
	std::optional<FadeInterpolation> fadeInterpolationFromName(const std::string& name);
	const char* crossfadeModeName(CrossfadeMode mode);
	std::optional<CrossfadeMode> crossfadeModeFromName(const std::string& name);

	// The names of every fade shape, crossfade mode and fade interpolation, for schemas.
	std::vector<std::string> fadeShapeNames();
	std::vector<std::string> crossfadeModeNames();
	std::vector<std::string> fadeInterpolationNames();

	Json toJson(const Fade& fade);
	Json toJson(const Crossfade& crossfade); // null without one
	// A crossfade as toJson has it, none for null; unknown names, points that aren't valid and splice points outside
	// 0 to 1 throw std::invalid_argument.
	Crossfade crossfadeFromJson(const Json& json);
	Json toJson(const AutoFades& settings);
	// An audio event's volume curve: [{position, volume, curve}], and back, unchecked.
	Json toJson(const std::vector<VolumePoint>& curve);
	std::vector<VolumePoint> volumeCurveFromJson(const Json& json);
	// A fade: {length, shape}, with points [{position, gain}] and interpolation if it has points.
	// The inverses. Missing properties keep the value of fallback, except that a shape without points drops
	// fallback's points; unknown names and points that aren't valid (validFadePoints) throw std::invalid_argument.
	Fade fadeFromJson(const Json& json, const Fade& fallback = {});
	AutoFades autoFadesFromJson(const Json& json, const AutoFades& fallback = {});

	// A color set as an array of {name, color}, and back: at least one color, each #rrggbb, or std::invalid_argument.
	Json toJson(const std::vector<ProjectColor>& colors);
	std::vector<ProjectColor> colorsFromJson(const Json& json);

	// The automation panel's Settings page as automation.get has it, and back: automationSettingsFrom changes those the
	// JSON has with a valid value (automation.set's schema refuses the others) and leaves the rest as they are.
	Json toJson(const AutomationSettings& settings);
	AutomationSettings automationSettingsFrom(const Json& json, AutomationSettings settings = {});

	// The CC Automation Setup dialog (reference manual pp. 1183-1185): global and individual controller settings.
	// The names are as ccAutomation.get and ccAutomation.set take them. Unknown names throw std::invalid_argument.
	const char* ccRecordDestinationName(CcRecordDestination destination);
	std::optional<CcRecordDestination> ccRecordDestinationFromName(const std::string& name);
	const char* ccMergeModeName(CcAutomationMergeMode mode);
	std::optional<CcAutomationMergeMode> ccMergeModeFromName(const std::string& name);
	// The names the schemas offer: the global merge mode among the concrete modes, an individual one with
	// UseGlobalSettings too.
	std::vector<std::string> ccGlobalMergeModeNames();
	std::vector<std::string> ccControllerMergeModeNames();
	Json toJson(const CcAutomationSettings& settings);
	// Changes those the JSON has with a valid value and leaves the rest as they are; a controllers array replaces the
	// individual settings it has. Unknown names, out-of-range values and a controller listed more than once throw
	// std::invalid_argument.
	CcAutomationSettings ccAutomationSettingsFrom(const Json& json, CcAutomationSettings settings = {});

	// The project setup's settings, which project.get has at its top level. projectSetupFromJson changes those the
	// JSON has, and throws std::invalid_argument for unknown names, values out of range and a record file type and
	// bit depth that recording can't write together.
	Json toJson(const ProjectSetup& setup);
	ProjectSetup projectSetupFromJson(const Json& json, const ProjectSetup& fallback = {});

	const char* markerTypeName(MarkerType type);
	std::optional<MarkerType> markerTypeFromName(const std::string& name);

	Json toJson(const Bus& bus);
	// Partial hardware routing edit; throws invalid_argument for inconsistent slots or mappings.
	void changeHardwareRouting(Bus& bus, const Json& json);
	Json toJson(const Track& track);
	// The lanes of a track's soloLanes, each once and ascending; what is no lane (0 to 1000) is left out.
	std::vector<int> soloLanesFromJson(const Json& json);
	Json toJson(const Channel& channel);
	// Which side-chain input of a plugin a send's or direct route's JSON names (#74), 0 without one or for one no
	// plugin has.
	uint32_t sideChainInputFromJson(const Json& route);
	// A channel's directRouting object, with these switches on (bit 0 for slot 1).
	Json directRoutingJson(const Channel& channel, uint8_t actives);
	Json toJson(const Send& send);
	// A channel's cue send, as channel.set takes it: its slot (1 to 8), on, level, pan and preFader, with its surround
	// panner settings and speaker states where they aren't the defaults.
	Json toJson(const CueSend& send, int slot);
	void readSendPanning(Send& send, const Json& json);
	// The surround panner's settings of a send or cue send: its eleven panner fields (front to sourceSize), as
	// channel.set's surround objects have them, and back; readPannerSurround changes the fields the JSON has and throws
	// std::invalid_argument for values out of range.
	Json pannerSurroundToJson(const SurroundPan& settings);
	void readPannerSurround(const Json& json, SurroundPan& settings, const std::string& name);
	// A panner's speaker states (p. 829) as channel.set's speakerStates, without the speakers that have none, and back;
	// readSpeakerStates changes the flags the JSON has and throws std::invalid_argument for an unknown speaker.
	Json speakerStatesToJson(const SpeakerStates& states);
	void readSpeakerStates(const Json& json, SpeakerStates& states, const std::string& name);
	Json toJson(const CueMix& cue);
	// After the first `count` sends came from a file: files from before sixteen sends (#1864) have eight or fewer. When
	// all of those have their panner linked to the channel's, the others are linked too, so that the Link button of
	// the sends stays lit.
	void linkSendPannersLikeTheFile(std::array<Send, g_maxSends>& sends, size_t count);
	// A channel's strip sections as its pre, eq, strip and surround objects (a bus's without surround), and back:
	// sectionsFromJson changes what the JSON has and throws std::invalid_argument for values out of range.
	Json toJson(const ChannelSections& sections, bool bus = false);
	ChannelSections sectionsFromJson(const Json& json, const ChannelSections& fallback = {});
	// A MIDI or instrument channel's MIDI modifiers, and back: modifiersFromJson changes what the JSON has and throws
	// std::invalid_argument for values out of range.
	Json toJson(const midi::Modifiers& modifiers);
	midi::Modifiers modifiersFromJson(const Json& json, const midi::Modifiers& fallback = {});
	// A MIDI or instrument channel's note expression setup, and back: noteExpressionFromJson changes what the JSON
	// has, the inputs each in what it gives of input, min and max, and throws std::invalid_argument for unknown
	// expressions and messages and values out of range, or while loading a project leaves out unknown expressions,
	// takes unknown messages as none and clamps the values.
	Json toJson(const NoteExpressionSetup& setup);
	NoteExpressionSetup noteExpressionFromJson(const Json& json, const NoteExpressionSetup& fallback, bool loading);
	// A MIDI or instrument channel's MIDI inserts or, with sends, its MIDI sends, and back: effectRackFromJson changes
	// what the JSON has, each slot in what it has (a slot that gets another effect starts from its defaults), and
	// throws std::invalid_argument for unknown effects and values out of range. Parameters go by their keys
	// (processors::parameterKey).
	Json toJson(const midi::EffectRack& rack, bool sends);
	midi::EffectRack effectRackFromJson(const Json& json, const midi::EffectRack& fallback, bool sends);
	// Standard base64 with padding, as a slot's state is stored in the project.
	std::string toBase64(const std::vector<uint8_t>& bytes);
	// The inverse of toBase64; nothing for text that isn't base64 with padding.
	std::optional<std::vector<uint8_t>> fromBase64(const std::string& text);
	Json toJson(const Slot& slot); // its state as base64
	// A plugin slot as toJson(const Slot&) has it, and back, checked as the slot commands check it: throws
	// std::invalid_argument for a slot they wouldn't make.
	Slot readSlot(const Json& item);
	Json toJson(const MediaFile& media);
	// A position in frames that may be between two of them: a whole number where it is one.
	Json frameJson(double frame);
	// A clip's offline process (#141) with its settings as an object, and back.
	Json toJson(const OfflineProcess& process);
	OfflineProcess offlineProcessFromJson(const Json& json, time::Samples sourceLength);
	Json toJson(const ClipRegion& region);
	Json toJson(const Project& project, const Clip& clip);
	Json toJson(const ClipWarp& warp);
	ClipWarp clipWarpFromJson(const Json& json); // as saved: values out of range clamped, edits out of order left out
	Json toJson(const PoolFolder& folder);
	Json toJson(const AudioEvent& event);
	Json toJson(const AudioPart& part);
	Json toJson(const Note& note);
	// A note's lyrics (#1860) as {text, hyphen, extender, language, phonemes}, the defaults left out, and back: name
	// names it in errors. Throws std::invalid_argument for values of a wrong type or longer than 256 bytes.
	Json toJson(const NoteLyric& lyric);
	NoteLyric lyricFromJson(const Json& json, const std::string& name);
	Json lyricSchema();
	// A note's expression points (Note::expressions) from [{type, position, value}], sorted by position; name names
	// them in errors. Throws std::invalid_argument for unknown types, negative positions, positions past longest (the
	// longest project, longestProjectTicks, so that the note's start plus one can't overflow: #1831) and values out of
	// range, or while loading a project leaves out points of unknown types and clamps the others, as the note's other
	// values; loading's cutAtLongest cuts the positions then.
	std::vector<ExpressionPoint> expressionsFromJson(
		const Json& json, const std::string& name, time::Ticks longest, bool loading = false);
	// The schema of a note's expression type: a common or MIDI expression's name, or plugin<id> for a plugin's own
	// expression (#1516).
	Json expressionTypeSchema();
	// The schema of a note's expressions in commands.
	Json expressionsSchema();
	// A plugin's own note expression as plugin.noteExpressions and the document's metadata carry it (#1516): its id,
	// type, name, shortName, unit, minimum, maximum, default, stepCount and the bipolar, oneShot and absolute flags.
	Json noteExpressionJson(const plugin::NoteExpressionInfo& info);
	plugin::NoteExpressionInfo noteExpressionFromJson(const Json& json);
	Json noteExpressionSchema();
	Json toJson(const Controller& controller);
	// A controller's type and the values the type uses, without checking them; the others are zero. Its id and
	// position are left to the caller.
	Controller controllerFromJson(const Json& json);
	Json toJson(const MidiPart& part);
	Json toJson(const Marker& marker);
	Json toJson(const VideoEvent& videoEvent);
	const char* automationTargetTypeName(AutomationTargetType type);
	std::optional<AutomationTargetType> automationTargetTypeFromName(const std::string& name);
	// Whether json is a parameter id: a whole number from 0 to UINT32_MAX.
	bool isParameterId(const Json& json);
	const char* automationShapeName(AutomationShape shape);
	std::optional<AutomationShape> automationShapeFromName(const std::string& name);
	// {"type": ..., plus "parameter" for instrument, "number" and "channel" for controller, "channel" for pitchBend
	// and channelPressure}.
	Json toJson(const AutomationTarget& target);
	Json toJson(const AutomationPoint& point);
	Json toJson(const AutomationLane& lane); // with its points, sorted by position
	// {"hidden": [ids], "hiddenTypes": [types], "channelWidth": step, "sectionHeight": step}
	Json toJson(const MixerView& view);
	// {hidden, sync, configurations: [{name, hidden}], configuration}; trackVisibilityFromJson takes what is valid
	// JSON and leaves out the rest, and the project load checks the values as trackVisibility.set does
	// (sanitizeTrackVisibility).
	Json toJson(const TrackVisibility& visibility);
	TrackVisibility trackVisibilityFromJson(const Json& json);
	// A track's height in the track list, in dp before vertical zoom: trackLayout.set's range.
	inline constexpr double g_minTrackHeight = 20.0;
	inline constexpr double g_maxTrackHeight = 400.0;
	// {heights: [{track, height}], laneHeights: [{track, lane, height}], folded}, without laneHeights while no lane of
	// the project's tracks has one; trackLayoutFromJson takes what is valid and leaves out the rest, and brings heights
	// into the range.
	Json toJson(const TrackLayout& layout, const Project& project);
	TrackLayout trackLayoutFromJson(const Json& json);
	// {workspaces: [{name, layout}], active: {type, name}}; workspacesFromJson takes what is valid.
	Json toJson(const ProjectWorkspaces& workspaces);
	ProjectWorkspaces workspacesFromJson(const Json& json);
	// {id, name, channels, volume, pan, mute, record, eq, dynamics, sends, inserts, automation, routing, selection,
	// vca}; linkGroupFromJson leaves what the JSON doesn't have.
	Json toJson(const LinkGroup& group);
	LinkGroup linkGroupFromJson(const Json& json, const LinkGroup& fallback = {});
	// {id, name, sounds: [{pitch, name, snap, mute, iNote, oNote, channel (null: Any), output, displayNote, notehead,
	// voice, instrumentType, technique}], order}. The sound's pitch is its index. drumSoundFromJson leaves what the
	// JSON doesn't have and throws std::invalid_argument, naming the field, for a value a sound can't have;
	// drumMapFromJson does too, also for an order that isn't each pitch once.
	Json toJson(const DrumMap& map);
	DrumSound drumSoundFromJson(const Json& json, DrumSound sound);
	DrumMap drumMapFromJson(const Json& json, DrumMap map);
	// [{"position": ticks, "bpm": ..., "ramp": ...}], and back; tempoFromJson throws std::invalid_argument for points a
	// tempo map can't have.
	Json toJson(const time::TempoMap& tempo);
	time::TempoMap tempoFromJson(const Json& points);

	// The visible tempo limits as project.get and tempo.limitsChanged report them and the project file keeps them
	// (tempo.cpp): lower and upper in BPM, null for one that follows the tempo events. setTempoLimits changes those
	// that limits has, and throws std::invalid_argument for limits that tempo.setLimits refuses.
	Json tempoLimitsJson(const Project& project);
	void setTempoLimits(Project& project, const Json& limits);

	// The arranger (#167) as arranger.get describes it, arranger.changed announces it and the project file keeps it:
	// the arranger track (0 for none); its events in timeline order, positions in the track's time base and start
	// and end in samples; the chains with their steps, the active chain (chain), mode and jumpMode.
	Json arrangerJson(const Project& project);

	// The transpose track (#168) as transpose.get describes it, transpose.changed announces it and the project file
	// keeps it: the transpose track (0 for none); its events in timeline order, positions in the track's time base and
	// start in samples, with their values; mute, keepInOctave and lock.
	Json transposeJson(const Project& project);

	// The whole project, with the tracks from top to bottom. The id counter is left out: undo doesn't restore it,
	// so that ids stay unique.
	Json toJson(const Project& project);
	// The transport's state, which only saveDawProject writes into the project's JSON; values that are missing are the
	// defaults.
	Json toJson(const TransportState& state);
	TransportState transportStateFrom(const Json& json);

	// The inverse of toJson(const Project&). Ids continue at nextId if the JSON has it, or else after the highest
	// id. Throws std::exception for JSON that isn't such a project, and std::invalid_argument for automation that
	// the automation commands wouldn't make: on no track or bus, with an unknown target, or with points whose
	// position, value or curve isn't a finite number in its range. A lane for a target that its track lacks, or for a
	// send or direct routing slot whose number is out of range, is left out (#2954). Direct routing slots that repeat
	// an earlier slot's destination are dropped, keeping the first, and levels beyond the faders' range come to its
	// end (#2956). If warnings is given, each repair is appended there.
	Project projectFromJson(const Json& json, std::vector<std::string>* warnings = nullptr);
}
