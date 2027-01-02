// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/shell.h"

#include "platform/log.h"
#include "ui/rmlui.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		// RmlUi's delay in seconds as a duration; empty if it's infinite, i.e. no update is needed.
		std::optional<Clock::duration> durationOf(double seconds)
		{
			constexpr double longest = 24.0 * 60.0 * 60.0; // a day; longer delays are as good as none
			if (!(seconds <= longest))
				return std::nullopt;
			return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(std::max(seconds, 0.0)));
		}

		double milliseconds(Clock::time_point from, Clock::time_point to)
		{
			return std::chrono::duration<double, std::milli>(to - from).count();
		}

		// The size of a window opened without bounds, in desktop coordinates: size, in dp, on the primary monitor at
		// the UI scale, or without one 80 % of that monitor's usable area.
		Size openingSize(Size size, const std::vector<Display>& displays, float uiScale)
		{
			if (size.width > 0 && size.height > 0)
			{
				const float scale = displays.empty() ? uiScale : displays.front().scale * uiScale;
				return {static_cast<int>(std::lround(static_cast<float>(size.width) * scale)),
					static_cast<int>(std::lround(static_cast<float>(size.height) * scale))};
			}
			if (displays.empty())
				return {1280, 800};
			const Rect& area = displays.front().usable;
			return {area.width * 4 / 5, area.height * 4 / 5};
		}
	}

	void dropFiles(Window& window, Point at, const std::vector<std::filesystem::path>& files)
	{
		// The element under the pixel's centre, as RmlUi's hit test of the mouse takes it.
		Rml::Element* target =
			window.context().GetElementAtPoint({static_cast<float>(at.x) + 0.5F, static_cast<float>(at.y) + 0.5F});
		if (target == nullptr || files.empty())
			return; // no document there
		std::string list;
		for (const std::filesystem::path& file : files)
		{
			if (!list.empty())
				list += '\n';
			list += file.u8string();
		}
		target->DispatchEvent(g_fileDropEvent,
			{{"files", Rml::Variant(list)}, {"count", Rml::Variant(static_cast<int>(files.size()))},
				{"mouse_x", Rml::Variant(at.x)}, {"mouse_y", Rml::Variant(at.y)}});
		window.requestRender();
	}

	Shell::Shell(WindowSystem& windows, Renderer& renderer) : m_windows(windows), m_renderer(renderer)
	{
		m_windows.onWaiting([this] { frame(); });
	}

	Shell::~Shell()
	{
		m_windows.onWaiting({});
		m_displayLost = false; // no window outlives the shell
		quit();
	}

	Window& Shell::open(const WindowSpec& spec)
	{
		const std::vector<Display> displays = m_windows.displays();
		WindowSpec placed = spec;
		if (spec.bounds)
		{
			placed.bounds = spec.place ? place(*spec.bounds, displays) : *spec.bounds;
		}
		else
		{
			const Size size = openingSize(spec.size, displays, m_uiScale);
			placed.bounds = displays.empty() ? Rect{0, 0, size.width, size.height} : centred(size, displays.front());
		}

		auto window = std::make_unique<Window>();
		window->m_main = m_open.empty();
		window->m_utility = spec.utility;
		window->m_ownTitle = spec.title;
		window->m_title = m_composeTitle ? m_composeTitle(spec.title, window->m_main) : spec.title;
		placed.title = window->m_title;
		window->m_id = m_windows.createWindow(placed);
		window->m_contextName = "window-" + std::to_string(window->m_id);
		try
		{
			m_renderer.attach(window->m_id);
			window->m_pixelSize = m_windows.pixelSize(window->m_id);
			window->m_context =
				Rml::CreateContext(window->m_contextName, {window->m_pixelSize.width, window->m_pixelSize.height},
					&m_renderer.renderInterface(), m_windows.textInputHandler(window->m_id));
			if (window->m_context == nullptr)
				throw std::runtime_error("RmlUi cannot create a context for the window");
		}
		catch (...)
		{
			m_renderer.detach(window->m_id);
			m_windows.destroyWindow(window->m_id);
			throw;
		}
		window->m_dpRatio = m_windows.scale(window->m_id) * m_uiScale;
		window->m_context->SetDensityIndependentPixelRatio(window->m_dpRatio);
		if (!m_theme.empty())
			window->m_context->ActivateTheme(m_theme, true);
		m_windows.setInputTarget(window->m_id, window->m_context);
		m_running = true;

		Window& opened = *window;
		m_open.emplace(opened.m_id, std::move(window));
		focus(opened.m_id);
		logging::info("Window {} opened: {}x{} pixels, dp ratio {}", opened.m_id, opened.m_pixelSize.width,
			opened.m_pixelSize.height, opened.m_dpRatio);
		return opened;
	}

	void Shell::setTitles(std::function<std::string(const std::string& own, bool main)> compose)
	{
		m_composeTitle = std::move(compose);
		for (auto& [id, window] : m_open)
		{
			std::string title =
				m_composeTitle ? m_composeTitle(window->m_ownTitle, window->m_main) : window->m_ownTitle;
			if (title == window->m_title)
				continue;
			window->m_title = std::move(title);
			m_windows.setTitle(id, window->m_title);
		}
	}

	void Shell::close(WindowId id)
	{
		const auto it = m_open.find(id);
		if (it == m_open.end())
			return;
		if (m_drag && m_drag->source == id)
			m_drag.reset();
		m_windows.setInputTarget(id, nullptr);
		Rml::RemoveContext(it->second->m_contextName);
		m_renderer.detach(id);
		m_windows.destroyWindow(id);
		m_open.erase(it);
		m_focusOrder.erase(std::remove(m_focusOrder.begin(), m_focusOrder.end(), id), m_focusOrder.end());
		logging::info("Window {} closed", id);
	}

	Window* Shell::find(WindowId id)
	{
		const auto it = m_open.find(id);
		return it == m_open.end() ? nullptr : it->second.get();
	}

	std::optional<Rml::Vector2f> Shell::windowPoint(WindowId from, WindowId to, float x, float y) const
	{
		if (!m_windows.windowPositionsKnown())
		{
			if (!m_drag || m_drag->source != from || m_drag->target != to)
				return std::nullopt;
			return Rml::Vector2f(static_cast<float>(m_drag->dropped.x), static_cast<float>(m_drag->dropped.y));
		}
		const auto source = m_open.find(from);
		const auto target = m_open.find(to);
		if (source == m_open.end() || target == m_open.end())
			return std::nullopt;
		const Rect fromRect = m_windows.bounds(from);
		const Rect toRect = m_windows.bounds(to);
		const Size fromPixels = source->second->pixelSize();
		const Size toPixels = target->second->pixelSize();
		if (fromPixels.width <= 0 || fromPixels.height <= 0 || toPixels.width <= 0 || toPixels.height <= 0 ||
			fromRect.width <= 0 || fromRect.height <= 0 || toRect.width <= 0 || toRect.height <= 0)
			return std::nullopt;
		const double screenX = fromRect.x + (static_cast<double>(x) * fromRect.width / fromPixels.width);
		const double screenY = fromRect.y + (static_cast<double>(y) * fromRect.height / fromPixels.height);
		return Rml::Vector2f(static_cast<float>((screenX - toRect.x) * toPixels.width / toRect.width),
			static_cast<float>((screenY - toRect.y) * toPixels.height / toRect.height));
	}

	std::optional<std::pair<WindowId, Point>> Shell::dropTarget(WindowId source, float x, float y) const
	{
		const auto inside = [this](WindowId id, Point at)
		{
			const auto found = m_open.find(id);
			if (found == m_open.end())
				return false;
			const Size size = found->second->pixelSize();
			return at.x >= 0 && at.y >= 0 && at.x < size.width && at.y < size.height;
		};
		if (!m_windows.windowPositionsKnown())
		{
			if (m_drag && m_drag->source == source)
			{
				if (m_drag->target == 0 || !inside(m_drag->target, m_drag->dropped))
					return std::nullopt;
				return std::make_pair(m_drag->target, m_drag->dropped);
			}
			const Point at{static_cast<int>(std::floor(x)), static_cast<int>(std::floor(y))};
			if (!inside(source, at))
				return std::nullopt;
			return std::make_pair(source, at);
		}
		std::optional<Rect> dropArea;
		const auto sourceWindow = m_open.find(source);
		if (sourceWindow != m_open.end())
		{
			const Rect bounds = m_windows.bounds(source);
			const Size pixels = sourceWindow->second->pixelSize();
			if (bounds.width > 0 && bounds.height > 0 && pixels.width > 0 && pixels.height > 0)
			{
				const double screenX = bounds.x + (static_cast<double>(x) * bounds.width / pixels.width);
				const double screenY = bounds.y + (static_cast<double>(y) * bounds.height / pixels.height);
				dropArea = Rect{static_cast<int>(std::floor(screenX)), static_cast<int>(std::floor(screenY)), 1, 1};
			}
		}
		for (auto it = m_focusOrder.rbegin(); it != m_focusOrder.rend(); ++it)
		{
			const auto found = m_open.find(*it);
			if (found == m_open.end())
				continue;
			const Size size = found->second->pixelSize();
			if (size.width <= 0 || size.height <= 0)
				continue;
			const std::optional<Rml::Vector2f> point = windowPoint(source, *it, x, y);
			if (!point || point->x < 0.0F || point->y < 0.0F || point->x >= static_cast<float>(size.width) ||
				point->y >= static_cast<float>(size.height))
				continue;
			if (dropArea && m_windows.covered(*it, *dropArea))
				continue;
			return std::make_pair(*it, Point{static_cast<int>(point->x), static_cast<int>(point->y)});
		}
		return std::nullopt;
	}

	std::vector<Window*> Shell::windows()
	{
		std::vector<Window*> result;
		result.reserve(m_open.size());
		for (auto& [id, window] : m_open)
			result.push_back(window.get());
		return result;
	}

	Window* Shell::activeWindow()
	{
		if (Window* focused = focusedWindow(); focused != nullptr)
			return focused;
		// The window system knows none, as for a window that is hidden: the one that had the focus last.
		for (auto it = m_focusOrder.rbegin(); it != m_focusOrder.rend(); ++it)
			if (Window* window = find(*it); window != nullptr)
				return window;
		return nullptr;
	}

	Window* Shell::focusedWindow()
	{
		return find(m_windows.focusedWindow());
	}

	Window* Shell::closableWindow(bool hidden)
	{
		if (Window* focused = focusedWindow(); focused != nullptr)
			return focused;
		return hidden ? activeWindow() : nullptr;
	}

	void Shell::setBounds(WindowId id, const Rect& bounds, bool reachable)
	{
		Window* window = find(id);
		if (window == nullptr)
			return;
		m_windows.setBounds(id, reachable ? place(bounds, m_windows.displays()) : bounds);
		refresh(*window);
	}

	void Shell::focus(WindowId id)
	{
		m_focusOrder.erase(std::remove(m_focusOrder.begin(), m_focusOrder.end(), id), m_focusOrder.end());
		m_focusOrder.push_back(id);
	}

	void Shell::raise(WindowId id)
	{
		if (find(id) == nullptr)
			return;
		if (m_raise)
			m_raise(id);
		m_windows.raise(id);
		focus(id);
	}

	void Shell::minimize(WindowId id)
	{
		if (find(id) != nullptr)
			m_windows.minimize(id);
	}

	void Shell::restore(WindowId id)
	{
		if (find(id) != nullptr)
			m_windows.restore(id);
	}

	void Shell::setUiScale(float scale)
	{
		const float before = std::exchange(m_uiScale, scale);
		for (auto& [id, window] : m_open)
			refresh(*window);
		if (m_uiScaleChanged && scale != before)
			m_uiScaleChanged(before, scale);
	}

	void Shell::setTheme(const std::string& name)
	{
		if (name == m_theme)
			return;
		for (auto& [id, window] : m_open)
		{
			if (!m_theme.empty())
				window->m_context->ActivateTheme(m_theme, false);
			if (!name.empty())
				window->m_context->ActivateTheme(name, true);
			window->m_renderRequested = true;
		}
		m_theme = name;
		logging::info("Theme {}", name.empty() ? "none" : name);
	}

	void Shell::post(std::function<void()> task)
	{
		{
			const std::scoped_lock lock(m_postedMutex);
			m_posted.push_back({std::move(task), true});
		}
		m_windows.wake();
	}

	void Shell::postQuietly(std::function<void()> task)
	{
		{
			const std::scoped_lock lock(m_postedMutex);
			m_posted.push_back({std::move(task), false});
		}
		m_windows.wake();
	}

	void Shell::quit()
	{
		// The main window last, since it was opened first. Without the display server they are gone already, and what
		// is left of them may not survive being closed.
		while (!m_displayLost && !m_open.empty())
			close(std::prev(m_open.end())->first);
		m_running = false;
		// Nothing runs posted work any more: drop it, so that threads waiting for it learn so at once.
		std::vector<Posted> posted;
		{
			const std::scoped_lock lock(m_postedMutex);
			posted.swap(m_posted);
		}
	}

	void Shell::requestQuit()
	{
		const auto main =
			std::find_if(m_open.begin(), m_open.end(), [](const auto& entry) { return entry.second->m_main; });
		if (m_quitRequest && main != m_open.end())
			m_quitRequest(*main->second);
		else
			quit();
	}

	void Shell::requestClose(WindowId id)
	{
		Window* window = find(id);
		if (window == nullptr)
			return;
		if (window->m_main)
		{
			requestQuit();
			return;
		}
		if (m_closeRequest)
			m_closeRequest(*window); // may close it
		close(id);
	}

	void Shell::refresh(Window& window)
	{
		const float ratio = m_windows.scale(window.m_id) * m_uiScale;
		const Size pixels = m_windows.pixelSize(window.m_id);
		const bool ratioChanged = ratio != window.m_dpRatio;
		if (ratioChanged)
		{
			window.m_dpRatio = ratio;
			window.m_context->SetDensityIndependentPixelRatio(ratio);
			window.m_renderRequested = true;
		}
		if (!(pixels == window.m_pixelSize))
		{
			window.m_pixelSize = pixels;
			window.m_context->SetDimensions({pixels.width, pixels.height});
			window.m_renderRequested = true;
		}
		else if (ratioChanged)
		{
			// RmlUi sends Resize only when the pixel size changes. A new dp ratio alone, as from the UI scale, changes
			// the documents' size in dp just as much, so they hear of it the same way.
			for (int i = 0; i < window.m_context->GetNumDocuments(); ++i)
				window.m_context->GetDocument(i)->DispatchEvent(Rml::EventId::Resize, Rml::Dictionary());
		}
	}

	void Shell::handle(const WindowEvent& event)
	{
		if (const WindowId focused = m_windows.focusedWindow(); find(focused) != nullptr)
			focus(focused);
		switch (event.kind)
		{
		case WindowEventKind::Quit:
			requestQuit();
			return;
		case WindowEventKind::DisplayLost:
			m_displayLost = true;
			[[fallthrough]];
		case WindowEventKind::SignalQuit:
			if (m_signalQuit)
			{
				const auto main =
					std::find_if(m_open.begin(), m_open.end(), [](const auto& entry) { return entry.second->m_main; });
				if (main != m_open.end())
				{
					m_signalQuit(*main->second);
				}
				else
				{
					quit();
				}
			}
			else
			{
				quit();
			}
			return;
		case WindowEventKind::Wake:
			return; // step runs the posted work
		case WindowEventKind::KeymapChanged:
			if (m_keymapChanged)
				m_keymapChanged();
			requestRender(); // what the handler changed, wherever it shows
			return;

		case WindowEventKind::FileDialogClosed:
		{
			const auto it = m_dialogs.find(event.dialog);
			if (it == m_dialogs.end())
				return;
			const std::function<void(const FileDialogResult&)> done = std::move(it->second.done);
			m_dialogs.erase(it);
			if (!event.error.empty())
				logging::warning("File dialog failed: {}", event.error);
			done(FileDialogResult{event.files, event.error});
			requestRender(); // what done changed, wherever it shows
			return;
		}
		case WindowEventKind::DisplaysChanged:
		{
			const std::vector<Display> displays = m_windows.displays();
			std::map<WindowId, Moved> moved;
			for (auto& [id, window] : m_open)
			{
				const Rect bounds = m_windows.bounds(id);
				const Rect placed = place(bounds, displays);
				if (!(placed == bounds))
				{
					logging::info("Window {} moved onto a connected monitor", id);
					m_windows.setBounds(id, placed);
					moved.emplace(id, Moved{bounds, placed});
				}
				refresh(*window);
			}
			for (const auto& task : m_displaysChanged)
				task(moved);
			return;
		}
		default:
			break;
		}

		Window* window = find(event.window);
		if (window == nullptr)
			return;
		switch (event.kind)
		{
		case WindowEventKind::CloseRequested:
			requestClose(event.window);
			break;
		case WindowEventKind::Moved:
		case WindowEventKind::Resized:
		case WindowEventKind::ScaleChanged:
			refresh(*window);
			break;
		case WindowEventKind::Exposed:
			window->m_renderRequested = true;
			break;
		case WindowEventKind::Input:
			window->m_renderRequested = true;
			if (event.buttonDown) // a press, not a move or a key: what an open menu elsewhere closes with (#69)
				input(*window);
			if (event.buttonUp) // the user's: what the automation held is let go too
				window->releaseButton(*event.buttonUp);
			if (event.key)
				unusedKey(*window, *event.key);
			if (event.keyUp)
				keyReleased(*window, *event.keyUp);
			if (event.draggedOut)
				dragOut(*window, *event.draggedOut);
			break;
		case WindowEventKind::DragMoved:
			if (m_drag && m_drag->source == event.window)
			{
				window->m_context->ProcessMouseMove(event.position.x, event.position.y, event.modifiers);
				window->m_renderRequested = true;
			}
			break;
		case WindowEventKind::DragDropped:
			if (m_drag && m_open.count(m_drag->source) != 0 &&
				event.payload == m_open.at(m_drag->source)->m_contextName)
				endDrag(event);
			break;
		case WindowEventKind::DragEnded:
			if (m_drag && m_drag->source == event.window)
				endDrag(event);
			break;
		case WindowEventKind::FilesDropped:
			window->m_renderRequested = true;
			dropFiles(*window, event.position, event.files);
			break;
		case WindowEventKind::MenuBarToggled:
			if (m_menuBarToggled)
				m_menuBarToggled(*window);
			break;
		default:
			break;
		}
	}

	void Shell::setSystemMenuBar(SystemMenuBar menuBar)
	{
		m_systemMenuBar = std::move(menuBar);
		m_windows.setSystemMenuBar(*m_systemMenuBar);
	}

	void Shell::dragOut(Window& window, Point at)
	{
		if (m_drag || m_windows.windowPositionsKnown() || !m_dragOut || !m_dragOut(window))
			return;
		if (m_windows.beginDrag(window.m_id, window.m_contextName))
		{
			Drag drag;
			drag.source = window.m_id;
			drag.out = at;
			m_drag = drag;
		}
	}

	void Shell::endDrag(const WindowEvent& event)
	{
		if (!m_drag)
			return;
		Point at = m_drag->out;
		if (event.kind == WindowEventKind::DragDropped)
		{
			m_drag->target = event.window;
			m_drag->dropped = event.position;
			if (event.window == m_drag->source)
				at = event.position;
		}
		// The drag's listeners map the drop with windowPoint. They may close windows.
		if (Window* source = find(m_drag->source))
		{
			source->m_context->ProcessMouseMove(at.x, at.y, event.modifiers);
			source->m_context->ProcessMouseButtonUp(0, event.modifiers);
			source->releaseButton(0);
		}
		m_drag.reset();
		requestRender(); // the window dropped on shows the drop
	}

	void Shell::update(Window& window)
	{
		const Clock::time_point begin = Clock::now();
		window.m_context->Update();
		bool again = false;
		for (const std::function<bool(Window&)>& task : m_afterUpdate)
			again = task(window) || again;
		if (again)
			window.m_context->Update();
		m_updating += milliseconds(begin, Clock::now());
	}

	void Shell::draw(Window& window)
	{
		update(window);
		if (!m_displayLost && !m_renderer.present(window.m_id, *window.m_context))
			logging::warning("Window {} couldn't be drawn", window.m_id);
		++window.m_frames;
		window.m_renderRequested = false;
		const std::optional<Clock::duration> delay = durationOf(window.m_context->GetNextUpdateDelay());
		window.m_nextUpdate = delay ? Clock::now() + *delay : Clock::time_point::max();
	}

	Shell::Clock::time_point Shell::nextUpdate(const Window& window, Clock::time_point now)
	{
		const std::optional<Clock::duration> delay = durationOf(window.m_context->GetNextUpdateDelay());
		return delay ? std::min(window.m_nextUpdate, now + *delay) : window.m_nextUpdate;
	}

	std::optional<WindowEvent> Shell::nextEvent(std::optional<std::chrono::milliseconds> timeout)
	{
		std::optional<WindowEvent> event = m_windows.nextEvent(timeout);
		if (m_frameFailed)
			std::rethrow_exception(std::exchange(m_frameFailed, nullptr));
		return event;
	}

	void Shell::frame()
	{
		if (!m_stepping || !m_running || m_frameFailed)
			return;
		try
		{
			const Clock::time_point begin = Clock::now();
			// The events that say so wait until the OS's loop ends.
			for (auto& [id, window] : m_open)
				refresh(*window);
			work(begin);
		}
		catch (...) // the OS called this, and can't take an exception
		{
			m_frameFailed = std::current_exception();
		}
	}

	void Shell::step(std::optional<std::chrono::milliseconds> timeout)
	{
		if (m_stepping)
			throw std::logic_error("the UI can't step inside one of its steps, e.g. wait in its own event handlers");
		m_stepping = true;
		const struct Stepped
		{
			bool& stepping;
			~Stepped() { stepping = false; }
		} stepped{m_stepping};

		std::optional<WindowEvent> event = nextEvent(timeout);
		const Clock::time_point begin = Clock::now();
		while (event && m_running)
		{
			handle(*event);
			event = nextEvent(std::chrono::milliseconds(0));
		}
		work(begin);
	}

	void Shell::work(Clock::time_point begin)
	{
		const Clock::time_point handled = Clock::now();

		std::vector<Posted> posted;
		{
			const std::scoped_lock lock(m_postedMutex);
			posted.swap(m_posted);
		}
		if (!posted.empty())
		{
			// A read's Rml::Context::Update() clears the context's request for its next update: keep a due one.
			const Clock::time_point due = Clock::now();
			for (auto& [id, window] : m_open)
				if (nextUpdate(*window, due) <= due)
					window->m_renderRequested = true;
		}
		bool drawAll = false;
		for (const Posted& task : posted)
		{
			task.run();
			drawAll = drawAll || task.drawsAll;
		}
		if (drawAll)
			requestRender(); // posted work comes from outside input, and may change any window

		Clock::time_point now = Clock::now();
		for (size_t i = 0; i < m_tasks.size() && m_running; ++i) // a task may add tasks
		{
			if (m_tasks[i].next > now)
				continue;
			m_tasks[i].next = now + m_tasks[i].interval;
			const std::function<void()> task = m_tasks[i].run;
			task();
		}
		bool following = false;
		for (size_t i = 0; i < m_stepTasks.size() && m_running; ++i)
		{
			const std::function<bool()> task = m_stepTasks[i];
			following = task() || following;
		}
		// A period after the frame before was due, not after this one's work, which would make every frame longer by
		// it.
		if (!following)
			m_nextFrame = Clock::time_point::max();
		else if (const Clock::time_point due = now;
			m_nextFrame > due + g_framePeriod || m_nextFrame + g_framePeriod < due)
			m_nextFrame = due + g_framePeriod; // the first one, or one that came late: from now on
		else if (m_nextFrame <= due)
			m_nextFrame += g_framePeriod;

		now = Clock::now();
		m_updating = 0.0;
		bool drawn = false;
		for (auto& [id, window] : m_open)
		{
			if (window->m_renderRequested || nextUpdate(*window, now) <= now)
			{
				draw(*window);
				drawn = true;
			}
		}
		if (drawn)
			m_frameTimes.add(begin,
				{0.0, milliseconds(begin, handled), milliseconds(handled, now), m_updating,
					milliseconds(now, Clock::now()) - m_updating});
	}

	void Shell::unusedKey(Window& window, const KeyPress& keys)
	{
		if (m_unusedKey)
			m_unusedKey(window, keys);
	}

	void Shell::keyReleased(Window& window, const KeyPress& keys)
	{
		if (m_keyReleased)
			m_keyReleased(window, keys);
	}

	void Shell::input(Window& window)
	{
		if (m_input)
			m_input(window);
	}

	void Shell::inputHandled()
	{
		if (m_inputHandled)
			m_inputHandled();
	}

	void Shell::every(std::chrono::milliseconds interval, std::function<void()> task)
	{
		m_tasks.push_back({interval, std::move(task), Clock::now() + interval});
	}

	void Shell::requestRender()
	{
		for (auto& [id, window] : m_open)
			window->m_renderRequested = true;
	}

	void Shell::eachStep(std::function<bool()> task)
	{
		m_stepTasks.push_back(std::move(task));
	}

	std::optional<std::chrono::milliseconds> Shell::idleTimeout() const
	{
		const Clock::time_point now = Clock::now();
		Clock::time_point next = m_nextFrame;
		for (const auto& [id, window] : m_open)
		{
			if (window->m_renderRequested)
				return std::chrono::milliseconds(0);
			next = std::min(next, nextUpdate(*window, now));
		}
		for (const Task& task : m_tasks)
			next = std::min(next, task.next);
		if (next == Clock::time_point::max())
			return std::nullopt;
		const auto wait = std::chrono::ceil<std::chrono::milliseconds>(next - now);
		return std::max(wait, std::chrono::milliseconds(0));
	}

	int Shell::run()
	{
		while (m_running && !m_open.empty())
			step(idleTimeout());
		return 0;
	}

	void Shell::showFileDialog(const FileDialog& dialog, std::function<void(const FileDialogResult&)> done)
	{
		const uint64_t id = m_nextDialog++;
		m_dialogs.emplace(id, OpenFileDialog{dialog, std::move(done)});
		if (m_osFileDialogs)
			m_windows.showFileDialog(id, dialog);
	}

	std::map<uint64_t, FileDialog> Shell::fileDialogs() const
	{
		std::map<uint64_t, FileDialog> dialogs;
		for (const auto& [id, open] : m_dialogs)
			dialogs.emplace(id, open.dialog);
		return dialogs;
	}

	bool Shell::answerFileDialog(uint64_t id, std::vector<std::filesystem::path> files, std::string error)
	{
		const auto it = m_dialogs.find(id);
		if (it == m_dialogs.end())
			return false;
		const std::function<void(const FileDialogResult&)> done = std::move(it->second.done);
		m_dialogs.erase(it);
		done(FileDialogResult{std::move(files), std::move(error)});
		requestRender(); // as for the OS's answer
		return true;
	}

	std::optional<Image> Shell::screenshot(WindowId id)
	{
		Window* window = find(id);
		if (window == nullptr)
			return std::nullopt;
		update(*window);
		return m_renderer.capture(id, *window->m_context);
	}
}
