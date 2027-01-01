// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/audio/device.h"
#include "platform/files.h"
#include "platform/hosttime.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// MIDI ports and their backends. A backend is a kind of MIDI driver (dummy, Windows MIDI, CoreMIDI, ALSA); it lists
// its ports and opens them. Messages are MIDI 1.0 messages (audio::MidiMessage), with the MIDI 2.0 packet they
// translate where the port is MIDI 2.0, stamped with host time; an output port also sends the SysEx ones
// (0xF0 ... 0xF7) that the engine's synchronization makes.
namespace gnubase::midi
{
	struct PortInfo
	{
		std::string id; // what Backend::openInput and openOutput take; stays the same across runs where the OS allows.
						// Unique among the backend's inputs and among its outputs: a device's input and output may
						// share it.
		std::string name;   // the system name
		bool input = true;  // into GNUbase; false: an output
		bool midi2 = false; // the OS speaks MIDI 2.0 with the port
		// What the id stands for now: another value than in the last listing means another device, or the same one
		// connected again, so that a port opened before is dead. Empty where the backend can't tell.
		std::string device;
	};

	// Gets each message of an input port with the host time it arrived. Called on a driver thread, which may be a
	// real-time one (JACK's process thread): must not block or allocate.
	using Receiver = std::function<void(const audio::MidiMessage& message, HostTime time)>;

	// An open input port. Destroying it closes the port; its receiver isn't called after that.
	class Input
	{
	public:
		Input() = default;
		virtual ~Input() = default;
		Input(const Input&) = delete;
		Input& operator=(const Input&) = delete;
	};

	// An open output port. Destroying it closes the port.
	class Output
	{
	public:
		Output() = default;
		virtual ~Output() = default;
		Output(const Output&) = delete;
		Output& operator=(const Output&) = delete;

		// Sends a message at a host time, or now if that time has passed. Not on audio threads.
		virtual void send(const audio::MidiMessage& message, HostTime time) = 0;

		// Waits until the messages sent so far are out, those for a later time too, but no longer than until: before
		// the port closes, which may drop the rest. The default is for ports that hold none.
		virtual void flush(HostTime /*until*/) {}
	};

	// A kind of MIDI driver. It lists its ports and opens them.
	class Backend
	{
	public:
		Backend() = default;
		virtual ~Backend() = default;
		Backend(const Backend&) = delete;
		Backend& operator=(const Backend&) = delete;

		virtual std::string name() const = 0; // e.g. "dummy", "winmm"

		// The name of another backend, after this one in makeBackends, that has the same devices: one of the two is
		// used, this one where the user chose it and its ports can be listed. Empty for a backend that stands alone.
		virtual std::string replaces() const { return {}; }

		// The ports there are now. Throws std::runtime_error if the driver can't list them.
		virtual std::vector<PortInfo> ports() = 0;

		// Open a port. Throw std::runtime_error if they can't, e.g. for an unknown port.
		virtual std::unique_ptr<Input> openInput(const std::string& id, Receiver receiver) = 0;
		virtual std::unique_ptr<Output> openOutput(const std::string& id) = 0;

		// Called when ports appear or disappear (hot-plug), on any thread but an audio thread. Set it before listing or
		// opening ports.
		void onPortsChanged(std::function<void()> handler) { m_portsChanged = std::move(handler); }

	protected:
		void portsChanged() const
		{
			if (m_portsChanged)
				m_portsChanged();
		}

	private:
		std::function<void()> m_portsChanged;
	};

	// The bytes a MIDI 1.0 message with this status byte has, 1 to 3; 0 for SysEx and data bytes, which don't start
	// a message of their own (an output port sends a SysEx as one, from a message whose bytes start with 0xF0).
	constexpr int messageSize(uint8_t status) noexcept
	{
		if (status < 0x80 || status == 0xf0 || status == 0xf7)
			return 0;
		if (status < 0xf0)
			return (status & 0xe0) == 0xc0 ? 2 : 3; // program change and channel pressure have one data byte
		if (status == 0xf1 || status == 0xf3)
			return 2;
		return status == 0xf2 ? 3 : 1;
	}

	// The MIDI backends this build has, the dummy backend last. When the environment has g_noSystemMidiVariable set,
	// only the dummy backend is left: ports of the machine and of other programs, which come and go as they like, then
	// don't reach the engine.
	std::vector<std::unique_ptr<Backend>> makeBackends(
		const files::Environment& environment = files::processEnvironment);
	inline constexpr const char* g_noSystemMidiVariable = "GNUBASE_NO_SYSTEM_MIDI";
}
