// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/sampleloader.h"

#include "platform/log.h"

#include <algorithm>
#include <exception>
#include <utility>

namespace gnubase::engine
{
	SampleLoader::SampleLoader(std::function<void()> loaded, Read read)
		: m_loaded(std::move(loaded)), m_read(std::move(read))
	{
	}

	SampleLoader::Lease::Lease(SampleLoader& loader, std::set<std::string> paths)
		: m_loader(loader), m_paths(std::move(paths))
	{
		const std::scoped_lock lock(m_loader.m_mutex);
		for (const auto& path : m_paths)
			++m_loader.m_pinned[path];
	}

	SampleLoader::Lease::~Lease()
	{
		const std::scoped_lock lock(m_loader.m_mutex);
		for (const auto& path : m_paths)
			if (--m_loader.m_pinned.at(path) == 0)
				m_loader.m_pinned.erase(path);
	}

	SampleLoader::~SampleLoader()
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

	void SampleLoader::request(const std::string& path)
	{
		{
			const std::scoped_lock lock(m_mutex);
			if (m_samples.count(path) != 0 || std::find(m_queue.begin(), m_queue.end(), path) != m_queue.end())
				return;
			m_queue.push_back(path);
			if (!m_thread.joinable())
				m_thread = std::thread([this] { run(); });
		}
		m_wake.notify_all();
	}

	std::shared_ptr<const processors::Sample> SampleLoader::sample(const std::string& path) const
	{
		const std::scoped_lock lock(m_mutex);
		const auto found = m_samples.find(path);
		return found != m_samples.end() ? found->second : nullptr;
	}

	void SampleLoader::keepOnly(const std::set<std::string>& paths)
	{
		const std::scoped_lock lock(m_mutex);
		for (auto entry = m_samples.begin(); entry != m_samples.end();)
			entry = (paths.count(entry->first) == 0 && m_pinned.count(entry->first) == 0) ? m_samples.erase(entry)
																						  : std::next(entry);
		// The files waiting too, but the one being read, which can't be stopped.
		const auto unwanted = [this, &paths](const std::string& path)
		{ return paths.count(path) == 0 && m_pinned.count(path) == 0; };
		const auto first = m_queue.begin() + (m_reading ? 1 : 0);
		m_queue.erase(std::remove_if(first, m_queue.end(), unwanted), m_queue.end());
	}

	bool SampleLoader::waitUntilRead(std::chrono::milliseconds timeout)
	{
		std::unique_lock lock(m_mutex);
		return m_done.wait_for(lock, timeout, [this] { return m_queue.empty() && !m_announcing; });
	}

	bool SampleLoader::waitUntilRead(std::chrono::milliseconds timeout, const std::set<std::string>& paths)
	{
		std::unique_lock lock(m_mutex);
		return m_done.wait_for(lock, timeout,
			[this, &paths]
			{
				return !m_announcing &&
					std::none_of(m_queue.begin(), m_queue.end(),
						[&paths](const std::string& path) { return paths.count(path) != 0; });
			});
	}

	bool SampleLoader::waitUntilEnding(std::chrono::milliseconds timeout)
	{
		std::unique_lock lock(m_mutex);
		return m_done.wait_for(lock, timeout, [this] { return m_stopping; });
	}

	void SampleLoader::setRead(Read read)
	{
		const std::scoped_lock lock(m_mutex);
		m_read = std::move(read);
	}

	void SampleLoader::run()
	{
		std::unique_lock lock(m_mutex);
		while (true)
		{
			m_wake.wait(lock, [this] { return m_stopping || !m_queue.empty(); });
			if (m_stopping)
				return;
			// The file stays in the queue while it is read, so that it isn't asked for twice and waitUntilRead waits.
			const std::string path = m_queue.front();
			const Read read = m_read;
			m_reading = true;
			lock.unlock();
			std::shared_ptr<const processors::Sample> sample;
			try
			{
				sample = read(path);
			}
			catch (const std::exception& error)
			{
				// Plays nothing, as a missing file does; an exception must not end the thread and the program.
				logging::warning("Reading the sample {} failed: {}", path, error.what());
			}
			lock.lock();
			if (!sample)
			{
				auto failed = std::make_shared<processors::Sample>();
				failed->status = processors::SampleStatus::Unreadable;
				sample = std::move(failed);
			}
			m_samples[path] = std::move(sample);
			// It leaves the queue before the callback, so that a request made meanwhile, after keepOnly let go of the
			// sample, reads it again instead of being taken for this read.
			m_reading = false;
			m_queue.pop_front();
			m_announcing = true;
			lock.unlock();
			try
			{
				if (m_loaded)
					m_loaded();
			}
			catch (const std::exception& error)
			{
				// The samplers get the sample with the next update instead.
				logging::warning("Announcing the sample {} failed: {}", path, error.what());
			}
			lock.lock();
			m_announcing = false;
			m_done.notify_all();
		}
	}
}
