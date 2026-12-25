// SPDX-License-Identifier: GPL-3.0-or-later
// Turns a test plugin (common/testplugin.h) into an FST plugin: the entry point and the dispatcher with parameters,
// programs, MIDI input, automation output and the state as a chunk. Linked into every FST test plugin.
#include "../common/testplugin.h"
#include "pluginhost/fst/fstapi.h"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string_view>
#include <vector>

namespace gnubase::testplugins
{
	namespace
	{
		constexpr size_t g_maxEvents = 4096;
		constexpr size_t g_textSize = 64;

		// An id from the plugin's own, by FNV-1a. Its top bit is set, as in some plugins' ids: as text it is unsigned.
		int uniqueId(std::string_view id)
		{
			uint32_t hash = 2166136261U;
			for (const char c : id)
				hash = (hash ^ static_cast<unsigned char>(c)) * 16777619U;
			return static_cast<int>(hash | 0x80000000U);
		}

		class FstWrapper final : public Host, public EventInput, public EventOutput
		{
		public:
			explicit FstWrapper(audioMasterCallback host) : m_host(host), m_plugin(createPlugin(*this))
			{
				m_events.reserve(g_maxEvents);
				m_effect.magic = kEffectMagic;
				m_effect.dispatcher = &dispatch;
				m_effect.setParameter = [](t_fstEffect* effect, int index, float value)
				{
					FstWrapper& self = of(effect);
					const ParamInfo& info = self.param(index);
					self.m_plugin->setParam(info.id, info.minValue + (value * (info.maxValue - info.minValue)));
				};
				m_effect.getParameter = [](t_fstEffect* effect, int index) { return of(effect).normalized(index); };
				m_effect.processReplacing = [](t_fstEffect* effect, float** in, float** out, int frames)
				{ of(effect).process(in, out, frames); };
				m_effect.numPrograms = std::max<int>(1, static_cast<int>(m_plugin->presets().size()));
				m_effect.numParams = static_cast<int>(m_plugin->params().size());
				m_effect.numInputs = pluginDescriptor().instrument ? 0 : g_channels;
				m_effect.numOutputs = g_channels;
				m_effect.flags = effFlagsCanReplacing | effFlagsProgramChunks;
				if (pluginDescriptor().instrument)
					m_effect.flags |= effFlagsIsSynth;
				m_effect.object = this;
				m_effect.uniqueID = uniqueId(pluginDescriptor().id);
				m_effect.version = 100;
			}

			t_fstEffect* effect() { return &m_effect; }

			// Host
			void requestRestart() override {}
			void requestValuesRescan() override { m_host(&m_effect, audioMasterUpdateDisplay, 0, 0, nullptr, 0.0F); }

			// EventInput: what effProcessEvents brought for the next block.
			uint32_t size() const override { return static_cast<uint32_t>(m_events.size()); }
			bool get(uint32_t index, Event& event) const override
			{
				event = m_events[index];
				return true;
			}

			// EventOutput: parameter changes as automation. Note ends have no counterpart.
			bool push(const Event& event) override
			{
				if (event.type == EventType::NoteEnd)
					return true;
				const std::vector<ParamInfo>& params = m_plugin->params();
				const auto index = static_cast<int>(m_plugin->findParam(event.paramId) - params.data());
				if (event.type == EventType::GestureBegin)
					m_host(&m_effect, audioMasterBeginEdit, index, 0, nullptr, 0.0F);
				else if (event.type == EventType::GestureEnd)
					m_host(&m_effect, audioMasterEndEdit, index, 0, nullptr, 0.0F);
				else
					m_host(&m_effect, audioMasterAutomate, index, 0, nullptr, normalized(index));
				return true;
			}

		private:
			static FstWrapper& of(t_fstEffect* effect) { return *static_cast<FstWrapper*>(effect->object); }

			static t_fstPtrInt dispatch(
				t_fstEffect* effect, int opcode, int index, t_fstPtrInt value, void* const pointer, float option)
			{
				if (opcode == effClose)
				{
					delete &of(effect);
					return 1;
				}
				return of(effect).handle(opcode, index, value, pointer, option);
			}

			const ParamInfo& param(int index) const { return m_plugin->params().at(static_cast<size_t>(index)); }

			float normalized(int index) const
			{
				const ParamInfo& info = param(index);
				double value = 0.0;
				m_plugin->paramValue(info.id, value);
				return static_cast<float>((value - info.minValue) / (info.maxValue - info.minValue));
			}

			static t_fstPtrInt write(void* to, const char* text)
			{
				std::snprintf(static_cast<char*>(to), g_textSize, "%s", text);
				return 1;
			}

			t_fstPtrInt handle(int opcode, int index, t_fstPtrInt value, void* pointer, float option)
			{
				switch (opcode)
				{
				case effSetSampleRate:
					m_sampleRate = static_cast<double>(option);
					return 0;
				case effSetBlockSize:
					m_maxFrames = static_cast<uint32_t>(value);
					return 0;
				case effMainsChanged:
					if (value != 0)
						m_plugin->activate(m_sampleRate, m_maxFrames);
					else
						m_plugin->deactivate();
					m_plugin->resetState();
					m_events.clear();
					return 0;
				case effProcessEvents:
					addEvents(*static_cast<const t_fstEvents*>(pointer));
					return 1;
				case effCanBeAutomated:
					return 1;
				case effGetParamName:
					return write(pointer, param(index).name);
				case effGetParamLabel:
					return write(pointer, param(index).unit);
				case effGetParamDisplay:
				{
					double current = 0.0;
					m_plugin->paramValue(param(index).id, current);
					return m_plugin->valueToText(param(index).id, current, static_cast<char*>(pointer), g_textSize) ? 1
																													: 0;
				}
				case effString2Parameter:
				{
					double parsed = 0.0;
					if (!m_plugin->textToValue(param(index).id, static_cast<const char*>(pointer), parsed))
						return 0;
					m_plugin->setParam(param(index).id, parsed);
					return 1;
				}
				case effGetChunk:
					m_chunk = m_plugin->saveState();
					*static_cast<void**>(pointer) = m_chunk.data();
					return static_cast<t_fstPtrInt>(m_chunk.size());
				case effSetChunk:
					return m_plugin->loadState(static_cast<const uint8_t*>(pointer), static_cast<size_t>(value)) ? 1
																												 : 0;
				case effSetProgram:
					if (const std::vector<Preset> presets = m_plugin->presets();
						value >= 0 && static_cast<size_t>(value) < presets.size())
						m_plugin->loadPreset(presets[static_cast<size_t>(value)].key);
					return 0;
				case effGetProgramNameIndexed:
				{
					const std::vector<Preset> presets = m_plugin->presets();
					return static_cast<size_t>(index) < presets.size()
						? write(pointer, presets[static_cast<size_t>(index)].name)
						: 0;
				}
				case effGetEffectName:
				case effGetProductString:
					return write(pointer, pluginDescriptor().name);
				case effGetVendorString:
					return write(pointer, "GNUbase");
				case effGetVendorVersion:
					return m_effect.version;
				case effGetPlugCategory:
					return pluginDescriptor().instrument ? kPlugCategSynth : kPlugCategEffect;
				case effGetTailSize:
					return static_cast<t_fstPtrInt>(m_plugin->tailSeconds() * m_sampleRate);
				case effGetVstVersion:
					return kVstVersion;
				default:
					return 0;
				}
			}

			void addEvents(const t_fstEvents& events)
			{
				for (int i = 0; i < events.numEvents && m_events.size() < g_maxEvents; ++i)
				{
					if (events.events[i]->type != kVstMidiType)
						continue;
					const auto* midi = reinterpret_cast<const t_fstMidiEvent*>(events.events[i]);
					const int status = midi->midiData[0] & 0xf0;
					if (status != 0x80 && status != 0x90)
						continue;
					Event event;
					event.type = status == 0x90 && midi->midiData[2] > 0 ? EventType::NoteOn : EventType::NoteOff;
					event.time = static_cast<uint32_t>(midi->deltaFrames);
					event.channel = static_cast<int16_t>(midi->midiData[0] & 0x0f);
					event.key = static_cast<int16_t>(midi->midiData[1]);
					event.value = midi->midiData[2] / 127.0;
					m_events.push_back(event);
				}
			}

			void process(float** in, float** out, int frames)
			{
				ProcessBlock block;
				block.inputs = m_effect.numInputs > 0 ? in : nullptr;
				block.inputChannels = static_cast<uint32_t>(m_effect.numInputs);
				block.outputs = out;
				block.outputChannels = g_channels;
				block.frames = static_cast<uint32_t>(frames);
				block.events = this;
				block.outEvents = this;
				m_plugin->process(block);
				m_events.clear();
			}

			t_fstEffect m_effect{};
			audioMasterCallback m_host;
			std::unique_ptr<TestPlugin> m_plugin;
			std::vector<Event> m_events;
			std::vector<uint8_t> m_chunk;
			double m_sampleRate = 48000.0;
			uint32_t m_maxFrames = 1024;
		};
	}
}

#ifdef _WIN32
#define GNUBASE_FST_EXPORT __declspec(dllexport)
#else
#define GNUBASE_FST_EXPORT __attribute__((visibility("default")))
#endif

// NOLINTNEXTLINE(readability-identifier-naming): the interface's name
extern "C" GNUBASE_FST_EXPORT t_fstEffect* VSTPluginMain(audioMasterCallback host)
{
	return std::make_unique<gnubase::testplugins::FstWrapper>(host).release()->effect(); // effClose deletes it
}
