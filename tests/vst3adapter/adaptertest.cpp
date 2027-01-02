// SPDX-License-Identifier: GPL-3.0-or-later
// The VST3 plugin of the adapter tests (adaptertest.h, README.md). Written against the VST3 interfaces only, without
// the SDK's plugin classes, so every call between host and plugin is visible here.
//
// VST3 objects are reference counted and delete themselves on their last release, so they are created with new and
// handed over to their first owner; that is the format's ownership model, not a GNUbase one.
#include "adaptertest.h"

#include "pluginhost/vst3/vst3ns.h"

#include "pluginterfaces/base/funknownimpl.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/base/ipluginbase.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/gui/iplugviewcontentscalesupport.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstchannelcontextinfo.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivstcontextmenu.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivsthostapplication.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstmidilearn.h"
#include "pluginterfaces/vst/ivstmidimapping2.h"
#include "pluginterfaces/vst/ivstnoteexpression.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstparameterfunctionname.h"
#include "pluginterfaces/vst/ivstpluginterfacesupport.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/ivstunits.h"
#include "pluginterfaces/vst/vstspeaker.h"
#include "testutils/cocoaview.h"
#ifdef __linux__
#include "waylandview.h"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
	using namespace gnubase::tests::vst3adapter;
	using vst::kResultFalse;
	using vst::kResultOk;
	using vst::kResultTrue;
	using vst::tresult;
	namespace sv = vst::Vst;

	const vst::TUID g_componentId = INLINE_UID(0x6E7A2B11, 0x4C3D4E5F, 0x8A9B0C1D, 0x2E3F4051);
	const vst::TUID g_controllerId = INLINE_UID(0x1F2E3D4C, 0x5B6A7988, 0x97A6B5C4, 0xD3E2F100);
	// With IMidiMapping2 (g_midi2ClassId)
	const vst::TUID g_midi2ComponentId = INLINE_UID(0x6E7A2B11, 0x4C3D4E5F, 0x8A9B0C1D, 0x2E3F4052);
	const vst::TUID g_midi2ControllerId = INLINE_UID(0x1F2E3D4C, 0x5B6A7988, 0x97A6B5C4, 0xD3E2F101);
	// Without a component state (g_statelessClassId), with the first controller
	const vst::TUID g_statelessComponentId = INLINE_UID(0x6E7A2B11, 0x4C3D4E5F, 0x8A9B0C1D, 0x2E3F4053);
	constexpr std::array<double, 3> g_programGains{0.5, 1.0, 0.25}; // normalized Gain of each program
	constexpr std::array<const char*, 3> g_programNames{"Init", "Loud", "Quiet"};
	constexpr std::array<const char*, 3> g_modeNames{"Clean", "Invert", "Mute"};
	constexpr int32_t g_componentMagic = 0x33424e47;  // "GNB3"
	constexpr int32_t g_controllerMagic = 0x43424e47; // "GNBC"

	void copy(sv::TChar* to, const char* from, size_t size = 128)
	{
		size_t i = 0;
		for (; i + 1 < size && from[i] != 0; ++i)
			to[i] = static_cast<sv::TChar>(from[i]);
		to[i] = 0;
	}

	std::string ascii(const sv::TChar* text)
	{
		std::string result;
		for (size_t i = 0; i < 128 && text[i] != 0; ++i)
			result += static_cast<char>(text[i]);
		return result;
	}

	void copy(char* to, const char* from, size_t size)
	{
		std::snprintf(to, size, "%s", from);
	}

	bool sameId(const char* a, const vst::TUID b)
	{
		return std::memcmp(a, b, sizeof(vst::TUID)) == 0;
	}

	// VST3's rule for the steps of a parameter with the step count 2: each step covers a third of the range.
	int programIndex(double normalized)
	{
		return std::min(2, static_cast<int>(std::floor(std::clamp(normalized, 0.0, 1.0) * 3.0)));
	}

	uint32_t latencyOf(double normalized)
	{
		return static_cast<uint32_t>(std::lround(std::clamp(normalized, 0.0, 1.0) * g_maxLatency));
	}

	// The controller's message to the component with its component handler: the bytes of this struct, which only
	// mean something in the same process.
	struct HandlerMessage
	{
		sv::IComponentHandler* handler = nullptr;
	};

	// The component state: the magic number and the normalized values of Gain to Program and of the low-latency mode.
	struct ComponentState
	{
		std::array<double, Program + 1> values{0.5, 0.0, 0.0, 0.064, 0.0};
		double lowLatency = 0.0;

		bool write(vst::IBStream* stream)
		{
			int32_t magic = g_componentMagic;
			return stream->write(&magic, sizeof(magic)) == kResultOk &&
				stream->write(values.data(), static_cast<vst::int32>(sizeof(values))) == kResultOk &&
				stream->write(&lowLatency, sizeof(lowLatency)) == kResultOk;
		}

		bool read(vst::IBStream* stream)
		{
			int32_t magic = 0;
			vst::int32 count = 0;
			if (stream == nullptr || stream->read(&magic, sizeof(magic), &count) != kResultOk ||
				count != sizeof(magic) || magic != g_componentMagic)
				return false;
			std::array<double, Program + 1> read{};
			if (stream->read(read.data(), static_cast<vst::int32>(sizeof(read)), &count) != kResultOk ||
				count != static_cast<vst::int32>(sizeof(read)))
				return false;
			double low = 0.0;
			if (stream->read(&low, sizeof(low), &count) != kResultOk || count != sizeof(low))
				return false;
			values = read;
			lowLatency = low;
			return true;
		}
	};

	// ---- The component: buses, processing, state ----

	class Component final : public vst::U::Implements<vst::U::Directly<sv::IComponent, sv::IAudioProcessor,
														  sv::IConnectionPoint, sv::IProcessContextRequirements>,
								vst::U::Indirectly<vst::IPluginBase>>
	{
	public:
		explicit Component(bool midi2, bool stateless = false) : m_midi2(midi2), m_stateless(stateless) {}

		// IPluginBase
		tresult PLUGIN_API initialize(vst::FUnknown* context) override
		{
			m_host = vst::U::cast<sv::IHostApplication>(context);
			return kResultOk;
		}
		tresult PLUGIN_API terminate() override
		{
			m_host = nullptr;
			return kResultOk;
		}

		// IComponent
		tresult PLUGIN_API getControllerClassId(vst::TUID classId) override
		{
			std::memcpy(classId, m_midi2 ? g_midi2ControllerId : g_controllerId, sizeof(vst::TUID));
			return kResultOk;
		}
		tresult PLUGIN_API setIoMode(sv::IoMode /*mode*/) override { return kResultOk; }

		vst::int32 PLUGIN_API getBusCount(sv::MediaType type, sv::BusDirection direction) override
		{
			if (type == sv::kAudio)
				return direction == sv::kInput ? 2 : 1;
			return 1;
		}

		tresult PLUGIN_API getBusInfo(
			sv::MediaType type, sv::BusDirection direction, vst::int32 index, sv::BusInfo& info) override
		{
			if (index < 0 || index >= getBusCount(type, direction))
				return vst::kInvalidArgument;
			info.mediaType = type;
			info.direction = direction;
			info.busType = index == 0 ? sv::kMain : sv::kAux;
			info.flags = index == 0 ? sv::BusInfo::kDefaultActive : 0;
			if (type == sv::kAudio)
			{
				const sv::SpeakerArrangement arrangement =
					direction == sv::kInput ? m_inputs[static_cast<size_t>(index)] : m_output;
				info.channelCount = sv::SpeakerArr::getChannelCount(arrangement);
				const char* name = "Output";
				if (direction == sv::kInput)
					name = index == 0 ? "Input" : "Sidechain";
				copy(info.name, name);
			}
			else
			{
				info.channelCount = 16;
				copy(info.name, direction == sv::kInput ? "MIDI In" : "MIDI Out");
			}
			return kResultOk;
		}

		tresult PLUGIN_API getRoutingInfo(sv::RoutingInfo& /*in*/, sv::RoutingInfo& /*out*/) override
		{
			return vst::kNotImplemented;
		}

		tresult PLUGIN_API activateBus(
			sv::MediaType type, sv::BusDirection direction, vst::int32 index, vst::TBool state) override
		{
			if (type == sv::kAudio && direction == sv::kInput && index == 1)
				m_sidechain = state != 0;
			return kResultOk;
		}

		tresult PLUGIN_API setActive(vst::TBool state) override
		{
			if (state != 0)
			{
				m_latency = getLatencySamples();
				for (std::vector<float>& line : m_delay)
					line.assign(g_maxLatency + 1, 0.0f);
				m_position = 0;
			}
			else
			{
				// The layout the Layout parameter asked for, now that the component is in the setup state again.
				const sv::SpeakerArrangement main = m_wantMono ? sv::SpeakerArr::kMono : sv::SpeakerArr::kStereo;
				m_inputs[0] = main;
				m_output = main;
			}
			return kResultOk;
		}

		tresult PLUGIN_API setState(vst::IBStream* state) override
		{
			if (m_stateless)
				return vst::kNotImplemented;
			return m_state.read(state) ? kResultOk : kResultFalse;
		}
		tresult PLUGIN_API getState(vst::IBStream* state) override
		{
			if (m_stateless)
				return vst::kNotImplemented;
			return m_state.write(state) ? kResultOk : kResultFalse;
		}

		// IAudioProcessor
		tresult PLUGIN_API setBusArrangements(sv::SpeakerArrangement* inputs, vst::int32 numIns,
			sv::SpeakerArrangement* outputs, vst::int32 numOuts) override
		{
			// Mono or stereo, the same on the main input and output; the side-chain takes either.
			if (numIns != 2 || numOuts != 1 || inputs[0] != outputs[0])
				return kResultFalse;
			for (vst::int32 i = 0; i < numIns; ++i)
			{
				if (inputs[i] != sv::SpeakerArr::kMono && inputs[i] != sv::SpeakerArr::kStereo)
					return kResultFalse;
			}
			m_inputs = {inputs[0], inputs[1]};
			m_output = outputs[0];
			return kResultTrue;
		}

		tresult PLUGIN_API getBusArrangement(
			sv::BusDirection direction, vst::int32 index, sv::SpeakerArrangement& arrangement) override
		{
			if (direction == sv::kInput && index >= 0 && index < 2)
				arrangement = m_inputs[static_cast<size_t>(index)];
			else if (direction == sv::kOutput && index == 0)
				arrangement = m_output;
			else
				return vst::kInvalidArgument;
			return kResultOk;
		}

		// The MIDI 2 class says that it takes 64-bit samples too, which the host only reports.
		tresult PLUGIN_API canProcessSampleSize(vst::int32 size) override
		{
			return size == sv::kSample32 || (m_midi2 && size == sv::kSample64) ? kResultTrue : kResultFalse;
		}

		vst::uint32 PLUGIN_API getLatencySamples() override
		{
			return m_state.lowLatency >= 0.5 ? 0 : latencyOf(m_state.values[Latency]);
		}
		tresult PLUGIN_API setupProcessing(sv::ProcessSetup& setup) override
		{
			m_setupMode = setup.processMode;
			return kResultOk;
		}
		tresult PLUGIN_API setProcessing(vst::TBool /*state*/) override { return kResultOk; }
		vst::uint32 PLUGIN_API getTailSamples() override { return g_tail; }

		// IProcessContextRequirements: tempo, transport state and the musical position; not the rest.
		vst::uint32 PLUGIN_API getProcessContextRequirements() override
		{
			return sv::IProcessContextRequirements::kNeedTempo | sv::IProcessContextRequirements::kNeedTransportState |
				sv::IProcessContextRequirements::kNeedProjectTimeMusic;
		}

		tresult PLUGIN_API process(sv::ProcessData& data) override
		{
			collectChanges(data);
			handleEvents(data);
			if (data.processContext != nullptr)
			{
				const sv::ProcessContext& context = *data.processContext;
				if ((context.state & sv::ProcessContext::kTempoValid) != 0)
					output(data, Tempo, 0, context.tempo / 1000.0);
				output(data, ContextState, 0, static_cast<double>(context.state) / g_contextStateScale);
				output(data, ContextMusic, 0, context.projectTimeMusic);
				output(data, ContextBar, 0, context.barPositionMusic);
				output(data, ContextContinuous, 0, static_cast<double>(context.continousTimeSamples) / 1048576.0);
				output(data, ContextTimeSig, 0, static_cast<double>(context.timeSigNumerator) / 16.0);
			}
			output(data, ProcessMode, 0, data.processMode == m_setupMode ? (m_setupMode + 1) / 4.0 : 0.0);
			if (data.numSamples > 0 && data.numOutputs > 0)
				render(data);
			else
				applyChanges(std::numeric_limits<vst::int32>::max());
			if (m_programChanged)
			{
				// What the program set, or changes after it in the same call.
				const vst::int32 offset = m_changes[m_changeCount - 1].offset;
				output(data, Gain, offset, m_state.values[Gain]);
				output(data, Mode, offset, m_state.values[Mode]);
				m_programChanged = false;
			}
			return kResultOk;
		}

		// IConnectionPoint: the component greets the controller, through a message the host allocates.
		tresult PLUGIN_API connect(sv::IConnectionPoint* other) override
		{
			if (other == nullptr || m_host == nullptr)
				return kResultFalse;
			// createInstance takes the class and the interface id; for a message both are IMessage's.
			sv::IMessage* message = nullptr;
			vst::TUID classId{};
			vst::TUID interfaceId{};
			sv::IMessage::iid.toTUID(classId);
			sv::IMessage::iid.toTUID(interfaceId);
			if (m_host->createInstance(classId, interfaceId, reinterpret_cast<void**>(&message)) != kResultOk ||
				message == nullptr)
				return kResultFalse;
			message->setMessageID("hello");
			other->notify(message);
			message->release();
			return kResultOk;
		}
		tresult PLUGIN_API disconnect(sv::IConnectionPoint* /*other*/) override { return kResultOk; }
		// The controller hands over its component handler, so the component can call it from the audio thread.
		tresult PLUGIN_API notify(sv::IMessage* message) override
		{
			const void* data = nullptr;
			vst::uint32 size = 0;
			if (message != nullptr && std::strcmp(message->getMessageID(), "handler") == 0 &&
				message->getAttributes() != nullptr &&
				message->getAttributes()->getBinary("pointer", data, size) == kResultOk && data != nullptr &&
				size == sizeof(HandlerMessage))
			{
				HandlerMessage received;
				std::memcpy(static_cast<void*>(&received), data, sizeof(HandlerMessage));
				m_handler = received.handler;
			}
			return kResultOk;
		}

	private:
		struct Change
		{
			vst::int32 offset = 0;
			sv::ParamID id = 0;
			double value = 0.0;
		};

		void collectChanges(sv::ProcessData& data)
		{
			m_changeCount = 0;
			m_nextChange = 0;
			if (data.inputParameterChanges == nullptr)
				return;
			for (vst::int32 i = 0; i < data.inputParameterChanges->getParameterCount(); ++i)
			{
				sv::IParamValueQueue* queue = data.inputParameterChanges->getParameterData(i);
				if (queue == nullptr)
					continue;
				for (vst::int32 p = 0; p < queue->getPointCount() && m_changeCount < m_changes.size(); ++p)
				{
					Change change;
					change.id = queue->getParameterId();
					if (queue->getPoint(p, change.offset, change.value) == kResultOk)
						m_changes[m_changeCount++] = change;
				}
			}
			// In order of their offsets, keeping the order of equal ones; insertion sort doesn't allocate.
			for (size_t i = 1; i < m_changeCount; ++i)
			{
				const Change change = m_changes[i];
				size_t j = i;
				for (; j > 0 && m_changes[j - 1].offset > change.offset; --j)
					m_changes[j] = m_changes[j - 1];
				m_changes[j] = change;
			}
		}

		// Applies the changes up to and including `offset`.
		void applyChanges(vst::int32 offset)
		{
			for (; m_nextChange < m_changeCount && m_changes[m_nextChange].offset <= offset; ++m_nextChange)
			{
				const Change& change = m_changes[m_nextChange];
				if (change.id <= Program)
					m_state.values[change.id] = change.value;
				if (change.id == Program)
				{
					m_state.values[Gain] = g_programGains[static_cast<size_t>(programIndex(change.value))];
					m_state.values[Mode] = 0.0; // which the controller learns from the process call only
					m_programChanged = true;
				}
				if (change.id == LowLatency)
					m_state.lowLatency = change.value;
				if (change.id == Layout)
					m_wantMono = change.value >= 0.5;
				if (change.id == AudioEdit && change.value >= 0.5 && m_handler != nullptr)
				{
					// An edit and a restart request from the audio thread, which the host must not handle here.
					m_handler->beginEdit(Gain);
					m_handler->performEdit(Gain, 0.75);
					m_handler->endEdit(Gain);
					m_handler->restartComponent(sv::kParamValuesChanged);
				}
			}
		}

		static void output(sv::ProcessData& data, sv::ParamID id, vst::int32 offset, double value)
		{
			if (data.outputParameterChanges == nullptr)
				return;
			vst::int32 index = 0;
			if (sv::IParamValueQueue* queue = data.outputParameterChanges->addParameterData(id, index))
				queue->addPoint(offset, value, index);
		}

		void handleEvents(sv::ProcessData& data)
		{
			if (data.inputEvents == nullptr)
				return;
			for (vst::int32 i = 0; i < data.inputEvents->getEventCount(); ++i)
			{
				sv::Event event{};
				if (data.inputEvents->getEvent(i, event) != kResultOk)
					continue;
				if (event.type == sv::Event::kNoteOnEvent)
					output(data, NoteCount, event.sampleOffset, static_cast<double>(++m_notes) / 128.0);
				if (event.type == sv::Event::kNoteExpressionValueEvent &&
					event.noteExpressionValue.typeId == sv::kTuningTypeID)
					output(data, LastTuning, event.sampleOffset, event.noteExpressionValue.value);
				if (event.type == sv::Event::kNoteExpressionIntValueEvent &&
					event.noteExpressionIntValue.typeId >= sv::kMidi2NoteOnAttributeStart &&
					event.noteExpressionIntValue.typeId <= sv::kMidi2NoteOnAttributeEnd)
				{
					output(data, LastAttributeType, event.sampleOffset,
						static_cast<double>(event.noteExpressionIntValue.typeId - sv::kMidi2NoteOnAttributeStart) /
							32.0);
					output(data, LastAttributeData, event.sampleOffset,
						static_cast<double>(event.noteExpressionIntValue.value & 0xFFFFU) / 65535.0);
				}
				if (event.type == sv::Event::kNoteExpressionIntValueEvent &&
					event.noteExpressionIntValue.typeId >= sv::kMidi2AssignablePerNoteControllerStart &&
					event.noteExpressionIntValue.typeId <= sv::kMidi2RegisteredPerNoteControllerEnd)
					output(data, LastAttributeData, event.sampleOffset,
						static_cast<double>(event.noteExpressionIntValue.value) / 4294967295.0);
				if (event.type == sv::Event::kNoteOnEvent && event.noteOn.pitch == g_brokenExpressionsKey)
					sendBrokenExpressions(data, event);
				// Every event comes back on the output bus, as it came in.
				if (data.outputEvents != nullptr)
				{
					event.busIndex = 0;
					data.outputEvents->addEvent(event);
				}
			}
		}

		// Expressions of a note out of their ranges or without a number, as a broken plugin might send them.
		static void sendBrokenExpressions(sv::ProcessData& data, const sv::Event& note)
		{
			if (data.outputEvents == nullptr)
				return;
			constexpr double nan = std::numeric_limits<double>::quiet_NaN();
			const std::array<std::pair<sv::NoteExpressionTypeID, double>, 6> values{
				{{sv::kVolumeTypeID, -1.0}, {sv::kTuningTypeID, 1.5}, {sv::kPanTypeID, nan},
					{sv::kPanTypeID, std::numeric_limits<double>::infinity()}, {sv::kCustomStart, 2.0},
					{sv::kCustomStart, nan}}};
			sv::Event event{};
			event.sampleOffset = note.sampleOffset;
			event.type = sv::Event::kNoteExpressionValueEvent;
			for (const auto& [type, value] : values)
			{
				event.noteExpressionValue.typeId = type;
				event.noteExpressionValue.noteId = note.noteOn.noteId;
				event.noteExpressionValue.value = value;
				data.outputEvents->addEvent(event);
			}
			event.type = sv::Event::kNoteExpressionIntValueEvent;
			event.noteExpressionIntValue.typeId = sv::kMidi2RegisteredPerNoteControllerStart + 3;
			event.noteExpressionIntValue.noteId = note.noteOn.noteId;
			event.noteExpressionIntValue.value = vst::uint64{1} << 40U; // more than the controller's 32 bits
			data.outputEvents->addEvent(event);
			event.type = sv::Event::kPolyPressureEvent;
			for (const float pressure : {3.0f, std::numeric_limits<float>::quiet_NaN()})
			{
				event.polyPressure.channel = note.noteOn.channel;
				event.polyPressure.pitch = note.noteOn.pitch;
				event.polyPressure.pressure = pressure;
				event.polyPressure.noteId = note.noteOn.noteId;
				data.outputEvents->addEvent(event);
			}
		}

		void render(sv::ProcessData& data)
		{
			const sv::AudioBusBuffers& out = data.outputs[0];
			const sv::AudioBusBuffers* in = data.numInputs > 0 ? &data.inputs[0] : nullptr;
			const sv::AudioBusBuffers* side = m_sidechain && data.numInputs > 1 ? &data.inputs[1] : nullptr;
			const size_t channels = static_cast<size_t>(std::min(out.numChannels, 2));
			for (vst::int32 i = 0; i < data.numSamples; ++i)
			{
				applyChanges(i);
				const double gain = 2.0 * m_state.values[Gain];
				const int mode = programIndex(m_state.values[Mode]);
				auto factor = static_cast<float>(mode == 1 ? -gain : gain); // Invert
				if (mode == 2)
					factor = 0.0f; // Mute
				const bool bypass = m_state.values[Bypass] >= 0.5;
				const size_t size = m_delay[0].size();
				for (size_t c = 0; c < channels; ++c)
				{
					const float x =
						in != nullptr && static_cast<size_t>(in->numChannels) > c ? in->channelBuffers32[c][i] : 0.0f;
					const float s = side != nullptr && static_cast<size_t>(side->numChannels) > c
						? side->channelBuffers32[c][i]
						: 0.0f;
					std::vector<float>& line = m_delay[c];
					line[m_position] = bypass ? x : (x * factor) + s;
					out.channelBuffers32[c][i] = line[(m_position + size - m_latency) % size];
				}
				m_position = (m_position + 1) % size;
			}
			applyChanges(std::numeric_limits<vst::int32>::max());
		}

		vst::IPtr<sv::IHostApplication> m_host;
		sv::IComponentHandler* m_handler = nullptr; // the controller's, which outlives processing
		const bool m_midi2;
		const bool m_stateless;
		vst::int32 m_setupMode = -1;
		bool m_wantMono = false;
		bool m_programChanged = false; // in this process call
		ComponentState m_state;
		std::array<sv::SpeakerArrangement, 2> m_inputs{sv::SpeakerArr::kStereo, sv::SpeakerArr::kStereo};
		sv::SpeakerArrangement m_output = sv::SpeakerArr::kStereo;
		bool m_sidechain = false;
		uint32_t m_latency = 0;
		std::array<std::vector<float>, 2> m_delay{
			std::vector<float>(g_maxLatency + 1), std::vector<float>(g_maxLatency + 1)};
		size_t m_position = 0;
		std::array<Change, 256> m_changes{};
		size_t m_changeCount = 0;
		size_t m_nextChange = 0;
		uint32_t m_notes = 0;
	};

	int g_menuTargets = 0;     // of all controllers
	int g_menuTargetsLeft = 0; // those that lived when a controller terminated: the host must have let go of them

	// The target of the controller's own entry in the host's menu: reports its tag in MenuResult.
	class OwnMenuTarget final : public vst::U::Implements<vst::U::Directly<sv::IContextMenuTarget>>
	{
	public:
		explicit OwnMenuTarget(std::string& result) : m_result(result) { ++g_menuTargets; }
		~OwnMenuTarget() override { --g_menuTargets; }
		OwnMenuTarget(const OwnMenuTarget&) = delete;
		OwnMenuTarget& operator=(const OwnMenuTarget&) = delete;

		tresult PLUGIN_API executeMenuItem(vst::int32 tag) override
		{
			m_result += ";mine=" + std::to_string(tag);
			return kResultOk;
		}

	private:
		std::string& m_result;
	};

	// ---- The editor: a view without a window that logs what its host does ----

	class View;

	// What the controller and its view share: the log outlives the view.
	struct ViewState
	{
		std::string log;
		View* view = nullptr; // while it exists
		ViewAsk ask = AskPlain;
		std::chrono::milliseconds delay{0};
		vst::IPtr<sv::IHostApplication> host;
		ViewOnWayland onWayland = WaylandPlain;
		bool fixed = false;
#ifdef __linux__
		int showing = 0;                         // WaylandNoWindow's count
		vst::IPtr<vst::IWaylandHost> connection; // WaylandEarly's
#endif
	};

	class View final
		: public vst::U::Implements<
			  vst::U::Directly<vst::IPlugView, vst::IPlugViewContentScaleSupport, vst::Linux::ITimerHandler>>
	{
	public:
		explicit View(std::shared_ptr<ViewState> state) : m_state(std::move(state))
		{
			std::this_thread::sleep_for(m_state->delay);
			m_state->view = this;
			log("view");
		}
		~View() override
		{
			m_state->view = nullptr;
			log("gone");
		}
		View(const View&) = delete;
		View& operator=(const View&) = delete;

		void askFor(vst::int32 width, vst::int32 height)
		{
			if (m_state->ask == AskAfterResizing)
			{
				m_width = width;
				m_height = height;
			}
			vst::ViewRect rect(0, 0, width, height);
			bool taken = false;
			const auto ask = [&] { taken = m_frame != nullptr && m_frame->resizeView(this, &rect) == kResultTrue; };
			if (m_state->ask == AskOnThread)
				std::thread(ask).join();
			else
				ask();
			log(taken ? "asked=1" : "asked=0");
		}

		tresult PLUGIN_API isPlatformTypeSupported(vst::FIDString type) override
		{
			return std::strcmp(type, vst::kPlatformTypeHWND) == 0 || std::strcmp(type, vst::kPlatformTypeNSView) == 0 ||
					std::strcmp(type, vst::kPlatformTypeX11EmbedWindowID) == 0 ||
#ifdef __linux__
					std::strcmp(type, vst::kPlatformTypeWaylandSurfaceID) == 0
#else
					false
#endif
				? kResultTrue
				: kResultFalse;
		}
		tresult PLUGIN_API attached(void* parent, vst::FIDString type) override
		{
			std::this_thread::sleep_for(m_state->delay);
			log("attach=" + std::string(type) + ":" + std::to_string(reinterpret_cast<uintptr_t>(parent)));
#ifdef __linux__
			m_onWayland = std::strcmp(type, vst::kPlatformTypeWaylandSurfaceID) == 0;
			if (m_onWayland && !showsOnWayland(parent != nullptr))
				return kResultTrue;
#endif
#ifdef __APPLE__
			if (std::strcmp(type, vst::kPlatformTypeNSView) == 0)
				m_cocoaView = gnubase::test::addCocoaView(parent, m_width, m_height);
#endif
			// Only a Linux host has a run loop for its editors.
			m_runLoop = vst::U::cast<vst::Linux::IRunLoop>(m_frame);
			if (m_runLoop != nullptr)
				m_runLoop->registerTimer(this, 1);
#ifdef __linux__
			if (m_onWayland)
			{
				vst::IPtr<vst::IWaylandHost> host;
				if (m_state->onWayland == WaylandNoWindow)
					host = WaylandView::hostOf(m_frame);
				else if (m_state->onWayland == WaylandEarly)
					host = m_state->connection;
				else
					host = WaylandView::hostOf(m_state->host);
				m_wayland = WaylandView::open(host, m_frame, parent, m_width, m_height, m_state->onWayland);
				if (m_wayland == nullptr)
				{
					removed();
					return kResultFalse;
				}
			}
#endif
			return kResultTrue;
		}
		tresult PLUGIN_API removed() override
		{
#ifdef __APPLE__
			gnubase::test::removeCocoaView(m_cocoaView);
#endif
#ifdef __linux__
			m_wayland = nullptr;
			if (m_onWayland && m_state->onWayland == WaylandNoWindow)
				--m_state->showing;
#endif
			if (m_runLoop != nullptr)
				m_runLoop->unregisterTimer(this);
			m_runLoop = nullptr;
			// The host must have let go of its menu's targets, which may use the view.
			log(g_menuTargets == 0 ? "removed" : "removed with menu targets");
			return kResultTrue;
		}
		tresult PLUGIN_API onWheel(float /*distance*/) override { return kResultFalse; }
		tresult PLUGIN_API onKeyDown(vst::char16 /*key*/, vst::int16 /*code*/, vst::int16 /*modifiers*/) override
		{
			return kResultFalse;
		}
		tresult PLUGIN_API onKeyUp(vst::char16 /*key*/, vst::int16 /*code*/, vst::int16 /*modifiers*/) override
		{
			return kResultFalse;
		}
		tresult PLUGIN_API getSize(vst::ViewRect* size) override
		{
			*size = vst::ViewRect(0, 0, m_width, m_height);
			return kResultTrue;
		}
		tresult PLUGIN_API onSize(vst::ViewRect* size) override
		{
			m_width = size->getWidth();
			m_height = size->getHeight();
			log("size=" + std::to_string(m_width) + "x" + std::to_string(m_height));
#ifdef __linux__
			if (m_wayland != nullptr)
				m_wayland->resize(m_width, m_height);
#endif
			if (m_state->ask == AskInOnSize && m_width != 600)
				askFor(600, 400);
			return kResultTrue;
		}
		tresult PLUGIN_API onFocus(vst::TBool /*state*/) override { return kResultTrue; }
		tresult PLUGIN_API setFrame(vst::IPlugFrame* frame) override
		{
			m_frame = frame;
			log(frame != nullptr ? "frame" : "no frame");
			return kResultTrue;
		}
		tresult PLUGIN_API canResize() override { return m_state->fixed ? kResultFalse : kResultTrue; }
		tresult PLUGIN_API checkSizeConstraint(vst::ViewRect* rect) override
		{
			rect->right = rect->left + std::max(200, rect->getWidth() / 2 * 2);
			rect->bottom = rect->top + std::max(100, rect->getHeight());
			return kResultTrue;
		}

		tresult PLUGIN_API setContentScaleFactor(ScaleFactor factor) override
		{
			askFor(static_cast<vst::int32>(400.0f * factor), static_cast<vst::int32>(300.0f * factor));
			return kResultTrue;
		}

		void PLUGIN_API onTimer() override
		{
			log("tick");
			m_runLoop->unregisterTimer(this);
		}

	private:
		void log(const std::string& what) { m_state->log += what + ";"; }

		std::shared_ptr<ViewState> m_state;
		vst::IPtr<vst::IPlugFrame> m_frame;
		vst::IPtr<vst::Linux::IRunLoop> m_runLoop;
#ifdef __APPLE__
		id m_cocoaView = nil; // in the window it is attached to
#endif
#ifdef __linux__
		// Whether the view shows something in the window it is attached to, or without one.
		bool showsOnWayland(bool window) const
		{
			if (m_state->onWayland == WaylandNoWindow)
				return !window && ++m_state->showing == 1;
			return m_state->onWayland != WaylandNothing;
		}

		std::unique_ptr<WaylandView> m_wayland;
		bool m_onWayland = false;
#endif
		vst::int32 m_width = 400;
		vst::int32 m_height = 300;
	};

	// ---- The controller: parameters, units, programs, key switches, MIDI mapping, edits ----

	class Controller final
		: public vst::U::Implements<
			  vst::U::Directly<sv::IEditController, sv::IUnitInfo, sv::IMidiMapping, sv::IMidiMapping2,
				  sv::IConnectionPoint, sv::IKeyswitchController, sv::INoteExpressionController,
				  sv::ChannelContext::IInfoListener, sv::IParameterFunctionName>,
			  vst::U::Indirectly<vst::IPluginBase>>
	{
	public:
		explicit Controller(bool midi2) : m_midi2(midi2)
		{
			for (vst::int32 i = 0; i < ParamCount; ++i)
			{
				sv::ParameterInfo info{};
				info.id = static_cast<sv::ParamID>(i);
				info.flags = sv::ParameterInfo::kCanAutomate;
				static constexpr std::array<const char*, ParamCount> titles{"Gain", "Bypass", "Mode", "Latency",
					"Program", "Note count", "Last tuning", "Tempo", "Edit trigger", "Layout", "Audio edit",
					"Process mode", "", "Bend", "Pressure", "Bank MSB", "Bank LSB", "Host supported",
					"Host unsupported", "Menu", "Menu result", "Context state", "Context music", "Context bar",
					"Context continuous", "Context time signature", "Host context requirements", "Last attribute type",
					"Last attribute data", "View log", "View resize", "Registered", "Assignable", "View asks",
					"View delay", "Low latency", "View on Wayland", "View fixed"};
				copy(info.title, titles[static_cast<size_t>(i)]);
				switch (i)
				{
				case Gain:
					info.defaultNormalizedValue = 0.5;
					info.unitId = 1;
					copy(info.units, "dB");
					break;
				case Bypass:
					info.stepCount = 1;
					info.flags |= sv::ParameterInfo::kIsBypass;
					break;
				case Mode:
					info.stepCount = 2;
					info.flags |= sv::ParameterInfo::kIsList;
					info.unitId = 1;
					break;
				case Latency:
					info.defaultNormalizedValue = 0.064;
					break;
				case Program:
					info.stepCount = 2;
					info.flags = sv::ParameterInfo::kIsProgramChange | sv::ParameterInfo::kIsList;
					info.defaultNormalizedValue = 0.7;
					break;
				case Odd:
					// An unpaired surrogate, then characters up to the last one of String128, without a terminator.
					info.title[0] = static_cast<sv::TChar>(0xd800);
					info.title[1] = 'O';
					info.title[2] = 'd';
					info.title[3] = 'd';
					for (size_t c = 4; c < std::size(info.title); ++c)
						info.title[c] = 'x';
					info.flags = sv::ParameterInfo::kIsReadOnly;
					break;
				case NoteCount:
				case LastTuning:
				case Tempo:
				case ProcessMode:
				case HostSupported:
				case HostUnsupported:
				case MenuResult:
				case ContextState:
				case ContextMusic:
				case ContextBar:
				case ContextContinuous:
				case ContextTimeSig:
				case HostContextRequirements:
				case LastAttributeType:
				case LastAttributeData:
				case ViewLog:
					info.flags = sv::ParameterInfo::kIsReadOnly;
					break;
				case Bend:
				case Pressure:
				case BankMsb:
				case BankLsb:
				case Registered:
				case Assignable: // continuous and automatable, from 0
					break;
				case ViewAsks:
					info.stepCount = AskOnThread;
					info.flags = sv::ParameterInfo::kIsHidden;
					break;
				case ViewWayland:
					info.stepCount = WaylandAnimated;
					info.flags = sv::ParameterInfo::kIsHidden;
					break;
				case ViewResize:
				case ViewDelay: // continuous
					info.flags = sv::ParameterInfo::kIsHidden;
					break;
				default: // EditTrigger, Layout, AudioEdit, Menu, LowLatency, ViewFixed
					info.stepCount = 1;
					info.flags = sv::ParameterInfo::kIsHidden;
					break;
				}
				m_values[static_cast<size_t>(i)] = info.defaultNormalizedValue;
				m_infos[static_cast<size_t>(i)] = info;
			}
			static constexpr std::array<const char*, g_contextParamCount> titles{
				"Context name", "Context name length", "Context color", "Context index", "Context calls"};
			for (uint32_t i = 0; i < g_contextParamCount; ++i)
			{
				sv::ParameterInfo info{};
				info.id = static_cast<sv::ParamID>(ContextName + i);
				info.flags = sv::ParameterInfo::kIsReadOnly;
				copy(info.title, titles[i]);
				m_contextInfos[i] = info;
			}
		}

		tresult PLUGIN_API queryInterface(const vst::TUID id, void** object) override
		{
			if (!m_midi2 && object != nullptr && vst::FUnknownPrivate::iidEqual(id, sv::IMidiMapping2::iid))
			{
				*object = nullptr;
				return vst::kNoInterface;
			}
			return Base::queryInterface(id, object);
		}

		// IPluginBase
		tresult PLUGIN_API initialize(vst::FUnknown* context) override
		{
			m_host = vst::U::cast<sv::IHostApplication>(context);
			m_view->host = m_host;
			if (const auto support = vst::U::cast<sv::IPlugInterfaceSupport>(context))
			{
				const auto supported = [&](const vst::FUID& id)
				{ return support->isPlugInterfaceSupported(id) == kResultTrue; };
				m_values[HostSupported] = supported(sv::IMidiMapping::iid) && supported(sv::IMidiMapping2::iid) &&
						supported(sv::INoteExpressionController::iid) && supported(vst::IPlugView::iid) &&
						supported(vst::IPlugViewContentScaleSupport::iid)
					? 1.0
					: 0.0;
				m_values[HostUnsupported] =
					support->isPlugInterfaceSupported(sv::IMidiLearn::iid) == kResultFalse ? 1.0 : 0.0;
				m_values[HostContextRequirements] =
					support->isPlugInterfaceSupported(sv::IProcessContextRequirements::iid) == kResultTrue ? 1.0 : 0.0;
			}
			return kResultOk;
		}
		tresult PLUGIN_API terminate() override
		{
			g_menuTargetsLeft += g_menuTargets;
			if (m_view->view != nullptr)
				std::abort(); // the host must close the editor before
			m_handler = nullptr;
			m_host = nullptr;
			m_view->host = nullptr;
#ifdef __linux__
			m_view->connection = nullptr;
#endif
			return kResultOk;
		}

		// IParameterFunctionName
		tresult PLUGIN_API getParameterIDFromFunctionName(
			sv::UnitID unit, vst::FIDString function, sv::ParamID& id) override
		{
			if (unit != sv::kRootUnitId || std::strcmp(function, sv::FunctionNameType::kLowLatencyMode) != 0)
				return kResultFalse;
			id = LowLatency;
			return kResultOk;
		}

		// IEditController
		tresult PLUGIN_API setComponentState(vst::IBStream* state) override
		{
			ComponentState component;
			if (!component.read(state))
				return kResultFalse;
			std::copy(component.values.begin(), component.values.end(), m_values.begin());
			m_values[LowLatency] = component.lowLatency;
			return kResultOk;
		}

		tresult PLUGIN_API setState(vst::IBStream* state) override
		{
			std::array<int32_t, 2> data{};
			vst::int32 count = 0;
			if (state->read(data.data(), sizeof(data), &count) != kResultOk || count != sizeof(data) ||
				data[0] != g_controllerMagic)
				return kResultFalse;
			m_edits = data[1];
			return kResultOk;
		}

		tresult PLUGIN_API getState(vst::IBStream* state) override
		{
			std::array<int32_t, 2> data{g_controllerMagic, m_edits};
			return state->write(data.data(), sizeof(data)) == kResultOk ? kResultOk : kResultFalse;
		}

		vst::int32 PLUGIN_API getParameterCount() override
		{
			return ParamCount + static_cast<vst::int32>(g_contextParamCount);
		}

		tresult PLUGIN_API getParameterInfo(vst::int32 index, sv::ParameterInfo& info) override
		{
			if (index >= ParamCount && static_cast<uint32_t>(index) < ParamCount + g_contextParamCount)
			{
				info = m_contextInfos[static_cast<size_t>(index - ParamCount)];
				return kResultOk;
			}
			if (index < 0 || index >= ParamCount)
				return vst::kInvalidArgument;
			info = m_infos[static_cast<size_t>(index)];
			return kResultOk;
		}

		tresult PLUGIN_API getParamStringByValue(sv::ParamID id, sv::ParamValue value, sv::String128 string) override
		{
			std::array<char, 128> text{};
			if (id == ContextName)
			{
				copy(text.data(), m_contextNameSet ? m_contextName.c_str() : "unset", text.size());
			}
			else if (id == ContextNameLength)
			{
				contextIntText(text.data(), text.size(), m_contextNameLength);
			}
			else if (id == ContextColor)
			{
				if (m_contextColor < 0)
					copy(text.data(), "unset", text.size());
				else
					std::snprintf(text.data(), text.size(), "%08X", static_cast<uint32_t>(m_contextColor));
			}
			else if (id == ContextIndex)
			{
				contextIntText(text.data(), text.size(), m_contextIndex);
			}
			else if (id == ContextCalls)
			{
				std::snprintf(text.data(), text.size(), "%d", m_contextCalls);
			}
			else if (id == Gain)
			{
				std::snprintf(text.data(), text.size(), "%.2f", 2.0 * value);
			}
			else if (id == Mode)
			{
				copy(text.data(), g_modeNames[static_cast<size_t>(programIndex(value))], text.size());
			}
			else if (id == Program)
			{
				copy(text.data(), g_programNames[static_cast<size_t>(programIndex(value))], text.size());
			}
			else if (id == EditTrigger)
			{
				copy(text.data(), m_connected ? "Connected" : "Unconnected", text.size());
			}
			else if (id == MenuResult)
			{
				const std::string none = g_menuTargetsLeft == 0 ? "none" : "targets left at terminate";
				copy(text.data(), m_menuResult.empty() ? none.c_str() : m_menuResult.c_str(), text.size());
			}
			else if (id == ViewLog)
			{
				copy(text.data(), m_view->log.c_str(), text.size());
			}
			else if (id < ParamCount)
			{
				std::snprintf(text.data(), text.size(), "%.3f", value);
			}
			else
			{
				return vst::kInvalidArgument;
			}
			copy(string, text.data());
			return kResultOk;
		}

		tresult PLUGIN_API getParamValueByString(sv::ParamID id, sv::TChar* string, sv::ParamValue& value) override
		{
			const std::string text = ascii(string);
			if (id == Mode || id == Program)
			{
				const std::array<const char*, 3>& names = id == Mode ? g_modeNames : g_programNames;
				for (size_t i = 0; i < names.size(); ++i)
				{
					if (text == names[i])
					{
						value = static_cast<double>(i) / 2.0;
						return kResultOk;
					}
				}
				return kResultFalse;
			}
			char* end = nullptr;
			const double number = std::strtod(text.c_str(), &end);
			if (end == text.c_str() || id >= ParamCount)
				return kResultFalse;
			value = id == Gain ? number / 2.0 : number;
			return kResultOk;
		}

		sv::ParamValue PLUGIN_API normalizedParamToPlain(sv::ParamID /*id*/, sv::ParamValue value) override
		{
			return value;
		}
		sv::ParamValue PLUGIN_API plainParamToNormalized(sv::ParamID /*id*/, sv::ParamValue value) override
		{
			return value;
		}

		sv::ParamValue PLUGIN_API getParamNormalized(sv::ParamID id) override
		{
			return id < ParamCount ? m_values[id] : 0.0;
		}

		tresult PLUGIN_API setParamNormalized(sv::ParamID id, sv::ParamValue value) override
		{
			if (id >= ParamCount)
				return vst::kInvalidArgument;
			const double old = m_values[id];
			m_values[id] = value;
			if (m_handler == nullptr)
				return kResultOk;
			if (id == Latency && value != old)
				m_handler->restartComponent(sv::kLatencyChanged);
			if (id == Program)
			{
				m_values[Gain] = g_programGains[static_cast<size_t>(programIndex(value))];
				m_handler->restartComponent(sv::kParamValuesChanged);
			}
			if (id == EditTrigger && value >= 0.5)
			{
				// As if the user dragged Gain in the editor.
				++m_edits;
				m_values[EditTrigger] = 0.0;
				m_handler->beginEdit(Gain);
				m_values[Gain] = 0.25;
				m_handler->performEdit(Gain, 0.25);
				m_handler->endEdit(Gain);
				if (const auto handler2 = vst::U::cast<sv::IComponentHandler2>(m_handler))
					handler2->setDirty(1);
			}
			if (id == Menu && value >= 0.5)
			{
				// As if the user right-clicked Gain in the editor.
				m_values[Menu] = 0.0;
				m_menuResult.clear();
				const auto handler3 = vst::U::cast<sv::IComponentHandler3>(m_handler);
				if (handler3 == nullptr)
				{
					m_menuResult = "no handler";
				}
				else
				{
					const sv::ParamID menuParam = Gain;
					const vst::IPtr<sv::IContextMenu> menu =
						vst::IPtr<sv::IContextMenu>::adopt(handler3->createContextMenu(nullptr, &menuParam));
					if (menu == nullptr)
					{
						m_menuResult = "no menu";
					}
					else
					{
						bool executed = false;
						tresult execResult = kResultFalse;
						for (vst::int32 i = 0; i < menu->getItemCount(); ++i)
						{
							sv::IContextMenuItem item{};
							sv::IContextMenuTarget* target = nullptr;
							if (menu->getItem(i, item, &target) != kResultOk)
							{
								m_menuResult += "?;";
								break;
							}
							if (!m_menuResult.empty())
								m_menuResult += ';';
							m_menuResult += ascii(item.name);
							m_menuResult += ':';
							m_menuResult += std::to_string(item.tag);
							m_menuResult += ':';
							char kind = 'e';
							if (item.flags == sv::IContextMenuItem::kIsGroupStart)
								kind = 'g';
							else if (item.flags == sv::IContextMenuItem::kIsGroupEnd)
								kind = 'h';
							else if ((item.flags & sv::IContextMenuItem::kIsSeparator) != 0)
								kind = 's';
							else if ((item.flags & sv::IContextMenuItem::kIsChecked) != 0)
								kind = 'c';
							else if ((item.flags & sv::IContextMenuItem::kIsDisabled) != 0)
								kind = 'd';
							m_menuResult += kind;
							if (target != nullptr)
							{
								m_menuResult += 't';
								if (!executed)
								{
									execResult = target->executeMenuItem(item.tag);
									executed = true;
								}
								target->release();
							}
						}
						const tresult popupResult = menu->popup(12, 34);
						m_menuResult += ";exec=";
						m_menuResult += std::to_string(execResult == kResultOk ? 1 : 0);
						m_menuResult += ";popup=";
						m_menuResult += std::to_string(popupResult == kResultOk ? 1 : 0);
						// The SDK's way: an entry of its own, the popup, and no reference kept to the target or the
						// menu.
						sv::IContextMenuItem own{};
						copy(own.name, "Mine");
						own.tag = 9;
						const auto target = vst::IPtr<sv::IContextMenuTarget>::adopt(new OwnMenuTarget(m_menuResult));
						const bool shown = menu->addItem(own, target) == kResultOk && menu->popup(56, 78) == kResultOk;
						m_menuResult += shown ? ";own=1" : ";own=0";
					}
				}
			}
			if (id == ViewResize && value >= 0.5)
			{
				m_values[ViewResize] = 0.0;
				if (m_view->view != nullptr)
					m_view->view->askFor(
						static_cast<vst::int32>(500.0 * value), static_cast<vst::int32>(350.0 * value));
			}
			if (id == ViewAsks)
				m_view->ask = static_cast<ViewAsk>(std::lround(value * AskOnThread));
			if (id == ViewDelay)
				m_view->delay = std::chrono::milliseconds(std::lround(value * 1000.0));
			if (id == ViewWayland)
			{
				m_view->onWayland = static_cast<ViewOnWayland>(std::lround(value * WaylandAnimated));
#ifdef __linux__
				if (m_view->onWayland == WaylandEarly)
					m_view->connection = WaylandView::connect(m_host);
#endif
			}
			if (id == ViewFixed)
				m_view->fixed = value >= 0.5;
			if (id == Layout && value != old)
				m_handler->restartComponent(sv::kIoChanged);
			return kResultOk;
		}

		tresult PLUGIN_API setComponentHandler(sv::IComponentHandler* handler) override
		{
			m_handler = handler;
			// The component gets it too, through a message, for its edits on the audio thread.
			if (m_peer != nullptr && m_host != nullptr)
			{
				sv::IMessage* message = nullptr;
				vst::TUID classId{};
				vst::TUID interfaceId{};
				sv::IMessage::iid.toTUID(classId);
				sv::IMessage::iid.toTUID(interfaceId);
				if (m_host->createInstance(classId, interfaceId, reinterpret_cast<void**>(&message)) == kResultOk &&
					message != nullptr)
				{
					message->setMessageID("handler");
					if (message->getAttributes() != nullptr)
					{
						const HandlerMessage sent{handler};
						message->getAttributes()->setBinary("pointer", static_cast<const void*>(&sent),
							static_cast<vst::uint32>(sizeof(HandlerMessage)));
					}
					m_peer->notify(message);
					message->release();
				}
			}
			return kResultOk;
		}

		vst::IPlugView* PLUGIN_API createView(vst::FIDString name) override
		{
			return std::strcmp(name, sv::ViewType::kEditor) == 0 ? new View(m_view) : nullptr;
		}

		// IUnitInfo: the root unit with the program list, and the unit "Amp".
		vst::int32 PLUGIN_API getUnitCount() override { return 2; }

		tresult PLUGIN_API getUnitInfo(vst::int32 index, sv::UnitInfo& info) override
		{
			if (index == 0)
			{
				info.id = sv::kRootUnitId;
				info.parentUnitId = sv::kNoParentUnitId;
				info.programListId = 1;
				copy(info.name, "Root");
			}
			else if (index == 1)
			{
				info.id = 1;
				info.parentUnitId = sv::kRootUnitId;
				info.programListId = sv::kNoProgramListId;
				copy(info.name, "Amp");
			}
			else
			{
				return vst::kInvalidArgument;
			}
			return kResultOk;
		}

		vst::int32 PLUGIN_API getProgramListCount() override { return 1; }

		tresult PLUGIN_API getProgramListInfo(vst::int32 index, sv::ProgramListInfo& info) override
		{
			if (index != 0)
				return vst::kInvalidArgument;
			info.id = 1;
			info.programCount = static_cast<vst::int32>(g_programNames.size());
			copy(info.name, "Factory");
			return kResultOk;
		}

		tresult PLUGIN_API getProgramName(sv::ProgramListID list, vst::int32 index, sv::String128 name) override
		{
			if (list != 1 || index < 0 || index >= static_cast<vst::int32>(g_programNames.size()))
				return vst::kInvalidArgument;
			copy(name, g_programNames[static_cast<size_t>(index)]);
			return kResultOk;
		}

		tresult PLUGIN_API getProgramInfo(sv::ProgramListID /*list*/, vst::int32 /*index*/, sv::CString /*attribute*/,
			sv::String128 /*value*/) override
		{
			return vst::kNotImplemented;
		}

		tresult PLUGIN_API hasProgramPitchNames(sv::ProgramListID list, vst::int32 /*index*/) override
		{
			return list == 1 ? kResultTrue : kResultFalse;
		}

		tresult PLUGIN_API getProgramPitchName(
			sv::ProgramListID list, vst::int32 /*index*/, vst::int16 pitch, sv::String128 name) override
		{
			if (list != 1 || (pitch != 36 && pitch != 38))
				return kResultFalse;
			copy(name, pitch == 36 ? "Kick" : "Snare");
			return kResultTrue;
		}

		sv::UnitID PLUGIN_API getSelectedUnit() override { return sv::kRootUnitId; }
		tresult PLUGIN_API selectUnit(sv::UnitID /*id*/) override { return kResultOk; }
		tresult PLUGIN_API getUnitByBus(sv::MediaType /*type*/, sv::BusDirection /*direction*/, vst::int32 /*bus*/,
			vst::int32 /*channel*/, sv::UnitID& /*unit*/) override
		{
			return kResultFalse;
		}
		tresult PLUGIN_API setUnitProgramData(
			vst::int32 /*list*/, vst::int32 /*index*/, vst::IBStream* /*data*/) override
		{
			return vst::kNotImplemented;
		}

		// IMidiMapping, on every channel of the event input: CC 7 controls Gain, pitch bend Bend, channel pressure
		// Pressure, and the bank selects CC 0 and CC 32 BankMsb and BankLsb.
		tresult PLUGIN_API getMidiControllerAssignment(
			vst::int32 bus, vst::int16 /*channel*/, sv::CtrlNumber control, sv::ParamID& id) override
		{
			if (bus != 0)
				return kResultFalse;
			if (control == g_gainController)
				id = Gain;
			else if (control == sv::kPitchBend)
				id = Bend;
			else if (control == sv::kAfterTouch)
				id = Pressure;
			else if (control == g_bankSelect)
				id = BankMsb;
			else if (control == g_bankSelectLsb)
				id = BankLsb;
			else
				return kResultFalse;
			return kResultTrue;
		}

		// IMidiMapping2, on the first channel only: CC 11 controls Gain, the registered controller 0/5 Registered and
		// the assignable one 3/9 Assignable. Each list also has an entry for a bus the plugin doesn't have.
		vst::uint32 PLUGIN_API getNumMidi1ControllerAssignments(sv::BusDirections direction) override
		{
			return direction == sv::kInput ? 2 : 0;
		}
		tresult PLUGIN_API getMidi1ControllerAssignments(
			sv::BusDirections direction, const sv::Midi1ControllerParamIDAssignmentList& list) override
		{
			if (direction != sv::kInput || list.count != 2)
				return kResultFalse;
			list.map[0] = {Bypass, 7, 0, g_midi2GainController};
			list.map[1] = {Gain, 0, 0, g_midi2GainController};
			return kResultTrue;
		}
		vst::uint32 PLUGIN_API getNumMidi2ControllerAssignments(sv::BusDirections direction) override
		{
			return direction == sv::kInput ? 3 : 0;
		}
		tresult PLUGIN_API getMidi2ControllerAssignments(
			sv::BusDirections direction, const sv::Midi2ControllerParamIDAssignmentList& list) override
		{
			if (direction != sv::kInput || list.count != 3)
				return kResultFalse;
			list.map[0] = {Registered, 0, 0, sv::Midi2Controller::create(true, 0, 5)};
			list.map[1] = {Bypass, 7, 0, sv::Midi2Controller::create(true, 0, 5)};
			list.map[2] = {Assignable, 0, 0, sv::Midi2Controller::create(false, 3, 9)};
			return kResultTrue;
		}

		// IKeyswitchController, on every channel of the event input: Sustain (key 24), Staccato (25) and Pizzicato
		// (26), as many of them as the program's number, from Init's 1 to Quiet's 3, and after them Unplayable at key
		// 128, outside MIDI's keys, with every program.
		vst::int32 PLUGIN_API getKeyswitchCount(vst::int32 bus, vst::int16 /*channel*/) override
		{
			return bus == 0 ? programIndex(m_values[Program]) + 2 : 0;
		}

		tresult PLUGIN_API getKeyswitchInfo(
			vst::int32 bus, vst::int16 channel, vst::int32 index, sv::KeyswitchInfo& info) override
		{
			static constexpr std::array<const char*, 3> names{"Sustain", "Staccato", "Pizzicato"};
			const vst::int32 count = getKeyswitchCount(bus, channel);
			if (index < 0 || index >= count)
				return kResultFalse;
			const bool unplayable = index == count - 1;
			const char* name = unplayable ? "Unplayable" : names[static_cast<size_t>(index)];
			info = {};
			info.typeId = sv::kNoteOnKeyswitchTypeID;
			copy(info.title, name);
			copy(info.shortTitle, name);
			info.keyswitchMin = unplayable ? 128 : 24 + index;
			info.keyswitchMax = info.keyswitchMin;
			info.keyRemapped = -1;
			return kResultOk;
		}

		// INoteExpressionController, on the event input's first channel: the predefined Tuning over 24 semitones each
		// way, a text type, two types of its own, Growl with a range and steps, and one that leaves its range out, and
		// a MIDI 2.0 note-on and a note-off attribute.
		vst::int32 PLUGIN_API getNoteExpressionCount(vst::int32 bus, vst::int16 channel) override
		{
			return bus == 0 && channel == 0 ? 6 : 0;
		}

		tresult PLUGIN_API getNoteExpressionInfo(
			vst::int32 bus, vst::int16 channel, vst::int32 index, sv::NoteExpressionTypeInfo& info) override
		{
			using Info = sv::NoteExpressionTypeInfo;
			if (index < 0 || index >= getNoteExpressionCount(bus, channel))
				return kResultFalse;
			info = {};
			info.unitId = -1;
			switch (index)
			{
			case 0:
				info.typeId = sv::kTuningTypeID;
				copy(info.title, "Tuning");
				copy(info.shortTitle, "Tun");
				copy(info.units, "st");
				info.valueDesc = {0.5, 0.4, 0.6, 0};
				info.flags = Info::kIsBipolar;
				break;
			case 1:
				info.typeId = sv::kTextTypeID;
				copy(info.title, "Lyrics");
				info.valueDesc = {0.0, 0.0, 1.0, 0};
				break;
			case 2:
				info.typeId = sv::kCustomStart;
				copy(info.title, "Growl");
				copy(info.units, "%");
				info.valueDesc = {0.5, 0.25, 0.75, 4};
				info.flags = Info::kIsOneShot | Info::kIsAbsolute;
				break;
			case 3:
				info.typeId = sv::kCustomStart + 1;
				copy(info.title, "Rangeless");
				info.valueDesc = {3.0, 0.0, 0.0, 0};
				break;
			case 4:
				info.typeId = sv::kMidi2NoteOnAttributeStart;
				copy(info.title, "Attack");
				info.valueDesc = {0.0, 0.0, 1.0, 0};
				break;
			default:
				info.typeId = sv::kMidi2NoteOffAttributeEnd;
				copy(info.title, "Release");
				info.valueDesc = {0.0, 0.0, 1.0, 0};
				break;
			}
			return kResultOk;
		}

		tresult PLUGIN_API getNoteExpressionStringByValue(vst::int32 /*bus*/, vst::int16 /*channel*/,
			sv::NoteExpressionTypeID /*id*/, sv::NoteExpressionValue /*value*/, sv::String128 /*text*/) override
		{
			return vst::kNotImplemented;
		}

		tresult PLUGIN_API getNoteExpressionValueByString(vst::int32 /*bus*/, vst::int16 /*channel*/,
			sv::NoteExpressionTypeID /*id*/, const sv::TChar* /*text*/, sv::NoteExpressionValue& /*value*/) override
		{
			return vst::kNotImplemented;
		}

		// IConnectionPoint
		tresult PLUGIN_API connect(sv::IConnectionPoint* other) override
		{
			m_peer = other;
			return kResultOk;
		}
		tresult PLUGIN_API disconnect(sv::IConnectionPoint* /*other*/) override
		{
			m_peer = nullptr;
			return kResultOk;
		}
		tresult PLUGIN_API notify(sv::IMessage* message) override
		{
			if (message != nullptr && std::strcmp(message->getMessageID(), "hello") == 0)
				m_connected = true;
			return kResultOk;
		}

		// IInfoListener: what the host tells about the channel this plugin sits in.
		tresult PLUGIN_API setChannelContextInfos(sv::IAttributeList* list) override
		{
			++m_contextCalls;
			m_contextName.clear();
			m_contextNameSet = false;
			m_contextNameLength = -1;
			m_contextColor = -1;
			m_contextIndex = -1;
			if (list == nullptr)
				return kResultOk;
			sv::String128 name{};
			m_contextNameSet = list->getString(sv::ChannelContext::kChannelNameKey, name,
								   static_cast<vst::uint32>(sizeof(name))) == kResultTrue;
			if (m_contextNameSet)
				m_contextName = ascii(name);
			list->getInt(sv::ChannelContext::kChannelNameLengthKey, m_contextNameLength);
			list->getInt(sv::ChannelContext::kChannelColorKey, m_contextColor);
			list->getInt(sv::ChannelContext::kChannelIndexKey, m_contextIndex);
			return kResultOk;
		}

	private:
		static void contextIntText(char* text, size_t size, vst::int64 value)
		{
			if (value < 0)
				copy(text, "unset", size);
			else
				std::snprintf(text, size, "%lld", static_cast<long long>(value));
		}

		const bool m_midi2; // has IMidiMapping2
		std::array<sv::ParameterInfo, ParamCount> m_infos{};
		std::array<double, ParamCount> m_values{};
		std::array<sv::ParameterInfo, g_contextParamCount> m_contextInfos{};
		vst::IPtr<sv::IComponentHandler> m_handler;
		vst::IPtr<sv::IHostApplication> m_host;
		sv::IConnectionPoint* m_peer = nullptr; // the component, while connected
		bool m_connected = false;
		int32_t m_edits = 0;
		std::string m_menuResult;
		std::shared_ptr<ViewState> m_view = std::make_shared<ViewState>();
		std::string m_contextName;
		bool m_contextNameSet = false;
		vst::int64 m_contextNameLength = -1;
		vst::int64 m_contextColor = -1;
		vst::int64 m_contextIndex = -1;
		int32_t m_contextCalls = 0;
	};

	// ---- The factory ----

	class Factory final : public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::IPluginFactory2>,
							  vst::U::Indirectly<vst::IPluginFactory>>
	{
	public:
		tresult PLUGIN_API getFactoryInfo(vst::PFactoryInfo* info) override
		{
			copy(info->vendor, "GNUbase", sizeof(info->vendor));
			copy(info->url, "https://github.com/GNUbase/GNUbase", sizeof(info->url));
			copy(info->email, "", sizeof(info->email));
			info->flags = vst::PFactoryInfo::kNoFlags;
			return kResultOk;
		}

		vst::int32 PLUGIN_API countClasses() override { return 5; }

		tresult PLUGIN_API getClassInfo(vst::int32 index, vst::PClassInfo* info) override
		{
			vst::PClassInfo2 full{};
			if (getClassInfo2(index, &full) != kResultOk)
				return vst::kInvalidArgument;
			std::memcpy(info->cid, full.cid, sizeof(vst::TUID));
			info->cardinality = full.cardinality;
			copy(info->category, full.category, sizeof(info->category));
			copy(info->name, full.name, sizeof(info->name));
			return kResultOk;
		}

		tresult PLUGIN_API getClassInfo2(vst::int32 index, vst::PClassInfo2* info) override
		{
			if (index < 0 || index >= countClasses())
				return vst::kInvalidArgument;
			const bool component = index % 2 == 0;
			if (index < 2)
				std::memcpy(info->cid, component ? g_componentId : g_controllerId, sizeof(vst::TUID));
			else if (index == 4)
				std::memcpy(info->cid, g_statelessComponentId, sizeof(vst::TUID));
			else
				std::memcpy(info->cid, component ? g_midi2ComponentId : g_midi2ControllerId, sizeof(vst::TUID));
			info->cardinality = vst::PClassInfo::kManyInstances;
			copy(info->category, component ? kVstAudioEffectClass : kVstComponentControllerClass,
				sizeof(info->category));
			static constexpr std::array<const char*, 5> names{"Adapter Test", "Adapter Test Controller",
				"Adapter Test MIDI 2", "Adapter Test MIDI 2 Controller", "Adapter Test No State"};
			copy(info->name, names[static_cast<size_t>(index)], sizeof(info->name));
			info->classFlags = 0;
			copy(info->subCategories, "Fx|Tools", sizeof(info->subCategories));
			copy(info->vendor, "GNUbase", sizeof(info->vendor));
			copy(info->version, "1.0.0", sizeof(info->version));
			copy(info->sdkVersion, kVstVersionString, sizeof(info->sdkVersion));
			return kResultOk;
		}

		tresult PLUGIN_API createInstance(vst::FIDString classId, vst::FIDString interfaceId, void** object) override
		{
			*object = nullptr;
			vst::FUnknown* instance = nullptr;
			if (sameId(classId, g_componentId))
				instance = static_cast<sv::IComponent*>(new Component(false));
			else if (sameId(classId, g_controllerId))
				instance = static_cast<sv::IEditController*>(new Controller(false));
			else if (sameId(classId, g_midi2ComponentId))
				instance = static_cast<sv::IComponent*>(new Component(true));
			else if (sameId(classId, g_statelessComponentId))
				instance = static_cast<sv::IComponent*>(new Component(false, true));
			else if (sameId(classId, g_midi2ControllerId))
				instance = static_cast<sv::IEditController*>(new Controller(true));
			else
				return vst::kNoInterface;
			vst::TUID wanted{};
			std::memcpy(wanted, interfaceId, sizeof(vst::TUID));
			const tresult result = instance->queryInterface(wanted, object);
			instance->release();
			return result;
		}
	};
}

// The module's entry points. Windows needs only GetPluginFactory; Linux and macOS also call an entry and an exit
// function when they load and unload the module. Marked for export with the plain attribute, as the shared test
// plugins do (tests/plugins/vst3/wrapper.cpp).
#ifdef _WIN32
#define GNUBASE_PLUGIN_EXPORT __declspec(dllexport)
#else
#define GNUBASE_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

extern "C"
{
	// NOLINTNEXTLINE(readability-identifier-naming): VST3's name for the entry point
	GNUBASE_PLUGIN_EXPORT vst::IPluginFactory* PLUGIN_API GetPluginFactory()
	{
		static Factory factory;
		return &factory;
	}

#ifdef __APPLE__
	GNUBASE_PLUGIN_EXPORT bool bundleEntry(void* /*bundle*/)
	{
		return true;
	}
	GNUBASE_PLUGIN_EXPORT bool bundleExit()
	{
		return true;
	}
#elif !defined(_WIN32)
	// NOLINTNEXTLINE(readability-identifier-naming): VST3's name for the entry point
	GNUBASE_PLUGIN_EXPORT bool ModuleEntry(void* /*library*/)
	{
		return true;
	}
	// NOLINTNEXTLINE(readability-identifier-naming): VST3's name for the exit point
	GNUBASE_PLUGIN_EXPORT bool ModuleExit()
	{
		return true;
	}
#endif
}
