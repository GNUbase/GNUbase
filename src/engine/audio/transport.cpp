// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/transport.h"

#include "platform/log.h"

#include <algorithm>
#include <cmath>

namespace gnubase::engine
{
	namespace
	{
		constexpr size_t g_maxRequests = 256;
	}

	// A block has at most one segment per frame: a jump at every frame, with a one-sample cycle.
	Transport::Transport(uint32_t maxFrames) : m_requests(g_maxRequests), m_segments(maxFrames)
	{
		m_block.segments = m_segments.data();
	}

	bool Transport::send(const Request& request)
	{
		if (!m_requests.tryPush(request))
			return false;
		++m_sentRequests;
		return true;
	}

	namespace
	{
		// Where playback from stop would start without the pre-roll.
		time::Samples startWithoutPreRoll(
			const TransportSettings& settings, time::Samples cursor, time::Samples selectionStart)
		{
			switch (settings.startMode)
			{
			case StartMode::Cursor:
				return cursor;
			case StartMode::CycleStart:
				return settings.left;
			case StartMode::Selection:
				return selectionStart >= 0 ? selectionStart : cursor;
			case StartMode::SelectionOrCycleStart:
				return selectionStart >= 0 ? selectionStart : settings.left;
			}
			return cursor;
		}

		time::Samples withPreRoll(const TransportSettings& settings, time::Samples start)
		{
			return std::max<time::Samples>(0, start - (settings.preRoll ? settings.preRollAmount : 0));
		}
	}

	time::Samples Transport::recordStart(const TransportSettings& settings, time::Samples start, time::Samples from)
	{
		const time::Samples punchIn = settings.punchInPoint();
		const time::Samples at = settings.punchIn ? std::max(start, punchIn) : start;
		// A cycle that the pre-roll starts in jumps back before it reaches a record start after it: from there, or
		// from the punch in.
		const bool cycles = settings.cycle && settings.left < settings.right;
		if (cycles && from < settings.right && at >= settings.right)
			return settings.punchIn ? std::max(from, punchIn) : from;
		// One that skips the range from the right to the left locator jumps over a record start in it: at the left.
		const bool skips = settings.cycle && settings.right < settings.left;
		if (skips && from < settings.right && at >= settings.right && at < settings.left)
			return settings.left;
		return at;
	}

	time::Samples Transport::startPosition(time::Samples from) const
	{
		return withPreRoll(m_requested, playStart(from));
	}

	time::Samples Transport::playStart(time::Samples from) const
	{
		if (from < 0 && m_requestedCountingIn)
			from = m_requestedFrom;
		return from >= 0 ? from : startWithoutPreRoll(m_requested, position(), selectionStart());
	}

	time::Samples Transport::recordedFrom() const
	{
		return m_appliedRequests.load(std::memory_order_acquire) >= m_recordRequest
			? m_recordedFrom.load(std::memory_order_acquire)
			: m_recordRequestFrom;
	}

	bool Transport::sync()
	{
		if (m_appliedRequests.load(std::memory_order_acquire) != m_sentRequests)
			return false; // what was asked last comes first
		const uint8_t state = m_state.load(std::memory_order_acquire);
		const bool playing = (state & 1U) != 0;
		const bool recording = (state & 2U) != 0;
		const bool countingIn = (state & 4U) != 0;
		const bool waits = (state & 8U) != 0;
		if (playing == m_requestedPlaying && recording == m_requestedRecording && countingIn == m_requestedCountingIn &&
			waits == m_requestedRecordWaits)
			return false;
		m_requestedPlaying = playing;
		m_requestedRecording = recording;
		m_requestedCountingIn = countingIn;
		m_requestedRecordWaits = waits;
		return true;
	}

	bool Transport::recordingNow() const
	{
		if (m_appliedRequests.load(std::memory_order_acquire) != m_sentRequests)
			return m_requestedRecording && !m_requestedCountingIn;   // what was asked last comes first, as in sync()
		return (m_state.load(std::memory_order_acquire) & 6U) == 2U; // recording, not counting in
	}

	bool Transport::recordsOrWill() const
	{
		if (m_appliedRequests.load(std::memory_order_acquire) != m_sentRequests) // what was asked last comes first
			return m_requestedRecording || m_requestedCountingIn || m_requestedRecordWaits ||
				(m_requestedPlaying && m_requested.punchIn);
		// One load, so that a punch in or out in between isn't missed.
		return (m_state.load(std::memory_order_acquire) & (2U | 4U | 8U | 16U)) != 0;
	}

	time::Samples Transport::position() const
	{
		// The audio thread may apply a locate before its count is stored, so a count it has reached or passed is no
		// longer waiting. Applied counts read after the sent one are at least as new.
		const auto [locates, target] = m_sent.load();
		const auto [applied, cursor] = m_applied.load();
		return applied < locates ? target : cursor;
	}

	bool Transport::play(time::Samples from, time::Samples stopAt, HostTime startAt)
	{
		const time::Samples start = playStart(from);
		Request request;
		request.type = Request::Type::Play;
		request.position = from;
		request.stopAt = stopAt >= 0 ? std::min(stopAt, g_maxPosition) : -1;
		request.startAt = startAt;
		if (!send(request))
			return false;
		if (!m_requestedPlaying)
			m_playbackStart = start;
		m_requestedPlaying = true;
		return true;
	}

	bool Transport::stop(bool discard)
	{
		Request request{Request::Type::Stop, 0, {}, 0};
		request.record = discard;
		if (!send(request))
			return false;
		m_requestedPlaying = false;
		m_requestedRecording = false;
		m_requestedCountingIn = false;
		m_requestedRecordWaits = false;
		return true;
	}

	bool Transport::record(bool on, const graph::CountIn& countIn, time::Samples from, HostTime startAt)
	{
		Request request{Request::Type::Record, from, {}, 0};
		request.record = on;
		request.countIn = countIn;
		request.startAt = startAt;
		if (!send(request))
			return false;
		if (on && !m_requestedRecording) // a recording that runs goes on
		{
			m_recordRequest = m_sentRequests;
			m_recordRequestFrom = from;
		}
		// What the audio thread will do, unless playback reaches a locator meanwhile; sync() corrects it.
		if (!on && m_requestedCountingIn) // nothing played yet
		{
			m_requestedPlaying = false;
			m_requestedRecording = false;
			m_requestedCountingIn = false;
			m_requestedRecordWaits = false;
			return true;
		}
		bool now = !m_requested.punchIn || position() >= m_requested.punchInPoint(); // while playing
		const bool fromStop = !m_requestedPlaying || m_requestedCountingIn;
		if (fromStop)
		{
			if (!m_requestedCountingIn)
				m_requestedFrom = from;
			else if (m_requestedFrom >= 0)
				from = m_requestedFrom;
			m_playbackStart = playStart(from);
			const time::Samples first = startPosition(from);
			now = first == recordStart(m_requested, m_playbackStart, first);
		}
		m_requestedCountingIn = on && (m_requestedCountingIn || (fromStop && countIn.length > 0));
		m_requestedRecording = on && now;
		m_requestedRecordWaits = on && !now && !m_requestedCountingIn;
		m_requestedPlaying = m_requestedPlaying || on;
		return true;
	}

	bool Transport::locate(time::Samples position, HostTime startAt)
	{
		position =
			std::clamp<time::Samples>(position, 0, g_maxPosition); // whoever asks: the audio thread can't overflow
		Request request{Request::Type::Locate, position, {}, m_locates + 1};
		request.startAt = startAt;
		if (!send(request))
			return false;
		++m_locates;
		m_requestedFrom = -1;
		m_sent.store(m_locates, position);
		return true;
	}

	bool Transport::set(const TransportSettings& settings)
	{
		TransportSettings clamped = settings;
		clamped.left = std::clamp<time::Samples>(clamped.left, 0, g_maxPosition);
		clamped.right = std::clamp<time::Samples>(clamped.right, 0, g_maxPosition);
		clamped.punchInPosition = std::clamp<time::Samples>(clamped.punchInPosition, 0, g_maxPosition);
		clamped.punchOutPosition = std::clamp<time::Samples>(clamped.punchOutPosition, 0, g_maxPosition);
		if (clamped.lockPunchToLocators)
		{
			// Locked, the punch points are the locators, also when the lock is released later.
			clamped.punchInPosition = clamped.left;
			clamped.punchOutPosition = clamped.right;
		}
		if (!send({Request::Type::Set, 0, clamped, 0}))
			return false;
		m_requested = clamped;
		return true;
	}

	time::Samples Retiming::operator()(time::Samples position) const
	{
		return std::min(to.toSamples(time::gridTicks(position, from, fromRate), toRate), g_maxPosition);
	}

	void Retiming::retime(TransportSettings& settings) const
	{
		for (time::Samples* position :
			{&settings.left, &settings.right, &settings.punchInPosition, &settings.punchOutPosition})
			*position = (*this)(*position);
		if (toRate == fromRate)
			return;
		for (time::Samples* amount : {&settings.preRollAmount, &settings.postRollAmount})
			*amount = std::llround(static_cast<double>(*amount) * toRate / fromRate);
	}

	bool Transport::retime(std::shared_ptr<const Retiming> retiming)
	{
		const uint64_t applied = appliedRequests();
		m_retimings.erase(std::remove_if(m_retimings.begin(), m_retimings.end(),
							  [applied](const auto& sent) { return sent.first <= applied; }),
			m_retimings.end());
		// The cursor shows at its new place at once, as after a locate.
		const time::Samples cursor = position();
		const time::Samples moved = recordingNow() ? cursor : (*retiming)(cursor);
		Request request;
		request.type = Request::Type::Retime;
		request.retiming = retiming.get();
		request.locate = moved != cursor ? m_locates + 1 : m_locates;
		if (!send(request))
			return false;
		if (moved != cursor)
		{
			++m_locates;
			m_sent.store(m_locates, moved);
		}
		retiming->retime(m_requested);
		m_playbackStart = (*retiming)(m_playbackStart);
		if (m_requestedFrom >= 0)
			m_requestedFrom = (*retiming)(m_requestedFrom);
		m_retimings.emplace_back(m_sentRequests, std::move(retiming));
		return true;
	}

	bool Transport::arrange(const ArrangerState& state, bool pending, const ArrangerPlan* plan)
	{
		Request request{Request::Type::Arrange, 0, {}, 0};
		// On the caller's thread, which holds the plan: the state travels with the events its indices mean (#885).
		request.arranger = plan != nullptr ? arrangerIdentity(*plan, state) : state;
		request.record = pending;
		request.arrangerGeneration = plan != nullptr ? plan->generation : 0;
		return send(request);
	}

	ArrangerState Transport::arranger() const
	{
		const auto [a, b] = m_arrangerShared.load();
		return unpackArranger(a, b);
	}

	std::pair<ArrangerState, uint64_t> Transport::arrangerAndGeneration() const
	{
		const auto [a, b] = m_arrangerShared.load();
		return {unpackArranger(a, b), unpackGeneration(a, b)};
	}

	void Transport::locateTo(time::Samples position) noexcept
	{
		m_position = position;
		m_start = position;
		m_countInFrom = -1;
		m_lapAt = -1;
		m_lapFrom = -1;
		m_inPreRoll = false;
		m_arranger.entering = true;
	}

	// Starts playback from the cursor, the left locator or the selection start per startMode, or from where the caller
	// says with from at or after 0 (an arranger's chain start, #880, or Play Project Range), less the pre-roll;
	// returnToStart comes back to the former. With stopAt at or after 0, playback stops there.
	void Transport::start(time::Samples from, time::Samples stopAt) noexcept
	{
		m_start = from >= 0 ? from : startWithoutPreRoll(m_settings, m_position, selectionStart());
		m_position = withPreRoll(m_settings, m_start);
		m_lapAt = -1;
		m_lapFrom = -1;
		m_inPreRoll = m_position < m_start; // the pre-roll plays toward the start
		m_playing = true;
		m_punchInHeld = false;
		m_stopAt = stopAt >= 0 ? std::min(stopAt, g_maxPosition) : -1;
		m_stopAtPostRoll = false;
		m_arranger.entering = true;
	}

	// Recording from stop: playback starts as play does, or from from, recording where it would start without the
	// pre-roll.
	void Transport::startRecording(time::Samples from) noexcept
	{
		start(from);
		m_recordAt = recordStart(m_settings, m_start, m_position);
		if (m_position == m_recordAt)
			beginRecording();
	}

	void Transport::beginRecording() noexcept
	{
		if (!m_recording)
			m_recordedFrom.store(m_position, std::memory_order_release);
		m_recording = true;
		m_recordAt = -1; // started by hand during the pre-roll: no second start later
	}

	time::Samples Transport::countedInStart() const noexcept
	{
		return m_countInFrom >= 0 ? m_countInFrom : startWithoutPreRoll(m_settings, m_position, selectionStart());
	}

	void Transport::autoStop() noexcept
	{
		m_playing = false;
		m_recording = false;
		m_recordAt = -1;
		m_position = m_settings.returnToStart ? m_start : m_stopAt;
		m_stopAt = -1;
		m_stopAtPostRoll = false;
	}

	void Transport::chase(time::Samples position) noexcept
	{
		m_hold = 0;
		m_stopAt = -1;
		m_stopAtPostRoll = false;
		if (position >= 0)
		{
			locateTo(std::min(position, g_maxPosition));
			m_punchInHeld = m_punchInHeld && m_playing;
			m_playing = true;
			if (m_recordAt >= 0) // waiting for the record start: it moves along, as for a locate
				m_recordAt = recordStart(m_settings, m_position, m_position);
			return;
		}
		m_playing = false;
		m_recording = false;
		m_recordAt = -1;
	}

	void Transport::chase(time::Samples position, const ArrangerState& state, uint64_t generation) noexcept
	{
		chase(position);
		if (position < 0)
			return;
		m_arranger = state;
		m_arranger.entering = false;
		m_stateGeneration = generation;
	}

	void Transport::chaseAlong(time::Samples time, const ArrangerPlan* chain) noexcept
	{
		if (chain == nullptr || time < 0)
		{
			chase(time);
			return;
		}
		const ArrangerPlace place = arrangerAtChainTime(*chain, time);
		ArrangerState state;
		state.step = place.step;
		state.repeat = place.repeat;
		chase(place.position, arrangerIdentity(*chain, state), chain->generation);
	}

	void Transport::locateAlong(time::Samples time, const ArrangerPlan* chain) noexcept
	{
		if (chain == nullptr || time < 0)
		{
			locateTo(std::min(time, g_maxPosition));
			return;
		}
		const ArrangerPlace place = arrangerAtChainTime(*chain, time);
		ArrangerState state;
		state.step = place.step;
		state.repeat = place.repeat;
		locateTo(place.position); // sets m_arranger.entering: the next start or advance enters the chain here
		m_arranger = arrangerIdentity(*chain, state);
		m_arranger.entering = true;
		m_stateGeneration = chain->generation;
	}

	void Transport::moveAlong(time::Samples time, const ArrangerPlan* chain) noexcept
	{
		if (chain == nullptr)
		{
			m_position = time;
			return;
		}
		const ArrangerPlace place = arrangerAtChainTime(*chain, time);
		ArrangerState state = arrangerNow(*chain);
		state.step = place.step;
		state.repeat = place.repeat;
		state.section = -1;
		state.entering = false;
		m_arranger = arrangerIdentity(*chain, state);
		m_stateGeneration = chain->generation;
		m_position = place.position;
	}

	std::pair<time::Samples, time::Samples> Transport::moveRange(bool arranged) const noexcept
	{
		std::pair<time::Samples, time::Samples> range{0, g_maxPosition};
		const auto until = [this, &range](time::Samples point)
		{
			if (point > m_position)
				range.second = std::min(range.second, point);
		};
		const auto from = [this, &range](time::Samples point)
		{
			if (point <= m_position)
				range.first = std::max(range.first, point);
		};
		const bool cycles = !arranged && m_settings.cycle && m_settings.left != m_settings.right && m_stopAt < 0;
		if (cycles)
		{
			from(m_settings.left);
			from(m_settings.right); // behind it playback has left the cycle
			until(m_settings.right);
		}
		until(m_recordAt);
		until(m_stopAt);
		if (m_settings.punchIn && !m_punchInHeld)
		{
			until(m_settings.punchInPoint());
			from(m_settings.punchInPoint() + 1); // back over it playback would punch in
		}
		return range;
	}

	ArrangerState Transport::arrangerNow(const ArrangerPlan& plan) const noexcept
	{
		// As advance finds it: a start or locate enters the chain at its position, a new plan finds its steps again.
		if (m_arranger.entering)
			return arrangerEnter(plan, arrangerRemapped(plan, m_arranger), m_start);
		if (plan.generation != m_planGeneration)
			return arrangerEnter(plan, arrangerRemapped(plan, m_arranger), m_inPreRoll ? m_start : m_position);
		return m_arranger;
	}

	void Transport::apply(const Request& request) noexcept
	{
		switch (request.type)
		{
		case Request::Type::Play:
			if (!m_playing && !m_countingIn)
			{
				start(request.position, request.stopAt);
				m_startAt = request.startAt;
			}
			return;
		case Request::Type::Stop:
			if (m_playing || m_countingIn)
				++m_stoppedRequests;
			m_countingIn = false;
			m_startAt = 0;
			m_hold = 0;
			m_inPreRoll = false; // playback isn't rolling in anymore
			if (!m_playing)
				return;
			if (request.record && m_recording)
				++m_block.discards;
			m_playing = false;
			m_recording = false;
			m_recordAt = -1;
			m_stopAt = -1;
			m_stopAtPostRoll = false;
			m_punchedOut = false; // a playback that starts again in this block is a new one
			if (m_settings.returnToStart)
				m_position = m_start;
			return;
		case Request::Type::Locate:
			locateTo(request.position);
			m_locate = request.locate;
			if (m_playing && (m_hold > 0 || m_startAt != 0)) // a start that is still held
			{
				if (request.startAt != 0)
					m_startAt = request.startAt;
				if (m_recording) // nothing is recorded yet: it starts here
					m_recordedFrom.store(m_position, std::memory_order_release);
			}
			m_stopAt = -1;
			m_stopAtPostRoll = false;
			if (m_recordAt >= 0) // waiting for the record start: it moves along, but not before the punch in
				m_recordAt = recordStart(m_settings, request.position, request.position);
			return;
		case Request::Type::Set:
			if (request.settings.punchIn && !m_settings.punchIn)
				m_punchInHeld = false;
			m_settings = request.settings;
			if (!m_settings.stopAfterPunchOut && m_stopAtPostRoll)
			{
				// Switched off during the post-roll: playback goes on.
				m_stopAt = -1;
				m_stopAtPostRoll = false;
			}
			if (m_recordAt >= 0) // waiting for the record start: it follows the punch in (#588)
				m_recordAt = recordStart(m_settings, std::max(m_start, m_position), m_position);
			return;
		case Request::Type::Retime:
		{
			const Retiming& retimed = *request.retiming;
			if (!m_recording)
			{
				if (m_lapAt >= 0)
					m_lapAt = retimed(m_lapAt);
				if (m_lapFrom >= 0)
					m_lapFrom = retimed(m_lapFrom);
				m_position = retimed(m_position);
			}
			m_locate = request.locate;
			m_start = retimed(m_start);
			if (m_countInFrom >= 0)
				m_countInFrom = retimed(m_countInFrom);
			if (m_recordAt >= 0)
				m_recordAt = retimed(m_recordAt);
			if (m_stopAt >= 0)
				m_stopAt = retimed(m_stopAt);
			retimed.retime(m_settings);
			return;
		}
		case Request::Type::Arrange:
			if (request.record)
			{
				m_arranger.pendingStep = request.arranger.step;
				m_arranger.pendingRepeat = request.arranger.repeat;
				m_arranger.pendingSection = request.arranger.step >= 0 ? -1 : request.arranger.section;
				m_arranger.pendingEvent = request.arranger.stepEvent;
				m_arranger.pendingRank = request.arranger.stepRank;
				m_arranger.pendingSectionEvent = request.arranger.sectionEvent;
			}
			else
			{
				m_arranger = request.arranger;
				m_arranger.entering = false;
				if (request.arrangerGeneration != 0)
					m_stateGeneration = request.arrangerGeneration; // the state's indices walk that plan
			}
			return;
		case Request::Type::Record:
			if (!request.record)
			{
				if (m_countingIn)
				{
					++m_stoppedRequests;
					m_startAt = 0;
					m_hold = 0;
				}
				m_recording = false;
				m_recordAt = -1;
				m_countingIn = false;
				m_punchedOut = false;
				return;
			}
			m_stopAt = -1; // recording again during the post-roll
			m_punchInHeld = false;
			if (m_countingIn)
			{
				if (request.countIn.length > 0) // from where playback now starts
				{
					m_countIn = request.countIn;
					m_countedIn = 0;
					m_startAt = request.startAt;
				}
				return;
			}
			// A count-in that the command thread starts again (a locate, a new pre-roll) after it ended here but
			// before it saw that (sync): playback started as the count-in planned, and the record start waits.
			if (m_playing && request.countIn.length > 0)
				return;
			if (!m_playing && request.countIn.length > 0)
			{
				m_countingIn = true;
				m_countIn = request.countIn;
				m_countedIn = 0;
				m_countInFrom = request.position;
				m_startAt = request.startAt;
				return;
			}
			if (!m_playing)
			{
				startRecording(request.position);
				m_startAt = request.startAt;
				return;
			}
			// With punch in before the punch in position, the punch in starts recording; it waits there as from stop,
			// so that it moves along with a locate (#588).
			if (!m_settings.punchIn || m_position >= m_settings.punchInPoint())
			{
				beginRecording();
			}
			else
			{
				// Where playback gets to it: in a cycle that skips it, at the left locator.
				m_recordAt = recordStart(m_settings, m_position, m_position);
			}
			return;
		}
	}

	void Transport::publish(bool changed, const ArrangerPlan* plan) noexcept
	{
		// A count-in plays toward a recording: it counts as playing, and as recording if recording starts where
		// playback starts, so recording stays as it is when the count-in ends.
		bool recording = m_recording;
		time::Samples countInStart = -1;
		if (m_countingIn)
		{
			const time::Samples start = countedInStart();
			countInStart = withPreRoll(m_settings, start);
			recording = recordStart(m_settings, start, countInStart) == countInStart;
		}
		else if (m_playing && m_hold > 0)
		{
			countInStart = m_position;
		}
		m_countInStart.store(countInStart, std::memory_order_release);
		if (m_arranger != m_publishedArranger || m_stateGeneration != m_publishedGeneration)
		{
			// Only where playback is counts as a change, not whether it still has to find that out.
			changed = changed || !samePlace(m_arranger, m_publishedArranger);
			m_publishedArranger = m_arranger;
			m_publishedGeneration = m_stateGeneration;
			const auto [a, b] = pack(m_arranger, m_stateGeneration);
			m_arrangerShared.store(a, b);
		}
		const bool waits = m_playing && !m_recording && !m_countingIn && m_recordAt >= 0;
		const auto state = static_cast<uint8_t>((m_playing || m_countingIn ? 1U : 0U) | (recording ? 2U : 0U) |
			(m_countingIn ? 4U : 0U) | (waits ? 8U : 0U) | (willPunchIn(plan) ? 16U : 0U));
		if (state == m_published && !changed)
			return;
		m_published = state;
		m_state.store(state, std::memory_order_release);
		m_changes.store(m_changes.load(std::memory_order_relaxed) + 1, std::memory_order_release);
	}

	bool Transport::willPunchIn(const ArrangerPlan* plan) const noexcept
	{
		if (!m_playing || m_recording || !m_settings.punchIn || m_punchInHeld)
			return false;
		const time::Samples point = m_settings.punchInPoint();
		if (m_stopAt >= 0 && point >= m_stopAt)
			return false;
		if (plan != nullptr && plan->plays())
			return arrangerReaches(*plan, arrangerNow(*plan), m_position, point);
		const time::Samples left = m_settings.left;
		const time::Samples right = m_settings.right;
		// As advance cycles: at the right locator playback goes on at the left one.
		if (!m_settings.cycle || left == right || m_stopAt >= 0 || m_position >= right)
			return point >= m_position;
		return (point >= m_position && point < right) || (point >= left && (point < right || right < left));
	}

	void Transport::update(const ArrangerPlan* plan, uint64_t program) noexcept
	{
		uint64_t applied = 0;
		while (m_waits || m_requests.tryPop(m_waiting))
		{
			m_waits = m_waiting.type == Request::Type::Retime && m_waiting.retiming->program > program;
			if (m_waits)
				break;
			apply(m_waiting);
			++applied;
		}
		m_applied.store(m_locate, m_position);
		if (applied == 0)
			return;
		// The state first: a sync that sees every request applied also sees what they did.
		publish(true, plan);
		m_appliedRequests.store(m_appliedRequests.load(std::memory_order_relaxed) + applied, std::memory_order_release);
	}

	void Transport::endRecording() noexcept
	{
		update();
		m_punchInHeld = true;
		apply({Request::Type::Record, 0, {}, 0}); // off
		publish(true);
	}

	const graph::TransportBlock& Transport::advance(
		uint32_t frames, const ArrangerPlan* plan, uint64_t program) noexcept
	{
		update(plan, program);
		const bool arranged = plan != nullptr && plan->plays();
		// Playback enters the chain where it starts without the pre-roll, so that the pre-roll plays into the step. A
		// new plan (a chain edit, another active chain) has other step indices: the state finds its step and a step
		// or event waiting again by the events they play in the state, never in a plan the block didn't bring (#885).
		if (!arranged)
		{
			m_arranger.entering = false; // linear playback is where it is: arranger mode switched on enters there
		}
		else if (m_arranger.entering)
		{
			m_arranger = arrangerEnter(*plan, arrangerRemapped(*plan, m_arranger), m_start);
			m_stateGeneration = plan->generation;
		}
		else if (plan->generation != m_planGeneration)
		{
			// During the pre-roll the position is before the start, where no step's event holds it yet, so enter at
			// the start without the pre-roll to keep the chain playing (#885). After it, playback is at the position,
			// even where the chain has played back before the start.
			m_arranger = arrangerEnter(*plan, arrangerRemapped(*plan, m_arranger), m_inPreRoll ? m_start : m_position);
			m_stateGeneration = plan->generation;
		}
		m_planGeneration = plan != nullptr ? plan->generation : 0;
		GNUBASE_ASSERT(frames <= m_segments.size());
		frames = std::min(frames, static_cast<uint32_t>(m_segments.size()));
		if (m_playing && m_stopAt >= 0 && m_position >= m_stopAt)
			autoStop();
		m_block.recording = false;
		m_block.position = m_position;
		m_block.segmentCount = 0;
		m_block.countInFrames = 0;
		m_block.click = m_settings.metronome;
		uint32_t offset = 0;
		if (m_countingIn && m_hold >= frames)
		{
			m_hold -= frames;
			offset = frames;
		}
		else if (m_countingIn)
		{
			offset = static_cast<uint32_t>(std::min<time::Samples>(frames, m_countIn.length - m_countedIn));
			m_block.countInFrames = offset;
			m_block.countInPosition = m_countedIn;
			m_block.countIn = m_countIn;
			m_countedIn += offset;
			if (m_countedIn >= m_countIn.length)
			{
				m_countingIn = false;
				startRecording(countedInStart());
				m_block.position = m_position;
			}
		}
		if (m_playing && m_hold > 0)
		{
			const auto held = static_cast<uint32_t>(std::min<time::Samples>(m_hold, frames - offset));
			m_hold -= held;
			offset += held;
		}
		m_block.playing = m_playing && offset < frames;
		if (!m_block.playing)
		{
			m_applied.store(m_locate, m_position);
			publish(false, plan);
			return m_block;
		}

		// In arranger mode the chain decides where playback goes, not the cycle, and without room between the locators
		// there is nothing to cycle. A playback that stops at a position plays through to it, also with cycle on.
		const bool loops = !arranged && m_settings.cycle && m_settings.left != m_settings.right;
		const bool cycles = loops && m_stopAt < 0;
		m_block.cycle = cycles;
		const bool punchesIn = m_settings.punchIn && !m_punchInHeld;
		const bool punchesOut = m_settings.punchOut && !m_settings.lockRecord; // Lock Record ignores it
		while (offset < frames)
		{
			// Punching in where recording from stop starts or at the punch in position.
			if (!m_recording && (m_position == m_recordAt || (punchesIn && m_position == m_settings.punchInPoint())))
			{
				beginRecording();
			}
			uint32_t length = frames - offset;
			bool jumps = false;
			ArrangerTurn turn;
			if (arranged)
			{
				turn = arrangerNext(*plan, m_arranger, m_position);
				if (turn.at == m_position) // a turn here: no frames before it
				{
					m_arranger = turn.next;
					// A turn that moves playback is a jump: count it, and where it jumped from, before the cursor
					// goes (p. 894). A turn to where playback already is (the next event directly follows, or the
					// chain's end) is no jump.
					if (turn.to != m_position)
					{
						m_arrangerJumpFrom.store(m_position, std::memory_order_release);
						m_arrangerJumps.store(
							m_arrangerJumps.load(std::memory_order_relaxed) + 1, std::memory_order_release);
					}
					m_position = turn.to;
					m_inPreRoll = false; // the chain has taken over
					if (turn.stops)
					{
						m_playing = false;
						m_recording = false;
						m_recordAt = -1;
						break;
					}
					continue;
				}
				if (turn.at > m_position && turn.at - m_position <= length)
				{
					length = static_cast<uint32_t>(turn.at - m_position);
					jumps = true;
				}
			}
			else if (cycles && m_position < m_settings.right && m_settings.right - m_position <= length)
			{
				length = static_cast<uint32_t>(m_settings.right - m_position);
				jumps = true;
			}
			// The segment ends where recording punches in or out.
			const auto until = [this, &length, &jumps](time::Samples point)
			{
				if (point > m_position && point - m_position < length)
				{
					length = static_cast<uint32_t>(point - m_position);
					jumps = false;
				}
			};
			if (!m_recording && m_recordAt >= 0)
				until(m_recordAt);
			if (!m_recording && punchesIn)
				until(m_settings.punchInPoint());
			if (m_recording && punchesOut)
				until(m_settings.punchOutPoint());
			if (m_stopAt >= 0)
				until(m_stopAt);
			// After an automatic punch out in a cycle whose punch in comes around again.
			const bool punchedOut = m_punchedOut && !m_recording && cycles && m_position < m_settings.right &&
				m_settings.punchIn && m_settings.punchInPoint() >= m_settings.left &&
				m_settings.punchInPoint() < m_settings.right;
			m_segments[m_block.segmentCount++] = {offset, length, m_position, m_recording, m_position == m_lapAt,
				m_laps.load(std::memory_order_relaxed), m_arrangerJumps.load(std::memory_order_relaxed), m_locate,
				m_lapFrom, m_arrangerJumpFrom.load(std::memory_order_relaxed), punchedOut};
			m_lapAt = -1;
			m_block.recording = m_block.recording || m_recording;
			offset += length;
			m_position += length;
			if (m_inPreRoll && m_position >= m_start)
				m_inPreRoll = false; // the pre-roll has reached where playback starts
			if (m_recording && punchesOut && m_position == m_settings.punchOutPoint())
			{
				m_recording = false;
				m_punchedOut = true;
				if (m_settings.stopAfterPunchOut && !loops)
				{
					m_stopAt = m_settings.punchOutPoint() + (m_settings.postRoll ? m_settings.postRollAmount : 0);
					m_stopAtPostRoll = true;
				}
			}
			if (m_stopAt >= 0 && m_position >= m_stopAt) // at the exact sample: the rest of the block is silent
			{
				autoStop();
				break;
			}
			if (jumps && arranged)
			{
				m_arranger = turn.next;
				// A turn that moves playback is a jump: count it, and where it jumped from, before the cursor goes
				// (p. 894). A turn to where playback already is (the next event directly follows, or the chain's
				// end) is no jump.
				if (turn.to != m_position)
				{
					m_arrangerJumpFrom.store(m_position, std::memory_order_release);
					m_arrangerJumps.store(
						m_arrangerJumps.load(std::memory_order_relaxed) + 1, std::memory_order_release);
				}
				m_position = turn.to;
				m_inPreRoll = false; // the chain has taken over
				if (turn.stops)      // Pause After Repeats: the rest of the block is silent
				{
					m_playing = false;
					m_recording = false;
					m_recordAt = -1;
					break;
				}
			}
			else if (jumps)
			{
				m_lapFrom = m_position; // the right locator the lap jumps from
				m_position = m_settings.left;
				m_lapAt = m_position;
				m_laps.store(m_laps.load(std::memory_order_relaxed) + 1, std::memory_order_release);
				m_inPreRoll = false; // the cycle jumped: playback isn't rolling in anymore
			}
		}
		m_applied.store(m_locate, m_position);
		publish(false, plan);
		return m_block;
	}

	time::Samples Transport::steadyFrames(const ArrangerPlan* plan) const noexcept
	{
		if (!m_playing || m_countingIn || m_hold > 0 || m_lapAt >= 0 || (plan != nullptr && plan->plays()))
			return 0;
		// Recording that began or ended at the end of the last block.
		if (m_block.segmentCount == 0 || m_segments[m_block.segmentCount - 1].recording != m_recording)
			return 0;
		time::Samples frames = std::max<time::Samples>(g_maxPosition - m_position, 0);
		const auto until = [this, &frames](time::Samples point)
		{
			if (point >= m_position)
				frames = std::min(frames, point - m_position);
		};
		if (m_settings.cycle && m_settings.left != m_settings.right)
			until(m_settings.right);
		if (!m_recording && m_recordAt >= 0)
			until(m_recordAt);
		if (!m_recording && m_settings.punchIn && !m_punchInHeld)
			until(m_settings.punchInPoint());
		if (m_recording && m_settings.punchOut)
			until(m_settings.punchOutPoint());
		if (m_stopAt >= 0)
			until(m_stopAt);
		return frames;
	}

	void PlayedPositions::add(uint64_t start, uint32_t frames, const graph::TransportBlock& transport) noexcept
	{
		const size_t size = m_positions.size();
		if (size == 0)
			return;
		for (uint32_t i = 0; i < frames; ++i)
		{
			m_positions[(start + i) % size] = -1;
			m_recording[(start + i) % size] = 0;
		}
		const bool discarded = transport.discards != m_discards;
		if (discarded)
		{
			m_discards = transport.discards;
			m_discardedAt = static_cast<int64_t>(start);
		}
		// A pass starts: the one before stopped at m_played, in the same block after Re-Record.
		if (transport.segmentCount > 0 && (!m_playing || discarded))
		{
			m_stops[m_lap.pass % m_stops.size()] = {m_lap.pass, m_played, m_lap.lap, m_lap.right};
			m_lap = {m_lap.lap, m_lap.pass + 1, -1, -1, m_played, m_lap.lap, m_lap.right, m_lap.locates, false};
		}
		m_playing = transport.segmentCount > 0;
		m_lap.cycle = transport.cycle;
		for (size_t s = 0; s < transport.segmentCount; ++s)
		{
			const graph::TransportSegment& segment = transport.segments[s];
			// The lap is the transport's own count, so that a pass punched out by a stop or a locate compares against
			// the same numbering, also after the device was opened again.
			if (segment.lap) // the locators it jumped between, as they were (#2096)
			{
				m_lap = {segment.cycleLaps, m_lap.pass, segment.position, m_played, m_lap.stopped, m_lap.stoppedLap,
					m_lap.stoppedRight, segment.locates, m_lap.cycle};
			}
			else
			{
				m_lap.lap = segment.cycleLaps;
				m_lap.locates = segment.locates;
			}
			m_played = segment.position + segment.frames;
			if (segment.recording)
				m_recordedEnd = static_cast<int64_t>(start + segment.offset + segment.frames);
			for (uint32_t i = 0; i < segment.frames; ++i)
			{
				m_positions[(start + segment.offset + i) % size] = segment.position + i;
				m_recording[(start + segment.offset + i) % size] =
					static_cast<uint8_t>(segment.punchedOut ? 2 : static_cast<int>(segment.recording));
				m_laps[(start + segment.offset + i) % size] = m_lap;
			}
		}
		m_end = static_cast<int64_t>(start + frames);
	}

	time::Samples PlayedPositions::at(int64_t frame) const noexcept
	{
		const auto size = static_cast<int64_t>(m_positions.size());
		if (frame < 0 || frame >= m_end || frame < m_end - size)
			return -1;
		return m_positions[static_cast<size_t>(frame % size)];
	}

	PlayedLap PlayedPositions::lapAt(int64_t frame) const noexcept
	{
		return at(frame) >= 0 ? m_laps[static_cast<size_t>(frame % static_cast<int64_t>(m_laps.size()))] : m_lap;
	}

	time::Samples PlayedPositions::recordedAt(int64_t frame) const noexcept
	{
		const time::Samples position = at(frame);
		return position >= 0 && m_recording[static_cast<size_t>(frame % static_cast<int64_t>(m_recording.size()))] == 1
			? position
			: -1;
	}

	time::Samples PlayedPositions::recorderAt(int64_t frame) const noexcept
	{
		const time::Samples position = at(frame);
		if (position < 0)
			return -1;
		const uint8_t state = m_recording[static_cast<size_t>(frame % static_cast<int64_t>(m_recording.size()))];
		if (state == 2)
			return g_punchedOut;
		return state == 1 ? position : -1;
	}
}
