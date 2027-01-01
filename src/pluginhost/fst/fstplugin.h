// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/rt/mpmcqueue.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "pluginhost/fst/fstapi.h"
#include "pluginhost/noteconverter.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace gnubase::pluginhost::fst
{
	// A plugin file's entry point, null if it has none, and the library that holds its code, which its factory and
	// every plugin it made share.
	struct Module
	{
		std::shared_ptr<void> library; // null for an entry point that is already in memory
		EntryPoint entry = nullptr;
		std::string path;
	};

	// One FST plugin as a GNUbase plugin (docs/plugin-api.md, "Format mapping"; docs/features/fst-adapter.md):
	// - Parameters are its parameters by index, normalized. As they have no sample offsets, a block is split where they
	//   change and where the transport changes.
	// - Its inputs and outputs are ports of two channels each: the main one, then side-chain inputs and further
	// outputs.
	// - Notes reach it as MIDI 1.0, or MPE if it says that it takes it.
	// - The state is an .fxb file with all programs, or an .fxp file with one: a preset, or a plugin without chunks.
	// - What it asks of its host arrives in host(), on any thread; what the wrapper allows only on the main thread
	// waits
	//   for onMainThread().
	class FstPlugin final : public plugin::Plugin,
							public plugin::AudioPorts,
							public plugin::NotePorts,
							public plugin::Params,
							public plugin::State,
							public plugin::Presets,
							public plugin::Latency,
							public plugin::Tail,
							public plugin::Gui,
							public plugin::Timers
	{
	public:
		// [main] The thread it is created on is its main thread. uniqueId is the plugin a shell should make; plugins
		// that are no shell don't ask for it.
		FstPlugin(std::shared_ptr<const Module> module, int32_t uniqueId, plugin::Host& host);
		~FstPlugin() override;
		FstPlugin(const FstPlugin&) = delete;
		FstPlugin& operator=(const FstPlugin&) = delete;
		FstPlugin(FstPlugin&&) = delete;
		FstPlugin& operator=(FstPlugin&&) = delete;

		// Whether the entry point made a plugin that can run here.
		bool created() const { return m_effect != nullptr; }
		int32_t uniqueId() const { return m_uniqueId; }
		// [main] After init(): a shell holds several plugins and is none itself; the unique ids of its plugins.
		bool isShell() const { return m_shell; }
		std::vector<int32_t> shellPlugins();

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
		uint32_t paramCount() const override { return static_cast<uint32_t>(m_defaults.size()); }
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
		uint32_t tail() const noexcept override { return m_tail; }
		// Gui: embedded editors of a fixed size, which only the plugin changes.
		bool guiIsApiSupported(plugin::WindowApi api, bool floating) const override;
		bool guiCreate(plugin::WindowApi api, bool floating) override;
		void guiDestroy() override;
		bool guiSetScale(double /*scale*/) override { return false; }
		bool guiSize(uint32_t& width, uint32_t& height) const override;
		bool guiCanResize() const override { return false; }
		bool guiAdjustSize(uint32_t& /*width*/, uint32_t& /*height*/) const override { return false; }
		bool guiSetSize(uint32_t /*width*/, uint32_t /*height*/) override { return false; }
		bool guiSetParent(const plugin::WindowHandle& parent) override;
		bool guiSetTransient(const plugin::WindowHandle& /*owner*/) override { return false; }
		bool guiShow() override { return m_guiOpen; }
		bool guiHide() override { return m_guiCreated; }
		// Timers: the open editor's idle calls.
		void timerFired(uint32_t timerId) noexcept override;

	private:
		// A change the user made in the editor.
		struct Edit
		{
			plugin::EventType type = plugin::EventType::ParamValue;
			uint32_t param = 0;
			double value = 0.0;
		};

		// What waits for the main thread.
		enum Deferred : uint8_t
		{
			DeferredDisplay = 1,
			DeferredIo = 2,
		};

		union MidiSlot
		{
			std::array<unsigned char, sizeof(t_fstSysexEvent)> bytes; // the first and largest: MidiSlot{} is all zeros
			t_fstEvent event;
			t_fstMidiEvent midi;
			t_fstSysexEvent sysex;
		};

		class AudioScope;

		static t_fstPtrInt hostCallback(
			t_fstEffect* effect, int opcode, int index, t_fstPtrInt value, void* pointer, float option) noexcept;
		t_fstPtrInt host(int opcode, int index, t_fstPtrInt value, void* pointer, float option) noexcept;
		bool onAudioThread() const noexcept;
		void defer(uint32_t what) noexcept;
		void edit(plugin::EventType type, int index, float value) noexcept;
		void takeEvents(const t_fstEvents& events) noexcept;

		t_fstPtrInt dispatch(
			int opcode, int index = 0, t_fstPtrInt value = 0, void* pointer = nullptr, float option = 0.0F) const;
		std::string text(int opcode, int index = 0, t_fstPtrInt value = 0) const;
		bool canDo(std::string_view what) const;
		void describe();
		void readPorts();
		void setParameter(uint32_t param, double value) noexcept;

		// [audio]
		void drainEdits(plugin::EventList* out) noexcept;
		void setTime(const plugin::TransportSegment& segment, uint32_t start) noexcept;
		void input(const plugin::Event& event, const plugin::EventList& list) noexcept;
		void sendMidi() noexcept;
		void render(const plugin::Process& process, uint32_t start, uint32_t end) noexcept;
		void addOutput(const plugin::Event& event) noexcept;

		std::shared_ptr<const Module> m_module; // keeps the plugin's code loaded
		plugin::Host& m_host;
		plugin::HostAudioPorts* m_hostAudioPorts = nullptr;
		plugin::HostParams* m_hostParams = nullptr;
		plugin::HostLatency* m_hostLatency = nullptr;
		plugin::HostGui* m_hostGui = nullptr;
		plugin::HostTimers* m_hostTimers = nullptr;
		const std::thread::id m_mainThread = std::this_thread::get_id();
		std::string m_folder; // of the plugin file, which a plugin may ask for
		int32_t m_uniqueId = 0;
		t_fstEffect* m_effect = nullptr;
		plugin::Descriptor m_descriptor;
		bool m_initialized = false;
		bool m_shell = false;
		uint32_t m_inputs = 0; // channels
		uint32_t m_outputs = 0;
		bool m_portsChanged = false; // while active
		bool m_noteInput = false;
		bool m_noteOutput = false;
		bool m_mpe = false;
		bool m_automatable = false;     // the plugin says for each parameter whether it can be automated
		std::vector<double> m_defaults; // the parameters' values after init()

		std::atomic<bool> m_offline{false};
		bool m_active = false;
		std::atomic<bool> m_processing{false};
		double m_sampleRate = 44100.0; // before the first activation too, as plugins ask early
		uint32_t m_maxFrames = 1024;
		uint32_t m_latency = 0;
		uint32_t m_tail = 0;

		// The block, allocated in activate().
		std::vector<float*> m_inputPointers;
		std::vector<float*> m_outputPointers;
		std::vector<float> m_silence;
		std::vector<float> m_discard;
		std::optional<NoteConverter> m_converter;
		plugin::EventList m_converted;
		std::vector<MidiSlot> m_midi;
		std::vector<t_fstPtrInt> m_midiList; // a t_fstEvents with room for m_midi
		size_t m_midiCount = 0;
		t_fstTimeInfo m_time{};
		t_fstTimeInfo m_mainTime{}; // for other threads: only the sample rate
		int64_t m_nextPosition = 0; // the project position that follows the last sub-block
		bool m_wasPlaying = false;
		bool m_resetNotes = false;
		uint32_t m_start = 0; // the sub-block
		uint32_t m_end = 0;
		std::vector<plugin::Event> m_out; // sorted; the first m_outCount
		size_t m_outCount = 0;
		std::vector<uint8_t> m_outBytes; // of its system exclusive messages
		size_t m_outByteCount = 0;

		rt::MpmcQueue<Edit> m_edits{4096};
		std::atomic<uint32_t> m_deferred{0};

		bool m_guiCreated = false;
		bool m_guiOpen = false;
		uint32_t m_guiTimer = 0;
	};
}
