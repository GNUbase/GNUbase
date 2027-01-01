// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audiofile/audiofile.h"
#include "engine/dsp/timestretch.h"

#include <memory>
#include <utility>
#include <vector>

// Real-time warping of audio (#144, docs/features/warp.md): a file played through a time stretcher whose ratio follows
// a warp map, for musical mode and free warp.
namespace gnubase::engine::dsp
{
	// A point of a warp map: the source frame (of the file) plays at the target frame (of the warped audio, at the
	// file's sample rate). A map has two points at least, both increasing; it is linear between its points and goes
	// on with the slope of its last segment after it.
	struct WarpPoint
	{
		double source = 0.0;
		double target = 0.0;

		bool operator==(const WarpPoint& other) const { return source == other.source && target == other.target; }
	};

	// A point of a pitch map (#1368): from the target frame on, the audio plays shifted by semitones. A map is in
	// target order; before its first point nothing is shifted. A point that glides changes the pitch a little while the
	// audio plays on, as straightening a voice's vibrato does (#183).
	struct PitchPoint
	{
		double target = 0.0;
		double semitones = 0.0;
		bool glide = false;

		bool operator==(const PitchPoint& other) const
		{
			return target == other.target && semitones == other.semitones && glide == other.glide;
		}
	};

	// A point of a formant map (#183): from the target frame on, the formant envelope is shifted by semitones, on top
	// of the algorithm's own formant shift. The reader starts over at a point that doesn't glide.
	struct FormantPoint
	{
		double target = 0.0;
		double semitones = 0.0;

		bool operator==(const FormantPoint& other) const
		{
			return target == other.target && semitones == other.semitones;
		}
	};

	// A point of a gain map (#183): the linear gain at the target frame, interpolated between points; before the
	// first it is the first's and after the last the last's.
	struct GainPoint
	{
		double target = 0.0;
		double gain = 1.0;

		bool operator==(const GainPoint& other) const { return target == other.target && gain == other.gain; }
	};

	// The target of a source frame, and the source frame at a target: linear between points, the end segments' slopes
	// beyond them.
	double warpTarget(const std::vector<WarpPoint>& map, double source);
	double warpSource(const std::vector<WarpPoint>& map, double target);

	// Reads a file warped by a map whose first target is 0: frame t of this reader is the file's audio at
	// warpSource(map, t), stretched in real-time mode by the slope of the map there (clamped to the real-time
	// range). It is as long as the map's last target, and reads on for tail frames after it. A disk stream reads it
	// like any file, on its disk thread: seeking resets the stretcher and allocates nothing else. Where a segment's
	// slope is beyond the real-time range, the clamped ratio plays its audio too long or too short: the reader starts
	// over at the segment's end, as after a seek, so the audio after it is back where the map puts it. A pitch map
	// shifts the pitch of the audio from each of its points on, clamped to the real-time range, as global transposition
	// does (#1368). The stretcher's latency depends on the pitch, so the reader starts over at each pitch point too,
	// but for those that glide.
	// Where it starts over while reading on, it crossfades the next frames of the run it ends into the new run over a
	// few milliseconds, so that sustained audio doesn't step there (#1564).
	class WarpReader : public AudioFileReader
	{
	public:
		// Throws std::invalid_argument for a map with fewer than two points or a file the stretcher can't take.
		WarpReader(std::unique_ptr<AudioFileReader> source, std::vector<WarpPoint> map,
			const StretchAlgorithm& algorithm, const std::vector<PitchPoint>& pitch = {}, time::Samples tail = 0,
			const std::vector<FormantPoint>& formants = {}, const std::vector<GainPoint>& gains = {});
		~WarpReader() override;
		WarpReader(const WarpReader&) = delete;
		WarpReader& operator=(const WarpReader&) = delete;

		size_t read(float* buffer, size_t frames) override;
		bool padded() const override { return m_padded; }

	protected:
		bool seekTo(time::Samples frame) override;

	private:
		// Starts over at a frame of this reader: the stretcher reset, its start pad to feed and its latency to drop.
		void restart(time::Samples frame);
		// Feeds the stretcher the next input frames, up to the next point of the map.
		void feed();
		// Up to frames output frames of the current run into buffer, interleaved: fewer only at the source's end.
		size_t pull(float* buffer, size_t frames);
		// Fades frames output frames at buffer in over the run that the last restart ended, as far as the fade goes.
		void fadeIn(float* buffer, size_t frames);
		// Applies the gain map to the frames of buffer, starting at target frame first.
		void applyGain(float* buffer, size_t frames, time::Samples first) const;
		// The ratio of a segment of the map.
		double ratio(size_t segment) const;

		std::unique_ptr<AudioFileReader> m_source;
		std::vector<WarpPoint> m_map;
		struct Shift
		{
			time::Samples at = 0; // the target frame
			double semitones = 0.0;
			bool glide = false;
		};
		std::vector<Shift> m_pitch; // the pitch map
		size_t m_nextPitch = 0;     // its next point after the pitch set
		double m_baseFormant = 0.0; // the algorithm's own formant shift
		std::vector<FormantPoint> m_formants;
		std::vector<GainPoint> m_gains;
		std::unique_ptr<TimeStretcher> m_stretcher;
		std::vector<float> m_interleaved;
		std::vector<std::vector<float>> m_planar;
		std::vector<float*> m_pointers;
		time::Samples m_input = 0;     // the next source frame to feed; before 0 and after the end, silence
		time::Samples m_sourceAt = -1; // where the source reader is
		time::Samples m_position = 0;  // the next frame read() returns
		time::Samples m_output = 0;    // the frame of this reader that the stretcher puts out next
		size_t m_chunk = 0;            // how many frames it put out the last time in this run
		size_t m_drop = 0;             // output frames of latency still to drop
		time::Samples m_restartAt = 0; // the next pitch point or end of a segment beyond the real-time range
		bool m_final = false;          // the source's end and the silence after it were fed
		bool m_padded = false;         // silence was fed for frames that the source couldn't read
		std::vector<float> m_tail;     // the ended run's frames after its restart, interleaved: as many as the fade
		std::vector<float> m_nextTail; // the next restart's tail, faded in over m_tail before they swap
		size_t m_fade = 0;             // frames of the crossfade
		size_t m_faded = 0;            // frames of it done: m_fade when there is none
	};
}
