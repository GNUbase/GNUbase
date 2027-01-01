// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/extensions.h"
#include "plugin/plugin.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>

// A Plugin that checks every call against the thread tags and the lifecycle of plugin.h before passing it on. Hosts
// wrap plugins in it in debug builds: the engine around every plugin of a slot, the plugin host process around every
// adapter (docs/plugin-api.md, "Threading rules"). A call on the wrong thread or in the wrong state is reported and
// not passed on: it returns false, ProcessStatus::Error or nullptr instead. Every extension of the API is checked the
// same way and returned from extension() in place of the plugin's own.
namespace gnubase::plugin
{
	class CheckedPlugin final : public Plugin,
								public AudioPorts,
								public ConfigurableAudioPorts,
								public AudioPortsActivation,
								public NotePorts,
								public NoteNames,
								public Params,
								public State,
								public Presets,
								public Latency,
								public Tail,
								public Render,
								public KeySwitches,
								public NoteExpressions,
								public Voices,
								public ContextMenu,
								public MenuPopup,
								public RemoteControls,
								public Gui,
								public TrackInfoListener,
								public LowLatency
	{
	public:
		enum class Lifecycle : uint8_t
		{
			Created,
			Inactive,
			Active,
			Processing,
		};

		// Called for every violation, on the thread of the call; it must be real-time safe. The message is a literal.
		using ViolationHandler = void (*)(const char* message, void* context) noexcept;

		// `threads` says which thread a call is on; the host's ThreadCheck. It must outlive the wrapper.
		CheckedPlugin(std::unique_ptr<Plugin> plugin, const ThreadCheck& threads, ViolationHandler handler = nullptr,
			void* context = nullptr)
			: m_plugin(std::move(plugin)), m_threads(threads), m_handler(handler), m_context(context)
		{
		}

		~CheckedPlugin() override
		{
			if (!m_threads.isMainThread())
				violation("Plugin destroyed: not on the main thread");
			else if (m_lifecycle != Lifecycle::Created && m_lifecycle != Lifecycle::Inactive)
				violation("Plugin destroyed: still active");
		}

		CheckedPlugin(const CheckedPlugin&) = delete;
		CheckedPlugin& operator=(const CheckedPlugin&) = delete;
		CheckedPlugin(CheckedPlugin&&) = delete;
		CheckedPlugin& operator=(CheckedPlugin&&) = delete;

		Lifecycle lifecycle() const noexcept { return m_lifecycle; }
		// The violations so far, and the message of the last one (nullptr if there was none).
		uint32_t violations() const noexcept { return m_violations; }
		const char* lastViolation() const noexcept { return m_lastViolation; }
		Plugin& wrapped() noexcept { return *m_plugin; }

		const Descriptor& descriptor() const override { return m_plugin->descriptor(); }

		bool init() override
		{
			if (!onMain("Plugin::init: not on the main thread") ||
				!in(Lifecycle::Created, "Plugin::init: called twice"))
				return false;
			if (!m_plugin->init())
				return false;
			m_lifecycle = Lifecycle::Inactive;
			return true;
		}

		bool setProcessMode(ProcessMode mode) override
		{
			if (!onMain("Plugin::setProcessMode: not on the main thread") ||
				!in(Lifecycle::Inactive, "Plugin::setProcessMode: not inactive"))
				return false;
			return m_plugin->setProcessMode(mode);
		}

		bool activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames) override
		{
			if (!onMain("Plugin::activate: not on the main thread") ||
				!in(Lifecycle::Inactive, "Plugin::activate: not inactive"))
				return false;
			if (minFrames > maxFrames || maxFrames == 0)
			{
				violation("Plugin::activate: no valid block size");
				return false;
			}
			if (!m_plugin->activate(sampleRate, minFrames, maxFrames))
				return false;
			m_lifecycle = Lifecycle::Active;
			return true;
		}

		void deactivate() override
		{
			if (!onMain("Plugin::deactivate: not on the main thread") ||
				!in(Lifecycle::Active, "Plugin::deactivate: not active, or still processing"))
				return;
			m_plugin->deactivate();
			m_lifecycle = Lifecycle::Inactive;
		}

		bool startProcessing() noexcept override
		{
			if (!onAudio("Plugin::startProcessing: not on an audio thread") ||
				!in(Lifecycle::Active, "Plugin::startProcessing: not active, or already processing"))
				return false;
			if (!m_plugin->startProcessing())
				return false;
			m_lifecycle = Lifecycle::Processing;
			return true;
		}

		void stopProcessing() noexcept override
		{
			if (!onAudio("Plugin::stopProcessing: not on an audio thread") ||
				!in(Lifecycle::Processing, "Plugin::stopProcessing: not processing"))
				return;
			m_plugin->stopProcessing();
			m_lifecycle = Lifecycle::Active;
		}

		void reset() noexcept override
		{
			if (!onAudio("Plugin::reset: not on an audio thread"))
				return;
			const Lifecycle lifecycle = m_lifecycle;
			if (lifecycle != Lifecycle::Active && lifecycle != Lifecycle::Processing)
			{
				violation("Plugin::reset: not active");
				return;
			}
			(*m_plugin).reset(); // the plugin's reset, not the pointer's
		}

		ProcessStatus process(const Process& process) noexcept override
		{
			if (!onAudio("Plugin::process: not on an audio thread") ||
				!in(Lifecycle::Processing, "Plugin::process: not processing"))
				return ProcessStatus::Error;
			return m_plugin->process(process);
		}

		void* extension(std::string_view id) override
		{
			if (!onMain("Plugin::extension: not on the main thread") || !initialized("Plugin::extension: before init"))
				return nullptr;
			void* wrapped = m_plugin->extension(id);
			if (wrapped == nullptr)
				return nullptr;
			if (void* checked = provide<AudioPorts, ConfigurableAudioPorts, AudioPortsActivation, NotePorts, NoteNames,
					Params, State, Presets, Latency, Tail, Render, KeySwitches, Voices, ContextMenu, MenuPopup,
					RemoteControls, Gui, TrackInfoListener, LowLatency, NoteExpressions>(this, id))
				return checked;
			return wrapped;
		}

		// AudioPorts
		uint32_t audioPortCount(bool input) const override
		{
			const auto* ports =
				checked<AudioPorts>("AudioPorts::audioPortCount: not on the main thread or before init");
			return ports != nullptr ? ports->audioPortCount(input) : 0;
		}

		bool audioPortInfo(bool input, uint32_t index, AudioPortInfo& info) const override
		{
			const auto* ports = checked<AudioPorts>("AudioPorts::audioPortInfo: not on the main thread or before init");
			return ports != nullptr && ports->audioPortInfo(input, index, info);
		}

		// NotePorts
		uint32_t notePortCount(bool input) const override
		{
			const auto* ports = checked<NotePorts>("NotePorts::notePortCount: not on the main thread or before init");
			return ports != nullptr ? ports->notePortCount(input) : 0;
		}

		bool notePortInfo(bool input, uint32_t index, NotePortInfo& info) const override
		{
			const auto* ports = checked<NotePorts>("NotePorts::notePortInfo: not on the main thread or before init");
			return ports != nullptr && ports->notePortInfo(input, index, info);
		}

		// NoteNames
		std::vector<NoteName> noteNames() override
		{
			auto* names = checked<NoteNames>("NoteNames::noteNames: not on the main thread or before init");
			return names != nullptr ? names->noteNames() : std::vector<NoteName>{};
		}

		// Render
		bool hasHardRealtimeRequirement() const override
		{
			const auto* render =
				checked<Render>("Render::hasHardRealtimeRequirement: not on the main thread or before init");
			return render != nullptr && render->hasHardRealtimeRequirement();
		}

		// Params
		uint32_t paramCount() const override
		{
			const auto* params = checked<Params>("Params::paramCount: not on the main thread or before init");
			return params != nullptr ? params->paramCount() : 0;
		}

		bool paramInfo(uint32_t index, ParamInfo& info) const override
		{
			const auto* params = checked<Params>("Params::paramInfo: not on the main thread or before init");
			return params != nullptr && params->paramInfo(index, info);
		}

		bool paramValue(uint32_t param, double& value) const override
		{
			const auto* params = checked<Params>("Params::paramValue: not on the main thread or before init");
			return params != nullptr && params->paramValue(param, value);
		}

		bool paramValueToText(uint32_t param, double value, std::string& text) const override
		{
			const auto* params = checked<Params>("Params::paramValueToText: not on the main thread or before init");
			return params != nullptr && params->paramValueToText(param, value, text);
		}

		bool paramTextToValue(uint32_t param, std::string_view text, double& value) const override
		{
			const auto* params = checked<Params>("Params::paramTextToValue: not on the main thread or before init");
			return params != nullptr && params->paramTextToValue(param, text, value);
		}

		bool paramChangesInterpolated() const override
		{
			const auto* params =
				checked<Params>("Params::paramChangesInterpolated: not on the main thread or before init");
			return params != nullptr && params->paramChangesInterpolated();
		}

		void flushParams(const EventList& in, EventList& out) noexcept override
		{
			const Lifecycle lifecycle = m_lifecycle.load();
			if (lifecycle == Lifecycle::Processing)
			{
				if (!onAudio("Params::flushParams: not on an audio thread") ||
					!initialized("Params::flushParams: before init"))
					return;
			}
			else if (!onMain("Params::flushParams: not on the main thread") ||
				!initialized("Params::flushParams: before init"))
			{
				return;
			}
			if (auto* params = plugin::extension<Params>(*m_plugin))
				params->flushParams(in, out);
		}

		// State
		bool saveState(std::vector<uint8_t>& data, StateContext context) override
		{
			auto* state = checked<State>("State::saveState: not on the main thread or before init");
			return state != nullptr && state->saveState(data, context);
		}

		bool loadState(const uint8_t* data, size_t size, StateContext context) override
		{
			auto* state = checked<State>("State::loadState: not on the main thread or before init");
			return state != nullptr && state->loadState(data, size, context);
		}

		// Presets
		std::vector<PresetInfo> presets() override
		{
			auto* presets = checked<Presets>("Presets::presets: not on the main thread or before init");
			return presets != nullptr ? presets->presets() : std::vector<PresetInfo>{};
		}

		bool loadPreset(const PresetInfo& preset) override
		{
			auto* presets = checked<Presets>("Presets::loadPreset: not on the main thread or before init");
			return presets != nullptr && presets->loadPreset(preset);
		}

		// Latency, Tail
		uint32_t latency() const override
		{
			const auto* extension =
				activeChecked<Latency>("Latency::latency: not on the main thread, not active or before init");
			return extension != nullptr ? extension->latency() : 0;
		}

		uint32_t tail() const noexcept override
		{
			const char* message = "Tail::tail: not on the main or audio thread, or before init";
			if (!m_threads.isMainThread() && !m_threads.isAudioThread())
			{
				violation(message);
				return 0;
			}
			if (!initialized(message))
				return 0;
			const auto* extension = plugin::extension<Tail>(*m_plugin);
			return extension != nullptr ? extension->tail() : 0;
		}

		// KeySwitches
		std::vector<KeySwitch> keySwitches() override
		{
			auto* keys = checked<KeySwitches>("KeySwitches::keySwitches: not on the main thread or before init");
			return keys != nullptr ? keys->keySwitches() : std::vector<KeySwitch>{};
		}

		// NoteExpressions
		std::vector<NoteExpressionInfo> noteExpressions(uint32_t port, uint32_t channel) override
		{
			auto* expressions =
				checked<NoteExpressions>("NoteExpressions::noteExpressions: not on the main thread or before init");
			return expressions != nullptr ? expressions->noteExpressions(port, channel)
										  : std::vector<NoteExpressionInfo>{};
		}

		// ConfigurableAudioPorts
		bool applyAudioPortRequests(const std::vector<AudioPortRequest>& requests) override
		{
			if (!onMain("ConfigurableAudioPorts::applyAudioPortRequests: not on the main thread") ||
				!in(Lifecycle::Inactive, "ConfigurableAudioPorts::applyAudioPortRequests: not inactive"))
				return false;
			auto* ports = plugin::extension<ConfigurableAudioPorts>(*m_plugin);
			return ports != nullptr && ports->applyAudioPortRequests(requests);
		}

		// AudioPortsActivation
		bool audioPortsActivatableWhileProcessing() const override
		{
			const auto* activation = checked<AudioPortsActivation>(
				"AudioPortsActivation::audioPortsActivatableWhileProcessing: not on the main thread or before init");
			return activation != nullptr && activation->audioPortsActivatableWhileProcessing();
		}

		bool setAudioPortActive(bool input, uint32_t index, bool active) override
		{
			if (!onMain("AudioPortsActivation::setAudioPortActive: not on the main thread") ||
				!in(Lifecycle::Inactive, "AudioPortsActivation::setAudioPortActive: not inactive"))
				return false;
			auto* activation = plugin::extension<AudioPortsActivation>(*m_plugin);
			return activation != nullptr && activation->setAudioPortActive(input, index, active);
		}

		bool setAudioPortActiveWhileProcessing(bool input, uint32_t index, bool active) noexcept override
		{
			if (!onAudio("AudioPortsActivation::setAudioPortActiveWhileProcessing: not on an audio thread") ||
				!isActive("AudioPortsActivation::setAudioPortActiveWhileProcessing: not active"))
				return false;
			auto* activation = plugin::extension<AudioPortsActivation>(*m_plugin);
			return activation != nullptr && activation->setAudioPortActiveWhileProcessing(input, index, active);
		}

		// Voices
		bool voiceInfo(VoiceInfo& info) const override
		{
			const auto* voices =
				activeChecked<Voices>("Voices::voiceInfo: not on the main thread, not active or before init");
			return voices != nullptr && voices->voiceInfo(info);
		}

		// ContextMenu
		bool populateContextMenu(uint32_t param, std::vector<MenuItem>& items) override
		{
			auto* menu =
				checked<ContextMenu>("ContextMenu::populateContextMenu: not on the main thread or before init");
			return menu != nullptr && menu->populateContextMenu(param, items);
		}

		bool performContextMenuAction(uint32_t param, uint32_t action) override
		{
			auto* menu =
				checked<ContextMenu>("ContextMenu::performContextMenuAction: not on the main thread or before init");
			return menu != nullptr && menu->performContextMenuAction(param, action);
		}

		// MenuPopup
		void hostMenuClosed(uint32_t popup, bool chosen, uint32_t action) noexcept override
		{
			auto* menu = checked<MenuPopup>("MenuPopup::hostMenuClosed: not on the main thread or before init");
			if (menu != nullptr)
				menu->hostMenuClosed(popup, chosen, action);
		}

		// RemoteControls
		std::vector<RemoteControlsPage> remoteControlsPages() override
		{
			auto* controls =
				checked<RemoteControls>("RemoteControls::remoteControlsPages: not on the main thread or before init");
			return controls != nullptr ? controls->remoteControlsPages() : std::vector<RemoteControlsPage>{};
		}

		// Gui
		bool guiIsApiSupported(WindowApi api, bool floating) const override
		{
			const auto* gui = checked<Gui>("Gui::guiIsApiSupported: not on the main thread or before init");
			return gui != nullptr && gui->guiIsApiSupported(api, floating);
		}

		bool guiCreate(WindowApi api, bool floating) override
		{
			auto* gui = checked<Gui>("Gui::guiCreate: not on the main thread or before init");
			return gui != nullptr && gui->guiCreate(api, floating);
		}

		void guiDestroy() override
		{
			auto* gui = checked<Gui>("Gui::guiDestroy: not on the main thread or before init");
			if (gui != nullptr)
				gui->guiDestroy();
		}

		bool guiSetScale(double scale) override
		{
			auto* gui = checked<Gui>("Gui::guiSetScale: not on the main thread or before init");
			return gui != nullptr && gui->guiSetScale(scale);
		}

		bool guiSize(uint32_t& width, uint32_t& height) const override
		{
			const auto* gui = checked<Gui>("Gui::guiSize: not on the main thread or before init");
			return gui != nullptr && gui->guiSize(width, height);
		}

		bool guiCanResize() const override
		{
			const auto* gui = checked<Gui>("Gui::guiCanResize: not on the main thread or before init");
			return gui != nullptr && gui->guiCanResize();
		}

		bool guiAdjustSize(uint32_t& width, uint32_t& height) const override
		{
			const auto* gui = checked<Gui>("Gui::guiAdjustSize: not on the main thread or before init");
			return gui != nullptr && gui->guiAdjustSize(width, height);
		}

		bool guiSetSize(uint32_t width, uint32_t height) override
		{
			auto* gui = checked<Gui>("Gui::guiSetSize: not on the main thread or before init");
			return gui != nullptr && gui->guiSetSize(width, height);
		}

		bool guiSetParent(const WindowHandle& parent) override
		{
			auto* gui = checked<Gui>("Gui::guiSetParent: not on the main thread or before init");
			return gui != nullptr && gui->guiSetParent(parent);
		}

		bool guiSetTransient(const WindowHandle& owner) override
		{
			auto* gui = checked<Gui>("Gui::guiSetTransient: not on the main thread or before init");
			return gui != nullptr && gui->guiSetTransient(owner);
		}

		bool guiShow() override
		{
			auto* gui = checked<Gui>("Gui::guiShow: not on the main thread or before init");
			return gui != nullptr && gui->guiShow();
		}

		bool guiHide() override
		{
			auto* gui = checked<Gui>("Gui::guiHide: not on the main thread or before init");
			return gui != nullptr && gui->guiHide();
		}

		// TrackInfoListener
		void trackInfoChanged() override
		{
			auto* listener = checked<TrackInfoListener>(
				"TrackInfoListener::trackInfoChanged: not on the main thread or before init");
			if (listener != nullptr)
				listener->trackInfoChanged();
		}

		// LowLatency
		bool setLowLatency(bool enabled) override
		{
			if (!onMain("LowLatency::setLowLatency: not on the main thread") ||
				!in(Lifecycle::Inactive, "LowLatency::setLowLatency: not inactive"))
				return false;
			auto* low = plugin::extension<LowLatency>(*m_plugin);
			return low != nullptr && low->setLowLatency(enabled);
		}

		bool lowLatency() const override
		{
			const auto* low = checked<LowLatency>("LowLatency::lowLatency: not on the main thread or before init");
			return low != nullptr && low->lowLatency();
		}

		void onMainThread() override
		{
			if (!onMain("Plugin::onMainThread: not on the main thread") ||
				!initialized("Plugin::onMainThread: before init"))
				return;
			m_plugin->onMainThread();
		}

	private:
		// The wrapped plugin's extension, if the call is allowed.
		template <typename Ext> Ext* checked(const char* message) const
		{
			if (!onMain(message) || !initialized(message))
				return nullptr;
			return plugin::extension<Ext>(*m_plugin);
		}

		// The wrapped plugin's extension, if the call is on the main thread, after init and while active.
		template <typename Ext> Ext* activeChecked(const char* message) const
		{
			if (!onMain(message) || !initialized(message))
				return nullptr;
			return isActive(message) ? plugin::extension<Ext>(*m_plugin) : nullptr;
		}

		bool isActive(const char* message) const noexcept
		{
			const Lifecycle lifecycle = m_lifecycle.load();
			if (lifecycle == Lifecycle::Active || lifecycle == Lifecycle::Processing)
				return true;
			violation(message);
			return false;
		}

		void violation(const char* message) const noexcept
		{
			m_violations.fetch_add(1);
			m_lastViolation.store(message);
			if (m_handler != nullptr)
				m_handler(message, m_context);
		}

		bool onMain(const char* message) const noexcept
		{
			if (m_threads.isMainThread())
				return true;
			violation(message);
			return false;
		}

		bool onAudio(const char* message) const noexcept
		{
			if (m_threads.isAudioThread())
				return true;
			violation(message);
			return false;
		}

		bool in(Lifecycle lifecycle, const char* message) const noexcept
		{
			if (m_lifecycle == lifecycle)
				return true;
			violation(message);
			return false;
		}

		bool initialized(const char* message) const noexcept
		{
			if (m_lifecycle != Lifecycle::Created)
				return true;
			violation(message);
			return false;
		}

		std::unique_ptr<Plugin> m_plugin;
		const ThreadCheck& m_threads;
		ViolationHandler m_handler;
		void* m_context;
		// Written on the main and the audio thread, one after the other.
		std::atomic<Lifecycle> m_lifecycle{Lifecycle::Created};
		mutable std::atomic<uint32_t> m_violations{0};
		mutable std::atomic<const char*> m_lastViolation{nullptr};
	};
}
