// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace gnubase::ui
{
	// Notices on a thread of its own that the display server closed its end of the connection, as when a Wayland
	// compositor or an X server crashes (#3408): the UI thread may wait in the graphics driver for that server just
	// then and never come back. Linux only.
	class DisplayWatch
	{
	public:
		// connection is the connection's socket, of which the watch keeps a duplicate, so that the connection may be
		// closed before the watch ends. lost runs once, on the watch's thread. Throws std::system_error if the process
		// has no file descriptors left.
		DisplayWatch(int connection, std::function<void()> lost);
		~DisplayWatch();
		DisplayWatch(const DisplayWatch&) = delete;
		DisplayWatch& operator=(const DisplayWatch&) = delete;
		DisplayWatch(DisplayWatch&&) = delete;
		DisplayWatch& operator=(DisplayWatch&&) = delete;

		// Whether the server closed the connection, as of now.
		bool lost() const;

		// Runs rescue on the watch's thread if the watch still exists this long after the connection was lost, or after
		// this call if it was lost before. An empty one does nothing.
		void setRescue(std::chrono::milliseconds grace, std::function<void()> rescue);

	private:
		void run(const std::function<void()>& lost);

		int m_connection = -1;
		int m_stop = -1; // an eventfd that ends the wait for the server
		std::mutex m_mutex;
		std::condition_variable m_changed;
		bool m_stopping = false;
		std::chrono::milliseconds m_grace{0};
		std::function<void()> m_rescue;
		std::thread m_thread;
	};
}
