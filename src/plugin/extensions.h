// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/events.h"
#include "plugin/plugin.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// The extensions of the GNUbase plugin API (docs/plugin-api.md). Plugin extensions are implemented by plugins and
// looked up with extension<Ext>(plugin); host extensions are implemented by hosts and looked up with
// extension<Ext>(host). The thread tags are explained in plugin.h.
//
// One class often implements several extensions, so every extension's method names are unique across all extensions:
// they carry the extension's name (audioPortCount, paramCount, saveState, guiShow).
namespace gnubase::plugin
{
	// ---- Audio ports ----

	enum class ChannelLayout : uint8_t
	{
		Other, // channelCount channels without a defined order
		Mono,
		Stereo,
		Surround,  // AudioPortInfo::speakers says which
		Ambisonic, // ACN order, SN3D normalization
	};

	struct AudioPortInfo
	{
		enum Flags : uint8_t
		{
			Main = 1,     // the main input or output; other inputs are side-chain inputs, other outputs auxiliary ones
			Optional = 2, // the plugin works when the host leaves it unconnected (inactive)
		};

		uint32_t id = 0; // stable
		std::string name;
		uint32_t channelCount = 0;
		ChannelLayout layout = ChannelLayout::Other;
		uint64_t speakers = 0; // Surround: one bit per speaker, in the order of WAVE_FORMAT_EXTENSIBLE
		uint32_t flags = 0;
	};

	class AudioPorts
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.audio-ports"; }

		// [main]
		virtual uint32_t audioPortCount(bool input) const = 0;
		virtual bool audioPortInfo(bool input, uint32_t index, AudioPortInfo& info) const = 0;

	protected:
		~AudioPorts() = default;
	};

	// A layout the host asks for, e.g. a surround layout for a plugin that adapts to its channel.
	struct AudioPortRequest
	{
		bool input = false;
		uint32_t index = 0;
		uint32_t channelCount = 0;
		ChannelLayout layout = ChannelLayout::Other;
		uint64_t speakers = 0;
	};

	class ConfigurableAudioPorts
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.configurable-audio-ports"; }

		// [main, inactive] Applies all requests or none.
		virtual bool applyAudioPortRequests(const std::vector<AudioPortRequest>& requests) = 0;

	protected:
		~ConfigurableAudioPorts() = default;
	};

	class AudioPortsActivation
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.audio-ports-activation"; }

		// [main] Whether setAudioPortActiveWhileProcessing works. VST3's activateBus doesn't (setup state only); CLAP
		// plugins say so themselves.
		virtual bool audioPortsActivatableWhileProcessing() const = 0;

		// [main, inactive] Turns a port on or off, e.g. a side-chain input or the unused outputs of a multi-output
		// instrument. An inactive port gets an AudioBuffer without channels. Without the [audio] path below, switching
		// a port of an active plugin means a restart.
		virtual bool setAudioPortActive(bool input, uint32_t index, bool active) = 0;

		// [audio] Only if audioPortsActivatableWhileProcessing(): the same between two blocks, without a restart, so a
		// side-chain can be switched during playback. The port keeps its channels in the block; while it is off, the
		// host passes silence with the constant mask set, and the plugin ignores it.
		virtual bool setAudioPortActiveWhileProcessing(bool input, uint32_t index, bool active) noexcept = 0;

	protected:
		~AudioPortsActivation() = default;
	};

	class HostAudioPorts
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-audio-ports"; }

		// [main] The ports changed; the host reads them again. Only while inactive, or after requestRestart().
		virtual void rescanAudioPorts() = 0;

	protected:
		~HostAudioPorts() = default;
	};

	// ---- Note ports ----

	struct NotePortInfo
	{
		// How a note port wants its events. The engine always sends notes; the adapters convert them to MIDI where a
		// plugin wants MIDI, with the same helper for every format.
		enum Dialect : uint8_t
		{
			Notes = 1,   // NoteOn, NoteOff, NoteChoke, NoteExpression
			Midi = 2,    // MIDI 1.0
			MidiMpe = 4, // MIDI 1.0 with MPE
			Midi2 = 8,   // MIDI 2.0 universal MIDI packets
		};

		uint32_t id = 0;
		std::string name;
		uint32_t dialects = 0; // Dialect bits
		Dialect preferred = Notes;
	};

	class NotePorts
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.note-ports"; }

		// [main]
		virtual uint32_t notePortCount(bool input) const = 0;
		virtual bool notePortInfo(bool input, uint32_t index, NotePortInfo& info) const = 0;

	protected:
		~NotePorts() = default;
	};

	class HostNotePorts
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-note-ports"; }

		enum Rescan : uint8_t
		{
			Names = 1, // only names changed: any time
			All = 2,   // ports, ids or dialects changed: only while inactive, or after requestRestart()
		};

		// [main] The note ports changed; the host reads them again.
		virtual void rescanNotePorts(uint32_t what) = 0;

	protected:
		~HostNotePorts() = default;
	};

	// ---- Parameters ----

	struct ParamInfo
	{
		enum Flags : uint16_t
		{
			Stepped = 1, // stepCount + 1 values from minimum to maximum, see stepCount
			Periodic = 2,
			Hidden = 4,
			ReadOnly = 8, // the plugin sets it, e.g. a gain reduction meter
			Bypass = 16,  // the plugin's own bypass: 0 off, 1 on
			Automatable = 32,
			AutomatablePerNote = 64, // a ParamValue event that names a note changes only its voices
			Modulatable = 128,       // takes ParamMod events
			ModulatablePerNote = 256,
			Enum = 512,             // Stepped, and every value has a name (paramValueToText)
			RequiresProcess = 1024, // a change only takes effect in process(), not in flush()
			File = 2048, // a file: the value is the 32-bit FNV-1a hash of its path, the text is the path (LV2 patch:)
		};

		uint32_t id = 0; // stable across versions of the plugin; what events, automation and saved projects use
		uint32_t flags = 0;
		std::string name;
		std::string module; // the group the parameter belongs to, as a path: "Oscillators/Osc 1"
		std::string unit;   // the unit of its values, e.g. "dB"; empty for plain numbers
		double minimum = 0.0;
		double maximum = 1.0;
		double defaultValue = 0.0;
		// Stepped: the values are minimum + k * (maximum - minimum) / stepCount for k from 0 to stepCount. A CLAP
		// stepped parameter from 0 to 4 has the step count 4; a VST3 one with the step count 4 has the range 0 to 1
		// and the values 0, 0.25, ... 1. 0 for parameters that aren't stepped.
		uint32_t stepCount = 0;
	};

	// Values are plain values in the parameter's range. Formats whose values are normalized (VST3, FST) declare the
	// range 0 to 1 for every parameter, stepped ones included, so automation is stored as the format's own values.
	class Params
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.params"; }

		// [main]
		virtual uint32_t paramCount() const = 0;
		virtual bool paramInfo(uint32_t index, ParamInfo& info) const = 0;
		virtual bool paramValue(uint32_t param, double& value) const = 0;
		virtual bool paramValueToText(uint32_t param, double value, std::string& text) const = 0;
		virtual bool paramTextToValue(uint32_t param, std::string_view text, double& value) const = 0;
		// [main] Whether consecutive ParamValue events of one parameter are linear segments that the plugin
		// interpolates between, as VST3's parameter queues are. The host then sends automation ramps as breakpoints
		// (the segment's start and end) instead of sampled values; other formats get sampled values.
		virtual bool paramChangesInterpolated() const = 0;

		// [main while not processing, audio while processing] Applies parameter events without processing audio,
		// and reports the plugin's own changes and gestures, like process() does.
		virtual void flushParams(const EventList& in, EventList& out) noexcept = 0;

	protected:
		~Params() = default;
	};

	// Whether the plugin's last value or text conversion got no answer (e.g. its host process timed out or is gone),
	// rather than a value the plugin doesn't convert. Plugin processes provide it; plugins in process answer in time.
	class ParamTextQuery
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.param-text-query"; }

		// [main]
		virtual bool paramTextUnanswered() const noexcept = 0;

	protected:
		~ParamTextQuery() = default;
	};

	class HostParams
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-params"; }

		enum Rescan : uint8_t
		{
			Values = 1, // values changed, e.g. after a preset was loaded
			Text = 2,   // valueToText gives other texts
			Info = 4,   // names, modules or flags changed
			All = 8,    // parameters were added or removed, or ranges changed: only while inactive
		};

		// [main]
		virtual void rescanParams(uint32_t what) = 0;
		// [any] Call Params::flushParams soon, or process the plugin: it has changes to report.
		virtual void requestParamFlush() = 0;

	protected:
		~HostParams() = default;
	};

	// ---- State and presets ----

	enum class StateContext : uint8_t
	{
		Project,   // saving or loading a project
		Preset,    // a preset: no project-specific data such as sample paths that depend on the project
		Duplicate, // copying the plugin to another slot
	};

	// The state is the format's own preset file: a .vstpreset for VST3, an .aupreset for AU, a state blob for CLAP,
	// Turtle for LV2, an .fxb with all programs or an .fxp for FST. DAWproject stores it as it is (#72).
	class State
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.state"; }

		// [main]
		virtual bool saveState(std::vector<uint8_t>& data, StateContext context) = 0;
		virtual bool loadState(const uint8_t* data, size_t size, StateContext context) = 0;

	protected:
		~State() = default;
	};

	class HostState
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-state"; }

		// [main] The state changed in a way parameters don't show, e.g. a sample was loaded in the editor.
		virtual void markStateDirty() = 0;

	protected:
		~HostState() = default;
	};

	struct PresetInfo
	{
		enum Flags : uint8_t
		{
			Factory = 1,
			User = 2,
			Favorite = 4,
		};

		std::string name;
		std::string location; // a file path, or empty for presets inside the plugin
		std::string key;      // the preset within its location: a program number, a CLAP load key, an LV2 URI
		std::string category;
		uint32_t flags = 0;
	};

	class Presets
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.presets"; }

		// [main] The presets the plugin knows about: its programs and the files in its format's preset folders.
		virtual std::vector<PresetInfo> presets() = 0;
		// [main] Loads one. Changed parameters are reported through HostParams::rescanParams.
		virtual bool loadPreset(const PresetInfo& preset) = 0;

	protected:
		~Presets() = default;
	};

	// ---- Latency, tail, rendering ----

	// The most frames of latency a plugin can have: 2^23, just under three minutes at 48 kHz and 44 seconds at 192 kHz,
	// far beyond the few seconds of the longest look-ahead and linear-phase plugins. A larger number is a bug of the
	// plugin or of its host process, or garbage, and the plugin is not activated with it: the engine sizes the delay
	// lines that compensate a latency by it, so the number must not be able to exhaust the memory or wrap a size.
	inline constexpr uint32_t g_maxPluginLatency = uint32_t{1} << 23;

	class Latency
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.latency"; }

		// [main, active] The frames of delay the plugin adds to its outputs, g_maxPluginLatency at most.
		virtual uint32_t latency() const = 0;

	protected:
		~Latency() = default;
	};

	class HostLatency
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-latency"; }

		// [main] The latency changed. The host reads it again when it activates the plugin the next time, so a
		// plugin that changes it while active also calls Host::requestRestart.
		virtual void latencyChanged() = 0;

	protected:
		~HostLatency() = default;
	};

	inline constexpr uint32_t g_infiniteTail = 0xffffffff;

	class Tail
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.tail"; }

		// [main, audio] How many frames the plugin keeps sounding after its inputs went quiet, or g_infiniteTail.
		virtual uint32_t tail() const noexcept = 0;

	protected:
		~Tail() = default;
	};

	class HostTail
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-tail"; }

		// [main] The tail changed; the host reads it again. A remote plugin's proxy caches the tail, so a plugin that
		// doesn't call this keeps its old one.
		virtual void tailChanged() = 0;

	protected:
		~HostTail() = default;
	};

	class Render
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.render"; }

		// [main] The plugin depends on real time, e.g. hardware: offline and prefetch blocks must come in real time.
		virtual bool hasHardRealtimeRequirement() const = 0;

	protected:
		~Render() = default;
	};

	// ---- Notes ----

	struct NoteName
	{
		std::string name;
		int16_t port = -1;
		int16_t channel = -1;
		int16_t key = -1;
	};

	class NoteNames
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.note-names"; }

		// [main] Names of keys, e.g. of a drum kit.
		virtual std::vector<NoteName> noteNames() = 0;

	protected:
		~NoteNames() = default;
	};

	class HostNoteNames
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-note-names"; }

		// [main] The names changed, e.g. with a kit chosen in the plugin's editor; the host reads them again. A loaded
		// preset or state and a parameter rescan need no call: the host reads the names after those anyway.
		virtual void noteNamesChanged() = 0;

	protected:
		~HostNoteNames() = default;
	};

	struct KeySwitch
	{
		std::string name; // the articulation it plays, e.g. "Staccato"
		int16_t key = 0;  // 0-127
	};

	// GNUbase extension: the key switches of an instrument's loaded preset, the keys that switch it to another
	// articulation, so that Import Key Switches (reference manual p. 1284) makes an articulation map of them.
	class KeySwitches
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.key-switches"; }

		// [main] The key switches in the order the instrument lists them; none without a preset that has some.
		virtual std::vector<KeySwitch> keySwitches() = 0;

	protected:
		~KeySwitches() = default;
	};

	// One per-note expression a plugin plays, a common one or its own (#1516).
	struct NoteExpressionInfo
	{
		enum Flags : uint8_t
		{
			Bipolar = 1,  // centered, such as a pan
			OneShot = 2,  // taken once for a note, at its start
			Absolute = 4, // replaces the sound's own value; otherwise it is an offset to it
		};

		uint32_t id = 0;       // Event::expression: expressionId() or from g_firstPluginExpression on
		std::string name;      // e.g. "Brightness"
		std::string shortName; // e.g. "Bright"; empty for none
		std::string unit;      // of the values as the plugin shows them, e.g. "dB"; empty for none
		double minValue = 0.0; // the range and default of Event::value
		double maxValue = 1.0;
		double defaultValue = 0.0;
		uint32_t stepCount = 0; // stepCount + 1 values from minimum to maximum; 0: continuous
		uint32_t flags = 0;
	};

	// The per-note expressions a plugin plays, with their names and ranges. A plugin without the extension doesn't
	// say: it gets the common ones and ignores what it doesn't know.
	class NoteExpressions
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.note-expressions"; }

		// [main] The expressions of a channel (0-15) of a note input port, in the plugin's order. They may change with
		// the preset.
		virtual std::vector<NoteExpressionInfo> noteExpressions(uint32_t port, uint32_t channel) = 0;

	protected:
		~NoteExpressions() = default;
	};

	// ---- Voices ----

	struct VoiceInfo
	{
		enum Flags : uint8_t
		{
			OverlappingNotes = 1, // the plugin plays several voices on one key and channel, told apart by note id
		};

		uint32_t voiceCount = 0;    // the voices the plugin plays at most now, e.g. 1 in mono mode
		uint32_t voiceCapacity = 0; // the most it can play
		uint32_t flags = 0;
	};

	// How many voices a plugin plays, so per-note modulators (pp. 1049-1077) and expressions know what to address.
	class Voices
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.voices"; }

		// [main, active]
		virtual bool voiceInfo(VoiceInfo& info) const = 0;

	protected:
		~Voices() = default;
	};

	class HostVoices
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-voices"; }

		// [main] The voice info changed; the host reads it again.
		virtual void voiceInfoChanged() = 0;

	protected:
		~HostVoices() = default;
	};

	// ---- Editors ----

	enum class WindowApi : uint8_t
	{
		Win32,   // HWND in handle
		Cocoa,   // NSView* in handle
		X11,     // Window in handle
		Wayland, // wl_surface* in handle, or WindowHandle::exported, which names a window of another process
	};

	// A window of the plugin host process, or of GNUbase for guiSetTransient. Native handles are 64 bits in every
	// process. A Wayland window of another process is named by its xdg-foreign handle, a string, which links it to a
	// native Wayland window only: an XWayland window can't be linked to a Wayland one.
	struct WindowHandle
	{
		WindowApi api = WindowApi::Win32;
		uint64_t handle = 0;  // Win32, Cocoa, X11, and a Wayland window of the same process (wl_surface*)
		std::string exported; // Wayland, another process: the handle from xdg-foreign's export
	};

	// A key press in an editor, for GNUbase's key commands.
	struct KeyEvent
	{
		enum Modifiers : uint8_t
		{
			Shift = 1,
			Control = 2,
			Alt = 4,     // Option on macOS
			Command = 8, // Command on macOS, the Windows key, Super on Linux
		};

		uint32_t scancode = 0;  // USB HID keyboard usage, layout independent: the values of SDL's scancodes
		uint32_t character = 0; // the Unicode character the key produced, 0 for none
		uint32_t modifiers = 0;
		bool down = true;
		bool repeat = false;
	};

	class Gui
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.gui"; }

		// [main] Embedded editors go into a window of the host process (guiSetParent); floating ones open their own.
		virtual bool guiIsApiSupported(WindowApi api, bool floating) const = 0;
		virtual bool guiCreate(WindowApi api, bool floating) = 0;
		virtual void guiDestroy() = 0;
		virtual bool guiSetScale(double scale) = 0; // false: the plugin follows the OS scale itself
		virtual bool guiSize(uint32_t& width, uint32_t& height) const = 0;
		virtual bool guiCanResize() const = 0;
		virtual bool guiAdjustSize(uint32_t& width, uint32_t& height) const = 0; // to the nearest size the editor takes
		virtual bool guiSetSize(uint32_t width, uint32_t height) = 0;
		virtual bool guiSetParent(const WindowHandle& parent) = 0;
		// Floating: stay in front of this window. Of a plugin in a host process also for an embedded editor on Wayland,
		// whose frame then does.
		virtual bool guiSetTransient(const WindowHandle& owner) = 0;
		virtual bool guiShow() = 0;
		virtual bool guiHide() = 0;

	protected:
		~Gui() = default;
	};

	class HostGui
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-gui"; }

		// [main]
		virtual bool guiRequestResize(uint32_t width, uint32_t height) = 0;
		virtual bool guiRequestShow() = 0;
		virtual bool guiRequestHide() = 0;
		virtual void guiClosed(bool destroyed) = 0; // the user closed a floating editor
		// A key press or release the editor didn't handle. The host runs the key command bound to it, so space starts
		// playback while an editor has the focus.
		virtual void guiKeyUnhandled(const KeyEvent& key) = 0;
		// The outer rectangle of the editor's frame window on the desktop, in its pixels, when the user or the system
		// moved or resized it (docs/features/plugin-editor-windows.md). A host process reports it; only the engine's
		// HostGui receives it, and a plugin doesn't ask for it.
		virtual void guiFrameMoved(int32_t /*x*/, int32_t /*y*/, uint32_t /*width*/, uint32_t /*height*/) {}
		// A mouse button went down in a window of the editor's frame or of its view, as a click into the editor is:
		// GNUbase closes the menus its editor header has open, which a click outside them closes (#69). A host process
		// reports it; only the engine's HostGui receives it, and a plugin doesn't ask for it.
		virtual void guiFramePressed() {}

	protected:
		~HostGui() = default;
	};

	// The pixels of a plugin's editor: rows from the top, 4 bytes per pixel (red, green, blue, an alpha of 255).
	struct EditorImage
	{
		uint32_t width = 0;
		uint32_t height = 0;
		std::vector<uint8_t> pixels;
	};

	// A picture of the plugin's editor in its frame window. Plugin processes provide it, as the frame is theirs; a
	// plugin itself doesn't.
	class GuiCapture
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.gui-capture"; }

		// [main] False with the reason: no editor is open, it has no frame window (a floating one) or is hidden.
		virtual bool guiCapture(EditorImage& image, std::string& error) const = 0;

	protected:
		~GuiCapture() = default;
	};

	// An area of the desktop, in its pixels, which are points on macOS: where an editor's frame window shows, its outer
	// rectangle, or the area it is docked over.
	struct EditorArea
	{
		int32_t x = 0;
		int32_t y = 0;
		uint32_t width = 0;
		uint32_t height = 0;
		uint64_t window = 0; // on X11: the window the area to dock over is in, by its id

		bool operator==(const EditorArea& other) const
		{
			return x == other.x && y == other.y && width == other.width && height == other.height &&
				window == other.window;
		}
	};

	// Lets the plugin's editor show inside another window, such as GNUbase's lower zone: its frame window covers an
	// area of it. On X11 it becomes a child of that window; on Windows it can't, as the processes' input queues would
	// be tied together. Plugin processes provide it, as the frame is theirs; a plugin itself doesn't.
	class GuiDock
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.gui-dock"; }

		// [main] Puts the frame of the open editor over the area, without a title bar or borders, and gives an editor
		// that can be resized that size; with null it is a window of its own again. False: no editor is open, or it
		// has no frame that can (a floating editor, or a system without).
		virtual bool guiDock(const EditorArea* area) = 0;

	protected:
		~GuiDock() = default;
	};

	// The frame window of an editor in the plugin's host process (docs/features/plugin-editor-windows.md): the
	// per-plugin setting Allow Window to be Resized (reference manual pp. 565, 988) and the frame's bounds for
	// GNUbase's editor header. Plugin processes provide it; a plugin itself doesn't.
	class GuiFrame
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.gui-frame"; }

		// [main] Runs the editor without per-monitor DPI awareness, so that the OS scales its frame as a whole, also
		// when the editor would take a scale: Allow Window to be Resized (reference manual p. 565), before the editor
		// is created or shown. False if the plugin process can't.
		virtual bool guiSetAllowWindowResize(bool allow) = 0;
		// [main] The frame window's outer rectangle on the desktop, in its pixels. False without a frame window: a
		// floating editor, or a system without frames.
		virtual bool guiFrameBounds(EditorArea& bounds) const = 0;

	protected:
		~GuiFrame() = default;
	};

	// ---- Timers and file descriptors ----

	// A periodic timer or a file descriptor watch the plugin asks its host for: CLAP's timer-support and
	// posix-fd-support. The host process's main thread serves them; they never cross to the engine.
	enum FileDescriptorFlags : uint8_t
	{
		FileDescriptorRead = 1,
		FileDescriptorWrite = 2,
		FileDescriptorError = 4, // reported only: a watch asks for Read or Write
	};

	// The callbacks for what the plugin registered with HostTimers and HostFileDescriptors.
	class Timers
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.timers"; }

		// [main] The host's timer with this id fired.
		virtual void timerFired(uint32_t timerId) noexcept = 0;

	protected:
		~Timers() = default;
	};

	class HostTimers
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-timers"; }

		// [main] A periodic timer, in milliseconds; the host may make the period longer. Returns the timer's id, or 0.
		virtual uint32_t registerTimer(uint32_t periodMs) = 0;
		virtual bool unregisterTimer(uint32_t timerId) = 0;

	protected:
		~HostTimers() = default;
	};

	class FileDescriptors
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.file-descriptors"; }

		// [main] A watched file descriptor is ready, level-triggered: it stays ready until the plugin reads or writes
		// it.
		virtual void fileDescriptorReady(int fd, uint32_t flags) noexcept = 0;

	protected:
		~FileDescriptors() = default;
	};

	class HostFileDescriptors
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-file-descriptors"; }

		// [main, POSIX] The file descriptor watches. registerFileDescriptor returns false where the host can't watch
		// them, e.g. on Windows.
		virtual bool registerFileDescriptor(int fd, uint32_t flags) = 0;
		virtual bool modifyFileDescriptor(int fd, uint32_t flags) = 0;
		virtual bool unregisterFileDescriptor(int fd) = 0;

	protected:
		~HostFileDescriptors() = default;
	};

	// ---- Remote controls and context menus ----

	inline constexpr uint32_t g_noParam = 0xffffffff;

	// A page of eight parameters for hardware controllers and the editor's focus controls.
	struct RemoteControlsPage
	{
		std::string section;
		std::string name;
		uint32_t pageId = 0;
		bool forPreset = false;           // a page of this preset rather than of the device
		std::array<uint32_t, 8> params{}; // parameter ids; g_noParam for an unused control
	};

	class RemoteControls
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.remote-controls"; }

		// [main]
		virtual std::vector<RemoteControlsPage> remoteControlsPages() = 0;

	protected:
		~RemoteControls() = default;
	};

	struct MenuItem
	{
		enum class Kind : uint8_t
		{
			Entry,
			Separator,
			BeginSubmenu,
			EndSubmenu,
		};

		Kind kind = Kind::Entry;
		uint32_t action = 0;
		std::string label;
		bool enabled = true;
		bool checked = false;
	};

	class ContextMenu
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.context-menu"; }

		// [main] The plugin's entries for its whole editor (param = g_noParam) or one parameter. GNUbase shows them in
		// its own menus, e.g. the editor's functions menu and a parameter's context menu.
		virtual bool populateContextMenu(uint32_t param, std::vector<MenuItem>& items) = 0;
		virtual bool performContextMenuAction(uint32_t param, uint32_t action) = 0;

	protected:
		~ContextMenu() = default;
	};

	// The other way round: the plugin's editor shows GNUbase's menu for one of its parameters (automation, MIDI learn,
	// remote controls) when the user right-clicks a knob. VST3's IComponentHandler3, CLAP's host context menu.
	class HostContextMenu
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-context-menu"; }

		// [main] GNUbase's entries for the parameter (or the whole plugin: g_noParam), for a plugin that builds the
		// menu itself, and running one of them.
		virtual bool populateHostContextMenu(uint32_t param, std::vector<MenuItem>& items) = 0;
		virtual bool performHostContextMenuAction(uint32_t param, uint32_t action) = 0;
		// [main] Or GNUbase shows the menu itself, at a position in the editor's window, in its pixels.
		virtual bool hostContextMenuCanPopup() const = 0;
		virtual bool hostContextMenuPopup(uint32_t param, int32_t x, int32_t y) = 0;

	protected:
		~HostContextMenu() = default;
	};

	// GNUbase's menu with entries of the plugin's own, for editors that add theirs to the host's menu and let the host
	// show it. The plugin hears through MenuPopup which one the user chose.
	class HostMenuPopup
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-menu-popup"; }

		// [main] Shows GNUbase's entries for the parameter (or the whole plugin: g_noParam) and `items` below them, at
		// a position in the editor's window, in its pixels. Submenus in `items` are balanced, labels are valid UTF-8,
		// and neither the items nor a label's bytes are more than 1024. Returns at once, without waiting for the user:
		// the popup's id, which is never 0 and which no other popup of this plugin gets, or 0 if GNUbase shows none,
		// and then a popup that is still open stays. A plugin has one popup at a time: a new one replaces it, also one
		// without entries of the plugin (HostContextMenu::hostContextMenuPopup), and closing the editor closes it. The
		// plugin then ignores what it hears of the old one.
		virtual uint32_t popUpHostMenu(uint32_t param, const std::vector<MenuItem>& items, int32_t x, int32_t y) = 0;

	protected:
		~HostMenuPopup() = default;
	};

	class MenuPopup
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.menu-popup"; }

		// [main] The popup closed, never from inside popUpHostMenu. `chosen` says that the user chose one of the
		// plugin's entries, with that action; GNUbase runs its own entries itself and then only reports the closing.
		// The plugin ignores the id of a popup that isn't its current one.
		virtual void hostMenuClosed(uint32_t popup, bool chosen, uint32_t action) noexcept = 0;

	protected:
		~MenuPopup() = default;
	};

	// ---- What the host tells the plugin ----

	class ThreadCheck
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.thread-check"; }

		// [any]
		virtual bool isMainThread() const noexcept = 0;
		virtual bool isAudioThread() const noexcept = 0;

	protected:
		~ThreadCheck() = default;
	};

	struct TrackInfo
	{
		std::string name;
		uint32_t color = 0; // 0xRRGGBB
		uint32_t channelCount = 0;
		bool bus = false; // an input, output or group bus rather than a track
	};

	class HostTrackInfo
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-track-info"; }

		// [main] The channel the plugin is inserted in.
		virtual bool trackInfo(TrackInfo& info) const = 0;

	protected:
		~HostTrackInfo() = default;
	};

	class TrackInfoListener
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.track-info-listener"; }

		// [main] The channel's name, color or channel count changed; the plugin reads HostTrackInfo again.
		virtual void trackInfoChanged() = 0;

	protected:
		~TrackInfoListener() = default;
	};

	// ---- GNUbase extensions: beyond what any one format defines ----

	// A low-latency mode for playing live: the plugin turns off look-ahead and similar features, so its latency
	// drops. The engine turns it on for plugins on live paths while latency is constrained (reference manual p. 994).
	// It is the host's switch on top of the plugin's own setting, if it has one: turned off, the plugin is as the user
	// had it, and so is an instance that loads a state saved while it was on.
	class LowLatency
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.low-latency"; }

		// [main, inactive] Turns the mode on or off; false if the plugin refuses and stays in the mode it is in. The
		// latency is read again on activation.
		virtual bool setLowLatency(bool enabled) = 0;
		// [main] Whether the host turned the mode on.
		virtual bool lowLatency() const = 0;

	protected:
		~LowLatency() = default;
	};

	// The audio that a plugin edits as a whole: a file the host process can read.
	struct AudioSource
	{
		std::string id;   // stable, as the plugin's saved edits refer to it
		std::string name; // for the user
		std::string path; // in any format GNUbase reads: a clip's original file or a rendered one
		double sampleRate = 0.0;
		uint32_t channelCount = 0;
		uint64_t frames = 0;
	};

	// Musical context that a plugin with random access to audio sees (ARA 2): the project's tempo map, bar
	// signatures, key signatures, chords and tuning, in song time. A tempo entry or a bar signature has its position
	// in seconds (the tempo map) or in quarter notes; a key signature and a chord take effect from their quarter
	// position.
	struct MusicalTempoEntry
	{
		double seconds = 0.0;
		double quarters = 0.0;

		bool operator==(const MusicalTempoEntry& other) const
		{
			return seconds == other.seconds && quarters == other.quarters;
		}
	};

	struct MusicalBarSignature
	{
		int32_t numerator = 4;
		int32_t denominator = 4;
		double quarters = 0.0;

		bool operator==(const MusicalBarSignature& other) const
		{
			return numerator == other.numerator && denominator == other.denominator && quarters == other.quarters;
		}
	};

	struct MusicalKeySignature
	{
		int32_t root = 0; // circle of fifths, 0 is C
		std::array<uint8_t, 12> intervals{};
		double quarters = 0.0;

		bool operator==(const MusicalKeySignature& other) const
		{
			return root == other.root && intervals == other.intervals && quarters == other.quarters;
		}
	};

	struct MusicalChord
	{
		int32_t root = 0; // circle of fifths, 0 is C
		int32_t bass = 0; // circle of fifths
		std::array<uint8_t, 12> intervals{};
		std::string name;
		double quarters = 0.0;

		bool operator==(const MusicalChord& other) const
		{
			return root == other.root && bass == other.bass && intervals == other.intervals && name == other.name &&
				quarters == other.quarters;
		}
	};

	struct MusicalContent
	{
		std::vector<MusicalTempoEntry> tempo; // at least two entries, from quarter 0
		std::vector<MusicalBarSignature> bars;
		std::vector<MusicalKeySignature> keys;
		std::vector<MusicalChord> chords;
		float concertPitch = 440.0f;
		// The project time in seconds where the audio's first frame plays: the clip's place in the project, so that
		// the musical context lines up with the audio where the event plays it.
		double startSeconds = 0.0;
		// The same for each of a plugin's several audio sources, in their order. Empty for a plugin with one, which
		// plays at startSeconds.
		std::vector<double> places;

		bool operator==(const MusicalContent& other) const
		{
			return tempo == other.tempo && bars == other.bars && keys == other.keys && chords == other.chords &&
				concertPitch == other.concertPitch && startSeconds == other.startSeconds && places == other.places;
		}
		bool operator!=(const MusicalContent& other) const { return !(*this == other); }
	};

	// What a plugin with random access to audio asks of the host's transport (ARA 2's playback controller).
	enum class PlaybackAction : uint8_t
	{
		Start,
		Stop,
		SetPosition,
		SetCycleRange,
		EnableCycle,
	};

	struct PlaybackRequest
	{
		PlaybackAction action = PlaybackAction::Stop;
		double position = 0.0; // seconds: SetPosition's position, or SetCycleRange's start
		double duration = 0.0; // seconds: SetCycleRange's duration
		bool enable = false;   // EnableCycle's state
	};

	class HostPlayback
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.host-playback"; }

		// [main] The plugin asks the host to start or stop playback, locate, or change the cycle range.
		virtual void playbackRequest(const PlaybackRequest& request) = 0;

	protected:
		~HostPlayback() = default;
	};

	// The most audio sources that one plugin gets.
	inline constexpr uint32_t g_maxAudioSources = 1024;

	// The descriptor feature of plugins with RandomAccess, which is CLAP's name for ARA.
	inline constexpr std::string_view g_randomAccessFeature = "ara:supported";

	// Random access to audio (docs/features/extensions.md, reference manual pp. 703-709): instead of hearing its input,
	// the plugin reads audio files whole and edits them in its editor. ARA 2 plugins have it.
	class RandomAccess
	{
	public:
		static constexpr std::string_view extensionId() { return "gnubase.random-access"; }

		// [main, inactive] Gives the plugin its audio, before its first activation, state or editor and only once. From
		// then on State saves and loads the plugin's edits of it, for several files as packEdits puts those of each
		// together (plugin/sourceedits.h), and HostState::markStateDirty says that they changed.
		// Without `editing` the plugin plays the edited audio of one file, frame n of it at the transport position n.
		// An instance for `editing` is for the editor, which shows all the files: it only adds to its input what the
		// plugin wants heard as the user edits, such as the pitch of a note that is dragged, also while the transport
		// is stopped. The transport position 0 is then where the first file's first frame plays.
		virtual bool openAudioSources(const std::vector<AudioSource>& sources, bool editing) = 0;

		// [main] Gives the plugin the project's musical context (ARA 2's musical content), after openAudioSources and
		// again whenever it changes while the plugin is alive. False if the plugin refuses.
		virtual bool setMusicalContent(const MusicalContent& content) = 0;

	protected:
		~RandomAccess() = default;
	};
}
