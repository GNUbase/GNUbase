// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ipc/connection.h"
#include "plugin/events.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

// The messages between the engine and a plugin host process, on top of the IPC transport (docs/architecture.md,
// "Plugin hosting and IPC"). Each host process has one control connection: the engine creates it, starts the host
// with its name, and every main-thread call to the host's plugins goes over it as a request with an id and the
// instance it is for. Each active plugin instance has its own audio connection for its blocks.
namespace gnubase::plugin::remote
{
	// The version of these messages. Hosts refuse an engine with another version in the handshake; the IPC transport
	// checks its own version when the host opens the connection.
	inline constexpr uint32_t g_protocolVersion = 16;
	inline constexpr uint16_t g_messageVersion = 1;

	// Control messages. Every one starts with a ControlHeader.
	// NOLINTNEXTLINE(performance-enum-size): the type field of IPC messages has 16 bits
	enum class Message : uint16_t
	{
		// Engine to host, each answered with a Reply.
		Hello = 1,           // protocol and API version; Reply: the host's versions and process id
		Create = 2,          // id, file path, u8 has track info, [TrackInfo], HostMenus; Reply: PluginInfo after init()
		Activate = 3,        // sample rate, min and max frames, the audio connection's name; Reply: PluginInfo
		Deactivate = 4,      // Reply: nothing
		Destroy = 5,         // Reply: nothing; an unknown instance is fine, e.g. one whose Create failed
		SaveState = 6,       // StateContext; Reply: the bytes
		LoadState = 7,       // StateContext, the bytes; Reply: PluginInfo, which the state may have changed
		ParamToText = 8,     // parameter id, value; Reply: the text
		TextToParam = 9,     // parameter id, text; Reply: the value
		FlushParams = 10,    // events; Reply: the output events. Refused while the instance processes
		Describe = 11,       // Reply: PluginInfo as it is now, e.g. after the plugin asked for a rescan
		SetProcessMode = 12, // ProcessMode; Reply: nothing. Only while inactive
		KeySwitches = 13,    // Reply: a count, then each key switch's name and key (KeySwitches::keySwitches)
		NoteNames = 14,      // Reply: a count, then each name's name, port, channel and key (NoteNames::noteNames)
		ConfigureAudioPorts = 15, // AudioPortRequest list; Reply: 1 if the plugin took them, 0 if it refused
		SetAudioPortActive = 16,  // input, index, active; Reply: 1 if the plugin switched the port, 0 if not
		ContextMenu = 17,         // parameter id; Reply: 1 if the plugin has entries, then each MenuItem
		ContextMenuAction = 18,   // parameter id and action; Reply: 1 if the plugin performed it, 0 if not
		TrackInfo = 19,           // TrackInfo; Reply: nothing. The plugin hears it through TrackInfoListener
		Scan = 20,                // plugin file path; Reply: ScanResult. Only in a scan host (--scan)
		Presets = 21,             // Reply: a count, then each PresetInfo (Presets::presets)
		LoadPreset = 22,          // a PresetInfo; Reply: PluginInfo after loading it
		RemoteControls = 23,      // Reply: the remote control pages (RemoteControls::remoteControlsPages)
		GuiIsApiSupported = 24,   // WindowApi, floating; Reply: 1 if the plugin supports it, 0 if not
		GuiCreate = 25,           // WindowApi, floating; Reply: 1 if the plugin opened its editor, 0 if not
		GuiDestroy = 26,          // Reply: nothing
		GuiSetScale = 27,         // scale; Reply: 1 if the plugin took the scale, 0 if it follows the OS
		GuiSize = 28,             // Reply: 1 if the editor has a size, then width and height
		GuiCanResize = 29,        // Reply: 1 if the editor can be resized, 0 if not
		GuiAdjustSize = 30,       // width, height; Reply: 1 if it has a size, then the adjusted width and height
		GuiSetSize = 31,          // width, height; Reply: 1 if the plugin took the size, 0 if not
		GuiSetParent = 32,        // WindowHandle; Reply: 1 if the plugin took the parent, 0 if not
		GuiSetTransient = 33,     // WindowHandle; Reply: 1 if the plugin took the owner, 0 if not
		GuiShow = 34,             // Reply: 1 if the editor is shown, 0 if not
		GuiHide = 35,             // Reply: 1 if the editor is hidden, 0 if not
		SetLowLatency = 36,       // enabled; Reply: 1 if the plugin took the mode, 0 if not. Only while inactive
		NoteExpressions = 37,     // port, channel; Reply: a count, then each NoteExpressionInfo
		GuiCapture = 38,          // Reply: width, height and the pixels of the editor's frame (EditorImage)
		OpenAudioSources = 39, // editing, AudioSources; Reply: 1 if the plugin took them, 0 if not. Only while inactive
		HostMenuClosed = 40,   // popup id, chosen, action (MenuPopup::hostMenuClosed); Reply: nothing
		GuiDock = 41,          // docked, then an EditorArea; Reply: 1 if the editor's frame is there now, 0 if not
		SetMusicalContent = 42,       // MusicalContent; Reply: 1 if the plugin took it, 0 if not
		GuiSetAllowWindowResize = 43, // allow; Reply: 1 if the plugin process took it, 0 if not
		GuiFrameBounds = 44, // Reply: 1 if there is a frame window, then x (i32), y (i32), width, height; else 0

		// Host to engine.
		Reply = 100,  // ok, error message, then what the request returns
		Notify = 101, // Notification, then its detail

		// Host to engine, each a question for an instance that the engine answers with an Answer; an empty one means
		// no. Before what is listed here, each has the milliseconds (u32) for which the host's main thread waits for
		// the answer: what is left of g_answerTimeout.
		HostMenuPopulate = 102,  // parameter id; Answer: 1 if there are entries, then each MenuItem
		HostMenuPerform = 103,   // parameter id and action; Answer: 1 if the engine performed it
		HostMenuCanPopup = 104,  // Answer: 1 if it can
		HostMenuPopup = 105,     // parameter id, x, y; Answer: 1 if it shows (HostContextMenu::hostContextMenuPopup)
		HostMenuPopupWith = 106, // parameter id, x, y, each MenuItem; Answer: the popup's id (HostMenuPopup), 0 if none

		// Engine to host, with the id of the question. Not answered itself; the host drops one that comes too late.
		Answer = 150,

		// A part of a message larger than a ring message; the message's last part has the message's own type.
		Fragment = 200,
	};

	// How long plugins that ask for the host's menu wait for the engine: all questions together until the host's main
	// loop has handled the engine's requests, so one that nobody answers uses it up. A request of the engine that
	// arrives meanwhile, also the command thread's quick calls, waits that long too, but not until Deadlines::query,
	// which is longer. Audio threads never wait for it.
	inline constexpr std::chrono::milliseconds g_answerTimeout{1000};

	constexpr bool isQuestion(Message type) noexcept
	{
		return type >= Message::HostMenuPopulate && type <= Message::HostMenuPopupWith;
	}

	// The engine's menu extensions, which Create passes on so the plugin is only offered what the engine has.
	enum HostMenus : uint8_t
	{
		OffersContextMenu = 1, // HostContextMenu
		OffersMenuPopup = 2,   // HostMenuPopup
	};

	// The error of a FlushParams the host refuses because its audio thread hasn't handled a Stop yet, or started.
	inline constexpr std::string_view g_processingError = "the plugin is processing";

	// What a plugin asks of the engine, from its host process: its calls of Host::requestRestart and of the host
	// extensions. A Notify message carries one with a detail and, where it needs one, an extra value.
	enum class Notification : uint8_t
	{
		RequestRestart = 1,
		StateDirty = 2,        // HostState::markStateDirty
		RescanParams = 3,      // HostParams::rescanParams; detail: HostParams::Rescan flags
		LatencyChanged = 4,    // HostLatency::latencyChanged
		TailChanged = 5,       // HostTail::tailChanged
		RescanAudioPorts = 6,  // HostAudioPorts::rescanAudioPorts
		RescanNotePorts = 7,   // HostNotePorts::rescanNotePorts; detail: HostNotePorts::Rescan flags
		VoicesChanged = 8,     // HostVoices::voiceInfoChanged
		GuiRequestResize = 9,  // HostGui::guiRequestResize; detail: width, extra: height
		GuiRequestShow = 10,   // HostGui::guiRequestShow
		GuiRequestHide = 11,   // HostGui::guiRequestHide
		GuiClosed = 12,        // HostGui::guiClosed; detail: 1 if the editor was destroyed
		GuiKeyUnhandled = 13,  // HostGui::guiKeyUnhandled; detail: the scancode, extra: packKey's character and flags
		ParamFlush = 14,       // HostParams::requestParamFlush while the plugin doesn't process
		NoteNamesChanged = 15, // HostNoteNames::noteNamesChanged
		Playback = 16,         // HostPlayback::playbackRequest; payload: PlaybackRequest
		GuiFrameBounds = 17,   // HostGui::guiFrameMoved; detail: x (i32), extra: y (i32), payload: width, height
		GuiFramePressed = 18,  // HostGui::guiFramePressed.
	};

	inline constexpr uint32_t g_lastNotification = static_cast<uint32_t>(Notification::GuiFramePressed);

	// A KeyEvent's character and flags in one value: the character in the low 21 bits (Unicode ends at 0x10FFFF), then
	// the modifiers (4 bits), down and repeat. The scancode travels as the notification's detail.
	constexpr uint32_t packKey(const KeyEvent& key) noexcept
	{
		return (key.character & 0x1FFFFFu) | ((key.modifiers & 0xFu) << 21) | (key.down ? uint32_t{1} << 25 : 0u) |
			(key.repeat ? uint32_t{1} << 26 : 0u);
	}

	constexpr KeyEvent unpackKey(uint32_t scancode, uint32_t packed) noexcept
	{
		KeyEvent key;
		key.scancode = scancode;
		key.character = packed & 0x1FFFFFu;
		key.modifiers = (packed >> 21) & 0xFu;
		key.down = (packed >> 25 & 1u) != 0;
		key.repeat = (packed >> 26 & 1u) != 0;
		return key;
	}

	// The most keys a host process or a proxy keeps for the next pass over the notifications; a plugin that sends more
	// keys than that without the engine reading them loses the later ones.
	inline constexpr size_t g_maxPendingKeys = 64;

	struct ControlHeader
	{
		uint32_t request = 0;  // answered by the Reply with the same id; 0 for notifications
		uint32_t instance = 0; // the plugin instance in the host process; 0 for the host itself
	};

	static_assert(sizeof(ControlHeader) == 8);

	// Starts every part of a control message in the ring. A sender that gives up in the middle of a message (the peer
	// doesn't read in time) leaves its first parts in the ring; the receiver drops them when the next message starts,
	// so the stream never gets out of step.
	struct PartHeader
	{
		uint32_t message = 0; // counts up per message and sender
		uint32_t index = 0;   // of the part within the message, from 0
	};

	static_assert(sizeof(PartHeader) == 8);

	// The messages of a block in the audio connection's event ring, before the block. The block header's event count
	// counts all of them.
	// NOLINTNEXTLINE(performance-enum-size): the type field of IPC messages has 16 bits
	enum class AudioMessage : uint16_t
	{
		ProcessInfo = 1,        // engine to host, first: a ProcessInfo, then a constant mask per input port
		Transport = 2,          // engine to host: a TransportSegment
		Event = 3,              // both ways: a plugin::Event
		SysexBytes = 4,         // both ways: the bytes of the Sysex event right before it
		Result = 5,             // host to engine, first: a ProcessResult, then a constant mask per output port
		SetAudioPortActive = 6, // engine to host: switch a port on or off while processing
	};

	// Flags of ProcessInfo. The proxy sends Start and Stop in blocks of 0 frames of their own, right when the engine
	// calls startProcessing and stopProcessing, and waits for the answer, whose status says whether it worked. A Start
	// whose answer came too late, or that the host couldn't take, goes with the next block instead.
	enum ProcessFlags : uint8_t
	{
		Start = 1, // call startProcessing
		Stop = 2,  // call stopProcessing
		Reset = 4, // call reset first
		Flush = 8, // a block of 0 frames: call Params::flushParams instead of process
	};

	// Flags of ProcessResult: what the plugin asked for while processing.
	enum ResultFlags : uint8_t
	{
		RequestProcess = 1,    // Host::requestProcess
		RequestParamFlush = 2, // HostParams::requestParamFlush
	};

	struct ProcessInfo
	{
		int64_t steadyTime = -1;
		uint32_t flags = 0; // ProcessFlags
		uint8_t mode = 0;   // ProcessMode
		uint8_t portCount = 0;
		uint16_t transportCount = 0; // Transport messages of the block; at least 1 when it has frames
	};

	struct ProcessResult
	{
		uint8_t status = 0; // ProcessStatus
		uint8_t portCount = 0;
		uint16_t droppedEvents = 0; // output events the host couldn't pass on, saturating
		uint32_t flags = 0;         // ResultFlags
	};

	static_assert(sizeof(ProcessInfo) == 16 && sizeof(ProcessResult) == 8);
	static_assert(std::is_trivially_copyable_v<TransportSegment> && sizeof(TransportSegment) == 72);

	// The most audio ports a remote plugin has per direction.
	inline constexpr uint32_t g_maxPorts = 64;
	// The most audio channels a remote plugin has per direction, all its ports together: as many as an audio
	// connection has room for (ipc::Config::maxChannels).
	inline constexpr uint32_t g_maxPluginChannels = 256;
	// The most note ports a remote plugin has per direction.
	inline constexpr uint32_t g_maxNotePorts = 64;
	// Capacities of the event lists on both sides of the audio path.
	inline constexpr size_t g_maxEvents = 2048;
	inline constexpr size_t g_maxSysexBytes = 65536;
	inline constexpr size_t g_maxTransportSegments = 64;
	// The largest audio message: a sysex event's bytes, which go as one message. A block's info and result with their
	// ports' constant masks are much smaller.
	inline constexpr size_t g_maxAudioMessage = g_maxSysexBytes;
	static_assert(sizeof(ProcessInfo) + (g_maxPorts * sizeof(uint64_t)) <= g_maxAudioMessage &&
		sizeof(ProcessResult) + (g_maxPorts * sizeof(uint64_t)) <= g_maxAudioMessage);

	// The audio connection of an instance with these ports and block size.
	ipc::Config audioConfig(uint32_t inputChannels, uint32_t outputChannels, uint32_t maxFrames);

	// The control connection of a host process.
	ipc::Config controlConfig();

	// The longest text of a plugin that the engine takes, in bytes, such as a name; the rest of a longer one is left
	// off.
	inline constexpr size_t g_maxText = 1024;
	// The longest error message of a host process that the engine takes, in bytes. It may name a file.
	inline constexpr size_t g_maxErrorText = 8192;

	// Little-endian encoding of control message bodies.
	class Writer
	{
	public:
		void u8(uint8_t value) { m_data.push_back(value); }
		void u16(uint16_t value) { raw(&value, sizeof(value)); }
		void u32(uint32_t value) { raw(&value, sizeof(value)); }
		void u64(uint64_t value) { raw(&value, sizeof(value)); }
		void i64(int64_t value) { raw(&value, sizeof(value)); }
		void f64(double value) { raw(&value, sizeof(value)); }
		void string(std::string_view value);
		void bytes(const void* data, size_t size); // with its size first
		void raw(const void* data, size_t size);

		const std::vector<uint8_t>& data() const { return m_data; }
		std::vector<uint8_t>& data() { return m_data; }

	private:
		std::vector<uint8_t> m_data;
	};

	// Decodes what Writer wrote. Nothing read from the peer is trusted: reading past the end, or a size that doesn't
	// fit, returns zeros and makes ok() false from then on.
	class Reader
	{
	public:
		Reader(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}
		explicit Reader(const std::vector<uint8_t>& data) : Reader(data.data(), data.size()) {}

		uint8_t u8();
		uint16_t u16();
		uint32_t u32();
		uint64_t u64();
		int64_t i64();
		double f64();
		// The bytes as they are: for what the engine sends and for ids and paths that must stay the same.
		std::string string();
		// A text that a plugin gave its host process, as valid UTF-8 of at most maxBytes (text::validUtf8). The plugin
		// may have sent any bytes, and the engine keeps and sends its texts as JSON, which takes only UTF-8.
		std::string text(size_t maxBytes = g_maxText);
		std::vector<uint8_t> bytes();
		bool raw(void* data, size_t size);

		// A count of items that each take at least `itemSize` bytes; 0 and not ok if they can't fit.
		uint32_t count(size_t itemSize);

		bool ok() const { return m_ok; }
		size_t remaining() const { return m_size - m_position; }

	private:
		const uint8_t* m_data = nullptr;
		size_t m_size = 0;
		size_t m_position = 0;
		bool m_ok = true;
	};

	// What scanning one plugin file found: its format and the descriptors of its plugins, after each loaded and
	// initialized in the host process. A file whose plugins crash or hang leaves the scan without one, and it goes on
	// the blocklist (docs/features/plugin-manager.md).
	struct ScanResult
	{
		std::string format;
		std::vector<plugin::Descriptor> plugins;
	};

	void writeScanResult(Writer& writer, const ScanResult& result);
	bool readScanResult(Reader& reader, ScanResult& result);

	// What the engine caches of a plugin instance: its descriptor, the extensions it has, and what they report. The
	// latency is only valid while the instance is active. Note names are not part of it: they follow the loaded preset
	// and are asked each time (Message::NoteNames).
	struct PluginInfo
	{
		Descriptor descriptor;
		std::vector<std::string> extensions;
		std::vector<AudioPortInfo> inputs;
		std::vector<AudioPortInfo> outputs;
		std::vector<NotePortInfo> noteInputs;
		std::vector<NotePortInfo> noteOutputs;
		std::vector<ParamInfo> params;
		std::vector<double> values; // per parameter, in the order of params
		uint32_t latency = 0;
		uint32_t tail = 0;
		bool hardRealtime = false;             // Render::hasHardRealtimeRequirement
		bool audioPortsActivatable = false;    // AudioPortsActivation::audioPortsActivatableWhileProcessing
		bool paramChangesInterpolated = false; // Params::paramChangesInterpolated
		bool hasVoices = false;                // Voices::voiceInfo, only while active
		VoiceInfo voices;
		bool lowLatency = false; // LowLatency::lowLatency
	};

	// [main] Collects a plugin's info through its extensions. `active` reads the latency, which is only valid then.
	PluginInfo describe(Plugin& plugin, bool active);

	// The channels of the ports together. Added in 64 bits, so that no counts a plugin or a host process reports wrap
	// the sum around to a small number.
	uint64_t channelsOf(const std::vector<AudioPortInfo>& ports);

	// read() refuses an info the engine can't size its buffers by: a port or a direction with more than
	// g_maxPluginChannels channels, or a latency above g_maxPluginLatency. The tail is a time and never a size, so
	// every value of it is taken (g_infiniteTail is the largest).
	void write(Writer& writer, const PluginInfo& info);
	bool read(Reader& reader, PluginInfo& info);

	// Audio ports the host asks for, menu entries and track info, as the control messages carry them. A preset's
	// location and key are read as they are, since they tell the plugin which preset to load.
	void write(Writer& writer, const std::vector<AudioPortRequest>& requests);
	bool read(Reader& reader, std::vector<AudioPortRequest>& requests);
	void write(Writer& writer, const std::vector<MenuItem>& items);
	bool read(Reader& reader, std::vector<MenuItem>& items);
	void write(Writer& writer, const TrackInfo& info);
	bool read(Reader& reader, TrackInfo& info);
	void write(Writer& writer, const PresetInfo& preset);
	bool read(Reader& reader, PresetInfo& preset);
	void write(Writer& writer, const std::vector<RemoteControlsPage>& pages);
	bool read(Reader& reader, std::vector<RemoteControlsPage>& pages);
	void write(Writer& writer, const std::vector<AudioSource>& sources);
	bool read(Reader& reader, std::vector<AudioSource>& sources);
	void write(Writer& writer, const MusicalContent& content);
	bool read(Reader& reader, MusicalContent& content);
	void write(Writer& writer, const PlaybackRequest& request);
	bool read(Reader& reader, PlaybackRequest& request);
	void write(Writer& writer, const WindowHandle& handle);
	bool read(Reader& reader, WindowHandle& handle);

	// The most entries a plugin's context menu may have. The menu is built for display, not for large data.
	inline constexpr uint32_t g_maxMenuItems = 1024;
	// The longest label, in bytes, of an entry a plugin adds to the host's menu.
	inline constexpr size_t g_maxMenuLabel = 1024;
	// The largest question of a host process that the engine takes, in bytes: HostMenuPopupWith with a full menu, with
	// its time, parameter, position and count and then each entry's kind, action, label with its length, and two flags.
	inline constexpr size_t g_maxQuestion = 20 + (g_maxMenuItems * (11 + g_maxMenuLabel));
	// Whether a plugin's entries may go into the host's menu: within these limits, labels in valid UTF-8, and every
	// submenu that begins ends.
	bool validMenu(const std::vector<MenuItem>& items);
	// The most remote control pages a plugin may have.
	inline constexpr uint32_t g_maxRemoteControlsPages = 1024;
	// The most entries a musical context may have in one list, from a host process.
	inline constexpr uint32_t g_maxMusicalEntries = 1 << 20;
	// The most playback requests a host or proxy keeps for the next pass over the notifications.
	inline constexpr size_t g_maxPendingPlaybacks = 64;

	void write(Writer& writer, const EventList& events);
	// Appends the events to the list; false if they don't fit or are invalid.
	bool read(Reader& reader, EventList& events);

	// The largest control message, its ControlHeader and parts put together: room for large plugin states. Senders
	// check it before they send anything, so a larger message is refused with an error instead of reaching the peer.
	inline constexpr size_t g_maxControlMessage = size_t{256} << 20;

	enum class SendResult : uint8_t
	{
		Sent,
		TooLarge, // over the size limit: nothing was sent
		Timeout,  // the peer didn't make room in time; parts that went out are dropped by the receiver
		Closed,   // the peer closed the connection
	};

	// Sends control messages of any size up to a limit: a message larger than a ring message goes out in parts, each
	// with a PartHeader. One sender per connection and direction at a time; not real-time.
	class MessageWriter
	{
	public:
		explicit MessageWriter(ipc::Connection& connection, size_t maxMessage = g_maxControlMessage);

		// Waits for room in the ring until the timeout passes.
		SendResult send(Message type, const ControlHeader& header, const std::vector<uint8_t>& body,
			std::chrono::nanoseconds timeout);

		size_t maxMessage() const { return m_maxMessage; }

	private:
		ipc::Connection* m_connection = nullptr;
		size_t m_maxMessage = 0;
		uint32_t m_nextMessage = 1;
	};

	// A complete control message.
	struct ControlMessage
	{
		Message type = Message::Reply;
		ControlHeader header;
		std::vector<uint8_t> body;
		// It was larger than the receiver's limit: only its type and header arrived, so the receiver can answer with
		// an error instead of letting the sender wait for nothing.
		bool tooLarge = false;
	};

	// Reads complete control messages from a connection, putting their parts together. Parts of a message whose
	// sender gave up are dropped. Not real-time.
	class MessageReader
	{
	public:
		explicit MessageReader(ipc::Connection& connection, size_t maxMessage = g_maxControlMessage);

		// The next complete message. Corrupt if the peer broke the protocol: a part without its PartHeader, or a
		// message without its ControlHeader. Stays so.
		ipc::ReadStatus read(ControlMessage& message);

		// Parts dropped so far because their message was not completed.
		size_t droppedParts() const { return m_droppedParts; }

	private:
		ipc::Connection* m_connection = nullptr;
		size_t m_maxMessage = 0;
		std::vector<std::byte> m_buffer;
		std::vector<uint8_t> m_pending; // the current message's parts so far, without their PartHeaders
		uint32_t m_message = 0;         // the current message
		uint32_t m_nextIndex = 0;       // the part it continues with
		bool m_inMessage = false;
		bool m_tooLarge = false;
		size_t m_droppedParts = 0;
		bool m_corrupt = false;
	};
}
