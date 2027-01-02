// SPDX-License-Identifier: GPL-3.0-or-later
// GNUbase's test plugins, independent of any plugin format. Each plugin implements TestPlugin once; a format wrapper
// (clap/wrapper.cpp) turns it into a plugin of that format. See tests/plugins/README.md.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace gnubase::testplugins
{
	struct ParamInfo
	{
		uint32_t id = 0;
		const char* name = "";
		double minValue = 0.0;
		double maxValue = 1.0;
		double defaultValue = 0.0;
		bool stepped = false;
		// For stepped parameters: one name per step from minValue up, or nullptr for plain numbers.
		const char* const* valueNames = nullptr;
		const char* unit = "";
		const char* module = "";
	};

	enum class EventType : uint8_t
	{
		NoteOn,
		NoteOff,
		NoteEnd,
		ParamValue,
		GestureBegin,
		GestureEnd
	};

	// One event inside a block. Fields that don't apply to the type keep their defaults; -1 is a wildcard.
	struct Event
	{
		EventType type = EventType::ParamValue;
		uint32_t time = 0; // sample offset in the block
		uint32_t paramId = 0;
		double value = 0.0; // parameter value, or note velocity from 0 to 1
		int32_t noteId = -1;
		int16_t port = 0;
		int16_t channel = 0;
		int16_t key = 0;
		// ParamValue: frames over which the value moves linearly from the current one to value, starting at time;
		// 0 jumps to value at time.
		uint32_t ramp = 0;
	};

	// The block's input events, sorted by time. Converted on access, so formats need no event buffer.
	class EventInput
	{
	public:
		virtual ~EventInput() = default;
		virtual uint32_t size() const = 0;
		// False for events the test plugins don't handle (MIDI CCs, transport, other event spaces).
		virtual bool get(uint32_t index, Event& event) const = 0;
	};

	class EventOutput
	{
	public:
		virtual ~EventOutput() = default;
		// Events must be pushed in time order. False if the host's list is full.
		virtual bool push(const Event& event) = 0;
	};

	// One entry of the host's menu for a parameter, as the test format's host menu test plugin sees it.
	struct HostMenuItem
	{
		uint8_t kind = 0; // 0 entry, 1 separator, 2 begin submenu, 3 end submenu
		uint32_t action = 0;
		bool enabled = true;
		bool checked = false;
	};

	// What a plugin may ask of its host, from any thread.
	class Host
	{
	public:
		virtual ~Host() = default;
		// Deactivate and activate the plugin again, e.g. to apply a new latency.
		virtual void requestRestart() = 0;
		// Read the parameter values again, e.g. after the plugin changed them itself.
		virtual void requestValuesRescan() = 0;
		// The note ports or just their names changed; the flags are plugin::HostNotePorts::Rescan's.
		virtual void requestNotePortRescan(uint32_t /*what*/) {}
		// The voice info changed; the host reads Voices again.
		virtual void requestVoiceInfoChanged() {}
		// The parameter infos changed; the host reads Params again.
		virtual void requestInfoRescan() {}
		// The host calls Params::flushParams soon, or processes the plugin: it changed parameters itself.
		virtual void requestParamFlush() {}
		// Editor requests, for the test format's editor plugin: the host's window should resize, show, hide or close.
		virtual void requestEditorResize(uint32_t /*width*/, uint32_t /*height*/) {}
		virtual void requestEditorShow() {}
		virtual void requestEditorHide() {}
		virtual void requestEditorClosed(bool /*destroyed*/) {}
		// A key press or release the editor didn't handle, as a KeyEvent has them.
		virtual void requestEditorKey(
			uint32_t /*scancode*/, uint32_t /*character*/, uint32_t /*modifiers*/, bool /*down*/, bool /*repeat*/)
		{
		}
		// Runs an entry of the host's menu, for the test format's menu plugin. False if the host says no or nothing.
		virtual bool performHostMenuAction(uint32_t /*action*/) { return false; }
		// The host's menu for a parameter: fills up to count entries and returns how many there are, and its entries,
		// popup and popup with plugin entries, for the host menu test plugin.
		virtual uint32_t hostMenuPopulate(uint32_t /*parameter*/, HostMenuItem* /*items*/, uint32_t /*count*/)
		{
			return 0;
		}
		virtual bool hostMenuCanPopup() { return false; }
		virtual bool hostMenuPopup(uint32_t /*parameter*/, int32_t /*x*/, int32_t /*y*/) { return false; }
		virtual uint32_t hostMenuPopUpWith(uint32_t /*parameter*/, int32_t /*x*/, int32_t /*y*/) { return 0; }
		virtual bool hostMenuPerform(uint32_t /*parameter*/, uint32_t /*action*/) { return false; }
		// Fills the engine's answer ring with answers to a block of long ago, for the test format's flood plugin, until
		// the engine closes the connection.
		virtual void floodAnswers() {}
		// The plugin's state changed without a parameter change.
		virtual void requestStateDirty() {}
		// The host calls Plugin::onMainThread soon.
		virtual void requestCallback() {}
		// The host processes the plugin again; the engine hears of it with the answer to its next block.
		virtual void requestProcess() {}
	};

	struct ProcessBlock
	{
		const float* const* inputs = nullptr; // nullptr for plugins without an audio input
		float* const* outputs = nullptr;
		uint32_t inputChannels = 0;
		uint32_t outputChannels = 0;
		// The side-chain input bus, for the side-chain test plugins: nullptr if the host connected none.
		const float* const* sidechain = nullptr;
		uint32_t sidechainChannels = 0;
		uint32_t frames = 0;
		int64_t position = 0; // of the first frame in the project, in samples, for the ARA test plugin
		bool playing = false; // the transport, for the same
		const EventInput* events = nullptr;
		EventOutput* outEvents = nullptr;
	};

	struct Descriptor
	{
		const char* id = "";
		const char* name = "";
		const char* description = "";
		bool instrument = false; // an instrument has a note input and no audio input
		bool analyzer = false;   // an analyzer has the analyzer feature alone, without audio-effect
		bool sidechain = false;  // has a side-chain input port
		bool lowLatency = false; // has a low-latency mode
		// The ARA test plugin's ARA::ARAFactory; the others have none.
		const void* (*araFactory)() = nullptr;
	};

	constexpr uint32_t g_channels = 2; // every test plugin has stereo ports

	// A factory preset of a test plugin, as the CLAP preset discovery factory and the test format offer it.
	struct Preset
	{
		const char* name = "";
		const char* key = "";
		const char* category = "";
		bool factory = true;
	};

	class TestPlugin
	{
	public:
		explicit TestPlugin(std::vector<ParamInfo> params);
		virtual ~TestPlugin() = default;
		TestPlugin(const TestPlugin&) = delete;
		TestPlugin& operator=(const TestPlugin&) = delete;
		TestPlugin(TestPlugin&&) = delete;
		TestPlugin& operator=(TestPlugin&&) = delete;

		const std::vector<ParamInfo>& params() const { return m_params; }
		const ParamInfo* findParam(uint32_t id) const;
		bool paramValue(uint32_t id, double& value) const;
		// The name of the plugin's first note input port.
		virtual std::string notePortName() const { return "Notes"; }
		// Sets a parameter from any thread: the main thread while inactive, the audio thread while active. The value
		// is clamped to the parameter's range. Must not allocate.
		void setParam(uint32_t id, double value);

		// Text for a value, written to text (at most size bytes including the terminating zero).
		virtual bool valueToText(uint32_t id, double value, char* text, size_t size) const;
		bool textToValue(uint32_t id, const char* text, double& value) const;

		// Main thread. activate may allocate; process must not.
		virtual void activate(double sampleRate, uint32_t maxFrames);
		virtual void deactivate() {}
		virtual void resetState() {}
		// Handles the events at their sample offsets and renders the audio between them.
		virtual void process(const ProcessBlock& block);
		virtual uint32_t latency() const { return 0; }
		// Main thread, while inactive: the low-latency mode, for the next activate.
		void setLowLatency(bool enabled) { m_lowLatency = enabled; }
		bool lowLatency() const { return m_lowLatency; }
		// How long the output can go on after the input ends, at most: 0 for none.
		virtual double tailSeconds() const { return 0.0; }

		// State as bytes. The default saves every parameter value; loading sets them through setParam.
		virtual std::vector<uint8_t> saveState() const;
		virtual bool loadState(const uint8_t* data, size_t size);
		// Built-in presets: none unless a plugin defines them.
		virtual std::vector<Preset> presets() const { return {}; }
		virtual bool loadPreset(std::string_view /*key*/) { return false; }
		// Main thread: called when the host answered requestCallback. The test format's wrappers call it.
		virtual void onMainThread() {}
		// Main thread: the host's menu popup closed, with one of the plugin's own entries chosen or not.
		virtual void hostMenuClosed(uint32_t /*popup*/, bool /*chosen*/, uint32_t /*action*/) {}
		// Main thread: the host shows the editor (CLAP only).
		virtual void editorShown() {}
		// Main thread: binds the ARA test plugin to an ARA document controller; returns its
		// ARA::ARAPlugInExtensionInstance.
		virtual const void* bindToAra(void* /*controller*/, int32_t /*knownRoles*/, int32_t /*assignedRoles*/)
		{
			return nullptr;
		}

	protected:
		// Renders frames [from, to) of the block.
		virtual void render(const ProcessBlock& block, uint32_t from, uint32_t to);
		virtual void handleEvent(const Event& event);
		// Called after a parameter value changed, on the thread that changed it.
		virtual void paramChanged(uint32_t /*id*/, double /*value*/) {}
		// The parameter infos, which a plugin may change on its main thread (test format only).
		std::vector<ParamInfo>& mutableParams() { return m_params; }
		double sampleRate() const { return m_sampleRate; }

	private:
		struct ActiveRamp
		{
			uint32_t param = 0;
			double start = 0.0;
			double target = 0.0;
			uint32_t startFrame = 0;
			uint32_t endFrame = 0;
			bool active = false;
		};

		void renderWithRamps(const ProcessBlock& block, uint32_t from, uint32_t to);
		void applyRamps(uint32_t frame);
		void finishRamps(uint32_t frame);
		void startRamp(const Event& event);

		std::vector<ParamInfo> m_params;
		std::vector<std::atomic<double>> m_values;
		std::vector<ActiveRamp> m_ramps;
		size_t m_activeRamps = 0;
		double m_sampleRate = 48000.0;
		bool m_lowLatency = false;
	};

	// Each plugin's source file defines these two; the format wrapper calls them.
	const Descriptor& pluginDescriptor();
	std::unique_ptr<TestPlugin> createPlugin(Host& host);

	// Crashes the process with an access violation (not an abort, which shows a dialog in Windows debug builds).
	[[noreturn]] void crashNow();
	// Never returns, without using the CPU.
	[[noreturn]] void hangNow();
}
