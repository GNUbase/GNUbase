// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/rt/mpmcqueue.h"
#include "platform/rt/spscqueue.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "pluginhost/vst3/editor.h"
#include "pluginhost/vst3/hostobjects.h"
#include "pluginhost/vst3/vst3ns.h"

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstchannelcontextinfo.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstmidimapping2.h"
#include "pluginterfaces/vst/ivstnoteexpression.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/ivstunits.h"
#include "public.sdk/source/vst/hosting/module.h"

#ifdef GNUBASE_PLUGINHOST_ARA
#include "pluginhost/ara/aradocument.h"

#include <ARA_API/ARAVST3.h>
#endif

#include <array>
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

namespace gnubase::pluginhost::vst3
{
	// Class ids as text: in COM order on Windows, as VST3 preset files and other hosts write them there, and as their
	// bytes elsewhere, so a class has the same 32 hex digits on every OS.
	std::string classIdText(const VST3::UID& id);
	// Whether two class ids as text are the same, ignoring case.
	bool sameClassId(std::string_view a, std::string_view b);

	// One VST3 audio module class as a GNUbase plugin (docs/plugin-api.md, "Format mapping"):
	// - init creates the component and its controller (a separate class, or the component itself), connects them and
	//   gives the controller the component's state; activate sets up processing in the process mode, activates the
	//   buses and the component.
	// - Values are normalized, as VST3's: 0 to 1 for every parameter. Stepped parameters have VST3's step count, and
	//   their values are quantized by VST3's rule, so the mirror holds the step the plugin uses. Host changes become
	//   points of the parameter queues at their offsets; the controller learns them on the main thread.
	// - The editor's edits (beginEdit, performEdit, endEdit) become output events and go to the processor in the
	//   next block, or with flushParams while it doesn't process. Calls from other threads than the main thread are
	//   deferred to it.
	// - Notes, expressions, MIDI 1.0 and MIDI 2.0 become VST3 events; controllers, pitch bend and channel pressure
	//   become parameter changes through the plugin's MIDI mapping, also MIDI 2.0's registered and assignable
	//   controllers for a plugin with IMidiMapping2.
	// - Blocks are split where the transport changes, so every sub-block gets its own process context.
	// - The state is a .vstpreset with the component's and the controller's state. For a component without a state
	//   (kNotImplemented) it has the parameters' values instead.
	// - The controller's editor view is the Gui extension (Editor).
	// - The parameter that the controller names as its low-latency mode is the LowLatency extension.
	class Vst3Plugin final : public plugin::Plugin,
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
							 public plugin::NoteNames,
							 public plugin::KeySwitches,
							 public plugin::NoteExpressions,
							 public plugin::TrackInfoListener,
							 public plugin::MenuPopup,
							 public plugin::LowLatency,
							 private ComponentHandlerListener
	{
	public:
		// [main] The thread it is created on is its main thread.
		// moduleApplication: the host application that the module's factory has, which outlives the plugin.
		Vst3Plugin(VST3::Hosting::Module::Ptr module, const HostApplication& moduleApplication,
			const VST3::UID& classId, plugin::Descriptor descriptor, plugin::Host& host);
		~Vst3Plugin() override;
		Vst3Plugin(const Vst3Plugin&) = delete;
		Vst3Plugin& operator=(const Vst3Plugin&) = delete;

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
		// ConfigurableAudioPorts
		bool applyAudioPortRequests(const std::vector<plugin::AudioPortRequest>& requests) override;
		// AudioPortsActivation: VST3 activates buses in the setup state only.
		bool audioPortsActivatableWhileProcessing() const override { return false; }
		bool setAudioPortActive(bool input, uint32_t index, bool active) override;
		bool setAudioPortActiveWhileProcessing(bool /*input*/, uint32_t /*index*/, bool /*active*/) noexcept override
		{
			return false;
		}
		// NotePorts
		uint32_t notePortCount(bool input) const override;
		bool notePortInfo(bool input, uint32_t index, plugin::NotePortInfo& info) const override;

		// Params
		uint32_t paramCount() const override;
		bool paramInfo(uint32_t index, plugin::ParamInfo& info) const override;
		bool paramValue(uint32_t param, double& value) const override;
		bool paramValueToText(uint32_t param, double value, std::string& text) const override;
		bool paramTextToValue(uint32_t param, std::string_view text, double& value) const override;
		// VST3 parameter queues are linear segments between their points.
		bool paramChangesInterpolated() const override { return true; }
		void flushParams(const plugin::EventList& in, plugin::EventList& out) noexcept override;

		// State
		bool saveState(std::vector<uint8_t>& data, plugin::StateContext context) override;
		bool loadState(const uint8_t* data, size_t size, plugin::StateContext context) override;
		// Presets
		std::vector<plugin::PresetInfo> presets() override;
		bool loadPreset(const plugin::PresetInfo& preset) override;
		// Latency, Tail
		uint32_t latency() const override;
		// LowLatency: the parameter that the controller names for it (IParameterFunctionName), if it does. Turned off,
		// the parameter gets back the value it had, unless it was switched off meanwhile; a saved state has that value
		// too.
		bool setLowLatency(bool enabled) override;
		bool lowLatency() const override;
		uint32_t tail() const noexcept override;
		// NoteNames
		std::vector<plugin::NoteName> noteNames() override;
		// KeySwitches: the controller's IKeyswitchController on the first event input's first channel, each key
		// switch's title and keyswitchMin, those with a key 0-127.
		std::vector<plugin::KeySwitch> keySwitches() override;
		// NoteExpressions: the controller's INoteExpressionController, the predefined types as the common expressions
		// in the wrapper's units and the others as the plugin's own with normalized values; no text or
		// phoneme types and no note-on or note-off attributes.
		std::vector<plugin::NoteExpressionInfo> noteExpressions(uint32_t port, uint32_t channel) override;
		// TrackInfoListener
		void trackInfoChanged() override;

#ifdef GNUBASE_PLUGINHOST_ARA
		// RandomAccess: the component's ARA entry points
		bool openAudioSources(const std::vector<plugin::AudioSource>& sources, bool editing) override;
		bool setMusicalContent(const plugin::MusicalContent& content) override;
#endif
		// MenuPopup
		void hostMenuClosed(uint32_t popup, bool chosen, uint32_t action) noexcept override
		{
			m_handler.menuClosed(popup, chosen, action);
		}

	private:
		struct Bus
		{
			std::string name;
			uint32_t channelCount = 0;
			vst::Vst::SpeakerArrangement arrangement = 0;
			bool main = false;
			bool defaultActive = false;
			bool active = false;
		};

		struct Param
		{
			plugin::ParamInfo info;
			vst::int32 stepCount = 0;
			vst::Vst::UnitID unit = vst::Vst::kRootUnitId;
			bool programChange = false;
		};

		// A change for the processor or the host, from the main thread: an edit in the editor (with output events),
		// or a value the processor has to learn (without).
		struct Edit
		{
			enum Kind : uint8_t
			{
				Begin,
				Value,
				End,
				Silent, // the value for the processor only
			};

			Kind kind = Value;
			vst::Vst::ParamID id = 0;
			double value = 0.0; // normalized
		};

		// The latest value of a parameter for the controller, from the audio thread. Pending while its index waits in
		// m_toController, so a parameter is queued once however often it changes.
		struct ControllerValue
		{
			std::atomic<double> value{0.0}; // normalized
			std::atomic<bool> pending{false};
		};

		// A component handler call from another thread than the main thread, for the main thread.
		struct Deferred
		{
			enum Kind : uint8_t
			{
				Begin,
				Value,
				End,
				Restart,
				Dirty,
				ProgramList,
			};

			Kind kind = Value;
			uint32_t id = 0;
			double value = 0.0;
			int32_t flags = 0; // Restart: VST3's RestartFlags
		};

		// A note the plugin plays, so expressions and note offs without a note id find its id. A released one stays for
		// the expression of its release (MPE's), until its key plays again or room is needed.
		struct Voice
		{
			int16_t port = -1;
			int16_t channel = -1;
			int16_t key = -1;
			int32_t id = -1;
			bool released = false;
		};

		// An output of a sub-block, in order of its offset: an event, or an index into the VST3 output events.
		struct Output
		{
			plugin::Event event;
			int32_t sysex = -1; // index of a data event in m_outEvents
		};

		// The output events of a sub-block. Memory is allocated once, so adding and clearing are real-time safe.
		class OutputList
		{
		public:
			explicit OutputList(size_t capacity) : m_items(capacity) {}

			// Drops the output if the list is full.
			void push(const Output& output) noexcept
			{
				if (m_size < m_items.size())
					m_items[m_size++] = output;
			}
			void clear() noexcept { m_size = 0; }
			size_t size() const noexcept { return m_size; }
			Output& operator[](size_t index) noexcept { return m_items[index]; }
			const Output* begin() const noexcept { return m_items.data(); }
			const Output* end() const noexcept { return m_items.data() + m_size; }

		private:
			std::vector<Output> m_items;
			size_t m_size = 0;
		};

		// ComponentHandlerListener: calls from other threads are deferred to the main thread.
		bool editBegin(uint32_t id) override;
		bool editValue(uint32_t id, double normalized) override;
		bool editEnd(uint32_t id) override;
		bool restart(int32_t flags) override;
		void stateDirty() override;
		void programListChanged() override;

		bool isMainThread() const noexcept { return std::this_thread::get_id() == m_mainThread; }
		bool defer(const Deferred& call) noexcept;
		void runDeferred(const Deferred& call);
		// [main] What the component handler's calls do on the main thread.
		bool queueEdit(Edit::Kind kind, uint32_t id, double normalized);
		void restartNow(int32_t flags);
		void stateDirtyNow();
		void programListChangedNow();
		void terminate();
		// Deactivates the component; what the processor still had to learn waits for the next activation.
		void stopComponent() noexcept;
		// [main] Has the processor learn the value with its next block.
		void tellProcessor(vst::Vst::ParamID id, double normalized);
		bool lowLatencyParamOn() const;
		void setLowLatencyParam(double normalized);
		// After a state was loaded: the low-latency mode is as the user had it (own, or what the state set), or on
		// while the host has it on.
		void loadedLowLatency(std::optional<double> own);
		// [main] The controller learns the values that the processor got or reported.
		void updateController();
		void readBuses();
		void readParams();
		void readMidiMapping();
		void readMidiMapping2();
		void readProgramMap();
		void sendTrackInfo();
		void busesChanged();
		const Param* findParam(uint32_t id) const noexcept;
		static double toNormalized(const Param& param, double value) noexcept;
		static double fromNormalized(const Param& param, double normalized) noexcept;
		static int32_t stepOf(const Param& param, double normalized) noexcept;
		std::string unitPath(vst::Vst::UnitID unit) const;
		const Param* programParam(vst::Vst::ProgramListID list) const;
		// The normalized values of the parameters that aren't read only, for the state of a component without its own.
		std::vector<std::pair<uint32_t, double>> parameterValues() const;
		// Sets the values for the controller and the processor.
		void setParameterValues(const std::vector<std::pair<uint32_t, double>>& values);
		vst::Vst::ProgramListID rootProgramList() const;
		bool loadPresetFile(const std::string& path);

		// [audio] Building a block.
		void hostParamChange(vst::Vst::ParamID id, double normalized, vst::int32 offset) noexcept;
		// Gives the controller the value with the next main-thread callback. True if that needs a new callback.
		bool controllerLearns(vst::Vst::ParamID id, double normalized) noexcept;
		void inputEvent(const plugin::Event& event, const plugin::EventList& list, vst::int32 offset) noexcept;
		void midi1(const plugin::Event& event, const uint8_t* bytes, vst::int32 offset) noexcept;
		void midi2(const plugin::Event& event, vst::int32 offset) noexcept;
		void noteOn(int16_t port, int16_t channel, int16_t key, int32_t noteId, float velocity, uint16_t flags,
			vst::int32 offset, uint8_t attributeType = 0, uint16_t attributeData = 0) noexcept;
		void noteOff(int16_t port, int16_t channel, int16_t key, int32_t noteId, float velocity, uint16_t flags,
			vst::int32 offset) noexcept;
		void noteExpression(const plugin::Event& event, vst::int32 offset) noexcept;
		void controller(int16_t port, int16_t channel, int32_t control, double normalized, vst::int32 offset) noexcept;
		// A MIDI 2.0 registered or assignable controller.
		void midi2Controller(int16_t port, int16_t channel, vst::Vst::Midi2Controller control, double normalized,
			vst::int32 offset) noexcept;
		void programChange(int16_t port, int16_t channel, uint32_t program, vst::int32 offset) noexcept;
		// A change of a parameter that a MIDI message controls: for the processor, and for the engine's mirror.
		void mappedChange(vst::Vst::ParamID id, double normalized, vst::int32 offset) noexcept;
		void addEvent(vst::Vst::Event& event) noexcept;
		void takeMainThreadChanges() noexcept;
		// The values from the main thread, without the editor's edits; false if some must wait for the next block.
		bool takeValues() noexcept;
		// A process call without audio, as VST3 gives a processor parameter changes, and what it put out.
		void beginEmptyBlock() noexcept;
		void runEmptyBlock() noexcept;
		// [main] Gives the values that wait for the next activation to the processor, which takes them in a process
		// call only: activates the plugin for an empty block. Does nothing while it is active.
		void giveWaitingValues();
		void drainEdits(plugin::EventList* out, bool toProcessor) noexcept;
		void setContext(
			const plugin::Process& process, const plugin::TransportSegment& segment, uint32_t start) noexcept;
		void collectOutputs(uint32_t start) noexcept;
		void emitOutputs(plugin::EventList& out) noexcept;
		vst::tresult runProcess(vst::Vst::ProcessData& data) noexcept;

		// The host application outlives the module's factory, which holds it as its context until the module exits.
		HostApplication m_application;
		VST3::Hosting::Module::Ptr m_module; // keeps the module's code loaded
		VST3::UID m_classId;
		plugin::Descriptor m_descriptor;
		plugin::Host& m_host;
		const std::thread::id m_mainThread = std::this_thread::get_id();
#ifdef GNUBASE_PLUGINHOST_ARA
		vst::IPtr<ARA::IPlugInEntryPoint> m_ara; // with m_araEntry, or neither
		vst::IPtr<ARA::IPlugInEntryPoint2> m_araEntry;
		std::unique_ptr<ara::Document> m_araDocument; // once openAudioSources gave the plugin its audio
#endif
		plugin::HostParams* m_hostParams = nullptr;
		plugin::HostLatency* m_hostLatency = nullptr;
		plugin::HostAudioPorts* m_hostAudioPorts = nullptr;
		plugin::HostNotePorts* m_hostNotePorts = nullptr;
		plugin::HostState* m_hostState = nullptr;
		plugin::HostTrackInfo* m_hostTrackInfo = nullptr;
		plugin::HostContextMenu* m_hostContextMenu = nullptr;
		plugin::HostPlayback* m_hostPlayback = nullptr;

		ComponentHandler m_handler{*this};
		Editor m_editor{m_handler, m_application};
		vst::IPtr<vst::Vst::IComponent> m_component;
		vst::IPtr<vst::Vst::IAudioProcessor> m_processor;
		vst::IPtr<vst::Vst::IEditController> m_controller;
		vst::IPtr<vst::Vst::IConnectionPoint> m_componentConnection;
		vst::IPtr<vst::Vst::IConnectionPoint> m_controllerConnection;
		vst::IPtr<vst::Vst::IUnitInfo> m_units;
		vst::IPtr<vst::Vst::IMidiMapping> m_midiMapping;
		vst::IPtr<vst::Vst::IMidiMapping2> m_midiMapping2; // replaces m_midiMapping where the controller has it
		vst::IPtr<vst::Vst::IKeyswitchController> m_keySwitches;
		vst::IPtr<vst::Vst::INoteExpressionController> m_noteExpressions;
		vst::IPtr<vst::Vst::ChannelContext::IInfoListener> m_infoListener;
		std::optional<vst::Vst::ParamID> m_lowLatencyParam;
		bool m_lowLatency = false;             // the host turned the mode on
		std::optional<double> m_ownLowLatency; // what the parameter had, if the host switched it on
		bool m_separateController = false;
		bool m_initialized = false;
		bool m_hasContextRequirements = false;
		uint32_t m_contextRequirements = 0; // IProcessContextRequirements::Flags, when the component implements it
		plugin::ProcessMode m_mode = plugin::ProcessMode::Realtime;

		std::vector<Bus> m_audioInputs;
		std::vector<Bus> m_audioOutputs;
		std::vector<Bus> m_eventInputs;
		std::vector<Bus> m_eventOutputs;
		std::vector<Param> m_params;
		std::vector<std::pair<vst::Vst::ParamID, size_t>> m_paramIndex; // sorted by id
		// For each event input bus, channel and controller (vst::Vst::kCountCtrlNumber): the mapped parameter.
		std::vector<vst::Vst::ParamID> m_midiMap;
		// The parameters of MIDI 2.0's registered and assignable controllers, sorted by midi2Key.
		std::vector<std::pair<uint64_t, vst::Vst::ParamID>> m_midi2Map;
		// For each event input bus and channel: the program change parameter of the unit that plays it, or kNoParamId.
		std::vector<vst::Vst::ParamID> m_programMap;
		// Changes the plugin reported while active, applied when it is deactivated for the restart it asked for.
		bool m_busesChanged = false;
		bool m_mappingChanged = false;

		// While active.
		bool m_active = false;
		std::atomic<bool> m_processing{false};
		double m_sampleRate = 0.0;
		uint32_t m_maxFrames = 0;
		uint32_t m_tail = 0;
		std::vector<float> m_scratch; // silence for inputs and room for outputs the host doesn't take
		std::vector<std::vector<float*>> m_inputChannels;
		std::vector<std::vector<float*>> m_outputChannels;
		std::vector<vst::Vst::AudioBusBuffers> m_inputBuffers;
		std::vector<vst::Vst::AudioBusBuffers> m_outputBuffers;
		ParameterChanges m_inChanges; // a queue per parameter, allocated at activation
		ParameterChanges m_outChanges;
		EventList m_inEvents;
		EventList m_outEvents;
		vst::Vst::ProcessContext m_context{};
		OutputList m_outputs; // filled per sub-block
		uint32_t m_subBlockStart = 0;
		std::array<Voice, 256> m_voices{};
		size_t m_voiceCount = 0;
		int32_t m_nextNoteId = 0;
		// Values and edits from the main thread that didn't fit into a block's parameter changes: the first of the
		// next block.
		Edit m_pendingValue;
		bool m_hasPendingValue = false;
		Edit m_pendingEdit;
		bool m_hasPendingEdit = false;

		rt::SpscQueue<Edit> m_edits{4096}; // main -> audio: editor edits
		// main -> audio: values the processor has to learn. Sized for the parameter count in init.
		std::unique_ptr<rt::SpscQueue<Edit>> m_toProcessor = std::make_unique<rt::SpscQueue<Edit>>(4096);
		// main: while inactive, the latest value of each parameter for the processor, in the order they were set.
		// activate moves them to m_toProcessor, and a loaded state drops them.
		std::vector<Edit> m_waitingValues;
		// audio -> main: values for the controller, the latest per parameter (by index into m_params), and the
		// indices of those pending. Sized for the parameter count in init.
		std::vector<ControllerValue> m_controllerValues;
		std::unique_ptr<rt::SpscQueue<uint32_t>> m_toController;
		rt::MpmcQueue<Deferred> m_deferred{4096}; // any thread -> main: component handler calls
	};
}
