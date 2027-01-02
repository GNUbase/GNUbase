// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ipc/connection.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "plugin/remote/editorframe.h"
#include "plugin/remote/protocol.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace gnubase::plugin::remote
{
	// What one idle() pass found: a notification the plugin asked for, with the values some carry.
	struct PluginNotification
	{
		Notification notification = Notification::RequestRestart;
		uint32_t detail = 0;
		uint32_t extra = 0;
		std::vector<uint8_t> payload;
	};

	// The host process's side of one plugin instance (docs/plugin-api.md, "Split across the engine and the host
	// process"): it drives the plugin, which a format adapter created, from the engine's messages. Main-thread
	// requests come from the host process's control loop (handle); blocks arrive on the instance's audio connection
	// and are processed on a real-time thread of the stub's own while the plugin is active.
	//
	// It is also the plugin's plugin::Host with the host extensions HostAudioPorts, HostNotePorts, HostNoteNames,
	// HostParams, HostState, HostLatency, HostTail, HostVoices, HostTrackInfo, HostGui, HostTimers and
	// HostFileDescriptors, and passes what the plugin asks of the engine on: as notifications (idle) or as flags of the
	// next block's result. HostContextMenu and HostMenuPopup, offered if the engine has them, ask the engine and wait
	// for its answer. Nothing from the engine is trusted: requests and blocks are checked against what the plugin was
	// activated with before the plugin sees them.
	class PluginStub final : public Host,
							 public HostAudioPorts,
							 public HostNotePorts,
							 public HostNoteNames,
							 public HostParams,
							 public HostState,
							 public HostLatency,
							 public HostTail,
							 public HostVoices,
							 public HostTrackInfo,
							 public HostGui,
							 public HostContextMenu,
							 public HostMenuPopup,
							 public HostTimers,
							 public HostFileDescriptors,
							 public HostPlayback,
							 private EditorFrameListener
	{
	public:
		// With frames, an embedded editor lives in a frame window the stub makes and keeps at the editor's size.
		// Without, or where the host has no frame for the window API, the engine sets its parent (Gui::guiSetParent).
		explicit PluginStub(EditorFrameFactory frames = {}, FloatingEditorFactory floating = {})
			: m_frames(std::move(frames)), m_floatingFactory(std::move(floating))
		{
		}
		~PluginStub() override;
		PluginStub(const PluginStub&) = delete;
		PluginStub& operator=(const PluginStub&) = delete;
		PluginStub(PluginStub&&) = delete;
		PluginStub& operator=(PluginStub&&) = delete;

		// [main] The plugin, created with this stub as its host and initialized. It registered its timers and file
		// descriptor watches with the stub before, so the host process's main loop can serve them from now on.
		void setPlugin(std::unique_ptr<Plugin> plugin);
		Plugin* plugin() const { return m_plugin.get(); }

		// [main] Handles a request for this instance: Activate, Deactivate, SaveState, LoadState, Presets, LoadPreset,
		// ParamToText, TextToParam, FlushParams, Describe, SetProcessMode, SetLowLatency, KeySwitches, NoteNames,
		// NoteExpressions, OpenAudioSources, ConfigureAudioPorts, SetAudioPortActive, ContextMenu, ContextMenuAction,
		// TrackInfo, RemoteControls, HostMenuClosed and the Gui calls. Writes what it returns into `reply`, or returns
		// false with the reason.
		bool handle(Message type, Reader& request, Writer& reply, std::string& error)
		{
			const std::shared_ptr<void> context = editorContext();
			const bool done = handleRequest(type, request, reply, error);
			m_requestDone.store(true, std::memory_order_release);
			return done;
		}

		// [main] Calls Plugin::onMainThread if the plugin asked for it, fires the timers and ready file descriptor
		// watches the plugin registered, and returns what the plugin asked of the engine since the last call.
		std::vector<PluginNotification> idle();

		// [main] Ends the audio thread. False if it doesn't end in time: the plugin hangs in process(), and the stub
		// must not be destroyed. The host process then exits without destroying it.
		bool stopAudio(std::chrono::milliseconds timeout);

		// Host
		void requestRestart() override { notify(Notification::RequestRestart); }
		void requestProcess() override { m_resultFlags.fetch_or(RequestProcess, std::memory_order_relaxed); }
		void requestCallback() override { m_callback.store(true, std::memory_order_release); }
		void* extension(std::string_view id) override
		{
#ifndef _WIN32
			if (id == HostFileDescriptors::extensionId())
				return static_cast<HostFileDescriptors*>(this);
#endif
			if (id == HostContextMenu::extensionId() && (m_hostMenus & OffersContextMenu) == 0)
				return nullptr;
			if (id == HostMenuPopup::extensionId() && (m_hostMenus & OffersMenuPopup) == 0)
				return nullptr;
			return provide<HostTimers, HostAudioPorts, HostNotePorts, HostNoteNames, HostParams, HostState, HostLatency,
				HostTail, HostVoices, HostTrackInfo, HostGui, HostContextMenu, HostMenuPopup, HostPlayback>(this, id);
		}

		// Host extensions
		void rescanAudioPorts() override { notify(Notification::RescanAudioPorts); }
		void rescanNotePorts(uint32_t what) override { notify(Notification::RescanNotePorts, what); }
		void noteNamesChanged() override { notify(Notification::NoteNamesChanged); }
		void rescanParams(uint32_t what) override { notify(Notification::RescanParams, what); }
		void requestParamFlush() override
		{
			m_resultFlags.fetch_or(RequestParamFlush, std::memory_order_relaxed);
			if (!m_processing.load(std::memory_order_acquire))
				notify(Notification::ParamFlush); // no block carries the flag
		}
		void markStateDirty() override { notify(Notification::StateDirty); }
		void latencyChanged() override { notify(Notification::LatencyChanged); }
		void tailChanged() override { notify(Notification::TailChanged); }
		void voiceInfoChanged() override { notify(Notification::VoicesChanged); }
		// [main] The editor's frame follows, and the engine's HostGui gets them as notifications in
		// RemotePlugin::refresh.
		bool guiRequestResize(uint32_t width, uint32_t height) override;
		bool guiRequestShow() override;
		bool guiRequestHide() override;
		void guiClosed(bool destroyed) override;
		void guiKeyUnhandled(const KeyEvent& key) override;
		// The engine pushed the channel's info with Message::Create or Message::TrackInfo.
		void setTrackInfo(TrackInfo info)
		{
			m_trackInfo = std::move(info);
			m_hasTrackInfo = true;
		}
		bool trackInfo(TrackInfo& info) const override
		{
			if (!m_hasTrackInfo)
				return false;
			info = m_trackInfo;
			return true;
		}
		// [main] Asks the engine a question and waits for its answer, for g_answerTimeout at most. False without one.
		using AskEngine =
			std::function<bool(Message question, const std::vector<uint8_t>& body, std::vector<uint8_t>& answer)>;
		// The menu extensions the engine has (HostMenus flags) and how to reach them, before init().
		void setHostMenus(uint8_t menus, AskEngine ask)
		{
			m_hostMenus = menus;
			m_ask = std::move(ask);
		}
		bool populateHostContextMenu(uint32_t param, std::vector<MenuItem>& items) override;
		bool performHostContextMenuAction(uint32_t param, uint32_t action) override;
		bool hostContextMenuCanPopup() const override;
		bool hostContextMenuPopup(uint32_t param, int32_t x, int32_t y) override;
		// HostPlayback: queued until idle() hands it to the engine.
		void playbackRequest(const PlaybackRequest& request) override;
		uint32_t popUpHostMenu(uint32_t param, const std::vector<MenuItem>& items, int32_t x, int32_t y) override;
		// Timers and file descriptor watches are served by the host process's main loop (idle) and never cross to the
		// engine.
		uint32_t registerTimer(uint32_t periodMs) override;
		bool unregisterTimer(uint32_t timerId) override;
		bool registerFileDescriptor(int fd, uint32_t flags) override;
		bool modifyFileDescriptor(int fd, uint32_t flags) override;
		bool unregisterFileDescriptor(int fd) override;

	private:
		// One periodic timer, or one watched file descriptor, the plugin registered. Served on the main thread only.
		struct PluginTimer
		{
			uint32_t id = 0;
			std::chrono::milliseconds period{0};
			std::chrono::steady_clock::time_point next;
		};

		struct WatchedFileDescriptor
		{
			int fd = -1;
			uint32_t flags = 0;
		};

		bool handleRequest(Message type, Reader& request, Writer& reply, std::string& error);
		void notify(Notification notification, uint32_t detail = 0) noexcept;
		// [main] The Gui calls of the engine on an editor in a frame.
		bool createEditor(Gui& gui, WindowApi api, bool floating);
		bool showEditor(Gui& gui);
		bool scaleEditor(Gui& gui, double scale);
		std::shared_ptr<void> editorContext() const { return m_frame ? m_frame->threadContext() : nullptr; }
		void fitFrame(const Gui& gui);
		bool captureEditor(EditorImage& image); // the picture of its frame
		bool dockEditor(Gui& gui, const EditorArea* area);
		void reportFrameBounds();
		void notifyFrameBounds(int32_t x, int32_t y, uint32_t width, uint32_t height) noexcept;
		void notifyFramePressed() noexcept;
		// EditorFrameListener
		void frameAdjustSize(uint32_t& width, uint32_t& height) override;
		void frameResized(uint32_t width, uint32_t height) override;
		void frameClosed() override;
		void frameScaled(double scale) override;
		void frameKey(const KeyEvent& key) override { guiKeyUnhandled(key); }
		void frameMoved(int32_t x, int32_t y, uint32_t width, uint32_t height) override
		{
			notifyFrameBounds(x, y, width, height);
		}
		void framePressed() override { notifyFramePressed(); }
		std::vector<uint8_t> ask(Message question, const Writer& body) const; // empty without an answer
		bool closeHostMenu(Reader& request, std::string& error);
		void serveTimers();
		void serveFileDescriptors();
		bool activate(Reader& request, Writer& reply, std::string& error);
		void runAudio() noexcept;
		bool processBlock(const ipc::AudioBlock& input) noexcept;
		bool readBlock(const ipc::AudioBlock& input, ProcessInfo& info, uint32_t& segments) noexcept;
		bool validBlock(const ipc::AudioBlock& input, const ProcessInfo& info, uint32_t segments) const noexcept;

		EditorFrameFactory m_frames;
		FloatingEditorFactory m_floatingFactory;
		std::unique_ptr<EditorFrame> m_frame;       // an embedded editor's; outlives the plugin, whose view is in it
		std::unique_ptr<FloatingEditor> m_floating; // a floating editor's windows, for their keys
		bool m_framed = false;                      // the editor has the frame as its parent
		bool m_docked = false;                      // the frame has the size of its area, whatever the editor's
		double m_scale = 1.0;                       // the editor's UI scale, on top of the monitor's
		bool m_scales = false;                      // the editor took it
		bool m_allowWindowResize = false;           // Allow Window to be Resized (reference manual p. 565)
		std::unique_ptr<Plugin> m_plugin;
		Timers* m_timerCallbacks = nullptr;
		FileDescriptors* m_fileDescriptorCallbacks = nullptr;
		AudioPortsActivation* m_audioPortActivation = nullptr; // looked up once, called on the audio thread
		TrackInfo m_trackInfo;
		bool m_hasTrackInfo = false; // the engine pushed it (main thread only)
		uint8_t m_hostMenus = 0;     // HostMenus the engine offers; like the next four, main thread only
		AskEngine m_ask;
		std::thread::id m_mainThread = std::this_thread::get_id();
		uint32_t m_hostMenu = 0;                 // the plugin's open popup (popUpHostMenu); 0: none
		std::vector<uint32_t> m_hostMenuActions; // of the plugin's entries in it that can be chosen
		std::vector<PluginTimer> m_timers;
		std::vector<WatchedFileDescriptor> m_fileDescriptors;
		std::vector<uint32_t> m_dueTimers;                        // fired timers of one idle(), to allow unregistering
		std::vector<std::pair<int, uint32_t>> m_readyDescriptors; // ready watches of one idle(), as above
		uint32_t m_nextTimerId = 1;
		bool m_active = false;
		uint32_t m_minFrames = 0;
		uint32_t m_maxFrames = 0;
		std::atomic<bool> m_callback{false};
		// What the plugin asked of the engine: a bit per Notification, and the rescans' flags.
		std::atomic<uint32_t> m_notifications{0};
		std::atomic<uint32_t> m_paramRescan{0};
		std::atomic<uint32_t> m_notePortRescan{0};
		// Pending HostGui calls: the resize size is width in the high 32 bits and height in the low 32 bits, 0
		// meaning none; the closed state is 0 none, 1 closed, 2 closed and destroyed.
		std::atomic<uint64_t> m_guiResize{0};
		std::atomic<uint8_t> m_guiClosed{0};
		std::atomic<int32_t> m_frameX{0}; // the frame's bounds from Notification::GuiFrameBounds, until idle
		std::atomic<int32_t> m_frameY{0};
		std::atomic<uint32_t> m_frameWidth{0};
		std::atomic<uint32_t> m_frameHeight{0};
		std::optional<EditorArea> m_sentFrame; // the bounds last sent, main thread only
		std::mutex m_keysMutex; // guards m_keys: keys the editor didn't handle, in order, until idle() sends them
		std::vector<KeyEvent> m_keys;
		std::mutex m_playbackMutex;
		std::vector<PlaybackRequest> m_playbacks; // HostPlayback requests until the next idle
		std::atomic<uint32_t> m_resultFlags{0};   // ResultFlags for the next block's result

		// While active: the audio connection, the ports, and what the audio thread works with, allocated here.
		ipc::Connection m_audio;
		std::vector<uint32_t> m_inputPorts; // channels per port
		std::vector<uint32_t> m_outputPorts;
		uint32_t m_inputChannels = 0;
		uint32_t m_outputChannels = 0;
		std::vector<AudioBuffer> m_inputs;
		std::vector<AudioBuffer> m_outputs;
		std::vector<float*> m_inputPointers;
		std::vector<float*> m_outputPointers;
		EventList m_in{g_maxEvents, g_maxSysexBytes};
		EventList m_out{g_maxEvents, g_maxSysexBytes};
		std::array<TransportSegment, g_maxTransportSegments> m_transport{};
		std::vector<std::byte> m_message = std::vector<std::byte>(g_maxAudioMessage);
		// Port switches the engine sent with a block, applied before the plugin processes it. Only the audio thread
		// touches them.
		struct BlockActivation
		{
			bool input = false;
			uint32_t index = 0;
			bool active = false;
		};
		std::array<BlockActivation, 8> m_blockActivations{};
		uint32_t m_blockActivationCount = 0;
		// Set by the audio thread between startProcessing and stopProcessing; the main thread reads it to refuse
		// flushParams meanwhile.
		std::atomic<bool> m_processing{false};
		// Stored after each request and loaded by the audio thread when processing starts, so that what the main thread
		// did to the plugin before, such as flushParams, happens before the first block. The engine sends the block
		// only once the request is answered, but that orders the two threads through another process, not in this one.
		std::atomic<bool> m_requestDone{false};

		std::thread m_thread;
		std::atomic<bool> m_stop{false};
		std::mutex m_mutex;
		std::condition_variable m_stopped;
		bool m_done = true; // the audio thread has ended; guarded by m_mutex
	};
}
