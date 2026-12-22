// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace gnubase::rt
{
	// Hands immutable snapshots from one writer thread to one reader thread, e.g. render snapshots from the engine's
	// command thread to the audio thread. Publishing is an atomic pointer swap. The reader never waits, allocates or
	// frees; the writer frees an old snapshot once the reader has moved on to a newer one.
	//
	// The reader marks the snapshot it uses, then checks that it is still the newest; the writer frees only snapshots
	// that are no longer the newest and not marked. All accesses are sequentially consistent, so if the writer sees no
	// mark on a snapshot it retired, the reader's check sees the newer one and the reader never touches the old one.
	template <typename T> class SnapshotPublisher
	{
	public:
		explicit SnapshotPublisher(std::unique_ptr<const T> initial)
			: m_current(std::move(initial)), m_latest(m_current.get())
		{
		}

		// The reader must be done with its snapshot.
		~SnapshotPublisher() = default;

		SnapshotPublisher(const SnapshotPublisher&) = delete;
		SnapshotPublisher& operator=(const SnapshotPublisher&) = delete;

		// Writer: makes snapshot the newest one and frees old ones the reader no longer uses.
		void publish(std::unique_ptr<const T> snapshot)
		{
			m_latest.store(snapshot.get());
			m_retired.push_back(std::move(m_current));
			m_current = std::move(snapshot);
			collect();
		}

		// Writer: frees old snapshots the reader no longer uses. publish does this too.
		void collect()
		{
			// In the order the reader marks them in: a snapshot it moves from taking to using stays marked.
			const T* taking = m_taking.load();
			const T* inUse = m_inUse.load();
			m_retired.erase(std::remove_if(m_retired.begin(), m_retired.end(),
								[taking, inUse](const std::unique_ptr<const T>& retired)
								{ return retired.get() != taking && retired.get() != inUse; }),
				m_retired.end());
		}

		// Writer: how many old snapshots are not freed yet, since the reader used one at the last collect.
		size_t retired() const { return m_retired.size(); }

		// Writer: the newest snapshot.
		const T& latest() const { return *m_current; }

		// Writer: the snapshot the reader uses now, or none, which stays valid until the writer's next publish or
		// collect. Any snapshot the reader takes after this call is the newest one or a newer one. None either when
		// the reader marked one that is freed already, which it never touches, as it moves on to the newest.
		const T* used() const { return alive(m_inUse.load()); }

		// Writer: the snapshot the reader looks at in acquire(generation) and may take, or none. Read it before used.
		const T* taking() const { return alive(m_taking.load()); }

		// Reader: the newest snapshot. It stays valid until the next acquire or release. Real-time safe.
		const T& acquire()
		{
			const T* snapshot = m_latest.load();
			for (;;)
			{
				m_inUse.store(snapshot);
				const T* newest = m_latest.load();
				if (newest == snapshot)
					return *snapshot;
				snapshot = newest;
			}
		}

		// Reader, for snapshots with a member generation, the first of the reader's generations they are for: as
		// acquire, but while the newest one is for a later generation than the reader's, the reader keeps the one it
		// has, if it has one. Real-time safe.
		const T& acquire(uint64_t generation)
		{
			const T* snapshot = m_latest.load();
			for (;;)
			{
				m_taking.store(snapshot);
				const T* newest = m_latest.load();
				if (newest == snapshot)
					break;
				snapshot = newest;
			}
			const T* had = m_inUse.load();
			if (had != nullptr && snapshot->generation > generation)
				snapshot = had;
			else
				m_inUse.store(snapshot);
			m_taking.store(nullptr);
			return *snapshot;
		}

		// Reader: the snapshot it has, or the newest one if it has none. Real-time safe.
		const T& held()
		{
			const T* had = m_inUse.load();
			return had != nullptr ? *had : acquire();
		}

		// Reader: no longer uses its snapshot, so the writer may free it. Real-time safe.
		void release() { m_inUse.store(nullptr); }

	private:
		// Writer: snapshot if it isn't freed, else none.
		const T* alive(const T* snapshot) const
		{
			if (snapshot == m_current.get())
				return snapshot;
			const bool kept = std::any_of(m_retired.begin(), m_retired.end(),
				[snapshot](const std::unique_ptr<const T>& retired) { return retired.get() == snapshot; });
			return kept ? snapshot : nullptr;
		}

		// Writer only.
		std::unique_ptr<const T> m_current;
		std::vector<std::unique_ptr<const T>> m_retired;

		std::atomic<const T*> m_latest;
		std::atomic<const T*> m_inUse{nullptr};
		std::atomic<const T*> m_taking{nullptr};
	};
}
