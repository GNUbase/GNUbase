// SPDX-License-Identifier: GPL-3.0-or-later
// Turns a test plugin (common/testplugin.h) into a version 2 Audio Unit: the factory function and the unit's calls with
// properties, parameters, MIDI input, side-chain, presets, the state as ClassInfo and a Cocoa view. Compiled for every
// Audio Unit test plugin, as the view's class needs a name of its own in each: GNUBASE_TEST_AU_VIEW.
// - Initialize posts that the latency, the parameters and the tail changed, though none did, as some units do.
// - An instrument sends the MIDI it gets to its MIDI output, and controller 3 takes its last parameter off the list.
//   As the subtype "mpes" it takes MPE.
// - An effect has the bypass property, and gain takes mono, 5.1 and 7.1 too: 5.1 with the channels in the order
//   L C R Ls Rs LFE, whose LFE it silences, and 7.1 in the order in which the host describes them.
#include "../common/testplugin.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#import <AppKit/AppKit.h>
#import <AudioToolbox/AUCocoaUIView.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreMIDI/CoreMIDI.h>

// The view: a click on it is a user's drag of the first parameter to its maximum, and a right click doubles its width.
// Its toolTip counts the changes of that parameter that it hears of, and its accessibilityHelp says what the unit last
// asked the host's transport, its accessibilityLabel the unit's context name. A click of the third button bypasses the
// unit. It is orange, and blue in its lower right quarter.
@interface GNUBASE_TEST_AU_VIEW : NSView <AUCocoaUIBase>
@end

namespace gnubase::testplugins
{
	namespace
	{
		constexpr size_t g_maxEvents = 4096;
		constexpr uint32_t g_hideController = 3;
		NSString* const g_stateKey = @"gnubase-test-state";
		constexpr AudioUnitPropertyID g_transportProperty = 64000; // units have their own from here on
		constexpr uint32_t g_maxChannels = 8;
		constexpr size_t g_output = 2; // in the wrapper's formats, after the inputs

		// The transport at the last block's start.
		struct HeardTransport
		{
			Float64 beat = 0.0;
			Float64 tempo = 0.0;
			Float64 position = 0.0;
			UInt32 toNextBeat = 0;
			Boolean playing = false;
			Boolean changed = false;
		};

		struct Listener
		{
			AudioUnitPropertyID property = 0;
			AudioUnitPropertyListenerProc proc = nullptr;
			void* data = nullptr;
		};

		class AuWrapper final : public Host, public EventInput, public EventOutput
		{
		public:
			explicit AuWrapper(const AudioComponentDescription& description)
				: m_description(description), m_plugin(createPlugin(*this))
			{
				m_interface.Open = [](void* self, AudioComponentInstance instance) -> OSStatus
				{
					of(self).m_instance = instance;
					return noErr;
				};
				m_interface.Close = [](void* self) -> OSStatus
				{
					delete &of(self);
					return noErr;
				};
				m_interface.Lookup = lookup;
				clearEcho();
				m_events.reserve(g_maxEvents);
				const auto presets = m_plugin->presets();
				for (size_t i = 0; i < presets.size(); ++i)
					m_presets.push_back({static_cast<SInt32>(i),
						CFStringCreateWithCString(nullptr, presets[i].name, kCFStringEncodingUTF8)});
			}

			~AuWrapper() override
			{
				for (const AUPreset& preset : m_presets)
					CFRelease(preset.presetName);
			}

			AuWrapper(const AuWrapper&) = delete;
			AuWrapper& operator=(const AuWrapper&) = delete;
			AuWrapper(AuWrapper&&) = delete;
			AuWrapper& operator=(AuWrapper&&) = delete;

			AudioComponentPlugInInterface* interface() { return &m_interface; }

			// Host
			void requestRestart() override
			{
				m_latencyChanged = true;
				notify(kAudioUnitProperty_Latency);
			}
			void requestValuesRescan() override { notify(kAudioUnitProperty_PresentPreset); }

			// EventInput: the MIDI and the parameter changes for the next block.
			uint32_t size() const override { return static_cast<uint32_t>(m_events.size()); }
			bool get(uint32_t index, Event& event) const override
			{
				event = m_events[index];
				return true;
			}
			// EventOutput: note ends have no counterpart.
			bool push(const Event& /*event*/) override { return true; }

		private:
			// What the system passes to every call is the interface it got.
			struct Interface : AudioComponentPlugInInterface
			{
				AuWrapper* wrapper = nullptr;
			};

			static AuWrapper& of(void* self) { return *static_cast<Interface*>(self)->wrapper; }

			void notify(AudioUnitPropertyID property)
			{
				for (const Listener& listener : m_listeners)
					if (listener.property == property)
						listener.proc(listener.data, m_instance, property, kAudioUnitScope_Global, 0);
			}

			template <typename Function> static AudioComponentMethod method(Function* function)
			{
				return reinterpret_cast<AudioComponentMethod>(function);
			}

			static AudioComponentMethod lookup(SInt16 selector)
			{
				switch (selector)
				{
				case kAudioUnitInitializeSelect:
					return method(+[](void* self) -> OSStatus { return of(self).initialize(); });
				case kAudioUnitUninitializeSelect:
					return method(+[](void* self) -> OSStatus
						{
							of(self).m_plugin->deactivate();
							return noErr;
						});
				case kAudioUnitGetPropertyInfoSelect:
					return method(+[](void* self, AudioUnitPropertyID id, AudioUnitScope scope,
									   AudioUnitElement element, UInt32* size, Boolean* writable) -> OSStatus
						{
							UInt32 bytes = 0;
							const OSStatus status = of(self).get(id, scope, element, nullptr, bytes);
							if (size != nullptr)
								*size = bytes;
							if (writable != nullptr)
								*writable = id == kAudioUnitProperty_BypassEffect;
							return status;
						});
				case kAudioUnitGetPropertySelect:
					return method(+[](void* self, AudioUnitPropertyID id, AudioUnitScope scope,
									   AudioUnitElement element, void* data, UInt32* size) -> OSStatus
						{
							UInt32 bytes = 0;
							const OSStatus status = of(self).get(id, scope, element, nullptr, bytes);
							if (status != noErr)
								return status;
							if (*size < bytes)
								return kAudioUnitErr_InvalidPropertyValue;
							return of(self).get(id, scope, element, data, *size);
						});
				case kAudioUnitSetPropertySelect:
					return method(+[](void* self, AudioUnitPropertyID id, AudioUnitScope scope,
									   AudioUnitElement element, const void* data, UInt32 size) -> OSStatus
						{ return of(self).set(id, scope, element, data, size); });
				case kAudioUnitAddPropertyListenerSelect:
					return method(+[](void* self, AudioUnitPropertyID id, AudioUnitPropertyListenerProc proc,
									   void* data) -> OSStatus
						{
							of(self).m_listeners.push_back({id, proc, data});
							return noErr;
						});
				case kAudioUnitRemovePropertyListenerWithUserDataSelect:
					return method(+[](void* self, AudioUnitPropertyID id, AudioUnitPropertyListenerProc proc,
									   void* data) -> OSStatus
						{
							auto& all = of(self).m_listeners;
							all.erase(std::remove_if(all.begin(), all.end(), [&](const Listener& each)
										  { return each.property == id && each.proc == proc && each.data == data; }),
								all.end());
							return noErr;
						});
				case kAudioUnitGetParameterSelect:
					return method(+[](void* self, AudioUnitParameterID id, AudioUnitScope scope, AudioUnitElement,
									   AudioUnitParameterValue* value) -> OSStatus
						{
							double current = 0.0;
							if (scope != kAudioUnitScope_Global || !of(self).m_plugin->paramValue(id, current))
								return kAudioUnitErr_InvalidParameter;
							*value = static_cast<Float32>(current);
							return noErr;
						});
				case kAudioUnitSetParameterSelect:
					return method(+[](void* self, AudioUnitParameterID id, AudioUnitScope scope, AudioUnitElement,
									   AudioUnitParameterValue value, UInt32) -> OSStatus
						{
							if (scope != kAudioUnitScope_Global || of(self).m_plugin->findParam(id) == nullptr)
								return kAudioUnitErr_InvalidParameter;
							of(self).m_plugin->setParam(id, value);
							return noErr;
						});
				case kAudioUnitRenderSelect:
					return method(+[](void* self, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* time,
									   UInt32 element, UInt32 frames, AudioBufferList* data) -> OSStatus
						{ return of(self).render(flags, time, element, frames, data); });
				case kAudioUnitResetSelect:
					return method(+[](void* self, AudioUnitScope, AudioUnitElement) -> OSStatus
						{
							of(self).m_plugin->resetState();
							of(self).m_events.clear();
							of(self).clearEcho();
							return noErr;
						});
				case kMusicDeviceMIDIEventSelect:
					return method(+[](void* self, UInt32 status, UInt32 data1, UInt32 data2, UInt32 offset) -> OSStatus
						{
							of(self).midi(status, data1, data2, offset);
							return noErr;
						});
				case kMusicDeviceSysExSelect:
					return method(+[](void* self, const UInt8* data, UInt32 size) -> OSStatus
						{
							of(self).echo(0, data, size);
							return noErr;
						});
				default:
					return nullptr;
				}
			}

			OSStatus initialize()
			{
				for (std::vector<float>& channel : m_input)
					channel.assign(m_maxFrames, 0.0F);
				if (m_formats[0].mChannelsPerFrame != m_formats[g_output].mChannelsPerFrame)
					return kAudioUnitErr_FormatNotSupported;
				m_plugin->activate(m_formats[g_output].mSampleRate, m_maxFrames);
				m_plugin->resetState();
				m_latencyChanged = false;
				for (const AudioUnitPropertyID property :
					{kAudioUnitProperty_Latency, kAudioUnitProperty_ParameterList, kAudioUnitProperty_TailTime})
					notify(property);
				return noErr;
			}

			// The latency in samples: once the plugin asked for a restart, the one that it will have then.
			double latency() const
			{
				double wanted = 0.0;
				if (m_latencyChanged && m_plugin->paramValue(m_plugin->params().front().id, wanted))
					return wanted;
				return m_plugin->latency();
			}

			uint32_t inputCount() const
			{
				if (pluginDescriptor().instrument)
					return 0;
				return pluginDescriptor().sidechain ? 2 : 1;
			}

			static bool isGain() { return std::strcmp(pluginDescriptor().id, "org.gnubase.test.gain") == 0; }

			bool takes(uint32_t channels) const
			{
				return channels == g_channels || (isGain() && (channels == 1 || channels == 6 || channels == 8));
			}

			AudioStreamBasicDescription& format(AudioUnitScope scope, uint32_t element)
			{
				return m_formats[scope == kAudioUnitScope_Input ? element : g_output];
			}

			// Writes a list to data, or without data only its size.
			template <typename T, size_t Count>
			static OSStatus give(const std::array<T, Count>& values, void* data, UInt32& size)
			{
				size = sizeof(values);
				if (data != nullptr)
					std::memcpy(data, values.data(), sizeof(values));
				return noErr;
			}

			// Writes a value to data, or without data only its size.
			template <typename T> static OSStatus give(const T& value, void* data, UInt32& size)
			{
				size = sizeof(T);
				if (data != nullptr)
					std::memcpy(data, &value, sizeof(T));
				return noErr;
			}

			OSStatus get(AudioUnitPropertyID id, AudioUnitScope scope, uint32_t element, void* data, UInt32& size)
			{
				const std::vector<ParamInfo>& params = m_plugin->params();
				switch (id)
				{
				case kAudioUnitProperty_ElementCount:
					return give(scope == kAudioUnitScope_Input ? inputCount() : UInt32{1}, data, size);
				case kAudioUnitProperty_StreamFormat:
					if (scope == kAudioUnitScope_Input && element >= inputCount())
						return kAudioUnitErr_InvalidElement;
					return give(format(scope, element), data, size);
				case kAudioUnitProperty_BypassEffect:
					if (pluginDescriptor().instrument)
						return kAudioUnitErr_InvalidProperty;
					return give(UInt32{m_bypassed ? 1U : 0U}, data, size);
				case kAudioUnitProperty_ContextName:
					size = sizeof(CFStringRef);
					if (data != nullptr)
						*static_cast<CFStringRef*>(data) = static_cast<CFStringRef>(CFBridgingRetain(m_contextName));
					return noErr;
				case kAudioUnitProperty_SupportsMPE:
					return give(UInt32{m_description.componentSubType == 'mpes' ? 1U : 0U}, data, size);
				case kAudioUnitProperty_SupportedChannelLayoutTags:
					if (!isGain())
						return kAudioUnitErr_InvalidProperty;
					return give(std::array<AudioChannelLayoutTag, 3>{kAudioChannelLayoutTag_Stereo,
									kAudioChannelLayoutTag_MPEG_5_1_C, kAudioChannelLayoutTag_UseChannelDescriptions},
						data, size);
				case kAudioUnitProperty_SupportedNumChannels:
					if (isGain())
						return give(std::array<AUChannelInfo, 4>{{{1, 1}, {2, 2}, {6, 6}, {8, 8}}}, data, size);
					return give(
						AUChannelInfo{static_cast<SInt16>(inputCount() > 0 ? g_channels : 0), g_channels}, data, size);
				case kAudioUnitProperty_MaximumFramesPerSlice:
					return give(m_maxFrames, data, size);
				case g_transportProperty:
					return give(m_heard, data, size);
				case kAudioUnitProperty_Latency:
					return give(Float64{latency() / m_formats[g_output].mSampleRate}, data, size);
				case kAudioUnitProperty_TailTime:
					return give(Float64{m_plugin->tailSeconds()}, data, size);
				case kAudioUnitProperty_ParameterList:
				{
					if (scope != kAudioUnitScope_Global)
					{
						size = 0;
						return noErr;
					}
					const size_t count = params.size() - (m_lastParamHidden ? 1 : 0);
					size = static_cast<UInt32>(count * sizeof(AudioUnitParameterID));
					if (data != nullptr)
						std::transform(params.data(), params.data() + count, static_cast<AudioUnitParameterID*>(data),
							[](const ParamInfo& info) { return info.id; });
					return noErr;
				}
				case kAudioUnitProperty_ParameterValueStrings:
					return valueStrings(element, data, size);
				case kAudioUnitProperty_MIDIOutputCallbackInfo:
					if (!pluginDescriptor().instrument)
						return kAudioUnitErr_InvalidProperty;
					size = sizeof(CFArrayRef);
					if (data != nullptr)
						*static_cast<CFArrayRef*>(data) = static_cast<CFArrayRef>(CFBridgingRetain(@[ @"Echo" ]));
					return noErr;
				case kAudioUnitProperty_ParameterInfo:
					return parameterInfo(element, data, size);
				case kAudioUnitProperty_FactoryPresets:
				{
					if (m_presets.empty())
						return kAudioUnitErr_InvalidProperty;
					size = sizeof(CFArrayRef);
					if (data == nullptr)
						return noErr;
					CFMutableArrayRef list = CFArrayCreateMutable(nullptr, 0, nullptr);
					for (const AUPreset& preset : m_presets)
						CFArrayAppendValue(list, &preset);
					*static_cast<CFArrayRef*>(data) = list;
					return noErr;
				}
				case kAudioUnitProperty_ClassInfo:
					size = sizeof(CFPropertyListRef);
					if (data != nullptr)
						*static_cast<CFPropertyListRef*>(data) = CFBridgingRetain(state());
					return noErr;
				case kAudioUnitProperty_CocoaUI:
				{
					size = sizeof(AudioUnitCocoaViewInfo);
					if (data == nullptr)
						return noErr;
					NSBundle* const bundle = [NSBundle bundleForClass:[GNUBASE_TEST_AU_VIEW class]];
					AudioUnitCocoaViewInfo info{};
					info.mCocoaAUViewBundleLocation = static_cast<CFURLRef>(CFBridgingRetain(bundle.bundleURL));
					info.mCocoaAUViewClass[0] =
						static_cast<CFStringRef>(CFBridgingRetain(NSStringFromClass([GNUBASE_TEST_AU_VIEW class])));
					return give(info, data, size);
				}
				default:
					return kAudioUnitErr_InvalidProperty;
				}
			}

			OSStatus valueStrings(uint32_t id, void* data, UInt32& size) const
			{
				const ParamInfo* const param = m_plugin->findParam(id);
				if (param == nullptr || param->valueNames == nullptr)
					return kAudioUnitErr_InvalidProperty;
				size = sizeof(CFArrayRef);
				if (data == nullptr)
					return noErr;
				NSMutableArray* const names = [NSMutableArray array];
				for (int i = 0; i <= static_cast<int>(param->maxValue - param->minValue); ++i)
					[names addObject:@(param->valueNames[i])];
				*static_cast<CFArrayRef*>(data) = static_cast<CFArrayRef>(CFBridgingRetain(names));
				return noErr;
			}

			OSStatus parameterInfo(uint32_t id, void* data, UInt32& size)
			{
				const ParamInfo* const param = m_plugin->findParam(id);
				if (param == nullptr)
					return kAudioUnitErr_InvalidParameter;
				AudioUnitParameterInfo info{};
				info.cfNameString = CFStringCreateWithCString(nullptr, param->name, kCFStringEncodingUTF8);
				info.flags = kAudioUnitParameterFlag_IsReadable | kAudioUnitParameterFlag_IsWritable |
					kAudioUnitParameterFlag_HasCFNameString | kAudioUnitParameterFlag_CFNameRelease;
				info.unit = param->stepped ? kAudioUnitParameterUnit_Indexed : kAudioUnitParameterUnit_Generic;
				if (std::strcmp(param->unit, "dB") == 0)
					info.unit = kAudioUnitParameterUnit_Decibels;
				else if (std::strcmp(param->unit, "ms") == 0)
					info.unit = kAudioUnitParameterUnit_Milliseconds;
				info.minValue = static_cast<Float32>(param->minValue);
				info.maxValue = static_cast<Float32>(param->maxValue);
				info.defaultValue = static_cast<Float32>(param->defaultValue);
				if (data == nullptr)
					CFRelease(info.cfNameString);
				return give(info, data, size);
			}

			OSStatus set(AudioUnitPropertyID id, AudioUnitScope scope, uint32_t element, const void* data, UInt32 size)
			{
				switch (id)
				{
				case kAudioUnitProperty_StreamFormat:
				{
					const auto& wanted = *static_cast<const AudioStreamBasicDescription*>(data);
					if (scope == kAudioUnitScope_Input && element >= inputCount())
						return kAudioUnitErr_InvalidElement;
					if (size != sizeof(wanted) || !takes(wanted.mChannelsPerFrame) ||
						(wanted.mFormatFlags & kAudioFormatFlagIsNonInterleaved) == 0)
						return kAudioUnitErr_FormatNotSupported;
					format(scope, element) = wanted;
					return noErr;
				}
				case kAudioUnitProperty_AudioChannelLayout:
				{
					const auto& layout = *static_cast<const AudioChannelLayout*>(data);
					const uint32_t channels = format(scope, element).mChannelsPerFrame;
					const bool listed = layout.mChannelLayoutTag == kAudioChannelLayoutTag_MPEG_5_1_C && channels == 6;
					// 7.1 as WAVE has it: the back speakers, then the side ones.
					constexpr std::array<AudioChannelLabel, 8> described{1, 2, 3, 4, 33, 34, 5, 6};
					bool all = layout.mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelDescriptions &&
						channels == described.size() && layout.mNumberChannelDescriptions == described.size();
					for (size_t i = 0; all && i < described.size(); ++i)
						all = layout.mChannelDescriptions[i].mChannelLabel == described[i];
					return isGain() && (listed || all) ? noErr : kAudioUnitErr_InvalidPropertyValue;
				}
				case kAudioUnitProperty_BypassEffect:
					if (pluginDescriptor().instrument || size != sizeof(UInt32))
						return kAudioUnitErr_InvalidProperty;
					m_bypassed = *static_cast<const UInt32*>(data) != 0;
					notify(id);
					return noErr;
				case kAudioUnitProperty_ContextName:
					m_contextName = [(__bridge NSString*)*static_cast<const CFStringRef*>(data) copy];
					return noErr;
				case kAudioUnitProperty_MaximumFramesPerSlice:
					m_maxFrames = *static_cast<const UInt32*>(data);
					return noErr;
				case kAudioUnitProperty_HostCallbacks:
					m_hostCallbacks = *static_cast<const HostCallbackInfo*>(data);
					return noErr;
				case kAudioUnitProperty_MIDIOutputCallback:
					m_midiOutput = *static_cast<const AUMIDIOutputCallbackStruct*>(data);
					return noErr;
				case kAudioUnitProperty_SetRenderCallback:
					if (scope != kAudioUnitScope_Input || element >= inputCount())
						return kAudioUnitErr_InvalidElement;
					m_pull[element] = *static_cast<const AURenderCallbackStruct*>(data);
					return noErr;
				case kAudioUnitProperty_PresentPreset:
				{
					const SInt32 number = static_cast<const AUPreset*>(data)->presetNumber;
					const std::vector<Preset> presets = m_plugin->presets();
					if (number < 0 || static_cast<size_t>(number) >= presets.size() ||
						!m_plugin->loadPreset(presets[static_cast<size_t>(number)].key))
						return kAudioUnitErr_InvalidPropertyValue;
					return noErr;
				}
				case kAudioUnitProperty_ClassInfo:
				{
					NSDictionary* const state = (__bridge NSDictionary*)*static_cast<const CFPropertyListRef*>(data);
					NSData* const bytes = state[g_stateKey];
					return bytes != nil && m_plugin->loadState(static_cast<const uint8_t*>(bytes.bytes), bytes.length)
						? noErr
						: kAudioUnitErr_InvalidPropertyValue;
				}
				default:
					return kAudioUnitErr_InvalidProperty;
				}
			}

			NSDictionary* state() const
			{
				const std::vector<uint8_t> bytes = m_plugin->saveState();
				return @{
					@kAUPresetVersionKey : @0,
					@kAUPresetTypeKey : @(static_cast<SInt32>(m_description.componentType)),
					@kAUPresetSubtypeKey : @(static_cast<SInt32>(m_description.componentSubType)),
					@kAUPresetManufacturerKey : @(static_cast<SInt32>(m_description.componentManufacturer)),
					@kAUPresetNameKey : @"Untitled",
					g_stateKey : [NSData dataWithBytes:bytes.data() length:bytes.size()]
				};
			}

			void midi(uint32_t status, uint32_t data1, uint32_t data2, uint32_t offset)
			{
				const uint32_t kind = status & 0xF0U;
				const std::array<UInt8, 3> message{
					static_cast<UInt8>(status), static_cast<UInt8>(data1), static_cast<UInt8>(data2)};
				echo(offset, message.data(), kind == 0xC0 || kind == 0xD0 ? 2 : 3);
				if (kind == 0xB0 && data1 == g_hideController)
				{
					m_lastParamHidden = true;
					notify(kAudioUnitProperty_ParameterList);
				}
				if ((kind != 0x80 && kind != 0x90) || m_events.size() >= g_maxEvents)
					return;
				Event event;
				event.type = kind == 0x90 && data2 > 0 ? EventType::NoteOn : EventType::NoteOff;
				event.time = offset;
				event.channel = static_cast<int16_t>(status & 0x0FU);
				event.key = static_cast<int16_t>(data1);
				event.value = data2 / 127.0;
				m_events.push_back(event);
			}

			MIDIPacketList* echoes() { return reinterpret_cast<MIDIPacketList*>(m_echoes.data()); }

			void clearEcho() { m_lastEcho = MIDIPacketListInit(echoes()); }

			// Sends a message with the next block: the short ones of a frame in one packet.
			void echo(uint32_t frame, const UInt8* bytes, UInt32 size)
			{
				if (echoes()->numPackets > 0 && m_lastEcho->timeStamp == frame && m_lastEcho->data[0] != 0xF0 &&
					bytes[0] != 0xF0 && m_lastEcho->length + size <= sizeof(m_lastEcho->data))
				{
					std::memcpy(m_lastEcho->data + m_lastEcho->length, bytes, size);
					m_lastEcho->length = static_cast<UInt16>(m_lastEcho->length + size);
					return;
				}
				// The last packet may still grow to its full size.
				MIDIPacket* const added =
					MIDIPacketListAdd(echoes(), m_echoes.size() - sizeof(MIDIPacket), m_lastEcho, frame, size, bytes);
				if (added != nullptr)
					m_lastEcho = added;
			}

			OSStatus render(AudioUnitRenderActionFlags* flags, const AudioTimeStamp* time, uint32_t element,
				uint32_t frames, AudioBufferList* data)
			{
				const uint32_t channels = m_formats[g_output].mChannelsPerFrame;
				if (element != 0 || frames > m_maxFrames || data->mNumberBuffers != channels)
					return kAudioUnitErr_InvalidParameter;
				if (m_hostCallbacks.beatAndTempoProc != nullptr)
				{
					void* const host = m_hostCallbacks.hostUserData;
					m_hostCallbacks.beatAndTempoProc(host, &m_heard.beat, &m_heard.tempo);
					m_hostCallbacks.musicalTimeLocationProc(host, &m_heard.toNextBeat, nullptr, nullptr, nullptr);
					m_hostCallbacks.transportStateProc(
						host, &m_heard.playing, &m_heard.changed, &m_heard.position, nullptr, nullptr, nullptr);
				}
				// The main input in buffers of its own; the side-chain in the host's, which it gives when asked to.
				struct
				{
					AudioBufferList list;
					AudioBuffer others[g_maxChannels - 1];
				} buffers[2]{};
				std::array<std::array<const float*, g_maxChannels>, 2> inputs{};
				for (uint32_t i = 0; i < inputCount(); ++i)
				{
					AudioBufferList& list = buffers[i].list;
					list.mNumberBuffers = m_formats[i].mChannelsPerFrame;
					for (uint32_t c = 0; c < list.mNumberBuffers; ++c)
						list.mBuffers[c] = {
							1, static_cast<UInt32>(frames * sizeof(float)), i == 0 ? m_input[c].data() : nullptr};
					if (m_pull[i].inputProc == nullptr)
						return kAudioUnitErr_NoConnection;
					if (const OSStatus status =
							m_pull[i].inputProc(m_pull[i].inputProcRefCon, flags, time, i, frames, &list);
						status != noErr)
						return status;
					for (uint32_t c = 0; c < list.mNumberBuffers; ++c)
						inputs[i][c] = static_cast<const float*>(list.mBuffers[c].mData);
				}
				std::array<float*, g_maxChannels> outputs{};
				for (uint32_t c = 0; c < channels; ++c)
					outputs[c] = static_cast<float*>(data->mBuffers[c].mData);
				if (m_bypassed)
				{
					for (uint32_t c = 0; c < channels; ++c)
						std::copy_n(inputs[0][c], frames, outputs[c]);
					return noErr;
				}
				ProcessBlock block;
				block.inputs = inputCount() > 0 ? inputs[0].data() : nullptr;
				block.inputChannels = inputCount() > 0 ? channels : 0;
				block.outputs = outputs.data();
				block.outputChannels = channels;
				block.sidechain = inputCount() > 1 ? inputs[1].data() : nullptr;
				block.sidechainChannels = inputCount() > 1 ? g_channels : 0;
				block.frames = frames;
				block.events = this;
				block.outEvents = this;
				m_plugin->process(block);
				if (channels == 6)
					std::fill_n(outputs[5], frames, 0.0F); // the LFE, so that a test hears which channel it is
				m_events.clear();
				if (m_midiOutput.midiOutputCallback != nullptr && echoes()->numPackets > 0)
					m_midiOutput.midiOutputCallback(m_midiOutput.userData, time, 0, echoes());
				clearEcho();
				return noErr;
			}

			static AudioStreamBasicDescription defaultFormat()
			{
				AudioStreamBasicDescription format{};
				format.mSampleRate = 44100.0;
				format.mFormatID = kAudioFormatLinearPCM;
				format.mFormatFlags = kAudioFormatFlagsNativeFloatPacked | kAudioFormatFlagIsNonInterleaved;
				format.mBytesPerPacket = format.mBytesPerFrame = sizeof(float);
				format.mFramesPerPacket = 1;
				format.mChannelsPerFrame = g_channels;
				format.mBitsPerChannel = 32;
				return format;
			}

			Interface m_interface{{}, this};
			AudioComponentDescription m_description;
			AudioComponentInstance m_instance = nullptr;
			std::unique_ptr<TestPlugin> m_plugin;
			std::vector<AUPreset> m_presets;
			std::vector<Listener> m_listeners;
			std::vector<Event> m_events;
			std::array<AURenderCallbackStruct, 2> m_pull{};
			std::array<std::vector<float>, g_maxChannels> m_input;
			HostCallbackInfo m_hostCallbacks{};
			AUMIDIOutputCallbackStruct m_midiOutput{};
			alignas(MIDIPacketList) std::array<std::byte, 8192> m_echoes{}; // for the MIDI output, with the next block
			MIDIPacket* m_lastEcho = nullptr;
			std::atomic<bool> m_latencyChanged{false};
			std::atomic<bool> m_lastParamHidden{false};
			HeardTransport m_heard;
			std::array<AudioStreamBasicDescription, 3> m_formats{defaultFormat(), defaultFormat(), defaultFormat()};
			std::atomic<bool> m_bypassed{false};
			NSString* m_contextName = nil;
			UInt32 m_maxFrames = 1024;
		};
	}
}

@implementation GNUBASE_TEST_AU_VIEW
{
	AudioUnitParameter _parameter;
	AUParameterListenerRef _listener;
	int _changes;
}

- (unsigned)interfaceVersion
{
	return 0;
}

- (NSView*)uiViewForAudioUnit:(AudioUnit)unit withSize:(NSSize)__unused size
{
	GNUBASE_TEST_AU_VIEW* const view = [[GNUBASE_TEST_AU_VIEW alloc] initWithFrame:NSMakeRect(0, 0, 320, 200)];
	view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
	[view listenTo:unit];
	return view;
}

- (void)listenTo:(AudioUnit)unit
{
	_parameter = {unit, 1, kAudioUnitScope_Global, 0};
	AUListenerCreate(
		[](void* self, void*, const AudioUnitParameter*, Float32)
		{
			GNUBASE_TEST_AU_VIEW* const view = (__bridge GNUBASE_TEST_AU_VIEW*)self;
			view.toolTip = [NSString stringWithFormat:@"%d", ++view->_changes];
		},
		(__bridge void*)self, CFRunLoopGetMain(), kCFRunLoopCommonModes, 0.0F, &_listener);
	AUListenerAddParameter(_listener, (__bridge void*)self, &_parameter);
}

- (void)drawRect:(NSRect)__unused dirty
{
	const NSRect all = self.bounds;
	[[NSColor colorWithSRGBRed:1.0 green:128.0 / 255.0 blue:0.0 alpha:1.0] setFill];
	NSRectFill(all);
	[[NSColor colorWithSRGBRed:0.0 green:64.0 / 255.0 blue:1.0 alpha:1.0] setFill];
	NSRectFill(NSMakeRect(NSMidX(all), 0, NSWidth(all) / 2, NSHeight(all) / 2));
}

- (void)dealloc
{
	if (_listener != nullptr)
		AUListenerDispose(_listener);
}

- (void)gesture:(AudioUnitEventType)type
{
	AudioUnitEvent event{};
	event.mEventType = type;
	event.mArgument.mParameter = _parameter;
	AUEventListenerNotify(_listener, (__bridge void*)self, &event);
}

- (void)mouseDown:(NSEvent*)__unused event
{
	AudioUnitParameterInfo info{};
	UInt32 size = sizeof(info);
	AudioUnitGetProperty(_parameter.mAudioUnit, kAudioUnitProperty_ParameterInfo, kAudioUnitScope_Global,
		_parameter.mParameterID, &info, &size);
	if (info.cfNameString != nullptr)
		CFRelease(info.cfNameString);
	[self gesture:kAudioUnitEvent_BeginParameterChangeGesture];
	AUParameterSet(_listener, (__bridge void*)self, &_parameter, info.maxValue, 0);
	[self gesture:kAudioUnitEvent_EndParameterChangeGesture];
}

- (NSString*)accessibilityHelp
{
	gnubase::testplugins::HeardTransport heard;
	UInt32 size = sizeof(heard);
	AudioUnitGetProperty(
		_parameter.mAudioUnit, gnubase::testplugins::g_transportProperty, kAudioUnitScope_Global, 0, &heard, &size);
	return [NSString stringWithFormat:@"beat %g tempo %g position %g next %u playing %d changed %d", heard.beat,
		heard.tempo, heard.position, unsigned{heard.toNextBeat}, heard.playing, heard.changed];
}

- (NSString*)accessibilityLabel
{
	CFStringRef name = nullptr;
	UInt32 size = sizeof(name);
	AudioUnitGetProperty(
		_parameter.mAudioUnit, kAudioUnitProperty_ContextName, kAudioUnitScope_Global, 0, &name, &size);
	return CFBridgingRelease(name);
}

- (void)otherMouseDown:(NSEvent*)__unused event
{
	const UInt32 bypassed = 1;
	AudioUnitSetProperty(_parameter.mAudioUnit, kAudioUnitProperty_BypassEffect, kAudioUnitScope_Global, 0, &bypassed,
		sizeof(bypassed));
}

- (void)rightMouseDown:(NSEvent*)__unused event
{
	[self setFrameSize:NSMakeSize(self.frame.size.width * 2, self.frame.size.height)];
}

@end

// NOLINTNEXTLINE(readability-identifier-naming)
extern "C" __attribute__((visibility("default"))) AudioComponentPlugInInterface* gnubaseTestAuFactory(
	const AudioComponentDescription* description)
{
	// Close deletes it.
	return std::make_unique<gnubase::testplugins::AuWrapper>(*description).release()->interface();
}
