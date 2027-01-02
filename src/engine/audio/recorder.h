// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/midifilter.h"
#include "engine/audio/miditap.h"
#include "engine/audio/transport.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/document.h"
#include "engine/graph/events.h"
#include "engine/peaks/peakcache.h"
#include "engine/schema.h"
#include "platform/audio/device.h"
#include "platform/rt/spscqueue.h"

#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <condition_variable>
#include <cstddef>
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
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	// How many channels of what the graph feeds a track's input a chunk holds, after its device input channels: a
	// track that records a channel or an output bus takes the channels of its source from them, one channel of the
	// source per channel of its file, and the source's last one beyond (reference manual pp. 472-473).
	inline constexpr int g_graphChannels = 16;

	// How far back the graph's fed audio reaches in a chunk, in device frames, which is the most record offset it
	// makes up for: what a track records arrives there, and is read that many frames back (Recorder::process).
	inline constexpr int64_t g_graphDelay = 16384;
	// The longest latency of an input bus of its own that recordings adjust for (Recorder::process): look-aheads of
	// about a millisecond, one for each bus from a child bus up.
	inline constexpr int64_t g_maxInputLatency = 4096;
	// The longest SysEx that is recorded, in bytes: what the inputs hand on (midi::SysexAssembler) and a MIDI insert
	// plays (graph::g_maxLinkedSysex).
	inline constexpr size_t g_maxSysex = 65536;

	// A record-enabled audio track: the chunk channels each channel of its file records, or -1 for silence: the
	// device input ports of its input bus, or the graph channels of what the channel or output bus it records plays.
	struct RecordTrack
	{
		ObjectId track = 0;
		std::string name; // the file is named after it
		std::vector<int> ports;
		// The track's own record folder (reference manual p. 343), or empty for RecordSetup's. The initializer lets
		// RecordTrack{...} leave it out.
		// NOLINTNEXTLINE(readability-redundant-member-init): see above
		std::filesystem::path folder = {};

		bool operator==(const RecordTrack& other) const
		{
			return track == other.track && name == other.name && ports == other.ports && folder == other.folder;
		}
	};

	// A record-enabled MIDI or instrument track: what its channel's MIDI input plays is recorded. chordsOnly: a track
	// that only monitors while the chord track is record-enabled, whose notes only make chord events (reference
	// manual p. 1345).
	struct MidiRecordTrack
	{
		ObjectId track = 0;
		ObjectId channel = 0;
		bool chordsOnly = false;
		// While the track writes automation too: the controllers whose input goes to an automation track instead of
		// the MIDI part (CC Automation Setup's Record Destination on conflict, reference manual p. 1184).
		std::bitset<128> controllersToAutomation;
		// Overdub Note Exp. (#1515, reference manual p. 1307): only the expression of the parts' notes is recorded.
		bool overdub = false;
		// Record in Editor (Project::recordParts): the part that merging and replacing record into, or 0.
		ObjectId part = 0;

		bool operator==(const MidiRecordTrack& other) const
		{
			return track == other.track && channel == other.channel && chordsOnly == other.chordsOnly &&
				controllersToAutomation == other.controllersToAutomation && overdub == other.overdub &&
				part == other.part;
		}
	};

	// Turns MIDI input at project positions into the notes and controller events recording.add takes: a note-on and
	// the next note-off of its pitch and channel make a note, a note-on of a pitch that sounds ends it first. Each
	// note and controller event says which take it was recorded in ("take"), for the MIDI cycle record modes.
	//
	// Note expression events, what MPE input makes of its notes' messages (midi::MpeInput,
	// docs/features/note-expression.md), are points of the note they belong to, in project samples. What a track
	// overdubs (MidiSequencer::overdubbed) belongs to no note here: recording.add finds those of the parts.
	class MidiTakeBuilder
	{
	public:
		void add(time::Samples position, const graph::ProcessEvent& event);
		void overdub(time::Samples position, const graph::ProcessEvent& event);
		// What comes from now on belongs to the take with this index; end the notes that sound first.
		void setTake(size_t take) { m_take = take; }
		// Ends the notes that sound at position.
		void endNotes(time::Samples position);
		bool empty() const { return m_notes.empty() && m_controllers.empty(); }
		// The latest position seen, or -1.
		time::Samples last() const { return m_last; }
		const Json& notes() const { return m_notes; }
		const Json& controllers() const { return m_controllers; }
		// The notes that sound, as notes() would have them if they ended at position, each with held true.
		Json held(time::Samples position) const;
		const Json& overdubbed() const { return m_overdubbed; }

	private:
		struct Sounding
		{
			time::Samples position = -1; // -1: not sounding
			uint16_t velocity = 0;
			uint8_t attributeType = 0; // its MIDI 2.0 note-on attribute (#1862), type 0 for none
			uint16_t attributeData = 0;
			Json expressions; // its expression points so far, positions in project samples
		};

		Json noteJson(size_t index, time::Samples end, uint16_t releaseVelocity) const;

		std::array<Sounding, size_t{16} * 128> m_sounding{};
		Json m_notes = Json::array();
		Json m_controllers = Json::array();
		Json m_overdubbed = Json::array();
		time::Samples m_last = -1;
		size_t m_take = 0;
	};

	// The format of the project's record files: the project setup's record file type and bit depth at the project's
	// sample rate. A Broadcast Wave file gets a bext chunk; the recorder fills in what belongs to each file.
	WriteOptions recordFormat(const Project& project);

	// A bext chunk made now (reference manual p. 1615): the strings cut to their fields' 256, 32 and 32 bytes between
	// two UTF-8 characters, and the local date and time.
	BroadcastInfo broadcastNow(const std::string& description, const std::string& author, const std::string& reference,
		uint64_t timeReference);

	// Where and how a recording that starts writes its files.
	struct RecordSetup
	{
		uint64_t project = 0; // the project it records for (ProjectModel::openedRevision)
		std::filesystem::path folder;
		WriteOptions format; // the channels come from each track
		AudioRecordMode mode = AudioRecordMode::KeepHistory;
		int64_t preRecordFrames = 0; // audio pre-record, in device frames
		std::vector<RecordTrack> tracks;
		// MIDI recording (docs/features/midi-recording.md).
		std::vector<MidiRecordTrack> midiTracks;
		// The channels, record-enabled or not, whose note expression setup has the latch buffer on (#1515).
		std::set<ObjectId> latchBuffers;
		// The names of the record-enabled tracks that don't record as they are locked (track.set lock): recording
		// doesn't start by a command while there are any (AudioEngine::record).
		std::vector<std::string> locked;
		// Whether each MIDI or instrument track moves recorded timestamps later by the current latency.
		std::map<ObjectId, bool> midiLatencyCompensation;
		MidiRecordMode midiMode = MidiRecordMode::NewParts;
		MidiCycleRecordMode midiCycleMode = MidiCycleRecordMode::Mix;
		MidiFilter midiFilter;
		bool snapToBars = true;   // midi.snapPartsToBars
		int64_t catchFrames = 0;  // midi.recordCatchRange, in device frames
		size_t retrospective = 0; // midi.retrospectiveEvents: what each track's retrospective buffer holds
		int64_t pauseFrames = 0;  // a pause after which input in stop mode starts the buffer afresh
		// The locators while the transport cycles, else -1: a take that starts at the left one where the one before
		// ended at the right one is a cycle lap (recording.add's cycle).
		time::Samples cycleLeft = -1;
		time::Samples cycleRight = -1;
		// The punch points while recording punches out and in again inside that cycle, else -1: a take that starts at
		// the punch in position where the one before ended at the punch out position is a cycle lap too.
		time::Samples punchIn = -1;
		time::Samples punchOut = -1;

		bool operator==(const RecordSetup& other) const
		{
			const auto strings = [](const WriteOptions& options)
			{
				const BroadcastInfo broadcast = options.broadcast.value_or(BroadcastInfo{});
				const FileText text = options.text.value_or(FileText{});
				return std::make_tuple(options.broadcast.has_value(), broadcast.description, broadcast.originator,
					broadcast.originatorReference, broadcast.timeReference, options.text.has_value(), text.description,
					text.author, text.reference, options.rf64);
			};
			return project == other.project && folder == other.folder && format.format == other.format.format &&
				format.sampleFormat == other.format.sampleFormat && format.sampleRate == other.format.sampleRate &&
				strings(format) == strings(other.format) && mode == other.mode &&
				preRecordFrames == other.preRecordFrames && tracks == other.tracks && midiTracks == other.midiTracks &&
				latchBuffers == other.latchBuffers && midiLatencyCompensation == other.midiLatencyCompensation &&
				midiMode == other.midiMode && midiCycleMode == other.midiCycleMode && midiFilter == other.midiFilter &&
				snapToBars == other.snapToBars && catchFrames == other.catchFrames &&
				retrospective == other.retrospective && pauseFrames == other.pauseFrames &&
				cycleLeft == other.cycleLeft && cycleRight == other.cycleRight && punchIn == other.punchIn &&
				punchOut == other.punchOut;
		}
	};

	// MIDI input that a track's retrospective buffer kept (midi.insertRetrospective).
	struct RetrospectiveEvent
	{
		uint64_t deviceFrame = 0;    // counted on across audio devices, which each count from 0
		time::Samples position = -1; // where the transport played it, or -1 in stop mode
		graph::ProcessEvent event;   // its offset and data are unused
		PlayedLap lap;               // the cycle lap and playback pass it played in (PlayedPositions::lapAt)
		std::vector<uint8_t> sysex;  // a SysEx event's bytes

		// The event with its SysEx bytes, as MidiTakeBuilder::add takes it, while this one stays.
		graph::ProcessEvent input() const
		{
			graph::ProcessEvent result = event;
			result.data = sysex.data();
			return result;
		}
	};

	// Records the input of record-enabled tracks while the transport records (docs/features/recording.md,
	// docs/features/midi-recording.md). The audio thread hands each block's audio input, the audio the graph feeds the
	// tracks that record a channel or an output bus, with the project position each frame belongs at, and the MIDI
	// input of MIDI and instrument tracks to the recorder's disk thread through lock-free queues; it never waits, and
	// a block that finds no free chunk is lost and counted. The disk thread writes one file per audio track from where
	// recording starts to where it ends, and a take per run of consecutive positions: a cycle lap, or what was
	// recorded between a punch in and a punch out. MIDI tracks record their input the same way, without the record
	// offset. When the recording ends it reports the files and their takes, and the MIDI tracks' notes and controller
	// events, as recording.add takes them. MIDI input that isn't recorded goes into each track's retrospective buffer.
	class Recorder
	{
	public:
		// Disk thread: "recording.finished" with recording.add's parameters, "recording.failed" with a reason, or
		// "recording.inputLost" after a recording that lost input, with its frames, their seconds and its midiEvents.
		using Notify = std::function<void(const std::string& name, const Json& data)>;
		// Creates the writer of each file: AudioFileWriter::create, but in tests.
		using CreateWriter =
			std::function<std::unique_ptr<AudioFileWriter>(const std::string& path, const WriteOptions& options)>;
		// Temporary media ids while recordings run, below 2^53 so JSON clients keep them exactly.
		static constexpr ObjectId g_recordingMediaBase = ObjectId{1} << 50;

		explicit Recorder(Notify notify, CreateWriter createWriter = AudioFileWriter::create);
		~Recorder(); // ends a recording that is still open, once its files are created
		Recorder(const Recorder&) = delete;
		Recorder& operator=(const Recorder&) = delete;

		// Command thread, while no audio thread calls process: blocks of up to maxFrames frames of channels input
		// channels from now on. Ends a recording that is still open, once its files are created.
		void prepare(int channels, uint32_t maxFrames);

		// Command thread: what the next recording records and where it goes. The one that runs keeps its own, and so
		// does one the audio thread started before. Doesn't wait for the disk thread, which can be listing the record
		// folder and creating the files.
		void setup(RecordSetup setup);

		// Audio thread: a block of the device's input, each frame of which belongs where played says the transport
		// played the frame offset frames before it (recorded only if the transport recorded then), and what the
		// sequencers' MIDI input plays in the block, recorded where the transport plays it. graph holds the audio the
		// graph feeds the tracks that record a bus or channel, graphSources of its channels, which arrives
		// where it is played: each frame of them is kept until a chunk reads it offset frames later. graphInputs names
		// processed device-input feeds, which already incurred device latency and are read without that extra delay.
		// graphLatencies gives the path latency of each graph feed, which is subtracted from the delay the graph feed
		// is read back by when recordings follow the graph's latency (#71); zero or none for no adjustment. A
		// device-input feed can't be read before it arrives: everything is recorded inputDelay frames (at most
		// g_maxInputLatency) later, with the device's inputs and the other feeds read back as much further. It is the
		// longest latency of any input bus that a track could record, armed or not, as a change of it splits the takes
		// of a running recording.
		// What came in at all MIDI inputs goes into a retrospective buffer of its own, that of channel 0 (Insert from
		// All MIDI Inputs, #641).
		void process(const audio::DeviceBlock& block, const PlayedPositions& played, int64_t offset,
			const MidiTap::Sequencers& sequencers, const graph::EventBuffer& allInputs,
			const float* const* graph = nullptr, size_t graphSources = 0,
			const std::bitset<g_graphChannels>& graphInputs = {},
			const std::array<uint32_t, g_graphChannels>* graphLatencies = nullptr, int64_t midiLatency = 0,
			int64_t inputDelay = 0) noexcept;

		// Command thread, while it calls process itself (an offline render): if the chunks the audio thread sent fill
		// half the pool, waits until the disk thread has handled all of them, so that no block finds the pool empty.
		// False if that took longer than timeout.
		bool waitForChunks(std::chrono::milliseconds timeout);

		// Any thread, while the audio thread calls process: whether input that a track records is still to come in,
		// as of the last block: the recording runs, or the transport's has ended but input it played is on its way.
		// False once the audio thread has sent the end, which prepare handles before it closes the files.
		bool receiving() const { return m_receiving.load(std::memory_order_acquire); }

		// Any thread, once the transport no longer records: whether a recording's input is still to come in, or its end
		// isn't announced yet. Only what the audio thread calls process for comes in and ends it.
		bool busy() const;

		// Command thread: the recording in progress, as recording.get and recording.changed report it.
		Json state() const;
		// Command thread, before the next recording: where the tracks' peaks go while their files grow.
		void setPeakCache(peaks::PeakCache* peaks) { m_peaks = peaks; }

		// Whether an audio recording is open for the audio thread: from its first block to the last one of the input
		// that was still on its way when the transport stopped recording.
		bool sending() const { return m_sending.load(std::memory_order_acquire); }

		// Input frames that recordings lost because the disk thread fell behind.
		uint64_t dropped() const { return m_dropped.load(std::memory_order_relaxed); }
		// MIDI input events that came while recording and were lost because the disk thread fell behind: a block found
		// no free MIDI chunk. Those of every MIDI and instrument track, also of one that only monitors.
		uint64_t droppedMidi() const { return m_droppedMidi.load(std::memory_order_relaxed); }

		// Command thread: what the retrospective buffer of the channel holds, oldest first; channel 0 for all MIDI
		// inputs. Doesn't wait while the disk thread lists the record folder and creates a recording's files, and
		// leaves a recording's start to it: the input sent after the chunk that starts the recording isn't in it yet
		// then.
		std::vector<RetrospectiveEvent> retrospective(ObjectId channel);
		// Command thread: the channel's buffer was inserted up to the event at this device frame
		// (RetrospectiveEvent::deviceFrame): the next input to it starts it afresh after that event.
		void inserted(ObjectId channel, uint64_t deviceFrame);
		// Command thread: empties the channel's retrospective buffer, or every one for 0. Like retrospective, input
		// still behind a recording's start comes in afterwards.
		void clearRetrospective(ObjectId channel);

	private:
		// MIDI input in a chunk: the channel it came to and where in the chunk.
		struct MidiInput
		{
			ObjectId channel = 0;
			uint32_t offset = 0;       // frames from the chunk's device frame
			time::Samples played = -1; // where the transport played it, or -1
			graph::ProcessEvent event; // a SysEx's bytes are in m_sysex, or null if it had no room for them
			PlayedLap lap;             // PlayedPositions::lapAt
			bool overdubbed = false;   // from MidiSequencer::overdubbed
		};

		// Consecutive device frames, recorded at consecutive positions from position, or not recorded: -1, or
		// g_punchedOut between a cycle's punch out and the punch in that follows.
		struct Chunk
		{
			uint64_t deviceFrame = 0;
			time::Samples position = -1;
			uint32_t frames = 0;
			int64_t midiLatency = 0; // MIDI: the latency to compensate when the track's switch is on
			uint64_t ended = 0;      // MIDI: the device frame after the recorded run that was handed over before it
			// audio: every input channel and every graph channel (Recorder::stride), interleaved
			std::vector<float> samples;
			bool midi = false; // MIDI input instead
			std::vector<MidiInput> events;
			size_t eventCount = 0;
			uint64_t setup = 0;           // the latest setup when it was sent (m_setupCount)
			bool discard = false;         // ends the recording, which Re-Record throws away
			PlayedPositions::Stops stops; // MIDI: PlayedPositions::stops
			uint64_t sysexEnd = 0;        // MIDI: m_sysex.written() after its events
		};

		// A file being written. A full one (AudioFileFull, at 4 GB) goes on in a file of its own (#580).
		struct File
		{
			RecordTrack track;
			std::filesystem::path folder; // it goes on in
			std::string path;
			std::unique_ptr<AudioFileWriter> writer;
			WriteOptions options;
			ObjectId media = 0; // the temporary media id media.peaks answers under while recording
			std::unique_ptr<peaks::PeakRecorder> peaks;
			time::Samples start = 0; // the recording's frame that is its first (m_written)
			time::Samples end = -1;  // where it was full or a write failed: the file ends there, or -1
		};

		struct Take
		{
			time::Samples position = 0;
			time::Samples offset = 0; // in the file
			time::Samples length = 0;
			int64_t latency = 0; // MIDI: the latency compensation when the take started
		};

		struct Retrospective
		{
			std::deque<RetrospectiveEvent> events;
			// inserted() up to this device frame: the next input leaves out the events up to it and starts afresh.
			std::optional<uint64_t> inserted;
			// How many of its events came in stop mode through an earlier audio device: the next input in stop mode
			// leaves out just those events.
			size_t stoppedBefore = 0;
			// Its first events came before or during a recording of the track, whether that one took them or not, or
			// through another audio device: the catch range of the next one leaves them out.
			size_t recorded = 0;
		};

		// Releases m_mutex while a recording's files are created, with m_opening set.
		class Unlocked
		{
		public:
			explicit Unlocked(Recorder& recorder);
			~Unlocked();
			Unlocked(const Unlocked&) = delete;
			Unlocked& operator=(const Unlocked&) = delete;
			Unlocked(Unlocked&&) = delete;
			Unlocked& operator=(Unlocked&&) = delete;

		private:
			Recorder& m_recorder;
		};

		void run();
		// Disk thread, or the command thread, holding m_mutex.
		// Handles the chunks the audio thread sent, or false if there were none. Without mayBegin it stops before a
		// chunk that starts a recording: that one's folder listing and files are the disk thread's.
		bool drain(bool mayBegin);
		void handle(const Chunk& chunk);
		void begin(const Chunk& chunk);
		// Without m_mutex, while begin creates the files. Creates the folder and lists the names in it, once for all
		// tracks of a recording. False if it can't, which fails once, with what becomes of its tracks.
		bool openFolder(const std::filesystem::path& folder, const char* otherwise);
		// Creates the track's file in the folder, which is open. False if it can't, which fails with otherwise.
		bool openFile(const RecordTrack& track, const std::filesystem::path& folder, const char* otherwise);
		// The pre-record frames that came in just before the chunk, if none is missing in between.
		size_t historyBefore(const Chunk& chunk) const;
		// Writes that many of them into the files.
		void writeHistory(size_t frames);
		void write(const float* samples, uint32_t frames);
		// m_files[index] is full: the frames in m_trackSamples go into a new file for its track.
		void goOn(size_t index, uint32_t frames);
		// With discard its files still go to the project's pool, but its takes don't.
		void end(bool discard = false);
		void keepHistory(const Chunk& chunk);
		void fail(const std::string& reason);
		// Holding m_mutex: announces the input that was lost since the last time, unless a recording runs.
		void reportLost();
		void handleMidi(const Chunk& chunk);
		void beginMidi(const Chunk& chunk);
		// Adds the catch range's input before the chunk to its take.
		void catchInput(const Chunk& chunk);
		// Keeps what an overdubbed event sets in its channel's latch buffer (#1515), and gives the take that starts at
		// the chunk what the buffers hold.
		void latch(const MidiInput& input);
		void overdubLatched(const Chunk& chunk);
		void endMidi(bool discard = false);
		// Holding m_mutex: the recording in progress, for state() and recording.changed.
		Json recordingJson() const;
		void storeRecordingState(Json state);
		void announceRecording(bool force = false); // as the audio files grow
		// Holding m_mutex: MIDI came in or a MIDI take changed since the last announcement, and that one was long
		// enough ago, or force: also when nothing records any longer.
		void announceMidi(bool force = false);
		// Whether a take that starts at start after one that ended at end is a cycle lap, by the latest setup.
		bool startsLap(time::Samples end, time::Samples start) const;
		// The latency a track's MIDI input moves later, by the latest setup: latency while its switch is on, else 0.
		int64_t latencyShift(ObjectId channel, int64_t latency) const noexcept;
		void keepRetrospective(const MidiInput& input, const Chunk& chunk);
		// Makes the latest setup up to number the next recording's.
		void applySetups(uint64_t number);
		// The device or graph channels the next recording's tracks record, kept in pre-record history, sorted.
		std::vector<int> historyPorts() const;
		// Allocates the pre-record history for the next recording, empty; reports a failure and keeps none then.
		void resetHistory();
		// Audio thread: hands frames frames from offset in the block on, or false if no chunk is free.
		bool send(const audio::DeviceBlock& block, uint32_t offset, uint32_t frames, time::Samples position,
			bool discard = false) noexcept;
		// Audio thread: keeps channels of the block's audio, the device's inputs or what the graph feeds the tracks
		// that record a channel or a bus, in the rings from first on, for the chunks that read them some frames back.
		void keep(
			uint64_t position, uint32_t frames, const float* const* audio, size_t channels, size_t first) noexcept;
		void processMidi(const audio::DeviceBlock& block, const PlayedPositions& played,
			const MidiTap::Sequencers& sequencers, const graph::EventBuffer& allInputs, int64_t midiLatency) noexcept;
		bool sendMidi(const audio::DeviceBlock& block, const PlayedPositions& played,
			const MidiTap::Sequencers& sequencers, const graph::EventBuffer& allInputs, uint32_t offset,
			uint32_t frames, time::Samples position, int64_t midiLatency, bool discard = false) noexcept;
		// The channels of each frame of a chunk: the device's inputs, then the graph's (g_graphChannels).
		size_t stride() const { return static_cast<size_t>(m_channels) + static_cast<size_t>(g_graphChannels); }

		Notify m_notify;
		CreateWriter m_createWriter;
		peaks::PeakCache* m_peaks = nullptr;
		ObjectId m_nextMedia = g_recordingMediaBase;
		mutable std::mutex m_stateMutex; // guards m_recordingState, which state() reads on the command thread
		Json m_recordingState = Json{{"tracks", Json::array()}};
		time::Samples m_reported = -1; // m_written when the last recording.changed went out

		// Set by prepare, while no audio thread runs.
		int m_channels = 0;
		uint32_t m_maxFrames = 0;
		std::vector<Chunk> m_chunks;
		std::vector<Chunk> m_midiChunks;
		std::unique_ptr<rt::SpscQueue<Chunk*>> m_free;          // disk thread to audio thread
		std::unique_ptr<rt::SpscQueue<Chunk*>> m_midiFree;      // the same for MIDI chunks
		std::unique_ptr<rt::SpscQueue<Chunk*>> m_filled;        // audio thread to disk thread, both kinds in order
		graph::SysexRing m_sysex{size_t{1} << 20U, g_maxSysex}; // the bytes of the MIDI chunks' SysEx

		// Audio thread.
		// The disk thread waits for the end: the last chunk sent was recorded, or punched out with the recording open.
		std::atomic<bool> m_sending{false};     // the command thread reads it (sending)
		std::atomic<bool> m_midiSending{false}; // the same for MIDI
		uint64_t m_sent = 0;                    // chunks sent
		std::atomic<uint64_t> m_endSent{0};     // m_sent with the last chunk that ended a recording
		std::atomic<uint64_t> m_handled{0};     // chunks the disk thread has handled
		int64_t m_discardedAt = -1;             // PlayedPositions::discardedAt, once the disk thread was told of it
		// Where the recorded MIDI run that was handed over last goes on, or -1 or g_punchedOut after one that wasn't
		// recorded.
		time::Samples m_midiNext = -1;
		uint64_t m_midiNextFrame = 0; // ... at this device frame
		// The kept audio: its frames per channel, a power of two, and the record offset send reads the graph's back by.
		size_t m_graphStride = 0;
		int64_t m_sendDelay = 0;
		std::array<uint32_t, g_graphChannels> m_graphLatencies{};
		std::bitset<g_graphChannels> m_graphInputs; // device input feeds are read without the graph send delay
		// Rings of m_graphStride frames, one after the other: the device's m_channels inputs, then the
		// g_graphChannels.
		std::vector<float> m_graph;
		int64_t m_inputDelay = 0;             // how far back the device's inputs are read
		std::atomic<bool> m_receiving{false}; // receiving()
		std::atomic<bool> m_armed{false};
		std::atomic<bool> m_midiArmed{false};
		std::atomic<uint64_t> m_dropped{0};
		std::atomic<uint64_t> m_droppedMidi{0};
		std::atomic<size_t> m_inFlight{0};      // chunks sent that the disk thread hasn't handled yet
		std::atomic<uint64_t> m_latestSetup{0}; // the number of the latest setup, which the chunks get

		// Setups not yet applied, numbered from 1 on, oldest first: the command thread adds them, the disk thread
		// applies them as the chunks sent after them come.
		std::mutex m_setupMutex;
		std::deque<std::pair<uint64_t, RecordSetup>> m_setups;
		uint64_t m_setupCount = 0;

		// Disk thread, and the command thread while it holds m_mutex.
		std::mutex m_mutex;
		std::condition_variable m_wake;
		bool m_stopping = false;
		bool m_opening = false;    // begin creates the files without m_mutex: the chunks behind wait
		RecordSetup m_next;        // for the next recording
		uint64_t m_nextNumber = 0; // its number
		RecordSetup m_current;     // the recording's
		bool m_recording = false;
		std::vector<File> m_files;
		std::map<std::filesystem::path, std::set<std::string>> m_taken; // the names taken per folder (createFreeFile)
		std::set<std::filesystem::path> m_refused;                      // the recording's folders that can't be made
		std::vector<Take> m_takes;
		bool m_cycled = false;             // a take began a cycle lap
		bool m_punchedOut = false;         // since the last take's frames, by a punch out that keeps the recording open
		time::Samples m_written = 0;       // frames in each file
		uint64_t m_deviceEnd = 0;          // the device frame after the last one recorded
		std::vector<float> m_history;      // pre-record: the last frames not recorded, a ring of m_historyPorts
		std::vector<int> m_historyPorts;   // the device channels in it
		size_t m_historyFrames = 0;        // valid frames in it
		size_t m_historyStart = 0;         // the oldest frame's index
		uint64_t m_historyEnd = 0;         // the device frame after its newest one
		std::vector<float> m_trackSamples; // one track's frames, interleaved
		uint64_t m_reportedDropped = 0;    // m_dropped and m_droppedMidi at the last reportLost
		uint64_t m_reportedDroppedMidi = 0;
		// MIDI recording: the setup it started with, its takes and what each track recorded, by channel.
		RecordSetup m_midiCurrent;
		bool m_midiRecording = false;
		std::vector<Take> m_midiTakes; // their offsets are the device frames they started at
		bool m_midiCycled = false;     // a take began a cycle lap
		bool m_midiPunchedOut = false; // the last take ended at such a punch out
		std::map<ObjectId, MidiTakeBuilder> m_midiBuilders;
		bool m_midiChanged = false; // since recording.changed last told
		std::chrono::steady_clock::time_point m_midiReported;
		// The latch buffers (RecordSetup::latchBuffers): by channel, the latest event of each expression by its id.
		std::map<ObjectId, std::map<uint32_t, graph::ProcessEvent>> m_latched;
		// MIDI recordings that ended while an audio recording still runs (its input comes later by the record
		// offset): recording.add gets them with it, as one undo step.
		Json m_pendingMidi = Json::array();
		RecordSetup m_pendingMidiSetup;
		bool m_pendingMidiCycled = false;
		std::map<ObjectId, Retrospective> m_retrospective; // by channel
		uint64_t m_frameBase = 0; // added to the device frames kept: the device's first frame is after all kept before

		std::thread m_thread;
	};
}
