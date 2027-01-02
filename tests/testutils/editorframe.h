// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <memory>

namespace gnubase::test
{
	// Where the plugin host processes that a test starts show their editors' frames: on Linux an X server of the test's
	// own (test::Xvfb, which skips the test where there is none), elsewhere the user's desktop, beside every monitor.
	// Make it before the engine.
	class FrameDesktop
	{
	public:
		FrameDesktop();
		~FrameDesktop();
		FrameDesktop(const FrameDesktop&) = delete;
		FrameDesktop& operator=(const FrameDesktop&) = delete;
		FrameDesktop(FrameDesktop&&) = delete;
		FrameDesktop& operator=(FrameDesktop&&) = delete;

		// Moves the one frame that a host process shows, as the user does. False where a test can't: on macOS.
		bool move(uint32_t process, int x, int y) const;
		// Presses the left mouse button in it, which is as good as a click. On Linux it must be on the screen.
		bool press(uint32_t process) const;

	private:
		struct Server;
		std::unique_ptr<Server> m_server;
	};
}
