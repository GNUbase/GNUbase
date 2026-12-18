// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/warploader.h"

#include "platform/log.h"

#include <algorithm>
#include <exception>
#include <utility>

namespace gnubase::engine
{
	WarpLoader::WarpLoader(std::function<void()> stretched, Stretch stretch)
		: m_stretched(std::move(stretched)), m_stretch(stretch ? std::move(stretch) : processors::stretchedSample)
	{
	}

	WarpLoader::~WarpLoader()
	{
		{
			const std::scoped_lock lock(m_mutex);
			m_stopping = true;
		}
		m_wake.notify_all();
		m_done.notify_all();
		if (m_thread.joinable())
			m_thread.join();
	}

	void WarpLoader::request(std::shared_ptr<const processors::Sample> source, const processors::WarpStyle& style)
	{
		const Key key{source.get(), style};
		{
			const std::scoped_lock lock(m_mutex);
			if (const auto found = m_entries.find(key); found != m_entries.end())
			{
				if (auto existing = found->second.source.lock(); existing == source)
					return;
				m_entries.erase(found);
			}
			m_entries[key] = Entry{source, {}, false};
			m_queue.push_back(key);
			if (!m_thread.joinable())
				m_thread = std::thread([this] { run(); });
		}
		m_wake.notify_all();
	}

	std::shared_ptr<const processors::Sample> WarpLoader::result(
		const processors::Sample* source, const processors::WarpStyle& style) const
	{
		const std::scoped_lock lock(m_mutex);
		const auto found = m_entries.find({source, style});
		if (found == m_entries.end() || !found->second.done)
			return nullptr;
		if (auto held = found->second.source.lock(); !held || held.get() != source)
			return nullptr;
		return found->second.result;
	}

	void WarpLoader::keepOnly(const std::set<std::pair<const processors::Sample*, processors::WarpStyle>>& wanted)
	{
		const std::scoped_lock lock(m_mutex);
		for (auto entry = m_entries.begin(); entry != m_entries.end();)
			entry = wanted.count(entry->first) == 0 ? m_entries.erase(entry) : std::next(entry);
		// The stretches waiting too, but the one being stretched, which can't be stopped.
		const auto first = m_queue.begin() + (m_working ? 1 : 0);
		m_queue.erase(
			std::remove_if(first, m_queue.end(), [&wanted](const Key& key) { return wanted.count(key) == 0; }),
			m_queue.end());
	}

	bool WarpLoader::waitUntilStretched(std::chrono::milliseconds timeout)
	{
		std::unique_lock lock(m_mutex);
		return m_done.wait_for(lock, timeout, [this] { return m_queue.empty() && !m_announcing; });
	}

	void WarpLoader::setStretch(Stretch stretch)
	{
		const std::scoped_lock lock(m_mutex);
		m_stretch = stretch ? std::move(stretch) : processors::stretchedSample;
	}

	WarpLoader::Stretch WarpLoader::stretch() const
	{
		const std::scoped_lock lock(m_mutex);
		return m_stretch;
	}

	void WarpLoader::run()
	{
		std::unique_lock lock(m_mutex);
		while (true)
		{
			m_wake.wait(lock, [this] { return m_stopping || !m_queue.empty(); });
			if (m_stopping)
				return;
			const Key key = m_queue.front();
			std::shared_ptr<const processors::Sample> source;
			const auto found = m_entries.find(key);
			if (found != m_entries.end())
				source = found->second.source.lock();
			if (source == nullptr)
			{
				m_queue.pop_front();
				continue;
			}
			const Stretch stretch = m_stretch;
			m_working = true;
			lock.unlock();
			std::shared_ptr<const processors::Sample> result;
			try
			{
				result = stretch(*source, key.second);
			}
			catch (const std::exception& error)
			{
				// A sample that the stretcher can't take plays as it is, rather than failing the command that asked.
				logging::warning("Time-stretching a sampler's sample failed: {}", error.what());
				result = std::move(source);
			}
			lock.lock();
			if (const auto entry = m_entries.find(key); entry != m_entries.end())
			{
				entry->second.result = std::move(result);
				entry->second.done = true;
			}
			m_working = false;
			m_queue.pop_front();
			m_announcing = true;
			lock.unlock();
			try
			{
				if (m_stretched)
					m_stretched();
			}
			catch (const std::exception& error)
			{
				// The sampler gets the stretched sample with the next update instead.
				logging::warning("Announcing a stretched sample failed: {}", error.what());
			}
			lock.lock();
			m_announcing = false;
			m_done.notify_all();
		}
	}
}
