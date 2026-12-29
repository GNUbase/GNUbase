// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/arranger.h"
#include "engine/graph/processor.h"
#include "engine/time/tempomap.h"
#include "platform/hosttime.h"
#include "platform/rt/seqlockpair.h"
#include "platform/rt/spscqueue.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	using time::g_maxPosition; // the largest project position (engine/time/tempomap.h)

	// Where playback starts.
	enum class StartMode : uint8_t
	{
		Cursor,                // the project cursor
		CycleStart,            // the left locator
		Selection,             // the current selection's start
		SelectionOrCycleStart, // the current selection's start, or the left locator without a selection
	};

	// The modes' names, by StartMode.
	inline constexpr std::array<const char*, 4> g_startModes = {
		"cursor", "cycleStart", "selection", "selectionOrCycleStart"};

	// What a recording does to the events of its track that it overlaps (reference manual p. 345), as recording.add
	// takes it. MIDI recording has its own modes, MidiRecordMode.
	enum class AudioRecordMode : uint8_t
	{
		KeepHistory,         // they stay
		CycleHistoryReplace, // the recording replaces them; every lap of a cycle recording stays
		Replace,             // each take replaces them and the takes before it
	};

	// The modes' names, by AudioRecordMode.
	inline constexpr std::array<const char*, 3> g_audioRecordModes = {"keepHistory", "cycleHistoryReplace", "replace"};

	// What a MIDI recording does to the MIDI parts of its track that it overlaps (reference manual p. 352).
	enum class MidiRecordMode : uint8_t
	{
		NewParts, // they stay; the recording is a part of its own
		Merge,    // the recorded events go into the first part they overlap
		Replace,  // ... and replace the events of the parts they overlap in the recorded range
	};

	// The modes' names, by MidiRecordMode.
	inline constexpr std::array<const char*, 3> g_midiRecordModes = {"newParts", "merge", "replace"};

	// What a MIDI cycle recording makes of its laps (reference manual pp. 352-353), as recording.add takes it.
	enum class MidiCycleRecordMode : uint8_t
	{
		Mix,        // every lap goes into one part
		Overwrite,  // input in a lap replaces what the laps before recorded from there to the lap's end
		KeepLast,   // the last complete lap that recorded anything replaces the others
		Stacked,    // a part per lap, each on a lane of its own; all but the last are muted
		MixStacked, // the same, none muted
	};

	// The modes' names, by MidiCycleRecordMode.
	inline constexpr std::array<const char*, 5> g_midiCycleRecordModes = {
		"mix", "overwrite", "keepLast", "stacked", "mixStacked"};

	// What Record does while a recording runs (reference manual p. 339).
	enum class RecordMode : uint8_t
	{
		PunchInOut, // punches out
		ReRecord,   // throws the recording away and starts it again from where it started
	};

	// The modes' names, by RecordMode.
	inline constexpr std::array<const char*, 2> g_recordModes = {"punchInOut", "reRecord"};

	// Where a recording from stop starts (reference manual p. 339).
	enum class RecordStart : uint8_t
	{
		Cursor,      // where playback starts, per StartMode: the project cursor
		LeftLocator, // the left locator, or the punch in position with punch in
		Selection,   // the current selection's start
	};

	// The names, by RecordStart.
	inline constexpr std::array<const char*, 3> g_recordStarts = {"cursor", "leftLocator", "selection"};

	struct TransportSettings
	{
		time::Samples left = 0;  // the left locator
		time::Samples right = 0; // the right locator
		bool cycle = false;      // cycle playback between the locators, or skips them if the right comes first
		StartMode startMode = StartMode::Cursor;
		bool returnToStart = false; // on stop the cursor goes back to where playback started
		// Lock Punch Points to Locators (reference manual p. 319): punch in and out use the locators; off, they use
		// punchInPosition and punchOutPosition.
		bool lockPunchToLocators = true;
		time::Samples punchInPosition = 0;  // the punch in position while unlocked
		time::Samples punchOutPosition = 0; // the punch out position while unlocked
		bool punchIn = false;               // reaching the punch in position while playing starts recording
		bool punchOut = false;              // reaching the punch out position while recording ends it; playback goes on
		bool stopAfterPunchOut =
			false; // ... unless this is set (audio.stopAfterPunchOut): then playback stops, after the post-roll

		// The punch points recording uses: the locators while locked, the punch positions while unlocked.
		time::Samples punchInPoint() const { return lockPunchToLocators ? left : punchInPosition; }
		time::Samples punchOutPoint() const { return lockPunchToLocators ? right : punchOutPosition; }
		bool preRoll = false; // playback starts preRollAmount before the cursor
		time::Samples preRollAmount = 0;
		bool postRoll = false; // playback stops postRollAmount after an automatic punch out
		time::Samples postRollAmount = 0;
		// The transport bar's switch for the metronome click, whose behaviour comes with #101.
		bool metronome = false;
		// Video Follows Editing (reference manual p. 1534, #198): while on, the project cursor and the video follow
		// each edit, so the video display shows where in the video an edit takes effect.
		bool videoFollowsEditing = false;
		AudioRecordMode audioRecordMode = AudioRecordMode::KeepHistory;
		MidiRecordMode midiRecordMode = MidiRecordMode::NewParts;
		MidiCycleRecordMode midiCycleRecordMode = MidiCycleRecordMode::Mix;
		// Lock Record (reference manual p. 356): the commands refuse to stop or punch out a recording unless the stop
		// is confirmed, and recording ignores the automatic punch out.
		bool lockRecord = false;
		// The common record modes (reference manual p. 339), which AudioEngine::record follows.
		RecordMode recordMode = RecordMode::PunchInOut;
		RecordStart recordStart = RecordStart::Cursor;
	};

	// A new tempo map or sample rate of the project (Transport::retime): takes a position to the same musical one.
	struct Retiming
	{
		time::TempoMap from;
		double fromRate = 48000.0;
		time::TempoMap to;
		double toRate = 48000.0;
		// The generation of the program (AudioEngine) that brings the new tempo to the audio thread; 0 for none.
		uint64_t program = 0;

		time::Samples operator()(time::Samples position) const;
		void retime(TransportSettings& settings) const; // the locators, punch points and roll amounts
	};

	// The project cursor, play and stop, recording, and cycle playback. The command thread sends requests; the audio
	// thread applies them at the start of its next block and computes where each frame of the block plays.
	//
	// A count-in delays a recording from stop: for its length the blocks count in and don't play, then playback starts
	// at the exact frame where it ends. Stop ends a count-in; the cursor stays.
	//
	// Cycle playback: while the cursor is before the right locator, reaching the right locator jumps to the left one.
	// With the right locator after the left one that loops the range; with it before, it skips the range. Playback
	// from the right locator or after it plays on.
	//
	// Punching in and out at the punch points (reference manual pp. 318-319, 336-338) happens on the audio thread at
	// the exact sample, and so does stopping after an automatic punch out, at the punch out point plus the post-roll:
	// the rest of that block is silent. The command thread takes such changes over with sync(). The punch points are
	// the locators while lockPunchToLocators is on, and punchInPosition and punchOutPosition while it is off.
	//
	// Arranger mode (#167): with a plan that plays, playback follows the active chain instead of the cycle, jumping
	// at the exact sample where a step's event ends (arrangerNext), and stops there after a step that pauses.
	class Transport
	{
	public:
		// Blocks are at most maxFrames long.
		explicit Transport(uint32_t maxFrames = 8192);

		// Command thread. Each returns false, and changes nothing, if too many requests are waiting.
		// From startPosition: the cursor, or the left locator in StartMode::CycleStart, the selection start in
		// StartMode::Selection, or the left locator without one in StartMode::SelectionOrCycleStart, less the pre-roll;
		// with from at or after 0, from there less the pre-roll instead: where the arranger puts playback (#880).
		// With stopAt at or after 0, playback stops at that position, at its exact sample. With startAt, a host time,
		// playback stands at its start until then (Ableton Link, #1853): the audio thread says when that is with
		// hold().
		bool play(time::Samples from = -1, time::Samples stopAt = -1, HostTime startAt = 0);
		// Ends recording or a count-in; returns to the start if returnToStart is set. With discard, a recording that
		// runs is thrown away (Re-Record): TransportBlock::discards counts it.
		bool stop(bool discard = false);
		// While playing: punches in, or with punchIn before the punch in position lets the punch in start recording
		// there; off punches out. Stopped, on starts playback as play does and recording where play would start
		// without the pre-roll, or at the punch in position with punchIn if that comes later; off does nothing. With a
		// count-in (#101),
		// recording from stop counts in first, and playback starts at the exact sample where it ends. While it counts
		// in, on with a count-in starts it again (after a locate or a new pre-roll), on without one changes nothing,
		// and off ends it as stop does. With from at or after 0, recording from stop starts there, less the pre-roll,
		// and not where play would; a locate while it counts in moves it. startAt as for play, from stop; with a
		// count-in it is when that starts, also when it starts again.
		bool record(bool on, const graph::CountIn& countIn = {}, time::Samples from = -1, HostTime startAt = 0);
		// Command thread: where the recording that runs started. While the request that starts it still waits to be
		// applied, the from it was asked to start at, -1 without one.
		time::Samples recordedFrom() const;
		// Positions and locators are clamped to 0 to g_maxPosition.
		// Also the new start position for returnToStart. A start that is still held (startAt of play) waits for startAt
		// instead, if that is given.
		bool locate(time::Samples position, HostTime startAt = 0);
		bool set(const TransportSettings& settings); // new locators and modes
		// Another tempo map: the cursor, the locators, the punch points and where playback started and stops keep their
		// musical positions, but the cursor stays while recording, so that the take goes on. The audio thread applies
		// it in the block that first plays the program it names.
		bool retime(std::shared_ptr<const Retiming> retiming);
		// Command thread: where the project window's selection starts, for the selection start modes; -1 without one.
		void setSelection(time::Samples start)
		{
			m_selectionStart.store(start >= 0 ? std::min(start, g_maxPosition) : -1);
		}
		time::Samples selectionStart() const { return m_selectionStart.load(); }
		// Arranger playback: makes state the one playing (after a locate to where it plays), or with pending lets its
		// step or event take over at the next jump point. plan is the plan the state's indices walk, on the caller's
		// thread: the request then carries the state's events and ranks and the plan's generation, so a later plan
		// change finds the state again and readers of arrangerAndGeneration() know what it means (#885).
		bool arrange(const ArrangerState& state, bool pending, const ArrangerPlan* plan = nullptr);
		// Any thread but the audio thread: where arranger playback is, as of the last block or request.
		ArrangerState arranger() const;
		// The same, with the generation of the plan its step and section indices walk, published together with it:
		// the pair a cue needs to stay consistent while a new plan waits for the audio thread (#885). The generation
		// is modulo g_arrangerGenerations.
		std::pair<ArrangerState, uint64_t> arrangerAndGeneration() const;

		// Command thread: the settings as requested and whether playback was requested.
		const TransportSettings& settings() const { return m_requested; }
		bool playing() const { return m_requestedPlaying; }
		// While counting in, playing is true, and recording is whether recording starts where playback starts.
		bool recording() const { return m_requestedRecording; }
		bool countingIn() const { return m_requestedCountingIn; }
		// Whether a recording waits for where it starts: the end of the pre-roll, or the punch in.
		bool recordWaits() const { return m_requestedRecordWaits; }
		// Command thread: whether recording runs, not counting in, as sync() would take it over: also after a punch
		// in that the audio thread made on its own since the last sync.
		bool recordingNow() const;
		// Command thread: whether recording runs, waits for where it starts or counts in, or playback will punch in on
		// its own (willPunchIn), also between a cycle's punch out and the next punch in, as of the last block.
		bool recordsOrWill() const;
		// Command thread: where play(from) starts playback.
		time::Samples startPosition(time::Samples from = -1) const;
		time::Samples playStart(time::Samples from = -1) const; // the same without the pre-roll
		// Command thread: where the last playback started, without the pre-roll (0 before any).
		time::Samples playbackStart() const { return m_playbackStart; }
		// Where recording from stop starts, for playback that starts at start before the pre-roll and at from with
		// it: at start, or the punch in position with punch in if that comes later. In a cycle that would jump back
		// before reaching that, at from, or with punch in at from or that position, whichever comes later; in one that
		// skips the range it lies in, at the left locator, where playback lands. A locate while recording waits uses
		// it too, with start and from where the locate goes.
		static time::Samples recordStart(const TransportSettings& settings, time::Samples start, time::Samples from);

		// Command thread: once the audio thread has applied every request, takes over whether it plays and records,
		// which punching in and out and stopping after a punch out change on their own. Returns whether that changed
		// anything.
		bool sync();
		// Command thread: how many requests were sent. Any thread: how many of them the audio thread has applied. It
		// publishes the cursor and the count-in first: a thread that sees a request applied sees where it went.
		uint64_t sentRequests() const { return m_sentRequests; }
		uint64_t appliedRequests() const { return m_appliedRequests.load(std::memory_order_acquire); }
		// Any thread: counts the blocks and requests after which the audio thread played or recorded differently, or
		// applied a request: a thread that sees it change has the command thread sync.
		uint64_t changes() const { return m_changes.load(std::memory_order_acquire); }
		// Any thread: how often cycle playback jumped from the right locator to the left one so far, counted on. The
		// audio thread counts a jump before it publishes the cursor after it: read after position(), it is at least
		// as new.
		uint64_t laps() const { return m_laps.load(std::memory_order_acquire); }
		// Command thread: how many locates were sent so far (transport.locate, an arranger jump at once), as
		// transport.get reports them.
		uint64_t locates() const { return m_locates; }
		// Any thread: how often the arranger chain turned while playing so far, counted on the same way; and where
		// the last turn jumped from, so a write pass can punch out where playback was (reference manual p. 894).
		uint64_t arrangerJumps() const { return m_arrangerJumps.load(std::memory_order_acquire); }
		time::Samples arrangerJumpFrom() const { return m_arrangerJumpFrom.load(std::memory_order_acquire); }

		// Any thread but the audio thread (the cue thread reads it while a device runs): the cursor, where the last
		// locate goes until the audio thread has applied it, then as of the last block.
		time::Samples position() const;
		// Any thread but the audio thread: while the audio thread counts in or holds the start, where playback starts
		// after it, the place to cue; -1 otherwise.
		time::Samples countInStart() const { return m_countInStart.load(std::memory_order_acquire); }
		// Any thread but the audio thread: whether the audio thread plays or counts in, as of the last block or request
		// it applied. Unlike playing(), it stays true after a stop is sent until the audio thread applies it, and after
		// a record off that only punched out because the count-in had ended before the command thread saw it.
		bool rolling() const { return (m_state.load(std::memory_order_acquire) & 1U) != 0; }

		// Audio thread, or the command thread while no audio thread runs: applies the waiting requests, up to a new
		// tempo that comes with a later program than the one the block plays. In arranger mode with the plan that the
		// next block plays along.
		void update(
			const ArrangerPlan* plan = nullptr, uint64_t program = std::numeric_limits<uint64_t>::max()) noexcept;
		// Command thread, while no audio thread runs because the device is lost (#2952): applies the waiting requests
		// and ends recording, one that waits for where it starts, or a count-in, as an automatic punch out does: the
		// command thread takes it over with sync(). Playback that goes on doesn't punch in on its own any more until
		// it starts anew, or record or punch in is switched on.
		void endRecording() noexcept;
		// On the thread applying requests: stops of playback or a count-in, including a stop followed by a start
		// before the next block. Automatic stops are reflected by advance's first stopped block instead.
		uint64_t stoppedRequests() const noexcept { return m_stoppedRequests; }

		// Audio thread, before advance: external sync (#197) plays from position at the block's first frame, also while
		// playing (a locate), or stops with a negative one. The command thread takes it over with sync().
		void chase(time::Samples position) noexcept;
		// The same, in arranger mode: playback goes on in that chain state, found in the plan of that generation, not
		// in the step whose event holds the position first.
		void chase(time::Samples position, const ArrangerState& state, uint64_t generation) noexcept;
		// The same to a time along the chain that plays (arrangerAtChainTime), or to a position without one.
		void chaseAlong(time::Samples time, const ArrangerPlan* chain) noexcept;
		// Audio thread, before advance: like chaseAlong, but playback stays stopped — only the cursor goes there
		// (external sync: MTC's full frame while the master stands still).
		void locateAlong(time::Samples time, const ArrangerPlan* chain) noexcept;
		// Audio thread, before advance: playback goes on elsewhere (Ableton Link), and unlike after chase it is still
		// the same playback: where it started, its end, the pre-roll and the record start it waits for stay. time as
		// for chaseAlong.
		void moveAlong(time::Samples time, const ArrangerPlan* chain) noexcept;
		// Audio thread: the positions, from first to before second, that moveAlong can take playback to without leaving
		// the cycle or going back into it, unless arranged, or jumping over its end, where recording starts or a punch
		// in.
		std::pair<time::Samples, time::Samples> moveRange(bool arranged) const noexcept;
		// Audio thread, before advance: where arranger playback is in plan as advance finds it.
		ArrangerState arrangerNow(const ArrangerPlan& plan) const noexcept;
		// Audio thread, after update: the host time that a start applied since the last call waits for, or 0.
		HostTime takeStartAt() noexcept { return std::exchange(m_startAt, 0); }
		// Audio thread, before advance: playback, or the count-in, starts that many frames after the block's first one.
		// A count-in starts with a block: what is left of the wait then comes after it, so that playback starts on
		// time.
		void hold(time::Samples frames) noexcept { m_hold = std::max<time::Samples>(frames, 0); }
		bool holding() const noexcept { return m_hold > 0; }
		bool recordingOrCountingIn() const noexcept { return m_recording || m_countingIn; }
		// Audio thread: whether the next block plays, and where it starts, as of the requests applied so far.
		bool playingNow() const noexcept { return m_playing; }
		time::Samples positionNow() const noexcept { return m_position; }
		// Audio thread, after advance along the plan: for how many frames playback goes on from positionNow() without
		// a jump, a stop or a change of recording on its own; 0 if it doesn't play, or in arranger mode.
		// ponytail: the arranger's next turn would do for a bound too, once chains are to run ahead there.
		time::Samples steadyFrames(const ArrangerPlan* plan = nullptr) const noexcept;

		// Audio thread: applies the waiting requests, then plays a block of up to maxFrames frames, in arranger mode
		// along the plan. program is the generation of the program that the block plays (Retiming::program). The result
		// stays valid until the next call.
		const graph::TransportBlock& advance(uint32_t frames, const ArrangerPlan* plan = nullptr,
			uint64_t program = std::numeric_limits<uint64_t>::max()) noexcept;

	private:
		struct Request
		{
			enum class Type : uint8_t
			{
				Play,
				Stop,
				Locate,
				Set,
				Record,
				Arrange,
				Retime,
			};

			Type type = Type::Play;
			// Play and Record from stop: where to start, -1 for the settings' start; Locate: where to go
			time::Samples position = 0;
			TransportSettings settings;
			uint64_t locate = 0;                // Locate: which one, counted from 1
			bool record = false;                // Record: punch in, or out; Stop: discard
			graph::CountIn countIn{};           // Record from stop
			ArrangerState arranger{};           // Arrange; record: pending
			uint64_t arrangerGeneration = 0;    // Arrange: the generation of the plan the state's indices walk
			time::Samples stopAt = -1;          // Play: where playback stops
			const Retiming* retiming = nullptr; // Retime: kept by m_retimings until it is applied
			// Play, Locate before playback started, Record from stop or while counting in: when playback or the
			// count-in starts.
			HostTime startAt = 0;
		};

		bool send(const Request& request);
		void apply(const Request& request) noexcept;
		void locateTo(time::Samples position) noexcept;
		void start(time::Samples from = -1, time::Samples stopAt = -1) noexcept;
		void startRecording(time::Samples from) noexcept;
		void beginRecording() noexcept;                // recording starts at the position
		time::Samples countedInStart() const noexcept; // where a count-in ends, without the pre-roll
		void autoStop() noexcept;
		void publish(bool changed, const ArrangerPlan* plan = nullptr) noexcept;
		// Whether this playback, which doesn't record, gets to the punch in position with punch in on, not held.
		bool willPunchIn(const ArrangerPlan* plan) const noexcept;

		// Command thread.
		rt::SpscQueue<Request> m_requests;
		TransportSettings m_requested;
		bool m_requestedPlaying = false;
		bool m_requestedRecording = false;
		bool m_requestedCountingIn = false;
		bool m_requestedRecordWaits = false;
		time::Samples m_requestedFrom = -1;     // record's from, for the count-in that runs
		uint64_t m_locates = 0;                 // how many locates were sent
		uint64_t m_sentRequests = 0;            // how many requests were sent
		uint64_t m_recordRequest = 0;           // m_sentRequests with the last one that started a recording
		time::Samples m_recordRequestFrom = -1; // its from
		// The retimings sent, each with the count of requests sent with it: freed once those are applied.
		std::vector<std::pair<uint64_t, std::shared_ptr<const Retiming>>> m_retimings;
		time::Samples m_playbackStart = 0;

		// Audio thread.
		Request m_waiting; // a Retime whose program isn't there yet; every request after it waits too
		bool m_waits = false;
		TransportSettings m_settings;
		bool m_playing = false;
		bool m_recording = false;
		bool m_countingIn = false; // before a recording from stop
		uint64_t m_stoppedRequests = 0;
		graph::CountIn m_countIn;
		time::Samples m_countedIn = 0;    // samples of the count-in done
		time::Samples m_countInFrom = -1; // record's from, for the count-in that runs
		HostTime m_startAt = 0;           // takeStartAt()
		time::Samples m_hold = 0;         // hold(): the frames left
		time::Samples m_position = 0;
		time::Samples m_start = 0;     // where playback started or was last located to
		bool m_inPreRoll = false;      // the pre-roll plays: the position hasn't reached m_start yet
		time::Samples m_recordAt = -1; // a recording from stop, or one that waits for the punch in, starts here
		bool m_punchedOut = false;     // an automatic punch out ended recording; a stop or record off clears it
		bool m_punchInHeld = false;    // this playback doesn't punch in on its own (endRecording)
		time::Samples m_stopAt = -1;   // after an automatic punch out or a play to a position: where playback stops
		bool m_stopAtPostRoll = false; // m_stopAt is the post-roll's: setting stopAfterPunchOut off clears it
		time::Samples m_lapAt = -1;    // where the cycle jumped to, for the next segment to start a lap there
		time::Samples m_lapFrom = -1;  // where the current cycle lap jumped from: the right locator it began at
		uint64_t m_locate = 0;         // the last locate applied
		uint8_t m_published = 0;       // what m_state says
		std::vector<graph::TransportSegment> m_segments;
		graph::TransportBlock m_block;
		ArrangerState m_arranger; // with the events and ranks its indices mean, for the next plan to find them (#885)
		// The generation of the plan advance last played, 0 for none (snapshots count from 1): a new plan is told by
		// it, not by its address, which the allocator may give the next plan once the old one is freed (#1479).
		uint64_t m_planGeneration = 0;
		uint64_t m_stateGeneration = 0; // the generation the m_arranger indices walk: the last plan played, or an
										// arrange request's tag until the next block grounds them again
		ArrangerState m_publishedArranger;
		uint64_t m_publishedGeneration = 0; // published with m_publishedArranger, in one pair

		// Written by the command thread: how many locates were sent and where the last one goes.
		rt::SeqLockPair<uint64_t, time::Samples> m_sent;
		// Written by the audio thread: m_locate and m_position after each block. Each pair is read whole, so the cursor
		// never mixes one locate's count with another's target, or one block's position with another's locate.
		rt::SeqLockPair<uint64_t, time::Samples> m_applied;
		// Written by the audio thread: how many requests it applied, whether it plays (1), records (2), counts in
		// (4), waits to record (8) and will punch in (16), changes(), and countInStart().
		std::atomic<uint64_t> m_appliedRequests{0};
		std::atomic<time::Samples> m_countInStart{-1};
		std::atomic<uint8_t> m_state{0};
		std::atomic<uint64_t> m_changes{0};
		std::atomic<uint64_t> m_laps{0};               // laps()
		std::atomic<time::Samples> m_recordedFrom{-1}; // where recording last started
		std::atomic<time::Samples> m_selectionStart{
			-1}; // the project window's selection start, for the selection modes
		// Written by the audio thread, before it publishes the cursor after an arranger turn: arrangerJumps() and
		// arrangerJumpFrom().
		std::atomic<uint64_t> m_arrangerJumps{0};
		std::atomic<time::Samples> m_arrangerJumpFrom{-1};
		// Written by the audio thread: m_arranger packed, with the generation of the plan its step and section
		// indices walk, so a reader never pairs the state with another plan (arrangerAndGeneration()).
		rt::SeqLockPair<int64_t, int64_t> m_arrangerShared;
	};

	// PlayedPositions::recorderAt between a cycle's automatic punch out and the punch in that follows: not recorded,
	// but the recording goes on.
	inline constexpr time::Samples g_punchedOut = -2;

	// The cycle lap and the playback pass that a device frame played in (PlayedPositions::lapAt).
	struct PlayedLap
	{
		// The transport's cycle lap count (Transport::laps()), which counts on across device opens so that a write
		// pass and the punch out that compares against it share one numbering (#2502).
		uint64_t lap = 0;
		uint32_t pass = 0;          // the same for the playback passes, which each start after a stop begins (#2096)
		time::Samples left = -1;    // where the cycle jumped to when the lap began: the left locator then, or -1
		time::Samples right = -1;   // and where it jumped from: the right locator then, or -1
		time::Samples stopped = -1; // where the pass before this one stopped, or -1
		uint64_t stoppedLap = 0;    // the lap it stopped in, which a cycle jump after its last input began
		time::Samples stoppedRight = -1; // and where that jump came from, or -1
		uint64_t locates = 0;            // Transport::locates() applied when its segment played
		bool cycle = false;              // it played in cycle mode (graph::TransportBlock::cycle)
	};

	// Where a playback pass stopped (PlayedPositions::stops), as the next pass's PlayedLap tells it.
	struct PassStop
	{
		uint32_t pass = 0;
		time::Samples position = -1; // PlayedLap::stopped
		uint64_t lap = 0;            // PlayedLap::stoppedLap
		time::Samples right = -1;    // PlayedLap::stoppedRight
	};

	// Where the transport played each of the device's last frames, so recorded input finds where it belongs: with
	// the audio that went out the record offset before it came in (the device's input and output latency, see
	// docs/features/latency-and-monitoring.md). Kept per frame, so input lines up across cycle jumps, locates, starts
	// and stops too.
	class PlayedPositions
	{
	public:
		// Command thread: keeps the positions of the last frames frames.
		explicit PlayedPositions(size_t frames = 0) : m_positions(frames, -1), m_recording(frames, 0), m_laps(frames) {}

		// Audio thread: the frames from device frame start on played where transport says.
		void add(uint64_t start, uint32_t frames, const graph::TransportBlock& transport) noexcept;

		// Audio thread: where the device frame played, or -1 if the transport stood then, or the frame isn't kept:
		// added longer ago than the last frames, or not yet.
		time::Samples at(int64_t frame) const noexcept;
		// Audio thread: the same, but -1 also if the transport didn't record then.
		time::Samples recordedAt(int64_t frame) const noexcept;
		// Audio thread: the same, but g_punchedOut between a cycle's automatic punch out and the next punch in.
		time::Samples recorderAt(int64_t frame) const noexcept;
		// Audio thread: the device frame after the last one that the transport recorded, or the lowest value.
		int64_t recordedEnd() const noexcept { return m_recordedEnd; }
		// Audio thread: the cycle lap (TransportSegment::cycleLaps) and the playback pass that the device frame played
		// in, with the locators the lap jumped between, or the current ones if the frame isn't kept.
		PlayedLap lapAt(int64_t frame) const noexcept;
		// Audio thread: where the last passes stopped, each at its pass % size: a track's input in a later pass than
		// the one after its input before finds where that one stopped (#2157).
		using Stops = std::array<PassStop, 16>;
		const Stops& stops() const noexcept { return m_stops; }
		// Audio thread: the device frame at which the last recording was thrown away (Transport::stop's discard), or
		// -1: what played before it isn't recorded any longer.
		int64_t discardedAt() const noexcept { return m_discardedAt; }

	private:
		std::vector<time::Samples> m_positions; // a ring, by device frame
		std::vector<uint8_t> m_recording;       // the same ring: 1 where it recorded, 2 where it had punched out
		std::vector<PlayedLap> m_laps;          // the same ring: the lap and pass of the frame
		PlayedLap m_lap;                        // the current ones; lap continues the transport's count
		Stops m_stops;
		time::Samples m_played = -1;                                 // the position after the last frame that played
		bool m_playing = false;                                      // the last block played
		uint64_t m_discards = 0;                                     // TransportBlock::discards of the last block
		int64_t m_discardedAt = -1;                                  // discardedAt()
		int64_t m_end = 0;                                           // the device frame after the last one added
		int64_t m_recordedEnd = std::numeric_limits<int64_t>::min(); // recordedEnd()
	};
}
