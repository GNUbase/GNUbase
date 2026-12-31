// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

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
		// name as WAYLAND_DISPLAY. Throws std::runtime_error if it can't. titleBars: whether it puts title bars on
		// windows, which not every compositor does.
		explicit Compositor(bool titleBars = true);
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

		// What a window with the title shows, as its client asked for it.
		struct Shown
		{
			int width = 0;
			int height = 0;
			std::string parent;                     // the title of the window it stays in front of
			bool titleBar = false;                  // it asked for one
			std::pair<int, int> least, most;        // the sizes the user can give it; 0: any
			std::vector<std::pair<int, int>> views; // the sizes of the subsurfaces that show in it
			int frames = 0; // how often a subsurface that asked for it was told to draw its next frame
		};
		// Nothing while no window with the title shows.
		std::optional<Shown> shown(const std::string& title);
		// The user drags the window's border, or closes it.
		void resize(const std::string& title, int width, int height);
		// The user maximizes the window or puts it on the left half of the screen, which has the size, or takes that
		// back: the window gets its old size or, with 0, one of its own choice.
		void maximize(const std::string& title, int width, int height);
		void tile(const std::string& title, int width, int height);
		void restore(const std::string& title, int width, int height);
		void close(const std::string& title);
		// Ends the connections of all clients, as it does with one that breaks the protocol.
		void dropClients();
		// Exports a window that no client has, and returns its handle.
		std::string exportWindow(const std::string& title);

	private:
		struct State;
		std::unique_ptr<State> m_state;
	};
}
