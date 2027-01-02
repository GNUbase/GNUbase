// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#ifdef __APPLE__
#include <cstdint>
#include <notify.h>
#include <string>
#include <utility>

namespace gnubase::platform
{
	// How GNUbase tells its plugin host processes on macOS whether every window it shows is minimized, as macOS tells
	// no other process (docs/features/plugin-editor-windows.md): the state, 0 or 1, of a notification that the system
	// keeps for it, so that a host process that starts later finds it too. It is also posted without a new state when a
	// window shows or goes, for the frames to follow. process is GNUbase's.
	inline std::string minimizedNotification(uint32_t process)
	{
		return "org.gnubase.minimized." + std::to_string(process);
	}

	// GNUbase's end, for the window system. The state goes with it and the last host process that listens.
	class MinimizedNotice
	{
	public:
		explicit MinimizedNotice(uint32_t process) : m_name(minimizedNotification(process))
		{
			if (notify_register_check(m_name.c_str(), &m_token) != NOTIFY_STATUS_OK)
				m_token = NOTIFY_TOKEN_INVALID;
		}
		~MinimizedNotice()
		{
			set(false);
			if (m_token != NOTIFY_TOKEN_INVALID)
				notify_cancel(m_token);
		}
		MinimizedNotice(const MinimizedNotice&) = delete;
		MinimizedNotice& operator=(const MinimizedNotice&) = delete;
		MinimizedNotice(MinimizedNotice&&) = delete;
		MinimizedNotice& operator=(MinimizedNotice&&) = delete;

		void set(bool minimized)
		{
			if (m_token == NOTIFY_TOKEN_INVALID)
				return;
			if (minimized != std::exchange(m_minimized, minimized))
				notify_set_state(m_token, minimized ? 1 : 0);
			notify_post(m_name.c_str());
		}

	private:
		std::string m_name;
		int m_token = NOTIFY_TOKEN_INVALID;
		bool m_minimized = false;
	};
}
#endif
