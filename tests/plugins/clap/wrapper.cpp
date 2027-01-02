// SPDX-License-Identifier: GPL-3.0-or-later
// Turns a test plugin (common/testplugin.h) into a CLAP plugin: the entry point, a factory with one plugin, and the
// audio-ports, configurable-audio-ports, audio-ports-activation, note-ports, note-name, remote-controls, context-menu,
// params, state, latency, tail, render, voice-info and gui extensions, and GNUbase's low-latency one. Linked into every
// .clap test plugin.
#include "../common/testplugin.h"
#include "plugin/clap/lowlatency.h"
#include "testutils/cocoaview.h"

#include <ARA_API/ARACLAP.h>
#include <clap/clap.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace gnubase::testplugins
{
	namespace
	{
		const char* const g_effectFeatures[] = {
			CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_UTILITY, CLAP_PLUGIN_FEATURE_STEREO, nullptr};
		const char* const g_instrumentFeatures[] = {
			CLAP_PLUGIN_FEATURE_INSTRUMENT, CLAP_PLUGIN_FEATURE_SYNTHESIZER, CLAP_PLUGIN_FEATURE_STEREO, nullptr};
		const char* const g_araFeatures[] = {
			CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_ARA_SUPPORTED, nullptr};
		const char* const g_analyzerFeatures[] = {CLAP_PLUGIN_FEATURE_ANALYZER, nullptr};

		const clap_plugin_descriptor_t& clapDescriptor()
		{
			static const clap_plugin_descriptor_t descriptor = []
			{
				const Descriptor& plugin = pluginDescriptor();
				clap_plugin_descriptor_t d{};
				d.clap_version = CLAP_VERSION;
				d.id = plugin.id;
				d.name = plugin.name;
				d.vendor = "GNUbase";
				d.url = "https://github.com/GNUbase/GNUbase";
				d.manual_url = "";
				d.support_url = "";
				d.version = "0.1.0";
				d.description = plugin.description;
				if (plugin.instrument)
					d.features = g_instrumentFeatures;
				else if (plugin.analyzer)
					d.features = g_analyzerFeatures;
				else if (plugin.araFactory != nullptr)
					d.features = g_araFeatures;
				else
					d.features = g_effectFeatures;
				return d;
			}();
			return descriptor;
		}

		void copyName(char* to, size_t size, const char* from)
		{
			std::snprintf(to, size, "%s", from);
		}

		class ClapEventInput : public EventInput
		{
		public:
			explicit ClapEventInput(const clap_input_events_t* events) : m_events(events) {}

			uint32_t size() const override { return m_events != nullptr ? m_events->size(m_events) : 0; }

			bool get(uint32_t index, Event& event) const override
			{
				const clap_event_header_t* header = m_events->get(m_events, index);
				if (header == nullptr || header->space_id != CLAP_CORE_EVENT_SPACE_ID)
					return false;
				event.time = header->time;
				switch (header->type)
				{
				case CLAP_EVENT_NOTE_ON:
				case CLAP_EVENT_NOTE_OFF:
				{
					const auto* note = reinterpret_cast<const clap_event_note_t*>(header);
					event.type = header->type == CLAP_EVENT_NOTE_ON ? EventType::NoteOn : EventType::NoteOff;
					event.noteId = note->note_id;
					event.port = note->port_index;
					event.channel = note->channel;
					event.key = note->key;
					event.value = note->velocity;
					return true;
				}
				case CLAP_EVENT_MIDI:
				{
					const auto* midi = reinterpret_cast<const clap_event_midi_t*>(header);
					const int status = midi->data[0] & 0xf0;
					if (status != 0x80 && status != 0x90)
						return false;
					event.type = status == 0x90 && midi->data[2] > 0 ? EventType::NoteOn : EventType::NoteOff;
					event.port = static_cast<int16_t>(midi->port_index);
					event.channel = static_cast<int16_t>(midi->data[0] & 0x0f);
					event.key = static_cast<int16_t>(midi->data[1]);
					event.value = midi->data[2] / 127.0;
					return true;
				}
				case CLAP_EVENT_PARAM_VALUE:
				{
					const auto* param = reinterpret_cast<const clap_event_param_value_t*>(header);
					event.type = EventType::ParamValue;
					event.paramId = param->param_id;
					event.value = param->value;
					return true;
				}
				default:
					return false;
				}
			}

		private:
			const clap_input_events_t* m_events;
		};

		uint16_t noteType(EventType type)
		{
			switch (type)
			{
			case EventType::NoteOn:
				return CLAP_EVENT_NOTE_ON;
			case EventType::NoteOff:
				return CLAP_EVENT_NOTE_OFF;
			default:
				return CLAP_EVENT_NOTE_END;
			}
		}

		class ClapEventOutput : public EventOutput
		{
		public:
			explicit ClapEventOutput(const clap_output_events_t* events) : m_events(events) {}

			bool push(const Event& event) override
			{
				if (m_events == nullptr)
					return false;
				clap_event_header_t header{};
				header.time = event.time;
				header.space_id = CLAP_CORE_EVENT_SPACE_ID;
				switch (event.type)
				{
				case EventType::NoteOn:
				case EventType::NoteOff:
				case EventType::NoteEnd:
				{
					clap_event_note_t note{};
					note.header = header;
					note.header.size = sizeof(note);
					note.header.type = noteType(event.type);
					note.note_id = event.noteId;
					note.port_index = event.port;
					note.channel = event.channel;
					note.key = event.key;
					note.velocity = event.value;
					return m_events->try_push(m_events, &note.header);
				}
				case EventType::ParamValue:
				{
					clap_event_param_value_t param{};
					param.header = header;
					param.header.size = sizeof(param);
					param.header.type = CLAP_EVENT_PARAM_VALUE;
					param.param_id = event.paramId;
					param.cookie = nullptr;
					param.note_id = -1;
					param.port_index = -1;
					param.channel = -1;
					param.key = -1;
					param.value = event.value;
					return m_events->try_push(m_events, &param.header);
				}
				case EventType::GestureBegin:
				case EventType::GestureEnd:
				{
					clap_event_param_gesture_t gesture{};
					gesture.header = header;
					gesture.header.size = sizeof(gesture);
					gesture.header.type =
						static_cast<uint16_t>(event.type == EventType::GestureBegin ? CLAP_EVENT_PARAM_GESTURE_BEGIN
																					: CLAP_EVENT_PARAM_GESTURE_END);
					gesture.param_id = event.paramId;
					return m_events->try_push(m_events, &gesture.header);
				}
				}
				return false;
			}

		private:
			const clap_output_events_t* m_events;
		};

		class ClapPlugin : public Host
		{
		public:
			explicit ClapPlugin(const clap_host_t* host) : m_host(host), m_core(createPlugin(*this))
			{
				m_plugin.desc = &clapDescriptor();
				m_plugin.plugin_data = this;
				m_plugin.init = [](const clap_plugin_t* plugin) { return self(plugin)->init(); };
				m_plugin.destroy = [](const clap_plugin_t* plugin)
				{ const std::unique_ptr<ClapPlugin> owner(self(plugin)); };
				m_plugin.activate = [](const clap_plugin_t* plugin, double sampleRate, uint32_t, uint32_t maxFrames)
				{
					self(plugin)->activate(sampleRate, maxFrames);
					return true;
				};
				m_plugin.deactivate = [](const clap_plugin_t* plugin) { self(plugin)->m_core->deactivate(); };
				m_plugin.start_processing = [](const clap_plugin_t*) { return true; };
				m_plugin.stop_processing = [](const clap_plugin_t*) {};
				m_plugin.reset = [](const clap_plugin_t* plugin) { self(plugin)->m_core->resetState(); };
				m_plugin.process = [](const clap_plugin_t* plugin, const clap_process_t* process)
				{ return self(plugin)->process(*process); };
				m_plugin.get_extension = [](const clap_plugin_t*, const char* id) { return extension(id); };
				m_plugin.on_main_thread = [](const clap_plugin_t*) {};
			}

			const clap_plugin_t* plugin() const { return &m_plugin; }

			void requestRestart() override { m_host->request_restart(m_host); }
			void requestValuesRescan() override {} // only test:stall asks, which only the test format has

		private:
			static ClapPlugin* self(const clap_plugin_t* plugin)
			{
				return static_cast<ClapPlugin*>(plugin->plugin_data);
			}

			// The host's extensions are looked up in init, as CLAP requires.
			bool init()
			{
				m_hostLatency =
					static_cast<const clap_host_latency_t*>(m_host->get_extension(m_host, CLAP_EXT_LATENCY));
				m_hostParams = static_cast<const clap_host_params_t*>(m_host->get_extension(m_host, CLAP_EXT_PARAMS));
				m_hostGui = static_cast<const clap_host_gui_t*>(m_host->get_extension(m_host, CLAP_EXT_GUI));
				return true;
			}

			// CLAP: a plugin whose latency changed tells the host during activate.
			void activate(double sampleRate, uint32_t maxFrames)
			{
				m_sampleRate = sampleRate;
				m_core->activate(sampleRate, maxFrames);
				const uint32_t latency = m_core->latency();
				if (latency != m_reportedLatency && m_hostLatency != nullptr && m_hostLatency->changed != nullptr)
					m_hostLatency->changed(m_host);
				m_reportedLatency = latency;
			}

			// CLAP: after loading a state, the host reads the parameter values again.
			void rescanValues()
			{
				if (m_hostParams != nullptr && m_hostParams->rescan != nullptr)
					m_hostParams->rescan(m_host, CLAP_PARAM_RESCAN_VALUES);
			}

			clap_process_status process(const clap_process_t& process)
			{
				const ClapEventInput in(process.in_events);
				ClapEventOutput out(process.out_events);
				ProcessBlock block;
				const bool instrument = pluginDescriptor().instrument;
				const bool sidechain = pluginDescriptor().sidechain;
				if (process.audio_inputs_count > 0)
				{
					if (instrument)
					{
						if (sidechain)
						{
							block.sidechain = process.audio_inputs[0].data32;
							block.sidechainChannels = process.audio_inputs[0].channel_count;
						}
					}
					else
					{
						block.inputs = process.audio_inputs[0].data32;
						block.inputChannels = process.audio_inputs[0].channel_count;
						if (sidechain && process.audio_inputs_count > 1)
						{
							block.sidechain = process.audio_inputs[1].data32;
							block.sidechainChannels = process.audio_inputs[1].channel_count;
						}
					}
				}
				if (process.audio_outputs_count > 0)
				{
					block.outputs = process.audio_outputs[0].data32;
					block.outputChannels = process.audio_outputs[0].channel_count;
					process.audio_outputs[0].constant_mask = 0;
				}
				block.frames = process.frames_count;
				if (process.transport != nullptr)
				{
					block.position = std::llround(
						static_cast<double>(process.transport->song_pos_seconds) / CLAP_SECTIME_FACTOR * m_sampleRate);
					block.playing = (process.transport->flags & CLAP_TRANSPORT_IS_PLAYING) != 0;
				}
				block.events = &in;
				block.outEvents = &out;
				m_core->process(block);
				return CLAP_PROCESS_CONTINUE;
			}

			static const void* extension(const char* id);

		public: // callbacks of the extensions below
			static uint32_t audioPortCount(const clap_plugin_t* /*plugin*/, bool isInput)
			{
				const bool instrument = pluginDescriptor().instrument;
				if (!isInput)
					return 1;
				if (instrument)
					return pluginDescriptor().sidechain ? 1 : 0;
				return pluginDescriptor().sidechain ? 2 : 1;
			}

			static bool audioPortInfo(
				const clap_plugin_t* plugin, uint32_t index, bool isInput, clap_audio_port_info_t* info)
			{
				const ClapPlugin* self = ClapPlugin::self(plugin);
				const bool instrument = pluginDescriptor().instrument;
				if (index >= audioPortCount(plugin, isInput))
					return false;
				const bool side = isInput && (instrument || index == 1);
				const uint32_t channels = isInput ? self->m_inputChannels : self->m_outputChannels;
				const char* name = "Main Out";
				if (side)
					name = "Side-chain In";
				else if (isInput)
					name = "Main In";
				info->id = index;
				copyName(info->name, sizeof(info->name), name);
				info->flags = side ? 0 : CLAP_AUDIO_PORT_IS_MAIN;
				info->channel_count = channels;
				info->port_type = channels == 1 ? CLAP_PORT_MONO : CLAP_PORT_STEREO;
				info->in_place_pair = CLAP_INVALID_ID;
				return true;
			}

			// ConfigurableAudioPorts: the main ports only, mono or stereo, all requests or none, as the test format.
			static uint32_t inputPortCount()
			{
				const bool instrument = pluginDescriptor().instrument;
				if (instrument)
					return pluginDescriptor().sidechain ? 1 : 0;
				return pluginDescriptor().sidechain ? 2 : 1;
			}

			static bool validConfiguration(
				const clap_plugin_t* plugin, const clap_audio_port_configuration_request_t* requests, uint32_t count)
			{
				if (plugin == nullptr || (requests == nullptr && count > 0))
					return false;
				const uint32_t inputs = inputPortCount();
				for (uint32_t i = 0; i < count; ++i)
				{
					const clap_audio_port_configuration_request_t& request = requests[i];
					const uint32_t ports = request.is_input ? inputs : 1;
					if (request.port_index >= ports || request.channel_count == 0 || request.channel_count > 2 ||
						request.port_type == nullptr)
						return false;
					const char* expected = request.channel_count == 1 ? CLAP_PORT_MONO : CLAP_PORT_STEREO;
					if (std::strcmp(request.port_type, expected) != 0)
						return false;
				}
				return true;
			}

			static bool canApplyConfiguration(
				const clap_plugin_t* plugin, const clap_audio_port_configuration_request_t* requests, uint32_t count)
			{
				return validConfiguration(plugin, requests, count);
			}

			static bool applyConfiguration(
				const clap_plugin_t* plugin, const clap_audio_port_configuration_request_t* requests, uint32_t count)
			{
				if (!validConfiguration(plugin, requests, count))
					return false;
				ClapPlugin* self = ClapPlugin::self(plugin);
				for (uint32_t i = 0; i < count; ++i)
				{
					const clap_audio_port_configuration_request_t& request = requests[i];
					if (request.is_input)
						self->m_inputChannels = request.channel_count;
					else
						self->m_outputChannels = request.channel_count;
				}
				return true;
			}

			// AudioPortsActivation: the test plugins switch ports only while inactive.
			static bool canActivateWhileProcessing(const clap_plugin_t* /*plugin*/) { return false; }

			static bool setActive(const clap_plugin_t* /*plugin*/, bool /*input*/, uint32_t /*index*/, bool /*active*/,
				uint32_t /*sampleSize*/)
			{
				return true;
			}

			static uint32_t notePortCount(const clap_plugin_t* /*plugin*/, bool isInput) { return isInput ? 1 : 0; }

			static bool notePortInfo(
				const clap_plugin_t* /*plugin*/, uint32_t index, bool isInput, clap_note_port_info_t* info)
			{
				if (index != 0 || !isInput)
					return false;
				info->id = 0;
				info->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
				info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
				copyName(info->name, sizeof(info->name), "Notes");
				return true;
			}

			// The instrument names two keys; an effect has no note names, so it has no note-name extension.
			static uint32_t noteNameCount(const clap_plugin_t* /*plugin*/) { return 2; }

			static bool noteName(const clap_plugin_t* /*plugin*/, uint32_t index, clap_note_name_t* name)
			{
				if (index > 1)
					return false;
				*name = clap_note_name_t{};
				name->port = -1;
				name->channel = -1;
				name->key = index == 0 ? 36 : 38;
				copyName(name->name, sizeof(name->name), index == 0 ? "Kick" : "Snare");
				return true;
			}

			// One page of the plugin's first parameters, as an editor would offer them to a hardware controller.
			static uint32_t remoteControlsCount(const clap_plugin_t* /*plugin*/) { return 1; }

			static bool remoteControlsPage(
				const clap_plugin_t* plugin, uint32_t index, clap_remote_controls_page_t* page)
			{
				if (index != 0)
					return false;
				*page = clap_remote_controls_page_t{};
				copyName(page->section_name, sizeof(page->section_name), "Main");
				copyName(page->page_name, sizeof(page->page_name), "Macros");
				page->page_id = 7;
				page->is_for_preset = false;
				const std::vector<ParamInfo>& params = self(plugin)->m_core->params();
				for (size_t i = 0; i < CLAP_REMOTE_CONTROLS_COUNT; ++i)
					page->param_ids[i] = i < params.size() ? params[i].id : CLAP_INVALID_ID;
				return true;
			}

			// ContextMenu: the test format's entries, which no test plugin's actions change a parameter for.
			static bool contextMenuPopulate(const clap_plugin_t* /*plugin*/, const clap_context_menu_target_t* target,
				const clap_context_menu_builder_t* builder)
			{
				if (builder == nullptr || builder->add_item == nullptr)
					return false;
				if (target != nullptr && target->kind == CLAP_CONTEXT_MENU_TARGET_KIND_PARAM)
				{
					if (target->id != 0)
						return false;
					clap_context_menu_entry_t max{};
					max.label = "Max";
					max.is_enabled = true;
					max.action_id = 3;
					return builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_ENTRY, &max);
				}
				if (target != nullptr && target->kind != CLAP_CONTEXT_MENU_TARGET_KIND_GLOBAL)
					return false;
				clap_context_menu_entry_t reset{};
				reset.label = "Reset Value";
				reset.is_enabled = true;
				reset.action_id = 1;
				if (!builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_ENTRY, &reset))
					return false;
				if (!builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_SEPARATOR, nullptr))
					return false;
				clap_context_menu_entry_t set{};
				set.label = "Set Value";
				set.is_enabled = true;
				set.action_id = 2;
				return builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_ENTRY, &set);
			}

			static bool contextMenuPerform(
				const clap_plugin_t* /*plugin*/, const clap_context_menu_target_t* /*target*/, clap_id /*actionId*/)
			{
				return false;
			}

			static uint32_t paramCount(const clap_plugin_t* plugin)
			{
				return static_cast<uint32_t>(self(plugin)->m_core->params().size());
			}

			static bool paramInfo(const clap_plugin_t* plugin, uint32_t index, clap_param_info_t* info)
			{
				const std::vector<ParamInfo>& params = self(plugin)->m_core->params();
				if (index >= params.size())
					return false;
				const ParamInfo& param = params[index];
				info->id = param.id;
				info->flags = CLAP_PARAM_IS_AUTOMATABLE;
				if (param.stepped)
					info->flags |= CLAP_PARAM_IS_STEPPED;
				if (param.valueNames != nullptr)
					info->flags |= CLAP_PARAM_IS_ENUM;
				info->cookie = nullptr;
				copyName(info->name, sizeof(info->name), param.name);
				copyName(info->module, sizeof(info->module), "");
				info->min_value = param.minValue;
				info->max_value = param.maxValue;
				info->default_value = param.defaultValue;
				return true;
			}

			static bool paramValue(const clap_plugin_t* plugin, clap_id id, double* value)
			{
				return self(plugin)->m_core->paramValue(id, *value);
			}

			static bool valueToText(const clap_plugin_t* plugin, clap_id id, double value, char* text, uint32_t size)
			{
				return self(plugin)->m_core->valueToText(id, value, text, size);
			}

			static bool textToValue(const clap_plugin_t* plugin, clap_id id, const char* text, double* value)
			{
				return self(plugin)->m_core->textToValue(id, text, *value);
			}

			static void flush(
				const clap_plugin_t* plugin, const clap_input_events_t* in, const clap_output_events_t* /*out*/)
			{
				const ClapEventInput events(in);
				for (uint32_t i = 0; i < events.size(); ++i)
				{
					Event event;
					if (events.get(i, event) && event.type == EventType::ParamValue)
						self(plugin)->m_core->setParam(event.paramId, event.value);
				}
			}

			static bool saveState(const clap_plugin_t* plugin, const clap_ostream_t* stream)
			{
				const std::vector<uint8_t> bytes = self(plugin)->m_core->saveState();
				size_t written = 0;
				while (written < bytes.size())
				{
					const int64_t count = stream->write(stream, bytes.data() + written, bytes.size() - written);
					if (count <= 0)
						return false;
					written += static_cast<size_t>(count);
				}
				return true;
			}

			static bool loadState(const clap_plugin_t* plugin, const clap_istream_t* stream)
			{
				std::vector<uint8_t> bytes;
				constexpr size_t chunk = 65536;
				for (;;)
				{
					const size_t at = bytes.size();
					bytes.resize(at + chunk);
					const int64_t count = stream->read(stream, bytes.data() + at, chunk);
					if (count < 0)
						return false;
					bytes.resize(at + static_cast<size_t>(count));
					if (count == 0)
						break;
				}
				if (!self(plugin)->m_core->loadState(bytes.data(), bytes.size()))
					return false;
				self(plugin)->rescanValues();
				return true;
			}

			// The preset-discovery factory names plugin-internal presets; loading one applies it to the plugin.
			static bool fromLocation(
				const clap_plugin_t* plugin, uint32_t locationKind, const char* location, const char* loadKey)
			{
				if (locationKind != CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN || location != nullptr ||
					loadKey == nullptr || !self(plugin)->m_core->loadPreset(loadKey))
					return false;
				self(plugin)->rescanValues();
				return true;
			}

			static uint32_t latency(const clap_plugin_t* plugin) { return self(plugin)->m_core->latency(); }

			static bool setLowLatency(const clap_plugin_t* plugin, bool enabled)
			{
				self(plugin)->m_core->setLowLatency(enabled);
				return true;
			}

			static bool lowLatency(const clap_plugin_t* plugin) { return self(plugin)->m_core->lowLatency(); }

			// The longest tail at the sample rate of the activation: the synth's longest release.
			static uint32_t tail(const clap_plugin_t* plugin)
			{
				const double seconds = self(plugin)->m_core->tailSeconds();
				return static_cast<uint32_t>(std::ceil(seconds * self(plugin)->m_sampleRate));
			}

			// Voices: every test plugin reports the same 16 of 32 voices the test format does.
			static bool voiceInfo(const clap_plugin_t* /*plugin*/, clap_voice_info_t* info)
			{
				if (info == nullptr)
					return false;
				*info = clap_voice_info_t{};
				info->voice_count = 16;
				info->voice_capacity = 32;
				return true;
			}

			// The render extension: the test plugins don't depend on real time, and take every mode.
			static bool hasHardRealtimeRequirement(const clap_plugin_t* /*plugin*/) { return false; }
			static bool setRenderMode(const clap_plugin_t* /*plugin*/, clap_plugin_render_mode /*mode*/)
			{
				return true;
			}

			static const ARA::ARAFactory* araFactory(const clap_plugin_t* /*plugin*/)
			{
				return static_cast<const ARA::ARAFactory*>(pluginDescriptor().araFactory());
			}

			static const ARA::ARAPlugInExtensionInstance* bindToAra(const clap_plugin_t* plugin,
				ARA::ARADocumentControllerRef controller, ARA::ARAPlugInInstanceRoleFlags known,
				ARA::ARAPlugInInstanceRoleFlags assigned)
			{
				return static_cast<const ARA::ARAPlugInExtensionInstance*>(
					ClapPlugin::self(plugin)->m_core->bindToAra(controller, known, assigned));
			}

			// Gui: a fake editor that records its size and passes host requests on, so tests reach a GUI without a
			// window. Wayland is floating-only, as the wrapper's Gui says.
			static bool guiIsApiSupported(const clap_plugin_t* /*plugin*/, const char* api, bool floating)
			{
				if (!knownWindowApi(api))
					return false;
				return std::strcmp(api, CLAP_WINDOW_API_WAYLAND) != 0 || floating;
			}

			static bool guiGetPreferredApi(const clap_plugin_t* /*plugin*/, const char** /*api*/, bool* /*floating*/)
			{
				return false;
			}

			static bool guiCreate(const clap_plugin_t* plugin, const char* api, bool floating)
			{
				ClapPlugin* self = ClapPlugin::self(plugin);
				if (self->m_guiCreated || !guiIsApiSupported(plugin, api, floating))
					return false;
				self->m_guiCreated = true;
				self->m_guiFloating = floating;
				self->m_guiApi = api != nullptr ? api : "";
				self->m_guiWidth = 640;
				self->m_guiHeight = 480;
				return true;
			}

			static void guiDestroy(const clap_plugin_t* plugin)
			{
				ClapPlugin* self = ClapPlugin::self(plugin);
#ifdef __APPLE__
				test::removeCocoaView(self->m_guiView);
#endif
				self->m_guiCreated = false;
				self->m_guiApi.clear();
				self->m_guiTitle.clear();
			}

			static bool guiSetScale(const clap_plugin_t* plugin, double scale)
			{
				return ClapPlugin::self(plugin)->m_guiCreated && scale > 0.0;
			}

			static bool guiGetSize(const clap_plugin_t* plugin, uint32_t* width, uint32_t* height)
			{
				const ClapPlugin* self = ClapPlugin::self(plugin);
				if (!self->m_guiCreated || width == nullptr || height == nullptr)
					return false;
				*width = self->m_guiWidth;
				*height = self->m_guiHeight;
				return true;
			}

			static bool guiCanResize(const clap_plugin_t* plugin) { return ClapPlugin::self(plugin)->m_guiCreated; }

			static bool guiGetResizeHints(const clap_plugin_t* plugin, clap_gui_resize_hints_t* hints)
			{
				if (!ClapPlugin::self(plugin)->m_guiCreated || hints == nullptr)
					return false;
				*hints = clap_gui_resize_hints_t{};
				hints->can_resize_horizontally = true;
				hints->can_resize_vertically = true;
				return true;
			}

			static bool guiAdjustSize(const clap_plugin_t* plugin, uint32_t* width, uint32_t* height)
			{
				if (!ClapPlugin::self(plugin)->m_guiCreated || width == nullptr || height == nullptr)
					return false;
				*width = ((*width + 15) / 16) * 16;
				*height = ((*height + 15) / 16) * 16;
				return true;
			}

			static bool guiSetSize(const clap_plugin_t* plugin, uint32_t width, uint32_t height)
			{
				ClapPlugin* self = ClapPlugin::self(plugin);
				if (!self->m_guiCreated || width == 0 || height == 0)
					return false;
				self->m_guiWidth = width;
				self->m_guiHeight = height;
				return true;
			}

			static bool guiSetParent(const clap_plugin_t* plugin, const clap_window_t* window)
			{
				const ClapPlugin* self = ClapPlugin::self(plugin);
				const bool fits = self->m_guiCreated && !self->m_guiFloating && self->validWindow(window);
#ifdef __APPLE__
				if (fits && self->m_guiApi == CLAP_WINDOW_API_COCOA)
				{
					id& view = ClapPlugin::self(plugin)->m_guiView;
					test::removeCocoaView(view);
					view = test::addCocoaView(window->cocoa, self->m_guiWidth, self->m_guiHeight);
				}
#endif
				return fits;
			}

			static bool guiSetTransient(const clap_plugin_t* plugin, const clap_window_t* window)
			{
				const ClapPlugin* self = ClapPlugin::self(plugin);
				return self->m_guiCreated && self->m_guiFloating && self->validWindow(window);
			}

			static void guiSuggestTitle(const clap_plugin_t* plugin, const char* title)
			{
				ClapPlugin* self = ClapPlugin::self(plugin);
				if (self->m_guiCreated && title != nullptr)
					self->m_guiTitle = title;
			}

			static bool guiShow(const clap_plugin_t* plugin)
			{
				const ClapPlugin* self = ClapPlugin::self(plugin);
				if (!self->m_guiCreated)
					return false;
				// The test editor reports the requests so tests can see them reach the host.
				self->m_core->editorShown();
				if (self->m_hostGui != nullptr && self->m_hostGui->request_show != nullptr)
					self->m_hostGui->request_show(self->m_host);
				if (self->m_hostGui != nullptr && self->m_hostGui->request_resize != nullptr)
					self->m_hostGui->request_resize(self->m_host, self->m_guiWidth, self->m_guiHeight);
				return true;
			}

			static bool guiHide(const clap_plugin_t* plugin)
			{
				const ClapPlugin* self = ClapPlugin::self(plugin);
				if (!self->m_guiCreated)
					return false;
				if (self->m_hostGui != nullptr)
				{
					if (self->m_hostGui->request_hide != nullptr)
						self->m_hostGui->request_hide(self->m_host);
					if (self->m_guiFloating && self->m_hostGui->closed != nullptr)
						self->m_hostGui->closed(self->m_host, false); // as when the user closes a floating window
				}
				return true;
			}

		private:
			static bool knownWindowApi(const char* api)
			{
				if (api == nullptr)
					return false;
				return std::strcmp(api, CLAP_WINDOW_API_WIN32) == 0 || std::strcmp(api, CLAP_WINDOW_API_COCOA) == 0 ||
					std::strcmp(api, CLAP_WINDOW_API_X11) == 0 || std::strcmp(api, CLAP_WINDOW_API_WAYLAND) == 0;
			}

			bool validWindow(const clap_window_t* window) const
			{
				if (window == nullptr || window->api == nullptr || m_guiApi != window->api)
					return false;
				if (std::strcmp(window->api, CLAP_WINDOW_API_X11) == 0)
					return window->x11 != 0;
				return window->ptr != nullptr;
			}

			clap_plugin_t m_plugin{};
			const clap_host_t* m_host;
			const clap_host_latency_t* m_hostLatency = nullptr;
			const clap_host_params_t* m_hostParams = nullptr;
			const clap_host_gui_t* m_hostGui = nullptr;
			uint32_t m_reportedLatency = 0; // a CLAP host assumes no latency until it is told
			double m_sampleRate = 0.0;
			std::unique_ptr<TestPlugin> m_core;
			// The fake editor.
			bool m_guiCreated = false;
			bool m_guiFloating = false;
			std::string m_guiApi;
#ifdef __APPLE__
			id m_guiView = nil; // in its parent
#endif
			std::string m_guiTitle;
			uint32_t m_guiWidth = 640;
			uint32_t m_guiHeight = 480;
			uint32_t m_inputChannels = g_channels;
			uint32_t m_outputChannels = g_channels;
		};

		const clap_plugin_audio_ports_t g_audioPorts = {ClapPlugin::audioPortCount, ClapPlugin::audioPortInfo};
		const clap_plugin_configurable_audio_ports_t g_configurableAudioPorts = {
			ClapPlugin::canApplyConfiguration, ClapPlugin::applyConfiguration};
		const clap_plugin_audio_ports_activation_t g_audioPortsActivation = {
			ClapPlugin::canActivateWhileProcessing, ClapPlugin::setActive};
		const clap_plugin_note_ports_t g_notePorts = {ClapPlugin::notePortCount, ClapPlugin::notePortInfo};
		const clap_plugin_note_name_t g_noteNames = {ClapPlugin::noteNameCount, ClapPlugin::noteName};
		const clap_plugin_context_menu_t g_contextMenu = {
			ClapPlugin::contextMenuPopulate, ClapPlugin::contextMenuPerform};
		const clap_plugin_remote_controls_t g_remoteControls = {
			ClapPlugin::remoteControlsCount, ClapPlugin::remoteControlsPage};
		const clap_plugin_params_t g_params = {ClapPlugin::paramCount, ClapPlugin::paramInfo, ClapPlugin::paramValue,
			ClapPlugin::valueToText, ClapPlugin::textToValue, ClapPlugin::flush};
		const clap_plugin_state_t g_state = {ClapPlugin::saveState, ClapPlugin::loadState};
		const clap_plugin_preset_load_t g_presetLoad = {ClapPlugin::fromLocation};
		const clap_plugin_latency_t g_latency = {ClapPlugin::latency};
		const clap_plugin_gnubase_low_latency_t g_lowLatency = {ClapPlugin::setLowLatency, ClapPlugin::lowLatency};
		const clap_plugin_tail_t g_tail = {ClapPlugin::tail};
		const clap_plugin_voice_info_t g_voiceInfo = {ClapPlugin::voiceInfo};
		const clap_plugin_render_t g_render = {ClapPlugin::hasHardRealtimeRequirement, ClapPlugin::setRenderMode};
		const clap_plugin_gui_t g_gui = {ClapPlugin::guiIsApiSupported, ClapPlugin::guiGetPreferredApi,
			ClapPlugin::guiCreate, ClapPlugin::guiDestroy, ClapPlugin::guiSetScale, ClapPlugin::guiGetSize,
			ClapPlugin::guiCanResize, ClapPlugin::guiGetResizeHints, ClapPlugin::guiAdjustSize, ClapPlugin::guiSetSize,
			ClapPlugin::guiSetParent, ClapPlugin::guiSetTransient, ClapPlugin::guiSuggestTitle, ClapPlugin::guiShow,
			ClapPlugin::guiHide};

		const clap_ara_plugin_extension_t g_ara = {ClapPlugin::araFactory, ClapPlugin::bindToAra};

		const void* ClapPlugin::extension(const char* id)
		{
			if (std::strcmp(id, CLAP_EXT_ARA_PLUGINEXTENSION) == 0 && pluginDescriptor().araFactory != nullptr)
				return &g_ara;
			if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0)
				return &g_audioPorts;
			if (std::strcmp(id, CLAP_EXT_CONFIGURABLE_AUDIO_PORTS) == 0 ||
				std::strcmp(id, CLAP_EXT_CONFIGURABLE_AUDIO_PORTS_COMPAT) == 0)
				return &g_configurableAudioPorts;
			if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS_ACTIVATION) == 0 ||
				std::strcmp(id, CLAP_EXT_AUDIO_PORTS_ACTIVATION_COMPAT) == 0)
				return &g_audioPortsActivation;
			if (std::strcmp(id, CLAP_EXT_NOTE_PORTS) == 0 && pluginDescriptor().instrument)
				return &g_notePorts;
			if (std::strcmp(id, CLAP_EXT_NOTE_NAME) == 0 && pluginDescriptor().instrument)
				return &g_noteNames;
			if (std::strcmp(id, CLAP_EXT_CONTEXT_MENU) == 0 || std::strcmp(id, CLAP_EXT_CONTEXT_MENU_COMPAT) == 0)
				return &g_contextMenu;
			if (std::strcmp(id, CLAP_EXT_REMOTE_CONTROLS) == 0)
				return &g_remoteControls;
			if (std::strcmp(id, CLAP_EXT_PARAMS) == 0)
				return &g_params;
			if (std::strcmp(id, CLAP_EXT_STATE) == 0)
				return &g_state;
			if (std::strcmp(id, CLAP_EXT_PRESET_LOAD) == 0 || std::strcmp(id, CLAP_EXT_PRESET_LOAD_COMPAT) == 0)
				return &g_presetLoad;
			if (std::strcmp(id, CLAP_EXT_LATENCY) == 0)
				return &g_latency;
			if (std::strcmp(id, CLAP_EXT_TAIL) == 0)
				return &g_tail;
			if (std::strcmp(id, CLAP_EXT_RENDER) == 0)
				return &g_render;
			if (std::strcmp(id, CLAP_EXT_VOICE_INFO) == 0)
				return &g_voiceInfo;
			if (std::strcmp(id, CLAP_EXT_GUI) == 0)
				return &g_gui;
			if (std::strcmp(id, CLAP_EXT_GNUBASE_LOW_LATENCY) == 0 && pluginDescriptor().lowLatency)
				return &g_lowLatency;
			return nullptr;
		}

		uint32_t factoryCount(const clap_plugin_factory_t* /*factory*/)
		{
			return 1;
		}

		const clap_plugin_descriptor_t* factoryDescriptor(const clap_plugin_factory_t* /*factory*/, uint32_t index)
		{
			return index == 0 ? &clapDescriptor() : nullptr;
		}

		const clap_plugin_t* factoryCreate(
			const clap_plugin_factory_t* /*factory*/, const clap_host_t* host, const char* id)
		{
			if (host == nullptr || !clap_version_is_compatible(host->clap_version) ||
				std::strcmp(id, clapDescriptor().id) != 0)
				return nullptr;
			return std::make_unique<ClapPlugin>(host).release()->plugin(); // destroy() deletes it
		}

		const clap_plugin_factory_t g_factory = {factoryCount, factoryDescriptor, factoryCreate};

		// A preset provider for the test plugins' built-in presets, which live inside the plugin.
		class NoPresetHost final : public Host
		{
		public:
			void requestRestart() override {}
			void requestValuesRescan() override {}
		};

		struct TestPresetProvider
		{
			const clap_preset_discovery_indexer_t* indexer = nullptr;
			clap_preset_discovery_provider_t provider{};
		};

		const clap_preset_discovery_provider_descriptor_t& presetProviderDescriptor()
		{
			static const clap_preset_discovery_provider_descriptor_t descriptor{
				CLAP_VERSION, "org.gnubase.test.presets", "GNUbase test presets", "GNUbase"};
			return descriptor;
		}

		TestPresetProvider* presetProviderSelf(const clap_preset_discovery_provider_t* provider)
		{
			return static_cast<TestPresetProvider*>(provider->provider_data);
		}

		bool presetProviderInit(const clap_preset_discovery_provider_t* provider)
		{
			const TestPresetProvider* self = presetProviderSelf(provider);
			if (self->indexer != nullptr && self->indexer->declare_location != nullptr)
			{
				clap_preset_discovery_location_t location{};
				location.flags = CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT;
				location.name = "Factory";
				location.kind = CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN;
				location.location = nullptr;
				self->indexer->declare_location(self->indexer, &location);
			}
			return true;
		}

		void presetProviderDestroy(const clap_preset_discovery_provider_t* provider)
		{
			delete presetProviderSelf(provider);
		}

		bool presetProviderMetadata(const clap_preset_discovery_provider_t* /*provider*/, uint32_t locationKind,
			const char* location, const clap_preset_discovery_metadata_receiver_t* receiver)
		{
			if (locationKind != CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN || location != nullptr || receiver == nullptr ||
				receiver->begin_preset == nullptr)
				return false;
			NoPresetHost host;
			const std::unique_ptr<TestPlugin> plugin = createPlugin(host);
			const clap_universal_plugin_id_t pluginId{"clap", pluginDescriptor().id};
			for (const Preset& preset : plugin->presets())
			{
				if (!receiver->begin_preset(receiver, preset.name, preset.key))
					return false;
				if (receiver->add_plugin_id != nullptr)
					receiver->add_plugin_id(receiver, &pluginId);
				if (receiver->set_flags != nullptr)
					receiver->set_flags(receiver,
						preset.factory ? CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT
									   : CLAP_PRESET_DISCOVERY_IS_USER_CONTENT);
				if (receiver->add_feature != nullptr && preset.category != nullptr && *preset.category != 0)
					receiver->add_feature(receiver, preset.category);
			}
			return true;
		}

		const void* presetProviderExtension(const clap_preset_discovery_provider_t* /*provider*/, const char* /*id*/)
		{
			return nullptr;
		}

		uint32_t presetFactoryCount(const clap_preset_discovery_factory_t* /*factory*/)
		{
			return 1;
		}

		const clap_preset_discovery_provider_descriptor_t* presetFactoryDescriptor(
			const clap_preset_discovery_factory_t* /*factory*/, uint32_t index)
		{
			return index == 0 ? &presetProviderDescriptor() : nullptr;
		}

		const clap_preset_discovery_provider_t* presetFactoryCreate(const clap_preset_discovery_factory_t* /*factory*/,
			const clap_preset_discovery_indexer_t* indexer, const char* providerId)
		{
			if (indexer == nullptr || providerId == nullptr ||
				std::strcmp(providerId, presetProviderDescriptor().id) != 0)
				return nullptr;
			auto created = std::make_unique<TestPresetProvider>();
			created->indexer = indexer;
			created->provider.desc = &presetProviderDescriptor();
			created->provider.provider_data = created.get();
			created->provider.init = presetProviderInit;
			created->provider.destroy = presetProviderDestroy;
			created->provider.get_metadata = presetProviderMetadata;
			created->provider.get_extension = presetProviderExtension;
			return &created.release()->provider;
		}

		const clap_preset_discovery_factory_t g_presetDiscovery = {
			presetFactoryCount, presetFactoryDescriptor, presetFactoryCreate};

		bool entryInit(const char* /*path*/)
		{
			return true;
		}

		void entryDeinit()
		{
		}

		const void* entryFactory(const char* id)
		{
			if (std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0)
				return &g_factory;
			if (std::strcmp(id, CLAP_PRESET_DISCOVERY_FACTORY_ID) == 0 ||
				std::strcmp(id, CLAP_PRESET_DISCOVERY_FACTORY_ID_COMPAT) == 0)
				return &g_presetDiscovery;
			return nullptr;
		}
	}
}

// NOLINTNEXTLINE(readability-identifier-naming): CLAP fixes the entry point's name
extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry = {CLAP_VERSION, gnubase::testplugins::entryInit,
	gnubase::testplugins::entryDeinit, gnubase::testplugins::entryFactory};
