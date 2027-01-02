// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ipc/connection.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "plugin/remote/hostconnection.h"
#include "plugin/remote/protocol.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::plugin::remote
{
	// How long the proxy waits for its host process.
	struct Deadlines
	{
		// Per block in real time and prefetch: this many block periods, within the bounds. A host that misses it
		// already made the device miss its own deadline; the watchdog (#65) tunes these. A block that misses its
		// deadline is silence for that plugin and that block only.
		double realtimeBlocks = 2.0;
		std::chrono::nanoseconds realtimeMinimum{std::chrono::milliseconds(2)};
		std::chrono::nanoseconds realtimeMaximum{std::chrono::milliseconds(100)};
		std::chrono::nanoseconds offline{std::chrono::seconds(10)}; // per offline block
		// A plugin that answers no block in time for this long, counted from the first late block's sending, hangs:
		// it fails, and so does its host. A shorter run of late blocks is only silence.
		std::chrono::nanoseconds hang{std::chrono::milliseconds(250)};
		// Quick main-thread calls, which the command thread may make: value texts, flushing parameters, process mode.
		std::chrono::milliseconds query{std::chrono::seconds(2)};
		// Slow main-thread calls, which run as jobs (engine::plugins::HostManager): create, activate, deactivate,
		// states, rescans, destroy, and the editor calls in which plugins build their editor: guiIsApiSupported,
		// guiCreate, guiSetScale, guiSetParent, guiShow.
		std::chrono::milliseconds job{std::chrono::seconds(30)};
		// How long a command waits for the states of all plugins together, such as project.save, whatever the plugin
		// job thread does first. Those that come later are too late for it.
		std::chrono::milliseconds states{std::chrono::seconds(10)};

		// These deadlines with a real-time block as patient as an offline one: a render that runs the plugins in
		// real-time mode but must not write a late block as silence (mixdown.export with realTime).
		Deadlines patient() const noexcept
		{
			Deadlines result = *this;
			result.realtimeMinimum = result.realtimeMaximum = result.hang = offline;
			return result;
		}

		// These deadlines for a plugin whose late blocks never count as a hang, such as that of an extension's editor
		// (#185): it may hold its audio up while the user's edit or its analysis is at work, however long, and then
		// only its previews are missing. So that the project plays on meanwhile, the audio thread waits for a real-time
		// block only a part of its period, however short that is. Its slow calls still have theirs. ponytail: editors
		// whose plugins stall at the same moment each take their part of the same one or two blocks; take each answer
		// with the next block if that matters.
		Deadlines lenient() const noexcept
		{
			Deadlines result = *this;
			result.realtimeBlocks = 0.25;
			result.realtimeMinimum = std::chrono::nanoseconds::zero();
			result.hang = std::chrono::nanoseconds::max();
			return result;
		}

		// The deadline of a block of `frames` frames.
		std::chrono::nanoseconds forBlock(uint32_t frames, double sampleRate, bool offline) const noexcept;
	};

	// Why a remote plugin stopped working. It is bypassed from then on: process() outputs silence and returns
	// ProcessStatus::Error without contacting its host. Recovering it is #65.
	enum class Failure : uint8_t
	{
		None,
		Deadline, // no block was answered in time for Deadlines::hang, or its host hangs: another plugin of it did so
		HostGone, // the host process exited or closed the connection
		Protocol, // the host broke the protocol
	};

	const char* toString(Failure failure);

	// What the audio connection of one remote plugin instance carried since it was created: messages on the event ring
	// (ProcessInfo, Transport, events and Result), audio blocks, and the payload and sample bytes of both directions.
	// Updated on the audio thread with relaxed atomics, so reading it is safe from any thread and cheap enough for
	// the benchmark.
	struct IpcStatistics
	{
		uint64_t messagesSent = 0;
		uint64_t messagesReceived = 0;
		uint64_t blocksSent = 0;
		uint64_t blocksReceived = 0;
		uint64_t bytesSent = 0;
		uint64_t bytesReceived = 0;
	};

	// In the stored failure state: the instance itself caused the failure (its own block missed the deadline, or the
	// host broke the protocol during one of its calls), rather than following another plugin's hang or a host crash.
	inline constexpr uint8_t g_failureCaused = 0x80;

	// The engine's side of a plugin that runs in a plugin host process (docs/plugin-api.md, "Split across the engine
	// and the host process"). It implements plugin::Plugin by sending each call to its instance in the host:
	// main-thread calls as requests over the host's control connection, blocks over an audio connection of its own,
	// created when it is activated. It caches what the host reports (ports, parameter infos, latency, tail) and mirrors
	// every parameter value, so reading one never waits for the host.
	//
	// Threads: the audio-thread calls are real-time safe. The main-thread calls may come from several threads but
	// never hold a lock while they wait for the host: quick ones (value texts) from the command thread, slow ones
	// (init, activate, deactivate, states, refresh, moveTo, and flushParams while the plugin processes, which waits
	// for its host up to Deadlines::job and must not be called on an audio thread) from a job thread, one at a time.
	//
	// What the plugin asks of the engine comes from its host as notifications on the plugin control thread: a restart
	// request goes to the engine's plugin::Host at once, everything else waits for refresh(), which fetches what
	// changed and passes it on to the engine's host extensions.
	//
	// Extensions: AudioPorts, ConfigurableAudioPorts, AudioPortsActivation, NotePorts, NoteNames, Params, State,
	// Presets, Latency, Tail, Render, KeySwitches, Voices, ContextMenu, MenuPopup, RemoteControls, Gui, LowLatency,
	// NoteExpressions and RandomAccess, for the ids the remote plugin has, and TrackInfoListener for the engine. The
	// others come with their tickets.
	class RemotePlugin final : public Plugin,
							   public AudioPorts,
							   public ConfigurableAudioPorts,
							   public AudioPortsActivation,
							   public NotePorts,
							   public NoteNames,
							   public Params,
							   public ParamTextQuery,
							   public GuiCapture,
							   public GuiDock,
							   public GuiFrame,
							   public State,
							   public Presets,
							   public Latency,
							   public Tail,
							   public Render,
							   public KeySwitches,
							   public Voices,
							   public ContextMenu,
							   public MenuPopup,
							   public RemoteControls,
							   public Gui,
							   public TrackInfoListener,
							   public LowLatency,
							   public NoteExpressions,
							   public RandomAccess
	{
	public:
		// The plugin `id` in the file `path`, to create in `host` on init(). `engineHost` is what the plugin asks of
		// the engine, or nullptr; it must outlive the proxy.
		RemotePlugin(std::string id, std::string path, std::shared_ptr<HostConnection> host, Deadlines deadlines,
			Host* engineHost = nullptr);
		~RemotePlugin() override;
		RemotePlugin(const RemotePlugin&) = delete;
		RemotePlugin& operator=(const RemotePlugin&) = delete;
		RemotePlugin(RemotePlugin&&) = delete;
		RemotePlugin& operator=(RemotePlugin&&) = delete;

		// Plugin
		const Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override;
		bool setProcessMode(ProcessMode mode) override;
		bool activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) override;
		void deactivate() override;
		// [main] Whether it is active for these, and asked for no restart since: as reload() leaves a plugin that
		// wasn't active before.
		bool activeFor(double sampleRate, uint32_t maxFrames, ProcessMode mode);
		bool startProcessing() noexcept override;
		void stopProcessing() noexcept override;
		void reset() noexcept override;
		ProcessStatus process(const Process& process) noexcept override;
		void* extension(std::string_view id) override;

		// AudioPorts
		uint32_t audioPortCount(bool input) const override;
		bool audioPortInfo(bool input, uint32_t index, AudioPortInfo& info) const override;

		// ConfigurableAudioPorts, AudioPortsActivation
		bool applyAudioPortRequests(const std::vector<AudioPortRequest>& requests) override;
		bool audioPortsActivatableWhileProcessing() const override;
		bool setAudioPortActive(bool input, uint32_t index, bool active) override;
		bool setAudioPortActiveWhileProcessing(bool input, uint32_t index, bool active) noexcept override;

		// Voices: the info the plugin reported while it was active.
		bool voiceInfo(VoiceInfo& info) const override;

		// ContextMenu
		bool populateContextMenu(uint32_t param, std::vector<MenuItem>& items) override;
		bool performContextMenuAction(uint32_t param, uint32_t action) override;

		// MenuPopup: doesn't wait until the host has handled it, only for room to send it, for Deadlines::query at
		// most. Does nothing once the plugin failed.
		void hostMenuClosed(uint32_t popup, bool chosen, uint32_t action) noexcept override;

		// RemoteControls: from the proxy's cache, so reading them never waits for the host.
		std::vector<RemoteControlsPage> remoteControlsPages() override;

		// Gui: the editor lives in the host process; these forward to its Gui extension.
		bool guiIsApiSupported(WindowApi api, bool floating) const override;
		bool guiCreate(WindowApi api, bool floating) override;
		void guiDestroy() override;
		bool guiSetScale(double scale) override;
		bool guiSize(uint32_t& width, uint32_t& height) const override;
		bool guiCanResize() const override;
		bool guiAdjustSize(uint32_t& width, uint32_t& height) const override;
		bool guiSetSize(uint32_t width, uint32_t height) override;
		bool guiSetParent(const WindowHandle& parent) override;
		bool guiSetTransient(const WindowHandle& owner) override;
		bool guiShow() override;
		bool guiHide() override;
		// [any] Whether an editor on Wayland is open, which guiSetTransient keeps in front of one of GNUbase's windows.
		bool waylandEditorOpen() const { return m_waylandEditor; }

		// GuiCapture: the frame window of the host process that the editor is in.
		bool guiCapture(EditorImage& image, std::string& error) const override;
		// GuiDock: the same frame window, over an area of the desktop.
		bool guiDock(const EditorArea* area) override;
		// GuiFrame: Allow Window to be Resized, and the frame window's outer rectangle on the desktop.
		bool guiSetAllowWindowResize(bool allow) override;
		bool guiFrameBounds(EditorArea& bounds) const override;

		// TrackInfoListener: the engine's track info changed; the instance gets it and its plugin hears it.
		void trackInfoChanged() override;

		// NotePorts
		uint32_t notePortCount(bool input) const override;
		bool notePortInfo(bool input, uint32_t index, NotePortInfo& info) const override;

		// Params
		uint32_t paramCount() const override;
		bool paramInfo(uint32_t index, ParamInfo& info) const override;
		bool paramValue(uint32_t param, double& value) const override;
		bool paramValueToText(uint32_t param, double value, std::string& text) const override;
		bool paramTextToValue(uint32_t param, std::string_view text, double& value) const override;
		bool paramChangesInterpolated() const override;

		// ParamTextQuery
		bool paramTextUnanswered() const noexcept override;
		void flushParams(const EventList& in, EventList& out) noexcept override;

		// State
		bool saveState(std::vector<uint8_t>& data, StateContext context) override;
		bool loadState(const uint8_t* data, size_t size, StateContext context) override;

		// Presets: a job on the host process, as loading a state is.
		std::vector<PresetInfo> presets() override;
		bool loadPreset(const PresetInfo& preset) override;

		// Latency, Tail, Render, LowLatency
		uint32_t latency() const override;
		uint32_t tail() const noexcept override { return m_tail.load(std::memory_order_relaxed); }
		bool hasHardRealtimeRequirement() const override;
		bool setLowLatency(bool enabled) override;
		bool lowLatency() const override;

		// NoteNames: asks the instance each time, so they are those of the preset it has now; none if the host
		// doesn't answer.
		std::vector<NoteName> noteNames() override;

		// KeySwitches: asks the instance each time, so they are those of the preset it has now; none if the host
		// doesn't answer.
		std::vector<KeySwitch> keySwitches() override;

		// NoteExpressions: asks the instance each time too.
		std::vector<NoteExpressionInfo> noteExpressions(uint32_t port, uint32_t channel) override;

		// RandomAccess: a move or a reload gives the new instance the same audio and musical context.
		bool openAudioSources(const std::vector<AudioSource>& sources, bool editing) override;
		bool setMusicalContent(const MusicalContent& content) override;

		// [main] The host process the instance runs in.
		std::shared_ptr<HostConnection> host() const;
		const std::string& path() const { return m_path; }

		// [main] Moves the instance to another host process with its state, e.g. because the hosting mode changed: it
		// is created there, activated if it is active, gets the saved state, and takes over between two blocks, so it
		// may be processing meanwhile. Parameter changes that the state may lack, because they waited, were in a block
		// not answered in time, were only flushed or came after it was saved, in events or from the plugin itself, are
		// passed on to the new one with its first blocks, and the mirror keeps them. So are the values that an instance
		// that doesn't process reports but its state lacks. The new instance starts without the old one's audio
		// history, so delay lines and reverb tails start again from silence. The old instance is destroyed. On failure
		// it stays where it is and `error` says why.
		bool moveTo(std::shared_ptr<HostConnection> host, std::string& error);

		// [main] Reloads a failed plugin: it is created again in `host`, gets the state the engine last saved of it
		// and the parameter values that state may lack (or, without one, all the mirror holds), is activated and takes
		// over between two blocks. It is activated if it was active or if activate() was called and failed since, for
		// what that asked for, but not after deactivate(). If it wasn't active before, the engine's Host then gets a
		// restart request, so its slot goes on with the active plugin. recover() clears the failure once the manager
		// that owns the instance says it may. On failure, also of the activation, the plugin stays failed and `error`
		// says why.
		bool reload(std::shared_ptr<HostConnection> host, std::string& error);
		// [main] Clears a failure after reload() replaced the instance. The manager calls it once its record points at
		// the new host, so its monitor never sees a live plugin with a failed instance.
		void recover() noexcept { m_failure.store(0, std::memory_order_release); }

		// [main] Answers the plugin's questions for the engine's menus (HostContextMenu, HostMenuPopup), fetches what
		// its notifications said changed (parameters, ports, latency, tail, state) and passes the notifications on to
		// the engine's host extensions. Returns false if the host doesn't answer.
		bool refresh();

		// [any] What the audio connection has carried so far.
		IpcStatistics ipcStatistics() const noexcept;

		// [main] Called on the plugin control thread when the plugin has notifications for refresh(), e.g. to run it
		// as a job. Must be quick and must not wait for the host.
		void onNotification(std::function<void()> callback);

		// [any]
		Failure failure() const noexcept
		{
			return static_cast<Failure>(m_failure.load(std::memory_order_acquire) & 0x7F);
		}
		// [any] Whether the instance itself caused the failure, rather than following another plugin's hang or a host
		// crash: only such a failure counts against the plugin for the blocklist.
		bool causedFailure() const noexcept
		{
			return (m_failure.load(std::memory_order_acquire) & g_failureCaused) != 0;
		}
		// [any] Bypasses the plugin for good; the first failure is kept. `caused` says the instance itself saw it.
		void fail(Failure failure, bool caused = false) noexcept;
		// [any] Changes whenever the plugin's instance is replaced: on a failure, a move to another host process or a
		// reload. The engine closes open editors when it changes.
		uint64_t epoch() const noexcept { return m_epoch.load(std::memory_order_acquire); }
		// [audio thread] Whether the last process() call's block went to the host process, in time or not. The notes of
		// one that didn't are lost, as the plugin never gets them.
		bool tookBlock() const noexcept { return m_tookBlock; }

		// [main] Called when the proxy is destroyed, before it releases its instance, e.g. to unregister it.
		void onDestroy(std::function<void()> callback) { m_onDestroy = std::move(callback); }

	private:
		// One instance in a host process: where blocks go. Swapped as a whole when the instance moves.
		struct Binding
		{
			std::shared_ptr<HostConnection> host;
			uint32_t instance = 0;
			std::atomic<bool> created{false}; // set after `instance`; hostMenuClosed reads it without m_callMutex
			bool active = false;
			ipc::Connection audio; // while active
			// While active: channels per port, as the instance was activated with.
			std::vector<uint32_t> inputPorts;
			std::vector<uint32_t> outputPorts;
			uint32_t inputChannels = 0;
			uint32_t outputChannels = 0;
			bool started = false;                // audio thread: the instance processes (Start sent)
			bool reloaded = false;               // it replaces a crashed one, and no block went to it yet
			std::atomic<bool> resync{false};     // the dirty parameters still go to it (moveTo, reload)
			std::atomic<bool> unanswered{false}; // the last call got no answer in time, and may still be carried out
		};

		std::shared_ptr<Binding> binding() const;
		static HostConnection::Reply call(
			Binding& binding, Message type, const std::vector<uint8_t>& body, std::chrono::milliseconds timeout);
		bool create(Binding& binding, PluginInfo& info, std::string& error);
		bool openIn(Binding& binding, std::string& error) const; // m_audioSources
		bool sendMusicalContent(Binding& binding, const MusicalContent& content, std::string& error) const;
		bool describeIn(Binding& binding, PluginInfo& info, std::string& error) const;
		bool activateIn(Binding& binding, PluginInfo& info, std::string& error);
		bool applyMode(Binding& binding, std::chrono::milliseconds timeout); // under m_callMutex
		bool loadIn(Binding& binding, const std::vector<uint8_t>& state, PluginInfo& info, std::string& error);
		// Destroys the instance in its host, unless that is gone, hangs or `failed` with the plugin.
		void release(Binding& binding, bool failed);
		void publish(Binding* binding);
		void idle() noexcept;   // [audio] ends a block's use of m_live
		void awaitIdle() const; // [main] waits until the block under way, if any, has ended
		void notified(Notification notification, uint32_t detail, uint32_t extra, const std::vector<uint8_t>& payload);
		void wake(); // calls m_onNotification
		// A question of an instance about the engine's menus, until refresh() answers it.
		struct Question
		{
			std::weak_ptr<HostConnection> host; // the instance's when it asked; it may have moved since
			uint32_t instance = 0;
			Message type = Message::HostMenuPopulate;
			uint32_t id = 0;
			std::vector<uint8_t> body;
			std::chrono::steady_clock::time_point asked; // when it arrived
			std::chrono::milliseconds wait{0};           // for how long the plugin waits then, see asked()
		};
		void asked(Question question);
		void answerQuestions();
		void answer(const Question& question, Writer& writer) const;
		// Returns whether the parameter list changed while inactive, which replaced the mirror.
		bool applyInfo(PluginInfo info, bool keepValues);
		// Takes over the values the plugin reported after a load or an activation: changes after `since` or still
		// waiting stay, get a new number and go to the plugin; the rest take the reported values. `waiting` holds the
		// unprocessed values before `applyInfo` replaced the parameter list.
		void applyReportedValues(const std::vector<double>& values, uint64_t since,
			const std::map<uint32_t, double>& waiting, bool replaced);
		// The change number since when a load or an activation takes over reported values.
		uint64_t appliedSince() const noexcept;
		void setParams(const PluginInfo& info);
		// Takes over the values the plugin reported, but for changes after `since`, which it may not have had yet.
		void rescanValues(const std::vector<double>& values, uint64_t since);
		// The index of the parameter whose value the event sets, or nullptr.
		const uint32_t* paramOf(const Event& event) const noexcept;
		uint64_t nextChange() noexcept { return m_changes.fetch_add(1) + 1; }
		void mirror(const Event& event, uint64_t change, bool markDirty = false) noexcept; // stores its value
		// Whether the instance may lack the parameter's value: it is dirty, or changed after `processed`.
		bool unprocessed(uint32_t index, uint64_t processed) const noexcept;
		std::map<uint32_t, double> unprocessedValues(uint64_t processed) const; // [main] by id
		void markUnprocessed(Binding& binding, uint64_t processed); // under m_mutex: they go to the binding's instance
		bool has(std::string_view extension) const;
		// [audio] Sends dirty parameters before the block's own events, as many as the block has room for besides them.
		bool resync(Binding& binding, const EventList& in, uint32_t& count) noexcept;
		bool flushResync(Binding& binding); // [main] sends them to an instance that doesn't process
		// Under m_mutex, after a flush to the binding's instance: the events' values are no longer dirty if it took
		// them, unless they changed after `change`, the flush's own. The others go with the next block. Returns the
		// change it noted for them.
		uint64_t flushed(const Binding& binding, const EventList& events, uint64_t change, bool taken);
		// What became of a block: the plugin's status, Error unless it was answered in time; whether it went to the
		// host, and whether it went but its answer came too late, of which the next block's wait keeps only the
		// plugin's parameter changes and gestures (keepLate).
		struct Exchanged
		{
			ProcessStatus status = ProcessStatus::Error;
			bool sent = false;
			bool late = false;
		};
		// `patient` is how long an answer may take for a call that isn't the audio thread one, such as a flush before a
		// state is saved, which waits for late answers and the plugin to take it; zero is the audio thread's deadline.
		Exchanged exchange(Binding& binding, const Process* process, uint32_t flags, const EventList& in,
			EventList* out, std::chrono::nanoseconds patient = std::chrono::nanoseconds::zero()) noexcept;
		// Waits for the answer to block `sequence` like ipc::Connection::waitForAnswer, but first takes what late
		// answers to older blocks carry. The timeout covers all of it.
		ipc::WaitResult waitForAnswer(
			ipc::Connection& audio, uint64_t sequence, std::chrono::nanoseconds timeout) noexcept;
		// Takes what a late answer carries. False if the host broke the protocol, also with more late answers during
		// one exchange than its ring holds.
		bool keepLate(ipc::Connection& audio, const ipc::AudioBlock& answer) noexcept;
		// Stores a value of the late answer to a block sent at the change `sent`, unless a newer one is there.
		bool mirrorLate(uint32_t index, double value, uint64_t sent) noexcept;
		// [audio] Before the first block to a reloaded instance: of the late changes that wait, only the ends of
		// gestures and the values it has too stay. A gesture that the crashed one began would never end.
		void dropCrashed() noexcept;
		void missed(Binding& binding, std::chrono::steady_clock::time_point sent) noexcept;
		void keep(Binding& binding, const EventList& in) noexcept;
		bool sendEvents(ipc::Connection& audio, const EventList& events, uint32_t& count) noexcept;
		bool sendActivations(ipc::Connection& audio, uint32_t& count) noexcept;
		void sentMessage(uint64_t bytes) noexcept;
		void receivedMessage(uint64_t bytes) noexcept;
		bool readReply(Binding& binding, const ipc::AudioBlock& reply, const Process* process, EventList* out,
			ProcessStatus& status) noexcept;
		void sendTrackInfo(Binding& binding); // [main] under m_callMutex
		bool trackInfo(TrackInfo& info) const;
		bool fetchRemoteControls(Binding& binding);                               // [main] under m_callMutex
		bool replayPorts(Binding& binding, PluginInfo& info, std::string& error); // under m_callMutex
		void keepPortActive(bool input, uint32_t index, bool active) noexcept;

		const std::string m_id;
		const std::string m_path;
		const Deadlines m_deadlines;
		Host* const m_host;
		// The engine's host extensions, looked up once.
		HostParams* m_hostParams = nullptr;
		HostAudioPorts* m_hostAudioPorts = nullptr;
		HostNotePorts* m_hostNotePorts = nullptr;
		HostNoteNames* m_hostNoteNames = nullptr;
		HostState* m_hostState = nullptr;
		HostLatency* m_hostLatency = nullptr;
		HostTail* m_hostTail = nullptr;
		HostVoices* m_hostVoices = nullptr;
		HostTrackInfo* m_hostTrackInfo = nullptr;
		HostGui* m_hostGui = nullptr;
		HostContextMenu* m_hostContextMenu = nullptr;
		HostMenuPopup* m_hostMenuPopup = nullptr;
		HostPlayback* m_hostPlayback = nullptr;
		std::function<void()> m_onDestroy;

		// Serializes the slow main-thread calls, which are never meant to overlap. Lock order: after a slot's
		// m_pluginMutex; engine callbacks that read a slot (HostParams and the state/latency/tail/voices host
		// extensions) are made without it held.
		std::timed_mutex m_callMutex;
		// Guards the binding pointer, the cached info and the parameter index; never held while waiting for the host.
		mutable std::mutex m_mutex;
		std::shared_ptr<Binding> m_binding;
		Descriptor m_descriptor;
		PluginInfo m_info;
		// The last state the engine saved of the instance, for reloading it after a failure (#65), but none saved as a
		// preset. Under m_callMutex.
		std::vector<uint8_t> m_lastState;
		bool m_hasState = false;
		std::map<uint32_t, double> m_lastUnprocessed; // the values that state may lack
		// What activate() asked for last, also of a failed plugin, until deactivate(). Under m_callMutex.
		bool m_wantedActive = false;
		double m_sampleRate = 0.0;
		uint32_t m_minFrames = 0;
		uint32_t m_maxFrames = 0;
		ProcessMode m_mode = ProcessMode::Realtime; // the instance's, under m_callMutex
		// What setProcessMode() asked for last: the instance gets it when it activates, if not before.
		std::atomic<ProcessMode> m_wantedMode{ProcessMode::Realtime};
		std::atomic<uint32_t> m_tail{0};
		std::function<void()> m_onNotification;
		// The port layouts the engine configured, the last request per port, replayed on a new instance after a move
		// or a reload. Under m_callMutex.
		std::vector<AudioPortRequest> m_portRequests;
		// The audio the engine opened (openAudioSources), which every instance gets when it is created.
		std::vector<AudioSource> m_audioSources;
		bool m_editsAudio = false;
		// The musical context the engine gave (setMusicalContent), replayed on a new instance too.
		std::optional<MusicalContent> m_musicalContent;
		// The ports the engine switched, also replayed: 0 never switched, 1 off, 2 on. Inputs first, then outputs.
		// Written on the main thread and, while the plugin processes, on the audio thread.
		std::array<std::atomic<uint8_t>, size_t{2} * g_maxPorts> m_portActive{};
		// A track info change that waits for a slow call of the plugin: refresh() sends it.
		std::atomic<bool> m_trackInfoPending{false};
		// The remote control pages last read from the host, under m_mutex.
		std::vector<RemoteControlsPage> m_remoteControls;

		// The parameter mirror: ids sorted, with their index in m_info.params; values written by the audio thread and
		// read anywhere. An older value never replaces a newer one, and none gets lost. The rule for that: every change
		// of a value, by a block, a flush or the plugin, takes the next number of m_changes and notes it in
		// m_changedAt. Only a late answer's values take an older one.
		// - A value is dirty from the moment it can't go with a block until a block or an answered flush took it, and a
		//   flush clears that only if the value's number is still its own (flushed).
		// - An answered block raises m_answered to the last number, and one with audio m_processed too: a plugin may
		//   keep flushed values for its next audio, as VST3 processors do.
		// - The plugin may lack what is dirty or has a number above those. So a rescan leaves that alone, and a state
		//   may lack what is dirty or above the m_processed of before its request: a reload or a move sends that again,
		//   with the mirror's values from after the state was saved, which are never older than the state's.
		// - A load (loadState, loadPreset) and an activation take over the values the plugin reports, except changes
		//   after the request was made or that still wait to go to it: those are newer, stay in the mirror, get a new
		//   number and go to the plugin with its next block or flush. So a change by a block or a flush around a load
		//   or an activation wins over the values it reports, and those win over changes before them. A reported
		//   value that already equals the mirror's changes nothing and keeps its number, so a move does not send it
		//   again.
		// - A late answer's values are as old as its block and get its number (m_sentChanges): one that changed since
		//   stays, and the plugin's next late value replaces them (mirrorLate). That number is above the m_answered and
		//   m_processed of before the block: a rescan or a state takes them for missing until a later block is
		//   answered.
		std::vector<std::pair<uint32_t, uint32_t>> m_paramIndex;
		std::unique_ptr<std::atomic<double>[]> m_values;
		std::unique_ptr<std::atomic<bool>[]> m_dirty;
		std::unique_ptr<std::atomic<uint64_t>[]> m_changedAt;
		std::atomic<uint64_t> m_changes{0};
		std::atomic<uint64_t> m_answered{0};
		std::atomic<uint64_t> m_processed{0};
		// The plugin's texts for the values asked for since anything that a text may depend on last changed: a
		// parameter's value, the channel's info, what the plugin notified or the instance. m_textSerial counts those
		// changes.
		static constexpr size_t g_maxTexts = 4096;
		static constexpr size_t g_maxLateEvents = 512;
		std::atomic<uint64_t> m_textSerial{0};
		mutable std::mutex m_textMutex; // guards the two below
		mutable std::map<std::pair<uint32_t, double>, std::string> m_texts;
		mutable uint64_t m_textsSerial = 0; // m_textSerial when m_texts was filled
		// Whether the last value or text conversion got no answer from the host.
		mutable std::atomic<bool> m_textUnanswered{false};

		std::atomic<bool> m_restartRequested{false}; // by the plugin, since it was last activated
		// Notifications that wait for refresh(): a bit per Notification, and the rescans' flags.
		std::atomic<uint32_t> m_notifications{0};
		std::atomic<uint32_t> m_paramRescan{0};
		std::atomic<uint32_t> m_notePortRescan{0};
		// Pending HostGui calls: the resize size is width in the high 32 bits and height in the low 32 bits, 0
		// meaning none; the closed state is 0 none, 1 closed, 2 closed and destroyed.
		std::atomic<uint64_t> m_guiResize{0};
		std::atomic<uint8_t> m_guiClosed{0};
		// The frame window's outer rectangle, from Notification::GuiFrameBounds, until refresh.
		std::atomic<int32_t> m_frameX{0};
		std::atomic<int32_t> m_frameY{0};
		std::atomic<uint32_t> m_frameWidth{0};
		std::atomic<uint32_t> m_frameHeight{0};
		// Whether a press in the frame or its view waits for refresh (Notification::GuiFramePressed).
		std::atomic<bool> m_framePressed{false};
		std::vector<KeyEvent> m_keys; // keys the editor didn't handle, in order, until refresh; guarded by m_mutex
		std::vector<PlaybackRequest> m_playbacks; // HostPlayback requests until refresh; guarded by m_mutex

		std::vector<Question> m_questions; // guarded by m_mutex

		// The binding the audio thread uses: m_busy is set while it does, so the main thread knows when an old
		// binding is free. m_idled counts the blocks that ended, so a wait can't miss the short pause between two.
		std::atomic<Binding*> m_live{nullptr};
		std::atomic<bool> m_busy{false};
		std::atomic<uint64_t> m_idled{0};

		// Audio thread.
		bool m_tookBlock = false; // see tookBlock
		uint64_t m_sequence = 0;
		// m_changes when a block went out, by its sequence number. The host has two blocks at most.
		std::array<uint64_t, 4> m_sentChanges{};
		uint32_t m_flags = 0;            // ProcessFlags for the next block: Reset
		uint32_t m_lateAnswers = 0;      // the late answers the exchange under way took (keepLate)
		std::atomic<bool> m_late{false}; // the last block was late, or never sent: late answers may wait
		std::chrono::steady_clock::time_point m_lateSince; // when the first block of that run of late ones was sent
		std::chrono::steady_clock::time_point m_lastSent;  // when the last block was sent
		std::atomic<bool> m_processing{false};             // between startProcessing and stopProcessing
		std::atomic<bool> m_stopSent{false};               // the last stop's block reached the host, maybe late
		std::vector<std::byte> m_message;                  // one audio message, sent or read back
		const EventList m_noEvents;                        // the events of blocks without frames
		// The parameter changes and gestures of answers that came too late, for the next block's output events.
		EventList m_lateEvents{g_maxLateEvents};

		// The first failure and whether this instance caused it: a Failure in the low bits, g_failureCaused above them.
		std::atomic<uint8_t> m_failure{0};
		std::atomic<uint64_t> m_epoch{0};

		// The audio connection's traffic, counted on the audio thread (IpcStatistics).
		std::atomic<uint64_t> m_messagesSent{0};
		std::atomic<uint64_t> m_messagesReceived{0};
		std::atomic<uint64_t> m_blocksSent{0};
		std::atomic<uint64_t> m_blocksReceived{0};
		std::atomic<uint64_t> m_bytesSent{0};
		std::atomic<uint64_t> m_bytesReceived{0};

		std::atomic<bool> m_waylandEditor{false}; // whether the editor was created for Wayland

		// Port switches the engine asked for while the plugin processes. Only the audio thread touches them: it
		// queues them and sends them with its next block, so they never cross on their own.
		std::atomic<bool> m_activatable{false}; // AudioPortsActivation, cached for the audio thread
		struct PendingActivation
		{
			bool input = false;
			uint32_t index = 0;
			bool active = false;
		};
		std::array<PendingActivation, 8> m_activations{};
		uint32_t m_activationCount = 0; // audio thread only
	};
}
