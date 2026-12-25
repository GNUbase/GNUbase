// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/linksession.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <utility>

namespace gnubase::test
{
	// A Link network in memory: the sessions made by its factory() find each other as soon as they are switched on, and
	// the first one's tempo and beats hold. As with Link, tempos are 20 to 999 BPM, and a session that switches
	// start/stop sync on later learns of the others' state with their next start or stop. It must outlive the sessions.
	class FakeLinkNetwork
	{
	public:
		class Session : public engine::LinkSession
		{
		public:
			Session(FakeLinkNetwork& network, double bpm, std::function<void()> changed) : m_network(network)
			{
				m_own.state.tempo = bpm;
				const std::scoped_lock lock(m_network.m_mutex);
				m_network.m_changed[this] = std::move(changed);
			}
			~Session() override
			{
				{
					const std::scoped_lock lock(m_network.m_mutex);
					m_network.m_changed.erase(this);
				}
				FakeLinkNetwork::Session::enable(false, false);
			}
			Session(const Session&) = delete;
			Session& operator=(const Session&) = delete;

			void enable(bool enabled, bool startStopSync) override
			{
				{
					const std::scoped_lock lock(m_network.m_mutex);
					m_startStopSync = startStopSync;
					if (enabled == m_enabled)
						return;
					if (!enabled)
						m_own = m_network.m_shared;
					else if (m_network.m_enabled == 0)
						m_network.m_shared = m_own;
					else if (startStopSync)
						takeStart(m_network.m_shared.state);
					m_enabled = enabled;
					m_network.m_enabled += enabled ? 1 : -1;
				}
				m_network.changed();
			}

			State state() const override
			{
				const std::scoped_lock lock(m_network.m_mutex);
				State state = m_own.state;
				state.tempo = shared().state.tempo;
				return state;
			}

			void setTempo(double bpm, HostTime at) override
			{
				const double taken = std::clamp(bpm, 20.0, 999.0);
				if (taken != state().tempo) // no change calls nobody
					change([&](Shared& shared) { shared.setTempo(taken, at); });
			}

			void setPlaying(bool playing, HostTime at) override
			{
				change(
					[&](Shared& shared)
					{
						shared.state.playing = playing;
						shared.state.playingAt = at;
						takeStart(shared.state);
						if (m_enabled)
							for (const auto& [session, changed] : m_network.m_changed)
								if (session->m_enabled && session->m_startStopSync)
									session->takeStart(shared.state);
					});
			}

			void setPhase(double phase, HostTime at, double /*quantum*/) override
			{
				++m_network.m_phasesSet;
				change([&](Shared& shared)
					{ shared.origin += std::llround((shared.beat(at) - phase) * shared.beatTime()); });
			}

			HostTime nextPhase(double phase, HostTime from, double quantum) const override
			{
				const std::scoped_lock lock(m_network.m_mutex);
				const double beat = shared().beat(from);
				const double wait = phase - std::fmod(beat, quantum);
				return from + std::llround((wait < 0 ? wait + quantum : wait) * shared().beatTime());
			}

			size_t peers() const noexcept override
			{
				const std::scoped_lock lock(m_network.m_mutex);
				return m_enabled ? static_cast<size_t>(m_network.m_enabled - 1) : 0;
			}

			double phaseAt(HostTime at, double quantum) const noexcept override
			{
				const std::scoped_lock lock(m_network.m_mutex);
				const double phase = std::fmod(shared().beat(at), quantum);
				return phase < 0 ? phase + quantum : phase;
			}

		private:
			friend class FakeLinkNetwork;

			struct Shared
			{
				State state;
				HostTime origin = 0; // when beat 0 was

				double beatTime() const { return 60e9 / state.tempo; }
				double beat(HostTime at) const { return static_cast<double>(at - origin) / beatTime(); }
				void setTempo(double bpm, HostTime at)
				{
					const double now = beat(at);
					state.tempo = bpm;
					origin = at - std::llround(now * beatTime());
				}
			};

			void takeStart(const State& state)
			{
				m_own.state.playing = state.playing;
				m_own.state.playingAt = state.playingAt;
			}

			const Shared& shared() const { return m_enabled ? m_network.m_shared : m_own; }

			template <typename Change> void change(Change apply)
			{
				{
					const std::scoped_lock lock(m_network.m_mutex);
					apply(m_enabled ? m_network.m_shared : m_own);
				}
				m_network.changed();
			}

			FakeLinkNetwork& m_network;
			Shared m_own;
			bool m_enabled = false;
			bool m_startStopSync = false;
		};

		engine::LinkFactory factory()
		{
			return [this](double bpm, std::function<void()> changed) -> std::unique_ptr<engine::LinkSession>
			{ return std::make_unique<Session>(*this, bpm, std::move(changed)); };
		}

		// A peer switched on with start/stop sync, for a test to play the other application with.
		std::unique_ptr<engine::LinkSession> join(double bpm)
		{
			std::unique_ptr<engine::LinkSession> peer = factory()(bpm, [] {});
			peer->enable(true, true);
			return peer;
		}

		// How often a session without peers was given the beats of its application.
		int phasesSet() const { return m_phasesSet; }

	private:
		// Under the lock, so that a session that goes away isn't called any more: the callbacks only post commands.
		void changed()
		{
			const std::scoped_lock lock(m_mutex);
			for (const auto& [session, call] : m_changed)
				call();
		}

		std::mutex m_mutex;
		std::atomic<int> m_phasesSet{0};
		int m_enabled = 0;
		Session::Shared m_shared;
		std::map<Session*, std::function<void()>> m_changed;
	};
}
