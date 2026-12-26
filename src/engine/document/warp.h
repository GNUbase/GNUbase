// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/dsp/warp.h"
#include "engine/schema.h"

#include <functional>
#include <map>
#include <optional>
#include <vector>

// Tempo matching and warping (#144, docs/features/warp.md): musical mode, a clip's definition grid (Auto Adjust and
// Manual Adjust), free warp markers, and where that makes an audio event's audio play.
namespace gnubase::engine
{
	class CommandContext;

	// How a clip's warp stretches its audio, and how far that can go while playing.
	dsp::StretchAlgorithm stretchAlgorithm(const ClipWarp& warp);
	dsp::StretchLimits realtimeLimits(const ClipWarp& warp);

	// The stretch parameters that commands take besides the preset (#1858), window, smear and formantShift: what they
	// do, and the algorithm that preset and they make of another. Throws a CommandError for values out of range.
	extern const char* const g_stretchParametersText;
	dsp::StretchAlgorithm stretchAlgorithmFrom(const Json& parameters, dsp::StretchAlgorithm algorithm);

	// Whether a clip's audio plays warped: in musical mode, with free warp markers, or stretched.
	bool warped(const Clip& clip);

	// Sorts a clip's free warp markers and throws a CommandError unless each is within the clip, none passes another
	// and no section between two of them, or one and the clip's ends, plays longer or shorter than the real-time range
	// of the clip's stretch preset allows: 4 times to a quarter as long for most (realtimeLimits). length is the clip's
	// in sample frames. A section that plays as it did with the markers before the edit, unchanged, give or take half a
	// frame (the rounding of a marker inserted on their map, #1266), is left as it is even beyond the range: a project
	// saved before the range was checked may have such sections, and an edit elsewhere in the clip doesn't make them
	// its problem (#1129). The clip's stretch counts in how long a section plays.
	void checkMarkers(ClipWarp& warp, time::Samples length, const std::vector<WarpMarker>& unchanged);

	// The earliest positions in ticks of the events that play a clip, and of those on inactive track versions.
	struct ClipEventStarts
	{
		std::optional<time::Ticks> playing;
		std::optional<time::Ticks> inactive;
	};

	// The clip's tempo in musical mode: its own, or without one the project's at the start of the first event that
	// plays it on the active track versions, without one there on an inactive version (at the project start without
	// any), from the starts of its events.
	double definitionTempo(const ClipWarp& warp, const time::TempoMap& tempo, const ClipEventStarts& starts);

	// The clip's tempo in musical mode: its own, or without one the project's at the start of the first event that
	// plays it on the active track versions, without one there on an inactive version (at the project start without
	// any), times its stretch: the tempo of the audio that, stretched, plays at the project's.
	double definitionTempo(const Project& project, const Clip& clip);

	// The definition tempo of every clip in the project, walking the events once rather than once per clip.
	std::map<ObjectId, double> definitionTempos(const Project& project);

	// Where an audio event's clip frames play through its clip's warp, relative to the event's start: through the warp
	// markers and, in musical mode, its definition and the project's tempo, times the clip's stretch. It is made from
	// the clip's warp, its definition tempo, its media length and sample rate, the project's sample rate and tempo map,
	// and the event's position in its track's time base, first clip frame and length, which project.get gives. An
	// unwarped clip plays at the ratio of the sample rates.
	class EventWarp
	{
	public:
		EventWarp(const ClipWarp& warp, double definitionTempo, double mediaLength, double mediaSampleRate,
			double sampleRate, const time::TempoMap& tempo, time::Position eventPosition, double eventOffset,
			double eventLength);
		// The event as the project has it.
		EventWarp(const Project& project, const AudioEvent& event);

		double warpedFrame(double frame) const;
		// Project samples after the event's start a clip frame plays at, and the clip frame that plays samples after
		// the event's start.
		double offset(double frame) const;
		double frameAt(double samples) const;
		double ratio() const { return m_ratio; }
		// How long the event would play without the clip's stretch: in ticks in musical mode, whose stretch is one of
		// beats, else in project samples.
		double unstretchedLength() const;
		// The clip frames to sample the map at: those of the markers and edited beats among them.
		std::vector<double> breaks() const;

	private:
		double beatAt(double frame) const;
		double samplesAt(double beats) const;

		const time::TempoMap* m_tempo = nullptr;
		double m_sampleRate = 0.0;
		double m_ratio = 1.0;
		double m_stretch = 1.0;
		double m_framesPerBeat = 0.0;
		double m_startTicks = 0.0;
		double m_startBeat = 0.0;
		double m_startFrame = 0.0;
		double m_startSamples = 0.0;
		double m_eventOffset = 0.0;
		double m_eventLength = 0.0;
		bool m_musical = false;
		std::vector<dsp::WarpPoint> m_markers;
		std::vector<dsp::WarpPoint> m_anchors; // source: the clip frame, target: the beat
	};

	// How many project samples after an audio event's start the clip frame plays: through the clip's warp markers,
	// and in musical mode through its definition and the project's tempo. For frames within the event.
	double warpedOffset(const Project& project, const AudioEvent& event, double frame);

	// The inverse of warpedOffset: the clip frame that plays offset project samples after the event's start.
	double warpedFrameAt(const Project& project, const AudioEvent& event, double offset);

	// The warp map an audio event of a warped clip plays by: its clip frames from offset to offset + length, to frames
	// at the clip's sample rate from the event's start, a point every 4096 clip frames and at every warp marker and
	// edited beat.
	std::vector<dsp::WarpPoint> warpMap(const Project& project, const AudioEvent& event);

	// What sizing an audio event with time stretch goes by (#2872): how long it would play without its clip's stretch,
	// in ticks for a clip in musical mode, else in project samples, and the stretches its clip can have within the
	// real-time stretcher's range, which the warp markers and the tempo stretch in too. A clip that is beyond the range
	// already can keep its stretch.
	struct StretchRoom
	{
		bool musical = false;
		double length = 0.0;
		double least = 1.0;
		double most = 1.0;
	};
	StretchRoom stretchRoom(const Project& project, const AudioEvent& event);

	// The highest tempo that moveWarp can give a clip: beyond the 999 BPM of the commands, so that a tempo comes back
	// when the edit that raised it is taken back, even after some of them.
	constexpr double g_maxMovedTempo = 1e6;

	// A clip's free warp markers and ends as a map from clip frames to the frames they play at.
	std::vector<dsp::WarpPoint> clipWarpMap(const ClipWarp& warp, time::Samples length);

	// Where an edit took a clip's audio: the map from where it was heard before the edit to where it is heard now,
	// for the clip's warp map old before the edit. at takes an audio frame before the edit to its frame after,
	// linear between the old audio frames in breaks, which must lie within the clip. Audio in front of the first
	// break plays as before, and each stretch between breaks keeps its played shape, scaled by how many frames the
	// edit gave it. breaks here are where the given audio frames are heard before the edit.
	struct HeardMap
	{
		std::vector<dsp::WarpPoint> map;
		std::vector<double> breaks;
	};
	HeardMap heardMap(
		const std::vector<dsp::WarpPoint>& old, const std::function<double(double)>& at, std::vector<double> breaks);

	// Moves a clip's warp with its audio, whose frames an edit took to at(frame), linear between breaks, frames of the
	// clip before the edit, when it was oldLength frames long and at length frames now: its markers, and its grid. The
	// markers' targets and the grid aren't frames of the audio but of where it is heard, so they go by where the breaks
	// are heard: audio in front of the first one plays as before. The grid's tempo changes with the audio at the clip's
	// end, and beats around the breaks are edited to where they went.
	void moveWarp(ClipWarp& warp, const std::function<double(double)>& at, std::vector<double> breaks,
		time::Samples oldLength, time::Samples length, double sampleRate);

	// Moves a clip's definition grid with its audio after an edit that changes its length: gridStart and edited
	// beats follow moved from their warped frames before the edit, beats whose old frame skipped is true for go, and
	// beats around bends (warped frames before the edit where moved changes slope) are edited to where they went, so
	// the grid stays on the audio. In musical mode the tempo changes with the audio at the clip's end. oldLength and
	// length are the clip's frames before and after; sampleRate is the clip's media sample rate.
	void moveGrid(ClipWarp& warp, const std::function<double(double)>& moved, const std::vector<double>& bends,
		const std::function<bool(double)>& skipped, time::Samples oldLength, time::Samples length, double sampleRate);

	// The beat of a clip's definition grid that a clip frame plays at, following its warp markers: beat 0 at its grid
	// start, whole beats where its definition puts them. For a clip in musical mode (#753).
	double definitionBeatAt(const Project& project, const Clip& clip, double frame);

	// Where an event that plays by a warp map plays its clip's start and end and the inner ends of the clip's fades,
	// in frames from the event's start at the clip's sample rate: through the map, and beyond it with the slope of its
	// end segments. Playback fades the clip in and out there, and flattening renders those fades.
	// ponytail: before and after the event the map's end slopes stand in for the warp, which may differ there.
	struct WarpedClipEdges
	{
		time::Samples start = 0;
		time::Samples fadeInEnd = 0;
		time::Samples fadeOutStart = 0;
		time::Samples end = 0;
	};
	WarpedClipEdges warpedClipEdges(const Clip& clip, time::Samples length, const std::vector<dsp::WarpPoint>& map);

	// An audio event's JSON (toJson), and for an event of a warped clip what follows its warp: playedLength, the
	// project samples from its start to its end (eventSpan), and fadeRoom, the frames its fades may take together
	// (fadeRoom). For project.get and the events' announcements, so the project window draws it where it plays.
	Json audioEventJson(const Project& project, const AudioEvent& event);
	// Adds playedLength and fadeRoom to the JSON of an event of a warped clip.
	void addWarpedLengths(Json& json, const Project& project, const AudioEvent& event);

	// Announces audioEvent.changed with audioEventJson for the events of after whose playedLength or fadeRoom differs
	// from before, as after a tempo change or a warp edit, and for warped events that changed, whose announcements
	// toJson made. ProjectModel calls it after every edit, undo and redo. It reads only before's sample rate, tempo,
	// media, clips and audio events: undo and redo pass a before that holds only those (#1266), so a read of another
	// field would see it empty there, and only there.
	void announceWarpedEvents(const Project& before, const Project& after, CommandContext& context);
}
