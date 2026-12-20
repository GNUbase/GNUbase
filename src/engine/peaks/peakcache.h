// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/rendersnapshot.h"
#include "engine/peaks/peaks.h"
#include "engine/schema.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace gnubase::engine
{
	class Engine;
}

namespace gnubase::engine::peaks
{
	enum class State : uint8_t
	{
		Pending,    // waiting for the worker
		Generating, // the worker reads the audio file; the peaks so far can be read
		Ready,
		Failed,
		Recording, // a recorder appends to it
	};

	const char* stateName(State state);

	struct Status
	{
		State state = State::Pending;
		double progress = 0.0;  // 0 to 1 while generating
		uint64_t frames = 0;    // the frames that have peaks
		std::string error;      // why it failed
		std::string file;       // the peak file it was loaded from or written to, if any
		bool generated = false; // read from the audio file rather than a peak file
	};

	// The most columns a query returns, and the most values: columns times channels.
	constexpr size_t g_maxPixels = 65536;
	constexpr size_t g_maxColumnValues = 262144;

	struct CacheSettings
	{
		std::filesystem::path fallbackFolder = defaultFallbackFolder();
		size_t chunkFrames = 65536; // what the worker reads from the audio file at a time
		// Tests: called on the worker before it reads each chunk.
		std::function<void()> beforeChunk;
	};

	class PeakCache;

	namespace detail
	{
		struct Entry;
	}

	// Appends a recording's frames to its peaks while the file grows, so its waveform can be drawn while it records.
	// Not for audio threads: the disk thread that writes the file calls append. Must not outlive its cache.
	class PeakRecorder
	{
	public:
		// Made by PeakCache::record.
		PeakRecorder(PeakCache& cache, std::shared_ptr<detail::Entry> entry);
		~PeakRecorder();
		PeakRecorder(const PeakRecorder&) = delete;
		PeakRecorder& operator=(const PeakRecorder&) = delete;

		// frames sample frames, channels interleaved, as written to the file.
		void append(const float* samples, size_t frames);

		// Once the file is complete and closed: the peaks are ready, and the cache's worker stamps the file and writes
		// its peak file, so the peaks are not generated again. Returns at once; media.peaksReady follows once the peak
		// file is written. If it can't be, the media file's status says why and its peaks are generated next time.
		void finish();

	private:
		PeakCache& m_cache;
		std::shared_ptr<detail::Entry> m_entry;
		bool m_finished = false;
		uint64_t m_announcedFrames = 0; // the frames of the last media.peaksProgress
	};

	// The waveform overviews of the project's media files. A background worker loads each file's peaks from its peak
	// file, or generates them from the audio file and writes the peak file, when the media file is added; a removed
	// media file's generation is cancelled. Peaks are read while they are generated. A peak file is used only while
	// its audio file has the size, modification time and header hash it was made from; a query notices a changed
	// file and generates its peaks again. The worker also removes temporary peak files that a crash left behind, in
	// the fallback folder and in the folders of the audio files it handles.
	class PeakCache
	{
	public:
		// notify announces events from the worker: media.peaksProgress, media.peaksReady and media.peaksFailed.
		using Notify = std::function<void(const std::string& name, const Json& data)>;

		explicit PeakCache(Notify notify, CacheSettings settings = {});
		~PeakCache();
		PeakCache(const PeakCache&) = delete;
		PeakCache& operator=(const PeakCache&) = delete;

		// Command thread: the project's media files are now these. Starts on new files, cancels removed ones.
		void sync(const std::vector<RenderMedia>& media);

		// The status of a media file's peaks, or nothing for an unknown media file.
		std::optional<Status> status(ObjectId media) const;

		// Columns and status: cached peaks, or sample reads below 256 frames per column once ready. Reads use fixed
		// blocks over the span bounded by g_maxPixels, through a reader the worker closes after a second without
		// one. frames defaults to the rest of the
		// file from start; channels to all of them. If its audio file changed since its peaks were made, they are
		// generated again. Nothing for an unknown media file. Throws std::invalid_argument for a channel the file
		// doesn't have, or for more than g_maxColumnValues columns times channels.
		struct Query
		{
			Status status;
			Columns columns;
		};
		std::optional<Query> query(ObjectId media, uint64_t start, std::optional<uint64_t> frames, size_t pixels,
			const std::vector<int>& channels = {});

		// Starts a recording's peaks: the audio file at path is written while the recorder receives its frames.
		// media is the temporary id media.peaks answers under while the recording runs, or 0 for none.
		std::unique_ptr<PeakRecorder> record(const std::string& path, int channels, double sampleRate);
		std::unique_ptr<PeakRecorder> record(ObjectId media, const std::string& path, int channels, double sampleRate);

		// Tests: waits until the worker has nothing left to do.
		bool waitIdle(std::chrono::milliseconds timeout);

		// media.peaks and media.peakStatus.
		void registerCommands(Engine& engine);

	private:
		friend class PeakRecorder;
		using Entry = detail::Entry;

		struct Media
		{
			std::string path;
			uint64_t length = 0;
		};

		// What the worker does next: load or generate an entry's peaks, or store a finished recording's.
		struct Job
		{
			std::shared_ptr<Entry> entry;
			bool finishRecording = false;
		};

		void run();
		void process(const std::shared_ptr<Entry>& entry);
		// PeakRecorder::finish: queues storeRecording.
		void finishRecording(std::shared_ptr<Entry> entry);
		void storeRecording(const std::shared_ptr<Entry>& entry);
		// Removes stale temporary peak files in folder, once per folder.
		void sweep(const std::filesystem::path& folder);
		bool load(const std::shared_ptr<Entry>& entry, const SourceStamp& stamp);
		void generate(const std::shared_ptr<Entry>& entry, const SourceStamp& stamp);
		void fail(const std::shared_ptr<Entry>& entry, const std::string& error, std::optional<SourceStamp> stamp);
		void announce(const std::shared_ptr<Entry>& entry, const std::string& name, Json data);
		// Holding m_mutex: a new entry for path, queued for the worker; cancels the one it replaces.
		void restart(const std::string& path);
		// Whether a query should start the entry again: its audio file changed, or appeared after it failed.
		static bool stale(const std::shared_ptr<Entry>& entry);

		Notify m_notify;
		CacheSettings m_settings;
		mutable std::mutex m_mutex; // guards everything below except the thread
		std::map<ObjectId, Media> m_media;
		std::map<ObjectId, std::shared_ptr<Entry>> m_recordings; // temporary ids of recordings in progress
		std::map<std::string, std::shared_ptr<Entry>> m_entries; // by audio file path
		std::deque<Job> m_queue;
		// Entries whose fine queries' audio file reader is open; the worker closes it once it goes unused.
		std::vector<std::shared_ptr<Entry>> m_readers;
		bool m_busy = false;
		bool m_stopping = false;
		std::atomic<bool> m_stop{false}; // m_stopping for the worker between chunks
		std::condition_variable m_wake;
		std::condition_variable m_idle;
		std::set<std::filesystem::path> m_swept; // only the worker touches it
		std::thread m_thread;
	};
}
