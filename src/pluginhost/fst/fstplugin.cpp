// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/fst/fstplugin.h"

#include "pluginhost/fst/presetfile.h"
#include "pluginhost/popupitems.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <utility>

namespace gnubase::pluginhost::fst
{
	namespace
	{
		constexpr uint32_t g_portChannels = 2;
		constexpr size_t g_maxMidi = 2048;    // events given to the plugin at once
		constexpr size_t g_maxOutputs = 4096; // events of a block
		constexpr size_t g_maxOutBytes = 65536;
		constexpr size_t g_maxShellPlugins = 4096;
		constexpr uint32_t g_guiIdleMs = 20;
		constexpr double g_sameValue = 1e-6; // values are floats in the plugin
		constexpr int g_programChunk = 1;    // the index of effGetChunk and effSetChunk: 0 is the bank
		constexpr int g_bankChunk = 0;

		// The plugin whose entry point runs on this thread: it calls its host before there is an effect to tell it by.
		thread_local FstPlugin* g_creating = nullptr;
		// The plugin whose [audio] call runs on this thread.
		thread_local const FstPlugin* g_audio = nullptr;
		// The plugin whose parameters GNUbase sets on this thread: what it reports meanwhile is no change of its own.
		thread_local const FstPlugin* g_setting = nullptr;

		// Sets a thread's plugin for a scope.
		template <typename T> class Scoped
		{
		public:
			Scoped(T& variable, T value) : m_variable(variable), m_before(std::exchange(variable, value)) {}
			~Scoped() { m_variable = m_before; }
			Scoped(const Scoped&) = delete;
			Scoped& operator=(const Scoped&) = delete;
			Scoped(Scoped&&) = delete;
			Scoped& operator=(Scoped&&) = delete;

		private:
			T& m_variable;
			T m_before;
		};

		// The interface doesn't name the texts' encoding: UTF-8 if they are valid, else Latin-1.
		std::string toUtf8(std::string_view chars)
		{
			bool valid = true;
			for (std::string_view left = chars; valid && !left.empty();)
			{
				const size_t length = utf8Length(left);
				valid = length != 0;
				left.remove_prefix(length);
			}
			std::string result;
			for (const char c : chars)
			{
				const auto byte = static_cast<unsigned char>(c);
				if (valid || byte < 0x80)
				{
					result += c;
				}
				else
				{
					result += static_cast<char>(0xc0U | (byte >> 6U));
					result += static_cast<char>(0x80U | (byte & 0x3fU));
				}
			}
			const size_t first = result.find_first_not_of(' ');
			const size_t last = result.find_last_not_of(' ');
			return first == std::string::npos ? std::string() : result.substr(first, last - first + 1);
		}

		uint32_t channelCount(int channels)
		{
			return static_cast<uint32_t>(std::max(channels, 0));
		}

		uint32_t portCount(uint32_t channels)
		{
			return (channels + g_portChannels - 1) / g_portChannels;
		}

		// The answer to audioMasterCanDo.
		bool hostCan(std::string_view what)
		{
			constexpr std::array<std::string_view, 9> known{"sendVstEvents", "sendVstMidiEvent", "sendVstTimeInfo",
				"receiveVstEvents", "receiveVstMidiEvent", "acceptIOChanges", "sizeWindow", "startStopProcess",
				"shellCategory"};
			return std::find(known.begin(), known.end(), what) != known.end();
		}

		void copyText(void* to, std::string_view chars)
		{
			if (to == nullptr)
				return;
			std::memcpy(to, chars.data(), chars.size());
			static_cast<char*>(to)[chars.size()] = 0;
		}
	}

	// ---- Creation ----

	FstPlugin::FstPlugin(std::shared_ptr<const Module> module, int32_t uniqueId, plugin::Host& host)
		: m_module(std::move(module)), m_host(host), m_hostAudioPorts(plugin::extension<plugin::HostAudioPorts>(host)),
		  m_hostParams(plugin::extension<plugin::HostParams>(host)),
		  m_hostLatency(plugin::extension<plugin::HostLatency>(host)),
		  m_hostGui(plugin::extension<plugin::HostGui>(host)),
		  m_hostTimers(plugin::extension<plugin::HostTimers>(host)),
		  m_folder(std::filesystem::u8path(m_module->path).parent_path().u8string()), m_uniqueId(uniqueId)
	{
		t_fstEffect* effect = nullptr;
		{
			const Scoped<FstPlugin*> creating(g_creating, this);
			effect = m_module->entry(&FstPlugin::hostCallback);
		}
		m_mainTime.sampleRate = m_sampleRate;
		if (effect == nullptr || effect->magic != kEffectMagic || effect->dispatcher == nullptr)
			return;
		// The host's own field: how the callback finds the instance.
		effect->resvd1 = reinterpret_cast<t_fstPtrInt>(this);
		if ((effect->flags & effFlagsCanReplacing) == 0 || effect->processReplacing == nullptr ||
			effect->setParameter == nullptr || effect->getParameter == nullptr)
		{
			effect->dispatcher(effect, effClose, 0, 0, nullptr, 0.0F);
			return;
		}
		m_effect = effect;
		m_uniqueId = effect->uniqueID;
		m_descriptor.format = "fst";
		// Unsigned, as DAWproject writes it.
		m_descriptor.formatId = std::to_string(static_cast<uint32_t>(m_uniqueId));
		m_descriptor.id = "fst:" + m_descriptor.formatId;
	}

	FstPlugin::~FstPlugin()
	{
		if (m_effect == nullptr)
			return;
		guiDestroy();
		if (m_active)
			deactivate();
		dispatch(effClose); // deletes the effect
	}

	bool FstPlugin::init()
	{
		if (m_effect == nullptr || m_initialized)
			return false;
		dispatch(effOpen);
		m_initialized = true;
		m_shell = dispatch(effGetPlugCategory) == kPlugCategShell;
		readPorts();
		m_noteInput =
			(m_effect->flags & effFlagsIsSynth) != 0 || canDo("receiveVstEvents") || canDo("receiveVstMidiEvent");
		m_noteOutput = canDo("sendVstEvents") || canDo("sendVstMidiEvent");
		m_mpe = canDo("MPE");
		m_defaults.resize(channelCount(m_effect->numParams));
		for (size_t i = 0; i < m_defaults.size(); ++i)
		{
			const int index = static_cast<int>(i);
			m_defaults[i] = std::clamp(static_cast<double>(m_effect->getParameter(m_effect, index)), 0.0, 1.0);
			// Many plugins don't know the question and answer no for all.
			m_automatable = m_automatable || dispatch(effCanBeAutomated, index) != 0;
		}
		describe();
		return true;
	}

	void FstPlugin::describe()
	{
		m_descriptor.name = text(effGetEffectName);
		if (m_descriptor.name.empty())
			m_descriptor.name = text(effGetProductString);
		if (m_descriptor.name.empty())
			m_descriptor.name = std::filesystem::u8path(m_module->path).stem().u8string();
		m_descriptor.vendor = text(effGetVendorString);
		const t_fstPtrInt vendorVersion = dispatch(effGetVendorVersion);
		m_descriptor.version = std::to_string(vendorVersion != 0 ? vendorVersion : m_effect->version);
		const t_fstPtrInt category = dispatch(effGetPlugCategory);
		if ((m_effect->flags & effFlagsIsSynth) != 0 || category == kPlugCategSynth)
			m_descriptor.features = {"instrument"};
		else if (category == kPlugCategAnalysis)
			m_descriptor.features = {"analyzer"};
		else if (m_outputs == 0 && m_noteInput && m_noteOutput)
			m_descriptor.features = {"note-effect"};
		else
			m_descriptor.features = {"audio-effect"};
	}

	std::vector<int32_t> FstPlugin::shellPlugins()
	{
		std::vector<int32_t> result;
		while (m_shell && result.size() < g_maxShellPlugins)
		{
			std::array<char, g_textSize> name{};
			const auto id = static_cast<int32_t>(dispatch(effShellGetNextPlugin, 0, 0, name.data()));
			if (id == 0 || std::find(result.begin(), result.end(), id) != result.end())
				break;
			result.push_back(id);
		}
		return result;
	}

	t_fstPtrInt FstPlugin::dispatch(int opcode, int index, t_fstPtrInt value, void* pointer, float option) const
	{
		return m_effect->dispatcher(m_effect, opcode, index, value, pointer, option);
	}

	std::string FstPlugin::text(int opcode, int index, t_fstPtrInt value) const
	{
		std::array<char, g_textSize> chars{};
		dispatch(opcode, index, value, chars.data());
		chars.back() = 0;
		return toUtf8(chars.data());
	}

	bool FstPlugin::canDo(std::string_view what) const
	{
		std::string question(what);
		return dispatch(effCanDo, 0, 0, question.data()) == 1;
	}

	void* FstPlugin::extension(std::string_view id)
	{
		if (!m_initialized)
			return nullptr;
		if ((m_effect->flags & effFlagsHasEditor) == 0 &&
			(id == plugin::Gui::extensionId() || id == plugin::Timers::extensionId()))
			return nullptr;
		return plugin::provide<plugin::AudioPorts, plugin::NotePorts, plugin::Params, plugin::State, plugin::Presets,
			plugin::Latency, plugin::Tail, plugin::Gui, plugin::Timers>(this, id);
	}

	// ---- What the plugin asks of its host ----

	t_fstPtrInt FstPlugin::hostCallback(
		t_fstEffect* effect, int opcode, int index, t_fstPtrInt value, void* const pointer, float option) noexcept
	{
		FstPlugin* self = g_creating;
		if (self == nullptr && effect != nullptr)
			self = reinterpret_cast<FstPlugin*>(effect->resvd1); // NOLINT(performance-no-int-to-ptr): set by us
		if (self == nullptr)
			return opcode == audioMasterVersion ? kVstVersion : 0;
		return self->host(opcode, index, value, pointer, option);
	}

	t_fstPtrInt FstPlugin::host(int opcode, int index, t_fstPtrInt value, void* pointer, float option) noexcept
	{
		switch (opcode)
		{
		case audioMasterAutomate:
			edit(plugin::EventType::ParamValue, index, option);
			return 0;
		case audioMasterBeginEdit:
			edit(plugin::EventType::ParamGestureBegin, index, 0.0F);
			return 1;
		case audioMasterEndEdit:
			edit(plugin::EventType::ParamGestureEnd, index, 0.0F);
			return 1;
		case audioMasterVersion:
			return kVstVersion;
		case audioMasterCurrentId:
			return m_uniqueId;
		case audioMasterGetTime:
			return reinterpret_cast<t_fstPtrInt>(onAudioThread() ? &m_time : &m_mainTime);
		case audioMasterTempoAt:
			return onAudioThread() ? std::lround(m_time.tempo * 10000.0) : 1200000;
		case audioMasterProcessEvents:
			if (pointer == nullptr || !onAudioThread())
				return 0;
			takeEvents(*static_cast<const t_fstEvents*>(pointer));
			return 1;
		case g_hostIoChanged:
			defer(DeferredIo);
			return 1;
		case audioMasterUpdateDisplay:
			defer(DeferredDisplay);
			return 1;
		case audioMasterSizeWindow:
			if (std::this_thread::get_id() != m_mainThread || !m_guiCreated || m_hostGui == nullptr || index <= 0 ||
				value <= 0)
				return 0;
			return m_hostGui->guiRequestResize(static_cast<uint32_t>(index), static_cast<uint32_t>(value)) ? 1 : 0;
		case audioMasterGetSampleRate:
			return std::lround(m_sampleRate);
		case audioMasterGetBlockSize:
			return static_cast<t_fstPtrInt>(m_maxFrames);
		case audioMasterGetCurrentProcessLevel:
			if (m_offline.load(std::memory_order_relaxed))
				return kVstProcessLevelOffline;
			return onAudioThread() ? kVstProcessLevelRealtime : kVstProcessLevelUnknown;
		case audioMasterGetVendorString:
		case audioMasterGetProductString:
			copyText(pointer, "GNUbase");
			return 1;
		case audioMasterGetVendorVersion:
			return 1;
		case audioMasterCanDo:
			return pointer != nullptr && hostCan(static_cast<const char*>(pointer)) ? 1 : 0;
		case audioMasterGetDirectory:
			return reinterpret_cast<t_fstPtrInt>(m_folder.c_str());
		default:
			return 0;
		}
	}

	bool FstPlugin::onAudioThread() const noexcept
	{
		return g_audio == this;
	}

	void FstPlugin::defer(uint32_t what) noexcept
	{
		m_deferred.fetch_or(what, std::memory_order_release);
		m_host.requestCallback();
	}

	void FstPlugin::edit(plugin::EventType type, int index, float value) noexcept
	{
		if (g_setting == this || index < 0 || static_cast<size_t>(index) >= m_defaults.size() || !std::isfinite(value))
			return;
		const Edit change{type, static_cast<uint32_t>(index), std::clamp(static_cast<double>(value), 0.0, 1.0)};
		if (!m_edits.tryPush(change))
			return;
		if (m_hostParams != nullptr)
			m_hostParams->requestParamFlush();
	}

	void FstPlugin::onMainThread()
	{
		const uint32_t deferred = m_deferred.exchange(0, std::memory_order_acquire);
		if ((deferred & DeferredDisplay) != 0 && m_hostParams != nullptr)
			m_hostParams->rescanParams(
				plugin::HostParams::Values | plugin::HostParams::Text | plugin::HostParams::Info);
		if ((deferred & DeferredIo) == 0)
			return;
		const bool ports =
			channelCount(m_effect->numInputs) != m_inputs || channelCount(m_effect->numOutputs) != m_outputs;
		if (!m_active)
		{
			// Activation reads the latency.
			if (!ports)
				return;
			readPorts();
			if (m_hostAudioPorts != nullptr)
				m_hostAudioPorts->rescanAudioPorts();
			return;
		}
		const bool latency = channelCount(m_effect->initialDelay) != m_latency;
		m_portsChanged = m_portsChanged || ports;
		if (latency && m_hostLatency != nullptr)
			m_hostLatency->latencyChanged();
		if (latency || ports)
			m_host.requestRestart();
	}

	// ---- Lifecycle ----

	bool FstPlugin::setProcessMode(plugin::ProcessMode mode)
	{
		m_offline.store(mode == plugin::ProcessMode::Offline, std::memory_order_relaxed);
		return true;
	}

	bool FstPlugin::activate(double sampleRate, uint32_t /*minFrames*/, uint32_t maxFrames)
	{
		if (!m_initialized || m_active || maxFrames == 0)
			return false;
		m_sampleRate = sampleRate;
		m_mainTime.sampleRate = sampleRate;
		m_maxFrames = maxFrames;
		m_inputPointers.assign(m_inputs, nullptr);
		m_outputPointers.assign(m_outputs, nullptr);
		m_silence.assign(maxFrames, 0.0F);
		m_discard.assign(maxFrames, 0.0F);
		m_out.resize(g_maxOutputs);
		m_outBytes.resize(g_maxOutBytes);
		if (m_noteInput)
		{
			m_converter.emplace(m_mpe ? plugin::NotePortInfo::MidiMpe : plugin::NotePortInfo::Midi);
			m_converted = plugin::EventList(NoteConverter::g_maxOutputs, 0, 0);
			m_midi.resize(g_maxMidi);
			m_midiList.resize((sizeof(t_fstEvents) / sizeof(t_fstPtrInt)) + g_maxMidi);
		}
		m_wasPlaying = false;
		m_resetNotes = false;
		dispatch(effSetSampleRate, 0, 0, nullptr, static_cast<float>(sampleRate));
		dispatch(effSetBlockSize, 0, static_cast<t_fstPtrInt>(maxFrames));
		dispatch(effMainsChanged, 0, 1);
		m_latency = channelCount(m_effect->initialDelay);
		// 0 says nothing about the tail and 1 that there is none.
		const t_fstPtrInt tail = dispatch(effGetTailSize);
		m_tail = tail > 1 ? static_cast<uint32_t>(std::min<t_fstPtrInt>(tail, std::numeric_limits<int32_t>::max())) : 0;
		if (m_tail == static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
			m_tail = plugin::g_infiniteTail;
		m_active = true;
		return true;
	}

	void FstPlugin::deactivate()
	{
		if (!m_active)
			return;
		dispatch(effMainsChanged, 0, 0);
		m_active = false;
		if (std::exchange(m_portsChanged, false))
		{
			readPorts();
			if (m_hostAudioPorts != nullptr)
				m_hostAudioPorts->rescanAudioPorts();
		}
	}

	bool FstPlugin::startProcessing() noexcept
	{
		if (!m_active)
			return false;
		const Scoped<const FstPlugin*> audio(g_audio, this);
		dispatch(effStartProcess);
		m_processing.store(true, std::memory_order_release);
		return true;
	}

	void FstPlugin::stopProcessing() noexcept
	{
		if (!m_processing.exchange(false, std::memory_order_acq_rel))
			return;
		const Scoped<const FstPlugin*> audio(g_audio, this);
		dispatch(effStopProcess);
	}

	void FstPlugin::reset() noexcept
	{
		// Switching the plugin off and on would do it, but only on the main thread: its voices end with the next block.
		if (!m_converter)
			return;
		m_converter->reset();
		m_resetNotes = true;
	}

	// ---- Processing ----

	plugin::ProcessStatus FstPlugin::process(const plugin::Process& process) noexcept
	{
		// More channels than at activation wait for the restart that the plugin asked for.
		if (!m_processing.load(std::memory_order_relaxed) || channelCount(m_effect->numInputs) > m_inputs ||
			channelCount(m_effect->numOutputs) > m_outputs)
			return plugin::ProcessStatus::Error;
		const Scoped<const FstPlugin*> audio(g_audio, this);
		constexpr uint32_t step = plugin::g_minParameterSubBlock;
		const plugin::EventList& events = process.eventsIn;
		const plugin::TransportSegment fallback{};
		const plugin::TransportSegment* segments = process.transportCount > 0 ? process.transport : &fallback;
		const uint32_t segmentCount = std::max(process.transportCount, 1U);
		const uint32_t frames = std::min(process.frames, m_maxFrames);
		m_outCount = 0;
		m_outByteCount = 0;
		m_midiCount = 0;
		m_start = 0;
		m_end = frames;
		drainEdits(nullptr);

		size_t next = 0;
		for (uint32_t s = 0; s < segmentCount; ++s)
		{
			const bool lastSegment = s + 1 == segmentCount;
			const uint32_t segmentEnd = lastSegment ? frames : std::clamp(segments[s + 1].offset, m_start, frames);
			if (segmentEnd == m_start && !lastSegment)
				continue;
			do
			{
				// The sub-block ends at the first parameter change that is at least a step away, on the grid of steps,
				// and leaves at least a step for the last one.
				m_end = segmentEnd;
				const uint32_t steps = (segmentEnd - m_start) / step;
				for (size_t i = next; steps > 1 && i < events.size() && events[i].offset < segmentEnd; ++i)
				{
					if (events[i].type != plugin::EventType::ParamValue || events[i].space != plugin::g_coreEventSpace)
						continue;
					const uint32_t offset = std::max(events[i].offset, m_start) - m_start;
					if (const uint32_t at = std::min(offset / step, steps - 1); at > 0)
					{
						m_end = m_start + (at * step);
						break;
					}
				}
				setTime(segments[s], m_start);
				const bool last = lastSegment && m_end == segmentEnd;
				while (next < events.size() && (last || events[next].offset < m_end))
					input(events[next++], events);
				sendMidi();
				if (m_end > m_start)
					render(process, m_start, m_end);
				m_start = m_end;
			} while (m_start < segmentEnd);
		}

		for (size_t i = 0; i < m_outCount; ++i)
		{
			const plugin::Event& event = m_out[i];
			if (event.type == plugin::EventType::Sysex)
				process.eventsOut.pushSysex(event.offset, event.port, m_outBytes.data() + event.data[0], event.data[1]);
			else
				process.eventsOut.push(event);
		}
		for (uint32_t i = 0; i < process.audioOutputCount; ++i)
			process.audioOutputs[i].constantMask = 0;
		return plugin::ProcessStatus::Continue;
	}

	void FstPlugin::render(const plugin::Process& process, uint32_t start, uint32_t end) noexcept
	{
		for (uint32_t c = 0; c < m_inputs; ++c)
		{
			const uint32_t port = c / g_portChannels;
			const uint32_t channel = c % g_portChannels;
			const bool connected = port < process.audioInputCount && channel < process.audioInputs[port].channelCount;
			m_inputPointers[c] = connected ? process.audioInputs[port].channels[channel] + start : m_silence.data();
		}
		for (uint32_t c = 0; c < m_outputs; ++c)
		{
			const uint32_t port = c / g_portChannels;
			const uint32_t channel = c % g_portChannels;
			const bool connected = port < process.audioOutputCount && channel < process.audioOutputs[port].channelCount;
			m_outputPointers[c] = connected ? process.audioOutputs[port].channels[channel] + start : m_discard.data();
		}
		m_effect->processReplacing(
			m_effect, m_inputPointers.data(), m_outputPointers.data(), static_cast<int>(end - start));
	}

	void FstPlugin::setTime(const plugin::TransportSegment& segment, uint32_t start) noexcept
	{
		using Transport = plugin::Transport;
		const Transport& transport = segment.transport;
		const auto since = static_cast<int64_t>(start) - static_cast<int64_t>(std::min(segment.offset, start));
		const int64_t position = transport.position + since;
		const bool playing = (transport.flags & Transport::Playing) != 0;
		const bool tempo = (transport.flags & Transport::TempoValid) != 0;
		m_time = t_fstTimeInfo{};
		m_time.sampleRate = m_sampleRate;
		m_time.samplePos = static_cast<double>(position);
		m_time.tempo = tempo ? transport.tempo : 120.0;
		m_time.timeSigNumerator = transport.timeSignatureNumerator;
		m_time.timeSigDenominator = transport.timeSignatureDenominator;
		int flags = tempo ? kVstTempoValid : 0;
		if (playing != m_wasPlaying || (playing && position != m_nextPosition))
			flags |= kVstTransportChanged;
		if (playing)
			flags |= kVstTransportPlaying;
		if ((transport.flags & Transport::Recording) != 0)
			flags |= kVstTransportRecording;
		if ((transport.flags & Transport::MusicalValid) != 0)
		{
			const double quarters = tempo ? static_cast<double>(since) * transport.tempo / 60.0 / m_sampleRate : 0.0;
			m_time.ppqPos = transport.positionQuarters + quarters;
			m_time.barStartPos = transport.barStart;
			flags |= kVstPpqPosValid | kVstBarsValid | kVstTimeSigValid;
		}
		if ((transport.flags & Transport::Cycle) != 0)
		{
			m_time.cycleStartPos = transport.cycleStart;
			m_time.cycleEndPos = transport.cycleEnd;
			flags |= kVstTransportCycleActive | kVstCyclePosValid;
		}
		m_time.flags = flags;
		m_wasPlaying = playing;
		m_nextPosition = position + (m_end - start);
	}

	void FstPlugin::setParameter(uint32_t param, double value) noexcept
	{
		if (param >= m_defaults.size() || !std::isfinite(value))
			return;
		const Scoped<const FstPlugin*> setting(g_setting, this);
		m_effect->setParameter(m_effect, static_cast<int>(param), static_cast<float>(std::clamp(value, 0.0, 1.0)));
	}

	void FstPlugin::input(const plugin::Event& event, const plugin::EventList& list) noexcept
	{
		if (event.space != plugin::g_coreEventSpace)
			return;
		if (event.type == plugin::EventType::ParamValue)
		{
			setParameter(event.param, event.value);
			return;
		}
		if (!m_converter || event.port > 0)
			return;
		const auto slot = [this](uint32_t offset, t_fstEventType type, size_t size) -> MidiSlot&
		{
			if (m_midiCount == m_midi.size())
				sendMidi();
			MidiSlot& added = m_midi[m_midiCount++];
			added = MidiSlot{};
			added.event.type = type;
			added.event.byteSize = static_cast<int>(size);
			added.event.deltaFrames =
				static_cast<int>(std::clamp(offset, m_start, std::max(m_end, m_start + 1) - 1) - m_start);
			return added;
		};
		if (event.type == plugin::EventType::Sysex)
		{
			t_fstSysexEvent& sysex = slot(event.offset, kVstSysExType, sizeof(t_fstSysexEvent)).sysex;
			sysex.dumpBytes = static_cast<t_fstPtrInt>(event.data[1]);
			// The interface has no const; plugins only read it.
			sysex.sysexDump = reinterpret_cast<char*>(const_cast<uint8_t*>(list.bytes(event)));
			return;
		}
		m_converted.clear();
		m_converter->convert(event, m_converted);
		for (const plugin::Event& message : m_converted)
		{
			t_fstMidiEvent& midi = slot(message.offset, kVstMidiType, sizeof(t_fstMidiEvent)).midi;
			for (unsigned i = 0; i < 3; ++i)
				midi.midiData[i] = static_cast<unsigned char>((message.data[0] >> (8 * i)) & 0xffU);
		}
	}

	void FstPlugin::sendMidi() noexcept
	{
		if (std::exchange(m_resetNotes, false))
		{
			// All notes off and all sound off, on every channel, before the block's own events.
			std::array<MidiSlot, 32> off{};
			std::array<t_fstPtrInt, (sizeof(t_fstEvents) / sizeof(t_fstPtrInt)) + off.size()> list{};
			auto* events = reinterpret_cast<t_fstEvents*>(list.data());
			events->numEvents = static_cast<int>(off.size());
			for (size_t i = 0; i < off.size(); ++i)
			{
				off[i].midi.type = kVstMidiType;
				off[i].midi.byteSize = static_cast<int>(sizeof(t_fstMidiEvent));
				off[i].midi.midiData[0] = static_cast<unsigned char>(0xb0U | (i / 2));
				off[i].midi.midiData[1] = i % 2 == 0 ? 123 : 120;
				events->events[i] = &off[i].event;
			}
			dispatch(effProcessEvents, 0, 0, events);
		}
		if (m_midiCount == 0)
			return;
		auto* events = reinterpret_cast<t_fstEvents*>(m_midiList.data());
		events->numEvents = static_cast<int>(m_midiCount);
		for (size_t i = 0; i < m_midiCount; ++i)
			events->events[i] = &m_midi[i].event;
		dispatch(effProcessEvents, 0, 0, events);
		m_midiCount = 0;
	}

	void FstPlugin::addOutput(const plugin::Event& event) noexcept
	{
		if (m_outCount == m_out.size())
			return;
		// Plugins may report their events in any order.
		size_t at = m_outCount++;
		for (; at > 0 && m_out[at - 1].offset > event.offset; --at)
			m_out[at] = m_out[at - 1];
		m_out[at] = event;
	}

	void FstPlugin::takeEvents(const t_fstEvents& events) noexcept
	{
		for (int i = 0; i < events.numEvents; ++i)
		{
			const t_fstEvent* from = events.events[i];
			if (from == nullptr)
				continue;
			plugin::Event event;
			const uint32_t last = std::max(m_end, m_start + 1) - 1;
			event.offset = m_start + std::min(channelCount(from->deltaFrames), last - m_start);
			event.port = 0;
			if (from->type == kVstMidiType)
			{
				const unsigned char* bytes = reinterpret_cast<const t_fstMidiEvent*>(from)->midiData;
				const uint32_t status = bytes[0] & 0xf0U;
				if (status == 0x80U || status == 0x90U)
				{
					const bool on = status == 0x90U && bytes[2] != 0;
					event.type = on ? plugin::EventType::NoteOn : plugin::EventType::NoteOff;
					event.channel = static_cast<int16_t>(bytes[0] & 0x0fU);
					event.key = static_cast<int16_t>(bytes[1] & 0x7fU);
					event.value = status == 0x90U && !on ? 0.0 : (bytes[2] & 0x7fU) / 127.0;
				}
				else if (status >= 0x80U)
				{
					event.type = plugin::EventType::Midi;
					event.data[0] = bytes[0] | (uint32_t{bytes[1]} << 8U) | (uint32_t{bytes[2]} << 16U);
				}
				else
				{
					continue;
				}
				addOutput(event);
			}
			else if (from->type == kVstSysExType)
			{
				const auto* sysex = reinterpret_cast<const t_fstSysexEvent*>(from);
				// Plugins write 32 bits, unlike the header's declaration, and may leave anything in the padding after
				// them.
				const uint32_t size = channelCount(static_cast<int32_t>(sysex->dumpBytes));
				if (sysex->sysexDump == nullptr || size == 0 || size > m_outBytes.size() - m_outByteCount)
					continue;
				std::memcpy(m_outBytes.data() + m_outByteCount, sysex->sysexDump, size);
				event.type = plugin::EventType::Sysex;
				event.data[0] = static_cast<uint32_t>(m_outByteCount);
				event.data[1] = size;
				m_outByteCount += size;
				addOutput(event);
			}
		}
	}

	void FstPlugin::drainEdits(plugin::EventList* out) noexcept
	{
		Edit change;
		while (m_edits.tryPop(change))
		{
			plugin::Event event;
			event.type = change.type;
			event.param = change.param;
			event.value = change.type == plugin::EventType::ParamValue ? change.value : 0.0;
			if (out != nullptr)
				out->push(event);
			else
				addOutput(event);
		}
	}

	// ---- Ports ----

	void FstPlugin::readPorts()
	{
		m_inputs = channelCount(m_effect->numInputs);
		m_outputs = channelCount(m_effect->numOutputs);
	}

	uint32_t FstPlugin::audioPortCount(bool input) const
	{
		return portCount(input ? m_inputs : m_outputs);
	}

	uint32_t FstPlugin::notePortCount(bool input) const
	{
		const bool has = input ? m_noteInput : m_noteOutput;
		return has ? 1 : 0;
	}

	bool FstPlugin::audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const
	{
		const uint32_t channels = input ? m_inputs : m_outputs;
		if (index >= portCount(channels))
			return false;
		const bool synth = (m_effect->flags & effFlagsIsSynth) != 0;
		const bool main = index == 0 && !(input && synth);
		info = plugin::AudioPortInfo{};
		info.id = index;
		info.channelCount = std::min(channels - (index * g_portChannels), g_portChannels);
		info.layout = info.channelCount == 1 ? plugin::ChannelLayout::Mono : plugin::ChannelLayout::Stereo;
		info.flags = main ? plugin::AudioPortInfo::Main : plugin::AudioPortInfo::Optional;
		if (main)
			info.name = input ? "Input" : "Output";
		else
			info.name = (input ? "Side-chain " : "Output ") + std::to_string(input && !synth ? index : index + 1);
		return true;
	}

	bool FstPlugin::notePortInfo(bool input, uint32_t index, plugin::NotePortInfo& info) const
	{
		if (index >= notePortCount(input))
			return false;
		info = plugin::NotePortInfo{};
		info.name = input ? "MIDI Input" : "MIDI Output";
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

	bool FstPlugin::paramInfo(uint32_t index, plugin::ParamInfo& info) const
	{
		if (index >= m_defaults.size())
			return false;
		const int param = static_cast<int>(index);
		info = plugin::ParamInfo{};
		info.id = index;
		info.name = text(effGetParamName, param);
		if (info.name.empty())
			info.name = "Parameter " + std::to_string(index + 1);
		info.unit = text(effGetParamLabel, param);
		info.defaultValue = m_defaults[index];
		if (!m_automatable || dispatch(effCanBeAutomated, param) != 0)
			info.flags = plugin::ParamInfo::Automatable;
		return true;
	}

	bool FstPlugin::paramValue(uint32_t param, double& value) const
	{
		if (param >= m_defaults.size())
			return false;
		value = std::clamp(static_cast<double>(m_effect->getParameter(m_effect, static_cast<int>(param))), 0.0, 1.0);
		return true;
	}

	bool FstPlugin::paramValueToText(uint32_t param, double value, std::string& text) const
	{
		// The plugin gives the text of its current value only.
		double current = 0.0;
		if (!paramValue(param, current) || std::abs(current - value) > g_sameValue)
			return false;
		text = this->text(effGetParamDisplay, static_cast<int>(param));
		return !text.empty();
	}

	bool FstPlugin::paramTextToValue(uint32_t param, std::string_view text, double& value) const
	{
		double before = 0.0;
		if (!paramValue(param, before))
			return false;
		// The plugin sets the parameter to the text's value; it goes back, as this only asks.
		const Scoped<const FstPlugin*> setting(g_setting, this);
		std::string chars(text);
		const bool known = dispatch(effString2Parameter, static_cast<int>(param), 0, chars.data()) != 0;
		if (known && !paramValue(param, value))
			return false;
		double after = 0.0;
		if (paramValue(param, after) && after != before)
			m_effect->setParameter(m_effect, static_cast<int>(param), static_cast<float>(before));
		return known;
	}

	void FstPlugin::flushParams(const plugin::EventList& in, plugin::EventList& out) noexcept
	{
		for (const plugin::Event& event : in)
		{
			if (event.space == plugin::g_coreEventSpace && event.type == plugin::EventType::ParamValue)
				setParameter(event.param, event.value);
		}
		drainEdits(&out);
	}

	// ---- State and presets ----

	bool FstPlugin::saveState(std::vector<uint8_t>& data, plugin::StateContext context)
	{
		if (!m_initialized)
			return false;
		PresetFile preset;
		preset.pluginId = m_uniqueId;
		preset.pluginVersion = m_effect->version;
		preset.count = static_cast<int32_t>(m_defaults.size());
		preset.name = text(effGetProgramName);
		if ((m_effect->flags & effFlagsProgramChunks) != 0)
		{
			// A preset is one program; the plugin's whole state is the bank, with the edits of every program.
			preset.bank = context != plugin::StateContext::Preset;
			if (preset.bank)
			{
				preset.count = m_effect->numPrograms;
				preset.program = static_cast<int32_t>(dispatch(effGetProgram));
			}
			void* chunk = nullptr;
			const t_fstPtrInt size =
				dispatch(effGetChunk, preset.bank ? g_bankChunk : g_programChunk, 0, static_cast<void*>(&chunk));
			if (chunk == nullptr || size <= 0)
				return false;
			const auto* bytes = static_cast<const uint8_t*>(chunk);
			preset.hasChunk = true;
			preset.chunk.assign(bytes, bytes + size);
		}
		else
		{
			for (size_t i = 0; i < m_defaults.size(); ++i)
				preset.values.push_back(m_effect->getParameter(m_effect, static_cast<int>(i)));
		}
		data = writePresetFile(preset);
		return true;
	}

	bool FstPlugin::loadState(const uint8_t* data, size_t size, plugin::StateContext /*context*/)
	{
		if (!m_initialized)
			return false;
		std::optional<PresetFile> preset = readPresetFile(data, size);
		if (!preset || preset->pluginId != m_uniqueId)
			return false;
		if (preset->hasChunk)
		{
			if ((m_effect->flags & effFlagsProgramChunks) == 0 || preset->chunk.empty())
				return false;
			const Scoped<const FstPlugin*> setting(g_setting, this);
			// Before the chunk: choosing a program resets some plugins to its stored settings.
			if (preset->program >= 0 && preset->program < m_effect->numPrograms)
				dispatch(effSetProgram, 0, preset->program);
			dispatch(effSetChunk, preset->bank ? g_bankChunk : g_programChunk,
				static_cast<t_fstPtrInt>(preset->chunk.size()), preset->chunk.data());
		}
		else
		{
			for (size_t i = 0; i < preset->values.size(); ++i)
				setParameter(static_cast<uint32_t>(i), static_cast<double>(preset->values[i]));
			if (!preset->name.empty())
				dispatch(effSetProgramName, 0, 0, preset->name.data());
		}
		if (m_hostParams != nullptr)
			m_hostParams->rescanParams(plugin::HostParams::Values);
		return true;
	}

	std::vector<plugin::PresetInfo> FstPlugin::presets()
	{
		std::vector<plugin::PresetInfo> result;
		const int count = m_effect->numPrograms;
		for (int i = 0; count > 1 && i < count; ++i) // one program is only the current settings
		{
			plugin::PresetInfo preset;
			preset.name = text(effGetProgramNameIndexed, i, -1);
			if (preset.name.empty())
				preset.name = "Program " + std::to_string(i + 1);
			preset.key = std::to_string(i);
			preset.flags = plugin::PresetInfo::Factory;
			result.push_back(std::move(preset));
		}
		return result;
	}

	bool FstPlugin::loadPreset(const plugin::PresetInfo& preset)
	{
		if (!m_initialized)
			return false;
		if (!preset.location.empty())
		{
			std::ifstream file(std::filesystem::u8path(preset.location), std::ios::binary);
			const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
			return loadState(bytes.data(), bytes.size(), plugin::StateContext::Preset);
		}
		int program = -1;
		const char* end = preset.key.data() + preset.key.size();
		const auto [parsed, error] = std::from_chars(preset.key.data(), end, program);
		if (error != std::errc() || parsed != end || program < 0 || program >= m_effect->numPrograms)
			return false;
		{
			const Scoped<const FstPlugin*> setting(g_setting, this);
			dispatch(effSetProgram, 0, program);
		}
		if (m_hostParams != nullptr)
			m_hostParams->rescanParams(plugin::HostParams::Values);
		return true;
	}

	// ---- Editor ----

	bool FstPlugin::guiIsApiSupported(plugin::WindowApi api, bool floating) const
	{
#ifdef _WIN32
		constexpr plugin::WindowApi native = plugin::WindowApi::Win32;
#elif defined(__APPLE__)
		constexpr plugin::WindowApi native = plugin::WindowApi::Cocoa;
#else
		constexpr plugin::WindowApi native = plugin::WindowApi::X11;
#endif
		return !floating && api == native && (m_effect->flags & effFlagsHasEditor) != 0;
	}

	bool FstPlugin::guiCreate(plugin::WindowApi api, bool floating)
	{
		if (m_guiCreated || !guiIsApiSupported(api, floating))
			return false;
		m_guiCreated = true;
		return true;
	}

	void FstPlugin::guiDestroy()
	{
		if (m_guiTimer != 0)
			m_hostTimers->unregisterTimer(std::exchange(m_guiTimer, 0));
		if (std::exchange(m_guiOpen, false))
			dispatch(effEditClose);
		m_guiCreated = false;
	}

	bool FstPlugin::guiSize(uint32_t& width, uint32_t& height) const
	{
		if (!m_guiCreated)
			return false;
		t_fstRectangle* rect = nullptr;
		dispatch(effEditGetRect, 0, 0, static_cast<void*>(&rect));
		if (rect == nullptr || rect->right <= rect->left || rect->bottom <= rect->top)
			return false;
		width = static_cast<uint32_t>(rect->right - rect->left);
		height = static_cast<uint32_t>(rect->bottom - rect->top);
		return true;
	}

	bool FstPlugin::guiSetParent(const plugin::WindowHandle& parent)
	{
		if (!m_guiCreated || m_guiOpen || parent.handle == 0 || !guiIsApiSupported(parent.api, false))
			return false;
		uint32_t oldWidth = 0;
		uint32_t oldHeight = 0;
		guiSize(oldWidth, oldHeight);
		// NOLINTNEXTLINE(performance-no-int-to-ptr): a native window handle, which the interface passes as a pointer
		dispatch(effEditOpen, 0, 0, reinterpret_cast<void*>(static_cast<uintptr_t>(parent.handle)));
		m_guiOpen = true;
		if (m_hostTimers != nullptr)
			m_guiTimer = m_hostTimers->registerTimer(g_guiIdleMs);
		// Some plugins know their editor's size only once it is open.
		uint32_t width = 0;
		uint32_t height = 0;
		if (guiSize(width, height) && (width != oldWidth || height != oldHeight) && m_hostGui != nullptr)
			m_hostGui->guiRequestResize(width, height);
		return true;
	}

	void FstPlugin::timerFired(uint32_t timerId) noexcept
	{
		if (m_guiOpen && timerId == m_guiTimer)
			dispatch(effEditIdle);
	}
}
