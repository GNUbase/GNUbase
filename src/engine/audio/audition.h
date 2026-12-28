// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/playback.h"
#include "engine/audiofile/audiofile.h"
#include "engine/graph/events.h"
#include "platform/rt/seqlockpair.h"
#include "platform/rt/snapshotpublisher.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	// Auditions audio tracks (#470, reference manual pp. 252-253), or one media file on its own or with a clip's
	// fades, as the sample editor plays its clip (#730, #860, p. 630): plays its events, or the file, from a
	// position, as the play tool does while the mouse is pressed, or scrubs them forwards and backwards at the speed
	// new positions come in, as the scrub tool does. Either goes straight to the main mix's device ports, past the
	// track's channel (fader, pan, mute, effects) and without the transport. docs/features/audition.md describes it.
	class Audition
	{
	public:
		// What is auditioned: an audio track, a media file, with the clip whose fades it plays it with (0 for
		// what isn't), an audio file that isn't the project's, by its path (empty for none), or a track of the audio CD
		// in a drive.
		struct Subject
		{
			ObjectId track = 0;
			ObjectId media = 0;
			ObjectId clip = 0;
			std::string file;
			std::string cdDrive; // its id; empty for no CD
			int cdTrack = 0;

			bool operator==(const Subject& other) const
			{
				return track == other.track && media == other.media && clip == other.clip && file == other.file &&
					cdDrive == other.cdDrive && cdTrack == other.cdTrack;
			}
			bool operator!=(const Subject& other) const { return !(*this == other); }
		};

		Audition();
		virtual ~Audition() = default;
		Audition(const Audition&) = delete;
		Audition& operator=(const Audition&) = delete;

		// Command thread: plays the subject from position on, streamed from its clips, up to end (exclusive, a
		// position of source's playlist), then nothing until stop. channels: the main mix's; maxFrames: the device's
		// block size. together: further tracks that play with source, each from its own playlist. loop: from end on it
		// goes back to position without a gap, until stop; the stretch is then at least shortestLoop long. warps: media
		// played through a stretcher of their own, as the previewer plays a file at another speed or pitch (#196).
		void play(const Subject& subject, const Playback::Track& source, std::map<ObjectId, std::string> mediaPaths,
			double sampleRate, time::Samples position, time::Samples end, int channels, uint32_t maxFrames,
			float level = 1.0f,
			std::optional<std::vector<std::pair<time::Samples, time::Samples>>> sections = std::nullopt,
			const std::vector<Playback::Track>& together = {}, bool loop = false,
			const std::map<ObjectId, Playback::Warp>& warps = {});

		// Command thread: changes the level of what plays, without restarting it: the state's serial stays, so the
		// audio thread goes on where it is (audition.setLevel, the previewer's Preview Level fader).
		void setLevel(float level);

		// The shortest stretch play loops, in samples: each pass needs disk streams of its own, and a track has only
		// so many for the passes in a block and those cued ahead.
		static time::Samples shortestLoop(double sampleRate, uint32_t maxFrames);

		// Command thread: plays the subject from where the audio thread got to in the last scrub of it (where that
		// one starts if it hasn't played yet), to position, forwards or backwards, in seconds (default: the time since
		// that scrub, from 0.01 to 0.1 seconds), so speed and pitch follow how fast the positions come. The first
		// scrub of a subject only sets where the next one starts.
		void scrub(const Subject& subject, const Playback::Track& source,
			const std::map<ObjectId, std::string>& mediaPaths, double sampleRate, time::Samples position,
			std::optional<double> seconds, int channels);

		// Command thread: ends playing or scrubbing, closes the files that played, and frees what the audio thread
		// played, after the block it plays it in if it is in the middle of one.
		void stop();

		// Command thread: the disk streams open for playing.
		size_t voices() const { return m_playback.voices(); }

		// Any thread: the serial of the last state that played up to its end, 0 for none; the audio thread sets it
		// (a relaxed store), so that the cue thread notices it without a lock and has the command thread end the
		// audition (audition.update).
		uint64_t endedSerial() const { return m_ended.load(std::memory_order_relaxed); }

		// Command thread: whether the state that plays now reached its end; the caller then stops it.
		bool ended() const;

		// Command thread: what is auditioned (both 0 for nothing), and whether it scrubs.
		const Subject& subject() const { return m_subject; }
		bool scrubbing() const { return m_scrubbing; }
		// Command thread: whether what plays loops.
		bool looping() const { return m_looping; }

		// Any thread but the audio thread: positions the disk streams of the tracks that play, ahead of the audio
		// thread while it reads them (reading), else exactly where it plays next (offline rendering, between blocks).
		void cue(time::Samples window, bool reading);
		bool waitUntilBuffered(std::chrono::milliseconds timeout) { return m_playback.waitUntilBuffered(timeout); }
		std::set<std::string> unbuffered() const { return m_playback.unbuffered(); }
		std::set<std::string> takeSilenced() { return m_playback.takeSilenced(); }
		void setOpenFile(Playback::OpenFile open) { m_playback.setOpenFile(std::move(open)); }

		// Audio thread: adds what it plays in this block to the device outputs, channel by channel to the ports
		// (-1: none).
		void process(
			float* const* outputs, int outputChannels, const std::vector<int>& ports, uint32_t frames) noexcept;

	protected:
		// cue() calls this after reading where the audio thread plays and before cueing the streams from there. The
		// audio thread goes on meanwhile; tests override it to play blocks at that moment. It runs with the
		// audition's mutex held: an override may run the audio thread's side (process), but play, scrub and stop
		// take that mutex and would deadlock in it.
		virtual void playedRead() {}
		// play() calls this after it has cued the streams at its position and before its state is out, while the cue
		// thread is held off: a cue for the state before would take the voices just cued where the state before
		// needs new ones (#1136). Tests override it to cue at that moment; it runs without the audition's mutex.
		virtual void startCued() {}

	private:
		// What the audio thread plays.
		struct State
		{
			uint64_t serial = 0; // counts up with each new state
			int channels = 0;
			// Playing: the tracks' players from start to end, and their output, channels blocks of maxFrames frames.
			std::vector<std::shared_ptr<TrackPlayer>> players;
			time::Samples start = 0;
			time::Samples end = 0;
			bool loop = false; // from end back to start, on and on
			uint32_t maxFrames = 0;
			float level = 1.0f;
			std::optional<std::vector<std::pair<time::Samples, time::Samples>>> sections;
			std::vector<float> buffer;
			std::vector<float*> audio; // into buffer, per channel
			// Scrubbing: frames of channels samples to play once.
			std::shared_ptr<const std::vector<float>> scrub;
		};

		void publish(std::unique_ptr<State> state);
		// The track's front layer from start on, frames frames of channels samples, read from its clips.
		std::vector<float> read(const Playlist& playlist, const std::map<ObjectId, std::string>& mediaPaths,
			double sampleRate, time::Samples start, time::Samples frames, int channels);

		Playback m_playback; // before m_states: their players use it

		// Command side.
		Subject m_subject;
		bool m_scrubbing = false;
		bool m_looping = false;
		// The last scrub: from and to, in frames frames (0 for none: to is where the next one starts), and the serial
		// of its state.
		time::Samples m_scrubFrom = 0;
		time::Samples m_scrubTo = 0;
		size_t m_scrubFrames = 0;
		uint64_t m_scrubSerial = 0;
		std::chrono::steady_clock::time_point m_lastScrub;
		std::map<ObjectId, std::unique_ptr<AudioFileReader>> m_readers; // while scrubbing; null where opening failed
		std::map<ObjectId, std::string> m_readerPaths;                  // the media files m_readers were opened from
		uint64_t m_serial = 0;
		std::mutex m_mutex; // guards what cue reads: whether it plays, the serial, start and loop of its state
		bool m_cuePlaying = false;
		uint64_t m_cueSerial = 0;
		time::Samples m_cueStart = 0;
		TransportSettings m_cueSettings; // cycles over what loops

		rt::SnapshotPublisher<State> m_states;
		// Audio thread.
		uint64_t m_playing = 0; // the serial of the state it plays
		time::Samples m_position = 0;
		float m_gain = 1.0F;   // the level it last played at, ramped to the state's level over a block
		size_t m_scrubbed = 0; // frames of the scrub played
		graph::EventBuffer m_eventsIn;
		graph::EventBuffer m_eventsOut;
		// Written by the audio thread after each block: the state's serial and the position it plays next, or while it
		// scrubs, the frames of the scrub it played.
		rt::SeqLockPair<uint64_t, time::Samples> m_played;
		std::atomic<uint64_t> m_ended{0}; // the serial of the last state whose end the audio thread reached
	};
}
