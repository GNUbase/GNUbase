// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/extensions.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace gnubase::plugin::remote
{
	// What the user does with an editor's frame window. Called on the host process's main thread.
	class EditorFrameListener
	{
	public:
		EditorFrameListener() = default;
		EditorFrameListener(const EditorFrameListener&) = delete;
		EditorFrameListener& operator=(const EditorFrameListener&) = delete;

		// The size the editor takes that is nearest to this one: the frame offers it while the user drags its border.
		virtual void frameAdjustSize(uint32_t& width, uint32_t& height) = 0;
		// The user resized the frame's content.
		virtual void frameResized(uint32_t width, uint32_t height) = 0;
		// The user closed the frame, which stays until its owner destroys it.
		virtual void frameClosed() = 0;

	protected:
		~EditorFrameListener() = default;
	};

	// The top-level window of the plugin host process that holds an embedded editor's view (docs/plugin-api.md,
	// "Editors across processes"). The host process makes them (pluginhost/editorframes.h); a PluginStub owns the one
	// of its plugin's editor. Sizes are the content's, without the title bar and the borders. Main thread only.
	class EditorFrame
	{
	public:
		EditorFrame() = default;
		virtual ~EditorFrame() = default;
		EditorFrame(const EditorFrame&) = delete;
		EditorFrame& operator=(const EditorFrame&) = delete;

		// The parent for the editor's view.
		virtual WindowHandle window() const = 0;
		// Tells the listener nothing: only the user's changes are reported.
		virtual void setSize(uint32_t width, uint32_t height) = 0;
		// Whether the user can drag its border.
		virtual void setResizable(bool resizable) = 0;
		virtual void show() = 0;
		virtual void hide() = 0;
		// What its content shows, also where no monitor shows it: the editor paints it now. False while it is hidden
		// or if the system can't.
		virtual bool capture(EditorImage& image) = 0;
		// Puts it over an area of the desktop, without a title bar or borders, or with null makes it a window of its
		// own again; it stays hidden or shown. width and height become the content's size. False if the system can't:
		// only Windows' frames do so far.
		virtual bool dock(const EditorArea* /*area*/, uint32_t& /*width*/, uint32_t& /*height*/) { return false; }
	};

	// Makes a hidden frame with a title for an editor of a window API; null if the host has none for it.
	using EditorFrameFactory = std::function<std::unique_ptr<EditorFrame>(
		WindowApi api, const std::string& title, EditorFrameListener& listener)>;
}
