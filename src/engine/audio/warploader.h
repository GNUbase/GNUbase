// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/processors/sampler.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace gnubase::engine
{
	// Stretches sampler samples for warped playback on a thread of its own (#1122), so that neither the command thread
	// nor an audio thread waits for it. The command thread requests a stretch and goes on; the sampler keeps playing
	// the sample before until the command thread publishes the stretched one. Offline renders wait for the stretches,
	// as they wait for samples to be read.
	class WarpLoader : public processors::WarpWorker
	{
	public:
		using Stretch = std::function<std::shared_ptr<const processors::Sample>(
			const processors::Sample& source, const processors::WarpStyle& style)>;

		// stretched runs on the loader's thread after each stretch; stretch stretches one, processors::stretchedSample
		// unless set.
		explicit WarpLoader(std::function<void()> stretched = {}, Stretch stretch = {});
		~WarpLoader() override;
		WarpLoader(const WarpLoader&) = delete;
		WarpLoader& operator=(const WarpLoader&) = delete;

		// Command thread: asks for source stretched in style and returns at once, unless it is asked for already.
		void request(std::shared_ptr<const processors::Sample> source, const processors::WarpStyle& style) override;
		// Command thread: the finished stretch of source in style, null until it is ready.
		std::shared_ptr<const processors::Sample> result(
			const processors::Sample* source, const processors::WarpStyle& style) const override;

		// Lets go of the stretches no one asks for any more; the one being stretched can't be stopped.
		void keepOnly(const std::set<std::pair<const processors::Sample*, processors::WarpStyle>>& wanted);

		// Waits until every request is stretched and announced, at most timeout; false if one isn't.
		bool waitUntilStretched(std::chrono::milliseconds timeout);

		// Stretches the requests from now on with stretch; for tests that hold one back.
		void setStretch(Stretch stretch);
		Stretch stretch() const;

	private:
		using Key = std::pair<const processors::Sample*, processors::WarpStyle>;
		struct Entry
		{
			std::weak_ptr<const processors::Sample> source;
			std::shared_ptr<const processors::Sample> result; // ready once done
			bool done = false;
		};

		void run();

		const std::function<void()> m_stretched;
		mutable std::mutex m_mutex;
		Stretch m_stretch;
		std::map<Key, Entry> m_entries;
		std::deque<Key> m_queue; // waiting; the first is being stretched while m_working
		bool m_working = false;
		bool m_announcing = false; // the callback runs for a stretch done, which has left the queue
		bool m_stopping = false;
		std::condition_variable m_wake; // a stretch asked for, or stop
		std::condition_variable m_done; // a stretch done
		std::thread m_thread;           // started by the first request
	};
}
