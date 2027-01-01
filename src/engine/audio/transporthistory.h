// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/transportjumps.h"
#include "engine/graph/processor.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace gnubase::engine
{
	// Where the transport was in the last blocks, so that what plays after a path latency finds the project position
	// of the audio that arrives there (#71): the audio at a node whose inputs are delay frames late belongs where the
	// transport was delay frames ago. Kept as runs of frames that play on or stand still, so its size doesn't depend
	// on the latency. Audio thread only; fixed size, so it never allocates.
	class TransportHistory
	{
	public:
		static constexpr size_t g_capacity = 256;

		// Frames of the current block that played consecutive positions, or during which the transport stood.
		struct Part
		{
			uint32_t offset = 0;  // the part's first frame in the current block
			uint32_t frames = 0;  // at least 1
			int64_t position = 0; // of its first frame, or where the transport stood
			bool playing = false;
			bool moved = false; // playback jumped or started here, or the stopped cursor moved (TransportJumps)
			graph::TransportSegment stamp;
		};

		// The current block, of frames frames.
		void add(const graph::TransportBlock& transport, uint32_t frames) noexcept
		{
			uint32_t at = 0;
			if (transport.playing)
			{
				for (size_t s = 0; s < transport.segmentCount; ++s)
				{
					const graph::TransportSegment& segment = transport.segments[s];
					if (segment.offset > at) // the count-in
						stand(segment.position, false, segment.offset - at);
					const bool moved = m_jumps.plays(segment);
					if (moved || m_count == 0 || !run(0).playing || run(0).stamp.recording != segment.recording ||
						run(0).stamp.punchedOut != segment.punchedOut || run(0).stamp.locates != segment.locates)
						begin({m_end, segment.position, true, moved, segment});
					m_end += segment.frames;
					at = segment.offset + segment.frames;
				}
			}
			else if (frames > 0)
			{
				stand(transport.position, m_jumps.stopped(transport.position, true), frames);
				at = frames;
			}
			if (at < frames) // counts in, or playback ended in the block
				stand(at > 0 ? run(0).position + (run(0).playing ? m_end - run(0).start : 0) : transport.position,
					false, frames - at);
		}

		// Calls visit with the parts, in order, of the frames as long as the last block, of frames frames, that ended
		// delay frames before its end. Before the first block the transport stood where that one began.
		template <typename Visit> void before(uint32_t delay, uint32_t frames, Visit visit) const noexcept
		{
			if (frames == 0 || m_count == 0)
				return;
			const int64_t end = m_end - delay;
			const int64_t begin = end - frames;
			size_t back = 0; // the run in which the frames begin, counted from the newest
			while (back + 1 < m_count && run(back).start > begin)
				++back;
			int64_t at = begin;
			if (const Run& oldest = run(back); oldest.start > begin)
			{
				at = std::min(oldest.start, end);
				visit(Part{0, static_cast<uint32_t>(at - begin), oldest.position, false, false, {}});
			}
			for (; at < end; --back)
			{
				const Run& current = run(back);
				const int64_t until = back > 0 ? std::min(run(back - 1).start, end) : end;
				visit(Part{static_cast<uint32_t>(at - begin), static_cast<uint32_t>(until - at),
					current.position + (current.playing ? at - current.start : 0), current.playing,
					current.moved && at == current.start, current.stamp});
				at = until;
			}
		}

	private:
		// Lasts until the next one starts.
		struct Run
		{
			int64_t start = 0; // counted in the frames added
			int64_t position = 0;
			bool playing = false;
			bool moved = false;
			graph::TransportSegment stamp;
		};

		void stand(int64_t position, bool moved, uint32_t frames) noexcept
		{
			if (moved || m_count == 0 || run(0).playing || run(0).position != position)
				begin({m_end, position, false, moved, {}});
			m_end += frames;
		}

		void begin(const Run& next) noexcept
		{
			m_newest = (m_newest + 1) % m_runs.size();
			m_runs[m_newest] = next;
			m_count = std::min(m_count + 1, m_runs.size());
		}

		const Run& run(size_t back) const noexcept { return m_runs[(m_newest + m_runs.size() - back) % m_runs.size()]; }

		// ponytail: the last 256 jumps; what is older counts as standing where the oldest one kept began. Only a
		// cycle shorter than the latency / 256 gets there.
		std::array<Run, g_capacity> m_runs{};
		size_t m_newest = 0;
		size_t m_count = 0;
		int64_t m_end = 0; // the frames added so far
		TransportJumps m_jumps;
	};
}
