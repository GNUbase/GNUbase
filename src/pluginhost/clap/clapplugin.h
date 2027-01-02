// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/clap/lowlatency.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "pluginhost/noteconverter.h"

#ifdef GNUBASE_PLUGINHOST_ARA
#include "pluginhost/ara/aradocument.h"

#include <ARA_API/ARACLAP.h>
#endif
#include <clap/clap.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace gnubase::pluginhost::clap
{
	// A plugin file's initialized entry, and the library that holds its code. Its factory and every plugin it made
	// share it, so the entry is deinitialized and the library unloaded once the last of them is gone.
	class Module
	{
	public:
		// [main] Calls the entry's init with the path. `library` unloads the library when the module goes; null for an
		// entry that is already in memory. Throws std::runtime_error if the entry refuses or has no plugin factory.
		Module(std::shared_ptr<void> library, const clap_plugin_entry_t& entry, const std::string& path);
		~Module();
		Module(const Module&) = delete;
		Module& operator=(const Module&) = delete;
		Module(Module&&) = delete;
		Module& operator=(Module&&) = delete;

		const clap_plugin_factory_t& factory() const { return *m_factory; }
		const clap_preset_discovery_factory_t* presetDiscoveryFactory() const { return m_presetDiscovery; }

	private:
		std::shared_ptr<void> m_library; // released after the entry's deinit
		const clap_plugin_entry_t& m_entry;
		const clap_plugin_factory_t* m_factory = nullptr;
		const clap_preset_discovery_factory_t* m_presetDiscovery = nullptr;
	};

	// One CLAP plugin as a GNUbase plugin (docs/plugin-api.md, "Format mapping"). The mapping is thin, since the plugin
	// API is modeled on CLAP:
	// - The lifecycle, process status, audio ports, note ports and their dialects, parameter infos, plain values,
	//   modulation, the state stream, latency and tail are CLAP's own.
	// - Events are converted both ways as they are: notes, note expressions, parameter values and modulation with
	//   their note match, gestures, MIDI 1.0, MIDI 2.0 and system exclusive messages. The first transport segment is
	//   the block's transport, each further one a transport event at its offset.
	// - It is the plugin's clap_host_t, with thread-check (the main thread is the thread that made the instance, the
	//   audio thread whichever runs one of its [audio] calls), params, latency, tail, voice-info, state, audio-ports,
	//   note-ports, context menus and track info. What the plugin asks for is passed on to the plugin::Host and its
	//   extensions; a call the plugin makes on another thread than CLAP allows is deferred to the main thread, through
	//   Host::requestCallback.
	class ClapPlugin final : public plugin::Plugin,
#ifdef GNUBASE_PLUGINHOST_ARA
							 public plugin::RandomAccess,
#endif
							 public plugin::AudioPorts,
							 public plugin::ConfigurableAudioPorts,
							 public plugin::AudioPortsActivation,
							 public plugin::NotePorts,
							 public plugin::Params,
							 public plugin::State,
							 public plugin::Presets,
							 public plugin::Latency,
							 public plugin::Tail,
							 public plugin::Voices,
							 public plugin::Render,
							 public plugin::NoteNames,
							 public plugin::RemoteControls,
							 public plugin::ContextMenu,
							 public plugin::MenuPopup,
							 public plugin::Gui,
							 public plugin::Timers,
							 public plugin::FileDescriptors,
							 public plugin::TrackInfoListener,
							 public plugin::LowLatency
	{
	public:
		// [main] The thread it is created on is its main thread. Creates the CLAP plugin, which init() initializes.
		ClapPlugin(std::shared_ptr<const Module> module, plugin::Descriptor descriptor, plugin::Host& host);
		~ClapPlugin() override;
		ClapPlugin(const ClapPlugin&) = delete;
		ClapPlugin& operator=(const ClapPlugin&) = delete;
		ClapPlugin(ClapPlugin&&) = delete;
		ClapPlugin& operator=(ClapPlugin&&) = delete;

		// Whether the factory made the CLAP plugin.
		bool created() const { return m_plugin != nullptr; }

		// Plugin
		const plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override;
		bool setProcessMode(plugin::ProcessMode mode) override;
		bool activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) override;
		void deactivate() override;
		bool startProcessing() noexcept override;
		void stopProcessing() noexcept override;
		void reset() noexcept override;
		plugin::ProcessStatus process(const plugin::Process& process) noexcept override;
		void* extension(std::string_view id) override;
		void onMainThread() override;

		// AudioPorts
		uint32_t audioPortCount(bool input) const override;
		bool audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const override;
		// Whether every audio port takes 64-bit samples.
		bool supportsDoublePrecision() const;
		// ConfigurableAudioPorts
		bool applyAudioPortRequests(const std::vector<plugin::AudioPortRequest>& requests) override;
		// AudioPortsActivation
		bool audioPortsActivatableWhileProcessing() const override;
		bool setAudioPortActive(bool input, uint32_t index, bool active) override;
		bool setAudioPortActiveWhileProcessing(bool input, uint32_t index, bool active) noexcept override;
		// NotePorts
		uint32_t notePortCount(bool input) const override;
		bool notePortInfo(bool input, uint32_t index, plugin::NotePortInfo& info) const override;
		// Params
		uint32_t paramCount() const override;
		bool paramInfo(uint32_t index, plugin::ParamInfo& info) const override;
		bool paramValue(uint32_t param, double& value) const override;
		bool paramValueToText(uint32_t param, double value, std::string& text) const override;
		bool paramTextToValue(uint32_t param, std::string_view text, double& value) const override;
		bool paramChangesInterpolated() const override { return false; }
		void flushParams(const plugin::EventList& in, plugin::EventList& out) noexcept override;
		// State: the plugin's own state stream, with the context if it has the state-context extension.
		bool saveState(std::vector<uint8_t>& data, plugin::StateContext context) override;
		bool loadState(const uint8_t* data, size_t size, plugin::StateContext context) override;
		// Presets: the file's preset discovery providers and loading one with the preset-load extension.
		std::vector<plugin::PresetInfo> presets() override;
		bool loadPreset(const plugin::PresetInfo& preset) override;
		// Latency, Tail, Voices, Render
		uint32_t latency() const override;
		uint32_t tail() const noexcept override;
		bool voiceInfo(plugin::VoiceInfo& info) const override;
		bool hasHardRealtimeRequirement() const override;
		// NoteNames, RemoteControls, ContextMenu
		std::vector<plugin::NoteName> noteNames() override;
		std::vector<plugin::RemoteControlsPage> remoteControlsPages() override;
		bool populateContextMenu(uint32_t param, std::vector<plugin::MenuItem>& items) override;
		bool performContextMenuAction(uint32_t param, uint32_t action) override;
		// MenuPopup: the plugin's entries in the popup are those of its ContextMenu. guiDestroy drops an open popup.
		void hostMenuClosed(uint32_t popup, bool chosen, uint32_t action) noexcept override;
		// Gui: floating editors, and embedded ones where the host process has frame windows for them (not on Wayland,
		// for which CLAP has none).
		bool guiIsApiSupported(plugin::WindowApi api, bool floating) const override;
		bool guiCreate(plugin::WindowApi api, bool floating) override;
		void guiDestroy() override;
		bool guiSetScale(double scale) override;
		bool guiSize(uint32_t& width, uint32_t& height) const override;
		bool guiCanResize() const override;
		bool guiAdjustSize(uint32_t& width, uint32_t& height) const override;
		bool guiSetSize(uint32_t width, uint32_t height) override;
		bool guiSetParent(const plugin::WindowHandle& parent) override;
		bool guiSetTransient(const plugin::WindowHandle& owner) override;
		bool guiShow() override;
		bool guiHide() override;
#ifdef GNUBASE_PLUGINHOST_ARA
		// RandomAccess: the plugin's ARA extension
		bool openAudioSources(const std::vector<plugin::AudioSource>& sources, bool editing) override;
		bool setMusicalContent(const plugin::MusicalContent& content) override;
#endif

		// Timers, FileDescriptors: the host process's main thread calls these for what the plugin registered.
		void timerFired(uint32_t timerId) noexcept override;
		void fileDescriptorReady(int fd, uint32_t flags) noexcept override;
		// TrackInfoListener: the channel's info changed, which the plugin reads through clap_host_track_info.
		void trackInfoChanged() override;
		// LowLatency: GNUbase's own CLAP extension (plugin/clap/lowlatency.h), for plugins that opt in.
		bool setLowLatency(bool enabled) override;
		bool lowLatency() const override;

		// clap_host_t's callbacks and extensions, for the plugin; ClapPlugin::host(clapHost) is the adapter.
		static ClapPlugin& host(const clap_host_t* clapHost) { return *static_cast<ClapPlugin*>(clapHost->host_data); }
		const void* hostExtension(const char* id) const;
		bool isMainThread() const noexcept { return std::this_thread::get_id() == m_mainThread; }
		bool isAudioThread() const noexcept;
		void requestRestart() noexcept;
		void requestProcess() noexcept;
		void requestCallback() noexcept;
		void rescanParams(uint32_t flags) noexcept;
		void requestParamFlush() noexcept;
		void latencyChanged() noexcept;
		void tailChanged() noexcept;
		void voiceInfoChanged() noexcept;
		void markStateDirty() noexcept;
		void rescanAudioPorts(uint32_t flags) noexcept;
		void rescanNotePorts(uint32_t flags) noexcept;
		void noteNamesChanged() noexcept;
		void presetLoaded() noexcept;
		void presetError() noexcept {}
		// The CLAP host extensions take the clap_host_t; the adapter passes the registration to its host's extensions.
		bool registerTimer(uint32_t periodMs, clap_id& timerId) noexcept;
		bool unregisterTimer(clap_id timerId) noexcept;
		bool registerFileDescriptor(int fd, clap_posix_fd_flags_t flags) noexcept;
		bool modifyFileDescriptor(int fd, clap_posix_fd_flags_t flags) noexcept;
		bool unregisterFileDescriptor(int fd) noexcept;
		bool requestGuiResize(uint32_t width, uint32_t height) noexcept;
		bool requestGuiShow() noexcept;
		bool requestGuiHide() noexcept;
		void guiClosed(bool destroyed) noexcept;
		bool hostMenuPopulate(
			const clap_context_menu_target_t* target, const clap_context_menu_builder_t* builder) noexcept;
		bool hostMenuPerform(const clap_context_menu_target_t* target, uint32_t action) noexcept;
		bool hostMenuCanPopup() const noexcept;
		bool hostMenuPopup(const clap_context_menu_target_t* target, int32_t x, int32_t y) noexcept;
		bool trackInfo(clap_track_info_t& info) const noexcept;
		void log(clap_log_severity severity, const char* message) const noexcept;

	private:
		// An input event for the plugin, in CLAP's layout.
		union InEvent
		{
			clap_event_header_t header;
			clap_event_note_t note;
			clap_event_note_expression_t expression;
			clap_event_param_value_t value;
			clap_event_param_mod_t mod;
			clap_event_transport_t transport;
			clap_event_midi_t midi;
			clap_event_midi_sysex_t sysex;
			clap_event_midi2_t midi2;
		};

		// What the plugin asked for on a thread where CLAP doesn't allow it, for the main thread.
		enum Deferred : uint8_t
		{
			DeferredLatency = 1,
			DeferredTail = 2,
			DeferredDirty = 4,
			DeferredGuiShow = 8,
			DeferredGuiHide = 16,
			DeferredVoiceInfo = 32,
			DeferredNoteNames = 64,
		};

		// A note input port: whether it takes MIDI 2.0 packets, and what turns its notes into MIDI if it takes no
		// notes.
		struct NoteInput
		{
			bool midi2 = false;
			std::optional<NoteConverter> converter;
		};

		// While an [audio] call runs: the calling thread is the instance's audio thread.
		class AudioScope;

		void defer(uint32_t what) noexcept;
		void readParamCookies();
		void* cookieOf(uint32_t param) const noexcept;
		// [audio or main] Converts the events and transport segments for the plugin, in order of their offsets.
		void fillInput(const plugin::EventList& events, const plugin::TransportSegment* segments, uint32_t segmentCount,
			bool paramsOnly) noexcept;
		void addEvent(const plugin::Event& event, const plugin::EventList& list) noexcept;
		void addTransport(const plugin::TransportSegment& segment) noexcept;
		void toClapTransport(const plugin::TransportSegment& segment, clap_event_transport_t& transport) const noexcept;
		bool takeOutput(const clap_event_header_t& event) noexcept;
		static int16_t notePort(int16_t port) noexcept;
		// Asks for the note input ports' dialects, which stay the same while the plugin is active.
		void readNoteInputs();
		// The port that an event with this note port goes to, or null if the plugin has none.
		NoteInput* noteInput(int16_t port) noexcept;

		std::shared_ptr<const Module> m_module; // keeps the plugin's code loaded
		plugin::Descriptor m_descriptor;
		plugin::Host& m_host;
		const std::thread::id m_mainThread = std::this_thread::get_id();
		plugin::HostParams* m_hostParams = nullptr;
		plugin::HostLatency* m_hostLatency = nullptr;
		plugin::HostTail* m_hostTail = nullptr;
		plugin::HostVoices* m_hostVoices = nullptr;
		plugin::HostState* m_hostState = nullptr;
		plugin::HostAudioPorts* m_hostAudioPorts = nullptr;
		plugin::HostNotePorts* m_hostNotePorts = nullptr;
		plugin::HostNoteNames* m_hostNoteNames = nullptr;
		plugin::HostGui* m_hostGui = nullptr;
		plugin::HostContextMenu* m_hostContextMenu = nullptr;
		plugin::HostMenuPopup* m_hostMenuPopup = nullptr;
		plugin::HostPlayback* m_hostPlayback = nullptr;
		uint32_t m_popup = 0;                      // the open popup (popUpHostMenu); 0: none
		uint32_t m_popupParam = plugin::g_noParam; // what it is for
		plugin::HostTimers* m_hostTimers = nullptr;
		plugin::HostFileDescriptors* m_hostFileDescriptors = nullptr;
		plugin::HostTrackInfo* m_hostTrackInfo = nullptr;

		clap_host_t m_clapHost{};
		const clap_plugin_t* m_plugin = nullptr;
		bool m_initialized = false;
		const clap_plugin_audio_ports_t* m_audioPorts = nullptr;
		const clap_plugin_configurable_audio_ports_t* m_configurablePorts = nullptr;
		const clap_plugin_audio_ports_activation_t* m_portActivation = nullptr;
		const clap_plugin_surround_t* m_surround = nullptr;
		const clap_plugin_ambisonic_t* m_ambisonic = nullptr;
		const clap_plugin_note_ports_t* m_notePorts = nullptr;
		const clap_plugin_params_t* m_params = nullptr;
		const clap_plugin_state_t* m_state = nullptr;
		const clap_plugin_state_context_t* m_stateContext = nullptr;
		const clap_plugin_preset_load_t* m_presetLoad = nullptr;
		const clap_plugin_latency_t* m_latency = nullptr;
		const clap_plugin_tail_t* m_tail = nullptr;
		const clap_plugin_voice_info_t* m_voiceInfo = nullptr;
		const clap_plugin_render_t* m_render = nullptr;
		const clap_plugin_note_name_t* m_noteNames = nullptr;
		const clap_plugin_remote_controls_t* m_remoteControls = nullptr;
		const clap_plugin_context_menu_t* m_contextMenu = nullptr;
		const clap_plugin_gui_t* m_gui = nullptr;
		const clap_plugin_timer_support_t* m_timerSupport = nullptr;
		const clap_plugin_posix_fd_support_t* m_fdSupport = nullptr;
		const clap_plugin_track_info_t* m_trackInfo = nullptr;
		const clap_plugin_gnubase_low_latency_t* m_lowLatency = nullptr;
#ifdef GNUBASE_PLUGINHOST_ARA
		const clap_ara_plugin_extension_t* m_ara = nullptr;
		std::unique_ptr<ara::Document> m_araDocument; // once openAudioSources gave the plugin its audio
#endif

		// Parameter ids and their cookies, sorted by id: read on the main thread after init and after a rescan of all
		// parameters, which happens only while the plugin is inactive.
		std::vector<std::pair<uint32_t, void*>> m_cookies;

		bool m_active = false;
		std::atomic<bool> m_processing{false};
		std::atomic<bool> m_activatableWhileProcessing{false}; // asked on the main thread in activate()
		std::vector<NoteInput> m_noteInputs;
		plugin::EventList m_converted; // what a port's converter makes of one event; no memory without converters
		double m_sampleRate = 0.0;
		std::vector<clap_audio_buffer_t> m_inputs;
		std::vector<clap_audio_buffer_t> m_outputs;

		// The events of a block or a flush, allocated once.
		std::vector<InEvent> m_in;
		uint32_t m_inCount = 0;
		clap_input_events_t m_inEvents{};
		clap_output_events_t m_outEvents{};
		plugin::EventList* m_out = nullptr; // where the plugin's output events go during a call

		std::atomic<bool> m_callback{false}; // the plugin asked for on_main_thread
		std::atomic<uint32_t> m_deferred{0}; // Deferred bits
		std::atomic<uint32_t> m_paramRescan{0};
		std::atomic<uint32_t> m_audioPortRescan{0};
		std::atomic<uint32_t> m_notePortRescan{0};
		// Pending clap_host_gui calls from another thread: the resize size is width in the high 32 bits and height
		// in the low 32 bits, 0 meaning none; the closed state is 0 none, 1 closed, 2 closed and destroyed.
		std::atomic<uint64_t> m_guiResize{0};
		std::atomic<uint8_t> m_guiClosed{0};
		bool m_guiCreated = false;
		bool m_guiFloating = false;
		bool embedded() const { return m_gui != nullptr && m_guiCreated && !m_guiFloating; }
	};
}
