// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "pluginhost/lv2/lv2ui.h"
#include "pluginhost/lv2/lv2worker.h"
#include "pluginhost/lv2/lv2world.h"
#include "pluginhost/noteconverter.h"

#include <lilv/lilv.h>
#include <lv2/atom/atom.h>
#include <lv2/atom/forge.h>
#include <lv2/log/log.h>
#include <lv2/options/options.h>
#include <lv2/patch/patch.h>

#include <array>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::pluginhost::lv2
{
	// One LV2 plugin as a GNUbase plugin (docs/features/lv2-adapter.md):
	// - Audio ports, one LV2 port per channel, become GNUbase ports by their port groups.
	// - Control ports are parameters, with the FNV-1a hash of their symbol as the id. Changes split the block into
	//   sub-blocks of at least plugin::g_minParameterSubBlock frames, since a control port has one value per run().
	// - patch: properties are parameters too, with the FNV-1a hash of their URI as the id. A change goes to the plugin
	//   as a patch:Set in an atom port at its frame, so the block isn't split; what the plugin sends comes back as
	//   output events, and the values are asked for with patch:Get in the first block after the plugin is activated.
	// - Atom ports carry MIDI 1.0 and the transport.
	// - The state is the Turtle that lilv writes of the control ports' values and the plugin's state interface.
	// An LV2 plugin is made for one sample rate, so activating it at another one makes a new instance with the state of
	// the old one.
	class Lv2Plugin final : public plugin::Plugin,
							public plugin::AudioPorts,
							public plugin::NotePorts,
							public plugin::Params,
							public plugin::State,
							public plugin::Presets,
							public plugin::Latency,
							public plugin::Tail,
							public plugin::Render,
							public plugin::Timers
	{
	public:
		// Whether the adapter has a feature that a plugin may require, by its URI.
		static bool hasFeature(std::string_view uri);
		// The first required feature the adapter doesn't have, or empty if it can run the plugin.
		static std::string missingFeature(const LilvPlugin* plugin);

		// [main]
		Lv2Plugin(std::shared_ptr<Bundle> bundle, const LilvPlugin* plugin, plugin::Descriptor descriptor,
			plugin::Host& host);
		~Lv2Plugin() override;
		Lv2Plugin(const Lv2Plugin&) = delete;
		Lv2Plugin& operator=(const Lv2Plugin&) = delete;
		Lv2Plugin(Lv2Plugin&&) = delete;
		Lv2Plugin& operator=(Lv2Plugin&&) = delete;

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

		// AudioPorts, NotePorts
		uint32_t audioPortCount(bool input) const override;
		bool audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const override;
		uint32_t notePortCount(bool input) const override;
		bool notePortInfo(bool input, uint32_t index, plugin::NotePortInfo& info) const override;
		// Params
		uint32_t paramCount() const override { return static_cast<uint32_t>(m_params.size() + m_properties.size()); }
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
		// Latency, Tail, Render
		uint32_t latency() const override { return m_latency.load(std::memory_order_relaxed); }
		// LV2 plugins don't say: the host goes by whether the outputs are quiet.
		uint32_t tail() const noexcept override { return plugin::g_infiniteTail; }
		bool hasHardRealtimeRequirement() const override { return m_live; }
		// Timers: the editor's.
		void timerFired(uint32_t timerId) noexcept override { m_ui.timerFired(timerId); }

		// For the editor (Lv2Ui), on the main thread.
		const Bundle& bundle() const { return *m_bundle; }
		const LilvPlugin* lilvPlugin() const { return m_plugin; }
		LilvInstance* instance() const { return m_instance.get(); }
		double sampleRate() const { return m_sampleRate; }
		uint32_t portIndex(std::string_view symbol) const; // LV2UI_INVALID_PORT_INDEX for none
		size_t portCount() const { return m_ports.size(); }
		// A control port's value; nothing for other ports.
		std::optional<float> controlValue(uint32_t port) const;
		// The editor changed a control port, sent an atom to one, or the user grabbed (1) or let go of (0) a control.
		void editorWrote(uint32_t port, uint32_t size, uint32_t protocol, const void* data) noexcept;
		void editorTouched(uint32_t port, bool grabbed) noexcept;
		void setEditorOpen(bool open) noexcept { m_editorOpen = open; }
		// The next atom the plugin sent to its editor, with its port, or null.
		const LV2_Atom* nextForEditor(uint32_t& port) noexcept;

	private:
		enum class Kind : uint8_t
		{
			Audio,
			Control,
			Atom,
			Other, // connected to silence
		};

		struct Port
		{
			Kind kind = Kind::Other;
			bool input = false;
			std::string symbol;
			// Control ports. `value` is what the port is connected to: the audio thread's while the plugin processes.
			// `shown` is what the main thread sees.
			plugin::ParamInfo info;
			bool parameter = false;
			bool inverted = false;                                  // lv2:enabled, which is the opposite of a bypass
			std::optional<double> missed;                           // keepEvents(): the parameter's last value
			std::vector<std::pair<float, std::string>> scalePoints; // sorted by value
			float value = 0.0f;
			std::atomic<float> shown{0.0f};
			// Atom ports: the buffer the port is connected to.
			std::vector<uint64_t> buffer;
			LV2_Atom_Forge forge{}; // inputs: writes the buffer's sequence
			LV2_Atom_Forge_Frame frame{};
			bool midi = false;
			bool time = false;
			bool patch = false;                     // supports patch:Message: patch: properties go through it
			std::optional<NoteConverter> converter; // MIDI inputs
			int16_t notePort = -1;
		};

		// A patch: property of the plugin, as a parameter (#3082): what the plugin lists with patch:writable or
		// patch:readable, set and read with patch:Set and patch:Get on an atom port that supports patch:Message.
		struct Property
		{
			enum class Range : uint8_t
			{
				Float,
				Double,
				Int,
				Long,
				Bool,
				Path, // a file: the parameter's value is the hash of its path, its text is the path
			};
			Range range = Range::Float;
			bool writable = false;
			std::string uri;
			LV2_URID urid = 0;
			plugin::ParamInfo info;
			double value = 0.0;             // what the audio thread set last; `shown` is what the main thread sees
			std::atomic<uint64_t> shown{0}; // the value's bits
			std::optional<double> missed;   // keepEvents(): the parameter's last value
			bool pending = false;           // send a patch:Set at the next block's frame 0

			// A Path property's files, by the hash that is the parameter's value. The list only grows, on the main
			// thread, which owns its nodes in `pathNodes` and publishes the head atomically, so the audio thread
			// reads it without locking or allocating. What the plugin itself sends on the audio thread goes to
			// `incoming`, which the main thread moves into the list and gives the slot back.
			static constexpr uint32_t g_maxPath = 4096;    // bytes
			static constexpr uint32_t g_incomingPaths = 4; // slots for the paths the plugin sends
			struct PathNode
			{
				PathNode* next = nullptr;
				uint32_t hash = 0;
				std::string path;
			};
			std::atomic<PathNode*> pathHead{nullptr};
			std::vector<std::unique_ptr<PathNode>> pathNodes; // main thread only: owns the list's nodes
			struct IncomingPath
			{
				std::atomic<uint32_t> seq{0}; // 0 empty, odd while the audio thread writes it, even once full
				uint32_t hash = 0;
				uint32_t size = 0;
				std::array<char, g_maxPath> text{};
			};
			std::array<IncomingPath, g_incomingPaths> incoming{};
		};

		// What the user did with a control in the editor.
		struct EditorValue
		{
			enum class What : uint8_t
			{
				Changed,
				Grabbed,
				Released,
			};
			What what = What::Changed;
			float value = 0.0f;
		};

		struct AudioPort
		{
			plugin::AudioPortInfo info;
			std::vector<uint32_t> ports; // an LV2 port per channel
		};

		struct InstanceFree
		{
			void operator()(LilvInstance* instance) const { lilv_instance_free(instance); }
		};

		// While a call that must not come at the same time as run() is in it, the other side stays out: the audio
		// thread skips its block and keeps what its events change, the main thread waits for the block's end.
		class Gate
		{
		public:
			bool tryEnter() noexcept;
			void enter() noexcept;
			void leave() noexcept { m_taken.store(false, std::memory_order_release); }

		private:
			std::atomic<bool> m_taken{false};
		};

		// LV2_Log_Log's vprintf and printf, whose signatures are LV2's.
		static int logText(LV2_Log_Handle handle, LV2_URID type, const char* format, va_list arguments);
		// NOLINTNEXTLINE(modernize-avoid-variadic-functions)
		static int logFormat(LV2_Log_Handle handle, LV2_URID type, const char* format, ...);

		void readPorts();
		void readControl(Port& port, const LilvPort* lilvPort) const;
		void readAtomPort(Port& port, uint32_t index, const LilvPort* lilvPort);
		void addParameter(Port& port, uint32_t index, bool enabled);
		void readProperties();
		void addProperty(const LilvNode* node, bool writable);
		std::string groupName(const LilvPort* lilvPort) const;
		void addAudioPort(uint32_t index, const LilvPort* lilvPort);
		bool instantiate(double sampleRate, uint32_t maxFrames);
		void connect() noexcept;
		void measureLatency(uint32_t maxFrames);
		const Port* paramPort(uint32_t param) const noexcept;
		const Property* paramProperty(uint32_t param) const noexcept;
		// The property a parameter id names, mutable for paramTextToValue, which remembers a file's path.
		Property* propertyOf(uint32_t param) const noexcept;
		// A port's value as the parameter's, which for lv2:enabled is its opposite; setPort takes the parameter's.
		static double shownValue(const Port& port, float value) noexcept;
		static void setPort(Port& port, double value) noexcept;
		static void setProperty(Property& property, double value) noexcept;
		// The range a property's number has when the plugin gives none: the type's own for an integer, a wide one
		// otherwise.
		static std::pair<double, double> typeRange(Property::Range range);
		// A property's value as text: the path for a file, On/Off for a boolean, a number with its unit otherwise.
		static bool propertyText(const Property& property, double value, std::string& text);
		// A Path property's files, by the hash that is the value. rememberPath only runs on the main thread and only
		// grows the list; pathText and pathKnown run on both threads and read it. What the plugin sends on the audio
		// thread goes to Property::incoming, which the main thread moves into the list with drainIncomingPaths.
		static void rememberPath(Property& property, uint32_t hash, std::string_view path) noexcept;
		static bool pathText(const Property& property, uint32_t hash, char* out, uint32_t& size) noexcept;
		static bool pathKnown(const Property& property, uint32_t hash) noexcept;
		void drainIncomingPaths() const;

		using Snapshot = std::unique_ptr<LilvState, void (*)(LilvState*)>;
		Snapshot capture(uint32_t flags);
		void restore(const LilvState* state);
		// [main] Gives the property changes that wait for a block to the plugin with a run() of 0 frames, so that
		// its state holds them when it is saved before any block runs.
		void deliverPending();
		void activateInstance();
		void deactivateInstance();
		void restoreValue(std::string_view symbol, const void* value, uint32_t size, uint32_t type) noexcept;
		void editorChanged(uint32_t port, const EditorValue& edit) noexcept;

		// [audio]
		void takeEdits(plugin::EventList& out) noexcept;
		// The input that a parameter change is for, or null for another event.
		Port* changedPort(const plugin::Event& event) noexcept;
		Property* changedProperty(const plugin::Event& event) noexcept;
		void applyParam(const plugin::Event& event) noexcept;
		// For a block that the gate keeps out of the plugin: the next one that runs starts with applyMissed(), and ends
		// the notes if the block had any events for them.
		void keepEvents(const plugin::EventList& events) noexcept;
		void applyMissed() noexcept;
		void runBlock(const plugin::Process& process, uint32_t start, uint32_t end) noexcept;
		void run(uint32_t frames) noexcept;
		void beginAtoms() noexcept;
		void endAtoms() noexcept;
		void fillAtoms(const plugin::Process& process, uint32_t start, uint32_t end) noexcept;
		// A patch:Set or patch:Get for one property at its frame, in the patch input port's sequence.
		void addPatchSet(uint32_t frame, const Property& property, double value) noexcept;
		void addPatchGet(uint32_t frame, const Property& property) noexcept;
		void addNote(Port& port, uint32_t frame, const plugin::Event& event, const plugin::EventList& list) noexcept;
		void addTransport(Port& port, uint32_t frame, const plugin::Transport& transport) const noexcept;
		void addMidi(Port& port, uint32_t frame, const uint8_t* bytes, uint32_t size) const noexcept;
		void readAtoms(uint32_t start, uint32_t end, plugin::EventList& out) noexcept;
		// A patch:Set that the plugin sent: a property's new value as an output event.
		void takePatch(uint32_t start, uint32_t end, uint32_t frame, const LV2_Atom_Object& object,
			plugin::EventList& out) noexcept;
		static void takeMidi(
			int16_t port, uint32_t offset, const uint8_t* bytes, uint32_t size, plugin::EventList& out) noexcept;
		void reportOutputs(uint32_t offset, plugin::EventList& out) noexcept;

		std::shared_ptr<Bundle> m_bundle;
		const LilvPlugin* m_plugin;
		plugin::Descriptor m_descriptor;
		plugin::Host& m_host;
		plugin::HostParams* m_hostParams = nullptr;
		plugin::HostLatency* m_hostLatency = nullptr;

		struct Types; // the numbers of the URIs the adapter uses
		const Types& m_types;
		LV2_Log_Log m_log{};
		float m_sampleRateOption = 0.0f;
		int32_t m_minFramesOption = 1;
		int32_t m_maxFramesOption = 0;
		int32_t m_sequenceSizeOption = 0;
		std::vector<LV2_Options_Option> m_options;
		std::vector<LV2_Feature> m_featureList;
		std::vector<const LV2_Feature*> m_features; // ends with null
		Worker m_worker;

		std::deque<Port> m_ports; // by LV2 port index
		std::vector<uint32_t> m_params;
		std::vector<std::pair<uint32_t, uint32_t>> m_paramPorts; // parameter id and port, sorted
		std::deque<Property> m_properties;                       // patch: properties, as parameters (#3082)
		std::vector<std::pair<uint32_t, uint32_t>> m_paramProps; // parameter id and property index, sorted
		std::optional<uint32_t> m_patchIn;                       // atom input port that supports patch:Message
		std::optional<uint32_t> m_patchOut;                      // atom output port that supports patch:Message
		std::atomic<bool> m_askProperties{false};                // ask the values with patch:Get in the next block
		LV2_URID m_pluginUrid = 0;                               // the plugin's URI, as a patch:subject
		std::vector<AudioPort> m_audioInputs;
		std::vector<AudioPort> m_audioOutputs;
		std::vector<uint32_t> m_midiInputs;
		std::vector<uint32_t> m_midiOutputs;
		std::optional<uint32_t> m_latencyPort;
		std::optional<uint32_t> m_freeWheelingPort;
		bool m_live = false;

		std::unique_ptr<LilvInstance, InstanceFree> m_instance;
		double m_sampleRate = 48000.0;
		uint32_t m_maxFrames = 0;
		bool m_active = false;
		std::atomic<bool> m_processing{false};
		Gate m_gate;
		std::atomic<uint32_t> m_latency{0};
		std::atomic<bool> m_latencyChanged{false};

		std::vector<float> m_silence;
		std::vector<float> m_scratch;
		std::array<char, Property::g_maxPath> m_pathScratch{};            // for a patch:Set's path while a block runs
		plugin::EventList m_converted{NoteConverter::g_maxOutputs, 0, 0}; // no reserve: MIDI's note-offs are no ends
		plugin::Transport m_transport; // as the plugin last heard it, moved on by what it played since
		bool m_transportKnown = false;
		bool m_silenceNotes = false; // reset() asked for it
		bool m_missed = false;       // some port has a missed value

		// Between the main thread's editor and the audio thread. A message's type is the port's index + 1.
		static constexpr uint32_t g_editorRing = 1U << 17U; // bytes
		Messages m_editorValues{g_editorRing};              // EditorValue
		Messages m_editorAtoms{g_editorRing};               // atoms for the plugin
		Messages m_pluginAtoms{g_editorRing};               // atoms for the editor
		std::atomic<bool> m_editorOpen{false};
		Lv2Ui m_ui{*this}; // last: it uses the rest until it is gone
	};
}
