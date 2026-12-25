// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/linksync.h"

#include "engine/audio/arranger.h"
#include "engine/audio/transport.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "platform/log.h"

#include <algorithm>
#include <cmath>
#include <optional>

namespace gnubase::engine
{
	namespace
	{
		constexpr double g_ticksPerBeat = time::g_ticksPerQuarter;
		// Seconds between a block's time and the smoothed clock that jitter doesn't explain: the device stood, or the
		// computer slept.
		constexpr double g_clockGap = 0.1;

		// The microseconds per beat that Link sends for a tempo.
		int64_t beatMicros(double bpm) noexcept
		{
			return std::llround(60e6 / bpm);
		}

		// The shortest way from one phase to another, from -quantum / 2 to quantum / 2.
		double phaseDistance(double from, double to, double quantum) noexcept
		{
			return std::remainder(to - from, quantum);
		}

		time::Ticks movedBy(time::Ticks at, double beats, double quantum) noexcept
		{
			const time::Ticks to = at + std::llround(beats * g_ticksPerBeat);
			return to >= 0 ? to : to + std::llround(quantum * g_ticksPerBeat);
		}
	}

	bool sameLinkTempo(double a, double b) noexcept
	{
		return beatMicros(a) == beatMicros(b);
	}

	double readableLinkTempo(double bpm) noexcept
	{
		for (int64_t scale = 1; scale < 1000000; scale *= 10)
			if (const double rounded = std::round(bpm * static_cast<double>(scale)) / static_cast<double>(scale);
				sameLinkTempo(rounded, bpm))
				return std::clamp(rounded, time::g_minBpm, time::g_maxBpm);
		return std::clamp(bpm, time::g_minBpm, time::g_maxBpm);
	}

	BarPhase barPhase(time::Ticks at, const time::SignatureMap& signatures) noexcept
	{
		const int64_t bar = signatures.toBarsBeats(at).bar;
		const time::Ticks start = signatures.barStart(bar);
		return {static_cast<double>(at - start) / g_ticksPerBeat,
			static_cast<double>(signatures.barStart(bar + 1) - start) / g_ticksPerBeat};
	}

	void LinkFollower::reset() noexcept
	{
		m_chase.reset();
		m_running = false;
	}

	time::Samples LinkFollower::follow(time::Samples position, time::Samples along,
		const std::pair<time::Samples, time::Samples>& range, uint32_t frames, double sessionPhase,
		const time::TempoMap& tempo, const time::SignatureMap& signatures, double sampleRate) noexcept
	{
		m_chase.takeAnswers();
		const time::Ticks at = tempo.toTicks(position, sampleRate);
		const double bpm = tempo.bpmAt(at);
		const bool jumped = !m_running || along != m_next;
		const bool retimed = !jumped && bpm != m_bpm;
		if (jumped || retimed || !m_chase.pending())
		{
			const time::Ticks beat = retimed ? m_beat : at;
			const BarPhase bar = barPhase(beat, signatures);
			const double off = phaseDistance(bar.phase, sessionPhase, bar.quantum);
			const time::Samples to = tempo.toSamples(movedBy(beat, off, bar.quantum), sampleRate);
			m_shift = std::abs(static_cast<double>(to - position)) > g_tolerance * sampleRate ? to - position
																							  : time::Samples{0};
			// CuedChase moves playback half a second from now, up to a block later.
			// ponytail: a cycle shorter than that and the shift is never moved; it would need a target in a later lap.
			const time::Samples target = position + m_shift + std::llround(sampleRate / 2.0);
			if (target < range.first || target + frames >= range.second)
				m_shift = 0;
		}
		m_running = true;
		m_bpm = bpm;
		m_next = along + frames;
		m_beat = tempo.toTicks(position + m_shift + frames, sampleRate);
		if (m_shift == 0 || along + m_shift < 0)
		{
			m_chase.clear();
			return CuedChase::g_keep;
		}
		const time::Samples to = m_chase.move(along + m_shift, frames, sampleRate);
		if (to == CuedChase::g_keep)
			return to;
		m_shift = 0;
		// The cue may have come late, or the range changed meanwhile.
		if (const time::Samples target = position + (to - along); target < range.first || target >= range.second)
			return CuedChase::g_keep;
		m_next = to + frames;
		return to;
	}

	void LinkSync::apply(bool enabled, bool startStopSync)
	{
		if (enabled == m_enabled && startStopSync == m_startStopSync)
			return;
		if (enabled && !m_session)
			m_session = m_factory(m_bpm, [this] { postUpdate(); });
		if (m_session)
		{
			// The tempo first: the session joins its peers' without proposing one of its own.
			if (enabled && !m_enabled)
			{
				m_session->setTempo(m_bpm, hostTime());
				m_seen = false;
			}
			m_session->enable(enabled, startStopSync);
			m_sessionPlaying = m_session->state().playing;
		}
		m_startStopSync = startStopSync;
		m_enabled.store(enabled, std::memory_order_release);
	}

	void LinkSync::postUpdate()
	{
		if (m_engine != nullptr && !m_updatePosted.exchange(true, std::memory_order_acq_rel))
			m_engine->post("link.update");
	}

	void LinkSync::poll()
	{
		if (m_beatRequested.load(std::memory_order_acquire))
			postUpdate();
	}

	void LinkSync::followTempo(double bpm)
	{
		m_followed = bpm;
		m_engine->post("tempo.follow", {{"bpm", bpm}}, [this](const Result&) { m_followed = 0.0; });
	}

	void LinkSync::sync(const RenderSnapshot& snapshot, time::Samples cursor)
	{
		const bool changed = snapshot.tempo != m_tempo;
		const bool opened = std::exchange(m_opened, snapshot.opened) != snapshot.opened;
		m_sampleRate = snapshot.sampleRate;
		if (snapshot.signatures != m_signatures)
			m_signatures = snapshot.signatures;
		if (changed)
			m_tempo = snapshot.tempo;
		if (m_enabled && m_seen && !changed && !opened)
			return;
		m_bpm = m_tempo.bpmAt(m_tempo.toTicks(cursor, m_sampleRate));
		if (!m_enabled)
			return;
		const bool joins = opened || !std::exchange(m_seen, true);
		const double session = m_session->state().tempo;
		// The session's tempo that the project just took, or one a new project has to take from the peers.
		const bool follows = m_followed != 0.0 ? m_bpm == m_followed : joins && m_session->peers() > 0;
		const bool same = sameLinkTempo(m_bpm, session);
		if (follows && !same)
		{
			postUpdate(); // which runs once this tempo.follow is through
			return;
		}
		if (!same)
		{
			m_session->setTempo(m_bpm, hostTime());
			if (!sameLinkTempo(m_session->state().tempo, m_bpm)) // below Link's 20 BPM: the project takes those
				postUpdate();
		}
		if (m_tempo.points().size() > 1)
			followTempo(m_bpm);
	}

	HostTime LinkSync::startAt(time::Samples position, HostTime earliest) const
	{
		if (!m_enabled || m_session->peers() == 0)
			return 0;
		const BarPhase bar = barPhase(m_tempo.toTicks(position, m_sampleRate), m_signatures);
		return m_session->nextPhase(bar.phase, std::max(earliest, m_remoteStart), bar.quantum);
	}

	void LinkSync::started(HostTime at)
	{
		if (m_enabled && m_startStopSync && !m_sessionPlaying)
			tellPlaying(at != 0 ? at : hostTime());
	}

	void LinkSync::startMoved(HostTime at)
	{
		if (at != 0 && m_enabled && m_startStopSync && m_sessionPlaying && m_playingAt > hostTime())
			tellPlaying(at);
	}

	void LinkSync::tellPlaying(HostTime at)
	{
		m_sessionPlaying = true;
		m_playingAt = at;
		m_session->setPlaying(true, at);
	}

	void LinkSync::stopped(bool played)
	{
		// The peers may play without m_sessionPlaying: Link doesn't tell while start/stop sync is off, nor when it is
		// switched on.
		if (!m_enabled || !m_startStopSync || m_peerActs || !(played || m_sessionPlaying))
			return;
		m_sessionPlaying = false;
		m_playingAt = 0;
		m_session->setPlaying(false, hostTime());
	}

	Json LinkSync::status() const
	{
		return {{"enabled", m_enabled.load()}, {"startStopSync", m_startStopSync},
			{"peers", m_enabled ? m_session->peers() : size_t{0}},
			{"tempo", m_enabled ? Json(readableLinkTempo(m_session->state().tempo)) : Json(nullptr)}};
	}

	void LinkSync::announce(CommandContext& context)
	{
		Json now = status();
		if (now == m_announced)
			return;
		m_announced = now;
		context.emit("link.changed", std::move(now));
	}

	void LinkSync::update(CommandContext& context)
	{
		context.leaveOutOfLog();
		m_updatePosted.store(false, std::memory_order_release);
		if (m_enabled)
		{
			const LinkSession::State state = m_session->state();
			if (m_followed == 0.0 && !sameLinkTempo(state.tempo, m_bpm))
				followTempo(readableLinkTempo(state.tempo));
			if (m_beatRequested.exchange(false, std::memory_order_acq_rel) && m_session->peers() == 0)
			{
				const auto [at, phase] = m_beat.load();
				m_session->setPhase(phase, at, m_quantum.load(std::memory_order_relaxed));
			}
			if (m_startStopSync && state.playing != m_sessionPlaying)
			{
				m_sessionPlaying = state.playing;
				m_playingAt = 0;
				if (state.playing != m_playing())
				{
					m_peerActs = true;
					m_remoteStart = state.playing ? state.playingAt : 0;
					try
					{
						context.call(state.playing ? "transport.play" : "transport.stop");
					}
					catch (const CommandError& error) // a locked recording, or a start mode without its selection
					{
						logging::warning("The transport doesn't follow the Link session: {}", error.what());
					}
					m_remoteStart = 0;
					m_peerActs = false;
				}
			}
		}
		announce(context);
	}

	void LinkSync::registerCommands(Engine& engine, std::function<bool()> playing)
	{
		m_engine = &engine;
		m_playing = std::move(playing);
		const Json boolean = {{"type", "boolean"}};
		const Json result = {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"enabled", boolean}, {"startStopSync", boolean}, {"peers", {{"type", "integer"}}},
					{"tempo", {{"type", Json::array({"number", "null"})}}}}},
			{"required", {"enabled", "startStopSync", "peers", "tempo"}}};
		engine.registerCommand(
			{"link.get", 1,
				"Ableton Link: whether it is on (enabled) and shares the transport's start and stop (startStopSync), "
				"how "
				"many peers on the local network the session has, and the session's tempo in BPM, null while Link is "
				"off.",
				CommandInfo{}.parameters, result, true},
			[this](CommandContext&) { return status(); });
		engine.registerCommand(
			{"link.set", 1,
				"Switches Ableton Link and its start/stop sync on or off (the user settings link.enabled and "
				"link.startStopSync). While Link is on, this project, other applications and other devices on the "
				"local "
				"network play at one tempo with their bars aligned. A session that already has peers keeps its tempo, "
				"and the project takes it over without an undo step; from then on a new tempo of either side goes to "
				"the other, also with project.set and undo. The project plays at a fixed tempo meanwhile: a tempo "
				"track "
				"is switched off, at the tempo at the cursor, and keeps its events. With peers, playback starts where "
				"the session's bar is where the start position is in its own, up to a bar later, and moves there when "
				"it gets out of phase, but not while it records or follows MIDI timecode. With startStopSync, "
				"transport.play and transport.stop, or a recording from stop, start and stop the peers that share it "
				"too, and theirs start and stop playback here. Offline rendering ignores the session. Returns what "
				"link.get returns; link.changed announces it whenever it changes, such as when a peer joins or leaves "
				"or the session's tempo changes.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties", {{"enabled", boolean}, {"startStopSync", boolean}}}},
				result, false},
			[this, &engine](CommandContext& context)
			{
				Json values = Json::object();
				for (const auto& [parameter, value] : context.parameters().items())
					values["link." + parameter] = value;
				engine.setSettings(context, values);
				announce(context);
				return status();
			});
		engine.registerCommand({"link.update", 1,
								   "Takes over what changed in the Ableton Link session: its peers, tempo and "
								   "start/stop state. The engine "
								   "runs it on its own.",
								   CommandInfo{}.parameters, Json{{"type", "object"}}, false},
			[this](CommandContext& context)
			{
				update(context);
				return Json::object();
			});
	}

	void LinkSync::process(const audio::DeviceBlock& block, double deviceRate, uint32_t latency, Transport& transport,
		const time::TempoMap& tempo, const time::SignatureMap& signatures, double sampleRate, const ArrangerPlan* plan,
		uint64_t program, bool externalSync) noexcept
	{
		transport.update(plan, program);
		const HostTime startAt = transport.takeStartAt();
		if (!m_enabled.load(std::memory_order_acquire))
		{
			m_follower.reset();
			m_blocks = 0.0;
			return;
		}
		// When the block's first frame is heard: by the device's clock, which runs evenly, at the mean offset between
		// it and the times the blocks came. The mean follows the drift between the two clocks.
		const double deviceTime = static_cast<double>(block.position) / deviceRate;
		const double offset = (static_cast<double>(block.time) * 1e-9) - deviceTime;
		// A newly opened device counts its frames from 0 again.
		if (m_blocks == 0.0 || block.position < m_position || std::abs(offset - m_offset) > g_clockGap)
		{
			m_blocks = 0.0;
			m_follower.reset(); // a move that waits was for the time before
		}
		m_position = block.position;
		m_blocks = std::min(m_blocks + 1.0, 200.0);
		m_offset = m_blocks == 1.0 ? offset : m_offset + ((offset - m_offset) / m_blocks);
		const HostTime heard = std::llround((deviceTime + m_offset + (latency / deviceRate)) * 1e9);
		if (startAt != 0)
			transport.hold(std::llround(static_cast<double>(startAt - heard) * 1e-9 * sampleRate));
		if (!transport.playingNow() || transport.holding() || sampleRate != deviceRate)
		{
			m_follower.reset();
			return;
		}
		const time::Samples position = transport.positionNow();
		const BarPhase bar = barPhase(tempo.toTicks(position, sampleRate), signatures);
		const double session = m_session->phaseAt(heard, bar.quantum);
		if (m_session->peers() == 0)
		{
			// Alone in the session: it takes over the beats played here.
			m_follower.reset();
			const double off = phaseDistance(bar.phase, session, bar.quantum);
			if (std::abs(off) * 60.0 / tempo.bpmAt(tempo.toTicks(position, sampleRate)) > LinkFollower::g_tolerance)
			{
				m_quantum.store(bar.quantum, std::memory_order_relaxed);
				m_beat.store(heard, bar.phase);
				m_beatRequested.store(true, std::memory_order_release);
			}
			return;
		}
		if (externalSync || transport.recordingOrCountingIn())
		{
			m_follower.reset();
			return;
		}
		const ArrangerPlan* chain = plan != nullptr && plan->plays() ? plan : nullptr;
		time::Samples along = position;
		if (chain != nullptr)
		{
			const std::optional<time::Samples> time =
				arrangerChainTime(*chain, transport.arrangerNow(*chain), position);
			if (!time) // a triggered event that loops is no place of the chain
			{
				m_follower.reset();
				return;
			}
			along = *time;
		}
		const time::Samples to = m_follower.follow(position, along, transport.moveRange(chain != nullptr), block.frames,
			session, tempo, signatures, sampleRate);
		if (to != CuedChase::g_keep)
			transport.moveAlong(to, chain);
	}
}
