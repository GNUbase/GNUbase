// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/remote/editorframe.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

struct wl_display;
struct wl_surface;
struct xdg_surface;
struct xdg_toplevel;

// The frame windows of the plugin host process on Wayland and its connection to the compositor
// (docs/features/plugin-editor-windows.md). For the process's main thread only.
namespace gnubase::pluginhost::wayland
{
	// A hidden frame for an embedded editor, whose handle is its wl_surface. Null without a compositor that puts title
	// bars on windows: the frame has none of its own.
	std::unique_ptr<plugin::remote::EditorFrame> makeFrame(
		const std::string& title, plugin::remote::EditorFrameListener& listener);

	// Handles the compositor's events that wait. Never waits itself, and never destroys a frame.
	void pump();

	// To call after the plugins had their turn. A plugin with a connection waits for it to become readable and is the
	// one to read it: this reads what the plugins leave there for some turns, so that the frames get their events.
	void readUnread();

	// Closes the connection. The frames must be gone.
	void disconnect();

	// The process's connection, for the editors in the frames: a view can only go into a surface of its own
	// connection. The plugin reads it and handles the events of its default queue; the frames have a queue of their
	// own. Null without a compositor. Each call needs one of closeConnection, which leaves the connection open.
	wl_display* openConnection();
	bool closeConnection(wl_display* display);

	// What the editor in a frame may need of it for its own windows, such as menus.
	struct FrameObjects
	{
		wl_surface* surface = nullptr;
		xdg_surface* shellSurface = nullptr;
		xdg_toplevel* toplevel = nullptr;
		uint32_t width = 0;
		uint32_t height = 0;
	};
	// Those of the frame with the handle (EditorFrame::window); nothing if there is none.
	std::optional<FrameObjects> objectsOf(uint64_t window);
}
