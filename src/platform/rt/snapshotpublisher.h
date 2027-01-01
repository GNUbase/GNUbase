// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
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
			const T* inUse = m_inUse.load();
			m_retired.erase(std::remove_if(m_retired.begin(), m_retired.end(),
								[inUse](const std::unique_ptr<const T>& retired) { return retired.get() != inUse; }),
				m_retired.end());
		}

		// Writer: how many old snapshots are not freed yet, since the reader used one at the last collect.
		size_t retired() const { return m_retired.size(); }

		// Writer: the newest snapshot.
		const T& latest() const { return *m_current; }

		// Writer: the snapshot the reader uses now, or none, which stays valid until the writer's next publish or
		// collect. Any snapshot the reader takes after this call is the newest one or a newer one. None either when
		// the reader marked one that is freed already, which it never touches, as it moves on to the newest.
		const T* used() const
		{
			const T* inUse = m_inUse.load();
			if (inUse == m_current.get())
				return inUse;
			const bool kept = std::any_of(m_retired.begin(), m_retired.end(),
				[inUse](const std::unique_ptr<const T>& retired) { return retired.get() == inUse; });
			return kept ? inUse : nullptr;
		}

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

		// Reader: the snapshot it acquired last and hasn't released, or none. Real-time safe.
		const T* held() const { return m_inUse.load(); }

		// Reader: whether acquire would give another snapshot than held. Real-time safe.
		bool stale() const { return m_latest.load() != m_inUse.load(); }

		// Reader: no longer uses its snapshot, so the writer may free it. Real-time safe.
		void release() { m_inUse.store(nullptr); }

	private:
		// Writer only.
		std::unique_ptr<const T> m_current;
		std::vector<std::unique_ptr<const T>> m_retired;

		std::atomic<const T*> m_latest;
		std::atomic<const T*> m_inUse{nullptr};
	};

	// The generations a block may still run with, as the writer of a GenerationPublisher knows them: that of the block
	// in flight, or of the newest graph if none is, and that of the newest graph. Every block has one of them or a
	// later one.
	struct BlockGenerations
	{
		uint64_t inFlight = 0;
		uint64_t newest = 0;
	};

	// Hands the reader snapshots with a member generation, the first of the reader's generations they are for: a reader
	// of a generation gets the newest snapshot that isn't for a later one, however many were published since. So the
	// writer keeps, beside the newest, the ones the blocks in BlockGenerations get, in a node that the reader takes as
	// a SnapshotPublisher's snapshot.
	template <typename T> class GenerationPublisher
	{
	public:
		explicit GenerationPublisher(std::unique_ptr<const T> initial) : m_nodes(first(std::move(initial))) {}

		// Writer: makes snapshot the newest one. It frees old ones that no block in blocks or later gets.
		void publish(std::unique_ptr<const T> snapshot, BlockGenerations blocks)
		{
			const Node& old = m_nodes.latest();
			auto node = std::make_unique<Node>();
			node->snapshots = {std::move(snapshot), pick(old, blocks.newest), pick(old, blocks.inFlight)};
			m_nodes.publish(std::move(node));
		}

		// Writer: the newest snapshot.
		const T& latest() const { return *m_nodes.latest().snapshots.front(); }

		// Writer: the snapshots beside the new one that the reader may still get after a publish with blocks.
		std::array<const T*, 2> kept(BlockGenerations blocks) const
		{
			const Node& node = m_nodes.latest();
			return {pick(node, blocks.newest).get(), pick(node, blocks.inFlight).get()};
		}

		// Writer: the snapshot the reader uses now, or none, which stays valid until the writer's next publish. None
		// also while the reader moves on to one of those a newer publish kept.
		const T* used() const
		{
			const T* used = m_used.load();
			for (const Node* node : {&m_nodes.latest(), m_nodes.used()})
				if (node != nullptr)
					for (const std::shared_ptr<const T>& snapshot : node->snapshots)
						if (snapshot.get() == used)
							return used;
			return nullptr;
		}

		// Reader: the newest snapshot for its generation or an earlier one. It stays valid until the next acquire.
		// Real-time safe.
		const T& acquire(uint64_t generation)
		{
			const T* snapshot = pick(m_nodes.acquire(), generation).get();
			m_used.store(snapshot);
			return *snapshot;
		}

		// Reader: the snapshot it has, or the newest one if it has none. Real-time safe.
		const T& held()
		{
			const T* used = m_used.load();
			return used != nullptr ? *used : acquire(std::numeric_limits<uint64_t>::max());
		}

	private:
		// Only the writer copies and frees the pointers.
		struct Node
		{
			std::array<std::shared_ptr<const T>, 3> snapshots; // newest first
		};

		static std::unique_ptr<const Node> first(const std::shared_ptr<const T>& initial)
		{
			auto node = std::make_unique<Node>();
			node->snapshots = {initial, initial, initial};
			return node;
		}

		static const std::shared_ptr<const T>& pick(const Node& node, uint64_t generation) noexcept
		{
			for (const std::shared_ptr<const T>& snapshot : node.snapshots)
				if (snapshot->generation <= generation)
					return snapshot;
			return node.snapshots.back();
		}

		SnapshotPublisher<Node> m_nodes;
		std::atomic<const T*> m_used{nullptr};
	};
}
