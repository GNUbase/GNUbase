// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/hosttime.h"

#include <cstddef>
#include <functional>
#include <memory>

namespace gnubase::engine
{
	// A participant in an Ableton Link session (#1853): the tempo, beat and start/stop state it shares with the peers
	// on the local network. Times are host times, beats quarter notes, and a phase is the beats since a bar of quantum
	// beats began. Only one thread, the command thread, changes the session; the audio thread reads the phase.
	class LinkSession
	{
	public:
		struct State
		{
			double tempo = 120.0; // BPM
			bool playing = false;
			HostTime playingAt = 0; // when it started or stopped, or will
		};

		LinkSession() = default;
		virtual ~LinkSession() = default;
		LinkSession(const LinkSession&) = delete;
		LinkSession& operator=(const LinkSession&) = delete;

		// Command thread. A session joins its peers' when it is switched on: their tempo and beats hold.
		virtual void enable(bool enabled, bool startStopSync) = 0;
		virtual State state() const = 0;
		virtual void setTempo(double bpm, HostTime at) = 0;
		virtual void setPlaying(bool playing, HostTime at) = 0;
		// The session's phase is phase at that time. Only for a session without peers, whose beats would jump.
		virtual void setPhase(double phase, HostTime at, double quantum) = 0;
		// When the session next has the phase, from a time on.
		virtual HostTime nextPhase(double phase, HostTime from, double quantum) const = 0;

		// Any thread, also the audio thread.
		virtual size_t peers() const noexcept = 0;
		// Audio thread.
		virtual double phaseAt(HostTime at, double quantum) const noexcept = 0;
	};

	// Makes a session, switched off, with a tempo; changed is called on a thread of the session's whenever the peers,
	// the tempo or the start/stop state changed.
	using LinkFactory = std::function<std::unique_ptr<LinkSession>(double bpm, std::function<void()> changed)>;

	// The LinkFactory of the network.
	std::unique_ptr<LinkSession> makeLinkSession(double bpm, const std::function<void()>& changed);
}
