// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/rt/spscqueue.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "pluginhost/au/aueditor.h"
#include "pluginhost/noteconverter.h"

#include <AudioToolbox/AudioToolbox.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct MIDIPacketList;

namespace gnubase::pluginhost::au
{
	// One version 2 Audio Unit as a GNUbase plugin (docs/features/au-adapter.md):
	// - Its input and output elements are audio ports.
	// - Its global parameters are the parameters, with the unit's own ids. Changes split the block into sub-blocks of
	//   at least plugin::g_minParameterSubBlock frames.
	// - Notes go in as MIDI 1.0, and what the unit's MIDI output callback gives comes back as MIDI.
	// - The state is the unit's ClassInfo property list as XML, which is what an .aupreset file has.
	// - The unit's bypass property is a parameter too.
	// What the unit changes itself, e.g. in its view, arrives through an event listener on the main run loop.
	class AuPlugin final : public plugin::Plugin,
						   public plugin::AudioPorts,
						   public plugin::ConfigurableAudioPorts,
						   public plugin::NotePorts,
						   public plugin::Params,
						   public plugin::State,
						   public plugin::Presets,
						   public plugin::Latency,
						   public plugin::Tail,
						   public plugin::TrackInfoListener
	{
	public:
		// [main]
		AuPlugin(AudioComponent component, plugin::Descriptor descriptor, plugin::Host& host);
		~AuPlugin() override;
		AuPlugin(const AuPlugin&) = delete;
		AuPlugin& operator=(const AuPlugin&) = delete;
		AuPlugin(AuPlugin&&) = delete;
		AuPlugin& operator=(AuPlugin&&) = delete;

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

		// AudioPorts, ConfigurableAudioPorts, NotePorts
		uint32_t audioPortCount(bool input) const override;
		bool audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const override;
		bool applyAudioPortRequests(const std::vector<plugin::AudioPortRequest>& requests) override;
		uint32_t notePortCount(bool input) const override { return (input ? m_takesMidi : m_sendsMidi) ? 1 : 0; }
		bool notePortInfo(bool input, uint32_t index, plugin::NotePortInfo& info) const override;
		// Params
		uint32_t paramCount() const override { return static_cast<uint32_t>(m_params.size()); }
		bool paramInfo(uint32_t index, plugin::ParamInfo& info) const override;
		bool paramValue(uint32_t param, double& value) const override;
		bool paramValueToText(uint32_t param, double value, std::string& text) const override;
		bool paramTextToValue(uint32_t param, std::string_view text, double& value) const override;
		bool paramChangesInterpolated() const override { return false; }
		void flushParams(const plugin::EventList& in, plugin::EventList& out) noexcept override;
		// State, Presets
		bool saveState(std::vector<uint8_t>& data, plugin::StateContext context) override;
		bool loadState(const uint8_t* data, size_t size, plugin::StateContext context) override;
		std::vector<plugin::PresetInfo> presets() override;
		bool loadPreset(const plugin::PresetInfo& preset) override;
		// Latency, Tail
		uint32_t latency() const override { return m_latency; }
		uint32_t tail() const noexcept override { return m_tail.load(std::memory_order_relaxed); }
		// TrackInfoListener
		void trackInfoChanged() override;

	private:
		// An input or output element.
		struct Port
		{
			plugin::AudioPortInfo info;
			std::vector<float> samples;     // for a channel that the host leaves out, and for inputs what the unit gets
			std::vector<std::byte> buffers; // an AudioBufferList for the channels
			std::vector<uint32_t> order;    // for each of the unit's channels, the port's
		};

		struct Param
		{
			plugin::ParamInfo info;
			bool hasStrings = false;             // the unit makes the values' texts
			std::vector<std::string> valueNames; // one per step from the minimum on
			std::atomic<bool> changed{false};    // by GNUbase, and the unit's view doesn't know it yet
		};

		// What the unit reported that the user, or the unit itself, did with a parameter.
		struct Edit
		{
			plugin::EventType type = plugin::EventType::ParamValue;
			uint32_t param = 0;
			double value = 0.0;
		};

		template <typename T>
		bool property(AudioUnitPropertyID id, T& value, AudioUnitScope scope, uint32_t element) const;
		template <typename T>
		bool setProperty(AudioUnitPropertyID id, const T& value, AudioUnitScope scope, uint32_t element);

		template <typename T>
		std::vector<T> propertyList(AudioUnitPropertyID id, AudioUnitScope scope, uint32_t element) const;

		void readPorts();
		void readPorts(bool input);
		bool configure(bool input, uint32_t element, const plugin::AudioPortInfo& info);
		bool setLayout(bool input, uint32_t element);
		bool supportsChannels(uint32_t inputs, uint32_t outputs) const;
		bool setFormat(bool input, uint32_t element, uint32_t channels, double sampleRate);
		std::vector<AudioUnitParameterID> parameterList() const;
		void readBypass();
		void applyBypass(); // [main, or audio while offline] gives the unit the bypass that the parameter has
		void readParams();
		void readParam(AudioUnitParameterID id);
		void listen();
		uint32_t readLatency() const; // in frames
		void readTail();
		void tellView();

		// [main] The event listener's.
		static void eventArrived(void* self, void* object, const AudioUnitEvent* event, UInt64 hostTime, Float32 value);
		void propertyChanged(AudioUnitPropertyID id);
		void report(const Edit& edit);

		// [audio]
		static OSStatus pullInput(void* self, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* time,
			UInt32 element, UInt32 frames, AudioBufferList* data);
		static OSStatus beatAndTempo(void* self, Float64* beat, Float64* tempo);
		static OSStatus musicalTime(
			void* self, UInt32* toNextBeat, Float32* numerator, UInt32* denominator, Float64* barStart);
		static OSStatus transportState(void* self, Boolean* playing, Boolean* changed, Float64* position,
			Boolean* cycling, Float64* cycleStart, Float64* cycleEnd);
		static OSStatus transportState2(void* self, Boolean* playing, Boolean* recording, Boolean* changed,
			Float64* position, Boolean* cycling, Float64* cycleStart, Float64* cycleEnd);
		static OSStatus midiOutput(
			void* self, const AudioTimeStamp* time, UInt32 output, const MIDIPacketList* packets);
		Param* findParam(uint32_t id) const noexcept;
		void applyParam(const plugin::Event& event) noexcept;
		void takeEdits(plugin::EventList& out) noexcept;
		void renderBlock(const plugin::Process& process, uint32_t start, uint32_t end) noexcept;
		void renderOutput(const plugin::Process& process, uint32_t element, const AudioTimeStamp& time) noexcept;
		void sendNote(const plugin::Event& event, const plugin::EventList& list, uint32_t offset) noexcept;
		void takeMidi(uint32_t offset, const uint8_t* bytes, size_t size) noexcept;

		AudioComponent m_component;
		plugin::Descriptor m_descriptor;
		plugin::Host& m_host;
		plugin::HostParams* m_hostParams = nullptr;
		plugin::HostLatency* m_hostLatency = nullptr;
		plugin::HostTail* m_hostTail = nullptr;
		plugin::HostAudioPorts* m_hostAudioPorts = nullptr;
		plugin::HostTrackInfo* m_hostTrackInfo = nullptr;

		AudioUnit m_unit = nullptr;
		AudioComponentDescription m_description{};
		AUEventListenerRef m_listener = nullptr;
		std::vector<Port> m_inputs;
		std::vector<Port> m_outputs;
		std::vector<AudioUnitParameterID> m_listedParams;    // as the unit listed them when they were read
		std::deque<Param> m_params;                          // in the unit's order
		std::vector<std::pair<uint32_t, Param*>> m_paramIds; // sorted
		bool m_takesMidi = false;
		bool m_sendsMidi = false;
		bool m_mpe = false;            // the unit takes MPE
		bool m_paramsOutdated = false; // the unit has other parameters: they are read while it is inactive

		double m_sampleRate = 48000.0;
		uint32_t m_maxFrames = 0;
		bool m_offline = false;
		bool m_active = false;
		std::atomic<bool> m_processing{false};
		uint32_t m_latency = 0;
		std::atomic<uint32_t> m_tail{0};
		std::atomic<bool> m_bypass{false};
		std::atomic<bool> m_bypassWaits{false}; // the unit doesn't have it yet

		rt::SpscQueue<Edit> m_edits{4096}; // from the main thread's listener
		NoteConverter m_converter{plugin::NotePortInfo::Midi};
		plugin::EventList m_converted{NoteConverter::g_maxOutputs, 0, 0}; // no reserve: MIDI's note-offs are no ends

		// The sub-block that renders, for the unit's callbacks.
		const plugin::Process* m_process = nullptr;
		uint32_t m_start = 0;
		uint32_t m_frames = 0;
		double m_sampleTime = 0.0;
		plugin::Transport m_transport; // at the sub-block's start
		bool m_wasPlaying = false;
		bool m_playingChanged = false;
		bool m_renderFailed = false; // and that is in the log

		AuEditor m_editor; // last: it uses the unit
	};
}
