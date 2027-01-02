// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/rendersnapshot.h"
#include "engine/graph/events.h"
#include "engine/midi/controllersurfaces.h"
#include "engine/midi/mpeinput.h"
#include "engine/midi/mpeoutput.h"
#include "engine/schema.h"
#include "platform/audio/device.h"
#include "platform/hosttime.h"
#include "platform/midi/inputqueue.h"
#include "platform/midi/port.h"
#include "platform/midi/sysex.h"
#include "platform/rt/spscqueue.h"
#include "platform/rt/workerpool.h"

#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gnubase::engine
{
	class CommandContext;
	class Engine;

	namespace settings
	{
		class Store;
	}

	// What came in at single MIDI input ports in a block, for the tracks that play one (Channel::midiInput, #641): up
	// to g_max ports, by chordPadPortHash of their keys (0 for none).
	struct PortInputs
	{
		static constexpr size_t g_max = 8;
		explicit PortInputs(size_t capacity = 0)
		{
			for (graph::EventBuffer& buffer : events)
				buffer = graph::EventBuffer(capacity);
		}
		std::array<uint64_t, g_max> hashes{};
		std::array<graph::EventBuffer, g_max> events;
	};

	// The ports of every MIDI backend, with their settings: the name they are shown as, whether they are visible,
	// whether an input belongs to "all MIDI inputs", and an input's MPE setup (midi::MpeSetup). The settings are the
	// user setting midi.portSettings, so they last across restarts and wait for ports that aren't connected. The first
	// MIDI command that needs the ports, or the first channel that plays to an output port, lists them and opens the
	// visible inputs, so an engine that never uses MIDI leaves the hardware alone. Their messages reach the audio
	// thread, which places them in its blocks. A port that disappears is listed as not present and opens again when it
	// comes back. What is held from an input when it closes or leaves all MIDI inputs, notes and the pedals that hold
	// them, ends then, as its releases can't come any more (#2938). Only the command thread changes ports; outputs open
	// once something plays to them (outputSlot), and a thread of their own sends them what the audio thread queued
	// (send).
	class MidiPorts
	{
	public:
		// The user settings are the engine's; only the command thread reads them.
		MidiPorts(const settings::Store& settings, std::vector<std::unique_ptr<gnubase::midi::Backend>> backends);
		// Closes the ports. Once no audio thread runs: the outputs first get what is still queued and the note-offs and
		// pedal releases of what they hold (#2944), for which it waits a second at most.
		~MidiPorts();
		MidiPorts(const MidiPorts&) = delete;
		MidiPorts& operator=(const MidiPorts&) = delete;

		// Registers midi.padListen, midi.activityListen, midi.ports, midi.setPort, midi.refresh, midi.monitor,
		// midi.activity and what plays MIDI devices (registerDeviceCommands). When a backend's ports change, the engine
		// refreshes them on its own.
		void registerCommands(Engine& engine);

		// Lists the ports again, opens new and returning visible inputs, closes the others, and opens the outputs
		// that something plays to as they come and closes them as they go. True if an input or the list changed.
		bool refresh();

		// After a command changed midi.portSettings: the listed ports follow their settings, opening or closing inputs,
		// without listing the hardware again, and the command emits them as midi.changed. A port that appeared
		// meanwhile waits for the midi.refresh its backend posted, which reports it. Nothing while unlisted.
		void applySettings(CommandContext& context);

		// After a command changed midi.windowsMidiServices: lists the ports of the backends used now, and the command
		// emits them as midi.changed. Nothing while unlisted.
		void backendsChanged(CommandContext& context);

		// Audio thread, once per block: the messages that arrived for this block go into allInputs if their port
		// belongs to all MIDI inputs, those of a port with MPE input as per-note expression (midi::MpeInput), and to
		// the monitor (midi.monitor) at their frame position. While the chord pads'
		// remote is active, a port's note on a remote key plays the pad's pitches into pads instead (#174), the
		// highest on MIDI channel 1, the next on channel 2 and so on, over the chords that sound as padKeys' overlap
		// says (midi::PadVoices); its note-off ends them, or with latch its next note-on. With filter, the remote
		// keys without a chord play nothing (#1089). pads also gets what playPads plays.
		// pads has a buffer per player (ChordPadKeys::players): each player's voicings go into its own.
		// ports gets what came in at the ports that tracks play on their own (#641), in all MIDI inputs or not. SysEx
		// goes there as one event each, whose bytes stay for a second at least (m_sysexBytes).
		using PadBuffers = std::array<audio::MidiBuffer, ChordPadKeys::g_maxPlayers>;
		void take(const audio::DeviceBlock& block, double sampleRate, graph::EventBuffer& allInputs, PadBuffers& pads,
			const ChordPadKeys& padKeys, PortInputs& ports) noexcept;

		// Audio thread, once per block after take: while a listener of midi.activityListen has a post, the notes the
		// tracks get from all MIDI inputs, the on-screen keyboard's too, and the chord pads' chords as every player
		// voices them, before Snap Playback and the pattern player mode, go to midi.activity's posts. They have a queue
		// of their own, so that no other input, such as an MPE controller's expression, crowds them out (#2154).
		void notesPlayed(const graph::EventBuffer& allInputs, const PadBuffers& pads) noexcept;

		// Command thread: the slot of the output port with this key in midi.portSettings (backend/out/id), for send.
		// The key keeps it for good. The port opens the first time, or once it is plugged in (refresh), closes when it
		// is unplugged and opens again when it comes back; meanwhile what the slot gets is dropped.
		int outputSlot(const std::string& key);

		// Command thread: All Notes Off and Reset All Controllers on every MIDI channel of the open outputs, now
		// (midi.reset).
		void reset();
		// Audio thread: queues the same reset at the block's host time, without opening ports or doing I/O.
		// except: output slots that it leaves out.
		void queueReset(HostTime time, const std::vector<int>* except = nullptr) noexcept;
		// Any thread but an audio thread: passes what is queued on to the ports now, instead of once the sender wakes.
		void flush()
		{
			const std::scoped_lock lock(m_outputMutex);
			sendPending();
		}

		// Command thread: plays one MIDI 1.0 message on the output port with this key (backend/out/id) now, as
		// a device's panel does (drumMap.audition). False if no such port is present.
		bool playOutput(const std::string& key, const audio::MidiMessage& message);

		// Command thread: whether an output port with this key (backend/out/id) is present now.
		bool hasOutput(const std::string& key);

		// The notes a channel started on an output and hasn't ended there, by MIDI channel * 128 + pitch.
		using HeldNotes = std::bitset<size_t{16} * 128>;

		// Audio thread, after the graph processed the block: queues the events that a channel played in it for an
		// output slot, each at time, the host time of the block's first frame, plus its offset at the sample rate,
		// and keeps the notes it holds there in held. With onlyOutput, just the events of that output index. The
		// send's ownEnds drops note-offs it didn't start here, such as a former output's notes after a reroute.
		// sender thread passes them on to the port, which sends them then. What doesn't fit is dropped.
		void send(int slot, const graph::EventBuffer& events, HostTime time, double sampleRate, HeldNotes& held,
			int64_t onlyOutput = -1, bool ownEnds = false) noexcept;
		// Audio thread: the same for MIDI 1.0 messages, such as MIDI clock and timecode (SyncOutput), each at its
		// offset.
		void send(int slot, const audio::MidiBuffer& messages, HostTime time, double sampleRate) noexcept;
		// Command thread: the MPE zone of an output slot (midi.setPort mpeOutput), which stays the slot's. The audio
		// thread plays to it with the next ones instead of send while it is on.
		std::shared_ptr<midi::MpeOutput> mpeOutput(int slot) const
		{
			return m_mpeOutputs.at(static_cast<size_t>(slot));
		}
		// Command thread: how many output slots there are.
		int outputSlots() const { return static_cast<int>(m_mpeOutputs.size()); }
		// Audio thread: brings the slot's port to its MPE setup (MpeOutput::follow); then plays what its channels
		// played in the block in its zone. time and sampleRate are send's.
		void followMpe(int slot, midi::MpeOutput& mpe, HostTime time) noexcept;
		void sendMpe(int slot, midi::MpeOutput& mpe, std::vector<midi::MpeOutput::Source>& sources, HostTime time,
			double sampleRate) noexcept;
		// Audio thread: ends the notes that the source has in the zone.
		void releaseMpe(int slot, midi::MpeOutput& mpe, const void* source, HostTime time) noexcept;

		// Audio thread: a channel left the output slot. Queues note-offs at time for the notes in held that staying,
		// those of the channels still playing there, doesn't hold, and forgets held's notes.
		void release(int slot, HeldNotes& held, const HeldNotes& staying, HostTime time) noexcept;

		// Any thread but an audio thread: a message from the on-screen keyboard (midi.keyboard), which belongs to all
		// MIDI inputs and arrives now, as a port's would. False if the input queue is full.
		bool play(const audio::MidiMessage& message) { return m_queue.push(g_keyboardSlot, message, hostTime()); }
		// The same for the chord pads' notes (chordPads.trigger), which go where the chord pads play (take's pads).
		bool playPads(const audio::MidiMessage& message, size_t player = 0)
		{
			return m_queue.push(g_padsSlot - static_cast<int>(player), message, hostTime());
		}

		// What the chord pads' remote keys did on the audio thread (#1089), for the command thread to apply
		// (chordPads.remoteInput): a key that triggered or released its pad, a chord modifier's key, and while
		// listenForPads is on, every port's note and control.
		struct PadEvent
		{
			enum class Kind : uint8_t
			{
				Triggered,
				Released,
				Modifier,
				Note,
				Player,  // a key of Select/Mute Player
				Control, // what moves all pads (key: 0 voicings, 1 tensions, 2 transposition; velocity: 0 to 127)
				// While listening, a port's control (key: 1 aftertouch, 2 pitch bend, 3 a controller, whose number
				// is velocity), for MIDI Learn of what moves all pads.
				ControlInput,
			};
			static constexpr uint8_t g_noPad = 255;
			Kind kind = Kind::Note;
			uint8_t key = 0;
			uint8_t velocity = 0; // 0 for a note-off
			// Triggered and Released: the pad the key lit as the audio thread played it (#1740), else g_noPad.
			uint8_t pad = g_noPad;
		};
		// One thread, the audio engine's cue thread: the next event the audio thread found. False if there is none.
		bool takePadEvent(PadEvent& event) { return m_padEvents.tryPop(event); }
		// Command thread: while on, every port's note and control goes to takePadEvent as it plays on, and no remote
		// key triggers a pad (Assign from MIDI Input, MIDI Learn: chordPads.listen).
		void listenForPads(bool on) { m_padListen.store(on, std::memory_order_relaxed); }

		// What a message on a remote control input did on the audio thread, for the command thread to apply: a
		// control change on the quick controls' (quickControl.remoteInput, #195), any channel message on the generic
		// remote's (genericRemote.remoteInput, #194) or on a Mackie Control device's (mackieControl.remoteInput, #194).
		struct RemoteControlEvent
		{
			uint8_t channel = 0;    // 0 to 15
			uint8_t controller = 0; // 0 to 127
			uint8_t value = 0;      // 0 to 127
			uint64_t port = 0;      // chordPadPortHash of the input port's key it came from
			uint8_t status = 0xB0;  // the message type without its channel: control changes, and for the generic remote
									// (#194) and the Mackie Control devices (#194) any channel message, then with
									// controller and value as its two data bytes
			bool mackie = false;    // it came from a Mackie Control device's input (#194)
			bool surface = false;   // it came from a controller surface's input (#193)
			bool remote = false;    // the quick controls' or the generic remote's input takes it
		};
		// Command thread: the MIDI input port (key backend/in/id) whose control changes go to the track quick
		// controls' remote control, or "" for none. Lists and opens the port, also when it is hidden.
		void setRemoteControlInput(const std::string& key);
		// Command thread: the same for the global (VST) quick controls' remote control.
		void setGlobalRemoteControlInput(const std::string& key);
		// Command thread: the same for the generic remote, which gets every channel message of the input (#194).
		void setGenericRemoteInput(const std::string& key);
		// Command thread: the same for the Mackie Control devices, which get every channel message of their inputs
		// (#194); the keys are the devices' inputs, "" for none, in the devices' order.
		void setMackieControlInputs(const std::vector<std::string>& keys);
		// Command thread: the same for the controller surfaces (#193), at most as many as m_controllerSurfacePorts.
		void setControllerSurfaceInputs(const std::vector<std::string>& keys);
		// Command thread: the next message that came in on a remote input, a control change of the quick controls' or
		// every channel message of the generic remote's. False if there is none.
		bool takeRemoteControl(RemoteControlEvent& event) { return m_remoteControls.tryPop(event); }

		// Any thread: how many messages the open inputs received so far. The audio engine's cue thread runs
		// midi.activity when it changed.
		uint64_t activity() const { return m_activityCount.load(std::memory_order_relaxed); }

		// Drops the input that waits for the audio thread, and what midi.activity hasn't taken yet. Only while no
		// audio thread takes, on the command thread. The next take ends what is held from every input, as its releases
		// may have been dropped, and the next post hears that notes went before its own (cleared), as their note-offs
		// may have.
		void clear()
		{
			m_queue.clear();
			for (const Port& port : m_ports)
				if (port.slot >= 0)
					m_queue.push(port.slot, g_inputClosed, 0);
			dropActivity();
			if (m_notesListen.load(std::memory_order_relaxed))
				m_notesCleared = true;
		}

		// Command thread: the input that external sync takes MIDI timecode from (#197), by its key (backend/in/id), or
		// "" for all MIDI inputs; lists the ports if they aren't yet. Audio thread: the quarter frames that came in
		// there in the block, as take found them.
		void followTimecode(const std::string& key)
		{
			listOnce();
			m_timecodePort.store(chordPadPortHash(key), std::memory_order_relaxed);
		}
		const audio::MidiBuffer& timecode() const noexcept { return m_timecode; }

		// Command thread: the inputs that MIDI machine control comes in on (#197), by their keys (backend/in/id), or ""
		// for none: the commands of a master (machineControlInput.input), and the responses of a machine
		// (machineControl.input). Lists the ports if they aren't yet. Audio thread: the MMC commands and responses that
		// came in there go to takeMachineControl.
		void machineControlInputs(const std::string& commands, const std::string& responses)
		{
			if (!commands.empty() || !responses.empty())
				listOnce();
			m_machineCommandKey = commands;
			m_machineResponseKey = responses;
			m_machineCommandPort.store(chordPadPortHash(commands), std::memory_order_relaxed);
			m_machineResponsePort.store(chordPadPortHash(responses), std::memory_order_relaxed);
			followSettings();
		}
		// Any thread but an audio thread: the next MMC command (sub-ID 06) or response (07) that came in at its machine
		// control input. False if there is none.
		bool takeMachineControl(audio::MidiMessage& message) { return m_machineControl.tryPop(message); }

		// Inputs that can be open at once.
		static constexpr size_t g_maxInputs = 256;

	private:
		// A message for an output, at the host time it is due.
		struct Outgoing
		{
			int slot = 0;
			audio::MidiMessage message;
			HostTime time = 0;
		};
		struct Port
		{
			gnubase::midi::Backend* backend = nullptr;
			gnubase::midi::PortInfo info;
			bool present = true;
			int slot = -1; // an input's index in m_allInputs and in the input queue
			std::unique_ptr<gnubase::midi::Input> input;
		};
		// The notes and the pedals (graph::holdsNotes) that MIDI messages hold down.
		struct Held
		{
			HeldNotes notes;
			std::bitset<size_t{16} * 3> pedals; // by MIDI channel * 3 + the pedal's index in g_pedals
			static constexpr std::array<uint8_t, 3> g_pedals = {64, 66, 69};

			void follow(const audio::MidiMessage& message) noexcept;
			bool any() const noexcept { return notes.any() || pedals.any(); }
			void add(const Held& other) noexcept
			{
				notes |= other.notes;
				pedals |= other.pedals;
			}
			// Gives send the note-offs and pedal releases for what it holds and staying doesn't, then holds nothing.
			template <typename Send> void release(const Held& staying, Send send);
		};
		// Audio thread: what is held from an input.
		struct InputHeld
		{
			Held port;             // of what the port plays to the tracks
			Held all;              // of what went into all MIDI inputs
			std::bitset<128> pads; // the keys that the chord pads took
		};
		struct OpenOutput
		{
			std::unique_ptr<gnubase::midi::Output> port; // null while it isn't there
			Held held;                                   // of what was sent to it
			HostTime last = 0;                           // when the last message sent to it is due
		};

		// Audio thread: queues an event's messages for an output slot, without waking the sender. False if one had no
		// room, which leaves out those after it; an event without messages is queued.
		bool queue(int slot, const graph::ProcessEvent& event, HostTime due) noexcept;
		// What an output slot's MPE zone plays, into the queue, for one block.
		class MpeSink;

		void sendQueued();  // the sender thread
		void sendPending(); // what is queued, to the outputs
		// Sends to an output unless its port isn't there, with m_outputMutex held. False if it didn't take the message.
		static bool sendTo(OpenOutput& output, const audio::MidiMessage& message, HostTime time);
		// Command thread: the output port with this key, or null while it isn't there.
		const Port* presentOutput(const std::string& key) const;
		// Opens it; null if it isn't there or doesn't open.
		std::unique_ptr<gnubase::midi::Output> openOutput(const std::string& key) const;
		// Closes the outputs of the slots whose port went or is another device now, then opens those whose port is
		// there.
		void followOutputs();

		static constexpr int g_keyboardSlot = -1; // the on-screen keyboard's in the input queue
		static constexpr int g_padsSlot = -2;     // the chord pads' first player's, the others' below it
		// In the input queue behind an input's last message, once it closed, and for every input after clear(): a
		// message without bytes or a MIDI 2.0 packet, which ends what is held from the input.
		static constexpr audio::MidiMessage g_inputClosed{};
		// What the audio thread received, for the monitor.
		struct Received
		{
			int slot = 0;
			uint64_t position = 0;
			audio::MidiMessage message;
		};

		// A port's message on a chord pad's remote key goes into pads as the pad's notes, or nowhere for a remote key
		// that Filter Notes keeps; false for others.
		bool playPad(const audio::MidiMessage& message, const ChordPadKeys& keys, PadBuffers& pads) noexcept;
		void open(Port& port);
		void closeInput(Port& port);
		void listOnce();
		// Adds new ports, marks the others present or not and closes the inputs that are another device now; true if
		// that changed any.
		bool listHardware();
		bool followSettings(); // opens and closes inputs, sets the all-inputs flags; true if an input opened or closed
		size_t find(const Json& parameters) const;             // the port's index in m_ports
		Json setPort(Engine& engine, CommandContext& context); // midi.setPort
		static std::string key(const Port& port);              // in midi.portSettings: backend/in or out/id
		Json setting(const Port& port) const;                  // its entry there; empty while it has the defaults
		bool visible(const Port& port) const { return setting(port).value("visible", true); }
		bool inAllInputs(const Port& port) const { return port.info.input && setting(port).value("inAllInputs", true); }
		// An input's MPE setup, and what it is until midi.setPort changes it: a detected device's preset settings.
		midi::MpeSetup mpe(const Port& port) const;
		// The MPE zone that the settings give an output port, by its key.
		midi::MpeOutputSetup mpeOutputSetup(const std::string& key) const;
		static midi::MpeSetup preset(const Port& port);
		// Audio thread: a message of the input slot (or the on-screen keyboard's) into allInputs, by the slot's MPE
		// setup.
		void addInput(int slot, const audio::MidiMessage& message, graph::EventBuffer& allInputs) noexcept;
		// Audio thread: the same into allInputs if inAll, and into the buffer of ports that has the slot's port.
		void deliver(int slot, const audio::MidiMessage& message, bool inAll, graph::EventBuffer& allInputs,
			PortInputs& ports) noexcept;
		// Audio thread: the buffer of ports that has the slot's port, or null.
		graph::EventBuffer* portBuffer(int slot, PortInputs& ports) const noexcept;
		// Audio thread: ends what is held from the slot's input in all MIDI inputs, but for what another input holds
		// there too, and what its chord pad keys play.
		void endInAllInputs(size_t slot, uint32_t offset, graph::EventBuffer& allInputs) noexcept;
		void endPadKeys(size_t slot, uint32_t offset, const ChordPadKeys& keys, PadBuffers& pads) noexcept;
		Json toJson(const Port& port) const;
		Json list() const;

		// MIDI devices (midiportsdevices.cpp), all on the command thread. Registers midiDevice.sendControl,
		// panelValues, setParameter, parameterMessage, parameterValues, storeSnapshot and recallSnapshot.
		void registerDeviceCommands(Engine& engine);
		// An installed device (midi.devices); throws if there is none of the name.
		Json device(const std::string& name) const;
		// The values of the device's controls by panel and control: what was sent last, else their defaults, as the
		// node shownFor sees the panels (empty for each panel's own node, as it has always been).
		Json panelValues(const std::string& name, const std::string& shownFor = {}) const;
		// Sends messages to the device's output now. False if it has none.
		bool sendToDevice(const Json& device, const std::vector<std::vector<uint8_t>>& messages);
		// These keep the values and send them; false if the device has no output. view is the node whose view of the
		// panel the control was moved in, empty for the panel's own node.
		bool sendControl(const Json& parameters, std::string& view);
		bool setParameter(const std::string& name, const Json& device, const std::string& node,
			const std::string& parameter, int value);
		// The snapshot of the folder (empty for the top level) and name; throws if there is none.
		bool recall(const std::string& name, const std::string& folder, const std::string& snapshotName);
		// The values that the device, or one node and those below it, has now, as a snapshot without a name.
		Json snapshot(const std::string& name, const std::string& node) const;

		const settings::Store& m_settings;
		// The values sent since the start: those of controls with a controller of their own by device, panel, the
		// node whose view it is (empty for the panel's own) and control, and those of parameters by device, node and
		// parameter.
		Json m_panelValues = Json::object();
		Json m_parameterValues = Json::object();
		std::vector<std::unique_ptr<gnubase::midi::Backend>> m_backends;
		std::vector<Port> m_ports;
		bool m_listed = false;
		// Whether the backend that replaces another one (Backend::replaces) is off, used or unavailable, or "" where
		// this build has none: windowsMidiServices in midi.ports.
		std::string m_midiServices;
		int m_nextSlot = 0;
		gnubase::midi::InputQueue m_queue;
		std::array<std::atomic<bool>, g_maxInputs> m_allInputs{};
		// Per input slot, its port's MPE setup (midi::MpeSetup::pack); the audio thread's state of each, and the setup
		// it was made for, which starts it afresh when the setup changes.
		std::array<std::atomic<uint64_t>, g_maxInputs> m_mpeSetups{};
		std::vector<midi::MpeInput> m_mpeInputs;
		std::array<uint64_t, g_maxInputs> m_mpeApplied{};
		std::vector<InputHeld> m_inputHeld; // audio thread: by input slot, the on-screen keyboard's last
		size_t m_usedInputs = 0;            // audio thread: the slots below it got messages
		rt::SpscQueue<Received> m_monitor;
		rt::SpscQueue<Received> m_activity; // what the inputs received, for midi.activity
		std::atomic<uint64_t> m_activityCount{0};
		std::atomic<size_t> m_activityDropped{0};
		std::atomic<bool> m_activityListen{false}; // midi.activityListen
		// Command thread: who has it on (its listener), each with the command midi.activity posts its input to, if any.
		std::map<std::string, std::string> m_activityListeners;
		// The notes for midi.activity's posts (notesPlayed); a note-off has its velocity too, 0 to 127.
		struct PlayedNote
		{
			uint8_t pitch = 0;
			uint8_t velocity = 0;
			bool on = false;
		};
		rt::SpscQueue<PlayedNote> m_notes{4096};
		std::atomic<size_t> m_notesDropped{0};  // didn't fit, after those queued
		bool m_notesCleared = false;            // command thread: clear() dropped notes before those queued
		std::atomic<bool> m_notesListen{false}; // a listener has a post
		// Command thread: empties m_notes.
		void dropNotes()
		{
			PlayedNote note;
			while (m_notes.tryPop(note))
			{
			}
			m_notesDropped.store(0, std::memory_order_relaxed);
			m_notesCleared = false;
		}
		// Command thread: empties m_activity and m_notes.
		void dropActivity()
		{
			Received entry;
			while (m_activity.tryPop(entry))
			{
			}
			m_activityDropped.store(0, std::memory_order_relaxed);
			dropNotes();
		}
		// Audio thread: the pitches each remote key's note-on played, until its note-off.
		std::array<midi::PadVoices, ChordPadKeys::g_maxPlayers> m_padVoices; // per player
		// The sections player mode: the pad key that is down or was last, whether it is down, and the velocity of
		// each section or subsection key that is down (0: up), which in combination starts when a pad key comes.
		int m_sectionPad = -1;
		bool m_sectionPadDown = false;
		std::array<uint8_t, 128> m_sectionHeld{};
		uint64_t m_sectionHeldPort = 0; // the remote's input (ChordPadKeys::portHash) the keys are down on
		// Per key, 1 + the pad whose section it plays, else 0: the sections of one pad don't overlap each other.
		std::array<uint8_t, 128> m_sectionPadOf{};
		// Per key, 1 + the pad it lit and hasn't put out yet, else 0: it puts it out also when it held no notes, such
		// as with the selected player muted (#1740).
		std::array<uint8_t, 128> m_padLit{};
		// Audio thread: tells the command thread that the key lit its pad, or that it put out the pad it lit, if any.
		void tellTriggered(size_t key, uint8_t pad, uint8_t velocity) noexcept;
		void tellReleased(size_t key) noexcept;
		// The sections player mode's keys: a section or subsection key's notes for the pad that plays them.
		bool playSection(const audio::MidiMessage& message, const ChordPadKeys& keys, PadBuffers& pads) noexcept;
		rt::SpscQueue<PadEvent> m_padEvents{512};
		std::atomic<bool> m_padListen{false};
		// Per input slot, chordPadPortHash of its port's key, for the MIDI input that the remote keys come from.
		std::array<std::atomic<uint64_t>, g_maxInputs> m_slotHashes{};
		graph::EventBuffer m_delivered{64}; // audio thread: one message's events (deliver)
		// Audio thread: SysEx that comes in pieces, and the bytes of those that came in. Each second the bytes of the
		// second before the last go: a track that was ahead of the device takes its input later than the block
		// (docs/features/prefetch.md), but not by a second.
		gnubase::midi::SysexAssembler m_sysex;
		graph::SysexRing m_sysexBytes{size_t{1} << 20U, gnubase::midi::SysexAssembler::g_maxBytes};
		uint64_t m_sysexSecond = 0;              // the device frame the last second started at
		uint64_t m_sysexBefore = 0;              // m_sysexBytes.written() then
		std::atomic<uint64_t> m_timecodePort{0}; // followTimecode's port, chordPadPortHash of its key
		audio::MidiBuffer m_timecode{256};       // audio thread: the block's quarter frames from it
		// The machine control inputs (machineControlInputs, #197): their keys, so that followSettings opens the ports
		// also when they are hidden, their chordPadPortHash for the audio thread, and the MMC messages that came in
		// there.
		std::string m_machineCommandKey;
		std::string m_machineResponseKey;
		std::atomic<uint64_t> m_machineCommandPort{0};
		std::atomic<uint64_t> m_machineResponsePort{0};
		rt::SpscQueue<audio::MidiMessage> m_machineControl{256};
		std::atomic<size_t> m_monitorDropped{0};
		std::string m_remoteControlKey;                     // command thread: setRemoteControlInput's key
		std::atomic<uint64_t> m_remoteControlPort{0};       // audio thread: its chordPadPortHash, 0 for none
		std::string m_globalRemoteControlKey;               // command thread: setGlobalRemoteControlInput's key
		std::atomic<uint64_t> m_globalRemoteControlPort{0}; // audio thread: its chordPadPortHash, 0 for none
		std::string m_genericRemoteKey;                     // command thread: setGenericRemoteInput's key
		std::atomic<uint64_t> m_genericRemotePort{0};       // audio thread: its chordPadPortHash, 0 for none
		// Command thread: the Mackie Control devices' input keys (#194); audio thread: their chordPadPortHashes.
		std::vector<std::string> m_mackieControlKeys;
		std::array<std::atomic<uint64_t>, 8> m_mackieControlPorts{};
		// The same of the controller surfaces (#193).
		std::vector<std::string> m_controllerSurfaceKeys;
		std::array<std::atomic<uint64_t>, midi::g_maxControllerSurfaces> m_controllerSurfacePorts{};
		rt::SpscQueue<RemoteControlEvent> m_remoteControls{1024}; // remote messages, for the command thread
		// MIDI output: what the audio thread queued, the open outputs by slot and their keys, and the thread that
		// sends to them, woken by the audio thread.
		rt::SpscQueue<Outgoing> m_outgoing{4096};
		std::mutex m_outputMutex; // guards m_outputs between the command thread and the sender
		std::vector<OpenOutput> m_outputs;
		std::vector<std::string> m_outputDevices; // command thread: PortInfo::device of each when it opened
		std::map<std::string, int> m_outputSlots;
		std::vector<std::shared_ptr<midi::MpeOutput>> m_mpeOutputs; // command thread: by output slot
		std::atomic<int> m_outputCount{0};                          // published for queueReset; slots never go away
		rt::Semaphore m_sendWake;
		std::atomic<bool> m_stopSending{false};
		std::thread m_sender;
	};
}
