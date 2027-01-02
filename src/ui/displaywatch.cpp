// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/displaywatch.h"

#include <array>
#include <cerrno>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace gnubase::ui
{
	namespace
	{
		// The server closed its end. A TCP socket, as to an X server on another machine, tells it with POLLRDHUP only,
		// which poll must be asked for, unlike the others.
		constexpr short g_closed = POLLRDHUP | POLLHUP | POLLERR;
	}

	DisplayWatch::DisplayWatch(int connection, std::function<void()> lost)
		: m_connection(fcntl(connection, F_DUPFD_CLOEXEC, 0)), m_stop(eventfd(0, EFD_CLOEXEC))
	{
		if (m_connection < 0 || m_stop < 0)
		{
			const int error = errno;
			if (m_connection >= 0)
				close(m_connection);
			if (m_stop >= 0)
				close(m_stop);
			throw std::system_error(error, std::generic_category(), "Cannot watch the display server");
		}
		m_thread = std::thread([this, lost = std::move(lost)] { run(lost); });
	}

	DisplayWatch::~DisplayWatch()
	{
		{
			const std::scoped_lock lock(m_mutex);
			m_stopping = true;
		}
		m_changed.notify_all();
		eventfd_write(m_stop, 1);
		m_thread.join();
		close(m_stop);
		close(m_connection);
	}

	bool DisplayWatch::lost() const
	{
		pollfd connection{m_connection, POLLRDHUP, 0};
		return poll(&connection, 1, 0) > 0 && (connection.revents & g_closed) != 0;
	}

	void DisplayWatch::setRescue(std::chrono::milliseconds grace, std::function<void()> rescue)
	{
		{
			const std::scoped_lock lock(m_mutex);
			m_grace = grace;
			m_rescue = std::move(rescue);
		}
		m_changed.notify_all();
	}

	void DisplayWatch::run(const std::function<void()>& lost)
	{
		std::array<pollfd, 2> waits{{{m_connection, POLLRDHUP, 0}, {m_stop, POLLIN, 0}}};
		while (poll(waits.data(), waits.size(), -1) < 0)
			if (errno != EINTR)
				return;
		if (waits[1].revents != 0)
			return;
		lost();
		std::unique_lock lock(m_mutex);
		m_changed.wait(lock, [this] { return m_stopping || m_rescue; }); // the server may go while the app starts
		if (m_changed.wait_for(lock, m_grace, [this] { return m_stopping; }) || !m_rescue)
			return;
		const std::function<void()> rescue = m_rescue;
		lock.unlock();
		rescue();
	}
}
