// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/clap/clapplugin.h"

#include "platform/log.h"
#include "plugin/remote/protocol.h"
#include "pluginhost/popupitems.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <new>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace gnubase::pluginhost::clap
{
	namespace
	{
		// Room for the input events of one block or flush: the most a remote plugin's block carries, plus one
		// transport event per further segment. Events beyond it are dropped.
		constexpr size_t g_maxInputEvents = plugin::remote::g_maxEvents + plugin::remote::g_maxTransportSegments;
		constexpr size_t g_textSize = 256;
		constexpr uint32_t g_expressionCount = 7; // CLAP's note expressions: the common set, see plugin::NoteExpression
		// CLAP's surround identifiers 0 to 17 match WAVE_FORMAT_EXTENSIBLE's speaker bits. The wrapper's speaker masks
		// assume WAVE order, where channel i is speaker bit i: a CLAP channel map is in that order only when its ids
		// are strictly ascending.
		constexpr uint64_t g_waveSpeakers = 0x3ffff;
		constexpr uint32_t g_waveSpeakerCount = 18;
		static_assert(CLAP_SURROUND_FL == 0 && CLAP_SURROUND_TBR == 17);

		bool speakersToChannelMap(uint64_t speakers, uint32_t channelCount, uint8_t* map) noexcept
		{
			if (speakers == 0 || (speakers & ~g_waveSpeakers) != 0)
				return false;
			uint32_t count = 0;
			for (uint32_t id = 0; id < g_waveSpeakerCount; ++id)
			{
				if ((speakers & (uint64_t{1} << id)) == 0)
					continue;
				if (count >= channelCount)
					return false;
				map[count++] = static_cast<uint8_t>(id);
			}
			return count == channelCount;
		}

		uint64_t channelMapToSpeakers(const uint8_t* map, uint32_t count) noexcept
		{
			uint64_t mask = 0;
			for (uint32_t i = 0; i < count; ++i)
			{
				if (map[i] >= g_waveSpeakerCount || (i > 0 && map[i] <= map[i - 1]))
					return 0;
				mask |= uint64_t{1} << map[i];
			}
			return mask;
		}

		// The instance whose [audio] call runs on this thread, for CLAP's thread check.
		thread_local const ClapPlugin* g_audioPlugin = nullptr;

		template <size_t Size> std::string text(const char (&chars)[Size])
		{
			return {chars, static_cast<size_t>(std::find(chars, chars + Size, '\0') - chars)};
		}

		int64_t fixed(double value, int64_t factor) noexcept
		{
			return static_cast<int64_t>(std::llround(value * static_cast<double>(factor)));
		}

		uint32_t clapFlags(uint16_t flags) noexcept
		{
			uint32_t result = 0;
			if ((flags & plugin::Event::Live) != 0)
				result |= CLAP_EVENT_IS_LIVE;
			if ((flags & plugin::Event::DontRecord) != 0)
				result |= CLAP_EVENT_DONT_RECORD;
			return result;
		}

		uint16_t eventFlags(uint32_t flags) noexcept
		{
			uint16_t result = 0;
			if ((flags & CLAP_EVENT_IS_LIVE) != 0)
				result |= plugin::Event::Live;
			if ((flags & CLAP_EVENT_DONT_RECORD) != 0)
				result |= plugin::Event::DontRecord;
			return result;
		}

		// CLAP's file descriptor flags are the plugin API's, but keep the conversion in one place.
		uint32_t fileDescriptorFlags(clap_posix_fd_flags_t flags) noexcept
		{
			uint32_t result = 0;
			if ((flags & CLAP_POSIX_FD_READ) != 0)
				result |= plugin::FileDescriptorRead;
			if ((flags & CLAP_POSIX_FD_WRITE) != 0)
				result |= plugin::FileDescriptorWrite;
			if ((flags & CLAP_POSIX_FD_ERROR) != 0)
				result |= plugin::FileDescriptorError;
			return result;
		}

		clap_posix_fd_flags_t clapFileDescriptorFlags(uint32_t flags) noexcept
		{
			clap_posix_fd_flags_t result = 0;
			if ((flags & plugin::FileDescriptorRead) != 0)
				result |= CLAP_POSIX_FD_READ;
			if ((flags & plugin::FileDescriptorWrite) != 0)
				result |= CLAP_POSIX_FD_WRITE;
			if ((flags & plugin::FileDescriptorError) != 0)
				result |= CLAP_POSIX_FD_ERROR;
			return result;
		}

		// Whether there are embedded editors for the frame windows of the host process (pluginhost/editorframes.h):
		// CLAP has none on Wayland.
		bool hasFrame(plugin::WindowApi api) noexcept
		{
			return api != plugin::WindowApi::Wayland;
		}

		const char* clapWindowApi(plugin::WindowApi api) noexcept
		{
			switch (api)
			{
			case plugin::WindowApi::Win32:
				return CLAP_WINDOW_API_WIN32;
			case plugin::WindowApi::Cocoa:
				return CLAP_WINDOW_API_COCOA;
			case plugin::WindowApi::X11:
				return CLAP_WINDOW_API_X11;
			case plugin::WindowApi::Wayland:
				return CLAP_WINDOW_API_WAYLAND;
			}
			return nullptr;
		}

		bool clapWindow(const plugin::WindowHandle& from, clap_window_t& to) noexcept
		{
			to = clap_window_t{};
			const char* api = clapWindowApi(from.api);
			if (api == nullptr)
				return false;
			to.api = api;
			switch (from.api)
			{
			case plugin::WindowApi::Win32:
				if (from.handle == 0)
					return false;
				// NOLINTNEXTLINE(performance-no-int-to-ptr): native window handles cross processes as integers
				to.win32 = reinterpret_cast<clap_hwnd>(static_cast<uintptr_t>(from.handle));
				return true;
			case plugin::WindowApi::Cocoa:
				if (from.handle == 0)
					return false;
				// NOLINTNEXTLINE(performance-no-int-to-ptr): native window handles cross processes as integers
				to.cocoa = reinterpret_cast<clap_nsview>(static_cast<uintptr_t>(from.handle));
				return true;
			case plugin::WindowApi::X11:
				if (from.handle == 0)
					return false;
				to.x11 = static_cast<clap_xwnd>(from.handle);
				return true;
			case plugin::WindowApi::Wayland:
				// A foreign Wayland window is an xdg-foreign handle string, which clap_window_t has no field for.
				return false;
			}
			return false;
		}

		// ---- Context menus: the plugin's entries for the host, and the host's menu for the plugin ----

		static_assert(CLAP_INVALID_ID == plugin::g_noParam);

		const clap_context_menu_target_t* menuTarget(uint32_t param, clap_context_menu_target_t& storage) noexcept
		{
			if (param == plugin::g_noParam)
				return nullptr;
			storage.kind = CLAP_CONTEXT_MENU_TARGET_KIND_PARAM;
			storage.id = param;
			return &storage;
		}

		bool menuTargetParam(const clap_context_menu_target_t* target, uint32_t& param) noexcept
		{
			if (target == nullptr || target->kind == CLAP_CONTEXT_MENU_TARGET_KIND_GLOBAL)
			{
				param = plugin::g_noParam;
				return true;
			}
			if (target->kind == CLAP_CONTEXT_MENU_TARGET_KIND_PARAM)
			{
				param = target->id;
				return true;
			}
			return false;
		}

		bool contextMenuSupports(
			const clap_context_menu_builder_t* /*builder*/, clap_context_menu_item_kind_t kind) noexcept
		{
			switch (kind)
			{
			case CLAP_CONTEXT_MENU_ITEM_ENTRY:
			case CLAP_CONTEXT_MENU_ITEM_CHECK_ENTRY:
			case CLAP_CONTEXT_MENU_ITEM_SEPARATOR:
			case CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU:
			case CLAP_CONTEXT_MENU_ITEM_END_SUBMENU:
				return true;
			default:
				return false;
			}
		}

		bool contextMenuAddItem(
			const clap_context_menu_builder_t* builder, clap_context_menu_item_kind_t kind, const void* data) noexcept
		{
			if (builder == nullptr || builder->ctx == nullptr)
				return false;
			auto& items = *static_cast<std::vector<plugin::MenuItem>*>(builder->ctx);
			try
			{
				plugin::MenuItem item;
				switch (kind)
				{
				case CLAP_CONTEXT_MENU_ITEM_ENTRY:
				{
					if (data == nullptr)
						return false;
					const auto& entry = *static_cast<const clap_context_menu_entry_t*>(data);
					item.kind = plugin::MenuItem::Kind::Entry;
					item.action = entry.action_id;
					item.label = entry.label != nullptr ? entry.label : "";
					item.enabled = entry.is_enabled;
					break;
				}
				case CLAP_CONTEXT_MENU_ITEM_CHECK_ENTRY:
				{
					if (data == nullptr)
						return false;
					const auto& entry = *static_cast<const clap_context_menu_check_entry_t*>(data);
					item.kind = plugin::MenuItem::Kind::Entry;
					item.action = entry.action_id;
					item.label = entry.label != nullptr ? entry.label : "";
					item.enabled = entry.is_enabled;
					item.checked = entry.is_checked;
					break;
				}
				case CLAP_CONTEXT_MENU_ITEM_SEPARATOR:
					item.kind = plugin::MenuItem::Kind::Separator;
					break;
				case CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU:
				{
					if (data == nullptr)
						return false;
					const auto& submenu = *static_cast<const clap_context_menu_submenu_t*>(data);
					item.kind = plugin::MenuItem::Kind::BeginSubmenu;
					item.label = submenu.label != nullptr ? submenu.label : "";
					item.enabled = submenu.is_enabled;
					break;
				}
				case CLAP_CONTEXT_MENU_ITEM_END_SUBMENU:
					item.kind = plugin::MenuItem::Kind::EndSubmenu;
					break;
				default:
					return false;
				}
				items.push_back(std::move(item));
			}
			catch (const std::exception&)
			{
				return false;
			}
			return true;
		}

		bool builderSupports(const clap_context_menu_builder_t* builder, clap_context_menu_item_kind_t kind) noexcept
		{
			return builder->supports == nullptr || builder->supports(builder, kind);
		}

		bool addHostMenuItem(const clap_context_menu_builder_t* builder, const plugin::MenuItem& item) noexcept
		{
			switch (item.kind)
			{
			case plugin::MenuItem::Kind::Entry:
			{
				if (item.checked)
				{
					if (!builderSupports(builder, CLAP_CONTEXT_MENU_ITEM_CHECK_ENTRY))
						return false;
					clap_context_menu_check_entry_t check{};
					check.label = item.label.c_str();
					check.is_enabled = item.enabled;
					check.is_checked = true;
					check.action_id = item.action;
					return builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_CHECK_ENTRY, &check);
				}
				if (!builderSupports(builder, CLAP_CONTEXT_MENU_ITEM_ENTRY))
					return false;
				clap_context_menu_entry_t entry{};
				entry.label = item.label.c_str();
				entry.is_enabled = item.enabled;
				entry.action_id = item.action;
				return builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_ENTRY, &entry);
			}
			case plugin::MenuItem::Kind::Separator:
				return builderSupports(builder, CLAP_CONTEXT_MENU_ITEM_SEPARATOR) &&
					builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_SEPARATOR, nullptr);
			case plugin::MenuItem::Kind::BeginSubmenu:
			{
				if (!builderSupports(builder, CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU))
					return false;
				clap_context_menu_submenu_t submenu{};
				submenu.label = item.label.c_str();
				submenu.is_enabled = item.enabled;
				return builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU, &submenu);
			}
			case plugin::MenuItem::Kind::EndSubmenu:
				return builderSupports(builder, CLAP_CONTEXT_MENU_ITEM_END_SUBMENU) &&
					builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_END_SUBMENU, nullptr);
			}
			return false;
		}

		clap_event_header_t header(uint32_t size, uint32_t time, uint16_t type, uint32_t flags) noexcept
		{
			return {size, time, CLAP_CORE_EVENT_SPACE_ID, type, flags};
		}

		template <typename Clap> bool fits(const clap_event_header_t& event) noexcept
		{
			return event.size >= sizeof(Clap);
		}

		// The plugin's output stream for its state: appends to a byte vector.
		int64_t writeState(const clap_ostream_t* stream, const void* buffer, uint64_t size)
		{
			auto& data = *static_cast<std::vector<uint8_t>*>(stream->ctx);
			const auto* bytes = static_cast<const uint8_t*>(buffer);
			// No exception may pass the plugin's C code: a failed write is CLAP's -1.
			try
			{
				data.insert(data.end(), bytes, bytes + size);
			}
			catch (const std::exception&)
			{
				return -1;
			}
			return static_cast<int64_t>(size);
		}

		struct StateReader
		{
			const uint8_t* data = nullptr;
			size_t size = 0;
			size_t position = 0;
		};

		int64_t readState(const clap_istream_t* stream, void* buffer, uint64_t size)
		{
			auto& reader = *static_cast<StateReader*>(stream->ctx);
			const size_t count = static_cast<size_t>(std::min<uint64_t>(size, reader.size - reader.position));
			if (count > 0)
				std::memcpy(buffer, reader.data + reader.position, count);
			reader.position += count;
			return static_cast<int64_t>(count);
		}

		uint32_t stateContext(plugin::StateContext context)
		{
			switch (context)
			{
			case plugin::StateContext::Preset:
				return CLAP_STATE_CONTEXT_FOR_PRESET;
			case plugin::StateContext::Duplicate:
				return CLAP_STATE_CONTEXT_FOR_DUPLICATE;
			case plugin::StateContext::Project:
				break;
			}
			return CLAP_STATE_CONTEXT_FOR_PROJECT;
		}

		// ---- The host's extensions, for every instance: each passes the call on to the instance's adapter ----

		bool isMainThread(const clap_host_t* host) noexcept
		{
			return ClapPlugin::host(host).isMainThread();
		}

		bool isAudioThread(const clap_host_t* host) noexcept
		{
			return ClapPlugin::host(host).isAudioThread();
		}

		void rescanParams(const clap_host_t* host, clap_param_rescan_flags flags) noexcept
		{
			ClapPlugin::host(host).rescanParams(flags);
		}

		// The engine keeps no automation or modulation of its own for a parameter that goes away.
		void clearParam(const clap_host_t* /*host*/, clap_id /*param*/, clap_param_clear_flags /*flags*/) noexcept
		{
		}

		void requestParamFlush(const clap_host_t* host) noexcept
		{
			ClapPlugin::host(host).requestParamFlush();
		}

		void latencyChanged(const clap_host_t* host) noexcept
		{
			ClapPlugin::host(host).latencyChanged();
		}

		void tailChanged(const clap_host_t* host) noexcept
		{
			ClapPlugin::host(host).tailChanged();
		}

		void hostVoiceInfoChanged(const clap_host_t* host) noexcept
		{
			ClapPlugin::host(host).voiceInfoChanged();
		}

		void markStateDirty(const clap_host_t* host) noexcept
		{
			ClapPlugin::host(host).markStateDirty();
		}

		bool audioPortsRescanFlagSupported(const clap_host_t* /*host*/, uint32_t /*flag*/) noexcept
		{
			return true;
		}

		void rescanAudioPorts(const clap_host_t* host, uint32_t flags) noexcept
		{
			ClapPlugin::host(host).rescanAudioPorts(flags);
		}

		uint32_t supportedDialects(const clap_host_t* /*host*/) noexcept
		{
			return CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE |
				CLAP_NOTE_DIALECT_MIDI2;
		}

		void rescanNotePorts(const clap_host_t* host, uint32_t flags) noexcept
		{
			ClapPlugin::host(host).rescanNotePorts(flags);
		}

		void hostNoteNamesChanged(const clap_host_t* host) noexcept
		{
			ClapPlugin::host(host).noteNamesChanged();
		}

		bool registerTimer(const clap_host_t* host, uint32_t periodMs, clap_id* timerId) noexcept
		{
			return timerId != nullptr && ClapPlugin::host(host).registerTimer(periodMs, *timerId);
		}

		bool unregisterTimer(const clap_host_t* host, clap_id timerId) noexcept
		{
			return ClapPlugin::host(host).unregisterTimer(timerId);
		}

#ifndef _WIN32
		bool registerFileDescriptor(const clap_host_t* host, int fd, clap_posix_fd_flags_t flags) noexcept
		{
			return ClapPlugin::host(host).registerFileDescriptor(fd, flags);
		}

		bool modifyFileDescriptor(const clap_host_t* host, int fd, clap_posix_fd_flags_t flags) noexcept
		{
			return ClapPlugin::host(host).modifyFileDescriptor(fd, flags);
		}

		bool unregisterFileDescriptor(const clap_host_t* host, int fd) noexcept
		{
			return ClapPlugin::host(host).unregisterFileDescriptor(fd);
		}
#endif

		void surroundChanged(const clap_host_t* host) noexcept
		{
			ClapPlugin::host(host).rescanAudioPorts(CLAP_AUDIO_PORTS_RESCAN_PORT_TYPE);
		}

		void ambisonicChanged(const clap_host_t* host) noexcept
		{
			ClapPlugin::host(host).rescanAudioPorts(CLAP_AUDIO_PORTS_RESCAN_PORT_TYPE);
		}

		void guiResizeHintsChanged(const clap_host_t* /*host*/) noexcept
		{
		}

		bool guiRequestResize(const clap_host_t* host, uint32_t width, uint32_t height) noexcept
		{
			return ClapPlugin::host(host).requestGuiResize(width, height);
		}

		bool guiRequestShow(const clap_host_t* host) noexcept
		{
			return ClapPlugin::host(host).requestGuiShow();
		}

		bool guiRequestHide(const clap_host_t* host) noexcept
		{
			return ClapPlugin::host(host).requestGuiHide();
		}

		void hostGuiClosed(const clap_host_t* host, bool wasDestroyed) noexcept
		{
			ClapPlugin::host(host).guiClosed(wasDestroyed);
		}

		bool hostContextMenuPopulate(const clap_host_t* host, const clap_context_menu_target_t* target,
			const clap_context_menu_builder_t* builder) noexcept
		{
			return ClapPlugin::host(host).hostMenuPopulate(target, builder);
		}

		bool hostContextMenuPerform(
			const clap_host_t* host, const clap_context_menu_target_t* target, clap_id actionId) noexcept
		{
			return ClapPlugin::host(host).hostMenuPerform(target, actionId);
		}

		bool hostContextMenuCanPopup(const clap_host_t* host) noexcept
		{
			return ClapPlugin::host(host).hostMenuCanPopup();
		}

		bool hostContextMenuPopup(const clap_host_t* host, const clap_context_menu_target_t* target,
			int32_t /*screenIndex*/, int32_t x, int32_t y) noexcept
		{
			return ClapPlugin::host(host).hostMenuPopup(target, x, y);
		}

		bool trackInfo(const clap_host_t* host, clap_track_info_t* info) noexcept
		{
			return info != nullptr && ClapPlugin::host(host).trackInfo(*info);
		}

		const clap_host_thread_check_t g_threadCheck = {isMainThread, isAudioThread};
		const clap_host_params_t g_hostParams = {rescanParams, clearParam, requestParamFlush};
		const clap_host_latency_t g_hostLatency = {latencyChanged};
		const clap_host_tail_t g_hostTail = {tailChanged};
		const clap_host_voice_info_t g_hostVoiceInfo = {hostVoiceInfoChanged};
		const clap_host_state_t g_hostState = {markStateDirty};
		const clap_host_audio_ports_t g_hostAudioPorts = {audioPortsRescanFlagSupported, rescanAudioPorts};
		const clap_host_surround_t g_hostSurround = {surroundChanged};
		const clap_host_ambisonic_t g_hostAmbisonic = {ambisonicChanged};
		const clap_host_note_ports_t g_hostNotePorts = {supportedDialects, rescanNotePorts};
		const clap_host_note_name_t g_hostNoteName = {hostNoteNamesChanged};
		const clap_host_gui_t g_hostGui = {
			guiResizeHintsChanged, guiRequestResize, guiRequestShow, guiRequestHide, hostGuiClosed};
		const clap_host_context_menu_t g_hostContextMenu = {
			hostContextMenuPopulate, hostContextMenuPerform, hostContextMenuCanPopup, hostContextMenuPopup};
		void hostPresetError(const clap_host_t* host, uint32_t /*locationKind*/, const char* /*location*/,
			const char* /*loadKey*/, int32_t /*osError*/, const char* /*message*/) noexcept
		{
			ClapPlugin::host(host).presetError();
		}

		void hostPresetLoaded(const clap_host_t* host, uint32_t /*locationKind*/, const char* /*location*/,
			const char* /*loadKey*/) noexcept
		{
			ClapPlugin::host(host).presetLoaded();
		}

		void hostLog(const clap_host_t* host, clap_log_severity severity, const char* message) noexcept
		{
			ClapPlugin::host(host).log(severity, message);
		}

		const clap_host_preset_load_t g_hostPresetLoad = {hostPresetError, hostPresetLoaded};
		const clap_host_timer_support_t g_hostTimers = {registerTimer, unregisterTimer};
		const clap_host_track_info_t g_hostTrackInfo = {trackInfo};
		const clap_host_log_t g_hostLog = {hostLog};
#ifndef _WIN32
		// POSIX file descriptors don't exist on Windows, so the host offers neither the extension nor the watches
		// there.
		const clap_host_posix_fd_support_t g_hostFileDescriptors = {
			registerFileDescriptor, modifyFileDescriptor, unregisterFileDescriptor};
#endif
	}

	// ---- Module ----

	Module::Module(std::shared_ptr<void> library, const clap_plugin_entry_t& entry, const std::string& path)
		: m_library(std::move(library)), m_entry(entry)
	{
		if (!clap_version_is_compatible(entry.clap_version) || entry.init == nullptr || entry.deinit == nullptr ||
			entry.get_factory == nullptr)
			throw std::runtime_error("not a compatible CLAP plugin: " + path);
		if (!entry.init(path.c_str()))
			throw std::runtime_error("the CLAP plugin refused to initialize: " + path);
		m_factory = static_cast<const clap_plugin_factory_t*>(entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
		if (m_factory == nullptr || m_factory->get_plugin_count == nullptr ||
			m_factory->get_plugin_descriptor == nullptr || m_factory->create_plugin == nullptr)
		{
			entry.deinit();
			throw std::runtime_error("the CLAP plugin has no plugin factory: " + path);
		}
		m_presetDiscovery =
			static_cast<const clap_preset_discovery_factory_t*>(entry.get_factory(CLAP_PRESET_DISCOVERY_FACTORY_ID));
		if (m_presetDiscovery == nullptr)
			m_presetDiscovery = static_cast<const clap_preset_discovery_factory_t*>(
				entry.get_factory(CLAP_PRESET_DISCOVERY_FACTORY_ID_COMPAT));
	}

	Module::~Module()
	{
		m_entry.deinit();
	}

	// ---- The thread check's audio thread ----

	class ClapPlugin::AudioScope
	{
	public:
		// Only if `audio`: a call that runs on the main thread while the plugin doesn't process leaves it as it is.
		explicit AudioScope(const ClapPlugin& plugin, bool audio = true) noexcept : m_previous(g_audioPlugin)
		{
			if (audio)
				g_audioPlugin = &plugin;
		}
		~AudioScope() { g_audioPlugin = m_previous; }
		AudioScope(const AudioScope&) = delete;
		AudioScope& operator=(const AudioScope&) = delete;
		AudioScope(AudioScope&&) = delete;
		AudioScope& operator=(AudioScope&&) = delete;

	private:
		const ClapPlugin* m_previous;
	};

	// ---- Lifecycle ----

	ClapPlugin::ClapPlugin(std::shared_ptr<const Module> module, plugin::Descriptor descriptor, plugin::Host& host)
		: m_module(std::move(module)), m_descriptor(std::move(descriptor)), m_host(host), m_in(g_maxInputEvents)
	{
		m_clapHost.clap_version = CLAP_VERSION;
		m_clapHost.host_data = this;
		m_clapHost.name = "GNUbase";
		m_clapHost.vendor = "GNUbase";
		m_clapHost.url = "https://github.com/GNUbase/GNUbase";
		m_clapHost.version = GNUBASE_VERSION;
		m_clapHost.get_extension = [](const clap_host_t* clapHost, const char* id)
		{ return ClapPlugin::host(clapHost).hostExtension(id); };
		m_clapHost.request_restart = [](const clap_host_t* clapHost) { ClapPlugin::host(clapHost).requestRestart(); };
		m_clapHost.request_process = [](const clap_host_t* clapHost) { ClapPlugin::host(clapHost).requestProcess(); };
		m_clapHost.request_callback = [](const clap_host_t* clapHost) { ClapPlugin::host(clapHost).requestCallback(); };

		m_inEvents.ctx = this;
		m_inEvents.size = [](const clap_input_events_t* list)
		{ return static_cast<ClapPlugin*>(list->ctx)->m_inCount; };
		m_inEvents.get = [](const clap_input_events_t* list, uint32_t index) -> const clap_event_header_t*
		{
			const auto& self = *static_cast<ClapPlugin*>(list->ctx);
			return index < self.m_inCount ? &self.m_in[index].header : nullptr;
		};
		m_outEvents.ctx = this;
		m_outEvents.try_push = [](const clap_output_events_t* list, const clap_event_header_t* event)
		{ return event != nullptr && static_cast<ClapPlugin*>(list->ctx)->takeOutput(*event); };

		const clap_plugin_factory_t& factory = m_module->factory();
		m_plugin = factory.create_plugin(&factory, &m_clapHost, m_descriptor.formatId.c_str());
	}

	ClapPlugin::~ClapPlugin()
	{
		if (m_plugin == nullptr)
			return;
		if (m_processing.load(std::memory_order_acquire))
			stopProcessing();
		deactivate();
		guiDestroy();
#ifdef GNUBASE_PLUGINHOST_ARA
		m_araDocument = nullptr;
#endif
		m_plugin->destroy(m_plugin);
	}

	bool ClapPlugin::init()
	{
		if (m_plugin == nullptr || m_initialized)
			return false;
		// The plugin may ask for the host's extensions while it initializes.
		m_hostParams = plugin::extension<plugin::HostParams>(m_host);
		m_hostLatency = plugin::extension<plugin::HostLatency>(m_host);
		m_hostTail = plugin::extension<plugin::HostTail>(m_host);
		m_hostVoices = plugin::extension<plugin::HostVoices>(m_host);
		m_hostState = plugin::extension<plugin::HostState>(m_host);
		m_hostAudioPorts = plugin::extension<plugin::HostAudioPorts>(m_host);
		m_hostNotePorts = plugin::extension<plugin::HostNotePorts>(m_host);
		m_hostNoteNames = plugin::extension<plugin::HostNoteNames>(m_host);
		m_hostGui = plugin::extension<plugin::HostGui>(m_host);
		m_hostContextMenu = plugin::extension<plugin::HostContextMenu>(m_host);
		m_hostMenuPopup = plugin::extension<plugin::HostMenuPopup>(m_host);
		m_hostPlayback = plugin::extension<plugin::HostPlayback>(m_host);
		m_hostTimers = plugin::extension<plugin::HostTimers>(m_host);
		m_hostTrackInfo = plugin::extension<plugin::HostTrackInfo>(m_host);
#ifndef _WIN32
		m_hostFileDescriptors = plugin::extension<plugin::HostFileDescriptors>(m_host);
#endif
		if (!m_plugin->init(m_plugin))
			return false;
		const auto find = [this](const char* id) { return m_plugin->get_extension(m_plugin, id); };
		m_audioPorts = static_cast<const clap_plugin_audio_ports_t*>(find(CLAP_EXT_AUDIO_PORTS));
		m_configurablePorts =
			static_cast<const clap_plugin_configurable_audio_ports_t*>(find(CLAP_EXT_CONFIGURABLE_AUDIO_PORTS));
		if (m_configurablePorts == nullptr)
			m_configurablePorts = static_cast<const clap_plugin_configurable_audio_ports_t*>(
				find(CLAP_EXT_CONFIGURABLE_AUDIO_PORTS_COMPAT));
		m_portActivation =
			static_cast<const clap_plugin_audio_ports_activation_t*>(find(CLAP_EXT_AUDIO_PORTS_ACTIVATION));
		if (m_portActivation == nullptr)
			m_portActivation =
				static_cast<const clap_plugin_audio_ports_activation_t*>(find(CLAP_EXT_AUDIO_PORTS_ACTIVATION_COMPAT));
		m_surround = static_cast<const clap_plugin_surround_t*>(find(CLAP_EXT_SURROUND));
		if (m_surround == nullptr)
			m_surround = static_cast<const clap_plugin_surround_t*>(find(CLAP_EXT_SURROUND_COMPAT));
		m_ambisonic = static_cast<const clap_plugin_ambisonic_t*>(find(CLAP_EXT_AMBISONIC));
		if (m_ambisonic == nullptr)
			m_ambisonic = static_cast<const clap_plugin_ambisonic_t*>(find(CLAP_EXT_AMBISONIC_COMPAT));
		m_notePorts = static_cast<const clap_plugin_note_ports_t*>(find(CLAP_EXT_NOTE_PORTS));
		m_params = static_cast<const clap_plugin_params_t*>(find(CLAP_EXT_PARAMS));
		m_state = static_cast<const clap_plugin_state_t*>(find(CLAP_EXT_STATE));
		m_stateContext = static_cast<const clap_plugin_state_context_t*>(find(CLAP_EXT_STATE_CONTEXT));
		m_presetLoad = static_cast<const clap_plugin_preset_load_t*>(find(CLAP_EXT_PRESET_LOAD));
		if (m_presetLoad == nullptr)
			m_presetLoad = static_cast<const clap_plugin_preset_load_t*>(find(CLAP_EXT_PRESET_LOAD_COMPAT));
		m_latency = static_cast<const clap_plugin_latency_t*>(find(CLAP_EXT_LATENCY));
		m_tail = static_cast<const clap_plugin_tail_t*>(find(CLAP_EXT_TAIL));
		m_voiceInfo = static_cast<const clap_plugin_voice_info_t*>(find(CLAP_EXT_VOICE_INFO));
		m_render = static_cast<const clap_plugin_render_t*>(find(CLAP_EXT_RENDER));
		m_noteNames = static_cast<const clap_plugin_note_name_t*>(find(CLAP_EXT_NOTE_NAME));
		m_remoteControls = static_cast<const clap_plugin_remote_controls_t*>(find(CLAP_EXT_REMOTE_CONTROLS));
		if (m_remoteControls == nullptr) // the draft id, before the extension's name was final
			m_remoteControls = static_cast<const clap_plugin_remote_controls_t*>(find(CLAP_EXT_REMOTE_CONTROLS_COMPAT));
		m_contextMenu = static_cast<const clap_plugin_context_menu_t*>(find(CLAP_EXT_CONTEXT_MENU));
		if (m_contextMenu == nullptr)
			m_contextMenu = static_cast<const clap_plugin_context_menu_t*>(find(CLAP_EXT_CONTEXT_MENU_COMPAT));
		m_gui = static_cast<const clap_plugin_gui_t*>(find(CLAP_EXT_GUI));
		m_trackInfo = static_cast<const clap_plugin_track_info_t*>(find(CLAP_EXT_TRACK_INFO));
		if (m_trackInfo == nullptr)
			m_trackInfo = static_cast<const clap_plugin_track_info_t*>(find(CLAP_EXT_TRACK_INFO_COMPAT));
#ifdef GNUBASE_PLUGINHOST_ARA
		m_ara = static_cast<const clap_ara_plugin_extension_t*>(find(CLAP_EXT_ARA_PLUGINEXTENSION));
		if (m_ara == nullptr)
			m_ara = static_cast<const clap_ara_plugin_extension_t*>(find(CLAP_EXT_ARA_PLUGINEXTENSION_COMPAT));
#endif
		m_lowLatency = static_cast<const clap_plugin_gnubase_low_latency_t*>(find(CLAP_EXT_GNUBASE_LOW_LATENCY));
		m_timerSupport = static_cast<const clap_plugin_timer_support_t*>(find(CLAP_EXT_TIMER_SUPPORT));
#ifndef _WIN32
		m_fdSupport = static_cast<const clap_plugin_posix_fd_support_t*>(find(CLAP_EXT_POSIX_FD_SUPPORT));
#endif
		readParamCookies();
		m_descriptor.doublePrecision = supportsDoublePrecision();
		m_initialized = true;
		return true;
	}

	bool ClapPlugin::setProcessMode(plugin::ProcessMode mode)
	{
		if (!m_initialized || m_active)
			return false;
		if (m_render == nullptr)
			return true;
		// Prefetch blocks come in time, so they are CLAP's real-time rendering too.
		return m_render->set(
			m_plugin, mode == plugin::ProcessMode::Offline ? CLAP_RENDER_OFFLINE : CLAP_RENDER_REALTIME);
	}

	bool ClapPlugin::activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames)
	{
		if (!m_initialized || m_active)
			return false;
		m_inputs.assign(audioPortCount(true), clap_audio_buffer_t{});
		m_outputs.assign(audioPortCount(false), clap_audio_buffer_t{});
		m_sampleRate = sampleRate;
		readNoteInputs();
		if (!m_plugin->activate(m_plugin, sampleRate, minFrames, maxFrames))
			return false;
		m_active = true;
		// [main-thread] in CLAP, so asked once here and cached for setAudioPortActiveWhileProcessing().
		m_activatableWhileProcessing.store(m_portActivation != nullptr &&
				m_portActivation->can_activate_while_processing != nullptr &&
				m_portActivation->can_activate_while_processing(m_plugin),
			std::memory_order_relaxed);
		// The tail is in samples, so the host reads it again for each activation's sample rate.
		if (tail() != 0 && m_hostTail != nullptr)
			m_hostTail->tailChanged();
		return true;
	}

	void ClapPlugin::deactivate()
	{
		if (!m_active)
			return;
		m_plugin->deactivate(m_plugin);
		m_active = false;
	}

	bool ClapPlugin::startProcessing() noexcept
	{
		if (!m_active)
			return false;
		if (m_processing.load(std::memory_order_relaxed))
			return true;
		const AudioScope scope(*this);
		if (!m_plugin->start_processing(m_plugin))
			return false;
		m_processing.store(true, std::memory_order_release);
		return true;
	}

	void ClapPlugin::stopProcessing() noexcept
	{
		if (!m_processing.load(std::memory_order_relaxed))
			return;
		const AudioScope scope(*this);
		m_plugin->stop_processing(m_plugin);
		m_processing.store(false, std::memory_order_release);
	}

	void ClapPlugin::reset() noexcept
	{
		if (!m_active)
			return;
		for (NoteInput& port : m_noteInputs)
			if (port.converter)
				port.converter->reset();
		const AudioScope scope(*this);
		m_plugin->reset(m_plugin);
	}

	void* ClapPlugin::extension(std::string_view id)
	{
		bool hasState = m_state != nullptr || m_stateContext != nullptr;
#ifdef GNUBASE_PLUGINHOST_ARA
		hasState = hasState || m_ara != nullptr;
		if (id == plugin::RandomAccess::extensionId())
			return m_ara != nullptr ? static_cast<plugin::RandomAccess*>(this) : nullptr;
#endif
		const bool missing = (id == plugin::AudioPorts::extensionId() && m_audioPorts == nullptr) ||
			(id == plugin::ConfigurableAudioPorts::extensionId() &&
				(m_configurablePorts == nullptr || m_configurablePorts->apply_configuration == nullptr)) ||
			(id == plugin::AudioPortsActivation::extensionId() &&
				(m_portActivation == nullptr || m_portActivation->set_active == nullptr)) ||
			(id == plugin::NotePorts::extensionId() && m_notePorts == nullptr) ||
			(id == plugin::Params::extensionId() && m_params == nullptr) ||
			(id == plugin::State::extensionId() && !hasState) ||
			(id == plugin::Presets::extensionId() && m_module->presetDiscoveryFactory() == nullptr &&
				m_presetLoad == nullptr) ||
			(id == plugin::Latency::extensionId() && m_latency == nullptr) ||
			(id == plugin::Tail::extensionId() && m_tail == nullptr) ||
			(id == plugin::Voices::extensionId() && m_voiceInfo == nullptr) ||
			(id == plugin::Render::extensionId() && m_render == nullptr) ||
			(id == plugin::NoteNames::extensionId() && m_noteNames == nullptr) ||
			(id == plugin::RemoteControls::extensionId() && m_remoteControls == nullptr) ||
			(id == plugin::ContextMenu::extensionId() &&
				(m_contextMenu == nullptr || m_contextMenu->populate == nullptr ||
					m_contextMenu->perform == nullptr)) ||
			(id == plugin::MenuPopup::extensionId() && m_hostMenuPopup == nullptr) ||
			(id == plugin::Gui::extensionId() && m_gui == nullptr) ||
			(id == plugin::Timers::extensionId() && m_timerSupport == nullptr) ||
			(id == plugin::FileDescriptors::extensionId() && m_fdSupport == nullptr) ||
			(id == plugin::TrackInfoListener::extensionId() &&
				(m_trackInfo == nullptr || m_trackInfo->changed == nullptr)) ||
			(id == plugin::LowLatency::extensionId() &&
				(m_lowLatency == nullptr || m_lowLatency->set == nullptr || m_lowLatency->get == nullptr));
		if (missing)
			return nullptr;
		return plugin::provide<plugin::AudioPorts, plugin::ConfigurableAudioPorts, plugin::AudioPortsActivation,
			plugin::NotePorts, plugin::Params, plugin::State, plugin::Presets, plugin::Latency, plugin::Tail,
			plugin::Voices, plugin::Render, plugin::NoteNames, plugin::RemoteControls, plugin::ContextMenu,
			plugin::MenuPopup, plugin::Gui, plugin::Timers, plugin::FileDescriptors, plugin::TrackInfoListener,
			plugin::LowLatency>(this, id);
	}

	void ClapPlugin::onMainThread()
	{
		// What the plugin asked for on other threads, now on the main thread.
		if (const uint32_t flags = m_paramRescan.exchange(0, std::memory_order_acq_rel); flags != 0)
			rescanParams(flags);
		if (const uint32_t flags = m_audioPortRescan.exchange(0, std::memory_order_acq_rel); flags != 0)
			rescanAudioPorts(flags);
		if (const uint32_t flags = m_notePortRescan.exchange(0, std::memory_order_acq_rel); flags != 0)
			rescanNotePorts(flags);
		const uint32_t deferred = m_deferred.exchange(0, std::memory_order_acq_rel);
		if ((deferred & DeferredLatency) != 0)
			latencyChanged();
		if ((deferred & DeferredTail) != 0)
			tailChanged();
		if ((deferred & DeferredVoiceInfo) != 0)
			voiceInfoChanged();
		if ((deferred & DeferredNoteNames) != 0)
			noteNamesChanged();
		if ((deferred & DeferredDirty) != 0)
			markStateDirty();
		if (const uint64_t resize = m_guiResize.exchange(0, std::memory_order_acq_rel);
			resize != 0 && m_hostGui != nullptr)
			m_hostGui->guiRequestResize(static_cast<uint32_t>(resize >> 32), static_cast<uint32_t>(resize));
		if ((deferred & DeferredGuiShow) != 0 && m_hostGui != nullptr)
			m_hostGui->guiRequestShow();
		if ((deferred & DeferredGuiHide) != 0 && m_hostGui != nullptr)
			m_hostGui->guiRequestHide();
		if (const uint8_t closed = m_guiClosed.exchange(0, std::memory_order_acq_rel);
			closed != 0 && m_hostGui != nullptr)
			m_hostGui->guiClosed(closed == uint8_t{2});
		if (m_initialized && m_callback.exchange(false, std::memory_order_acq_rel))
			m_plugin->on_main_thread(m_plugin);
#ifdef GNUBASE_PLUGINHOST_ARA
		if (m_araDocument)
		{
			m_araDocument->update();
			m_host.requestCallback(); // again with the next pass of the host's main loop
		}
#endif
	}

	// ---- Processing ----

	plugin::ProcessStatus ClapPlugin::process(const plugin::Process& process) noexcept
	{
		if (!m_processing.load(std::memory_order_relaxed))
			return plugin::ProcessStatus::Error;
		const AudioScope scope(*this);
		fillInput(process.eventsIn, process.transport, process.transportCount, false);
		clap_event_transport_t transport{};
		if (process.transportCount > 0)
			toClapTransport(process.transport[0], transport);

		// The host's buffers as they are: CLAP's are not const, but a plugin doesn't write its inputs.
		for (size_t i = 0; i < m_inputs.size(); ++i)
		{
			clap_audio_buffer_t& buffer = m_inputs[i];
			const plugin::AudioBuffer* from = i < process.audioInputCount ? &process.audioInputs[i] : nullptr;
			buffer.data32 = from != nullptr ? const_cast<float**>(from->channels) : nullptr;
			buffer.channel_count = from != nullptr ? from->channelCount : 0;
			buffer.constant_mask = from != nullptr ? from->constantMask : 0;
		}
		for (size_t i = 0; i < m_outputs.size(); ++i)
		{
			clap_audio_buffer_t& buffer = m_outputs[i];
			const plugin::AudioBuffer* to = i < process.audioOutputCount ? &process.audioOutputs[i] : nullptr;
			buffer.data32 = to != nullptr ? const_cast<float**>(to->channels) : nullptr;
			buffer.channel_count = to != nullptr ? to->channelCount : 0;
			buffer.constant_mask = 0;
		}

		const clap_process_t clapProcess{process.steadyTime, process.frames,
			process.transportCount > 0 ? &transport : nullptr, m_inputs.data(), m_outputs.data(),
			static_cast<uint32_t>(m_inputs.size()), static_cast<uint32_t>(m_outputs.size()), &m_inEvents, &m_outEvents};
		m_out = &process.eventsOut;
		const clap_process_status status = m_plugin->process(m_plugin, &clapProcess);
		m_out = nullptr;
		for (size_t i = 0; process.audioOutputs != nullptr && i < m_outputs.size() && i < process.audioOutputCount; ++i)
			process.audioOutputs[i].constantMask = m_outputs[i].constant_mask;

		switch (status)
		{
		case CLAP_PROCESS_CONTINUE:
			return plugin::ProcessStatus::Continue;
		case CLAP_PROCESS_CONTINUE_IF_NOT_QUIET:
			return plugin::ProcessStatus::ContinueIfNotQuiet;
		case CLAP_PROCESS_TAIL:
			return plugin::ProcessStatus::Tail;
		case CLAP_PROCESS_SLEEP:
			return plugin::ProcessStatus::Sleep;
		default:
			return plugin::ProcessStatus::Error;
		}
	}

	void ClapPlugin::fillInput(const plugin::EventList& events, const plugin::TransportSegment* segments,
		uint32_t segmentCount, bool paramsOnly) noexcept
	{
		m_inCount = 0;
		uint32_t segment = 1; // the first is the block's transport
		for (const plugin::Event& event : events)
		{
			while (segment < segmentCount && segments[segment].offset <= event.offset)
				addTransport(segments[segment++]);
			const bool param = event.type == plugin::EventType::ParamValue || event.type == plugin::EventType::ParamMod;
			if (paramsOnly && !param)
				continue;
			NoteInput* port = param || event.type == plugin::EventType::Sysex ? nullptr : noteInput(event.port);
			if (port == nullptr || !port->converter)
			{
				addEvent(event, events);
				continue;
			}
			m_converted.clear();
			port->converter->convert(event, m_converted);
			for (const plugin::Event& converted : m_converted)
			{
				// The last places are for what one event stays one event, above all the ends of notes.
				const uint32_t status = converted.type == plugin::EventType::Midi ? converted.data[0] & 0xF0U
																				  : (converted.data[0] >> 16) & 0xF0U;
				if (status == 0x80U || m_inCount + g_maxInputEvents + NoteConverter::g_maxVoices < m_in.size())
					addEvent(converted, m_converted);
			}
		}
		while (segment < segmentCount)
			addTransport(segments[segment++]);
	}

	void ClapPlugin::addEvent(const plugin::Event& event, const plugin::EventList& list) noexcept
	{
		if (m_inCount >= m_in.size() || event.space != plugin::g_coreEventSpace)
			return;
		InEvent& to = m_in[m_inCount];
		const uint32_t flags = clapFlags(event.flags);
		switch (event.type)
		{
		case plugin::EventType::NoteOn:
		case plugin::EventType::NoteOff:
		case plugin::EventType::NoteChoke:
		{
			const uint8_t attributeType =
				event.type == plugin::EventType::NoteOn ? plugin::noteAttributeType(event) : 0;
			const NoteInput* port = noteInput(event.port);
			if (attributeType != 0 && port != nullptr && port->midi2)
			{
				// A MIDI 2.0 note-on attribute goes in a MIDI 2.0 note-on packet (#1862).
				const uint32_t velocity =
					static_cast<uint32_t>(std::lround(std::clamp(event.value, 0.0, 1.0) * 65535.0)) & 0xFFFFU;
				const auto channel = static_cast<uint32_t>(event.channel < 0 ? 0 : event.channel & 0x0F);
				const auto key = static_cast<uint32_t>(event.key < 0 ? 0 : event.key & 0x7F);
				to.midi2 = {header(sizeof(clap_event_midi2_t), event.offset, CLAP_EVENT_MIDI2, flags),
					static_cast<uint16_t>(notePort(event.port)),
					{0x40000000U | ((0x90U | channel) << 16U) | (key << 8U) | attributeType,
						(velocity << 16U) | plugin::noteAttributeData(event), 0, 0}};
				break;
			}
			uint16_t type = CLAP_EVENT_NOTE_CHOKE;
			if (event.type == plugin::EventType::NoteOn)
				type = CLAP_EVENT_NOTE_ON;
			else if (event.type == plugin::EventType::NoteOff)
				type = CLAP_EVENT_NOTE_OFF;
			to.note = {header(sizeof(clap_event_note_t), event.offset, type, flags), event.noteId, event.port,
				event.channel, event.key, event.value};
			break;
		}
		case plugin::EventType::NoteExpression:
		{
			plugin::Event limited = event;
			if (event.expression >= g_expressionCount || !limitExpression(limited))
				return; // GNUbase's MIDI expressions and plugins' own: CLAP has none of them
			to.expression = {
				header(sizeof(clap_event_note_expression_t), event.offset, CLAP_EVENT_NOTE_EXPRESSION, flags),
				static_cast<clap_note_expression>(event.expression), event.noteId, event.port, event.channel, event.key,
				limited.value};
			break;
		}
		case plugin::EventType::ParamValue:
			to.value = {header(sizeof(clap_event_param_value_t), event.offset, CLAP_EVENT_PARAM_VALUE, flags),
				event.param, cookieOf(event.param), event.noteId, event.port, event.channel, event.key, event.value};
			break;
		case plugin::EventType::ParamMod:
			to.mod = {header(sizeof(clap_event_param_mod_t), event.offset, CLAP_EVENT_PARAM_MOD, flags), event.param,
				cookieOf(event.param), event.noteId, event.port, event.channel, event.key, event.value};
			break;
		case plugin::EventType::Midi:
			to.midi = {header(sizeof(clap_event_midi_t), event.offset, CLAP_EVENT_MIDI, flags),
				static_cast<uint16_t>(notePort(event.port)),
				{static_cast<uint8_t>(event.data[0] & 0xff), static_cast<uint8_t>((event.data[0] >> 8) & 0xff),
					static_cast<uint8_t>((event.data[0] >> 16) & 0xff)}};
			break;
		case plugin::EventType::Midi2:
			to.midi2 = {header(sizeof(clap_event_midi2_t), event.offset, CLAP_EVENT_MIDI2, flags),
				static_cast<uint16_t>(notePort(event.port)),
				{event.data[0], event.data[1], event.data[2], event.data[3]}};
			break;
		case plugin::EventType::Sysex:
			to.sysex = {header(sizeof(clap_event_midi_sysex_t), event.offset, CLAP_EVENT_MIDI_SYSEX, flags),
				static_cast<uint16_t>(notePort(event.port)), list.bytes(event), event.data[1]};
			break;
		default:
			return; // outputs only: note ends and gestures
		}
		++m_inCount;
	}

	void ClapPlugin::addTransport(const plugin::TransportSegment& segment) noexcept
	{
		if (m_inCount >= m_in.size())
			return;
		toClapTransport(segment, m_in[m_inCount].transport);
		++m_inCount;
	}

	void ClapPlugin::toClapTransport(
		const plugin::TransportSegment& segment, clap_event_transport_t& transport) const noexcept
	{
		const plugin::Transport& from = segment.transport;
		transport = clap_event_transport_t{};
		transport.header = header(sizeof(clap_event_transport_t), segment.offset, CLAP_EVENT_TRANSPORT, 0);
		uint32_t flags = 0;
		if ((from.flags & plugin::Transport::TempoValid) != 0)
			flags |= CLAP_TRANSPORT_HAS_TEMPO;
		if ((from.flags & plugin::Transport::MusicalValid) != 0)
			flags |= CLAP_TRANSPORT_HAS_BEATS_TIMELINE | CLAP_TRANSPORT_HAS_TIME_SIGNATURE;
		// The seconds timeline includes the loop's, which needs the tempo map: a plugin learns it only without a cycle.
		const bool cycle = (from.flags & plugin::Transport::Cycle) != 0;
		if (m_sampleRate > 0.0 && !cycle)
			flags |= CLAP_TRANSPORT_HAS_SECONDS_TIMELINE;
		if ((from.flags & plugin::Transport::Playing) != 0)
			flags |= CLAP_TRANSPORT_IS_PLAYING;
		if ((from.flags & plugin::Transport::Recording) != 0)
			flags |= CLAP_TRANSPORT_IS_RECORDING;
		if (cycle)
			flags |= CLAP_TRANSPORT_IS_LOOP_ACTIVE;
		transport.flags = flags;
		transport.song_pos_beats = fixed(from.positionQuarters, CLAP_BEATTIME_FACTOR);
		if ((flags & CLAP_TRANSPORT_HAS_SECONDS_TIMELINE) != 0)
			transport.song_pos_seconds = fixed(static_cast<double>(from.position) / m_sampleRate, CLAP_SECTIME_FACTOR);
		transport.tempo = from.tempo;
		transport.loop_start_beats = fixed(from.cycleStart, CLAP_BEATTIME_FACTOR);
		transport.loop_end_beats = fixed(from.cycleEnd, CLAP_BEATTIME_FACTOR);
		transport.bar_start = fixed(from.barStart, CLAP_BEATTIME_FACTOR);
		transport.bar_number = from.bar;
		transport.tsig_num = from.timeSignatureNumerator;
		transport.tsig_denom = from.timeSignatureDenominator;
	}

	bool ClapPlugin::takeOutput(const clap_event_header_t& event) noexcept
	{
		if (m_out == nullptr)
			return false;
		if (event.space_id != CLAP_CORE_EVENT_SPACE_ID)
			return true; // events of other spaces have no meaning for the engine
		plugin::Event to;
		to.offset = event.time;
		to.flags = eventFlags(event.flags);
		switch (event.type)
		{
		case CLAP_EVENT_NOTE_ON:
		case CLAP_EVENT_NOTE_OFF:
		case CLAP_EVENT_NOTE_CHOKE:
		case CLAP_EVENT_NOTE_END:
		{
			if (!fits<clap_event_note_t>(event))
				return false;
			const auto& note = reinterpret_cast<const clap_event_note_t&>(event);
			static constexpr plugin::EventType types[] = {plugin::EventType::NoteOn, plugin::EventType::NoteOff,
				plugin::EventType::NoteChoke, plugin::EventType::NoteEnd};
			to.type = types[event.type - CLAP_EVENT_NOTE_ON];
			to.noteId = note.note_id;
			to.port = note.port_index;
			to.channel = note.channel;
			to.key = note.key;
			to.value = note.velocity;
			break;
		}
		case CLAP_EVENT_NOTE_EXPRESSION:
		{
			if (!fits<clap_event_note_expression_t>(event))
				return false;
			const auto& expression = reinterpret_cast<const clap_event_note_expression_t&>(event);
			if (expression.expression_id < 0 || static_cast<uint32_t>(expression.expression_id) >= g_expressionCount)
				return false;
			to.type = plugin::EventType::NoteExpression;
			to.expression = static_cast<uint32_t>(expression.expression_id);
			to.noteId = expression.note_id;
			to.port = expression.port_index;
			to.channel = expression.channel;
			to.key = expression.key;
			to.value = expression.value;
			if (!limitExpression(to))
				return false;
			break;
		}
		case CLAP_EVENT_PARAM_VALUE:
		case CLAP_EVENT_PARAM_MOD:
		{
			// Value and modulation events have the same layout, the value or amount last.
			if (!fits<clap_event_param_value_t>(event))
				return false;
			const auto& value = reinterpret_cast<const clap_event_param_value_t&>(event);
			to.type =
				event.type == CLAP_EVENT_PARAM_VALUE ? plugin::EventType::ParamValue : plugin::EventType::ParamMod;
			to.param = value.param_id;
			to.noteId = value.note_id;
			to.port = value.port_index;
			to.channel = value.channel;
			to.key = value.key;
			to.value = value.value;
			break;
		}
		case CLAP_EVENT_PARAM_GESTURE_BEGIN:
		case CLAP_EVENT_PARAM_GESTURE_END:
		{
			if (!fits<clap_event_param_gesture_t>(event))
				return false;
			const auto& gesture = reinterpret_cast<const clap_event_param_gesture_t&>(event);
			to.type = event.type == CLAP_EVENT_PARAM_GESTURE_BEGIN ? plugin::EventType::ParamGestureBegin
																   : plugin::EventType::ParamGestureEnd;
			to.param = gesture.param_id;
			break;
		}
		case CLAP_EVENT_MIDI:
		{
			if (!fits<clap_event_midi_t>(event))
				return false;
			const auto& midi = reinterpret_cast<const clap_event_midi_t&>(event);
			to.type = plugin::EventType::Midi;
			to.port = static_cast<int16_t>(midi.port_index);
			to.data[0] = midi.data[0] | (uint32_t{midi.data[1]} << 8) | (uint32_t{midi.data[2]} << 16);
			break;
		}
		case CLAP_EVENT_MIDI2:
		{
			if (!fits<clap_event_midi2_t>(event))
				return false;
			const auto& midi = reinterpret_cast<const clap_event_midi2_t&>(event);
			to.type = plugin::EventType::Midi2;
			to.port = static_cast<int16_t>(midi.port_index);
			std::copy(std::begin(midi.data), std::end(midi.data), std::begin(to.data));
			// In the wrapper, per-note expressions are events of their own, not packets. PluginSlot drops both for now.
			if (plugin::Event expression; expressionFromPacket(to, expression))
				to = expression;
			break;
		}
		case CLAP_EVENT_MIDI_SYSEX:
		{
			if (!fits<clap_event_midi_sysex_t>(event))
				return false;
			const auto& sysex = reinterpret_cast<const clap_event_midi_sysex_t&>(event);
			if (sysex.buffer == nullptr && sysex.size > 0)
				return false;
			return m_out->pushSysex(event.time, static_cast<int16_t>(sysex.port_index), sysex.buffer, sysex.size);
		}
		default:
			return true; // a transport event, which tells the engine nothing
		}
		return m_out->push(to);
	}

	int16_t ClapPlugin::notePort(int16_t port) noexcept
	{
		return port < 0 ? int16_t{0} : port;
	}

	void ClapPlugin::readNoteInputs()
	{
		m_noteInputs.clear();
		bool converts = false;
		for (uint32_t i = 0; i < notePortCount(true); ++i)
		{
			plugin::NotePortInfo info;
			NoteInput& port = m_noteInputs.emplace_back();
			if (!notePortInfo(true, i, info))
				continue;
			port.midi2 = (info.dialects & plugin::NotePortInfo::Midi2) != 0;
			const plugin::NotePortInfo::Dialect dialect = noteDialect(info.dialects, info.preferred);
			if (dialect == plugin::NotePortInfo::Notes)
				continue;
			port.converter.emplace(dialect);
			converts = true;
		}
		if (!converts)
			return;
		m_converted = plugin::EventList(NoteConverter::g_maxOutputs, 0, 0);
		// A note's start is four messages in MPE; the rest of the room is for what fillInput() keeps it for.
		m_in.resize((g_maxInputEvents * 5) + NoteConverter::g_maxVoices);
	}

	ClapPlugin::NoteInput* ClapPlugin::noteInput(int16_t port) noexcept
	{
		const auto index = static_cast<size_t>(notePort(port));
		return index < m_noteInputs.size() ? &m_noteInputs[index] : nullptr;
	}

	// ---- Audio and note ports ----

	uint32_t ClapPlugin::audioPortCount(bool input) const
	{
		return m_audioPorts != nullptr ? m_audioPorts->count(m_plugin, input) : 0;
	}

	bool ClapPlugin::supportsDoublePrecision() const
	{
		if (m_audioPorts == nullptr)
			return false;
		uint32_t ports = 0;
		for (const bool input : {true, false})
			for (uint32_t index = 0; index < m_audioPorts->count(m_plugin, input); ++index, ++ports)
			{
				clap_audio_port_info_t port{};
				if (!m_audioPorts->get(m_plugin, index, input, &port) ||
					(port.flags & CLAP_AUDIO_PORT_SUPPORTS_64BITS) == 0)
					return false;
			}
		return ports != 0;
	}

	bool ClapPlugin::audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const
	{
		clap_audio_port_info_t port{};
		if (m_audioPorts == nullptr || !m_audioPorts->get(m_plugin, index, input, &port))
			return false;
		info = plugin::AudioPortInfo{};
		info.id = port.id;
		info.name = text(port.name);
		info.channelCount = port.channel_count;
		if (port.port_type != nullptr && std::strcmp(port.port_type, CLAP_PORT_MONO) == 0)
		{
			info.layout = plugin::ChannelLayout::Mono;
		}
		else if (port.port_type != nullptr && std::strcmp(port.port_type, CLAP_PORT_STEREO) == 0)
		{
			info.layout = plugin::ChannelLayout::Stereo;
		}
		else if (port.port_type != nullptr && std::strcmp(port.port_type, CLAP_PORT_SURROUND) == 0 &&
			m_surround != nullptr && m_surround->get_channel_map != nullptr && port.channel_count > 0 &&
			port.channel_count <= 64)
		{
			uint8_t map[64] = {};
			const uint32_t count = m_surround->get_channel_map(m_plugin, input, index, map, port.channel_count);
			if (count == port.channel_count)
			{
				if (const uint64_t speakers = channelMapToSpeakers(map, count); speakers != 0)
				{
					info.layout = plugin::ChannelLayout::Surround;
					info.speakers = speakers;
				}
			}
		}
		else if (port.port_type != nullptr && std::strcmp(port.port_type, CLAP_PORT_AMBISONIC) == 0 &&
			m_ambisonic != nullptr && m_ambisonic->get_config != nullptr)
		{
			clap_ambisonic_config_t config{};
			if (m_ambisonic->get_config(m_plugin, input, index, &config) &&
				config.ordering == CLAP_AMBISONIC_ORDERING_ACN &&
				config.normalization == CLAP_AMBISONIC_NORMALIZATION_SN3D)
				info.layout = plugin::ChannelLayout::Ambisonic;
		}
		info.flags =
			(port.flags & CLAP_AUDIO_PORT_IS_MAIN) != 0 ? plugin::AudioPortInfo::Main : plugin::AudioPortInfo::Optional;
		return true;
	}

	bool ClapPlugin::applyAudioPortRequests(const std::vector<plugin::AudioPortRequest>& requests)
	{
		if (!m_initialized || m_active || m_configurablePorts == nullptr ||
			m_configurablePorts->apply_configuration == nullptr)
			return false;
		std::vector<clap_audio_port_configuration_request_t> clapRequests(requests.size());
		std::vector<std::vector<uint8_t>> channelMaps(requests.size());
		std::vector<clap_ambisonic_config_t> ambisonicConfigs(requests.size());
		for (size_t i = 0; i < requests.size(); ++i)
		{
			const plugin::AudioPortRequest& request = requests[i];
			clap_audio_port_configuration_request_t& clapRequest = clapRequests[i];
			clapRequest.is_input = request.input;
			clapRequest.port_index = request.index;
			clapRequest.channel_count = request.channelCount;
			clapRequest.port_type = nullptr;
			clapRequest.port_details = nullptr;
			switch (request.layout)
			{
			case plugin::ChannelLayout::Mono:
				if (request.channelCount != 1)
					return false;
				clapRequest.port_type = CLAP_PORT_MONO;
				break;
			case plugin::ChannelLayout::Stereo:
				if (request.channelCount != 2)
					return false;
				clapRequest.port_type = CLAP_PORT_STEREO;
				break;
			case plugin::ChannelLayout::Surround:
				if (request.channelCount == 0 || request.channelCount > 64)
					return false;
				channelMaps[i].resize(request.channelCount);
				if (!speakersToChannelMap(request.speakers, request.channelCount, channelMaps[i].data()))
					return false;
				clapRequest.port_type = CLAP_PORT_SURROUND;
				clapRequest.port_details = channelMaps[i].data();
				break;
			case plugin::ChannelLayout::Ambisonic:
				if (request.channelCount == 0)
					return false;
				ambisonicConfigs[i].ordering = CLAP_AMBISONIC_ORDERING_ACN;
				ambisonicConfigs[i].normalization = CLAP_AMBISONIC_NORMALIZATION_SN3D;
				clapRequest.port_type = CLAP_PORT_AMBISONIC;
				clapRequest.port_details = &ambisonicConfigs[i];
				break;
			case plugin::ChannelLayout::Other:
				return false;
			}
		}
		const auto count = static_cast<uint32_t>(clapRequests.size());
		const clap_audio_port_configuration_request_t* list = clapRequests.empty() ? nullptr : clapRequests.data();
		if (m_configurablePorts->can_apply_configuration != nullptr &&
			!m_configurablePorts->can_apply_configuration(m_plugin, list, count))
			return false;
		if (!m_configurablePorts->apply_configuration(m_plugin, list, count))
			return false;
		if (m_hostAudioPorts != nullptr)
			m_hostAudioPorts->rescanAudioPorts();
		return true;
	}

	bool ClapPlugin::audioPortsActivatableWhileProcessing() const
	{
		return m_portActivation != nullptr && m_portActivation->can_activate_while_processing != nullptr &&
			m_portActivation->can_activate_while_processing(m_plugin);
	}

	bool ClapPlugin::setAudioPortActive(bool input, uint32_t index, bool active)
	{
		if (!m_initialized || m_active || m_portActivation == nullptr || m_portActivation->set_active == nullptr)
			return false;
		return m_portActivation->set_active(m_plugin, input, index, active, 32);
	}

	bool ClapPlugin::setAudioPortActiveWhileProcessing(bool input, uint32_t index, bool active) noexcept
	{
		if (!m_active || m_portActivation == nullptr || m_portActivation->set_active == nullptr ||
			!m_activatableWhileProcessing.load(std::memory_order_relaxed))
			return false;
		const AudioScope scope(*this);
		return m_portActivation->set_active(m_plugin, input, index, active, 32);
	}

	uint32_t ClapPlugin::notePortCount(bool input) const
	{
		return m_notePorts != nullptr ? m_notePorts->count(m_plugin, input) : 0;
	}

	bool ClapPlugin::notePortInfo(bool input, uint32_t index, plugin::NotePortInfo& info) const
	{
		clap_note_port_info_t port{};
		if (m_notePorts == nullptr || !m_notePorts->get(m_plugin, index, input, &port))
			return false;
		// CLAP's dialect bits are GNUbase's.
		constexpr uint32_t all = plugin::NotePortInfo::Notes | plugin::NotePortInfo::Midi |
			plugin::NotePortInfo::MidiMpe | plugin::NotePortInfo::Midi2;
		static_assert(uint32_t{CLAP_NOTE_DIALECT_CLAP} == plugin::NotePortInfo::Notes &&
			uint32_t{CLAP_NOTE_DIALECT_MIDI} == plugin::NotePortInfo::Midi &&
			uint32_t{CLAP_NOTE_DIALECT_MIDI_MPE} == plugin::NotePortInfo::MidiMpe &&
			uint32_t{CLAP_NOTE_DIALECT_MIDI2} == plugin::NotePortInfo::Midi2);
		info = plugin::NotePortInfo{};
		info.id = port.id;
		info.name = text(port.name);
		info.dialects = port.supported_dialects & all;
		const uint32_t preferred = port.preferred_dialect & all;
		if (preferred != 0 && (preferred & (preferred - 1)) == 0)
			info.preferred = static_cast<plugin::NotePortInfo::Dialect>(preferred);
		return true;
	}

	// ---- Parameters ----

	uint32_t ClapPlugin::paramCount() const
	{
		return m_params != nullptr ? m_params->count(m_plugin) : 0;
	}

	bool ClapPlugin::paramInfo(uint32_t index, plugin::ParamInfo& info) const
	{
		clap_param_info_t param{};
		if (m_params == nullptr || !m_params->get_info(m_plugin, index, &param))
			return false;
		using Info = plugin::ParamInfo;
		static constexpr std::pair<uint32_t, uint32_t> flags[] = {{CLAP_PARAM_IS_STEPPED, Info::Stepped},
			{CLAP_PARAM_IS_PERIODIC, Info::Periodic}, {CLAP_PARAM_IS_HIDDEN, Info::Hidden},
			{CLAP_PARAM_IS_READONLY, Info::ReadOnly}, {CLAP_PARAM_IS_BYPASS, Info::Bypass},
			{CLAP_PARAM_IS_AUTOMATABLE, Info::Automatable},
			{CLAP_PARAM_IS_AUTOMATABLE_PER_NOTE_ID | CLAP_PARAM_IS_AUTOMATABLE_PER_KEY |
					CLAP_PARAM_IS_AUTOMATABLE_PER_CHANNEL | CLAP_PARAM_IS_AUTOMATABLE_PER_PORT,
				Info::AutomatablePerNote},
			{CLAP_PARAM_IS_MODULATABLE, Info::Modulatable},
			{CLAP_PARAM_IS_MODULATABLE_PER_NOTE_ID | CLAP_PARAM_IS_MODULATABLE_PER_KEY |
					CLAP_PARAM_IS_MODULATABLE_PER_CHANNEL | CLAP_PARAM_IS_MODULATABLE_PER_PORT,
				Info::ModulatablePerNote},
			{CLAP_PARAM_REQUIRES_PROCESS, Info::RequiresProcess}};
		info = Info{};
		info.id = param.id;
		for (const auto& [clapFlag, flag] : flags)
		{
			if ((param.flags & clapFlag) != 0)
				info.flags |= flag;
		}
		info.name = text(param.name);
		info.module = text(param.module);
		info.minimum = param.min_value;
		info.maximum = param.max_value;
		info.defaultValue = param.default_value;
		if ((info.flags & Info::Stepped) != 0)
		{
			// A stepped parameter's values are its integers from the minimum to the maximum.
			info.stepCount = static_cast<uint32_t>(std::max(0L, std::lround(param.max_value - param.min_value)));
			if ((param.flags & CLAP_PARAM_IS_ENUM) != 0)
				info.flags |= Info::Enum;
		}
		return true;
	}

	bool ClapPlugin::paramValue(uint32_t param, double& value) const
	{
		return m_params != nullptr && m_params->get_value(m_plugin, param, &value);
	}

	bool ClapPlugin::paramValueToText(uint32_t param, double value, std::string& text) const
	{
		char buffer[g_textSize] = {};
		if (m_params == nullptr || !m_params->value_to_text(m_plugin, param, value, buffer, g_textSize))
			return false;
		buffer[g_textSize - 1] = '\0';
		text = buffer;
		return true;
	}

	bool ClapPlugin::paramTextToValue(uint32_t param, std::string_view text, double& value) const
	{
		const std::string terminated(text);
		return m_params != nullptr && m_params->text_to_value(m_plugin, param, terminated.c_str(), &value);
	}

	void ClapPlugin::flushParams(const plugin::EventList& in, plugin::EventList& out) noexcept
	{
		if (m_params == nullptr)
			return;
		// CLAP's flush is an audio-thread call while the plugin is active, also when the host flushes an active plugin
		// that doesn't process on its main thread, and a main-thread call while it is inactive.
		const AudioScope scope(*this, m_active);
		fillInput(in, nullptr, 0, true);
		m_out = &out;
		m_params->flush(m_plugin, &m_inEvents, &m_outEvents);
		m_out = nullptr;
	}

	void ClapPlugin::readParamCookies()
	{
		m_cookies.clear();
		const uint32_t count = paramCount();
		m_cookies.reserve(count);
		for (uint32_t i = 0; i < count; ++i)
		{
			clap_param_info_t param{};
			if (m_params->get_info(m_plugin, i, &param))
				m_cookies.emplace_back(param.id, param.cookie);
		}
		std::sort(m_cookies.begin(), m_cookies.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
	}

	void* ClapPlugin::cookieOf(uint32_t param) const noexcept
	{
		const auto found = std::lower_bound(m_cookies.begin(), m_cookies.end(), param,
			[](const std::pair<uint32_t, void*>& entry, uint32_t id) { return entry.first < id; });
		return found != m_cookies.end() && found->first == param ? found->second : nullptr;
	}

	// ---- State, latency, tail, rendering ----

#ifdef GNUBASE_PLUGINHOST_ARA
	bool ClapPlugin::openAudioSources(const std::vector<plugin::AudioSource>& sources, bool editing)
	{
		if (!m_initialized || m_active || m_ara == nullptr || m_araDocument)
			return false;
		const ARA::ARAFactory* factory = m_ara->get_factory(m_plugin);
		if (factory == nullptr)
			return false;
		m_araDocument = ara::Document::open(
			*factory, sources, editing, [this](auto controller, auto known, auto assigned)
			{ return m_ara->bind_to_document_controller(m_plugin, controller, known, assigned); },
			[this] { markStateDirty(); },
			[this](const plugin::PlaybackRequest& request)
			{
				if (m_hostPlayback != nullptr)
					m_hostPlayback->playbackRequest(request);
			});
		m_host.requestCallback();
		return m_araDocument != nullptr;
	}

	bool ClapPlugin::setMusicalContent(const plugin::MusicalContent& content)
	{
		return m_araDocument != nullptr && m_araDocument->setMusicalContent(content);
	}
#endif

	// With an audio source, the state is the plugin's edits of it: what else the plugin saves is for its use as an
	// insert effect.
	bool ClapPlugin::saveState(std::vector<uint8_t>& data, plugin::StateContext context)
	{
#ifdef GNUBASE_PLUGINHOST_ARA
		if (m_araDocument)
			return m_araDocument->save(data);
#endif
		data.clear();
		const clap_ostream_t stream{&data, writeState};
		if (m_stateContext != nullptr)
			return m_stateContext->save(m_plugin, &stream, stateContext(context));
		return m_state != nullptr && m_state->save(m_plugin, &stream);
	}

	bool ClapPlugin::loadState(const uint8_t* data, size_t size, plugin::StateContext context)
	{
#ifdef GNUBASE_PLUGINHOST_ARA
		if (m_araDocument)
			return m_araDocument->load(data, size);
#endif
		StateReader reader{data, size, 0};
		const clap_istream_t stream{&reader, readState};
		if (m_stateContext != nullptr)
			return m_stateContext->load(m_plugin, &stream, stateContext(context));
		return m_state != nullptr && m_state->load(m_plugin, &stream);
	}

	// ---- Presets ----

	namespace
	{
		struct PresetLocation
		{
			uint32_t kind = CLAP_PRESET_DISCOVERY_LOCATION_FILE;
			uint32_t flags = 0;
			std::string location;
		};

		struct PresetDiscovery
		{
			std::vector<PresetLocation> locations;
			std::vector<std::string> extensions;
		};

		std::string lowerAscii(std::string text)
		{
			std::transform(text.begin(), text.end(), text.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return text;
		}

		bool sameText(std::string_view left, std::string_view right)
		{
			return lowerAscii(std::string(left)) == lowerAscii(std::string(right));
		}

		bool presetIndexerFiletype(
			const clap_preset_discovery_indexer_t* indexer, const clap_preset_discovery_filetype_t* filetype)
		{
			if (indexer == nullptr || indexer->indexer_data == nullptr || filetype == nullptr)
				return false;
			auto& self = *static_cast<PresetDiscovery*>(indexer->indexer_data);
			self.extensions.emplace_back(filetype->file_extension != nullptr ? filetype->file_extension : "");
			return true;
		}

		bool presetIndexerLocation(
			const clap_preset_discovery_indexer_t* indexer, const clap_preset_discovery_location_t* location)
		{
			if (indexer == nullptr || indexer->indexer_data == nullptr || location == nullptr)
				return false;
			if (location->kind != CLAP_PRESET_DISCOVERY_LOCATION_FILE &&
				location->kind != CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN)
				return false;
			PresetLocation entry;
			entry.kind = location->kind;
			entry.flags = location->flags;
			if (location->kind == CLAP_PRESET_DISCOVERY_LOCATION_FILE)
			{
				if (location->location == nullptr)
					return false;
				entry.location = location->location;
			}
			static_cast<PresetDiscovery*>(indexer->indexer_data)->locations.push_back(std::move(entry));
			return true;
		}

		bool presetIndexerSoundpack(
			const clap_preset_discovery_indexer_t* /*indexer*/, const clap_preset_discovery_soundpack_t* soundpack)
		{
			return soundpack != nullptr;
		}

		const void* presetIndexerExtension(const clap_preset_discovery_indexer_t* /*indexer*/, const char* /*id*/)
		{
			return nullptr;
		}

		struct PresetCollector
		{
			clap_preset_discovery_metadata_receiver_t receiver{};
			std::string pluginId;
			uint32_t locationFlags = 0;
			std::string location;
			std::vector<plugin::PresetInfo> presets;

			plugin::PresetInfo current;
			bool active = false;
			bool hasPluginId = false;
			bool matches = false;
			bool flagsGiven = false;
			uint32_t clapFlags = 0;
			std::string category;
		};

		PresetCollector& presetCollector(const clap_preset_discovery_metadata_receiver_t* receiver)
		{
			return *static_cast<PresetCollector*>(receiver->receiver_data);
		}

		uint32_t presetFlags(uint32_t clapFlags)
		{
			uint32_t flags = 0;
			if ((clapFlags & CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT) != 0)
				flags |= plugin::PresetInfo::Factory;
			if ((clapFlags & CLAP_PRESET_DISCOVERY_IS_USER_CONTENT) != 0)
				flags |= plugin::PresetInfo::User;
			if ((clapFlags & CLAP_PRESET_DISCOVERY_IS_FAVORITE) != 0)
				flags |= plugin::PresetInfo::Favorite;
			return flags;
		}

		void finishPreset(PresetCollector& self)
		{
			if (!self.active)
				return;
			self.active = false;
			if (self.hasPluginId && !self.matches)
				return;
			self.current.location = self.location;
			self.current.flags = presetFlags(self.flagsGiven ? self.clapFlags : self.locationFlags);
			self.current.category = std::move(self.category);
			self.presets.push_back(std::move(self.current));
			self.current = plugin::PresetInfo{};
		}

		void presetCollectorError(
			const clap_preset_discovery_metadata_receiver_t* /*receiver*/, int32_t /*osError*/, const char* /*message*/)
		{
		}

		bool presetCollectorBegin(
			const clap_preset_discovery_metadata_receiver_t* receiver, const char* name, const char* loadKey)
		{
			PresetCollector& self = presetCollector(receiver);
			finishPreset(self);
			self.current = plugin::PresetInfo{};
			self.current.name = name != nullptr ? name : "";
			self.current.key = loadKey != nullptr ? loadKey : "";
			self.active = true;
			self.hasPluginId = false;
			self.matches = false;
			self.flagsGiven = false;
			self.clapFlags = 0;
			self.category.clear();
			return true;
		}

		void presetCollectorPluginId(
			const clap_preset_discovery_metadata_receiver_t* receiver, const clap_universal_plugin_id_t* pluginId)
		{
			PresetCollector& self = presetCollector(receiver);
			if (!self.active || pluginId == nullptr)
				return;
			self.hasPluginId = true;
			if (pluginId->abi != nullptr && pluginId->id != nullptr && sameText(pluginId->abi, "clap") &&
				self.pluginId == pluginId->id)
				self.matches = true;
		}

		void presetCollectorSoundpack(
			const clap_preset_discovery_metadata_receiver_t* /*receiver*/, const char* /*soundpackId*/)
		{
		}

		void presetCollectorFlags(const clap_preset_discovery_metadata_receiver_t* receiver, uint32_t flags)
		{
			PresetCollector& self = presetCollector(receiver);
			if (!self.active)
				return;
			self.flagsGiven = true;
			self.clapFlags = flags;
		}

		void presetCollectorCreator(
			const clap_preset_discovery_metadata_receiver_t* /*receiver*/, const char* /*creator*/)
		{
		}

		void presetCollectorDescription(
			const clap_preset_discovery_metadata_receiver_t* /*receiver*/, const char* /*description*/)
		{
		}

		void presetCollectorTimestamps(const clap_preset_discovery_metadata_receiver_t* /*receiver*/,
			clap_timestamp /*creation*/, clap_timestamp /*modification*/)
		{
		}

		void presetCollectorFeature(const clap_preset_discovery_metadata_receiver_t* receiver, const char* feature)
		{
			PresetCollector& self = presetCollector(receiver);
			if (self.active && self.category.empty() && feature != nullptr)
				self.category = feature;
		}

		void presetCollectorExtraInfo(
			const clap_preset_discovery_metadata_receiver_t* /*receiver*/, const char* /*key*/, const char* /*value*/)
		{
		}

		clap_preset_discovery_metadata_receiver_t makePresetCollector(PresetCollector& self)
		{
			clap_preset_discovery_metadata_receiver_t receiver{};
			receiver.receiver_data = &self;
			receiver.on_error = presetCollectorError;
			receiver.begin_preset = presetCollectorBegin;
			receiver.add_plugin_id = presetCollectorPluginId;
			receiver.set_soundpack_id = presetCollectorSoundpack;
			receiver.set_flags = presetCollectorFlags;
			receiver.add_creator = presetCollectorCreator;
			receiver.set_description = presetCollectorDescription;
			receiver.set_timestamps = presetCollectorTimestamps;
			receiver.add_feature = presetCollectorFeature;
			receiver.add_extra_info = presetCollectorExtraInfo;
			return receiver;
		}

		bool presetFileMatches(const std::filesystem::path& file, const std::vector<std::string>& extensions)
		{
			if (extensions.empty())
				return true;
			std::string extension = lowerAscii(file.extension().u8string());
			if (!extension.empty() && extension.front() == '.')
				extension.erase(0, 1);
			return std::any_of(extensions.begin(), extensions.end(),
				[&extension](const std::string& each) { return each.empty() || lowerAscii(each) == extension; });
		}
	}

	std::vector<plugin::PresetInfo> ClapPlugin::presets()
	{
		std::vector<plugin::PresetInfo> result;
		if (!m_initialized)
			return result;
		const clap_preset_discovery_factory_t* factory = m_module->presetDiscoveryFactory();
		if (factory == nullptr || factory->count == nullptr || factory->get_descriptor == nullptr ||
			factory->create == nullptr)
			return result;
		const uint32_t providers = std::min<uint32_t>(factory->count(factory), 64);
		for (uint32_t p = 0; p < providers; ++p)
		{
			const clap_preset_discovery_provider_descriptor_t* descriptor = factory->get_descriptor(factory, p);
			if (descriptor == nullptr || descriptor->id == nullptr ||
				!clap_version_is_compatible(descriptor->clap_version))
				continue;
			PresetDiscovery discovery;
			clap_preset_discovery_indexer_t indexer{};
			indexer.clap_version = CLAP_VERSION;
			indexer.name = "GNUbase";
			indexer.vendor = "GNUbase";
			indexer.url = "https://github.com/GNUbase/GNUbase";
			indexer.version = GNUBASE_VERSION;
			indexer.indexer_data = &discovery;
			indexer.declare_filetype = presetIndexerFiletype;
			indexer.declare_location = presetIndexerLocation;
			indexer.declare_soundpack = presetIndexerSoundpack;
			indexer.get_extension = presetIndexerExtension;
			const clap_preset_discovery_provider_t* provider = factory->create(factory, &indexer, descriptor->id);
			if (provider == nullptr)
				continue;
			const auto destroy = [&provider]
			{
				if (provider->destroy != nullptr)
					provider->destroy(provider);
			};
			if (provider->init == nullptr || !provider->init(provider))
			{
				destroy();
				continue;
			}
			if (provider->get_metadata != nullptr)
			{
				for (const PresetLocation& presetLocation : discovery.locations)
				{
					PresetCollector collector;
					collector.pluginId = m_descriptor.formatId;
					collector.locationFlags = presetLocation.flags;
					collector.location = presetLocation.location;
					collector.receiver = makePresetCollector(collector);
					if (presetLocation.kind == CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN)
					{
						provider->get_metadata(
							provider, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, nullptr, &collector.receiver);
						finishPreset(collector);
						result.insert(result.end(), collector.presets.begin(), collector.presets.end());
						continue;
					}
					const std::filesystem::path root = std::filesystem::u8path(presetLocation.location);
					std::error_code error;
					if (std::filesystem::is_regular_file(root, error) && !error)
					{
						collector.location = presetLocation.location;
						provider->get_metadata(provider, CLAP_PRESET_DISCOVERY_LOCATION_FILE,
							presetLocation.location.c_str(), &collector.receiver);
						finishPreset(collector);
						result.insert(result.end(), collector.presets.begin(), collector.presets.end());
						continue;
					}
					if (!std::filesystem::is_directory(root, error) || error)
						continue;
					std::vector<std::filesystem::path> files;
					std::filesystem::recursive_directory_iterator it(
						root, std::filesystem::directory_options::skip_permission_denied, error);
					const std::filesystem::recursive_directory_iterator end;
					for (; !error && it != end; it.increment(error))
					{
						std::error_code fileError;
						if (!it->is_regular_file(fileError) || fileError ||
							!presetFileMatches(it->path(), discovery.extensions))
							continue;
						files.push_back(it->path());
					}
					std::sort(files.begin(), files.end());
					for (const std::filesystem::path& file : files)
					{
						collector.location = file.u8string();
						provider->get_metadata(provider, CLAP_PRESET_DISCOVERY_LOCATION_FILE,
							collector.location.c_str(), &collector.receiver);
						finishPreset(collector);
						result.insert(result.end(), collector.presets.begin(), collector.presets.end());
						collector.presets.clear();
					}
				}
			}
			destroy();
		}
		return result;
	}

	bool ClapPlugin::loadPreset(const plugin::PresetInfo& preset)
	{
		if (!m_initialized || m_presetLoad == nullptr || m_presetLoad->from_location == nullptr)
			return false;
		const uint32_t kind =
			preset.location.empty() ? CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN : CLAP_PRESET_DISCOVERY_LOCATION_FILE;
		const char* location = preset.location.empty() ? nullptr : preset.location.c_str();
		const char* key = preset.key.empty() ? nullptr : preset.key.c_str();
		if (!m_presetLoad->from_location(m_plugin, kind, location, key))
			return false;
		if (m_hostParams != nullptr)
			m_hostParams->rescanParams(plugin::HostParams::Values);
		return true;
	}

	void ClapPlugin::presetLoaded() noexcept
	{
		rescanParams(CLAP_PARAM_RESCAN_VALUES | CLAP_PARAM_RESCAN_TEXT);
	}

	uint32_t ClapPlugin::latency() const
	{
		return m_latency != nullptr && m_active ? m_latency->get(m_plugin) : 0;
	}

	uint32_t ClapPlugin::tail() const noexcept
	{
		// CLAP: a tail of INT32_MAX or more is infinite. It is in samples, so known once the plugin is active.
		if (m_tail == nullptr || !m_active)
			return 0;
		const uint32_t frames = m_tail->get(m_plugin);
		return frames >= static_cast<uint32_t>(std::numeric_limits<int32_t>::max()) ? plugin::g_infiniteTail : frames;
	}

	bool ClapPlugin::voiceInfo(plugin::VoiceInfo& info) const
	{
		if (m_voiceInfo == nullptr || m_voiceInfo->get == nullptr || !m_active)
			return false;
		clap_voice_info_t clapInfo{};
		if (!m_voiceInfo->get(m_plugin, &clapInfo))
			return false;
		info = plugin::VoiceInfo{};
		info.voiceCount = clapInfo.voice_count;
		info.voiceCapacity = clapInfo.voice_capacity;
		if ((clapInfo.flags & CLAP_VOICE_INFO_SUPPORTS_OVERLAPPING_NOTES) != 0)
			info.flags |= plugin::VoiceInfo::OverlappingNotes;
		return true;
	}

	bool ClapPlugin::hasHardRealtimeRequirement() const
	{
		return m_render != nullptr && m_render->has_hard_realtime_requirement(m_plugin);
	}

	bool ClapPlugin::setLowLatency(bool enabled)
	{
		return m_lowLatency != nullptr && !m_active && m_lowLatency->set(m_plugin, enabled);
	}

	bool ClapPlugin::lowLatency() const
	{
		return m_lowLatency != nullptr && m_lowLatency->get(m_plugin);
	}

	void ClapPlugin::trackInfoChanged()
	{
		if (m_trackInfo != nullptr && m_trackInfo->changed != nullptr)
			m_trackInfo->changed(m_plugin);
	}

	// ---- What the plugin asks of its host ----

	const void* ClapPlugin::hostExtension(const char* id) const
	{
		if (id == nullptr)
			return nullptr;
		static const std::pair<const char*, const void*> extensions[] = {{CLAP_EXT_THREAD_CHECK, &g_threadCheck},
			{CLAP_EXT_PARAMS, &g_hostParams}, {CLAP_EXT_LATENCY, &g_hostLatency}, {CLAP_EXT_TAIL, &g_hostTail},
			{CLAP_EXT_VOICE_INFO, &g_hostVoiceInfo}, {CLAP_EXT_STATE, &g_hostState},
			{CLAP_EXT_AUDIO_PORTS, &g_hostAudioPorts}, {CLAP_EXT_SURROUND, &g_hostSurround},
			{CLAP_EXT_SURROUND_COMPAT, &g_hostSurround}, {CLAP_EXT_AMBISONIC, &g_hostAmbisonic},
			{CLAP_EXT_AMBISONIC_COMPAT, &g_hostAmbisonic}, {CLAP_EXT_NOTE_PORTS, &g_hostNotePorts},
			{CLAP_EXT_NOTE_NAME, &g_hostNoteName}, {CLAP_EXT_GUI, &g_hostGui}, {CLAP_EXT_TIMER_SUPPORT, &g_hostTimers},
			{CLAP_EXT_PRESET_LOAD, &g_hostPresetLoad}, {CLAP_EXT_TRACK_INFO, &g_hostTrackInfo},
			{CLAP_EXT_TRACK_INFO_COMPAT, &g_hostTrackInfo}, {CLAP_EXT_LOG, &g_hostLog}};
		for (const auto& [name, extension] : extensions)
		{
			if (std::strcmp(id, name) == 0)
				return extension;
		}
		if (m_hostContextMenu != nullptr &&
			(std::strcmp(id, CLAP_EXT_CONTEXT_MENU) == 0 || std::strcmp(id, CLAP_EXT_CONTEXT_MENU_COMPAT) == 0))
			return &g_hostContextMenu;
#ifndef _WIN32
		if (std::strcmp(id, CLAP_EXT_POSIX_FD_SUPPORT) == 0)
			return &g_hostFileDescriptors;
#endif
		return nullptr;
	}

	bool ClapPlugin::isAudioThread() const noexcept
	{
		return g_audioPlugin == this;
	}

	void ClapPlugin::log(clap_log_severity severity, const char* message) const noexcept
	{
		if (message == nullptr)
			return;
		logging::Level level = logging::Level::Error;
		if (severity == CLAP_LOG_DEBUG)
			level = logging::Level::Debug;
		else if (severity == CLAP_LOG_INFO)
			level = logging::Level::Info;
		else if (severity == CLAP_LOG_WARNING)
			level = logging::Level::Warning;
		const char* blame = "";
		if (severity == CLAP_LOG_HOST_MISBEHAVING)
			blame = "the host misbehaves: ";
		else if (severity == CLAP_LOG_PLUGIN_MISBEHAVING)
			blame = "the plugin misbehaves: ";
		logging::write(level, "{}: {}{}", m_descriptor.name, blame, message);
	}

	bool ClapPlugin::trackInfo(clap_track_info_t& info) const noexcept
	{
		if (m_hostTrackInfo == nullptr)
			return false;
		plugin::TrackInfo track;
		if (!m_hostTrackInfo->trackInfo(track))
			return false;
		info = clap_track_info_t{};
		info.flags =
			CLAP_TRACK_INFO_HAS_TRACK_NAME | CLAP_TRACK_INFO_HAS_TRACK_COLOR | CLAP_TRACK_INFO_HAS_AUDIO_CHANNEL;
		if (track.bus)
			info.flags |= CLAP_TRACK_INFO_IS_FOR_BUS;
		std::snprintf(info.name, sizeof(info.name), "%s", track.name.c_str());
		info.color.alpha = 0xff;
		info.color.red = static_cast<uint8_t>((track.color >> 16) & 0xff);
		info.color.green = static_cast<uint8_t>((track.color >> 8) & 0xff);
		info.color.blue = static_cast<uint8_t>(track.color & 0xff);
		info.audio_channel_count = static_cast<int32_t>(track.channelCount);
		info.audio_port_type = nullptr;
		return true;
	}

	void ClapPlugin::requestRestart() noexcept
	{
		m_host.requestRestart();
	}

	void ClapPlugin::requestProcess() noexcept
	{
		m_host.requestProcess();
	}

	void ClapPlugin::requestCallback() noexcept
	{
		m_callback.store(true, std::memory_order_release);
		m_host.requestCallback();
	}

	void ClapPlugin::defer(uint32_t what) noexcept
	{
		m_deferred.fetch_or(what, std::memory_order_acq_rel);
		m_host.requestCallback();
	}

	void ClapPlugin::rescanParams(uint32_t flags) noexcept
	{
		if (!isMainThread())
		{
			m_paramRescan.fetch_or(flags, std::memory_order_acq_rel);
			m_host.requestCallback();
			return;
		}
		uint32_t what = 0;
		if ((flags & CLAP_PARAM_RESCAN_VALUES) != 0)
			what |= plugin::HostParams::Values;
		if ((flags & CLAP_PARAM_RESCAN_TEXT) != 0)
			what |= plugin::HostParams::Text;
		if ((flags & CLAP_PARAM_RESCAN_INFO) != 0)
			what |= plugin::HostParams::Info;
		if ((flags & CLAP_PARAM_RESCAN_ALL) != 0 && !m_active)
		{
			what |= plugin::HostParams::All;
			try
			{
				readParamCookies();
			}
			catch (const std::bad_alloc&)
			{
				m_cookies.clear();
			}
		}
		if (what != 0 && m_hostParams != nullptr)
			m_hostParams->rescanParams(what);
	}

	void ClapPlugin::requestParamFlush() noexcept
	{
		if (m_hostParams != nullptr)
			m_hostParams->requestParamFlush();
	}

	void ClapPlugin::latencyChanged() noexcept
	{
		if (!isMainThread())
			defer(DeferredLatency);
		else if (m_hostLatency != nullptr)
			m_hostLatency->latencyChanged();
	}

	void ClapPlugin::tailChanged() noexcept
	{
		// CLAP's plugins call it on the audio thread; the host reads the tail on the main thread.
		if (!isMainThread())
			defer(DeferredTail);
		else if (m_hostTail != nullptr)
			m_hostTail->tailChanged();
	}

	void ClapPlugin::voiceInfoChanged() noexcept
	{
		if (!isMainThread())
			defer(DeferredVoiceInfo);
		else if (m_hostVoices != nullptr)
			m_hostVoices->voiceInfoChanged();
	}

	void ClapPlugin::markStateDirty() noexcept
	{
		if (!isMainThread())
			defer(DeferredDirty);
		else if (m_hostState != nullptr)
			m_hostState->markStateDirty();
	}

	void ClapPlugin::rescanAudioPorts(uint32_t flags) noexcept
	{
		if (!isMainThread())
		{
			m_audioPortRescan.fetch_or(flags, std::memory_order_acq_rel);
			m_host.requestCallback();
			return;
		}
		if (flags != 0 && m_hostAudioPorts != nullptr)
			m_hostAudioPorts->rescanAudioPorts();
	}

	void ClapPlugin::rescanNotePorts(uint32_t flags) noexcept
	{
		if (!isMainThread())
		{
			m_notePortRescan.fetch_or(flags, std::memory_order_acq_rel);
			m_host.requestCallback();
			return;
		}
		uint32_t what = 0;
		if ((flags & CLAP_NOTE_PORTS_RESCAN_ALL) != 0)
			what |= plugin::HostNotePorts::All;
		if ((flags & CLAP_NOTE_PORTS_RESCAN_NAMES) != 0)
			what |= plugin::HostNotePorts::Names;
		if (what != 0 && m_hostNotePorts != nullptr)
			m_hostNotePorts->rescanNotePorts(what);
	}

	// ---- Note names and remote controls ----

	void ClapPlugin::noteNamesChanged() noexcept
	{
		if (!isMainThread())
			defer(DeferredNoteNames);
		else if (m_hostNoteNames != nullptr)
			m_hostNoteNames->noteNamesChanged();
	}

	std::vector<plugin::NoteName> ClapPlugin::noteNames()
	{
		std::vector<plugin::NoteName> names;
		if (m_noteNames == nullptr || m_noteNames->count == nullptr || m_noteNames->get == nullptr)
			return names;
		const uint32_t count = m_noteNames->count(m_plugin);
		for (uint32_t i = 0; i < count; ++i)
		{
			clap_note_name_t name{};
			if (!m_noteNames->get(m_plugin, i, &name))
				continue;
			names.push_back(plugin::NoteName{text(name.name), name.port, name.channel, name.key});
		}
		return names;
	}

	std::vector<plugin::RemoteControlsPage> ClapPlugin::remoteControlsPages()
	{
		static_assert(CLAP_INVALID_ID == plugin::g_noParam);
		static_assert(CLAP_REMOTE_CONTROLS_COUNT == 8);
		std::vector<plugin::RemoteControlsPage> pages;
		if (m_remoteControls == nullptr || m_remoteControls->count == nullptr || m_remoteControls->get == nullptr)
			return pages;
		const uint32_t count = m_remoteControls->count(m_plugin);
		for (uint32_t i = 0; i < count; ++i)
		{
			clap_remote_controls_page_t page{};
			if (!m_remoteControls->get(m_plugin, i, &page))
				continue;
			plugin::RemoteControlsPage each;
			each.section = text(page.section_name);
			each.name = text(page.page_name);
			each.pageId = page.page_id;
			each.forPreset = page.is_for_preset;
			std::copy(std::begin(page.param_ids), std::end(page.param_ids), each.params.begin());
			pages.push_back(std::move(each));
		}
		return pages;
	}

	bool ClapPlugin::populateContextMenu(uint32_t param, std::vector<plugin::MenuItem>& items)
	{
		items.clear();
		if (m_contextMenu == nullptr || m_contextMenu->populate == nullptr)
			return false;
		clap_context_menu_target_t storage{};
		const clap_context_menu_target_t* target = menuTarget(param, storage);
		clap_context_menu_builder_t builder{};
		builder.ctx = &items;
		builder.add_item = contextMenuAddItem;
		builder.supports = contextMenuSupports;
		if (!m_contextMenu->populate(m_plugin, target, &builder))
		{
			items.clear();
			return false;
		}
		return true;
	}

	bool ClapPlugin::performContextMenuAction(uint32_t param, uint32_t action)
	{
		if (m_contextMenu == nullptr || m_contextMenu->perform == nullptr)
			return false;
		clap_context_menu_target_t storage{};
		const clap_context_menu_target_t* target = menuTarget(param, storage);
		return m_contextMenu->perform(m_plugin, target, action);
	}

	void ClapPlugin::hostMenuClosed(uint32_t popup, bool chosen, uint32_t action) noexcept
	{
		if (popup == 0 || popup != m_popup)
			return;
		m_popup = 0;
		if (chosen)
			static_cast<void>(performContextMenuAction(m_popupParam, action));
	}

	// ---- Editors ----

	bool ClapPlugin::guiIsApiSupported(plugin::WindowApi api, bool floating) const
	{
		if (m_gui == nullptr || m_gui->is_api_supported == nullptr)
			return false;
		if (!floating && !hasFrame(api))
			return false;
		const char* name = clapWindowApi(api);
		return name != nullptr && m_gui->is_api_supported(m_plugin, name, floating);
	}

	bool ClapPlugin::guiCreate(plugin::WindowApi api, bool floating)
	{
		if (m_gui == nullptr || m_gui->create == nullptr || m_guiCreated)
			return false;
		if (!floating && !hasFrame(api))
			return false;
		const char* name = clapWindowApi(api);
		if (name == nullptr)
			return false;
		if (m_gui->is_api_supported != nullptr && !m_gui->is_api_supported(m_plugin, name, floating))
			return false;
		if (!m_gui->create(m_plugin, name, floating))
			return false;
		m_guiCreated = true;
		m_guiFloating = floating;
		// CLAP has the title for floating editors only; the frame of an embedded one has its own.
		if (floating && m_gui->suggest_title != nullptr && !m_descriptor.name.empty())
			m_gui->suggest_title(m_plugin, m_descriptor.name.c_str());
		return true;
	}

	void ClapPlugin::guiDestroy()
	{
		m_popup = 0; // the editor's popup goes with it
		if (m_gui != nullptr && m_guiCreated && m_gui->destroy != nullptr)
			m_gui->destroy(m_plugin);
		m_guiCreated = false;
	}

	bool ClapPlugin::guiSetScale(double scale)
	{
		if (m_gui == nullptr || !m_guiCreated || m_gui->set_scale == nullptr || scale <= 0.0)
			return false;
		return m_gui->set_scale(m_plugin, scale);
	}

	bool ClapPlugin::guiSize(uint32_t& width, uint32_t& height) const
	{
		if (m_gui == nullptr || !m_guiCreated || m_gui->get_size == nullptr)
			return false;
		uint32_t w = 0;
		uint32_t h = 0;
		if (!m_gui->get_size(m_plugin, &w, &h))
			return false;
		width = w;
		height = h;
		return true;
	}

	bool ClapPlugin::guiCanResize() const
	{
		// CLAP allows can_resize, adjust_size, set_size and set_parent only on embedded editors.
		return embedded() && m_gui->can_resize != nullptr && m_gui->can_resize(m_plugin);
	}

	bool ClapPlugin::guiAdjustSize(uint32_t& width, uint32_t& height) const
	{
		uint32_t w = width;
		uint32_t h = height;
		if (!embedded() || m_gui->adjust_size == nullptr || !m_gui->adjust_size(m_plugin, &w, &h))
			return false;
		width = w;
		height = h;
		return true;
	}

	bool ClapPlugin::guiSetSize(uint32_t width, uint32_t height)
	{
		return embedded() && m_gui->set_size != nullptr && m_gui->set_size(m_plugin, width, height);
	}

	bool ClapPlugin::guiSetParent(const plugin::WindowHandle& parent)
	{
		clap_window_t window{};
		return embedded() && m_gui->set_parent != nullptr && clapWindow(parent, window) &&
			m_gui->set_parent(m_plugin, &window);
	}

	bool ClapPlugin::guiSetTransient(const plugin::WindowHandle& owner)
	{
		if (m_gui == nullptr || !m_guiCreated || !m_guiFloating || m_gui->set_transient == nullptr)
			return false;
		clap_window_t window{};
		if (!clapWindow(owner, window))
			return false;
		return m_gui->set_transient(m_plugin, &window);
	}

	bool ClapPlugin::guiShow()
	{
		if (m_gui == nullptr || !m_guiCreated || m_gui->show == nullptr)
			return false;
		return m_gui->show(m_plugin);
	}

	bool ClapPlugin::guiHide()
	{
		if (m_gui == nullptr || !m_guiCreated || m_gui->hide == nullptr)
			return false;
		return m_gui->hide(m_plugin);
	}

	// ---- Timers and file descriptors ----

	void ClapPlugin::timerFired(uint32_t timerId) noexcept
	{
		if (m_timerSupport != nullptr && m_timerSupport->on_timer != nullptr)
			m_timerSupport->on_timer(m_plugin, timerId);
	}

	void ClapPlugin::fileDescriptorReady(int fd, uint32_t flags) noexcept
	{
		if (m_fdSupport != nullptr && m_fdSupport->on_fd != nullptr)
			m_fdSupport->on_fd(m_plugin, fd, clapFileDescriptorFlags(flags));
	}

	// No exception may pass from the host back into the plugin's C code: a failed registration is false.
	bool ClapPlugin::registerTimer(uint32_t periodMs, clap_id& timerId) noexcept
	{
		// CLAP allows it on the main thread only, where the host's list is safe to change while idle() serves it.
		if (!isMainThread() || m_hostTimers == nullptr)
			return false;
		try
		{
			const uint32_t id = m_hostTimers->registerTimer(periodMs);
			if (id == 0)
				return false;
			timerId = id;
			return true;
		}
		catch (...)
		{
			return false;
		}
	}

	bool ClapPlugin::unregisterTimer(clap_id timerId) noexcept
	{
		if (!isMainThread() || m_hostTimers == nullptr)
			return false;
		try
		{
			return m_hostTimers->unregisterTimer(timerId);
		}
		catch (...)
		{
			return false;
		}
	}

	bool ClapPlugin::requestGuiResize(uint32_t width, uint32_t height) noexcept
	{
		if (m_hostGui == nullptr)
			return false;
		if (!isMainThread())
		{
			m_guiResize.store((static_cast<uint64_t>(width) << 32) | height, std::memory_order_release);
			m_host.requestCallback();
			return true; // CLAP: off the main thread this only acknowledges the request
		}
		return m_hostGui->guiRequestResize(width, height);
	}

	bool ClapPlugin::requestGuiShow() noexcept
	{
		if (m_hostGui == nullptr)
			return false;
		if (!isMainThread())
		{
			defer(DeferredGuiShow);
			return true;
		}
		return m_hostGui->guiRequestShow();
	}

	bool ClapPlugin::requestGuiHide() noexcept
	{
		if (m_hostGui == nullptr)
			return false;
		if (!isMainThread())
		{
			defer(DeferredGuiHide);
			return true;
		}
		return m_hostGui->guiRequestHide();
	}

	void ClapPlugin::guiClosed(bool destroyed) noexcept
	{
		if (m_hostGui == nullptr)
			return;
		if (!isMainThread())
		{
			m_guiClosed.store(static_cast<uint8_t>(destroyed ? 2 : 1), std::memory_order_release);
			m_host.requestCallback();
			return;
		}
		m_hostGui->guiClosed(destroyed);
	}

	bool ClapPlugin::hostMenuPopulate(
		const clap_context_menu_target_t* target, const clap_context_menu_builder_t* builder) noexcept
	{
		if (!isMainThread() || m_hostContextMenu == nullptr || builder == nullptr || builder->add_item == nullptr)
			return false;
		uint32_t param = plugin::g_noParam;
		if (!menuTargetParam(target, param))
			return false;
		try
		{
			std::vector<plugin::MenuItem> items;
			if (!m_hostContextMenu->populateHostContextMenu(param, items))
				return false;
			for (const plugin::MenuItem& item : items)
				if (!addHostMenuItem(builder, item))
					return false;
		}
		catch (const std::exception&)
		{
			return false;
		}
		return true;
	}

	bool ClapPlugin::hostMenuPerform(const clap_context_menu_target_t* target, uint32_t action) noexcept
	{
		if (!isMainThread() || m_hostContextMenu == nullptr)
			return false;
		uint32_t param = plugin::g_noParam;
		if (!menuTargetParam(target, param))
			return false;
		return m_hostContextMenu->performHostContextMenuAction(param, action);
	}

	bool ClapPlugin::hostMenuCanPopup() const noexcept
	{
		return isMainThread() && m_hostContextMenu != nullptr && m_hostContextMenu->hostContextMenuCanPopup();
	}

	bool ClapPlugin::hostMenuPopup(const clap_context_menu_target_t* target, int32_t x, int32_t y) noexcept
	{
		if (!isMainThread() || m_hostContextMenu == nullptr)
			return false;
		uint32_t param = plugin::g_noParam;
		if (!menuTargetParam(target, param))
			return false;
		try
		{
			// The plugin's own entries go with GNUbase's, if it has any and the host can show them.
			std::vector<plugin::MenuItem> items;
			if (m_hostMenuPopup != nullptr && populateContextMenu(param, items))
				items = popupItems(std::move(items));
			if (m_hostMenuPopup == nullptr || items.empty())
			{
				if (!m_hostContextMenu->hostContextMenuPopup(param, x, y))
					return false;
				m_popup = 0; // it replaced one with the plugin's entries
				return true;
			}
			const uint32_t popup = m_hostMenuPopup->popUpHostMenu(param, items, x, y);
			if (popup == 0)
				return false; // a popup that is still open stays
			m_popup = popup;
			m_popupParam = param;
			return true;
		}
		catch (const std::exception&)
		{
			return false;
		}
	}

	bool ClapPlugin::registerFileDescriptor(int fd, clap_posix_fd_flags_t flags) noexcept
	{
		// As with the timers, CLAP allows it on the main thread only.
		if (!isMainThread() || m_hostFileDescriptors == nullptr)
			return false;
		try
		{
			return m_hostFileDescriptors->registerFileDescriptor(fd, fileDescriptorFlags(flags));
		}
		catch (...)
		{
			return false;
		}
	}

	bool ClapPlugin::modifyFileDescriptor(int fd, clap_posix_fd_flags_t flags) noexcept
	{
		if (!isMainThread() || m_hostFileDescriptors == nullptr)
			return false;
		try
		{
			return m_hostFileDescriptors->modifyFileDescriptor(fd, fileDescriptorFlags(flags));
		}
		catch (...)
		{
			return false;
		}
	}

	bool ClapPlugin::unregisterFileDescriptor(int fd) noexcept
	{
		if (!isMainThread() || m_hostFileDescriptors == nullptr)
			return false;
		try
		{
			return m_hostFileDescriptors->unregisterFileDescriptor(fd);
		}
		catch (...)
		{
			return false;
		}
	}
}
