// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/au/auplugin.h"

#include "platform/log.h"
#include "pluginhost/au/aulayout.h"
#include "pluginhost/au/cfutil.h"

#include <CoreMIDI/CoreMIDI.h>
#include <mach/mach_time.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numeric>

namespace gnubase::pluginhost::au
{
	namespace
	{
		constexpr double g_defaultSampleRate = 48000.0;
		constexpr uint32_t g_maxChannels = 64;
		constexpr Float32 g_listenInterval = 0.02F; // seconds between the listener's calls
		// The bypass is a property of a unit and no parameter, so it has no id of its own: 'byps'. A unit's parameter
		// with the same id wins.
		constexpr uint32_t g_bypassParam = 0x62797073;
		// GNUbase's entry in the state, as the unit's own doesn't say whether it is bypassed.
		const CFStringRef g_bypassKey = CFSTR("gnubase-bypass");

		const char* unitOf(AudioUnitParameterUnit unit)
		{
			switch (unit)
			{
			case kAudioUnitParameterUnit_Percent:
			case kAudioUnitParameterUnit_EqualPowerCrossfade:
				return "%";
			case kAudioUnitParameterUnit_Seconds:
				return "s";
			case kAudioUnitParameterUnit_Milliseconds:
				return "ms";
			case kAudioUnitParameterUnit_SampleFrames:
				return "samples";
			case kAudioUnitParameterUnit_Phase:
			case kAudioUnitParameterUnit_Degrees:
				return "\xC2\xB0";
			case kAudioUnitParameterUnit_Hertz:
				return "Hz";
			case kAudioUnitParameterUnit_Cents:
			case kAudioUnitParameterUnit_AbsoluteCents:
				return "ct";
			case kAudioUnitParameterUnit_RelativeSemiTones:
				return "st";
			case kAudioUnitParameterUnit_Decibels:
				return "dB";
			case kAudioUnitParameterUnit_Meters:
				return "m";
			case kAudioUnitParameterUnit_Octaves:
				return "oct";
			case kAudioUnitParameterUnit_BPM:
				return "BPM";
			case kAudioUnitParameterUnit_Beats:
				return "beats";
			default:
				return "";
			}
		}

		bool sameText(std::string_view a, std::string_view b)
		{
			return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y)
				{ return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); });
		}

		// Moves a position on by what plays in that many frames.
		void advance(plugin::Transport& transport, uint32_t frames, double sampleRate) noexcept
		{
			if ((transport.flags & plugin::Transport::Playing) == 0)
				return;
			transport.position += frames;
			transport.positionQuarters += frames * transport.tempo / (60.0 * sampleRate);
		}

		bool has(const plugin::Transport& transport, plugin::Transport::Flags flag) noexcept
		{
			return (transport.flags & flag) != 0;
		}

		template <typename T, typename Value> void answer(T* to, Value value) noexcept
		{
			if (to != nullptr)
				*to = static_cast<T>(value);
		}

		size_t bufferListBytes(uint32_t channels)
		{
			return offsetof(AudioBufferList, mBuffers) + (std::max(channels, 1U) * sizeof(AudioBuffer));
		}

		SInt32 codeIn(CFDictionaryRef state, CFStringRef key)
		{
			SInt32 code = 0;
			const auto* const number = static_cast<CFNumberRef>(CFDictionaryGetValue(state, key));
			if (number != nullptr && CFGetTypeID(number) == CFNumberGetTypeID())
				CFNumberGetValue(number, kCFNumberSInt32Type, &code);
			return code;
		}

		// Adds the .aupreset files that a domain (the user's home folder or the root) has for a unit, by the
		// convention that Apple documents: Library/Audio/Presets/<vendor>/<name>. Subfolders are categories.
		void addPresetFiles(std::vector<plugin::PresetInfo>& presets, const std::filesystem::path& domain,
			const plugin::Descriptor& unit, uint32_t flags)
		{
			const std::filesystem::path folder = domain / "Library/Audio/Presets" /
				std::filesystem::u8path(unit.vendor) / std::filesystem::u8path(unit.name);
			const size_t first = presets.size();
			std::error_code error;
			for (std::filesystem::recursive_directory_iterator file(folder, error), end; !error && file != end;
				file.increment(error))
			{
				std::error_code unknown;
				if (file->path().extension() != ".aupreset" || !file->is_regular_file(unknown))
					continue;
				plugin::PresetInfo info;
				info.name = file->path().stem().u8string();
				info.location = file->path().u8string();
				info.category = file->path().parent_path().lexically_relative(folder).u8string();
				if (info.category == ".")
					info.category.clear();
				info.flags = flags;
				presets.push_back(std::move(info));
			}
			std::sort(presets.begin() + static_cast<std::ptrdiff_t>(first), presets.end(),
				[](const plugin::PresetInfo& a, const plugin::PresetInfo& b) { return a.location < b.location; });
		}
	}

	template <typename T>
	bool AuPlugin::property(AudioUnitPropertyID id, T& value, AudioUnitScope scope, uint32_t element) const
	{
		UInt32 size = sizeof(T);
		T read = value;
		if (AudioUnitGetProperty(m_unit, id, scope, element, &read, &size) != noErr || size != sizeof(T))
			return false;
		value = read;
		return true;
	}

	template <typename T>
	bool AuPlugin::setProperty(AudioUnitPropertyID id, const T& value, AudioUnitScope scope, uint32_t element)
	{
		return AudioUnitSetProperty(m_unit, id, scope, element, &value, sizeof(T)) == noErr;
	}

	template <typename T>
	std::vector<T> AuPlugin::propertyList(AudioUnitPropertyID id, AudioUnitScope scope, uint32_t element) const
	{
		UInt32 size = 0;
		if (AudioUnitGetPropertyInfo(m_unit, id, scope, element, &size, nullptr) != noErr)
			return {};
		std::vector<T> list(size / sizeof(T));
		if (list.empty() || AudioUnitGetProperty(m_unit, id, scope, element, list.data(), &size) != noErr)
			return {};
		list.resize(std::min(list.size(), size / sizeof(T)));
		return list;
	}

	// ---- Making the plugin ----

	AuPlugin::AuPlugin(AudioComponent component, plugin::Descriptor descriptor, plugin::Host& host)
		: m_component(component), m_descriptor(std::move(descriptor)), m_host(host)
	{
		AudioComponentGetDescription(component, &m_description);
	}

	AuPlugin::~AuPlugin()
	{
		m_editor.guiDestroy();
		if (m_listener != nullptr)
			AUListenerDispose(m_listener);
		if (m_unit == nullptr)
			return;
		if (m_active)
			AudioUnitUninitialize(m_unit);
		AudioComponentInstanceDispose(m_unit);
	}

	bool AuPlugin::init()
	{
		m_hostParams = plugin::extension<plugin::HostParams>(m_host);
		m_hostLatency = plugin::extension<plugin::HostLatency>(m_host);
		m_hostTail = plugin::extension<plugin::HostTail>(m_host);
		m_hostAudioPorts = plugin::extension<plugin::HostAudioPorts>(m_host);
		m_hostTrackInfo = plugin::extension<plugin::HostTrackInfo>(m_host);
		if (const OSStatus status = AudioComponentInstanceNew(m_component, &m_unit);
			status != noErr || m_unit == nullptr)
		{
			logging::error("The Audio Unit {} could not be made ({})", m_descriptor.formatId, status);
			return false;
		}
		const HostCallbackInfo callbacks{this, beatAndTempo, musicalTime, transportState, transportState2};
		setProperty(kAudioUnitProperty_HostCallbacks, callbacks, kAudioUnitScope_Global, 0);
		readPorts();
		readParams();

		const OSType type = m_description.componentType;
		m_takesMidi = type == kAudioUnitType_MusicDevice || type == kAudioUnitType_MusicEffect ||
			type == kAudioUnitType_MIDIProcessor;
		UInt32 mpe = 0;
		m_mpe = m_takesMidi && property(kAudioUnitProperty_SupportsMPE, mpe, kAudioUnitScope_Global, 0) && mpe != 0;
		if (m_mpe)
			m_converter = NoteConverter(plugin::NotePortInfo::MidiMpe);
		CFArrayRef outputs = nullptr;
		if (property(kAudioUnitProperty_MIDIOutputCallbackInfo, outputs, kAudioUnitScope_Global, 0) &&
			outputs != nullptr)
		{
			const Cf<CFArrayRef> owner(outputs);
			const AUMIDIOutputCallbackStruct callback{midiOutput, this};
			m_sendsMidi = CFArrayGetCount(outputs) > 0 &&
				setProperty(kAudioUnitProperty_MIDIOutputCallback, callback, kAudioUnitScope_Global, 0);
		}
		trackInfoChanged();
		listen();
		m_editor.connect(m_unit, m_host);
		return true;
	}

	bool AuPlugin::supportsChannels(uint32_t inputs, uint32_t outputs) const
	{
		const std::vector<AUChannelInfo> supported =
			propertyList<AUChannelInfo>(kAudioUnitProperty_SupportedNumChannels, kAudioUnitScope_Global, 0);
		if (supported.empty())
			return m_inputs.empty() || inputs == outputs; // what an effect that says nothing supports
		// -1: any number, and the same one for both if both have it. -1 and -2: any numbers. Below: up to that many.
		const auto fits = [](SInt16 says, uint32_t channels)
		{
			return says == -1 || says == -2 ||
				(says >= 0 ? static_cast<uint32_t>(says) == channels : channels <= static_cast<uint32_t>(-says));
		};
		return std::any_of(supported.begin(), supported.end(),
			[&](const AUChannelInfo& info)
			{
				return fits(info.inChannels, inputs) && fits(info.outChannels, outputs) &&
					(info.inChannels != -1 || info.outChannels != -1 || inputs == outputs);
			});
	}

	bool AuPlugin::setFormat(bool input, uint32_t element, uint32_t channels, double sampleRate)
	{
		AudioStreamBasicDescription format{};
		format.mSampleRate = sampleRate;
		format.mFormatID = kAudioFormatLinearPCM;
		format.mFormatFlags = kAudioFormatFlagsNativeFloatPacked | kAudioFormatFlagIsNonInterleaved;
		format.mBytesPerPacket = sizeof(float);
		format.mFramesPerPacket = 1;
		format.mBytesPerFrame = sizeof(float);
		format.mChannelsPerFrame = channels;
		format.mBitsPerChannel = 32;
		return setProperty(
			kAudioUnitProperty_StreamFormat, format, input ? kAudioUnitScope_Input : kAudioUnitScope_Output, element);
	}

	void AuPlugin::readPorts()
	{
		readPorts(true);
		readPorts(false);
		// The main ports are stereo where the unit takes that, whatever it starts with.
		const bool hasInput = !m_inputs.empty();
		if (!m_outputs.empty() && supportsChannels(hasInput ? 2 : 0, 2) &&
			(!hasInput || setFormat(true, 0, 2, g_defaultSampleRate)) && setFormat(false, 0, 2, g_defaultSampleRate))
		{
			for (std::vector<Port>* ports : {&m_inputs, &m_outputs})
				if (!ports->empty())
					ports->front().info.channelCount = 2;
		}
		for (std::vector<Port>* ports : {&m_inputs, &m_outputs})
			for (Port& port : *ports)
			{
				port.buffers.resize(bufferListBytes(port.info.channelCount));
				port.order.resize(port.info.channelCount);
				std::iota(port.order.begin(), port.order.end(), 0U);
				if (port.info.channelCount == 1)
					port.info.layout = plugin::ChannelLayout::Mono;
				else if (port.info.channelCount == 2)
					port.info.layout = plugin::ChannelLayout::Stereo;
			}
	}

	void AuPlugin::readPorts(bool input)
	{
		const AudioUnitScope scope = input ? kAudioUnitScope_Input : kAudioUnitScope_Output;
		UInt32 count = 0;
		property(kAudioUnitProperty_ElementCount, count, scope, 0);
		std::vector<Port>& ports = input ? m_inputs : m_outputs;
		for (UInt32 element = 0; element < count; ++element)
		{
			Port port;
			AudioStreamBasicDescription format{};
			if (!property(kAudioUnitProperty_StreamFormat, format, scope, element) || format.mChannelsPerFrame == 0)
				break; // the elements of a port are its numbers, so none is left out
			port.info.id = element;
			port.info.channelCount = std::min(format.mChannelsPerFrame, g_maxChannels);
			port.info.flags = element == 0 ? plugin::AudioPortInfo::Main : plugin::AudioPortInfo::Optional;
			if (CFStringRef name = nullptr; property(kAudioUnitProperty_ElementName, name, scope, element))
				port.info.name = name != nullptr ? takeText(name) : std::string();
			if (port.info.name.empty())
				port.info.name = std::string(input ? "Input " : "Output ") + std::to_string(element + 1);
			ports.push_back(std::move(port));
		}
	}

	// Gives an element the format and the layout of a port, which then has them.
	bool AuPlugin::configure(bool input, uint32_t element, const plugin::AudioPortInfo& info)
	{
		if (!setFormat(input, element, info.channelCount, m_sampleRate))
			return false;
		Port& port = (input ? m_inputs : m_outputs)[element];
		port.info = info;
		port.buffers.resize(bufferListBytes(info.channelCount));
		port.order.resize(info.channelCount);
		std::iota(port.order.begin(), port.order.end(), 0U);
		return setLayout(input, element);
	}

	// Tells the unit a surround port's speakers. A unit that lists no layouts takes the channels as they are.
	bool AuPlugin::setLayout(bool input, uint32_t element)
	{
		Port& port = (input ? m_inputs : m_outputs)[element];
		const AudioUnitScope scope = input ? kAudioUnitScope_Input : kAudioUnitScope_Output;
		if (port.info.layout != plugin::ChannelLayout::Surround)
			return true;
		const std::vector<AudioChannelLayoutTag> tags =
			propertyList<AudioChannelLayoutTag>(kAudioUnitProperty_SupportedChannelLayoutTags, scope, element);
		for (const AudioChannelLayoutTag tag : tags)
		{
			std::vector<uint32_t> order = channelOrder(labelsOf(tag), port.info.speakers);
			AudioChannelLayout layout{};
			layout.mChannelLayoutTag = tag;
			if (order.empty() || !setProperty(kAudioUnitProperty_AudioChannelLayout, layout, scope, element))
				continue;
			port.order = std::move(order);
			return true;
		}
		if (std::find(tags.begin(), tags.end(), AudioChannelLayoutTag{kAudioChannelLayoutTag_UseChannelDescriptions}) ==
			tags.end())
			return tags.empty();
		const std::vector<std::byte> layout = describeSpeakers(port.info.speakers);
		return AudioUnitSetProperty(m_unit, kAudioUnitProperty_AudioChannelLayout, scope, element, layout.data(),
				   static_cast<UInt32>(layout.size())) == noErr;
	}

	std::vector<AudioUnitParameterID> AuPlugin::parameterList() const
	{
		return propertyList<AudioUnitParameterID>(kAudioUnitProperty_ParameterList, kAudioUnitScope_Global, 0);
	}

	void AuPlugin::readParams()
	{
		m_params.clear();
		m_paramIds.clear();
		m_paramsOutdated = false;
		m_listedParams = parameterList();
		for (const AudioUnitParameterID id : m_listedParams)
			readParam(id);
		readBypass();
		for (Param& param : m_params)
			m_paramIds.emplace_back(param.info.id, &param);
		std::sort(m_paramIds.begin(), m_paramIds.end());
	}

	// A unit's bypass as the last parameter. It isn't automatable: properties are for the main thread, so while the
	// unit plays it changes there, soon after its event.
	void AuPlugin::readBypass()
	{
		UInt32 size = 0;
		Boolean writable = FALSE;
		UInt32 bypassed = 0;
		if (AudioUnitGetPropertyInfo(
				m_unit, kAudioUnitProperty_BypassEffect, kAudioUnitScope_Global, 0, &size, &writable) != noErr ||
			writable == FALSE || !property(kAudioUnitProperty_BypassEffect, bypassed, kAudioUnitScope_Global, 0) ||
			std::any_of(
				m_params.begin(), m_params.end(), [](const Param& param) { return param.info.id == g_bypassParam; }))
			return;
		if (!m_bypassWaits)
			m_bypass = bypassed != 0;
		plugin::ParamInfo& info = m_params.emplace_back().info;
		info.id = g_bypassParam;
		info.name = "Bypass";
		info.stepCount = 1;
		info.flags = plugin::ParamInfo::Bypass | plugin::ParamInfo::Stepped;
	}

	void AuPlugin::applyBypass()
	{
		if (!m_bypassWaits.exchange(false, std::memory_order_acq_rel))
			return;
		const UInt32 wanted = m_bypass ? 1 : 0;
		UInt32 current = 0;
		if (!property(kAudioUnitProperty_BypassEffect, current, kAudioUnitScope_Global, 0) ||
			(current != 0) != (wanted != 0))
			setProperty(kAudioUnitProperty_BypassEffect, wanted, kAudioUnitScope_Global, 0);
	}

	void AuPlugin::readParam(AudioUnitParameterID id)
	{
		AudioUnitParameterInfo unitInfo{};
		if (id == plugin::g_noParam ||
			!property(kAudioUnitProperty_ParameterInfo, unitInfo, kAudioUnitScope_Global, id))
			return;
		Param& param = m_params.emplace_back();
		plugin::ParamInfo& info = param.info;
		info.id = id;
		if ((unitInfo.flags & kAudioUnitParameterFlag_HasCFNameString) != 0 && unitInfo.cfNameString != nullptr)
		{
			info.name = textOf(unitInfo.cfNameString);
			if ((unitInfo.flags & kAudioUnitParameterFlag_CFNameRelease) != 0)
				CFRelease(unitInfo.cfNameString);
		}
		else
		{
			info.name.assign(unitInfo.name, strnlen(unitInfo.name, sizeof(unitInfo.name)));
		}
		info.unit = unitOf(unitInfo.unit);
		if (unitInfo.unit == kAudioUnitParameterUnit_CustomUnit && unitInfo.unitName != nullptr)
			info.unit = textOf(unitInfo.unitName);
		if ((unitInfo.flags & kAudioUnitParameterFlag_HasClump) != 0 && unitInfo.clumpID != kAudioUnitClumpID_System)
		{
			AudioUnitParameterNameInfo clump{unitInfo.clumpID, kAudioUnitParameterName_Full, nullptr};
			if (property(kAudioUnitProperty_ParameterClumpName, clump, kAudioUnitScope_Global, 0) &&
				clump.outName != nullptr)
				info.module = takeText(clump.outName);
		}
		info.minimum = unitInfo.minValue;
		info.maximum = unitInfo.maxValue;
		if (!(info.maximum > info.minimum))
			info.maximum = info.minimum + 1.0;
		info.defaultValue = std::clamp(static_cast<double>(unitInfo.defaultValue), info.minimum, info.maximum);
		if ((unitInfo.flags & kAudioUnitParameterFlag_IsWritable) == 0)
			info.flags |= plugin::ParamInfo::ReadOnly;
		else if ((unitInfo.flags & kAudioUnitParameterFlag_NonRealTime) == 0)
			info.flags |= plugin::ParamInfo::Automatable;
		param.hasStrings = (unitInfo.flags & kAudioUnitParameterFlag_ValuesHaveStrings) != 0;
		if (unitInfo.unit != kAudioUnitParameterUnit_Boolean && unitInfo.unit != kAudioUnitParameterUnit_Indexed)
			return;
		info.flags |= plugin::ParamInfo::Stepped;
		info.stepCount = static_cast<uint32_t>(std::max(std::lround(info.maximum - info.minimum), 1L));
		CFArrayRef names = nullptr;
		if (!property(kAudioUnitProperty_ParameterValueStrings, names, kAudioUnitScope_Global, id) || names == nullptr)
			return;
		const Cf<CFArrayRef> owner(names);
		if (static_cast<uint32_t>(CFArrayGetCount(names)) != info.stepCount + 1)
			return;
		info.flags |= plugin::ParamInfo::Enum;
		for (CFIndex i = 0; i < CFArrayGetCount(names); ++i)
			param.valueNames.push_back(textOf(CFArrayGetValueAtIndex(names, i)));
	}

	void AuPlugin::listen()
	{
		if (m_listener != nullptr)
			AUListenerDispose(std::exchange(m_listener, nullptr));
		// In the common modes, so that it also hears while the user drags a control and AppKit runs a loop of its own.
		if (AUEventListenerCreate(eventArrived, this, CFRunLoopGetMain(), kCFRunLoopCommonModes, g_listenInterval,
				g_listenInterval, &m_listener) != noErr)
		{
			logging::warning("Cannot listen to the Audio Unit {}", m_descriptor.formatId);
			m_listener = nullptr;
			return;
		}
		AudioUnitEvent event{};
		for (const AudioUnitEventType type : {kAudioUnitEvent_ParameterValueChange,
				 kAudioUnitEvent_BeginParameterChangeGesture, kAudioUnitEvent_EndParameterChangeGesture})
			for (const Param& param : m_params)
			{
				if ((param.info.flags & plugin::ParamInfo::Bypass) != 0)
					continue; // a property, below
				event.mEventType = type;
				event.mArgument.mParameter = {m_unit, param.info.id, kAudioUnitScope_Global, 0};
				AUEventListenerAddEventType(m_listener, this, &event);
			}
		event.mEventType = kAudioUnitEvent_PropertyChange;
		for (const AudioUnitPropertyID id : {kAudioUnitProperty_Latency, kAudioUnitProperty_TailTime,
				 kAudioUnitProperty_ParameterList, kAudioUnitProperty_PresentPreset, kAudioUnitProperty_BypassEffect})
		{
			event.mArgument.mProperty = {m_unit, id, kAudioUnitScope_Global, 0};
			AUEventListenerAddEventType(m_listener, this, &event);
		}
	}

	void AuPlugin::eventArrived(
		void* self, void* /*object*/, const AudioUnitEvent* event, UInt64 /*hostTime*/, Float32 value)
	{
		auto& plugin = *static_cast<AuPlugin*>(self);
		Edit edit;
		switch (event->mEventType)
		{
		case kAudioUnitEvent_ParameterValueChange:
			edit.value = value;
			break;
		case kAudioUnitEvent_BeginParameterChangeGesture:
			edit.type = plugin::EventType::ParamGestureBegin;
			break;
		case kAudioUnitEvent_EndParameterChangeGesture:
			edit.type = plugin::EventType::ParamGestureEnd;
			break;
		case kAudioUnitEvent_PropertyChange:
			plugin.propertyChanged(event->mArgument.mProperty.mPropertyID);
			return;
		default:
			return;
		}
		edit.param = event->mArgument.mParameter.mParameterID;
		plugin.report(edit);
	}

	void AuPlugin::report(const Edit& edit)
	{
		if (!m_edits.tryPush(edit))
			logging::warning("Edits of the Audio Unit {} are lost", m_descriptor.formatId);
		if (m_hostParams != nullptr)
			m_hostParams->requestParamFlush();
	}

	void AuPlugin::propertyChanged(AudioUnitPropertyID id)
	{
		switch (id)
		{
		case kAudioUnitProperty_Latency:
			// Read when it is activated. Units post it from Initialize too, which must not restart them again.
			if (!m_active || readLatency() == m_latency)
				return;
			if (m_hostLatency != nullptr)
				m_hostLatency->latencyChanged();
			m_host.requestRestart();
			return;
		case kAudioUnitProperty_TailTime:
			readTail();
			if (m_hostTail != nullptr)
				m_hostTail->tailChanged();
			return;
		case kAudioUnitProperty_ParameterList:
			m_paramsOutdated = true;
			if (!m_active)
				m_host.requestCallback();
			else if (parameterList() != m_listedParams) // as for the latency
				m_host.requestRestart();
			return;
		case kAudioUnitProperty_BypassEffect:
		{
			UInt32 bypassed = 0;
			if (findParam(g_bypassParam) == nullptr || m_bypassWaits ||
				!property(id, bypassed, kAudioUnitScope_Global, 0) || (bypassed != 0) == m_bypass)
				return; // GNUbase's own change
			m_bypass = bypassed != 0;
			report({plugin::EventType::ParamValue, g_bypassParam, bypassed != 0 ? 1.0 : 0.0});
			return;
		}
		default: // another preset
			if (m_hostParams != nullptr)
				m_hostParams->rescanParams(plugin::HostParams::Values);
		}
	}

	uint32_t AuPlugin::readLatency() const
	{
		Float64 seconds = 0.0;
		property(kAudioUnitProperty_Latency, seconds, kAudioUnitScope_Global, 0);
		return seconds > 0.0 && seconds < 60.0 ? static_cast<uint32_t>(std::lround(seconds * m_sampleRate)) : 0;
	}

	void AuPlugin::readTail()
	{
		Float64 seconds = 0.0;
		const bool known = property(kAudioUnitProperty_TailTime, seconds, kAudioUnitScope_Global, 0);
		const double frames = seconds * m_sampleRate;
		m_tail = known && frames >= 0.0 && frames < plugin::g_infiniteTail ? static_cast<uint32_t>(std::ceil(frames))
																		   : plugin::g_infiniteTail;
	}

	void AuPlugin::onMainThread()
	{
		if (m_paramsOutdated && !m_active)
		{
			readParams();
			listen();
			if (m_hostParams != nullptr)
				m_hostParams->rescanParams(plugin::HostParams::All);
		}
		if (!m_offline)
			applyBypass();
		tellView();
	}

	void* AuPlugin::extension(std::string_view id)
	{
		if (id == plugin::Gui::extensionId())
			return m_editor.available() ? static_cast<plugin::Gui*>(&m_editor) : nullptr;
		if (id == plugin::NotePorts::extensionId() && !m_takesMidi && !m_sendsMidi)
			return nullptr;
		return plugin::provide<plugin::AudioPorts, plugin::ConfigurableAudioPorts, plugin::NotePorts, plugin::Params,
			plugin::State, plugin::Presets, plugin::Latency, plugin::Tail, plugin::TrackInfoListener>(this, id);
	}

	// ---- Ports ----

	uint32_t AuPlugin::audioPortCount(bool input) const
	{
		// A MIDI processor has elements only so that the host can render it.
		if (m_description.componentType == kAudioUnitType_MIDIProcessor)
			return 0;
		return static_cast<uint32_t>((input ? m_inputs : m_outputs).size());
	}

	bool AuPlugin::audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const
	{
		if (index >= audioPortCount(input))
			return false;
		info = (input ? m_inputs : m_outputs)[index].info;
		return true;
	}

	bool AuPlugin::applyAudioPortRequests(const std::vector<plugin::AudioPortRequest>& requests)
	{
		if (m_active || m_unit == nullptr)
			return false;
		using Ports = std::array<std::vector<plugin::AudioPortInfo>, 2>; // outputs, inputs
		Ports before;
		for (const bool input : {false, true})
			for (uint32_t i = 0; i < audioPortCount(input); ++i)
				audioPortInfo(input, i, before.at(input ? 1 : 0).emplace_back());
		Ports wanted = before;
		for (const plugin::AudioPortRequest& request : requests)
		{
			std::vector<plugin::AudioPortInfo>& ports = wanted.at(request.input ? 1 : 0);
			const size_t speakers = std::bitset<64>(request.speakers).count();
			const bool known = (request.layout == plugin::ChannelLayout::Mono && request.channelCount == 1) ||
				(request.layout == plugin::ChannelLayout::Stereo && request.channelCount == 2) ||
				(request.layout == plugin::ChannelLayout::Surround && speakers > 0 && request.channelCount == speakers);
			if (request.index >= ports.size() || !known)
				return false;
			ports[request.index].channelCount = request.channelCount;
			ports[request.index].layout = request.layout;
			ports[request.index].speakers = request.layout == plugin::ChannelLayout::Surround ? request.speakers : 0;
		}
		const auto channels = [](const std::vector<plugin::AudioPortInfo>& ports)
		{ return ports.empty() ? 0 : ports.front().channelCount; };
		if (!supportsChannels(channels(wanted[1]), channels(wanted[0])))
			return false;
		const auto apply = [this](const Ports& ports)
		{
			bool applied = true;
			for (const bool input : {true, false})
				for (uint32_t i = 0; i < audioPortCount(input); ++i)
				{
					const plugin::AudioPortInfo& info = ports.at(input ? 1 : 0)[i];
					const plugin::AudioPortInfo& current = (input ? m_inputs : m_outputs)[i].info;
					if (info.channelCount != current.channelCount || info.layout != current.layout ||
						info.speakers != current.speakers)
						applied = configure(input, i, info) && applied;
				}
			return applied;
		};
		if (!apply(wanted))
		{
			apply(before); // all or nothing
			return false;
		}
		if (m_hostAudioPorts != nullptr)
			m_hostAudioPorts->rescanAudioPorts();
		return true;
	}

	bool AuPlugin::notePortInfo(bool input, uint32_t index, plugin::NotePortInfo& info) const
	{
		if (index >= notePortCount(input))
			return false;
		info.id = 0;
		info.name = input ? "MIDI In" : "MIDI Out";
		info.dialects = plugin::NotePortInfo::Midi;
		info.preferred = plugin::NotePortInfo::Midi;
		if (input && m_mpe)
		{
			info.dialects |= plugin::NotePortInfo::MidiMpe;
			info.preferred = plugin::NotePortInfo::MidiMpe;
		}
		return true;
	}

	// ---- Parameters ----

	AuPlugin::Param* AuPlugin::findParam(uint32_t id) const noexcept
	{
		const auto found = std::lower_bound(m_paramIds.begin(), m_paramIds.end(), id,
			[](const auto& entry, uint32_t wanted) { return entry.first < wanted; });
		return found != m_paramIds.end() && found->first == id ? found->second : nullptr;
	}

	bool AuPlugin::paramInfo(uint32_t index, plugin::ParamInfo& info) const
	{
		if (index >= m_params.size())
			return false;
		info = m_params[index].info;
		return true;
	}

	bool AuPlugin::paramValue(uint32_t param, double& value) const
	{
		const Param* const found = findParam(param);
		if (found != nullptr && (found->info.flags & plugin::ParamInfo::Bypass) != 0)
		{
			value = m_bypass ? 1.0 : 0.0;
			return true;
		}
		AudioUnitParameterValue current = 0.0F;
		if (found == nullptr || AudioUnitGetParameter(m_unit, param, kAudioUnitScope_Global, 0, &current) != noErr)
			return false;
		value = current;
		return true;
	}

	bool AuPlugin::paramValueToText(uint32_t param, double value, std::string& text) const
	{
		const Param* const found = findParam(param);
		if (found == nullptr)
			return false;
		const plugin::ParamInfo& info = found->info;
		if (!found->valueNames.empty())
		{
			const double step = std::round(std::clamp(value, info.minimum, info.maximum) - info.minimum);
			text = found->valueNames[static_cast<size_t>(step)];
			return true;
		}
		if (found->hasStrings)
		{
			const auto asked = static_cast<AudioUnitParameterValue>(value);
			AudioUnitParameterStringFromValue request{param, &asked, nullptr};
			if (property(kAudioUnitProperty_ParameterStringFromValue, request, kAudioUnitScope_Global, 0) &&
				request.outString != nullptr)
			{
				text = takeText(request.outString);
				return true;
			}
		}
		if (info.stepCount == 1 && info.minimum == 0.0)
		{
			text = value >= 0.5 ? "On" : "Off";
			return true;
		}
		int decimals = std::abs(value) < 100.0 ? 2 : 1;
		if (info.stepCount > 0)
			decimals = 0;
		std::array<char, 64> number{};
		std::snprintf(number.data(), number.size(), "%.*f", decimals, value);
		text = number.data();
		if (!info.unit.empty())
			text += " " + info.unit;
		return true;
	}

	bool AuPlugin::paramTextToValue(uint32_t param, std::string_view text, double& value) const
	{
		const Param* const found = findParam(param);
		if (found == nullptr)
			return false;
		const plugin::ParamInfo& info = found->info;
		const auto name = std::find_if(found->valueNames.begin(), found->valueNames.end(),
			[text](const std::string& each) { return sameText(each, text); });
		if (name != found->valueNames.end())
		{
			value = info.minimum + static_cast<double>(std::distance(found->valueNames.begin(), name));
			return true;
		}
		const std::string copy(text);
		if (const Cf<CFStringRef> string = toCf(copy); found->hasStrings && string)
		{
			AudioUnitParameterValueFromString request{param, string.get(), 0.0F};
			if (property(kAudioUnitProperty_ParameterValueFromString, request, kAudioUnitScope_Global, 0))
			{
				value = std::clamp(static_cast<double>(request.outValue), info.minimum, info.maximum);
				return true;
			}
		}
		if (info.stepCount == 1 && (sameText(text, "on") || sameText(text, "off")))
		{
			value = sameText(text, "on") ? info.maximum : info.minimum;
			return true;
		}
		char* end = nullptr;
		const double parsed = std::strtod(copy.c_str(), &end);
		if (end == copy.c_str() || !std::isfinite(parsed))
			return false;
		value = std::clamp(parsed, info.minimum, info.maximum);
		return true;
	}

	void AuPlugin::applyParam(const plugin::Event& event) noexcept
	{
		if (event.space != plugin::g_coreEventSpace || event.type != plugin::EventType::ParamValue ||
			!std::isfinite(event.value))
			return;
		Param* const param = findParam(event.param);
		if (param == nullptr || (param->info.flags & plugin::ParamInfo::ReadOnly) != 0)
			return;
		const double value = std::clamp(event.value, param->info.minimum, param->info.maximum);
		if ((param->info.flags & plugin::ParamInfo::Bypass) != 0)
		{
			m_bypass = value >= 0.5;
			m_bypassWaits.store(true, std::memory_order_release);
			if (m_offline) // no real-time thread, and a render doesn't depend on when the main thread gets to it
				applyBypass();
			else
				m_host.requestCallback();
			return;
		}
		AudioUnitSetParameter(
			m_unit, event.param, kAudioUnitScope_Global, 0, static_cast<AudioUnitParameterValue>(value), 0);
		if (m_editor.open() && !param->changed.exchange(true, std::memory_order_acq_rel))
			m_host.requestCallback();
	}

	void AuPlugin::tellView()
	{
		for (Param& param : m_params)
		{
			if (!param.changed.exchange(false, std::memory_order_acq_rel))
				continue;
			AudioUnitEvent event{};
			event.mEventType = kAudioUnitEvent_ParameterValueChange;
			event.mArgument.mParameter = {m_unit, param.info.id, kAudioUnitScope_Global, 0};
			AUEventListenerNotify(m_listener, this, &event); // everyone but the adapter's own listener
		}
	}

	void AuPlugin::takeEdits(plugin::EventList& out) noexcept
	{
		Edit edit;
		while (m_edits.tryPop(edit))
		{
			plugin::Event event;
			event.type = edit.type;
			event.param = edit.param;
			event.value = edit.value;
			out.push(event);
		}
	}

	void AuPlugin::flushParams(const plugin::EventList& in, plugin::EventList& out) noexcept
	{
		for (const plugin::Event& event : in)
			applyParam(event);
		takeEdits(out);
	}

	// ---- Processing ----

	bool AuPlugin::setProcessMode(plugin::ProcessMode mode)
	{
		m_offline = mode == plugin::ProcessMode::Offline;
		return true;
	}

	bool AuPlugin::activate(double sampleRate, uint32_t /*minFrames*/, uint32_t maxFrames)
	{
		if (m_active || m_unit == nullptr || !(sampleRate > 0.0) || maxFrames == 0)
			return false;
		for (const bool input : {true, false})
		{
			std::vector<Port>& ports = input ? m_inputs : m_outputs;
			for (uint32_t i = 0; i < ports.size(); ++i)
			{
				if (!setFormat(input, i, ports[i].info.channelCount, sampleRate) && i == 0)
				{
					logging::error("The Audio Unit {} does not take {} Hz", m_descriptor.formatId, sampleRate);
					return false;
				}
				setLayout(input, i); // some units forget it with the format
				ports[i].samples.assign(size_t{maxFrames} * ports[i].info.channelCount, 0.0F);
				if (const AURenderCallbackStruct callback{pullInput, this}; input)
					setProperty(kAudioUnitProperty_SetRenderCallback, callback, kAudioUnitScope_Input, i);
			}
		}
		applyBypass();
		setProperty(kAudioUnitProperty_MaximumFramesPerSlice, UInt32{maxFrames}, kAudioUnitScope_Global, 0);
		setProperty(kAudioUnitProperty_OfflineRender, UInt32{m_offline ? 1U : 0U}, kAudioUnitScope_Global, 0);
		if (const OSStatus status = AudioUnitInitialize(m_unit); status != noErr)
		{
			logging::error("The Audio Unit {} could not be initialized ({})", m_descriptor.formatId, status);
			return false;
		}
		m_sampleRate = sampleRate;
		m_maxFrames = maxFrames;
		m_sampleTime = 0.0;
		m_renderFailed = false;
		m_converter.reset();
		m_latency = readLatency();
		readTail();
		m_active = true;
		return true;
	}

	void AuPlugin::deactivate()
	{
		if (!m_active)
			return;
		m_processing = false;
		AudioUnitUninitialize(m_unit);
		m_active = false;
		if (m_paramsOutdated)
			onMainThread();
	}

	bool AuPlugin::startProcessing() noexcept
	{
		m_processing.store(m_active, std::memory_order_release);
		return m_active;
	}

	void AuPlugin::stopProcessing() noexcept
	{
		m_processing.store(false, std::memory_order_release);
	}

	void AuPlugin::reset() noexcept
	{
		AudioUnitReset(m_unit, kAudioUnitScope_Global, 0);
		m_converter.reset();
	}

	plugin::ProcessStatus AuPlugin::process(const plugin::Process& process) noexcept
	{
		if (!m_processing.load(std::memory_order_relaxed) || process.frames > m_maxFrames)
			return plugin::ProcessStatus::Error;
		for (uint32_t i = 0; i < process.audioOutputCount; ++i)
			process.audioOutputs[i].constantMask = 0;
		takeEdits(process.eventsOut);

		m_process = &process;
		const plugin::EventList& events = process.eventsIn;
		size_t next = 0;
		uint32_t segment = 0;
		for (uint32_t start = 0; start < process.frames;)
		{
			while (next < events.size() && events[next].offset <= start)
				applyParam(events[next++]);
			uint32_t end = process.frames;
			for (size_t i = next; i < events.size(); ++i)
				if (events[i].type == plugin::EventType::ParamValue && events[i].space == plugin::g_coreEventSpace)
				{
					end = std::min(end, std::max(events[i].offset, start + plugin::g_minParameterSubBlock));
					break;
				}
			// A unit asks for the transport once per render call, so a new segment is a new one.
			for (; segment < process.transportCount && process.transport[segment].offset <= start; ++segment)
			{
				m_transport = process.transport[segment].transport;
				advance(m_transport, start - process.transport[segment].offset, m_sampleRate);
			}
			if (segment < process.transportCount)
				end = std::min(end, process.transport[segment].offset);
			renderBlock(process, start, end);
			start = end;
		}
		while (next < events.size())
			applyParam(events[next++]);
		m_process = nullptr;
		return plugin::ProcessStatus::Continue;
	}

	void AuPlugin::renderBlock(const plugin::Process& process, uint32_t start, uint32_t end) noexcept
	{
		m_start = start;
		m_frames = end - start;
		const bool playing = has(m_transport, plugin::Transport::Playing);
		m_playingChanged = playing != std::exchange(m_wasPlaying, playing);
		if (m_takesMidi)
			for (const plugin::Event& event : process.eventsIn)
			{
				if (event.offset >= end)
					break;
				if (event.offset >= start && event.space == plugin::g_coreEventSpace)
					sendNote(event, process.eventsIn, event.offset - start);
			}
		AudioTimeStamp time{};
		time.mSampleTime = m_sampleTime;
		time.mHostTime = mach_absolute_time();
		time.mFlags = kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid;
		for (uint32_t i = 0; i < m_outputs.size(); ++i)
			if (i == 0 || (i < process.audioOutputCount && process.audioOutputs[i].channelCount > 0))
				renderOutput(process, i, time);
		m_sampleTime += m_frames;
		advance(m_transport, m_frames, m_sampleRate);
	}

	void AuPlugin::renderOutput(const plugin::Process& process, uint32_t element, const AudioTimeStamp& time) noexcept
	{
		Port& port = m_outputs[element];
		const auto target = [&](uint32_t unitChannel)
		{
			const uint32_t channel = port.order[unitChannel];
			if (element < process.audioOutputCount && channel < process.audioOutputs[element].channelCount)
				return process.audioOutputs[element].channels[channel] + m_start;
			return port.samples.data() + (size_t{channel} * m_maxFrames);
		};
		auto* const list = reinterpret_cast<AudioBufferList*>(port.buffers.data());
		list->mNumberBuffers = port.info.channelCount;
		for (uint32_t channel = 0; channel < port.info.channelCount; ++channel)
			list->mBuffers[channel] = {1, static_cast<UInt32>(m_frames * sizeof(float)), target(channel)};
		AudioUnitRenderActionFlags flags = 0;
		const OSStatus status = AudioUnitRender(m_unit, &flags, &time, element, m_frames, list);
		for (uint32_t channel = 0; channel < port.info.channelCount; ++channel)
		{
			float* const samples = target(channel);
			if (status != noErr)
				std::fill_n(samples, m_frames, 0.0F);
			else if (const void* const own = list->mBuffers[channel].mData; own != samples && own != nullptr)
				std::memcpy(samples, own, m_frames * sizeof(float)); // a unit may answer with its own buffers
		}
		if (status != noErr && !std::exchange(m_renderFailed, true))
			logging::warning("The Audio Unit {} failed to render ({})", m_descriptor.formatId, status);
	}

	OSStatus AuPlugin::pullInput(void* self, AudioUnitRenderActionFlags* /*flags*/, const AudioTimeStamp* time,
		UInt32 element, UInt32 frames, AudioBufferList* data)
	{
		auto& plugin = *static_cast<AuPlugin*>(self);
		if (plugin.m_process == nullptr || element >= plugin.m_inputs.size() || frames > plugin.m_maxFrames ||
			data == nullptr)
			return kAudioUnitErr_InvalidParameter;
		// A unit may ask for the sub-block in pieces, and for the same piece for each output.
		uint32_t offset = 0;
		if (time != nullptr && (time->mFlags & kAudioTimeStampSampleTimeValid) != 0)
			offset = static_cast<uint32_t>(
				std::clamp(time->mSampleTime - plugin.m_sampleTime, 0.0, static_cast<double>(plugin.m_frames)));
		const uint32_t available = std::min(frames, plugin.m_frames - offset);
		const plugin::Process& process = *plugin.m_process;
		Port& port = plugin.m_inputs[element];
		for (uint32_t channel = 0; channel < data->mNumberBuffers; ++channel)
		{
			AudioBuffer& buffer = data->mBuffers[channel];
			const bool known = channel < port.info.channelCount;
			// Always a copy: the unit may write into what it gets.
			if (buffer.mData == nullptr && known)
			{
				buffer.mData = port.samples.data() + (size_t{channel} * plugin.m_maxFrames);
				buffer.mDataByteSize = static_cast<UInt32>(frames * sizeof(float));
			}
			if (buffer.mData == nullptr || buffer.mDataByteSize < frames * sizeof(float))
				return kAudioUnitErr_InvalidParameter;
			auto* const samples = static_cast<float*>(buffer.mData);
			uint32_t copied = 0;
			if (const uint32_t from = known ? port.order[channel] : 0;
				known && element < process.audioInputCount && from < process.audioInputs[element].channelCount)
			{
				copied = available;
				std::copy_n(process.audioInputs[element].channels[from] + plugin.m_start + offset, copied, samples);
			}
			std::fill(samples + copied, samples + frames, 0.0F);
		}
		return noErr;
	}

	void AuPlugin::sendNote(const plugin::Event& event, const plugin::EventList& list, uint32_t offset) noexcept
	{
		if (event.type == plugin::EventType::Sysex)
		{
			MusicDeviceSysEx(m_unit, list.bytes(event), event.data[1]);
			return;
		}
		m_converted.clear();
		m_converter.convert(event, m_converted);
		for (const plugin::Event& converted : m_converted)
		{
			const uint32_t word = converted.data[0];
			MusicDeviceMIDIEvent(m_unit, word & 0xFFU, (word >> 8U) & 0x7FU, (word >> 16U) & 0x7FU, offset);
		}
	}

	OSStatus AuPlugin::midiOutput(
		void* self, const AudioTimeStamp* /*time*/, UInt32 /*output*/, const MIDIPacketList* packets)
	{
		auto& plugin = *static_cast<AuPlugin*>(self);
		if (plugin.m_process == nullptr || packets == nullptr)
			return noErr; // outside a block there is nobody to take it
		const MIDIPacket* packet = &packets->packet[0];
		for (UInt32 i = 0; i < packets->numPackets; ++i, packet = MIDIPacketNext(packet))
		{
			// A packet's time is its frame in the render call.
			const uint32_t frame = packet->timeStamp < plugin.m_frames ? static_cast<uint32_t>(packet->timeStamp) : 0;
			plugin.takeMidi(plugin.m_start + frame, packet->data, packet->length);
		}
		return noErr;
	}

	void AuPlugin::takeMidi(uint32_t offset, const uint8_t* bytes, size_t size) noexcept
	{
		plugin::EventList& out = m_process->eventsOut;
		// The list is in the order of the frames, which the unit's outputs and its calls needn't be.
		if (!out.empty())
			offset = std::max(offset, out[out.size() - 1].offset);
		if (size > 0 && bytes[0] == 0xF0)
		{
			out.pushSysex(offset, 0, bytes, static_cast<uint32_t>(size));
			return;
		}
		for (size_t at = 0; at < size;)
		{
			const uint8_t status = bytes[at] & 0xF0U;
			const size_t length = status == 0xC0 || status == 0xD0 ? 2 : 3;
			if (status < 0x80 || status == 0xF0 || at + length > size)
				return;
			plugin::Event midi;
			midi.offset = offset;
			midi.type = plugin::EventType::Midi;
			midi.port = 0;
			for (size_t i = 0; i < length; ++i)
				midi.data[0] |= static_cast<uint32_t>(bytes[at + i]) << (8U * i);
			out.push(midi);
			at += length;
		}
	}

	// ---- The transport ----

	OSStatus AuPlugin::beatAndTempo(void* self, Float64* beat, Float64* tempo)
	{
		const plugin::Transport& transport = static_cast<AuPlugin*>(self)->m_transport;
		answer(beat, transport.positionQuarters);
		answer(tempo, transport.tempo);
		return noErr;
	}

	OSStatus AuPlugin::musicalTime(
		void* self, UInt32* toNextBeat, Float32* numerator, UInt32* denominator, Float64* barStart)
	{
		const auto& plugin = *static_cast<AuPlugin*>(self);
		const plugin::Transport& transport = plugin.m_transport;
		const double left = std::ceil(transport.positionQuarters) - transport.positionQuarters;
		answer(
			toNextBeat, transport.tempo > 0.0 ? std::lround(left * 60.0 / transport.tempo * plugin.m_sampleRate) : 0);
		answer(numerator, transport.timeSignatureNumerator);
		answer(denominator, transport.timeSignatureDenominator);
		answer(barStart, transport.barStart);
		return noErr;
	}

	OSStatus AuPlugin::transportState(void* self, Boolean* playing, Boolean* changed, Float64* position,
		Boolean* cycling, Float64* cycleStart, Float64* cycleEnd)
	{
		return transportState2(self, playing, nullptr, changed, position, cycling, cycleStart, cycleEnd);
	}

	OSStatus AuPlugin::transportState2(void* self, Boolean* playing, Boolean* recording, Boolean* changed,
		Float64* position, Boolean* cycling, Float64* cycleStart, Float64* cycleEnd)
	{
		const auto& plugin = *static_cast<AuPlugin*>(self);
		const plugin::Transport& transport = plugin.m_transport;
		answer(playing, has(transport, plugin::Transport::Playing));
		answer(recording, has(transport, plugin::Transport::Recording));
		answer(changed, plugin.m_playingChanged);
		answer(position, transport.position);
		answer(cycling, has(transport, plugin::Transport::Cycle));
		answer(cycleStart, transport.cycleStart);
		answer(cycleEnd, transport.cycleEnd);
		return noErr;
	}

	void AuPlugin::trackInfoChanged()
	{
		plugin::TrackInfo track;
		if (m_hostTrackInfo == nullptr || !m_hostTrackInfo->trackInfo(track))
			return;
		if (const Cf<CFStringRef> name = toCf(track.name))
			setProperty(kAudioUnitProperty_ContextName, CFStringRef{name.get()}, kAudioUnitScope_Global, 0);
	}

	// ---- State and presets ----

	bool AuPlugin::saveState(std::vector<uint8_t>& data, plugin::StateContext context)
	{
		CFPropertyListRef state = nullptr;
		if (!property(kAudioUnitProperty_ClassInfo, state, kAudioUnitScope_Global, 0) || state == nullptr)
			return false;
		Cf<CFPropertyListRef> owner(state);
		// A preset is about the unit's sound, not about whether it is bypassed.
		if (m_bypass && context != plugin::StateContext::Preset && CFGetTypeID(state) == CFDictionaryGetTypeID())
		{
			const CFMutableDictionaryRef bypassed =
				CFDictionaryCreateMutableCopy(nullptr, 0, static_cast<CFDictionaryRef>(state));
			CFDictionarySetValue(bypassed, g_bypassKey, kCFBooleanTrue);
			state = bypassed;
			owner.reset(state);
		}
		const Cf<CFDataRef> xml(CFPropertyListCreateData(nullptr, state, kCFPropertyListXMLFormat_v1_0, 0, nullptr));
		if (!xml)
			return false;
		const UInt8* const bytes = CFDataGetBytePtr(xml.get());
		data.assign(bytes, bytes + CFDataGetLength(xml.get()));
		return true;
	}

	bool AuPlugin::loadState(const uint8_t* data, size_t size, plugin::StateContext context)
	{
		if (data == nullptr || size == 0)
			return false;
		const Cf<CFDataRef> bytes(CFDataCreate(nullptr, data, static_cast<CFIndex>(size)));
		const Cf<CFPropertyListRef> state(
			CFPropertyListCreateWithData(nullptr, bytes.get(), kCFPropertyListImmutable, nullptr, nullptr));
		if (!state || CFGetTypeID(state.get()) != CFDictionaryGetTypeID())
			return false;
		// Another unit's state is none of this one's, and not every unit checks.
		const auto* const dictionary = static_cast<CFDictionaryRef>(state.get());
		if (static_cast<OSType>(codeIn(dictionary, CFSTR(kAUPresetTypeKey))) != m_description.componentType ||
			static_cast<OSType>(codeIn(dictionary, CFSTR(kAUPresetSubtypeKey))) != m_description.componentSubType ||
			static_cast<OSType>(codeIn(dictionary, CFSTR(kAUPresetManufacturerKey))) !=
				m_description.componentManufacturer)
			return false;
		CFPropertyListRef value = state.get();
		if (!setProperty(kAudioUnitProperty_ClassInfo, value, kAudioUnitScope_Global, 0))
			return false;
		if (context != plugin::StateContext::Preset && findParam(g_bypassParam) != nullptr)
		{
			m_bypass = CFDictionaryGetValue(dictionary, g_bypassKey) == kCFBooleanTrue;
			m_bypassWaits = true;
			applyBypass();
		}
		for (Param& param : m_params)
			param.changed = true;
		tellView();
		return true;
	}

	std::vector<plugin::PresetInfo> AuPlugin::presets()
	{
		std::vector<plugin::PresetInfo> presets;
		CFArrayRef list = nullptr;
		property(kAudioUnitProperty_FactoryPresets, list, kAudioUnitScope_Global, 0);
		const Cf<CFArrayRef> owner(list);
		for (CFIndex i = 0; list != nullptr && i < CFArrayGetCount(list); ++i)
		{
			const auto* const preset = static_cast<const AUPreset*>(CFArrayGetValueAtIndex(list, i));
			plugin::PresetInfo info;
			info.name = textOf(preset->presetName);
			info.key = std::to_string(preset->presetNumber);
			info.flags = plugin::PresetInfo::Factory;
			presets.push_back(std::move(info));
		}
		if (const char* const home = std::getenv("HOME"); home != nullptr)
			addPresetFiles(presets, std::filesystem::u8path(home), m_descriptor, plugin::PresetInfo::User);
		addPresetFiles(presets, "/", m_descriptor, plugin::PresetInfo::Factory);
		return presets;
	}

	bool AuPlugin::loadPreset(const plugin::PresetInfo& preset)
	{
		if (!preset.location.empty())
		{
			std::ifstream file(std::filesystem::u8path(preset.location), std::ios::binary);
			const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
			if (!loadState(bytes.data(), bytes.size(), plugin::StateContext::Preset))
				return false;
			if (m_hostParams != nullptr)
				m_hostParams->rescanParams(plugin::HostParams::Values);
			return true;
		}
		const std::vector<plugin::PresetInfo> all = presets();
		const auto found =
			std::find_if(all.begin(), all.end(), [&preset](const auto& each) { return each.key == preset.key; });
		if (found == all.end())
			return false;
		const Cf<CFStringRef> name = toCf(found->name);
		const AUPreset wanted{static_cast<SInt32>(std::strtol(found->key.c_str(), nullptr, 10)), name.get()};
		if (!setProperty(kAudioUnitProperty_PresentPreset, wanted, kAudioUnitScope_Global, 0))
			return false;
		for (Param& param : m_params)
			param.changed = true;
		tellView();
		if (m_hostParams != nullptr)
			m_hostParams->rescanParams(plugin::HostParams::Values);
		return true;
	}
}
