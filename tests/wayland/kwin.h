// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/process.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

struct wl_display;

namespace gnubase::test
{
	// KDE's compositor on a virtual screen, for checks against a real desktop's drag-and-drop on machines that have it.
	// It has a folder of its own for its socket and settings, so a desktop session on the machine doesn't notice it.
	// The test plays the user's hand with KWin's protocol for made-up input; each call returns once KWin has done it.
	class Kwin
	{
	public:
		// Where windows whose title contains the text open, without a frame.
		struct Placed
		{
			std::string title;
			int x = 0;
			int y = 0;
		};

		// The program, or an empty path if it isn't installed.
		static std::filesystem::path program();

		// Starts it with one monitor of this size. The environment's XDG_RUNTIME_DIR and XDG_CONFIG_HOME must name
		// empty folders and KWIN_WAYLAND_NO_PERMISSION_CHECKS be 1, which lets any program make up input.
		// DBUS_SESSION_BUS_ADDRESS must name a bus that doesn't exist, as KWin would join the desktop session's bus
		// otherwise. Programs find KWin with g_socket as WAYLAND_DISPLAY. Throws std::runtime_error with KWin's
		// messages if it doesn't start.
		Kwin(int width, int height, const std::vector<Placed>& windows);
		~Kwin();
		Kwin(const Kwin&) = delete;
		Kwin& operator=(const Kwin&) = delete;
		Kwin(Kwin&&) = delete;
		Kwin& operator=(Kwin&&) = delete;

		static constexpr const char* g_socket = "gnubase-kwin";

		// Ends it, as a crash does. Nothing else may be called afterwards.
		void end() { m_process.kill(); }

		// Moves the mouse to a point of the screen.
		void move(double x, double y);
		// The left button.
		void press();
		void release();
		// Presses and releases Escape.
		void escape();

		// Returns once KWin has done all that a program asked for over its connection.
		static void settle(wl_display* connection);

	private:
		struct Input;
		platform::ChildProcess m_process;
		std::unique_ptr<Input> m_input;
	};
}
