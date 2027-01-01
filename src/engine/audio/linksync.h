// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/cuedchase.h"
#include "engine/audio/linksession.h"
#include "engine/schema.h"
#include "engine/time/signaturemap.h"
#include "engine/time/tempomap.h"
#include "platform/audio/device.h"
#include "platform/hosttime.h"
#include "platform/rt/seqlockpair.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

namespace gnubase::engine
{
	class CommandContext;
	class Engine;
	class Transport;
	struct ArrangerPlan;
	struct RenderSnapshot;

	// Where a project position is in its bar, in the beats Ableton Link counts: quarter notes.
	struct BarPhase
	{
		double phase = 0.0;
		double quantum = 4.0; // the bar's length
	};
	BarPhase barPhase(time::Ticks at, const time::SignatureMap& signatures) noexcept;

	// Keeps playback in the phase of a Link session with peers. Audio thread; it allocates nothing.
	class LinkFollower
	{
	public:
		// How far from the session's beat playback may be before it moves to it. The audio clock and the host clock
		// drift apart by some milliseconds a minute, and playback runs at the audio clock's speed.
		static constexpr double g_tolerance = 0.003; // seconds

		// Before the transport plays a block of frames from position, while it plays: sessionPhase is the session's at
		// the block's first frame, for the bar at that position. along is where playback is as the moves count it: the
		// position, or the time along the arranger chain. Returns where playback has to go on, counted as along is, or
		// CuedChase::g_keep: to the nearest place with the session's phase once it is off by more than the tolerance.
		// After a tempo change that is near the beat playback had come to, not near the time. A move that would leave
		// range (Transport::moveRange) waits: in a cycle for the next lap.
		time::Samples follow(time::Samples position, time::Samples along,
			const std::pair<time::Samples, time::Samples>& range, uint32_t frames, double sessionPhase,
			const time::TempoMap& tempo, const time::SignatureMap& signatures, double sampleRate) noexcept;

		void reset() noexcept; // playback stopped, or nothing is to be followed

		CuedChase& chase() { return m_chase; }

	private:
		CuedChase m_chase;
		bool m_running = false;
		time::Samples m_next = 0;  // along, where the next block starts unless playback jumps
		time::Samples m_shift = 0; // while a move waits: how far it takes playback
		double m_bpm = 0.0;
		time::Ticks m_beat = 0; // the beat at the next block's start, where the move that waits takes it
	};

	// Ableton Link (#1853, docs/features/link.md): shares the project's tempo, its beats and the transport's start and
	// stop with the peers on the local network. The command thread owns the session and changes it; the audio thread
	// only reads its phase.
	class LinkSync
	{
	public:
		// Command thread. Registers link.get, link.set and link.update, which the session's changes post. playing says
		// whether the transport plays.
		void registerCommands(Engine& engine, std::function<bool()> playing);
		// For tests: sessions made from now on.
		void setFactory(LinkFactory factory) { m_factory = std::move(factory); }
		// Any thread: whether Ableton Link is on, whose session may move playback.
		bool enabled() const { return m_enabled.load(std::memory_order_acquire); }
		// The user settings link.enabled and link.startStopSync.
		void apply(bool enabled, bool startStopSync);
		// After every command: a new tempo of the project goes to the session, unless a newly opened project joins
		// peers, whose tempo holds. A tempo track goes back to a fixed tempo, the one at the cursor.
		void sync(const RenderSnapshot& snapshot, time::Samples cursor);

		// Before playback that starts at a position goes to the audio thread, which hears nothing before earliest: when
		// it has to start to be in phase with the peers, or 0 for at once.
		HostTime startAt(time::Samples position, HostTime earliest) const;
		// After playback that a command asked for: at is when it starts, 0 for at once. Renders don't tell.
		void started(HostTime at);
		// After a locate or a new count-in gave a start that was still to come another time.
		void startMoved(HostTime at);
		// After a command's stop; played says whether playback or a count-in ran.
		void stopped(bool played);
		// Before the audio device starts: its positions count on, but the time it stood isn't in them.
		void restartClock() { m_blocks = 0.0; }

		// The audio thread, before the transport plays the block: holds a start until its time and moves playback that
		// is out of the peers' phase, unless it records or externalSync moves it. latency is the output latency in
		// frames, program the generation of the program that the block plays (Transport::update).
		void process(const audio::DeviceBlock& block, double deviceRate, uint32_t latency, Transport& transport,
			const time::TempoMap& tempo, const time::SignatureMap& signatures, double sampleRate,
			const ArrangerPlan* plan, uint64_t program, bool externalSync) noexcept;

		// The move that waits for its cue (#2318).
		CuedChase& chase() { return m_follower.chase(); }
		// The cue thread, regularly: has the command thread give a session without peers the beats of playback.
		void poll();

	private:
		Json status() const;
		void update(CommandContext& context);
		void announce(CommandContext& context);
		void postUpdate();             // any thread: one link.update for all the changes until it runs
		void followTempo(double bpm);  // posts tempo.follow
		void tellPlaying(HostTime at); // the session starts

		Engine* m_engine = nullptr;
		std::function<bool()> m_playing;
		LinkFactory m_factory = makeLinkSession;
		std::atomic<bool> m_updatePosted{false}; // before m_session, whose threads use it until it is gone
		std::unique_ptr<LinkSession> m_session;  // made when Link is first switched on, then kept
		std::atomic<bool> m_enabled{false};      // set after m_session
		bool m_startStopSync = false;

		// Command thread.
		bool m_sessionPlaying = false; // the session's start/stop state that was last sent or followed
		HostTime m_playingAt = 0;      // when that start is or was, if this side sent it
		bool m_peerActs = false;       // the transport starts or stops because a peer did
		HostTime m_remoteStart = 0;    // while the transport starts because a peer did: when that was
		time::TempoMap m_tempo{120.0}; // the project's, as sync last saw it
		time::SignatureMap m_signatures;
		double m_sampleRate = 48000.0;
		double m_bpm = 120.0; // the project's tempo at the cursor
		uint64_t m_opened = 0;
		bool m_seen = false;     // sync has seen a project since Link was switched on
		double m_followed = 0.0; // the tempo tempo.follow was posted with, 0 once it ran
		Json m_announced;        // the last link.changed

		// Audio thread.
		LinkFollower m_follower;
		double m_offset = 0.0; // seconds from device time 0 to host time 0, smoothed: blocks don't come evenly
		double m_blocks = 0.0; // how many blocks it is made from
		uint64_t m_position = 0;
		// Where playback is in its bar and when, for a session without peers, and the bar's length.
		rt::SeqLockPair<HostTime, double> m_beat;
		std::atomic<double> m_quantum{4.0};
		std::atomic<bool> m_beatRequested{false};
	};

	// Whether Link carries the two tempos as the same one: it counts whole microseconds per beat.
	bool sameLinkTempo(double a, double b) noexcept;
	// The tempo with the fewest decimals that is the same for Link, so that a peer's 120.5 doesn't become 120.50007.
	double readableLinkTempo(double bpm) noexcept;
}
