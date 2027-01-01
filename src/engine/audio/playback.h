// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/fades.h"
#include "engine/audio/transport.h"
#include "engine/audiofile/diskstream.h"
#include "engine/document/document.h"
#include "engine/dsp/warp.h"
#include "engine/graph/processor.h"
#include "platform/rt/snapshotpublisher.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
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
	struct RenderSnapshot;
	struct RenderChannel;
	struct RenderPlace;

	// A fade on a stretch of the timeline, in the project's samples: a fade in is silent before start and at full
	// volume from end on, a fade out at full volume before start and silent from end on.
	struct GainRamp
	{
		GainRamp() = default;
		GainRamp(time::Samples start, time::Samples end, Fade curve, bool out,
			std::optional<time::Samples> splice = std::nullopt)
			: start(start), end(end), curve(std::move(curve)), out(out), splice(splice)
		{
		}

		time::Samples start = 0;
		time::Samples end = 0;
		Fade curve; // its shape or points; the length isn't used
		bool out = false;
		// Where the curve is halfway (a crossfade's splice point, Crossfade::splicePoint), if not the middle: the
		// curve's two halves stretch to the ends from there, so a fade out and a fade in with the same splice point
		// and mirrored curves still add up to 1.
		std::optional<time::Samples> splice;

		// The gain at a position (fades.h): a fade in at start + n has fadeGain(curve, n / (end - start)), a fade
		// out at end - n has fadeGain(curve, n / (end - start)); through a splice point, n goes up to it from start
		// over half the curve and on from it to end over the other half. So a fade in and a fade out over the same
		// range, with mirrored curves and the same splice point, add up to 1 at every sample.
		double gainAt(time::Samples position) const noexcept;
	};

	// A stretch of an audio track's playback: a section of one event's clip.
	struct PlaylistEntry
	{
		time::Samples start = 0; // in the project's samples
		time::Samples end = 0;
		ObjectId media = 0;
		time::Samples frame = 0; // the clip's frame at start, at the project's sample rate
		float gain = 1.0f;
		int channels = 1; // the clip's
		ObjectId event = 0;
		// Its event's fades and its clip's, and behind the front those of the transitions that join it to the event
		// in front. Filled when the playlist is built; the audio thread only reads them.
		std::vector<GainRamp> ramps;
		std::vector<GainPoint> curve; // its event's volume curve, in the project's samples

		// The gain at a position: the event volume times its volume curve and every fade.
		float gainAt(time::Samples position) const noexcept;
		// Whether a fade or the volume curve changes the gain anywhere from position to position + frames.
		bool fades(time::Samples position, time::Samples frames) const noexcept;
	};

	// Entries sorted by start that never overlap.
	using PlaylistLayer = std::vector<PlaylistEntry>;

	// What an audio track plays. The first layer is the front: where events overlap, the one with the highest front
	// (frontOf: the one added last, or brought to the front last), then rank, then id plays. A muted event plays
	// nothing; whether it hides what lies behind it follows treatMutedLikeDeleted: treated as deleted, it hides nothing
	// and the event behind it plays, else it keeps its place in the stack and silences what lies behind it. The layers
	// after the front hold what plays along with it where events crossfade: the event that fades out under the one that
	// fades in, or the one that fades in under the end of the one in front, and events joined to those by crossfades of
	// their own.
	struct Playlist
	{
		std::vector<PlaylistLayer> layers;
	};

	// treatMutedLikeDeleted is the user setting editing.treatMutedAudioLikeDeleted (reference manual pp. 228, 1597).
	Playlist makePlaylist(const RenderSnapshot& snapshot, const RenderChannel& channel, bool treatMutedLikeDeleted);

	// Where makePlaylist has each event of a track play, by id, with the pieces of a split joined.
	std::map<ObjectId, RenderPlace> eventPlaces(
		const RenderSnapshot& snapshot, const RenderChannel& channel, bool treatMutedLikeDeleted);

	// A playlist of only the given events of a track's playlist: each layer keeps the entries of those events, with
	// the fades and crossfade curves the whole track's playlist built for them. For auditioning chosen events.
	Playlist onlyEvents(const Playlist& playlist, const std::set<ObjectId>& events);

	// Plays the clips of audio tracks from disk streams. Each track has a few voices: disk streams of its clips that
	// the command thread positions ahead of time ("cueing") wherever playback enters a playlist entry: the cursor
	// when playback starts or locates, the start of each next entry, and the cycle's left locator. At such a point
	// the audio thread switches to the voice waiting there, so entries and cycle jumps start at their exact sample;
	// within an entry it reads on from the same voice. A voice that isn't there in time leaves silence, counted as a
	// dropout.
	class Playback
	{
	public:
		// Where the transport is, for cueing.
		struct Cue
		{
			time::Samples position = 0;
			bool playing = false; // the audio thread reads the voices meanwhile; else they are cued exactly
			TransportSettings settings;
			time::Samples window = 0; // how far ahead along the playback path to cue
			// Arranger mode (#167): the plan the transport plays and where it is in it; none plays no chain.
			const ArrangerPlan* arranger = nullptr;
			ArrangerState arrangerState;
			time::Samples enter = -1; // where an entering arrangerState enters, if not at position: past the pre-roll
			// For an exact cue while the audio thread plays on from there until it goes to position, as a locate while
			// playing or an audition that replaces another makes: the voices it reads and those waiting just ahead of
			// it stay where they are, and the cue gets others. -1 for none.
			time::Samples playsOn = -1;
			// With playing: playback starts at position, or has only just started there, as when a count-in ends, a
			// transport start goes out or an audition plays its first block meanwhile. An entry at the cursor keeps a
			// voice the audio thread reads near it or one waiting exactly there, and else gets one there, not ahead.
			bool starting = false;
		};

		struct Track
		{
			ObjectId channel = 0;
			std::shared_ptr<const Playlist> playlist;
			// Opens what its playlist plays instead of the media file, such as an audio CD's track.
			std::function<std::unique_ptr<AudioFileReader>()> source = nullptr;
		};

		// Voices per track, and the disk stream buffer of each. Where events crossfade, two entries play at once.
		explicit Playback(size_t voicesPerTrack = 16, const DiskStreamSettings& streams = {4096, 8});
		virtual ~Playback();
		Playback(const Playback&) = delete;
		Playback& operator=(const Playback&) = delete;

		// Media whose file plays warped (RenderMedia::warp).
		struct Warp
		{
			std::vector<dsp::WarpPoint> map;
			dsp::StretchAlgorithm algorithm;
			std::vector<dsp::PitchPoint> pitch;      // global transposition (#1368) and pitch edits (#183)
			std::vector<dsp::FormantPoint> formants; // formant shifts of pitch segments (#183)
			std::vector<dsp::GainPoint> gains;       // volumes and mutes of pitch segments (#183)

			bool operator==(const Warp& other) const
			{
				return map == other.map && algorithm == other.algorithm && pitch == other.pitch &&
					formants == other.formants && gains == other.gains;
			}
		};

		// Command thread: the tracks to play and their clips' files, streamed at the project's sample rate, those in
		// warps through dsp::WarpReader.
		void setTracks(std::vector<Track> tracks, std::map<ObjectId, std::string> mediaPaths, double sampleRate,
			std::map<ObjectId, Warp> warps = {});

		// Any thread but the audio thread: opens the clips' files from now on with open instead of
		// AudioFileReader::open, for tests with a disk that doesn't answer.
		using OpenFile = std::function<std::unique_ptr<AudioFileReader>(const std::string& path)>;
		void setOpenFile(OpenFile open);

		// A channel whose source may read ahead of the audio thread (#1866): where in the project it has got to, for
		// any thread, or -1 if that isn't known, how many frames ahead that may be at most, and how many frames past
		// it the source may have read already, for a block that is still being processed.
		struct ReadAhead
		{
			std::function<time::Samples()> position;
			time::Samples most = 0;
			time::Samples block = 0;
		};
		// Command thread: those channels. While playing, cue goes on for them from where they have got to.
		void setReadAhead(std::map<ObjectId, ReadAhead> channels);

		// Any thread but the audio thread: positions voices for the playback path from the cue's position on. Call it
		// when playback is about to start, after a locate, and regularly while playing.
		void cue(const Cue& everyTrack);

		// Any thread but the audio thread: waits until every voice's buffer is full, or the timeout passes. Offline
		// rendering waits before each block, so it never drops out and renders the same every time.
		bool waitUntilBuffered(std::chrono::milliseconds timeout);

		// Any thread but the audio thread: the files that waitUntilBuffered still waits for.
		std::set<std::string> unbuffered() const;

		// Any thread but the audio thread: the files that the blocks since the last call played as silence, wholly or
		// in part, as they couldn't be opened, reading them failed, or they ended before the length their header gives.
		std::set<std::string> takeSilenced();

		// Any thread but the audio thread: the files that the tracks' playlists play.
		std::set<std::string> files() const;

		// The thread that destroys this: whether the destructor leaves disk threads that are stuck in a read to
		// themselves instead of waiting for them (#3193). They end, and close their files, once the read does.
		void abandonReads(bool abandon) { m_abandonReads = abandon; }

		// Command thread: the voices open, each with its disk stream.
		size_t voices() const;

		// Frames of silence where a voice was not in time or its disk stream was late.
		uint64_t dropouts() const;

		// Any thread but the audio thread: the load of the disk stream furthest behind (DiskStream::load), or 0.
		double diskLoad() const;

		// A voice: one of a track's disk streams, and where it is.
		//
		// Its state says who has it. A cue sets it to waiting (with the number of the cue, so no two cues look the
		// same), the audio thread to the block it last read the voice in, and a cue that repositions or retires the
		// voice first to cueing, which the audio thread leaves alone. Both change it only by compare-and-swap from
		// the state they decided on: a cue never pulls a voice away that the audio thread has started reading since,
		// and the audio thread never reads a voice that a cue has started to reposition.
		struct Voice
		{
			ObjectId channel = 0;
			ObjectId media = 0;
			std::shared_ptr<DiskStream> stream;
			std::atomic<uint64_t> state{0};
			std::atomic<time::Samples> cueFrame{0}; // where the last cue sent it, written before state
			std::atomic<time::Samples> next{-1};    // written by the audio thread: the frame its next read returns
			uint64_t cues = 0;                      // command side
		};

		// Audio thread, around every block. While other threads may read voices between and during the blocks (#1866),
		// the voices stay as they are: a block takes the newest ones only with renew, when none of those threads is at
		// work, and gives them up only without keep.
		void beginBlock(bool renew = true) noexcept;
		void endBlock(bool keep = false) noexcept;
		// Audio thread: whether a cue has changed the voices since the block that keeps them.
		bool stale() const noexcept { return m_tables.stale(); }

		// Audio or prefetch thread, between beginBlock and endBlock or while they keep the voices: a voice of the
		// channel's that reads media from frame, or else the one that will soonest within the next frames (lead says
		// after how many), or none.
		Voice* take(
			ObjectId channel, ObjectId media, time::Samples frame, time::Samples frames, time::Samples& lead) noexcept;
		// As take, but only looks: whether more than others voices of the channel's have media ready to read from a
		// frame from first to last.
		bool canRead(
			ObjectId channel, ObjectId media, time::Samples first, time::Samples last, size_t others) const noexcept;
		void missed(time::Samples frames) noexcept; // frames played as silence for want of a voice
		uint64_t block() const noexcept { return m_block.load(std::memory_order_relaxed); }

	protected:
		// cue() calls this after reading where every voice is and before acting on it. The audio thread goes on
		// meanwhile; tests override it to play blocks at that moment. It runs with the playback's mutex held: an
		// override may run the audio thread's side (beginBlock, take, endBlock), but not the command side.
		virtual void voicesRead() {}

	private:
		struct VoiceTable
		{
			std::vector<std::shared_ptr<Voice>> voices; // sorted by channel
		};

		struct Point
		{
			ObjectId media = 0;
			time::Samples frame = 0;
		};

		// Where the playback path ahead of the cursor enters entries in any layer: entry starts and cycle jumps.
		std::vector<Point> points(const Playlist& playlist, const Cue& cue) const;
		// The position frames of playback after the cursor.
		static time::Samples ahead(const Cue& cue, time::Samples frames);
		std::shared_ptr<Voice> open(const Track& track, ObjectId media, time::Samples frame);
		void retire(const std::shared_ptr<Voice>& voice);
		std::string fileOf(ObjectId media) const; // for messages; under m_mutex
		// Takes the voice from the audio thread to reposition or retire it, unless its state is no longer seen.
		static bool claim(Voice& voice, uint64_t seen);
		// Positions a claimed voice at frame, waiting there for the audio thread.
		static void place(Voice& voice, time::Samples frame);
		// Hands a voice whose stream is at frame to the audio thread, which may read it from there.
		static void waitAt(Voice& voice, time::Samples frame);
		// Audio thread: takes the voice to read from next on, unless its state is no longer seen.
		bool startReading(Voice& voice, uint64_t seen, time::Samples next) const noexcept;

		size_t m_voicesPerTrack;
		DiskStreamSettings m_streamSettings;

		// Command side, guarded by m_mutex.
		mutable std::mutex m_mutex;
		std::vector<Track> m_tracks;
		std::map<ObjectId, std::string> m_mediaPaths;
		std::map<ObjectId, Warp> m_warps;
		std::set<ObjectId> m_unreadable; // media that failed to open, not retried until the tracks change
		double m_sampleRate = 48000.0;
		std::map<ObjectId, ReadAhead> m_readAhead;
		OpenFile m_openFile = &AudioFileReader::open;
		std::unique_ptr<DiskStreamer> m_streamer; // started with the first voice
		bool m_abandonReads = false;
		std::vector<std::shared_ptr<Voice>> m_voices;
		uint64_t m_retiredDropouts = 0;
		// For takeSilenced, since its last call: media that cues wanted a voice for and couldn't open, the files of
		// retired voices that lost frames, and m_missedFrames then.
		std::set<ObjectId> m_unopened;
		std::set<std::string> m_lostFiles;
		uint64_t m_missedBefore = 0;

		rt::SnapshotPublisher<VoiceTable> m_tables;
		std::atomic<uint64_t> m_block{0};
		std::atomic<uint64_t> m_missedFrames{0};
		const VoiceTable* m_table = nullptr; // the audio thread's, during a block or as long as endBlock keeps it
	};

	// Plays an audio track's playlist into its channel node, on top of the node's input.
	class TrackPlayer : public graph::Processor
	{
	public:
		TrackPlayer(std::shared_ptr<const Playlist> playlist, ObjectId channel, Playback& playback);

		void process(const graph::ProcessContext& context) noexcept override;
		// Whether every entry in the block has a voice.
		bool readyAhead(const graph::TransportBlock& transport) const noexcept override;

	protected:
		void prepare(double sampleRate, uint32_t maxFrames) override;

	private:
		// Plays an entry into its layer's frames.
		void play(const PlaylistEntry& entry, size_t layer, time::Samples position, time::Samples frames,
			uint32_t offset) noexcept;

		std::shared_ptr<const Playlist> m_playlist;
		ObjectId m_channel;
		Playback& m_playback;
		size_t m_bufferFrames = 0;
		size_t m_clipChannels = 1;   // of the clip with the most channels
		std::vector<float> m_buffer; // one block of interleaved frames of a clip
		std::vector<float> m_gains;  // one block of gains, where an entry fades
		std::vector<size_t> m_next;  // per layer, the next entry to play in a segment
		// Per layer, one block of what it plays, with the gains applied: frames of m_clipChannels samples, and the
		// number of the clip's channels in each frame (0 where the layer plays nothing).
		std::vector<float> m_layerAudio;
		std::vector<uint8_t> m_layerChannels;
		std::vector<uint8_t> m_layerUsed; // per layer, whether it plays in this block
	};
}
