// SPDX-License-Identifier: GPL-3.0-or-later
#include "plugin/remote/stub.h"

#include "platform/log.h"
#include "platform/rt/realtime.h"
#include "platform/thread.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>

#ifndef _WIN32
#include <poll.h>
#endif

namespace gnubase::plugin::remote
{
	namespace
	{
		using namespace std::chrono_literals;

		constexpr auto g_version = g_messageVersion;
		constexpr double g_maxSampleRate = 10'000'000.0;
		// The host process's main loop wakes every 20 ms, so a shorter timer period would only burn time.
		constexpr uint32_t g_minTimerPeriod = 10;
		// Whether the OS scales a frame as a whole for an editor that runs without per-monitor DPI awareness, as
		// Windows does: macOS and X11 draw it at its own size, so an editor there gets no scale rather than one the OS
		// then applies again.
#ifdef _WIN32
		constexpr bool g_osScalesFrames = true;
#else
		constexpr bool g_osScalesFrames = false;
#endif

		bool isCoreEvent(const Event& event)
		{
			return event.space == g_coreEventSpace;
		}
	}

	PluginStub::~PluginStub()
	{
		if (m_active)
		{
			stopAudio(2000ms);
			m_plugin->deactivate();
		}
		// A plugin's destroy often unregisters its timers and file descriptor watches, and those calls reach the lists
		// below. It must therefore go while they are still alive, not after them as a member would.
		m_plugin = nullptr;
	}

	void PluginStub::setPlugin(std::unique_ptr<Plugin> plugin)
	{
		m_plugin = std::move(plugin);
		m_timerCallbacks = gnubase::plugin::extension<Timers>(*m_plugin);
		m_fileDescriptorCallbacks = gnubase::plugin::extension<FileDescriptors>(*m_plugin);
		m_audioPortActivation = gnubase::plugin::extension<AudioPortsActivation>(*m_plugin);
	}

	void PluginStub::notify(Notification notification, uint32_t detail) noexcept
	{
		if (notification == Notification::RescanParams)
		{
			m_paramRescan.fetch_or(detail, std::memory_order_acq_rel);
		}
		else if (notification == Notification::RescanNotePorts)
		{
			m_notePortRescan.fetch_or(detail, std::memory_order_acq_rel);
		}
		m_notifications.fetch_or(uint32_t{1} << static_cast<uint32_t>(notification), std::memory_order_acq_rel);
	}

	std::vector<PluginNotification> PluginStub::idle()
	{
		const std::shared_ptr<void> context = editorContext();
		if (m_callback.exchange(false, std::memory_order_acq_rel) && m_plugin)
			m_plugin->onMainThread();
		serveTimers();
		serveFileDescriptors();
		std::vector<PluginNotification> notifications;
		const uint32_t bits = m_notifications.exchange(0, std::memory_order_acq_rel);
		for (uint32_t bit = 1; bit <= g_lastNotification; ++bit)
		{
			if ((bits & (uint32_t{1} << bit)) == 0)
				continue;
			PluginNotification pending;
			pending.notification = static_cast<Notification>(bit);
			if (pending.notification == Notification::RescanParams)
			{
				pending.detail = m_paramRescan.exchange(0, std::memory_order_acq_rel);
			}
			else if (pending.notification == Notification::RescanNotePorts)
			{
				pending.detail = m_notePortRescan.exchange(0, std::memory_order_acq_rel);
			}
			else if (pending.notification == Notification::GuiFrameBounds)
			{
				pending.detail = static_cast<uint32_t>(m_frameX.load(std::memory_order_relaxed));
				pending.extra = static_cast<uint32_t>(m_frameY.load(std::memory_order_relaxed));
				Writer size;
				size.u32(m_frameWidth.load(std::memory_order_relaxed));
				size.u32(m_frameHeight.load(std::memory_order_relaxed));
				pending.payload = size.data();
			}
			notifications.push_back(pending);
		}
		if (const uint64_t resize = m_guiResize.exchange(0, std::memory_order_acq_rel); resize != 0)
		{
			PluginNotification pending;
			pending.notification = Notification::GuiRequestResize;
			pending.detail = static_cast<uint32_t>(resize >> 32);
			pending.extra = static_cast<uint32_t>(resize);
			notifications.push_back(pending);
		}
		if (const uint8_t closed = m_guiClosed.exchange(0, std::memory_order_acq_rel); closed != 0)
		{
			PluginNotification pending;
			pending.notification = Notification::GuiClosed;
			pending.detail = closed == uint8_t{2} ? uint32_t{1} : uint32_t{0};
			notifications.push_back(pending);
		}
		std::vector<KeyEvent> keys;
		{
			const std::scoped_lock lock(m_keysMutex);
			keys.swap(m_keys);
		}
		for (const KeyEvent& key : keys)
		{
			PluginNotification pending;
			pending.notification = Notification::GuiKeyUnhandled;
			pending.detail = key.scancode;
			pending.extra = packKey(key);
			notifications.push_back(pending);
		}
		std::vector<PlaybackRequest> playbacks;
		{
			const std::scoped_lock lock(m_playbackMutex);
			playbacks.swap(m_playbacks);
		}
		for (const PlaybackRequest& play : playbacks)
		{
			PluginNotification pending;
			pending.notification = Notification::Playback;
			Writer payload;
			write(payload, play);
			pending.payload = payload.data();
			notifications.push_back(std::move(pending));
		}
		return notifications;
	}

	void PluginStub::playbackRequest(const PlaybackRequest& request)
	{
		const std::scoped_lock lock(m_playbackMutex);
		if (m_playbacks.size() < g_maxPendingPlaybacks)
		{
			m_playbacks.push_back(request);
			notify(Notification::Playback);
		}
	}

	bool PluginStub::guiRequestResize(uint32_t width, uint32_t height)
	{
		if (m_frame && !m_docked && width != 0 && height != 0)
			m_frame->setSize(width, height);
		m_guiResize.store((static_cast<uint64_t>(width) << 32) | height, std::memory_order_release);
		return true;
	}

	bool PluginStub::guiRequestShow()
	{
		if (m_frame && m_framed)
			m_frame->show();
		notify(Notification::GuiRequestShow);
		return true;
	}

	bool PluginStub::guiRequestHide()
	{
		if (m_frame)
			m_frame->hide();
		notify(Notification::GuiRequestHide);
		return true;
	}

	void PluginStub::guiClosed(bool destroyed)
	{
		m_guiClosed.store(static_cast<uint8_t>(destroyed ? 2 : 1), std::memory_order_release);
	}

	void PluginStub::guiKeyUnhandled(const KeyEvent& key)
	{
		const std::scoped_lock lock(m_keysMutex);
		if (m_keys.size() < g_maxPendingKeys)
			m_keys.push_back(key);
	}

	// ---- The frame of an embedded editor ----

	bool PluginStub::createEditor(Gui& gui, WindowApi api, bool floating)
	{
		// Before the plugin makes its window, so that the watcher knows it as a new one.
		std::unique_ptr<FloatingEditor> watcher;
		if (floating && m_floatingFactory)
			watcher = m_floatingFactory(api, *this);
		if (!gui.guiCreate(api, floating))
			return false;
		m_framed = false;
		m_docked = false;
		m_scale = 1.0;
		m_scales = false;
		m_frame = floating || !m_frames ? nullptr : m_frames(api, m_plugin->descriptor().name, *this);
		m_sentFrame.reset();
		m_floating = std::move(watcher);
		if (m_floating)
			m_floating->created();
#ifdef __APPLE__
		constexpr WindowApi own = WindowApi::Cocoa;
#elif defined(__linux__)
		constexpr WindowApi own = WindowApi::X11;
#else
		constexpr WindowApi own = WindowApi::Win32;
#endif
		if (!floating && m_frames && !m_frame && (api == own || api == WindowApi::Wayland))
		{
			gui.guiDestroy(); // the OS gave the host no window
			return false;
		}
		return true;
	}

	bool PluginStub::showEditor(Gui& gui)
	{
		if (m_frame && !m_framed)
		{
			// As late as this, so that the editor knows its scale before it gets its window, which has its size.
			const bool resizable = gui.guiCanResize();
			if (!m_docked)
				m_frame->setResizable(resizable);
			fitFrame(gui);
			if (!gui.guiSetParent(m_frame->window()))
				return false;
			m_framed = true;
			// An LV2 editor, which is made in its parent, says it only now.
			if (const bool now = gui.guiCanResize(); !m_docked && now != resizable)
				m_frame->setResizable(now);
		}
		if (m_floating)
		{
			m_floating->beforeShow();
			if (const WindowHandle owner = m_floating->owner(); owner.handle != 0)
				static_cast<void>(gui.guiSetTransient(owner));
		}
		if (!gui.guiShow())
			return false;
		if (m_floating)
			m_floating->shown();
		if (m_frame)
		{
			m_frame->show();
			reportFrameBounds();
		}
		return true;
	}

	bool PluginStub::scaleEditor(Gui& gui, double scale)
	{
		m_scale = scale;
		if (m_frame && m_framed)
		{
			// It shows already: the frame stays as aware of the scales as it is, and takes the editor's new size.
			if (m_scales)
				frameScaled(m_frame->scale());
			return m_scales;
		}
		const double whole = m_frame ? scale * m_frame->scale() : scale;
		// Allow Window to be Resized runs the editor without per-monitor DPI awareness, so that the OS scales its frame
		// as a whole, also when the editor would take a scale (reference manual p. 565). On Windows the editor
		// therefore gets the scale 1.0, which the OS then multiplies; where nothing scales the frame, it gets no scale
		// at all, 0, which the adapters refuse as no scale, so that it keeps the size it asks for instead of drawing
		// small. The answer is ignored there: a refused scale is what the frame needs. Otherwise the frame follows the
		// scales itself, and the editor gets the whole one.
		const double resized = g_osScalesFrames ? 1.0 : 0.0;
		const double given = m_allowWindowResize ? resized : whole;
		const bool took = gui.guiSetScale(given);
		const bool taken = took && !m_allowWindowResize;
		m_scales = taken;
		if (!m_frame || !m_frame->setScales(taken))
			return taken;
		// The editor may have made its window already, which can't go into a frame that sees the scales another way: it
		// is made again as the frame is. If that fails, it can't be shown.
		gui.guiDestroy();
		const std::shared_ptr<void> context = editorContext();
		return gui.guiCreate(m_frame->window().api, false) && gui.guiSetScale(given);
	}

	bool PluginStub::captureEditor(EditorImage& image)
	{
#ifdef __linux__
		// Nothing makes an X11 view paint in this call: it learns from its file descriptor or a timer that it has to,
		// and those wait for this thread. The window manager may also not have shown the frame yet. So a picture that
		// fails for that or has nothing in it is taken again for a while.
		const auto deadline = std::chrono::steady_clock::now() + 1s;
		bool taken = false;
		do
		{
			serveTimers();
			serveFileDescriptors();
			const bool appears = m_frame->appears(); // asked first, as it may be there right after the picture failed
			taken = m_frame->capture(image);
			if (!taken && !appears)
				return false;
			for (size_t i = 0; i < image.pixels.size(); ++i)
				if (i % 4 != 3 && image.pixels[i] != 0)
					return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		} while (std::chrono::steady_clock::now() < deadline);
		return taken;
#else
		return m_frame->capture(image);
#endif
	}

	void PluginStub::fitFrame(const Gui& gui)
	{
		uint32_t width = 0;
		uint32_t height = 0;
		if (m_frame && !m_docked && gui.guiSize(width, height))
			m_frame->setSize(width, height);
	}

	void PluginStub::reportFrameBounds()
	{
		if (!m_frame || !m_framed || m_docked)
			return;
		EditorArea bounds;
		if (m_frame->bounds(bounds))
			notifyFrameBounds(bounds.x, bounds.y, bounds.width, bounds.height);
	}

	void PluginStub::notifyFrameBounds(int32_t x, int32_t y, uint32_t width, uint32_t height) noexcept
	{
		if (!m_frame || !m_framed || m_docked || width == 0 || height == 0)
			return;
		const EditorArea bounds{x, y, width, height};
		if (m_sentFrame && *m_sentFrame == bounds)
			return;
		m_sentFrame = bounds;
		m_frameX.store(x, std::memory_order_relaxed);
		m_frameY.store(y, std::memory_order_relaxed);
		m_frameWidth.store(width, std::memory_order_relaxed);
		m_frameHeight.store(height, std::memory_order_relaxed);
		m_notifications.fetch_or(
			uint32_t{1} << static_cast<uint32_t>(Notification::GuiFrameBounds), std::memory_order_release);
	}

	// A press in the editor's frame or its view, which GNUbase's editor header closes its menus with (#69), and which
	// brings GNUbase's window to the front if the frame is docked in it: one flag is enough, since a second press
	// changes no more than the first.
	void PluginStub::notifyFramePressed() noexcept
	{
		if (!m_frame || !m_framed)
			return;
		m_notifications.fetch_or(
			uint32_t{1} << static_cast<uint32_t>(Notification::GuiFramePressed), std::memory_order_release);
	}

	bool PluginStub::dockEditor(Gui& gui, const EditorArea* area)
	{
		uint32_t width = 0;
		uint32_t height = 0;
		// Before the frame moves: on a monitor with another scale the editor gets that, and the frame keeps its size.
		const bool before = std::exchange(m_docked, area != nullptr);
		if (!m_frame || !m_frame->dock(area, width, height))
		{
			m_docked = before;
			return false;
		}
		if (m_scales && !m_framed) // frameScaled is for a shown one
			static_cast<void>(gui.guiSetScale(m_scale * m_frame->scale()));
		if (!m_docked)
		{
			m_frame->setResizable(gui.guiCanResize());
			fitFrame(gui);
		}
		else if (gui.guiCanResize() && width != 0 && height != 0)
		{
			static_cast<void>(gui.guiAdjustSize(width, height));
			static_cast<void>(gui.guiSetSize(width, height));
		}
		reportFrameBounds();
		return true;
	}

	void PluginStub::frameAdjustSize(uint32_t& width, uint32_t& height)
	{
		if (const auto* gui = gnubase::plugin::extension<Gui>(*m_plugin))
			static_cast<void>(gui->guiAdjustSize(width, height));
	}

	void PluginStub::frameResized(uint32_t width, uint32_t height)
	{
		auto* gui = gnubase::plugin::extension<Gui>(*m_plugin);
		if (gui == nullptr || width == 0 || height == 0)
			return;
		static_cast<void>(gui->guiAdjustSize(width, height));
		static_cast<void>(gui->guiSetSize(width, height));
		// The editor may have taken another size, or refused.
		if (gui->guiSize(width, height))
			static_cast<void>(guiRequestResize(width, height));
	}

	void PluginStub::frameClosed()
	{
		m_frame->hide();
		guiClosed(false); // the engine then destroys the editor
	}

	void PluginStub::frameScaled(double scale)
	{
		auto* gui = gnubase::plugin::extension<Gui>(*m_plugin);
		if (gui == nullptr || !m_framed)
			return;
		static_cast<void>(gui->guiSetScale(m_scale * scale));
		// Also for an editor that keeps its size: the frame's borders have another one now.
		uint32_t width = 0;
		uint32_t height = 0;
		if (gui->guiSize(width, height))
			static_cast<void>(guiRequestResize(width, height));
	}

	// ---- The host's menus ----

	std::vector<uint8_t> PluginStub::ask(Message question, const Writer& body) const
	{
		// Waiting for the answer reads the control connection, which is the main thread's.
		std::vector<uint8_t> answer;
		if (!m_ask || std::this_thread::get_id() != m_mainThread || !m_ask(question, body.data(), answer))
			answer.clear();
		return answer;
	}

	bool PluginStub::populateHostContextMenu(uint32_t param, std::vector<MenuItem>& items)
	{
		items.clear();
		Writer question;
		question.u32(param);
		const std::vector<uint8_t> answer = ask(Message::HostMenuPopulate, question);
		Reader reader(answer);
		if (reader.u8() != 0 && read(reader, items))
			return true;
		items.clear(); // nothing half read
		return false;
	}

	bool PluginStub::performHostContextMenuAction(uint32_t param, uint32_t action)
	{
		Writer question;
		question.u32(param);
		question.u32(action);
		const std::vector<uint8_t> answer = ask(Message::HostMenuPerform, question);
		return Reader(answer).u8() != 0;
	}

	bool PluginStub::hostContextMenuCanPopup() const
	{
		const std::vector<uint8_t> answer = ask(Message::HostMenuCanPopup, {});
		return Reader(answer).u8() != 0;
	}

	bool PluginStub::hostContextMenuPopup(uint32_t param, int32_t x, int32_t y)
	{
		Writer question;
		question.u32(param);
		question.u32(static_cast<uint32_t>(x));
		question.u32(static_cast<uint32_t>(y));
		const std::vector<uint8_t> answer = ask(Message::HostMenuPopup, question);
		if (Reader(answer).u8() == 0)
			return false;
		m_hostMenu = 0; // it replaced one with the plugin's entries
		return true;
	}

	uint32_t PluginStub::popUpHostMenu(uint32_t param, const std::vector<MenuItem>& items, int32_t x, int32_t y)
	{
		if (!validMenu(items))
			return 0;
		std::vector<uint32_t> actions;
		for (const MenuItem& item : items)
			if (item.kind == MenuItem::Kind::Entry && item.enabled)
				actions.push_back(item.action);
		Writer question;
		question.u32(param);
		question.u32(static_cast<uint32_t>(x));
		question.u32(static_cast<uint32_t>(y));
		write(question, items);
		const std::vector<uint8_t> answer = ask(Message::HostMenuPopupWith, question);
		const uint32_t popup = Reader(answer).u32();
		if (popup != 0)
		{
			m_hostMenu = popup;
			m_hostMenuActions = std::move(actions);
		}
		return popup;
	}

	bool PluginStub::closeHostMenu(Reader& request, std::string& error)
	{
		const uint32_t popup = request.u32();
		bool chosen = request.u8() != 0;
		const uint32_t action = request.u32();
		if (!request.ok())
		{
			error = "invalid request";
			return false;
		}
		// Not the open one: replaced, of another instance before a move, or one whose answer came too late.
		if (popup == 0 || popup != m_hostMenu)
			return true;
		m_hostMenu = 0;
		chosen =
			chosen && std::find(m_hostMenuActions.begin(), m_hostMenuActions.end(), action) != m_hostMenuActions.end();
		if (auto* menu = gnubase::plugin::extension<MenuPopup>(*m_plugin))
			menu->hostMenuClosed(popup, chosen, chosen ? action : 0);
		return true;
	}

	// ---- Timers and file descriptor watches ----

	uint32_t PluginStub::registerTimer(uint32_t periodMs)
	{
		const uint32_t id = m_nextTimerId++;
		if (m_nextTimerId == 0)
			m_nextTimerId = 1;
		const auto period = std::chrono::milliseconds(std::max(periodMs, g_minTimerPeriod));
		m_timers.push_back(PluginTimer{id, period, std::chrono::steady_clock::now() + period});
		return id;
	}

	bool PluginStub::unregisterTimer(uint32_t timerId)
	{
		const auto found = std::find_if(
			m_timers.begin(), m_timers.end(), [timerId](const PluginTimer& timer) { return timer.id == timerId; });
		if (found == m_timers.end())
			return false;
		m_timers.erase(found);
		return true;
	}

	void PluginStub::serveTimers()
	{
		// The callbacks may unregister timers, so the ids are collected first and looked up again before each call.
		const auto now = std::chrono::steady_clock::now();
		m_dueTimers.clear();
		for (const PluginTimer& timer : m_timers)
		{
			if (now >= timer.next)
				m_dueTimers.push_back(timer.id);
		}
		for (const uint32_t id : m_dueTimers)
		{
			const auto found = std::find_if(
				m_timers.begin(), m_timers.end(), [id](const PluginTimer& timer) { return timer.id == id; });
			if (found == m_timers.end())
				continue;
			found->next = now + found->period;
			if (m_timerCallbacks != nullptr)
				m_timerCallbacks->timerFired(id);
		}
	}

	bool PluginStub::registerFileDescriptor(int fd, uint32_t flags)
	{
#ifdef _WIN32
		(void)fd;
		(void)flags;
		return false;
#else
		const uint32_t watch = flags & (FileDescriptorRead | FileDescriptorWrite);
		if (fd < 0 || watch == 0)
			return false;
		if (std::any_of(m_fileDescriptors.begin(), m_fileDescriptors.end(),
				[fd](const WatchedFileDescriptor& each) { return each.fd == fd; }))
			return false;
		m_fileDescriptors.push_back(WatchedFileDescriptor{fd, watch});
		return true;
#endif
	}

	bool PluginStub::modifyFileDescriptor(int fd, uint32_t flags)
	{
#ifdef _WIN32
		(void)fd;
		(void)flags;
		return false;
#else
		const uint32_t watch = flags & (FileDescriptorRead | FileDescriptorWrite);
		const auto found = std::find_if(m_fileDescriptors.begin(), m_fileDescriptors.end(),
			[fd](const WatchedFileDescriptor& each) { return each.fd == fd; });
		if (found == m_fileDescriptors.end() || watch == 0)
			return false;
		found->flags = watch;
		return true;
#endif
	}

	bool PluginStub::unregisterFileDescriptor(int fd)
	{
#ifdef _WIN32
		(void)fd;
		return false;
#else
		const auto found = std::find_if(m_fileDescriptors.begin(), m_fileDescriptors.end(),
			[fd](const WatchedFileDescriptor& each) { return each.fd == fd; });
		if (found == m_fileDescriptors.end())
			return false;
		m_fileDescriptors.erase(found);
		return true;
#endif
	}

	void PluginStub::serveFileDescriptors()
	{
		m_readyDescriptors.clear();
#ifndef _WIN32
		// As with the timers, the callbacks may change the watches, so the ready ones are collected first.
		for (const WatchedFileDescriptor& watch : m_fileDescriptors)
		{
			pollfd descriptor{};
			descriptor.fd = watch.fd;
			if ((watch.flags & FileDescriptorRead) != 0)
				descriptor.events = static_cast<short>(descriptor.events | POLLIN);
			if ((watch.flags & FileDescriptorWrite) != 0)
				descriptor.events = static_cast<short>(descriptor.events | POLLOUT);
			if (poll(&descriptor, 1, 0) <= 0)
				continue;
			uint32_t flags = 0;
			if ((descriptor.revents & POLLIN) != 0)
				flags |= FileDescriptorRead;
			if ((descriptor.revents & POLLOUT) != 0)
				flags |= FileDescriptorWrite;
			if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
				flags |= FileDescriptorError;
			if (flags != 0)
				m_readyDescriptors.emplace_back(watch.fd, flags);
		}
		for (const auto& ready : m_readyDescriptors)
		{
			const auto found = std::find_if(m_fileDescriptors.begin(), m_fileDescriptors.end(),
				[&ready](const WatchedFileDescriptor& each) { return each.fd == ready.first; });
			if (found != m_fileDescriptors.end() && m_fileDescriptorCallbacks != nullptr)
				m_fileDescriptorCallbacks->fileDescriptorReady(ready.first, ready.second);
		}
#endif
	}

	bool PluginStub::handleRequest(Message type, Reader& request, Writer& reply, std::string& error)
	{
		if (!m_plugin)
		{
			error = "no plugin";
			return false;
		}
		Plugin& plugin = *m_plugin;
		switch (type)
		{
		case Message::Activate:
			return activate(request, reply, error);
		case Message::Deactivate:
			if (!m_active)
				return true;
			if (!stopAudio(2000ms))
			{
				error = "the plugin hangs in process()";
				return false;
			}
			m_audio = ipc::Connection();
			plugin.deactivate();
			m_active = false;
			return true;
		case Message::SetLowLatency:
		{
			auto* low = gnubase::plugin::extension<LowLatency>(plugin);
			const bool enabled = request.u8() != 0;
			if (low == nullptr || !request.ok() || m_active)
			{
				if (m_active)
					error = "the plugin is active";
				else if (low == nullptr)
					error = "the plugin has no low-latency mode";
				else
					error = "invalid request";
				return false;
			}
			reply.u8(low->setLowLatency(enabled) ? 1 : 0);
			return true;
		}
		case Message::SetProcessMode:
		{
			const uint8_t mode = request.u8();
			if (!request.ok() || mode > static_cast<uint8_t>(ProcessMode::Offline) || m_active)
			{
				error = m_active ? "the plugin is active" : "invalid request";
				return false;
			}
			if (!plugin.setProcessMode(static_cast<ProcessMode>(mode)))
			{
				error = "the plugin refused the process mode";
				return false;
			}
			return true;
		}
		case Message::Describe:
			write(reply, describe(plugin, m_active));
			return true;
		case Message::SaveState:
		{
			auto* state = gnubase::plugin::extension<State>(plugin);
			const auto context = static_cast<StateContext>(std::min<uint8_t>(request.u8(), 2));
			std::vector<uint8_t> data;
			if (state == nullptr || !request.ok() || !state->saveState(data, context))
			{
				error = "the plugin cannot save its state";
				return false;
			}
			reply.bytes(data.data(), data.size());
			return true;
		}
		case Message::LoadState:
		{
			auto* state = gnubase::plugin::extension<State>(plugin);
			const auto context = static_cast<StateContext>(std::min<uint8_t>(request.u8(), 2));
			const std::vector<uint8_t> data = request.bytes();
			if (state == nullptr || !request.ok() || !state->loadState(data.data(), data.size(), context))
			{
				error = "the plugin cannot load the state";
				return false;
			}
			// A state may change the parameters' values and, while inactive, the ports and the parameters themselves.
			write(reply, describe(plugin, m_active));
			return true;
		}
		case Message::Presets:
		{
			auto* presets = gnubase::plugin::extension<Presets>(plugin);
			if (presets == nullptr)
			{
				error = "the plugin has no presets";
				return false;
			}
			const std::vector<PresetInfo> list = presets->presets();
			reply.u32(static_cast<uint32_t>(list.size()));
			for (const PresetInfo& preset : list)
				write(reply, preset);
			return true;
		}
		case Message::LoadPreset:
		{
			auto* presets = gnubase::plugin::extension<Presets>(plugin);
			PresetInfo preset;
			if (presets == nullptr || !read(request, preset) || !presets->loadPreset(preset))
			{
				error = "the plugin cannot load the preset";
				return false;
			}
			write(reply, describe(plugin, m_active));
			return true;
		}
		case Message::RemoteControls:
		{
			auto* controls = gnubase::plugin::extension<RemoteControls>(plugin);
			if (controls == nullptr)
			{
				error = "the plugin has no remote controls";
				return false;
			}
			const std::vector<RemoteControlsPage> pages = controls->remoteControlsPages();
			if (pages.size() > g_maxRemoteControlsPages)
			{
				error = "too many remote control pages";
				return false;
			}
			write(reply, pages);
			return true;
		}
		case Message::GuiIsApiSupported:
		case Message::GuiCreate:
		{
			auto* gui = gnubase::plugin::extension<Gui>(plugin);
			const uint8_t raw = request.u8();
			const bool floating = request.u8() != 0;
			if (gui == nullptr || !request.ok() || raw > static_cast<uint8_t>(WindowApi::Wayland))
			{
				error = gui == nullptr ? "the plugin has no editor" : "invalid window API";
				return false;
			}
			const auto api = static_cast<WindowApi>(raw);
			const bool result = type == Message::GuiIsApiSupported ? gui->guiIsApiSupported(api, floating)
																   : createEditor(*gui, api, floating);
			reply.u8(result ? 1 : 0);
			return true;
		}
		case Message::GuiDestroy:
		{
			auto* gui = gnubase::plugin::extension<Gui>(plugin);
			if (gui == nullptr)
			{
				error = "the plugin has no editor";
				return false;
			}
			gui->guiDestroy();
			m_frame = nullptr;
			m_sentFrame.reset();
			m_floating.reset();
			m_hostMenu = 0; // the editor's popup goes with it
			return true;
		}
		case Message::GuiSetScale:
		{
			auto* gui = gnubase::plugin::extension<Gui>(plugin);
			const double scale = request.f64();
			if (gui == nullptr || !request.ok())
			{
				error = gui == nullptr ? "the plugin has no editor" : "invalid scale";
				return false;
			}
			reply.u8(scaleEditor(*gui, scale) ? 1 : 0);
			return true;
		}
		case Message::GuiSize:
		{
			auto* gui = gnubase::plugin::extension<Gui>(plugin);
			if (gui == nullptr)
			{
				error = "the plugin has no editor";
				return false;
			}
			uint32_t width = 0;
			uint32_t height = 0;
			const bool sized = gui->guiSize(width, height);
			reply.u8(sized ? 1 : 0);
			reply.u32(width);
			reply.u32(height);
			return true;
		}
		case Message::GuiCanResize:
		{
			auto* gui = gnubase::plugin::extension<Gui>(plugin);
			if (gui == nullptr)
			{
				error = "the plugin has no editor";
				return false;
			}
			reply.u8(gui->guiCanResize() ? 1 : 0);
			return true;
		}
		case Message::GuiAdjustSize:
		{
			auto* gui = gnubase::plugin::extension<Gui>(plugin);
			uint32_t width = request.u32();
			uint32_t height = request.u32();
			if (gui == nullptr || !request.ok())
			{
				error = gui == nullptr ? "the plugin has no editor" : "invalid size";
				return false;
			}
			const bool adjusted = gui->guiAdjustSize(width, height);
			reply.u8(adjusted ? 1 : 0);
			reply.u32(width);
			reply.u32(height);
			return true;
		}
		case Message::GuiSetSize:
		{
			auto* gui = gnubase::plugin::extension<Gui>(plugin);
			const uint32_t width = request.u32();
			const uint32_t height = request.u32();
			if (gui == nullptr || !request.ok())
			{
				error = gui == nullptr ? "the plugin has no editor" : "invalid size";
				return false;
			}
			const bool sized = gui->guiSetSize(width, height);
			if (sized)
				fitFrame(*gui);
			reply.u8(sized ? 1 : 0);
			return true;
		}
		case Message::GuiSetParent:
		case Message::GuiSetTransient:
		{
			auto* gui = gnubase::plugin::extension<Gui>(plugin);
			WindowHandle window;
			const bool valid = gnubase::plugin::remote::read(request, window);
			if (gui == nullptr || !valid)
			{
				error = gui == nullptr ? "the plugin has no editor" : "invalid window handle";
				return false;
			}
			bool result = true;
			if (type == Message::GuiSetTransient && m_frame)
				m_frame->setOwner(window);
			else if (type == Message::GuiSetTransient)
				result = gui->guiSetTransient(window);
			else
				result = gui->guiSetParent(window);
			if (type == Message::GuiSetParent && result)
				m_frame = nullptr; // the engine has a window for it
			reply.u8(result ? 1 : 0);
			return true;
		}
		case Message::GuiShow:
		case Message::GuiHide:
		{
			auto* gui = gnubase::plugin::extension<Gui>(plugin);
			if (gui == nullptr)
			{
				error = "the plugin has no editor";
				return false;
			}
			const bool result = type == Message::GuiShow ? showEditor(*gui) : gui->guiHide();
			if (type == Message::GuiHide && m_frame)
				m_frame->hide();
			if (type == Message::GuiHide && m_floating)
				m_floating->hidden();
			reply.u8(result ? 1 : 0);
			return true;
		}
		case Message::GuiSetAllowWindowResize:
		{
			const uint8_t allow = request.u8();
			if (request.remaining() != 0)
			{
				error = "invalid allow";
				return false;
			}
			m_allowWindowResize = allow != 0;
			m_sentFrame.reset();
			reply.u8(1);
			return true;
		}
		case Message::GuiFrameBounds:
		{
			EditorArea bounds;
			const bool framed = m_frame && m_framed && !m_docked && m_frame->bounds(bounds);
			reply.u8(framed ? 1 : 0);
			reply.u32(static_cast<uint32_t>(bounds.x));
			reply.u32(static_cast<uint32_t>(bounds.y));
			reply.u32(bounds.width);
			reply.u32(bounds.height);
			return true;
		}
		case Message::GuiCapture:
		{
			EditorImage image;
			if (!m_frame || !m_framed)
			{
				error = "the plugin's editor has no frame window to take a picture of";
				return false;
			}
			if (!captureEditor(image))
			{
				error = "the plugin's editor is hidden or can't be captured";
				return false;
			}
			reply.u32(image.width);
			reply.u32(image.height);
			reply.bytes(image.pixels.data(), image.pixels.size());
			return true;
		}
		case Message::GuiDock:
		{
			auto* gui = gnubase::plugin::extension<Gui>(plugin);
			const bool docked = request.u8() != 0;
			EditorArea area;
			area.x = static_cast<int32_t>(request.u32());
			area.y = static_cast<int32_t>(request.u32());
			area.width = request.u32();
			area.height = request.u32();
			area.window = request.u64();
			if (gui == nullptr || !request.ok())
			{
				error = gui == nullptr ? "the plugin has no editor" : "invalid area";
				return false;
			}
			reply.u8(dockEditor(*gui, docked ? &area : nullptr) ? 1 : 0);
			return true;
		}
		case Message::ParamToText:
		{
			const auto* params = gnubase::plugin::extension<Params>(plugin);
			const uint32_t param = request.u32();
			const double value = request.f64();
			std::string text;
			if (params == nullptr || !request.ok() || !params->paramValueToText(param, value, text))
			{
				error = "no text for the value";
				return false;
			}
			reply.string(text);
			return true;
		}
		case Message::TextToParam:
		{
			const auto* params = gnubase::plugin::extension<Params>(plugin);
			const uint32_t param = request.u32();
			const std::string text = request.string();
			double value = 0.0;
			if (params == nullptr || !request.ok() || !params->paramTextToValue(param, text, value))
			{
				error = "no value for the text";
				return false;
			}
			reply.f64(value);
			return true;
		}
		case Message::KeySwitches:
		{
			auto* keySwitches = gnubase::plugin::extension<KeySwitches>(plugin);
			if (keySwitches == nullptr)
			{
				error = "the plugin has no key switches";
				return false;
			}
			const std::vector<KeySwitch> list = keySwitches->keySwitches();
			reply.u32(static_cast<uint32_t>(list.size()));
			for (const KeySwitch& each : list)
			{
				reply.string(each.name);
				reply.u16(static_cast<uint16_t>(each.key));
			}
			return true;
		}
		case Message::NoteExpressions:
		{
			auto* expressions = gnubase::plugin::extension<NoteExpressions>(plugin);
			const uint32_t port = request.u32();
			const uint32_t channel = request.u32();
			if (expressions == nullptr || !request.ok())
			{
				error = "the plugin doesn't list its note expressions";
				return false;
			}
			const std::vector<NoteExpressionInfo> list = expressions->noteExpressions(port, channel);
			reply.u32(static_cast<uint32_t>(list.size()));
			for (const NoteExpressionInfo& each : list)
			{
				reply.u32(each.id);
				reply.string(each.name);
				reply.string(each.shortName);
				reply.string(each.unit);
				reply.f64(each.minValue);
				reply.f64(each.maxValue);
				reply.f64(each.defaultValue);
				reply.u32(each.stepCount);
				reply.u32(each.flags);
			}
			return true;
		}
		case Message::OpenAudioSources:
		{
			auto* access = gnubase::plugin::extension<RandomAccess>(plugin);
			const bool editing = request.u8() != 0;
			std::vector<AudioSource> sources;
			if (access == nullptr || m_active || !gnubase::plugin::remote::read(request, sources))
			{
				error = access == nullptr ? "the plugin has no random access to audio" : "invalid request";
				return false;
			}
			reply.u8(access->openAudioSources(sources, editing) ? 1 : 0);
			return true;
		}
		case Message::SetMusicalContent:
		{
			auto* access = gnubase::plugin::extension<RandomAccess>(plugin);
			MusicalContent content;
			if (access == nullptr || !gnubase::plugin::remote::read(request, content))
			{
				error = access == nullptr ? "the plugin has no random access to audio" : "invalid request";
				return false;
			}
			reply.u8(access->setMusicalContent(content) ? 1 : 0);
			return true;
		}
		case Message::NoteNames:
		{
			auto* noteNames = gnubase::plugin::extension<NoteNames>(plugin);
			if (noteNames == nullptr)
			{
				error = "the plugin has no note names";
				return false;
			}
			const std::vector<NoteName> list = noteNames->noteNames();
			reply.u32(static_cast<uint32_t>(list.size()));
			for (const NoteName& each : list)
			{
				reply.string(each.name);
				reply.u16(static_cast<uint16_t>(each.port));
				reply.u16(static_cast<uint16_t>(each.channel));
				reply.u16(static_cast<uint16_t>(each.key));
			}
			return true;
		}
		case Message::ConfigureAudioPorts:
		{
			auto* configurable = gnubase::plugin::extension<ConfigurableAudioPorts>(plugin);
			std::vector<AudioPortRequest> requests;
			const bool valid = request.ok() && read(request, requests);
			if (configurable == nullptr || !valid || m_active)
			{
				error = m_active ? "the plugin is active" : "invalid request";
				return false;
			}
			reply.u8(configurable->applyAudioPortRequests(requests) ? 1 : 0);
			return true;
		}
		case Message::SetAudioPortActive:
		{
			auto* activation = gnubase::plugin::extension<AudioPortsActivation>(plugin);
			const bool input = request.u8() != 0;
			const uint32_t index = request.u32();
			const bool active = request.u8() != 0;
			if (activation == nullptr || !request.ok() || m_active)
			{
				error = m_active ? "the plugin is active" : "invalid request";
				return false;
			}
			reply.u8(activation->setAudioPortActive(input, index, active) ? 1 : 0);
			return true;
		}
		case Message::ContextMenu:
		{
			auto* menu = gnubase::plugin::extension<ContextMenu>(plugin);
			const uint32_t param = request.u32();
			std::vector<MenuItem> items;
			if (menu == nullptr || !request.ok())
			{
				error = "the plugin has no context menu";
				return false;
			}
			const bool found = menu->populateContextMenu(param, items);
			reply.u8(found ? 1 : 0);
			if (found)
				write(reply, items);
			return true;
		}
		case Message::ContextMenuAction:
		{
			auto* menu = gnubase::plugin::extension<ContextMenu>(plugin);
			const uint32_t param = request.u32();
			const uint32_t action = request.u32();
			if (menu == nullptr || !request.ok())
			{
				error = "the plugin has no context menu";
				return false;
			}
			reply.u8(menu->performContextMenuAction(param, action) ? 1 : 0);
			return true;
		}
		case Message::HostMenuClosed:
			return closeHostMenu(request, error);
		case Message::TrackInfo:
		{
			TrackInfo info;
			if (!read(request, info))
			{
				error = "invalid track info";
				return false;
			}
			setTrackInfo(std::move(info));
			if (auto* listener = gnubase::plugin::extension<TrackInfoListener>(plugin))
				listener->trackInfoChanged();
			return true;
		}
		case Message::FlushParams:
		{
			// The audio thread flushes while the plugin processes (Params::flushParams); never both at once.
			if (m_processing.load(std::memory_order_acquire))
			{
				error = g_processingError;
				return false;
			}
			auto* params = gnubase::plugin::extension<Params>(plugin);
			EventList in(g_maxEvents, g_maxSysexBytes);
			EventList out(g_maxEvents, g_maxSysexBytes);
			if (params == nullptr || !read(request, in))
			{
				error = "the plugin has no parameters, or the events are invalid";
				return false;
			}
			for (const Event& event : in)
			{
				if (event.offset != 0)
				{
					error = "the events of a flush are at offset 0";
					return false;
				}
			}
			params->flushParams(in, out);
			write(reply, out);
			return true;
		}
		default:
			error = "unknown request " + std::to_string(static_cast<int>(type));
			return false;
		}
	}

	bool PluginStub::activate(Reader& request, Writer& reply, std::string& error)
	{
		const double sampleRate = request.f64();
		const uint32_t minFrames = request.u32();
		const uint32_t maxFrames = request.u32();
		const std::string name = request.string();
		if (!request.ok() || m_active)
		{
			error = m_active ? "the plugin is active" : "invalid request";
			return false;
		}
		if (!std::isfinite(sampleRate) || sampleRate <= 0.0 || sampleRate > g_maxSampleRate || minFrames == 0 ||
			minFrames > maxFrames)
		{
			error = "invalid sample rate or block sizes";
			return false;
		}
		try
		{
			m_audio = ipc::Connection::open(name);
		}
		catch (const std::exception& exception)
		{
			error = exception.what();
			return false;
		}
		if (maxFrames > m_audio.config().maxFrames)
		{
			m_audio = ipc::Connection();
			error = "the audio connection is too small for the block size";
			return false;
		}
		if (!m_plugin->activate(sampleRate, minFrames, maxFrames))
		{
			m_audio = ipc::Connection();
			error = "the plugin cannot be activated";
			return false;
		}
		const PluginInfo info = describe(*m_plugin, true);
		m_inputPorts.clear();
		m_outputPorts.clear();
		for (const AudioPortInfo& port : info.inputs)
			m_inputPorts.push_back(port.channelCount);
		for (const AudioPortInfo& port : info.outputs)
			m_outputPorts.push_back(port.channelCount);
		// Added in 64 bits: counts that wrap around in 32 would pass as few, and the blocks' channels be written far
		// past the connection's end.
		const uint64_t inputChannels = channelsOf(info.inputs);
		const uint64_t outputChannels = channelsOf(info.outputs);
		if (inputChannels > m_audio.config().maxChannels || outputChannels > m_audio.config().maxChannels)
		{
			m_audio = ipc::Connection();
			m_plugin->deactivate();
			error = "the audio connection is too small for the plugin's ports";
			return false;
		}
		m_inputChannels = static_cast<uint32_t>(inputChannels);
		m_outputChannels = static_cast<uint32_t>(outputChannels);
		m_minFrames = minFrames;
		m_maxFrames = maxFrames;
		m_inputs.assign(m_inputPorts.size(), AudioBuffer{});
		m_outputs.assign(m_outputPorts.size(), AudioBuffer{});
		m_inputPointers.assign(m_inputChannels, nullptr);
		m_outputPointers.assign(m_outputChannels, nullptr);
		m_processing = false;
		m_stop = false;
		m_done = false;
		m_active = true;
		m_thread = std::thread([this] { runAudio(); });
		write(reply, info);
		return true;
	}

	bool PluginStub::stopAudio(std::chrono::milliseconds timeout)
	{
		if (!m_thread.joinable())
			return true;
		m_stop = true;
		{
			std::unique_lock lock(m_mutex);
			if (!m_stopped.wait_for(lock, timeout, [this] { return m_done; }))
				return false;
		}
		m_thread.join();
		return true;
	}

	void PluginStub::runAudio() noexcept
	{
		if (!platform::setRealtimePriority())
			logging::info("The plugin host's audio thread runs without real-time priority");
		{
			const rt::ScopedRealtimeContext realtime;
			while (!m_stop.load(std::memory_order_acquire))
			{
				const ipc::WaitResult wait = m_audio.waitForBlock(std::chrono::milliseconds(20));
				ipc::AudioBlock input;
				ipc::ReadStatus status = ipc::ReadStatus::Empty;
				bool valid = true;
				while (valid && (status = m_audio.receiveBlock(input)) == ipc::ReadStatus::Ok)
					valid = processBlock(input);
				if (!valid || status == ipc::ReadStatus::Corrupt || wait == ipc::WaitResult::PeerClosed)
					break;
			}
			if (m_processing.load(std::memory_order_relaxed))
				m_plugin->stopProcessing();
			m_processing.store(false, std::memory_order_release);
		}
		const std::scoped_lock lock(m_mutex);
		m_done = true;
		m_stopped.notify_all();
	}

	bool PluginStub::readBlock(const ipc::AudioBlock& input, ProcessInfo& info, uint32_t& segments) noexcept
	{
		m_in.clear();
		m_out.clear();
		segments = 0;
		Event sysex;
		bool pendingSysex = false;
		bool valid = true;
		m_blockActivationCount = 0;
		for (auto& buffer : m_inputs)
			buffer.constantMask = 0;
		for (uint32_t i = 0; i < input.eventCount; ++i)
		{
			ipc::MessageHeader header;
			if (m_audio.receiveEvent(header, m_message.data(), m_message.size()) != ipc::ReadStatus::Ok)
				return false;
			switch (static_cast<AudioMessage>(header.type))
			{
			case AudioMessage::ProcessInfo:
			{
				if (header.size < sizeof(info))
					return false;
				std::memcpy(&info, m_message.data(), sizeof(info));
				const auto masks = std::min<size_t>(
					{info.portCount, m_inputs.size(), (header.size - sizeof(info)) / sizeof(uint64_t)});
				for (size_t port = 0; port < masks; ++port)
					std::memcpy(&m_inputs[port].constantMask,
						m_message.data() + sizeof(info) + (port * sizeof(uint64_t)), sizeof(uint64_t));
				break;
			}
			case AudioMessage::Transport:
				if (header.size != sizeof(TransportSegment))
					return false;
				if (segments < m_transport.size())
					std::memcpy(&m_transport[segments], m_message.data(), sizeof(TransportSegment));
				++segments;
				break;
			case AudioMessage::SetAudioPortActive:
			{
				if (header.size != 6)
					return false;
				BlockActivation activation;
				activation.input = std::to_integer<uint8_t>(m_message[0]) != 0;
				std::memcpy(&activation.index, m_message.data() + 1, sizeof(activation.index));
				activation.active = std::to_integer<uint8_t>(m_message[5]) != 0;
				if (m_blockActivationCount < m_blockActivations.size())
					m_blockActivations[m_blockActivationCount++] = activation;
				break;
			}
			case AudioMessage::Event:
			{
				if (header.size != sizeof(Event))
					return false;
				Event event;
				std::memcpy(&event, m_message.data(), sizeof(event));
				if (isCoreEvent(event) && static_cast<uint8_t>(event.type) > static_cast<uint8_t>(EventType::Sysex))
					return false;
				pendingSysex = isCoreEvent(event) && event.type == EventType::Sysex;
				if (pendingSysex)
					sysex = event;
				else
					valid = m_in.push(event) && valid; // refused: out of order or too many
				break;
			}
			case AudioMessage::SysexBytes:
				if (pendingSysex)
					valid = m_in.pushSysex(sysex.offset, sysex.port, reinterpret_cast<const uint8_t*>(m_message.data()),
								header.size) &&
						valid;
				pendingSysex = false;
				break;
			default: // from a newer minor version
				break;
			}
		}
		return valid;
	}

	bool PluginStub::validBlock(const ipc::AudioBlock& input, const ProcessInfo& info, uint32_t segments) const noexcept
	{
		// The engine is trusted no more than the plugin is: a block must fit what the plugin was activated with.
		if (input.frames > m_maxFrames || segments != info.transportCount || segments > m_transport.size())
			return false;
		const uint32_t frames = input.frames;
		for (const Event& event : m_in)
		{
			if (event.offset >= std::max<uint32_t>(frames, 1))
				return false;
		}
		if (frames == 0)
			return true;
		if (input.channels != m_inputChannels || segments == 0 || m_transport[0].offset != 0)
			return false;
		for (uint32_t i = 1; i < segments; ++i)
		{
			if (m_transport[i].offset <= m_transport[i - 1].offset || m_transport[i].offset >= frames)
				return false;
		}
		return true;
	}

	bool PluginStub::processBlock(const ipc::AudioBlock& input) noexcept
	{
		ProcessInfo info;
		uint32_t segments = 0;
		if (!readBlock(input, info, segments))
			return false; // the event ring is out of step with the blocks: the engine broke the protocol
		const bool valid = validBlock(input, info, segments);
		if (!valid)
		{
			logging::error("The engine sent an invalid block of {} frames", input.frames);
		}
		else if (m_audioPortActivation != nullptr)
		{
			for (uint32_t i = 0; i < m_blockActivationCount; ++i)
			{
				const BlockActivation& activation = m_blockActivations[i];
				m_audioPortActivation->setAudioPortActiveWhileProcessing(
					activation.input, activation.index, activation.active);
			}
		}

		ipc::AudioBlock output;
		if (!m_audio.beginBlock(output)) // the engine hasn't read the last answers: it gave up on them
		{
			m_audio.releaseBlock();
			return true;
		}
		ProcessStatus status = ProcessStatus::Continue;
		bool processing = m_processing.load(std::memory_order_relaxed);
		if (!valid)
		{
			status = ProcessStatus::Error;
		}
		else
		{
			if ((info.flags & Stop) != 0 && processing)
			{
				m_plugin->stopProcessing();
				processing = false;
				m_processing.store(false, std::memory_order_release);
			}
			if ((info.flags & Reset) != 0)
				(*m_plugin).reset(); // the plugin's reset, not the pointer's
			if ((info.flags & Start) != 0 && !processing)
			{
				static_cast<void>(m_requestDone.load(std::memory_order_acquire));
				processing = m_plugin->startProcessing();
				m_processing.store(processing, std::memory_order_release);
				status = processing ? ProcessStatus::Continue : ProcessStatus::Error;
			}
		}
		if (valid && input.frames == 0)
		{
			if ((info.flags & Flush) != 0)
			{
				if (auto* params = gnubase::plugin::extension<Params>(*m_plugin))
					params->flushParams(m_in, m_out);
			}
		}
		else if (valid && !processing)
		{
			status = ProcessStatus::Error; // blocks only come between Start and Stop
		}
		else if (valid)
		{
			uint32_t channel = 0;
			for (size_t port = 0; port < m_inputs.size(); ++port)
			{
				m_inputs[port].channels = m_inputPointers.data() + channel;
				m_inputs[port].channelCount = m_inputPorts[port];
				for (uint32_t c = 0; c < m_inputPorts[port]; ++c, ++channel)
					m_inputPointers[channel] = input.channel(channel);
			}
			channel = 0;
			for (size_t port = 0; port < m_outputs.size(); ++port)
			{
				m_outputs[port].channels = m_outputPointers.data() + channel;
				m_outputs[port].channelCount = m_outputPorts[port];
				m_outputs[port].constantMask = 0;
				for (uint32_t c = 0; c < m_outputPorts[port]; ++c, ++channel)
					m_outputPointers[channel] = output.channel(channel);
			}
			const Process process{input.frames, info.steadyTime,
				static_cast<ProcessMode>(std::min<uint8_t>(info.mode, 2)), m_inputs.data(),
				static_cast<uint32_t>(m_inputs.size()), m_outputs.data(), static_cast<uint32_t>(m_outputs.size()), m_in,
				m_out, m_transport.data(), segments};
			status = m_plugin->process(process);
		}

		// The answer: the result with the outputs' constant masks, the output events, then the block.
		ProcessResult result;
		result.status = static_cast<uint8_t>(status);
		result.portCount = static_cast<uint8_t>(std::min<size_t>(m_outputs.size(), g_maxPorts));
		result.flags = m_resultFlags.exchange(0, std::memory_order_relaxed);
		// The events the plugin's output list refused. The event ring has room for two blocks of a full list, so the
		// events that went into the list fit.
		result.droppedEvents = static_cast<uint16_t>(std::min<size_t>(m_out.dropped(), 0xffff));
		const size_t resultSize = sizeof(result) + (result.portCount * sizeof(uint64_t));
		uint32_t count = 1;
		std::memcpy(m_message.data(), &result, sizeof(result));
		for (uint32_t port = 0; port < result.portCount; ++port)
			std::memcpy(m_message.data() + sizeof(result) + (port * sizeof(uint64_t)), &m_outputs[port].constantMask,
				sizeof(uint64_t));
		bool sent = m_audio.sendEvent(static_cast<uint16_t>(AudioMessage::Result), g_version, m_message.data(),
			static_cast<uint32_t>(resultSize));
		if (!sent)
			count = 0;
		for (const Event& event : m_out)
		{
			if (!sent)
				break;
			sent = m_audio.sendEvent(static_cast<uint16_t>(AudioMessage::Event), g_version, &event, sizeof(event));
			count += sent ? 1 : 0;
			if (sent && isCoreEvent(event) && event.type == EventType::Sysex)
			{
				const uint32_t size = std::min<uint32_t>(event.data[1], g_maxAudioMessage);
				sent = m_audio.sendEvent(
					static_cast<uint16_t>(AudioMessage::SysexBytes), g_version, m_out.bytes(event), size);
				count += sent ? 1 : 0;
			}
		}
		output.sequence = input.sequence;
		output.position = input.position;
		output.frames = input.frames;
		output.channels = m_outputChannels;
		output.eventCount = count;
		// The answer goes out before the block's slot is free again: the engine takes a free slot for a block that is
		// answered, and drops the late answers before it sends the next one.
		m_audio.sendBlock(output);
		m_audio.releaseBlock();
		return true;
	}
}
