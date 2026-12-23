// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>
#include <string>

namespace gnubase::test
{
	// A Wayland compositor without a screen for tests on Linux, on a thread of its own: enough of the protocol for
	// SDL's Wayland driver to open windows, move a mouse over them and drag from one to another. As on every
	// compositor, the windows don't learn where they are. The test plays the user's hand; each call returns once the
	// compositor sent what follows from it.
	class Compositor
	{
	public:
		// Listens on the socket in the folder that XDG_RUNTIME_DIR names; a program finds it there with the socket's
		// name as WAYLAND_DISPLAY. Throws std::runtime_error if it can't.
		Compositor();
		~Compositor();
		Compositor(const Compositor&) = delete;
		Compositor& operator=(const Compositor&) = delete;
		Compositor(Compositor&&) = delete;
		Compositor& operator=(Compositor&&) = delete;

		static constexpr const char* g_socket = "gnubase-test";

		// Moves the mouse to a point of the window with the title, in its coordinates. While the left button is held,
		// the window it went down in keeps the mouse, and the point is one of that window's, also outside it. A drag
		// takes the mouse from that window: the title says again which window it is over, an empty one that it is over
		// none.
		void move(const std::string& title, double x, double y);
		// The left button. A drag is dropped where the mouse is.
		void press();
		void release();

		// Whether a client's drag is on, and whether the window under it said that it takes it: until then the button
		// going up drops it nowhere.
		bool dragging();
		bool accepted();
		// Ignores the next drag a client asks for, as compositors do when the button went up before the request came.
		void ignoreNextDrag();

	private:
		struct State;
		std::unique_ptr<State> m_state;
	};
}
