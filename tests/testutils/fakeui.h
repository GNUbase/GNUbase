// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/renderer.h"
#include "ui/rmlui.h"
#include "ui/shell.h"
#include "ui/windowsystem.h"

#include <RmlUi/Core/RenderInterface.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <utility>
#include <vector>

// A window system and a renderer without an OS or a GPU, for testing the UI shell (ui/shell.h) with any monitors.
namespace gnubase::test
{
	// What window coordinates are: points, as on macOS and Wayland, where a window's pixel size is its size times the
	// scale of the monitor it is on (the one it overlaps most), or pixels, as on Windows and X11.
	enum class Coordinates : uint8_t
	{
		Points,
		Pixels,
	};

	// Monitors and windows in memory. A test gives each monitor its whole scale; displays() has its content scale,
	// which is 1 where coordinates are points, as SDL's. Like a real window system, changes made through the
	// WindowSystem interface or by the test queue the events the OS would send.
	class FakeWindowSystem final : public ui::WindowSystem
	{
	public:
		explicit FakeWindowSystem(std::vector<ui::Display> displays, Coordinates coordinates = Coordinates::Points);

		// Connects, disconnects or changes monitors; queues DisplaysChanged, and ScaleChanged and Resized for the
		// windows whose monitor scale changed.
		void setDisplays(std::vector<ui::Display> displays);

		// While later, setBounds only keeps the bounds asked for until applyBounds moves and sizes the windows, as a
		// window system that does so later does, such as SDL's on X11; meanwhile they keep their bounds.
		void setBoundsLater(bool later) { m_boundsLater = later; }
		void applyBounds();

		// How often the monitors were asked for (displays()).
		int displaysAsked() const { return m_displaysAsked; }

		// Moves a window as the user would by dragging it.
		void drag(ui::WindowId window, const ui::Rect& bounds);

		// Queues an event, e.g. CloseRequested or Quit.
		void push(const ui::WindowEvent& event);

		// Minimizes a window as the user would; the focus goes to the frontmost window that isn't minimized.
		void minimize(ui::WindowId window) override;
		void restore(ui::WindowId window) override { m_windows.at(window).minimized = false; }
		bool minimized(ui::WindowId window) const { return m_windows.at(window).minimized; }
		// Maximizing fills the usable area of the window's monitor; the normal bounds come back after.
		bool maximized(ui::WindowId window) const override { return m_windows.at(window).maximized; }
		void setMaximized(ui::WindowId window, bool maximized) override;

		// The window in front of all others, minimized or not, and the one with the keyboard focus; 0 for none. A
		// window opens in front of the others with the focus, unless it is hidden: then it is neither.
		ui::WindowId front() const { return m_stack.empty() ? 0 : m_stack.back(); }
		ui::WindowId focused() const { return m_focused; }
		// Takes the keyboard focus from the windows, as a window of another program in front does: none has it then.
		void loseFocus() { m_focused = 0; }

		// Whether one of the window's text fields has the focus, so the OS's text input would be on.
		bool textInputActive(ui::WindowId window) const override;

		// The file dialogs shown so far, by id, and answering one as the user would: choosing files, cancelling
		// (no files) or failing (an error).
		const std::map<uint64_t, ui::FileDialog>& fileDialogs() const { return m_dialogs; }
		void answerFileDialog(uint64_t id, std::vector<std::filesystem::path> files, std::string error = {});

		bool exists(ui::WindowId window) const { return m_windows.count(window) != 0; }
		size_t windowCount() const { return m_windows.size(); }
		Rml::Context* inputTarget(ui::WindowId window) const;
		ui::WindowSpec spec(ui::WindowId window) const { return m_windows.at(window).spec; }

		std::vector<ui::Display> displays() const override
		{
			++m_displaysAsked;
			std::vector<ui::Display> displays = m_displays;
			if (m_coordinates == Coordinates::Points)
				for (ui::Display& display : displays)
					display.scale = 1.0F;
			return displays;
		}
		ui::WindowId createWindow(const ui::WindowSpec& spec) override;
		void destroyWindow(ui::WindowId window) override;
		void setTitle(ui::WindowId window, const std::string& title) override
		{
			m_windows.at(window).spec.title = title;
		}
		ui::Rect bounds(ui::WindowId window) const override { return m_windows.at(window).bounds; }
		void setBounds(ui::WindowId window, const ui::Rect& bounds) override;
		bool windowPositionsKnown() const override { return m_windowPositionsKnown; }
		// Says whether the fake window system knows where its windows are, as native Wayland doesn't.
		void setWindowPositionsKnown(bool known) { m_windowPositionsKnown = known; }
		// Takes a drag if setDrags said so; tests push its events themselves.
		bool beginDrag(ui::WindowId window, const std::string& payload) override
		{
			if (m_drags)
				m_begunDrags.emplace_back(window, payload);
			return m_drags;
		}
		void setDrags(bool drags) { m_drags = drags; }
		const std::vector<std::pair<ui::WindowId, std::string>>& begunDrags() const { return m_begunDrags; }
		void raise(ui::WindowId window) override;
		bool covered(ui::WindowId window, const ui::Rect& area) const override;
		// The layer of the plugin editors' frames is the real window system's, which Windows tells: the fake has none.
		ui::FrameLayerState frameLayer(ui::WindowId /*window*/) const override { return {}; }
		ui::Size pixelSize(ui::WindowId window) const override;
		float scale(ui::WindowId window) const override { return m_windows.at(window).scale; }
		void setInputTarget(ui::WindowId window, Rml::Context* context) override;
		Rml::TextInputHandler* textInputHandler(ui::WindowId window) override;
		std::string clipboardText() const override { return m_clipboard; }
		void setClipboardText(const std::string& text) override { m_clipboard = text; }
		void setCursor(const ui::Cursor& cursor) override { m_cursor = cursor; }
		void showFileDialog(uint64_t id, const ui::FileDialog& dialog) override { m_dialogs[id] = dialog; }
		void setMenuBarShown(ui::WindowId /*window*/, bool /*shown*/) override {}
		bool hasSystemMenuBar() const override { return false; }
		void setSystemMenuBar(const ui::SystemMenuBar& /*menuBar*/) override {}
		ui::WindowId focusedWindow() const override { return m_focused; }
		std::string keyLabel(Rml::Input::KeyIdentifier /*position*/) const override { return {}; }
		void onWaiting(std::function<void()> handler) override { m_waiting = std::move(handler); }
		// Has the next nextEvent run loop before it looks for an event, as an event loop of the OS's own inside it,
		// e.g. while a menu of the macOS menu bar is open. loop calls frame, onWaiting's handler, as the OS's timer
		// would.
		void loopInside(std::function<void(const std::function<void()>& frame)> loop) { m_loop = std::move(loop); }
		std::optional<ui::WindowEvent> nextEvent(std::optional<std::chrono::milliseconds> timeout) override;
		void wake() override;

		// How often another thread woke the window system.
		int wakes() const { return m_wakes; }

		// The mouse pointer shown now.
		const ui::Cursor& cursor() const { return m_cursor; }

	private:
		// Remembers which of the window's text fields has the focus.
		struct TextInput final : Rml::TextInputHandler
		{
			void OnActivate(Rml::TextInputContext* input) override { active = input; }
			void OnDeactivate(Rml::TextInputContext* input) override;
			void OnDestroy(Rml::TextInputContext* input) override { OnDeactivate(input); }

			Rml::TextInputContext* active = nullptr;
		};

		struct FakeWindow
		{
			ui::WindowSpec spec;
			ui::Rect bounds;
			float scale = 1.0F; // of the monitor it was last on
			bool minimized = false;
			bool maximized = false;
			ui::Rect normal; // the bounds before it was maximized
			Rml::Context* input = nullptr;
			std::unique_ptr<TextInput> textInput = std::make_unique<TextInput>();
		};

		// Gives the focus to the frontmost window that isn't minimized, or none.
		void focusFrontmost();
		// Moves the window and queues Moved, and ScaleChanged and Resized if they changed.
		void move(ui::WindowId window, const ui::Rect& bounds);

		std::vector<ui::Display> m_displays;
		Coordinates m_coordinates;
		std::map<ui::WindowId, FakeWindow> m_windows;
		std::vector<ui::WindowId> m_stack; // from back to front
		ui::WindowId m_focused = 0;
		std::deque<ui::WindowEvent> m_events;
		ui::WindowId m_nextId = 1;
		std::string m_clipboard;
		ui::Cursor m_cursor;
		std::map<uint64_t, ui::FileDialog> m_dialogs;
		std::atomic<int> m_wakes{0};
		std::atomic<int> m_pendingWakes{0};
		bool m_boundsLater = false;
		bool m_windowPositionsKnown = true;
		bool m_drags = false;
		std::vector<std::pair<ui::WindowId, std::string>> m_begunDrags;
		std::map<ui::WindowId, ui::Rect> m_laterBounds; // asked for while m_boundsLater
		mutable int m_displaysAsked = 0;
		std::function<void()> m_waiting;
		std::function<void(const std::function<void()>&)> m_loop;
	};

	// Draws nothing; counts what it was asked to do. Captures are blank images at the window's pixel size.
	class NullRenderer final : public ui::Renderer, private Rml::RenderInterface
	{
	public:
		explicit NullRenderer(const ui::WindowSystem& windows) : m_windows(windows) {}

		void attach(ui::WindowId window) override { ++m_attached[window]; }
		void detach(ui::WindowId window) override { m_attached.erase(window); }
		Rml::RenderInterface& renderInterface() override { return *this; }
		bool present(ui::WindowId window, Rml::Context& context) override;
		std::optional<ui::Image> capture(ui::WindowId window, Rml::Context& context) override;

		bool attached(ui::WindowId window) const { return m_attached.count(window) != 0; }
		int presents(ui::WindowId window) const;
		// The textures RmlUi generated so far, such as fonts' glyphs and rasterized SVG graphics, in order, with
		// their premultiplied RGBA pixels.
		const std::vector<ui::Image>& generatedTextures() const { return m_textures; }
		// How many textures RmlUi released.
		size_t releasedTextures() const { return m_released; }
		// The vertices of every geometry RmlUi compiled so far, in order.
		const std::vector<std::vector<Rml::Vertex>>& compiledGeometry() const { return m_geometry; }

	private:
		Rml::CompiledGeometryHandle CompileGeometry(
			Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices) override;
		void RenderGeometry(Rml::CompiledGeometryHandle /*geometry*/, Rml::Vector2f /*translation*/,
			Rml::TextureHandle /*texture*/) override
		{
		}
		void ReleaseGeometry(Rml::CompiledGeometryHandle /*geometry*/) override {}
		Rml::TextureHandle LoadTexture(Rml::Vector2i& /*dimensions*/, const Rml::String& /*source*/) override
		{
			return 0;
		}
		Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i dimensions) override;
		void ReleaseTexture(Rml::TextureHandle /*texture*/) override { ++m_released; }
		void EnableScissorRegion(bool /*enable*/) override {}
		void SetScissorRegion(Rml::Rectanglei /*region*/) override {}

		const ui::WindowSystem& m_windows;
		std::map<ui::WindowId, int> m_attached;
		std::map<ui::WindowId, int> m_presents;
		Rml::CompiledGeometryHandle m_nextGeometry = 1;
		std::vector<ui::Image> m_textures;
		size_t m_released = 0;
		std::vector<std::vector<Rml::Vertex>> m_geometry;
	};

	// The fake window system, the null renderer, RmlUi and the shell, made and destroyed in the app's order.
	struct FakeUi
	{
		explicit FakeUi(std::vector<ui::Display> displays, Coordinates coordinates = Coordinates::Points)
			: windows(std::move(displays), coordinates), renderer(windows)
		{
		}

		FakeWindowSystem windows;
		NullRenderer renderer;
		ui::RmlUi rmlui{windows};
		ui::Shell shell{windows, renderer};
	};
}
