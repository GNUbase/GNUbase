// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/linksession.h"

#include <ableton/Link.hpp>

#include <chrono>
#include <cmath>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		using Micros = std::chrono::microseconds;

		// The network's session. Discovery and networking run on Link's own threads.
		class NetworkSession : public LinkSession
		{
		public:
			NetworkSession(double bpm, const std::function<void()>& changed) : m_link(bpm)
			{
				m_link.setNumPeersCallback([changed](std::size_t) { changed(); });
				m_link.setTempoCallback([changed](double) { changed(); });
				m_link.setStartStopCallback([changed](bool) { changed(); });
			}

			void enable(bool enabled, bool startStopSync) override
			{
				m_link.enableStartStopSync(startStopSync);
				m_link.enable(enabled);
			}

			State state() const override
			{
				const auto state = m_link.captureAppSessionState();
				return {state.tempo(), state.isPlaying(), toHost(state.timeForIsPlaying())};
			}

			void setTempo(double bpm, HostTime at) override
			{
				auto state = m_link.captureAppSessionState();
				state.setTempo(bpm, toLink(at));
				m_link.commitAppSessionState(state);
			}

			void setPlaying(bool playing, HostTime at) override
			{
				auto state = m_link.captureAppSessionState();
				state.setIsPlaying(playing, toLink(at));
				m_link.commitAppSessionState(state);
			}

			void setPhase(double phase, HostTime at, double quantum) override
			{
				auto state = m_link.captureAppSessionState();
				state.requestBeatAtTime(phase, toLink(at), quantum);
				m_link.commitAppSessionState(state);
			}

			HostTime nextPhase(double phase, HostTime from, double quantum) const override
			{
				const auto state = m_link.captureAppSessionState();
				const Micros at = toLink(from);
				const double wait = std::fmod(phase - state.phaseAtTime(at, quantum) + quantum, quantum);
				return toHost(state.timeAtBeat(state.beatAtTime(at, quantum) + wait, quantum));
			}

			size_t peers() const noexcept override { return m_link.numPeers(); }

			double phaseAt(HostTime at, double quantum) const noexcept override
			{
				return m_link.captureAudioSessionState().phaseAtTime(toLink(at), quantum);
			}

		private:
			// Link has a clock of its own, which need not be hostTime()'s: times are carried over relative to now.
			Micros toLink(HostTime time) const
			{
				const HostTime ahead = time - hostTime();
				return m_link.clock().micros() + Micros{ahead / 1000};
			}

			HostTime toHost(Micros time) const
			{
				const Micros ahead = time - m_link.clock().micros();
				return hostTime() + (ahead.count() * 1000);
			}

			ableton::Link m_link;
		};
	}

	std::unique_ptr<LinkSession> makeLinkSession(double bpm, std::function<void()> changed)
	{
		return std::make_unique<NetworkSession>(bpm, changed);
	}
}
