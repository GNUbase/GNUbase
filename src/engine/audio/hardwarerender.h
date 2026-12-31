// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/midiports.h"
#include "platform/audio/device.h"
#include "platform/hosttime.h"
#include "platform/midi/port.h"
#include "platform/rt/spscqueue.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

// Rendering through external effects and instruments in real time (#1867, reference manual p. 51,
// docs/features/external-hardware.md).
namespace gnubase::engine
{
	class JobContext;

	// Connects a render's private engine to the live engine's audio device while it plays through external hardware.
	// The render runs behind the device: a block is rendered once the device has brought its inputs, and what it sends
	// leaves with the device's block buffered() frames later. So each has that long to be late, and the hardware's
	// return comes that much later than it does live, which latency() counts in. One render uses it once: the job's
	// thread renders, and the live audio thread plays.
	class HardwareRender
	{
	public:
		// The live device as it was when the export began. The render finds the external hardware's ports by it.
		struct Setup
		{
			std::vector<std::string> inputPorts;
			std::vector<std::string> outputPorts;
			uint32_t roundTrip = 0; // the device's input and output latency, in frames
			double sampleRate = 48000.0;
			uint32_t blockSize = 0;
			std::map<std::string, int> midi; // the external instruments' MIDI output ports: their live slots by key
			// The synchronization destinations, the MIDI clock's and the timecode's, which the render drives while it
			// plays (#3334): their live slots by key too.
			std::map<std::string, int> sync;
			uint64_t device = 0;  // AudioEngine::HardwareAccess::device
			bool offline = false; // the dummy device, which audio.render drives while it stands
		};

		explicit HardwareRender(Setup setup);

		const Setup& setup() const { return m_setup; }
		uint32_t buffered() const { return m_buffered; }
		uint32_t latency() const { return m_setup.roundTrip + m_buffered; }
		// The MIDI backends of the private engine: the ports of setup.midi and setup.sync, whose messages the live
		// engine sends. Their times are nanoseconds of the render, not host times.
		std::vector<std::unique_ptr<gnubase::midi::Backend>> midiBackends();
		HostTime timeOf(uint64_t frame) const noexcept;

		// The job's thread, around each block of the render. Waits for the block's inputs; throws CommandError if the
		// device stopped or the render came too late.
		void begin(uint32_t frames, const JobContext& job);
		const float* const* inputs() const noexcept { return m_inputs.data(); }
		float* const* sends() const noexcept { return m_sends.data(); } // silent after begin
		void end(uint32_t frames) noexcept;                             // what is in sends() leaves

		// The live audio thread, once per block, after the graph: takes the device's inputs, and adds the sends that
		// are due to its outputs and queues the MIDI messages.
		void process(const audio::DeviceBlock& block, MidiPorts& midi, HostTime portTime, uint64_t overloads) noexcept;
		// The live audio thread, or whoever keeps it from running: ends what plays at the MIDI ports, at the first
		// block and after the last.
		void resetMidi(MidiPorts& midi, HostTime portTime) noexcept;
		bool plays(int midiSlot) const noexcept;
		const std::vector<int>& midiSlots() const noexcept { return m_midiSlots; }
		bool started() const noexcept { return m_started; } // the live audio thread's

		// Any thread: whether a block of that many frames would find its sends rendered.
		bool ready(uint32_t frames) const noexcept;
		void fail(const char* reason) noexcept; // reason: a literal
		void finish() noexcept { m_finished.store(true, std::memory_order_release); }
		bool finished() const noexcept { return m_finished.load(std::memory_order_acquire); }

	private:
		class MidiBackend;
		class MidiOutput;
		struct Message
		{
			uint64_t frame = 0; // of the render
			int slot = 0;
			audio::MidiMessage message;
		};
		void sendMidi(int slot, const audio::MidiMessage& message, HostTime time);

		Setup m_setup;
		uint32_t m_buffered;
		size_t m_frames;                 // of the two rings, by frame modulo m_frames
		std::vector<float> m_inputRing;  // input ports x m_frames
		std::vector<float> m_outputRing; // output ports x m_frames
		std::atomic<uint64_t> m_captured{0};
		std::atomic<uint64_t> m_rendered{0};
		std::atomic<const char*> m_failure{nullptr};
		std::atomic<bool> m_finished{false};
		// One producer at a time, as the private engine's MidiPorts sends under a lock.
		rt::SpscQueue<Message> m_messages{16384};

		// The job's: a block's audio.
		std::vector<float> m_inputBlock;
		std::vector<float> m_sendBlock;
		std::vector<const float*> m_inputs;
		std::vector<float*> m_sends;

		// The live audio thread's.
		bool m_started = false;
		uint64_t m_overloads = 0;
		std::vector<int> m_midiSlots;
		std::vector<MidiPorts::HeldNotes> m_held; // by m_midiSlots
		// Taken from m_messages and not due yet, in its order: a render block's messages come track by track, so a due
		// one can follow one that isn't.
		std::vector<Message> m_pending;
		audio::MidiBuffer m_message{1};
	};
}
