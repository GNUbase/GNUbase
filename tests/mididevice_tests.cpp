// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/midiports.h"
#include "engine/engine.h"
#include "engine/graph/events.h"
#include "engine/settings/usersettings.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "platform/midi/inputqueue.h"
#include "platform/midi/port.h"
#include "platform/midi/ump.h"
#include "testutils/testutils.h"
#ifdef _WIN32
#include "platform/midi/winmm.h"
#include "platform/midi/wms.h"
#include "testutils/fakewms.h"
#endif
#ifdef __APPLE__
#include "platform/midi/coremidi.h"

#include <CoreMIDI/CoreMIDI.h>
#endif
#ifdef __linux__
#include "platform/audio/jack.h"
#include "platform/jacklibrary.h"
#include "platform/midi/alsaseq.h"
#include "platform/midi/jackmidi.h"

#include <alsa/asoundlib.h>
#include <poll.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::midi;
using gnubase::HostTime;
using gnubase::hostTime;
using gnubase::audio::DeviceBlock;
using gnubase::audio::MidiBuffer;
using gnubase::audio::MidiMessage;

namespace
{
	constexpr HostTime g_ms = 1000000;

	MidiMessage noteOn(uint8_t pitch)
	{
		MidiMessage message;
		message.size = 3;
		message.bytes = {0x90, pitch, 100};
		return message;
	}

	MidiMessage noteOff(uint8_t pitch)
	{
		MidiMessage message;
		message.size = 3;
		message.bytes = {0x80, pitch, 0};
		return message;
	}

	// Collects what an input port receives.
	class Inbox
	{
	public:
		// Room for what tests send: receivers may run in real-time code, which doesn't allocate.
		Inbox() { m_messages.reserve(256); }

		Receiver receiver()
		{
			return [this](const MidiMessage& message, HostTime time)
			{
				const std::scoped_lock lock(m_mutex);
				m_messages.emplace_back(message, time);
			};
		}

		std::vector<std::pair<MidiMessage, HostTime>> messages()
		{
			const std::scoped_lock lock(m_mutex);
			return m_messages;
		}

		// False if fewer than count messages arrived within test::g_waitTimeout.
		bool waitFor(size_t count)
		{
			const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
			while (messages().size() < count)
			{
				if (std::chrono::steady_clock::now() > deadline)
					return false;
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			return true;
		}

	private:
		std::mutex m_mutex;
		std::vector<std::pair<MidiMessage, HostTime>> m_messages;
	};

	// Devices that all have the name "Keys", told apart by their ids as WinMM and ALSA do: "Keys", "Keys #2" and so
	// on, in the order they are listed. A device's input and output open once at a time, as with most drivers.
	class TwinBackend : public Backend
	{
	public:
		std::vector<int> devices;              // the numbers of those connected
		std::vector<std::pair<int, int>> sent; // device and pitch of each message to an output
		int opened = 0;

		std::string name() const override { return "twin"; }

		std::vector<PortInfo> ports() override
		{
			std::vector<PortInfo> ports;
			for (const bool input : {true, false})
				for (size_t i = 0; i < devices.size(); ++i)
					ports.push_back({i == 0 ? "Keys" : "Keys #" + std::to_string(i + 1), "Keys", input, false,
						std::to_string(devices[i])});
			return ports;
		}

		std::unique_ptr<Input> openInput(const std::string& id, Receiver receiver) override
		{
			const int device = open(id, m_receivers.count(deviceOf(id)) != 0);
			m_receivers[device] = std::move(receiver);
			return std::make_unique<TwinInput>(*this, device);
		}

		std::unique_ptr<Output> openOutput(const std::string& id) override
		{
			const int device = open(id, m_outputs.count(deviceOf(id)) != 0);
			m_outputs.insert(device);
			return std::make_unique<TwinOutput>(*this, device);
		}

		// A connected device plays a note; nothing arrives if its input isn't open.
		void play(int device, uint8_t pitch, HostTime time)
		{
			if (const auto found = m_receivers.find(device); found != m_receivers.end())
				found->second(noteOn(pitch), time);
		}

	private:
		class TwinInput : public Input
		{
		public:
			TwinInput(TwinBackend& backend, int device) : m_backend(backend), m_device(device) {}
			~TwinInput() override { m_backend.m_receivers.erase(m_device); }
			TwinInput(const TwinInput&) = delete;
			TwinInput& operator=(const TwinInput&) = delete;

		private:
			TwinBackend& m_backend;
			int m_device;
		};

		class TwinOutput : public Output
		{
		public:
			TwinOutput(TwinBackend& backend, int device) : m_backend(backend), m_device(device) {}
			~TwinOutput() override { m_backend.m_outputs.erase(m_device); }
			TwinOutput(const TwinOutput&) = delete;
			TwinOutput& operator=(const TwinOutput&) = delete;
			void send(const MidiMessage& message, HostTime /*time*/) override
			{
				const std::vector<int>& there = m_backend.devices;
				if (std::find(there.begin(), there.end(), m_device) != there.end())
					m_backend.sent.emplace_back(m_device, message.bytes[1]);
			}

		private:
			TwinBackend& m_backend;
			int m_device;
		};

		int deviceOf(const std::string& id) const
		{
			const size_t index = id == "Keys" ? 0 : std::stoul(id.substr(6)) - 1;
			if (index >= devices.size())
				throw std::runtime_error("no MIDI port " + id);
			return devices[index];
		}

		int open(const std::string& id, bool taken)
		{
			if (taken)
				throw std::runtime_error(id + " is open already");
			++opened;
			return deviceOf(id);
		}

		std::map<int, Receiver> m_receivers; // of the open inputs, by device
		std::set<int> m_outputs;             // the devices of the open outputs
	};

	// What every MIDI backend promises: the same suite runs against the dummy backend in CI and against the hardware
	// backends locally. With a loopback, an output named sendTo wired to an input named receiveFrom, it also sends and
	// receives.
	void checkContract(Backend& backend, const std::string& sendTo, const std::string& receiveFrom)
	{
		INFO("backend " << backend.name());
		const std::vector<PortInfo> ports = backend.ports();
		std::set<std::pair<std::string, bool>> ids;
		for (const PortInfo& port : ports)
		{
			CHECK(!port.id.empty());
			CHECK(!port.name.empty());
			CHECK(ids.insert({port.id, port.input}).second);
		}
		Inbox inbox;
		CHECK_THROWS_AS(backend.openInput("no such port", inbox.receiver()), std::runtime_error);
		CHECK_THROWS_AS(backend.openOutput("no such port"), std::runtime_error);
		Inbox others; // what other programs send meanwhile
		for (const PortInfo& port : ports)
		{
			// The loopbacks of the other tests running now, one of which is held exclusively.
			if (port.name.rfind("GNUbase test", 0) == 0 && port.name != sendTo && port.name != receiveFrom)
				continue;
			INFO("port " << port.id);
			try
			{
				const bool opened = port.input ? backend.openInput(port.id, others.receiver()) != nullptr
											   : backend.openOutput(port.id) != nullptr;
				CHECK(opened);
			}
			catch (const std::runtime_error& error)
			{
				// Ports of other programs, such as the other tests running now, may go once they are listed: only a
				// port that is still there must open.
				INFO(error.what());
				const std::vector<PortInfo> now = backend.ports();
				CHECK(std::none_of(now.begin(), now.end(), [&port](const PortInfo& each)
					{ return each.id == port.id && each.input == port.input && each.device == port.device; }));
			}
		}
		if (sendTo.empty())
			return;

		INFO("loopback from " << sendTo << " to " << receiveFrom);
		const auto named = [&ports, &sendTo, &receiveFrom](bool input)
		{
			return std::find_if(ports.begin(), ports.end(),
				[&name = input ? receiveFrom : sendTo, input](const PortInfo& port)
				{ return port.input == input && port.name == name; });
		};
		REQUIRE(named(true) != ports.end());
		REQUIRE(named(false) != ports.end());
		auto input = backend.openInput(named(true)->id, inbox.receiver());
		auto output = backend.openOutput(named(false)->id);

		// Sent now and scheduled 50 ms ahead: each arrives with a host time no earlier than it was sent at.
		const HostTime sent = hostTime();
		output->send(noteOn(60), sent);
		const HostTime scheduled = hostTime() + (50 * g_ms);
		output->send(noteOn(62), scheduled);
		REQUIRE(inbox.waitFor(2));
		const auto received = inbox.messages();
		CHECK(received[0].first.bytes == noteOn(60).bytes);
		CHECK(received[0].second >= sent - g_ms);
		CHECK(received[0].second <= hostTime());
		CHECK(received[1].first.bytes == noteOn(62).bytes);
		CHECK(received[1].second >= scheduled - g_ms);

		// A closed input receives nothing.
		input.reset();
		output->send(noteOn(64), hostTime());
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		CHECK(inbox.messages().size() == 2);

		// The loopback may be shared, as the IAC bus is: whatever else listens to it isn't left with notes sounding.
		// Flushed, the output closes only once they are out, though they are due later (#2944).
		Inbox last;
		input = backend.openInput(named(true)->id, last.receiver());
		for (const uint8_t pitch : std::array<uint8_t, 3>{60, 62, 64})
			output->send(noteOff(pitch), hostTime() + (50 * g_ms));
		output->flush(hostTime() + std::chrono::nanoseconds(gnubase::test::g_waitTimeout).count());
		output.reset();
		CHECK(last.waitFor(3));
	}

#ifdef __APPLE__
	// A loopback of virtual ports: a virtual destination that passes what it receives on to a virtual source of the
	// same name, timestamps and all.
	class VirtualLoopback
	{
	public:
		explicit VirtualLoopback(const char* name)
		{
			const CFStringRef text = CFStringCreateWithCString(nullptr, name, kCFStringEncodingUTF8);
			REQUIRE(MIDIClientCreateWithBlock(text, &m_client, nullptr) == noErr);
			REQUIRE(MIDISourceCreateWithProtocol(m_client, text, kMIDIProtocol_1_0, &m_source) == noErr);
			const MIDIEndpointRef source = m_source;
			REQUIRE(MIDIDestinationCreateWithProtocol(m_client, text, kMIDIProtocol_1_0, &m_destination,
						^(const MIDIEventList* list, void* /*refCon*/) {
						  MIDIReceivedEventList(source, list);
						}) == noErr);
			CFRelease(text);
		}

		// The client stays: CoreMIDI advises against disposing clients.
		~VirtualLoopback()
		{
			MIDIEndpointDispose(m_destination);
			MIDIEndpointDispose(m_source);
		}

		VirtualLoopback(const VirtualLoopback&) = delete;
		VirtualLoopback& operator=(const VirtualLoopback&) = delete;

	private:
		MIDIClientRef m_client = 0;
		MIDIEndpointRef m_source = 0;
		MIDIEndpointRef m_destination = 0;
	};
#endif

#ifdef _WIN32
	// The names of a backend's inputs or outputs.
	std::vector<std::string> portNames(Backend& backend, bool input)
	{
		std::vector<std::string> names;
		for (const PortInfo& port : backend.ports())
			if (port.input == input)
				names.push_back(port.name);
		return names;
	}

	PortInfo portNamed(Backend& backend, const std::string& name, bool input)
	{
		INFO("port " << name);
		const std::vector<PortInfo> ports = backend.ports();
		const auto found = std::find_if(ports.begin(), ports.end(),
			[&name, input](const PortInfo& port) { return port.name == name && port.input == input; });
		REQUIRE(found != ports.end());
		return *found;
	}

	gnubase::midi::WmsOptions with(const gnubase::test::FakeWms& api)
	{
		gnubase::midi::WmsOptions options;
		options.factories = api.factories();
		return options;
	}
#endif

#if defined(__APPLE__) || defined(__linux__)
	bool hasPort(Backend& backend, const std::string& name)
	{
		const std::vector<PortInfo> ports = backend.ports();
		return std::any_of(ports.begin(), ports.end(), [&name](const PortInfo& port) { return port.name == name; });
	}

	// False if the condition isn't true within test::g_waitTimeout.
	template <typename Condition> bool eventually(Condition condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (!condition())
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		return true;
	}
#endif

#ifdef __linux__
	bool required(const char* variable)
	{
		const char* value = std::getenv(variable);
		return value != nullptr && std::string(value) == "1";
	}

	// A sequencer client with a port that passes what it receives on to its subscribers, as the kernel's Midi Through
	// port does, without snd-seq-dummy.
	class SeqLoopback
	{
	public:
		explicit SeqLoopback(const char* name)
		{
			REQUIRE(snd_seq_open(&m_seq, "default", SND_SEQ_OPEN_DUPLEX, SND_SEQ_NONBLOCK) >= 0);
			snd_seq_set_client_name(m_seq, name);
			m_port = snd_seq_create_simple_port(m_seq, name,
				SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ | SND_SEQ_PORT_CAP_WRITE |
					SND_SEQ_PORT_CAP_SUBS_WRITE,
				SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
			REQUIRE(m_port >= 0);
			m_thread = std::thread([this] { pass(); });
		}

		~SeqLoopback()
		{
			m_stopping = true;
			m_thread.join();
			snd_seq_close(m_seq);
		}

		SeqLoopback(const SeqLoopback&) = delete;
		SeqLoopback& operator=(const SeqLoopback&) = delete;

		snd_seq_addr_t address() const
		{
			return {static_cast<unsigned char>(snd_seq_client_id(m_seq)), static_cast<unsigned char>(m_port)};
		}

	private:
		void pass()
		{
			std::vector<pollfd> descriptors(static_cast<size_t>(snd_seq_poll_descriptors_count(m_seq, POLLIN)));
			snd_seq_poll_descriptors(m_seq, descriptors.data(), static_cast<unsigned>(descriptors.size()), POLLIN);
			while (!m_stopping)
			{
				poll(descriptors.data(), descriptors.size(), 10);
				snd_seq_event_t* event = nullptr;
				while (snd_seq_event_input(m_seq, &event) >= 0 && event != nullptr)
				{
					snd_seq_ev_set_source(event, m_port);
					snd_seq_ev_set_subs(event);
					snd_seq_ev_set_direct(event);
					snd_seq_event_output_direct(m_seq, event);
				}
			}
		}

		snd_seq_t* m_seq = nullptr;
		int m_port = 0;
		std::atomic<bool> m_stopping{false};
		std::thread m_thread;
	};

	// As if a JACK audio device were open, without which the JACK MIDI backend has no ports.
	struct JackAudioDeviceOpen
	{
		JackAudioDeviceOpen() { ++gnubase::g_jackAudioDevicesOpen; }
		~JackAudioDeviceOpen() { --gnubase::g_jackAudioDevicesOpen; }
		JackAudioDeviceOpen(const JackAudioDeviceOpen&) = delete;
		JackAudioDeviceOpen& operator=(const JackAudioDeviceOpen&) = delete;
	};

	// A JACK client "gnubase-test-midi" that passes what its MIDI input "in" receives on to its MIDI output "out", in
	// the same cycle.
	class JackLoopback
	{
	public:
		// Null if libjack is missing or no JACK server runs.
		static std::unique_ptr<JackLoopback> start()
		{
			const gnubase::JackLibrary* jack = nullptr;
			try
			{
				jack = &gnubase::JackLibrary::get("libjack.so.0");
			}
			catch (const std::exception&)
			{
				return nullptr;
			}
			jack_client_t* client = jack->clientOpen("gnubase-test-midi", JackNoStartServer, nullptr);
			return client != nullptr ? std::make_unique<JackLoopback>(*jack, client) : nullptr;
		}

		JackLoopback(const gnubase::JackLibrary& jack, jack_client_t* client) : m_jack(jack), m_client(client)
		{
			m_in = jack.portRegister(m_client, "in", JACK_DEFAULT_MIDI_TYPE, JackPortIsInput, 0);
			m_out = jack.portRegister(m_client, "out", JACK_DEFAULT_MIDI_TYPE, JackPortIsOutput, 0);
			REQUIRE(m_in != nullptr);
			REQUIRE(m_out != nullptr);
			jack.setProcessCallback(m_client, &JackLoopback::process, this);
			REQUIRE(jack.activate(m_client) == 0);
		}

		~JackLoopback() { m_jack.clientClose(m_client); } // removes its ports

		JackLoopback(const JackLoopback&) = delete;
		JackLoopback& operator=(const JackLoopback&) = delete;

		// Writes a note on to "out" in the middle of the next cycle and returns the time a client downstream, which
		// reads it in the same cycle, stamps it with: as the server's cycle times have it, what arrives in a cycle
		// spans the cycle before (#402). 0 if the server doesn't tell its cycle times.
		HostTime inject()
		{
			m_injected = -1;
			m_inject = true;
			while (m_injected.load() == -1)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			return m_injected.load();
		}

	private:
		static int process(jack_nframes_t frames, void* data)
		{
			auto& self = *static_cast<JackLoopback*>(data);
			void* in = self.m_jack.portGetBuffer(self.m_in, frames);
			void* out = self.m_jack.portGetBuffer(self.m_out, frames);
			self.m_jack.midiClearBuffer(out);
			const uint32_t count = self.m_jack.midiGetEventCount(in);
			for (uint32_t i = 0; i < count; ++i)
			{
				jack_midi_event_t event{};
				if (self.m_jack.midiEventGet(&event, in, i) == 0)
					self.m_jack.midiEventWrite(out, event.time, event.buffer, event.size);
			}
			if (self.m_inject.exchange(false))
			{
				const uint32_t frame = frames / 2;
				self.m_jack.midiEventWrite(out, frame, noteOn(60).bytes.data(), 3);
				const gnubase::JackLibrary::Cycle cycle = self.m_jack.cycle(self.m_client);
				self.m_injected = cycle.period == 0 ? 0 : cycle.start - cycle.period + (cycle.period * frame / frames);
			}
			return 0;
		}

		const gnubase::JackLibrary& m_jack;
		jack_client_t* m_client = nullptr;
		jack_port_t* m_in = nullptr;
		jack_port_t* m_out = nullptr;
		std::atomic<bool> m_inject{false};
		std::atomic<HostTime> m_injected{0};
	};
#endif

	// MidiPorts with the dummy inputs "Keys" and "Other", and what they play in a block.
	struct HeldInputs
	{
		// Each event as its status byte, key and whether it is on, in the order they come.
		using Events = std::vector<std::vector<int>>;

		HeldInputs()
		{
			auto dummy = std::make_unique<DummyBackend>();
			backend = dummy.get();
			backend->addLoopback("Keys");
			backend->addLoopback("Other");
			std::vector<std::unique_ptr<Backend>> backends;
			backends.push_back(std::move(dummy));
			ports = std::make_unique<gnubase::engine::MidiPorts>(settings, std::move(backends));
			ports->refresh();
			keys = backend->openOutput("Keys");
			other = backend->openOutput("Other");
		}

		static void send(Output& output, std::array<uint8_t, MidiMessage::g_maxBytes> bytes)
		{
			MidiMessage message;
			message.size = 3;
			message.bytes = bytes;
			output.send(message, hostTime());
		}

		// Changes the settings of the input "Keys", as midi.setPort does.
		void setKeys(const gnubase::engine::Json& setting)
		{
			settings.set("midi.portSettings", gnubase::engine::Json{{"dummy/in/Keys", setting}});
			const gnubase::engine::Json parameters = gnubase::engine::Json::object();
			gnubase::engine::CommandContext context(parameters);
			ports->applySettings(context);
		}

		void unplugKeys() const
		{
			backend->removeLoopback("Keys");
			ports->refresh();
		}

		// The next block's events of all MIDI inputs; single has those of Keys alone, pads those of the chord pads.
		Events take()
		{
			MidiBuffer midiIn(8);
			MidiBuffer midiOut(8);
			gnubase::engine::graph::EventBuffer allInputs(64);
			gnubase::engine::MidiPorts::PadBuffers padOutput;
			for (MidiBuffer& buffer : padOutput)
				buffer = MidiBuffer(64);
			gnubase::engine::PortInputs inputs(64);
			inputs.hashes[0] = gnubase::engine::chordPadPortHash("dummy/in/Keys");
			// All that was sent so far came before this block.
			const DeviceBlock block{nullptr, nullptr, 480, 1000, hostTime() + g_ms, midiIn, midiOut};
			ports->take(block, 48000.0, allInputs, padOutput, padKeys, inputs);
			single = events(inputs.events[0]);
			pads.clear();
			for (const MidiMessage& message : padOutput[0])
				pads.push_back({message.bytes[0], message.bytes[1]});
			return events(allInputs);
		}

		static Events events(const gnubase::engine::graph::EventBuffer& buffer)
		{
			using Type = gnubase::engine::graph::ProcessEvent::Type;
			Events result;
			for (const gnubase::engine::graph::ProcessEvent& event : buffer)
			{
				int status = 0xB0;
				if (event.type == Type::NoteOn || event.type == Type::NoteOff)
					status = event.type == Type::NoteOn ? 0x90 : 0x80;
				result.push_back({status | event.channel, event.key,
					static_cast<int>(event.type != Type::NoteOff && !gnubase::engine::graph::endsNotes(event))});
			}
			return result;
		}

		gnubase::engine::settings::Store settings{gnubase::engine::settings::userFormat()};
		DummyBackend* backend = nullptr;
		std::unique_ptr<gnubase::engine::MidiPorts> ports;
		std::unique_ptr<Output> keys;
		std::unique_ptr<Output> other;
		gnubase::engine::ChordPadKeys padKeys;
		Events single;
		Events pads;
	};

	struct Taken
	{
		int port = 0;
		MidiMessage message;
	};

	std::vector<Taken> take(InputQueue& queue, HostTime blockTime)
	{
		std::vector<Taken> taken;
		queue.take(blockTime, 48000.0, 480, // 10 ms
			[&taken](int port, const MidiMessage& message) { taken.push_back({port, message}); });
		return taken;
	}
}

TEST_CASE("MIDI input lands in the block after it arrived, at the offset of its arrival", "[unit]")
{
	const HostTime block = 1000 * g_ms;
	InputQueue queue(16);
	queue.push(0, noteOn(60), block - (10 * g_ms)); // when the block before started
	queue.push(1, noteOn(61), block - (5 * g_ms));
	queue.push(0, noteOn(62), block - 1);
	queue.push(0, noteOn(63), block + g_ms); // for the next block

	std::vector<Taken> taken = take(queue, block);
	REQUIRE(taken.size() == 3);
	CHECK(taken[0].port == 0);
	CHECK(taken[0].message.offset == 0);
	CHECK(taken[1].port == 1);
	CHECK(taken[1].message.offset == 240);
	CHECK(taken[2].message.offset == 479);
	CHECK(taken[2].message.bytes == noteOn(62).bytes);

	taken = take(queue, block + (10 * g_ms));
	REQUIRE(taken.size() == 1);
	CHECK(taken[0].message.offset == 48);
	CHECK(take(queue, block + (20 * g_ms)).empty());
}

TEST_CASE("late MIDI input goes to the start of its block, and offsets never decrease", "[unit]")
{
	const HostTime block = 1000 * g_ms;
	InputQueue queue(16);
	queue.push(0, noteOn(60), block - (50 * g_ms)); // the block came late
	queue.push(0, noteOn(61), block - (2 * g_ms));
	queue.push(1, noteOn(62), block - (5 * g_ms)); // another port's driver was slower to deliver
	const std::vector<Taken> taken = take(queue, block);
	REQUIRE(taken.size() == 3);
	CHECK(taken[0].message.offset == 0);
	CHECK(taken[1].message.offset == 384);
	CHECK(taken[2].message.offset == 384);
}

TEST_CASE("a full MIDI input queue drops and counts, and clear empties it", "[unit]")
{
	const HostTime block = 1000 * g_ms;
	InputQueue queue(2);
	CHECK(queue.push(0, noteOn(60), block + g_ms)); // waits for a later block
	CHECK(queue.push(0, noteOn(61), block));
	CHECK(!queue.push(0, noteOn(62), block));
	CHECK(queue.dropped() == 1);
	CHECK(take(queue, block).empty());
	queue.clear();
	CHECK(take(queue, block + (100 * g_ms)).empty());
}

TEST_CASE("the dummy MIDI backend keeps the port contract and reports loopbacks plugged in and out", "[unit]")
{
	DummyBackend backend;
	int changes = 0;
	backend.onPortsChanged([&changes] { ++changes; });
	CHECK(backend.ports().empty());
	checkContract(backend, "", "");

	backend.addLoopback("Loop");
	CHECK(changes == 1);
	const std::vector<PortInfo> ports = backend.ports();
	REQUIRE(ports.size() == 2);
	CHECK(ports[0].input);
	CHECK(!ports[1].input);
	CHECK(ports[1].id == "Loop");
	{
		// Another listener on the loopback hears every note the contract plays end again (#357).
		Inbox listener;
		const auto listening = backend.openInput("Loop", listener.receiver());
		checkContract(backend, "Loop", "Loop");
		std::map<uint8_t, int> sounding;
		for (const auto& received : listener.messages())
		{
			CHECK(received.first.size == 3); // a size-0 note off would go out of JACK as an empty event
			const uint8_t pitch = received.first.bytes[1];
			if (received.first == noteOn(pitch))
				++sounding[pitch];
			else if (received.first == noteOff(pitch))
				--sounding[pitch];
		}
		CHECK(sounding.size() == 3);
		for (const auto& [pitch, count] : sounding)
		{
			INFO("pitch " << int{pitch});
			CHECK(count == 0);
		}
	}

	Inbox inbox;
	const auto input = backend.openInput("Loop", inbox.receiver());
	const auto output = backend.openOutput("Loop");
	backend.removeLoopback("Loop");
	CHECK(changes == 2);
	CHECK(backend.ports().empty());
	output->send(noteOn(60), hostTime()); // the ports of an unplugged device are silent
	CHECK(inbox.messages().empty());
	CHECK_THROWS_AS(backend.openInput("Loop", inbox.receiver()), std::runtime_error);
}

TEST_CASE("a dummy loopback passes a note-on attribute only when it is a MIDI 2.0 loopback", "[unit]")
{
	DummyBackend backend;
	backend.addLoopback("Midi1");
	backend.addLoopback("Midi2", true);
	const std::vector<PortInfo> ports = backend.ports();
	REQUIRE(ports.size() == 4);
	CHECK(!ports[0].midi2);
	CHECK(!ports[1].midi2);
	CHECK(ports[2].midi2);
	CHECK(ports[3].midi2);

	Inbox midi1;
	Inbox midi2;
	const auto input1 = backend.openInput("Midi1", midi1.receiver());
	const auto input2 = backend.openInput("Midi2", midi2.receiver());
	const auto output1 = backend.openOutput("Midi1");
	const auto output2 = backend.openOutput("Midi2");
	MidiMessage attributed = noteOn(60);
	attributed.attributeType = 0x11;
	attributed.attributeData = 0xA000;
	const HostTime now = hostTime();
	output1->send(attributed, now);
	output2->send(attributed, now);
	REQUIRE(midi1.waitFor(1));
	REQUIRE(midi2.waitFor(1));

	const MidiMessage plain = midi1.messages()[0].first;
	CHECK(plain.size == 3);
	CHECK(plain.bytes == attributed.bytes);
	CHECK(plain.attributeType == 0);
	CHECK(plain.attributeData == 0);
	const MidiMessage kept = midi2.messages()[0].first;
	CHECK(kept.size == 3);
	CHECK(kept.bytes == attributed.bytes);
	CHECK(kept.attributeType == 0x11);
	CHECK(kept.attributeData == 0xA000);
}

TEST_CASE("MIDI 2.0 channel voice packets translate to MIDI 1.0 messages", "[unit]")
{
	// UMP type 4 channel voice packets: a note on, group 0, channel 2, pitch 60, full velocity; one on channel 1,
	// pitch 62, velocity half up with Pizzicato's attribute (0x11, subclass 0xA); a program change on channel 1
	// with bank 5/7 and program 42; a registered controller (RPN 1/2) on channel 4 with value 0x820; a note on on
	// channel 1, pitch 64, velocity 256 (which MIDI 1.0 takes as velocity 1); and an assignable controller (NRPN
	// 3/4) on channel 5 with value 0x1234.
	const std::array<std::pair<uint32_t, uint32_t>, 6> packets{{{0x40913c00, 0xffff0000}, {0x40903e11, 0x8000a000},
		{0x40c00001, 0x2a000507}, {0x40230102, 0x20800000}, {0x40904000, 0x01000000}, {0x40340304, 0x48d00000}}};
	const auto midi = [](std::array<uint8_t, MidiMessage::g_maxBytes> bytes, uint8_t size = 3,
						  uint8_t attributeType = 0, uint16_t attributeData = 0)
	{
		MidiMessage message;
		message.size = size;
		message.bytes = bytes;
		message.attributeType = attributeType;
		message.attributeData = attributeData;
		return message;
	};
	const std::vector<MidiMessage> expected{
		midi({0x91, 60, 127}),                 // the first note on
		midi({0x90, 62, 64}, 3, 0x11, 0xa000), // with Pizzicato's attribute
		midi({0xb0, 0, 5}),                    // the program change's bank select MSB
		midi({0xb0, 32, 7}),                   // and LSB
		midi({0xc0, 42, 0}, 2),                // the program change
		midi({0xb3, 101, 1}),                  // the RPN's number MSB
		midi({0xb3, 100, 2}),                  // and LSB
		midi({0xb3, 6, 0x10}),                 // its value's MSB
		midi({0xb3, 38, 0x20}),                // and LSB
		midi({0x90, 64, 1}),                   // the low-velocity note on
		midi({0xb4, 99, 3}),                   // the NRPN's number MSB
		midi({0xb4, 98, 4}),                   // and LSB
		midi({0xb4, 6, 0x24}),                 // its value's MSB
		midi({0xb4, 38, 0x34}),                // and LSB
	};
	std::vector<MidiMessage> received;
	for (const auto& [word0, word1] : packets)
	{
		std::array<MidiMessage, 4> messages;
		const size_t count = decodeMidi2Voice(word0, word1, messages);
		for (size_t i = 0; i < count; ++i)
			received.push_back(messages[i]);
	}
	REQUIRE(received.size() == expected.size());
	for (size_t i = 0; i < expected.size(); ++i)
	{
		INFO("message " << i);
		CHECK(received[i].size == expected[i].size);
		CHECK(received[i].bytes == expected[i].bytes);
		CHECK(received[i].attributeType == expected[i].attributeType);
		CHECK(received[i].attributeData == expected[i].attributeData);
	}
}

// Hidden: opens every MIDI port of the machine. Run it on a machine with MIDI ports: gnubase-tests "[hardware]".
// With GNUBASE_TEST_MIDI_LOOPBACK set to a loopback port's name (an output wired to the input of the same name, as
// loopMIDI makes them), or to "output>input" (as Windows MIDI Services' "Loopback A>Loopback B"), it also sends and
// receives through it.
TEST_CASE("every hardware MIDI backend keeps the port contract", "[.hardware]")
{
	const char* variable = std::getenv("GNUBASE_TEST_MIDI_LOOPBACK");
	const std::string loopback = variable != nullptr ? variable : "";
	const size_t arrow = loopback.find('>');
	const std::string sendTo = loopback.substr(0, arrow);
	const std::string receiveFrom = arrow == std::string::npos ? loopback : loopback.substr(arrow + 1);
	int checked = 0;
	// The system's backends too, which the test program leaves out otherwise (GNUBASE_NO_SYSTEM_MIDI).
	for (const std::unique_ptr<Backend>& backend : makeBackends([](const char*) { return std::nullopt; }))
	{
		if (backend->name() == "dummy")
			continue;
		if (!backend->replaces().empty())
		{
			try
			{
				backend->ports();
			}
			catch (const std::runtime_error& error)
			{
				WARN(backend->name() << " isn't used here: " << error.what());
				continue;
			}
		}
		checkContract(*backend, sendTo, receiveFrom);
		++checked;
	}
	CHECK(checked > 0);
}

#ifdef _WIN32
// Only lists ports; the contract suite above opens them ("[hardware]").
TEST_CASE("the WinMM backend lists its ports and refuses unknown ones", "[unit]")
{
	const std::unique_ptr<Backend> backend = makeWinmmBackend();
	std::set<std::pair<std::string, bool>> ids;
	std::vector<std::string> devices;
	for (const PortInfo& port : backend->ports())
	{
		CHECK(!port.name.empty());
		CHECK(ids.insert({port.id, port.input}).second);
		devices.push_back(port.device);
	}
	// The same as long as nothing is plugged in or out, so that MidiPorts leaves open ports alone (#2940).
	std::vector<std::string> again;
	for (const PortInfo& port : backend->ports())
		again.push_back(port.device);
	CHECK(again == devices);
	Inbox inbox;
	CHECK_THROWS_AS(backend->openInput("no such port", inbox.receiver()), std::runtime_error);
	CHECK_THROWS_AS(backend->openOutput("no such port"), std::runtime_error);
}

TEST_CASE("the Windows MIDI Services backend keeps the port contract", "[integration]")
{
	gnubase::test::FakeWms api;
	api.plug({L"loop-a", L"Loop A", true, {}, {}, L"loop-b"});
	api.plug({L"loop-b", L"Loop B", true, {}, {}, L"loop-a"});
	api.plug({L"old", L"Old Synth", false, {}, {}, L""});
	const std::unique_ptr<Backend> backend = makeWmsBackend(with(api));
	checkContract(*backend, "Loop A", "Loop B");
	checkContract(*backend, "Old Synth", "Old Synth");
	CHECK(portNamed(*backend, "Loop A", true).midi2);
	CHECK(!portNamed(*backend, "Old Synth", true).midi2);
	CHECK(api.connections() == 0); // every port closed again

	// A MIDI 1.0 device's port gets MIDI 1.0 packets, a MIDI 2.0 one's the resolution there is.
	MidiMessage fine;
	std::array<MidiMessage, 4> messages;
	REQUIRE(receiveMidi2Voice(0x40903C00, 0x12340000, messages) == 1);
	fine = messages[0];
	const size_t before = api.sent().size();
	backend->openOutput(portNamed(*backend, "Loop A", false).id)->send(fine, hostTime());
	backend->openOutput(portNamed(*backend, "Old Synth", false).id)->send(fine, hostTime());
	const auto sent = api.sent();
	REQUIRE(sent.size() == before + 2);
	CHECK(sent[before].words == std::vector<uint32_t>{0x40903C00, 0x12340000});
	CHECK(sent[before + 1].words == std::vector<uint32_t>{0x20903C09});
}

TEST_CASE("Windows MIDI Services ports are the groups that a device's blocks use", "[integration]")
{
	gnubase::test::FakeWms api;
	// Function blocks count, and the group terminal blocks don't then: one both ways on groups 1 and 2, one that only
	// receives on group 5, and one that is off.
	api.plug(
		{L"synth", L"Synth", true, {{L"Main", 0, 2, 3, true}, {L"Rhythm", 4, 1, 1, true}, {L"Spare", 8, 1, 3, false}},
			{{L"USB", 0, 16, 3, true}}, L""});
	// A USB device without function blocks.
	api.plug({L"keys", L"Keys", true, {}, {{L"Keys Out", 0, 1, 2, true}}, L""});
	const std::unique_ptr<Backend> backend = makeWmsBackend(with(api));
	CHECK(portNames(*backend, true) ==
		std::vector<std::string>{"Synth (Group 1, Main)", "Synth (Group 2, Main)", "Keys"});
	CHECK(portNames(*backend, false) ==
		std::vector<std::string>{"Synth (Group 1, Main)", "Synth (Group 2, Main)", "Synth (Group 5, Rhythm)"});
	const PortInfo second = portNamed(*backend, "Synth (Group 2, Main)", true);
	CHECK(second.id == "synth group 2");

	// Each port gets its group's messages, whole, through one connection, at the service's time.
	Inbox one;
	Inbox two;
	const auto first = backend->openInput(portNamed(*backend, "Synth (Group 1, Main)", true).id, one.receiver());
	auto other = backend->openInput(second.id, two.receiver());
	CHECK(api.connections() == 1);
	LARGE_INTEGER ticks{};
	const HostTime before = hostTime();
	QueryPerformanceCounter(&ticks);
	const HostTime after = hostTime();
	api.play(L"synth", {0x41903C00, 0x12340000, 0x41603C00, 0xA0000000, 0x40803C00, 0x43210000},
		static_cast<uint64_t>(ticks.QuadPart));
	REQUIRE(two.messages().size() == 2);
	CHECK(two.messages()[0].first.packet == std::array<uint32_t, 2>{0x40903C00, 0x12340000});
	CHECK(two.messages()[1].first.packet == std::array<uint32_t, 2>{0x40603C00, 0xA0000000});
	CHECK(two.messages()[0].second >= before - 1000); // the counter ticks in steps of 100 ns
	CHECK(two.messages()[0].second <= after);
	REQUIRE(one.messages().size() == 1);
	other.reset();
	api.play(L"synth", {0x41903C00, 0x12340000}, 0);
	CHECK(two.messages().size() == 2);

	// What is sent goes out on the port's group.
	backend->openOutput(portNamed(*backend, "Synth (Group 5, Rhythm)", false).id)->send(noteOn(36), hostTime());
	CHECK(api.sent().back().words[0] == 0x44902400);
}

TEST_CASE("Windows MIDI Services sends MIDI 1.0 packets where a MIDI 2.0 endpoint speaks MIDI 1.0", "[integration]")
{
	gnubase::test::FakeWms api;
	// An interface: a MIDI 2.0 block, its DIN output and input on one group, where only the output is MIDI 1.0, and a
	// block of MIDI 1.0 that shares the last group with one that isn't.
	api.plug({L"box", L"Box", true,
		{{L"Main", 0, 1, 3, true, 0}, {L"DIN Out", 1, 1, 1, true, 2}, {L"Pads", 1, 1, 2, true, 0},
			{L"Both", 2, 1, 3, true, 0}, {L"Old", 2, 1, 1, true, 1}},
		{}, L""});
	// A USB device with a group terminal block of the MIDI 1.0 protocol, and an endpoint configured for MIDI 1.0.
	api.plug({L"usb", L"USB Synth", true, {}, {{L"USB", 0, 1, 3, true, 1}}, L""});
	api.plug({L"plain", L"Plain", true, {{L"Main", 0, 1, 3, true, 0}}, {}, L"", 1});
	api.plug({L"new", L"New", true, {{L"Main", 0, 1, 3, true, 0}}, {}, L"", 2});
	const std::unique_ptr<Backend> backend = makeWmsBackend(with(api));

	std::array<MidiMessage, 4> messages;
	REQUIRE(receiveMidi2Voice(0x40903C00, 0x12340000, messages) == 1);
	const MidiMessage fine = messages[0];
	const auto sends = [&](Output& output)
	{
		output.send(fine, hostTime());
		return api.sent().back().words;
	};
	using Words = std::vector<uint32_t>;
	const auto check = [&](const std::string& name, bool midi2, const Words& words)
	{
		INFO(name);
		const PortInfo port = portNamed(*backend, name, false);
		CHECK(port.midi2 == midi2);
		CHECK(sends(*backend->openOutput(port.id)) == words);
	};
	check("Box (Group 1, Main)", true, {0x40903C00, 0x12340000});
	check("Box (Group 2, DIN Out)", false, {0x21903C09});
	CHECK(portNamed(*backend, "Box (Group 2, DIN Out)", true).midi2); // the pads
	check("Box (Group 3, Both)", false, {0x22903C09});                // MIDI 1.0 messages, which both blocks take
	check("USB Synth", false, {0x20903C09});
	check("Plain", false, {0x20903C09});
	CHECK(!portNamed(*backend, "Plain", true).midi2);
	check("New", true, {0x40903C00, 0x12340000});

	// An output that is open already follows its block once the ports are listed again, both ways.
	const auto output = backend->openOutput(portNamed(*backend, "New", false).id);
	CHECK(sends(*output) == Words{0x40903C00, 0x12340000});
	const std::string device = portNamed(*backend, "New", false).device;
	api.setFunctionBlocks(L"new", {{L"DIN", 0, 1, 3, true, 1}});
	CHECK(portNamed(*backend, "New", false).device == device); // so it stays open
	CHECK(sends(*output) == Words{0x20903C09});
	api.setFunctionBlocks(L"new", {{L"Main", 0, 1, 3, true, 0}});
	backend->ports();
	CHECK(sends(*output) == Words{0x40903C00, 0x12340000});
}

TEST_CASE("Windows MIDI Services reports devices that come, change and go", "[integration]")
{
	gnubase::test::FakeWms api;
	api.plug({L"keys", L"Keys", true, {}, {}, L""});
	const std::unique_ptr<Backend> backend = makeWmsBackend(with(api));
	std::atomic<int> changes{0};
	backend->onPortsChanged([&changes] { ++changes; });
	const PortInfo keys = portNamed(*backend, "Keys", true);
	const int listed = changes; // once at most for all that the watcher finds first
	CHECK(listed <= 1);
	CHECK(portNamed(*backend, "Keys", true).device == keys.device);

	// A device declares its function blocks after it came: other ports, and the first group's stays the same one.
	api.setFunctionBlocks(L"keys", {{L"Keyboard", 0, 1, 2, true}, {L"Pads", 1, 1, 2, true}});
	CHECK(changes == listed + 1);
	CHECK(portNames(*backend, true) == std::vector<std::string>{"Keys (Group 1, Keyboard)", "Keys (Group 2, Pads)"});
	CHECK(portNames(*backend, false).empty());
	CHECK(portNamed(*backend, "Keys (Group 1, Keyboard)", true).id == keys.id);

	// Unplugged and back between two listings: the same id, but another device, with a connection of its own.
	Inbox inbox;
	const auto dead = backend->openInput(keys.id, inbox.receiver());
	api.unplug(L"keys");
	CHECK(changes == listed + 2);
	api.plug({L"keys", L"Keys", true, {}, {}, L""});
	CHECK(changes == listed + 3);
	const PortInfo back = portNamed(*backend, "Keys", true);
	CHECK(back.id == keys.id);
	CHECK(back.device != keys.device);
	const auto alive = backend->openInput(back.id, inbox.receiver());
	CHECK(api.connections() == 2);
}

TEST_CASE("Windows MIDI Services is refused where Windows doesn't have it or uses the older APIs", "[unit]")
{
	gnubase::test::FakeWms api;
	api.plug({L"keys", L"Keys", true, {}, {}, L""});
	const std::unique_ptr<Backend> backend = makeWmsBackend(with(api));
	CHECK(backend->replaces() == "winmm");
	api.setInstalled(false);
	CHECK_THROWS_AS(backend->ports(), std::runtime_error);
	api.setInstalled(true);
	api.setApiMode(1);
	CHECK_THROWS_AS(backend->ports(), std::runtime_error);
	api.setApiMode(0);
	CHECK(portNames(*backend, true) == std::vector<std::string>{"Keys"}); // tried again with each listing
}

// With the real API, where this Windows has it, through the service's diagnostic loopback endpoints.
TEST_CASE("Windows MIDI Services loops MIDI 2.0 through its own endpoints", "[integration]")
{
	gnubase::midi::WmsOptions options;
	options.diagnosticPorts = true;
	const std::unique_ptr<Backend> backend = makeWmsBackend(options);
	std::vector<PortInfo> ports;
	try
	{
		ports = backend->ports();
	}
	catch (const std::runtime_error& error)
	{
		SKIP("Windows MIDI Services isn't here: " << error.what());
	}
	const auto to = std::find_if(ports.begin(), ports.end(), [](const PortInfo& port) { return !port.input; });
	REQUIRE(to != ports.end());
	const auto from = std::find_if(
		ports.begin(), ports.end(), [&to](const PortInfo& port) { return port.input && port.device != to->device; });
	REQUIRE(from != ports.end());
	checkContract(*backend, to->name, from->name);

	Inbox inbox;
	const auto input = backend->openInput(from->id, inbox.receiver());
	const auto output = backend->openOutput(to->id);
	const std::array<std::array<uint32_t, 2>, 3> packets{
		{{0x40903C00, 0x12340000}, {0x40003C4A, 0xC0000001}, {0x40803C00, 0x43210000}}};
	for (const std::array<uint32_t, 2>& packet : packets)
	{
		std::array<MidiMessage, 4> messages;
		REQUIRE(receiveMidi2Voice(packet[0], packet[1], messages) == 1);
		output->send(messages[0], hostTime());
	}
	REQUIRE(inbox.waitFor(packets.size()));
	for (size_t i = 0; i < packets.size(); ++i)
		CHECK(inbox.messages()[i].first.packet == packets[i]);
}
#endif

#ifdef __APPLE__
// Opens every CoreMIDI port of the machine and loops back through virtual ports it creates itself, and through the
// IAC driver's first bus when that is enabled.
TEST_CASE("the CoreMIDI backend keeps the port contract and notices virtual ports coming and going", "[integration]")
{
	const std::unique_ptr<Backend> backend = makeCoreMidiBackend();
	CHECK(backend->name() == "coremidi");
	std::atomic<int> changes{0};
	backend->onPortsChanged([&changes] { ++changes; });
	const std::string name = "GNUbase test loopback";
	CHECK(!hasPort(*backend, name));
	{
		const VirtualLoopback loopback(name.c_str());
		REQUIRE(eventually([&] { return hasPort(*backend, name); }));
		checkContract(*backend, name, name);
	}
	CHECK(eventually([&] { return !hasPort(*backend, name); }));
	CHECK(eventually([&changes] { return changes > 0; })); // notifications come after the listing changed

	const std::string iac = "IAC Driver Bus 1";
	if (hasPort(*backend, iac))
		checkContract(*backend, iac, iac);
	else
		WARN("the IAC driver is off: its loopback isn't checked");
}

// A backend hears of setup changes only once it lists or opens ports, so its owner sets the change handler before
// that without a race with the notifications of another backend's changes (#356).
TEST_CASE("a CoreMIDI backend hears of setup changes from its first listing on", "[integration]")
{
	const std::unique_ptr<Backend> listing = makeCoreMidiBackend();
	std::atomic<int> listed{0};
	listing->onPortsChanged([&listed] { ++listed; });
	listing->ports();
	const std::unique_ptr<Backend> unlisted = makeCoreMidiBackend();
	std::atomic<int> unlistedChanges{0};
	unlisted->onPortsChanged([&unlistedChanges] { ++unlistedChanges; });
	{
		const VirtualLoopback loopback("GNUbase test setup change");
		REQUIRE(eventually([&listed] { return listed > 0; }));
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(200)); // the loopback's removal is announced too
	CHECK(unlistedChanges == 0);

	unlisted->ports();
	{
		const VirtualLoopback loopback("GNUbase test setup change");
		CHECK(eventually([&unlistedChanges] { return unlistedChanges > 0; }));
	}
}

TEST_CASE("the CoreMIDI backend receives MIDI 2.0 sources as MIDI 1.0 messages", "[integration]")
{
	const std::unique_ptr<Backend> backend = makeCoreMidiBackend();
	backend->ports(); // the backend's client comes first, as in the application, so notifications reach it
	const CFStringRef text = CFSTR("GNUbase test MIDI 2.0");
	MIDIClientRef client = 0;
	MIDIEndpointRef source = 0;
	REQUIRE(MIDIClientCreateWithBlock(text, &client, nullptr) == noErr);
	REQUIRE(MIDISourceCreateWithProtocol(client, text, kMIDIProtocol_2_0, &source) == noErr);
	const auto ports = backend->ports();
	const auto port = std::find_if(ports.begin(), ports.end(),
		[](const PortInfo& info) { return info.input && info.name == "GNUbase test MIDI 2.0"; });
	REQUIRE(port != ports.end());
	CHECK(port->midi2);

	Inbox inbox;
	const auto input = backend->openInput(port->id, inbox.receiver());
	// UMP type 4 channel voice packets: a note on, group 0, channel 2, pitch 60, full velocity; one on channel 1,
	// pitch 62, velocity half up with Pizzicato's attribute (0x11, subclass 0xA); a program change on channel 1
	// with bank 5/7 and program 42; a registered controller (RPN 1/2) on channel 4 with value 0x820; a note on on
	// channel 1, pitch 64, velocity 256 (which MIDI 1.0 takes as velocity 1); and an assignable controller (NRPN
	// 3/4) on channel 5 with value 0x1234.
	const std::array<UInt32, 12> words{0x40913c00, 0xffff0000, 0x40903e11, 0x8000a000, 0x40c00001, 0x2a000507,
		0x40230102, 0x20800000, 0x40904000, 0x01000000, 0x40340304, 0x48d00000};
	MIDIEventList list{};
	MIDIEventListAdd(&list, sizeof(list), MIDIEventListInit(&list, kMIDIProtocol_2_0), 0, words.size(), words.data());
	REQUIRE(MIDIReceivedEventList(source, &list) == noErr);
	REQUIRE(inbox.waitFor(14));
	const auto midi = [](std::array<uint8_t, MidiMessage::g_maxBytes> bytes, uint8_t size = 3,
						  uint8_t attributeType = 0, uint16_t attributeData = 0)
	{
		MidiMessage message;
		message.size = size;
		message.bytes = bytes;
		message.attributeType = attributeType;
		message.attributeData = attributeData;
		return message;
	};
	const std::vector<MidiMessage> expected{
		midi({0x91, 60, 127}),                 // the first note on
		midi({0x90, 62, 64}, 3, 0x11, 0xa000), // with Pizzicato's attribute
		midi({0xb0, 0, 5}),                    // the program change's bank select MSB
		midi({0xb0, 32, 7}),                   // and LSB
		midi({0xc0, 42, 0}, 2),                // the program change
		midi({0xb3, 101, 1}),                  // the RPN's number MSB
		midi({0xb3, 100, 2}),                  // and LSB
		midi({0xb3, 6, 0x10}),                 // its value's MSB
		midi({0xb3, 38, 0x20}),                // and LSB
		midi({0x90, 64, 1}),                   // the low-velocity note on
		midi({0xb4, 99, 3}),                   // the NRPN's number MSB
		midi({0xb4, 98, 4}),                   // and LSB
		midi({0xb4, 6, 0x24}),                 // its value's MSB
		midi({0xb4, 38, 0x34}),                // and LSB
	};
	const auto received = inbox.messages();
	REQUIRE(received.size() == expected.size());
	for (size_t i = 0; i < expected.size(); ++i)
	{
		INFO("message " << i);
		CHECK(received[i].first.size == expected[i].size);
		CHECK(received[i].first.bytes == expected[i].bytes);
		CHECK(received[i].first.attributeType == expected[i].attributeType);
		CHECK(received[i].first.attributeData == expected[i].attributeData);
	}
	MIDIEndpointDispose(source);
}
#endif

#ifdef __linux__
namespace
{
	// Skips the test without a sequencer (/dev/snd/seq), as in WSL and containers, unless GNUBASE_REQUIRE_ALSA_SEQ=1:
	// CI loads the sequencer's modules and requires it.
	void needSequencer()
	{
		if (std::filesystem::exists("/dev/snd/seq"))
			return;
		if (required("GNUBASE_REQUIRE_ALSA_SEQ"))
			FAIL("there is no ALSA sequencer (/dev/snd/seq)");
		SKIP("there is no ALSA sequencer here (/dev/snd/seq): sudo modprobe snd-seq-dummy");
	}
}

// Loops back through a sequencer client the test creates itself, and through the kernel's Midi Through port when
// snd-seq-dummy is loaded.
TEST_CASE("the ALSA sequencer backend keeps the port contract and notices ports coming and going", "[integration]")
{
	needSequencer();
	const std::unique_ptr<Backend> backend = makeAlsaSeqBackend();
	CHECK(backend->name() == "alsa");
	std::atomic<int> changes{0};
	backend->onPortsChanged([&changes] { ++changes; });
	const std::string name = "GNUbase test loopback";
	CHECK(!hasPort(*backend, name));
	std::string first;
	{
		const SeqLoopback loopback(name.c_str());
		REQUIRE(eventually([&] { return hasPort(*backend, name); }));
		CHECK(eventually([&changes] { return changes > 0; }));
		const std::vector<PortInfo> ports = backend->ports();
		const auto port =
			std::find_if(ports.begin(), ports.end(), [&name](const PortInfo& info) { return info.name == name; });
		REQUIRE(port != ports.end());
		CHECK(port->id == name + ":" + name);
		checkContract(*backend, name, name);
		first = port->device;
	}
	CHECK(eventually([&] { return !hasPort(*backend, name); }));
	{
		// Back again under the same id, mostly with the same client number: another connection (#2940).
		const SeqLoopback loopback(name.c_str());
		REQUIRE(eventually(
			[&]
			{
				const std::vector<PortInfo> ports = backend->ports();
				return std::any_of(ports.begin(), ports.end(),
					[&](const PortInfo& info) { return info.id == name + ":" + name && info.device != first; });
			}));
	}

	const std::string through = "Midi Through Port-0";
	if (hasPort(*backend, through))
		checkContract(*backend, through, through);
	else
		WARN("snd-seq-dummy isn't loaded: the Midi Through loopback isn't checked");
}

// The order matters where one message sets up the next: a bank select and its program change, the parts of an RPN, a
// pitch bend and its note (#3147).
TEST_CASE("the ALSA sequencer backend sends messages due at the same time in the order they were sent", "[integration]")
{
	needSequencer();
	const std::unique_ptr<Backend> backend = makeAlsaSeqBackend();
	const std::string name = "GNUbase test order";
	const std::string id = name + ":" + name;
	const SeqLoopback loopback(name.c_str());
	REQUIRE(eventually([&] { return hasPort(*backend, name); }));
	Inbox inbox;
	const auto input = backend->openInput(id, inbox.receiver());
	auto output = backend->openOutput(id);

	// Fewer than a client's input pool holds (200 events), as they all leave at once.
	std::vector<MidiMessage> burst;
	for (uint8_t i = 0; i < 16; ++i)
		for (const auto& [size, bytes] : std::vector<std::pair<uint8_t, std::array<uint8_t, 3>>>{{3, {0xb0, 0, i}},
				 {3, {0xb0, 32, i}}, {2, {0xc0, i, 0}},                                           // bank, program
				 {3, {0xb0, 101, 0}}, {3, {0xb0, 100, 0}}, {3, {0xb0, 6, i}}, {3, {0xb0, 38, 0}}, // RPN
				 {3, {0xe0, 0, i}}, {3, {0x90, static_cast<uint8_t>(40 + i), 100}}})              // bend, note
		{
			MidiMessage message;
			message.size = size;
			std::copy(bytes.begin(), bytes.end(), message.bytes.begin());
			burst.push_back(message);
		}
	size_t arrived = 0;
	// Compares what arrived since the last call.
	const auto checkArrived = [&inbox, &arrived](const std::vector<MidiMessage>& expected)
	{
		REQUIRE(inbox.waitFor(arrived + expected.size()));
		const auto received = inbox.messages();
		REQUIRE(received.size() == arrived + expected.size());
		size_t others = 0;
		for (size_t i = 0; i < expected.size(); ++i)
			if (received[arrived + i].first.bytes != expected[i].bytes)
				++others;
		CHECK(others == 0);
		arrived = received.size();
	};

	// Due ahead, so that the queue's timer ticks while they are sent; some rounds end late on a slow machine.
	for (int round = 0; round < 5; ++round)
	{
		INFO("round " << round);
		const HostTime due = hostTime() + (20 * g_ms);
		for (const MidiMessage& message : burst)
			output->send(message, due);
		checkArrived(burst);
		CHECK(inbox.messages().back().second >= due - g_ms);
		if (round == 2)
		{
			output.reset();
			output = backend->openOutput(id);
		}
	}

	// Sent the moment the queued one is due, when the queue's timer may not have got there: right behind it.
	for (uint8_t i = 0; i < 20; ++i)
	{
		INFO("late message " << static_cast<int>(i));
		const HostTime due = hostTime() + (2 * g_ms);
		output->send(noteOn(i), due);
		while (hostTime() < due)
			std::this_thread::yield();
		output->send(noteOff(i), due - g_ms);
		output->send(noteOn(i), hostTime() + g_ms);
		output->send(noteOff(i), 0);
		// The last one is late from the start, so it may leave before the one that is due after it.
		REQUIRE(inbox.waitFor(arrived + 4));
		const auto received = inbox.messages();
		CHECK(received[arrived].first.bytes == noteOn(i).bytes);
		CHECK(received[arrived + 1].first.bytes == noteOff(i).bytes);
		arrived = received.size();
	}

	// One that is due earlier than one sent before it still leaves at its own time.
	const HostTime far = hostTime() + (500 * g_ms);
	output->send(noteOn(100), far);
	output->send(noteOn(101), hostTime() + (10 * g_ms));
	const bool inTime = hostTime() < far; // not on a machine that stood still in between
	REQUIRE(inbox.waitFor(arrived + 2));
	const auto received = inbox.messages();
	if (inTime)
	{
		CHECK(received[arrived].first.bytes == noteOn(101).bytes);
		CHECK(received[arrived + 1].first.bytes == noteOn(100).bytes);
	}
	CHECK(received.back().second >= far - g_ms);
}

// A port may go between the listing and the connection, and another client may hold it for itself.
TEST_CASE("the ALSA sequencer backend goes on after an input that can't be connected", "[integration]")
{
	needSequencer();
	const std::unique_ptr<Backend> backend = makeAlsaSeqBackend();
	const std::string name = "GNUbase test exclusive";
	const std::string id = name + ":" + name;
	const SeqLoopback loopback(name.c_str());
	REQUIRE(eventually([&] { return hasPort(*backend, name); }));

	snd_seq_t* seq = nullptr;
	REQUIRE(snd_seq_open(&seq, "default", SND_SEQ_OPEN_DUPLEX, 0) >= 0);
	const std::unique_ptr<snd_seq_t, decltype(&snd_seq_close)> owner(seq, &snd_seq_close);
	const int port = snd_seq_create_simple_port(
		seq, "holder", SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_NO_EXPORT, SND_SEQ_PORT_TYPE_APPLICATION);
	REQUIRE(port >= 0);
	const snd_seq_addr_t source = loopback.address();
	const snd_seq_addr_t holder{static_cast<unsigned char>(snd_seq_client_id(seq)), static_cast<unsigned char>(port)};
	snd_seq_port_subscribe_t* held = nullptr;
	snd_seq_port_subscribe_alloca(&held);
	snd_seq_port_subscribe_set_sender(held, &source);
	snd_seq_port_subscribe_set_dest(held, &holder);
	snd_seq_port_subscribe_set_exclusive(held, 1);
	// Refused while another program has the port open: some, as GNUbase itself, open every input that appears.
	if (!eventually([&] { return snd_seq_subscribe_port(seq, held) >= 0; }))
		SKIP("another program keeps the loopback's port open");

	Inbox inbox;
	CHECK_THROWS_AS(backend->openInput(id, inbox.receiver()), std::runtime_error);
	REQUIRE(snd_seq_unsubscribe_port(seq, held) >= 0);
	const auto input = backend->openInput(id, inbox.receiver());
	const auto output = backend->openOutput(id);
	output->send(noteOn(60), hostTime());
	CHECK(inbox.waitFor(1));
}

// Sequencer clients send 14-bit controllers and RPN and NRPN changes as single events, which stand for two or four
// control changes (#403).
TEST_CASE("the ALSA sequencer backend receives 14-bit controllers and RPN and NRPN changes as control changes",
	"[integration]")
{
	needSequencer();
	const std::unique_ptr<Backend> backend = makeAlsaSeqBackend();
	const std::string name = "GNUbase test controllers";
	const SeqLoopback loopback(name.c_str());
	REQUIRE(eventually([&] { return hasPort(*backend, name); }));
	Inbox inbox;
	const auto input = backend->openInput(name + ":" + name, inbox.receiver());

	// A client of its own sends the events to the loopback.
	snd_seq_t* opened = nullptr;
	REQUIRE(snd_seq_open(&opened, "default", SND_SEQ_OPEN_OUTPUT, 0) >= 0);
	const std::unique_ptr<snd_seq_t, decltype(&snd_seq_close)> seq(opened, &snd_seq_close);
	const int port = snd_seq_create_simple_port(
		seq.get(), "sender", SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ, SND_SEQ_PORT_TYPE_APPLICATION);
	REQUIRE(port >= 0);
	REQUIRE(snd_seq_connect_to(seq.get(), port, loopback.address().client, loopback.address().port) >= 0);
	const auto send = [&seq, port](snd_seq_event_type_t type, unsigned char channel, unsigned param, int value)
	{
		snd_seq_event_t event;
		snd_seq_ev_clear(&event);
		snd_seq_ev_set_source(&event, port);
		snd_seq_ev_set_subs(&event);
		snd_seq_ev_set_direct(&event);
		snd_seq_ev_set_controller(&event, channel, param, value);
		event.type = type;
		REQUIRE(snd_seq_event_output_direct(seq.get(), &event) >= 0);
	};
	send(SND_SEQ_EVENT_CONTROL14, 2, 7, 0x2345);           // volume, MSB 0x46 and LSB 0x45
	send(SND_SEQ_EVENT_REGPARAM, 0, 0, 12 << 7);           // pitch bend range: 12 semitones
	send(SND_SEQ_EVENT_NONREGPARAM, 15, (1 << 7) | 8, 64); // NRPN MSB 1, LSB 8: LSB 64
	REQUIRE(inbox.waitFor(10));

	const std::vector<std::array<uint8_t, MidiMessage::g_maxBytes>> expected{{0xb2, 7, 0x46},
		{0xb2, 39, 0x45},                                             // CONTROL14
		{0xb0, 101, 0}, {0xb0, 100, 0}, {0xb0, 6, 12}, {0xb0, 38, 0}, // RPN
		{0xbf, 99, 1}, {0xbf, 98, 8}, {0xbf, 6, 0}, {0xbf, 38, 64}};  // NRPN
	const auto received = inbox.messages();
	REQUIRE(received.size() == expected.size());
	for (size_t i = 0; i < expected.size(); ++i)
	{
		INFO("message " << i);
		CHECK(received[i].first.size == 3);
		CHECK(received[i].first.bytes == expected[i]);
	}
	// The control changes of an event share its time.
	CHECK(received[1].second == received[0].second);
	for (const size_t first : {size_t{2}, size_t{6}})
		for (size_t i = first + 1; i < first + 4; ++i)
			CHECK(received[i].second == received[first].second);
}

// Against jackd; skipped where no JACK server runs, unless GNUBASE_REQUIRE_JACK=1 (CI starts jackd with its dummy
// driver, tools/start-jack.sh).
TEST_CASE("the JACK MIDI backend keeps the port contract and notices ports coming and going", "[integration][jack]")
{
	std::unique_ptr<JackLoopback> loopback = JackLoopback::start();
	if (!loopback)
	{
		if (required("GNUBASE_REQUIRE_JACK"))
			FAIL("no JACK server runs here");
		SKIP("no JACK server runs here");
	}
	const std::unique_ptr<gnubase::audio::Device> device = gnubase::audio::makeJackBackend()->open({});
	const std::unique_ptr<Backend> backend = makeJackMidiBackend();
	CHECK(backend->name() == "jack");
	std::atomic<int> changes{0};
	backend->onPortsChanged([&changes] { ++changes; });
	const std::string in = "gnubase-test-midi:in";
	const std::string out = "gnubase-test-midi:out";
	REQUIRE(hasPort(*backend, in));
	loopback.reset(); // before GNUbase's client has ports of its own, which would report changes too
	CHECK(eventually([&] { return !hasPort(*backend, in); }));
	CHECK(eventually([&changes] { return changes > 0; }));

	loopback = JackLoopback::start();
	REQUIRE(loopback);
	REQUIRE(eventually([&] { return hasPort(*backend, in) && hasPort(*backend, out); }));
	checkContract(*backend, in, out);
}

// Where libjack is PipeWire's, a server always answers: JACK MIDI is on only while a JACK audio device is open.
TEST_CASE("the JACK MIDI backend has ports only while a JACK audio device is open", "[integration][jack]")
{
	const std::unique_ptr<JackLoopback> loopback = JackLoopback::start();
	if (!loopback)
	{
		if (required("GNUBASE_REQUIRE_JACK"))
			FAIL("no JACK server runs here");
		SKIP("no JACK server runs here");
	}
	const std::unique_ptr<Backend> backend = makeJackMidiBackend();
	std::atomic<int> changes{0};
	backend->onPortsChanged([&changes] { ++changes; });
	const std::string in = "gnubase-test-midi:in";
	CHECK(backend->ports().empty());
	Inbox inbox;
	CHECK_THROWS_AS(backend->openInput(in, inbox.receiver()), std::runtime_error);
	CHECK_THROWS_AS(backend->openOutput(in), std::runtime_error);
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	CHECK(changes == 0);

	std::unique_ptr<gnubase::audio::Device> device = gnubase::audio::makeJackBackend()->open({});
	CHECK(hasPort(*backend, in));
	CHECK(eventually([&changes] { return changes > 0; }));

	const int before = changes;
	device.reset();
	CHECK(backend->ports().empty());
	CHECK(eventually([&] { return changes > before; }));

	// Reopening the device, as audio.setDevice and audio.reset do, keeps the client and its open ports, and the refresh
	// the change report causes runs once the device is open again: GNUbase's own ports never come back as listed ones.
	device = gnubase::audio::makeJackBackend()->open({});
	const auto input = backend->openInput("gnubase-test-midi:out", inbox.receiver());
	const auto output = backend->openOutput(in);
	std::this_thread::sleep_for(std::chrono::milliseconds(100)); // the ports' registrations are reported
	const int opened = changes;
	device.reset();
	REQUIRE(eventually([&] { return changes > opened; }));
	std::this_thread::sleep_for(std::chrono::milliseconds(50)); // the watcher has seen no device open
	device = gnubase::audio::makeJackBackend()->open({});
	for (const PortInfo& port : backend->ports())
		CHECK(port.id.rfind("gnubase-midi", 0) != 0);
	output->send(noteOn(60), hostTime());
	CHECK(inbox.waitFor(1));
}

// Input is stamped from the server's filtered cycle times, not from when the process callback happens to run (#402).
TEST_CASE("the JACK MIDI backend stamps input with the server's cycle times", "[integration][jack]")
{
	const std::unique_ptr<JackLoopback> loopback = JackLoopback::start();
	if (!loopback)
	{
		if (required("GNUBASE_REQUIRE_JACK"))
			FAIL("no JACK server runs here");
		SKIP("no JACK server runs here");
	}
	const std::unique_ptr<gnubase::audio::Device> device = gnubase::audio::makeJackBackend()->open({});
	const std::unique_ptr<Backend> backend = makeJackMidiBackend();
	REQUIRE(hasPort(*backend, "gnubase-test-midi:out"));
	Inbox inbox;
	const auto input = backend->openInput("gnubase-test-midi:out", inbox.receiver());
	// Within 20 µs: the two clocks are read at slightly different times, and a thread may be preempted between the two
	// reads now and then. The callback runs tens of µs late.
	// A cycle's filtered start is jackd's estimate; without real-time priority on a busy machine, a callback now and
	// then runs before it. JackLibrary::cycle() takes a start up to a period ahead, but falls back to the callback's
	// start for a cycle without cycle times or with a start further ahead or more than a second ago. Such a cycle has
	// nothing to compare with: its injection is retried, at most 3 of them since #434, and the log says how many were.
	int stamped = 0;
	int close = 0;
	size_t injected = 0;
	while (stamped < 20 && injected < 23)
	{
		const HostTime expected = loopback->inject();
		REQUIRE(inbox.waitFor(++injected));
		if (expected == 0)
			continue;
		++stamped;
		if (std::llabs(inbox.messages().back().second - expected) < 20000)
			++close;
	}
	if (injected > 20)
		WARN(injected - 20 << " injections retried: their cycles fell back to the callback's start (#522)");
	REQUIRE(stamped == 20);
	CHECK(close >= 18);
}

TEST_CASE("the JACK MIDI backend has no ports without libjack", "[unit]")
{
	const JackAudioDeviceOpen open; // so that the backend tries to load the library (#408)
	const std::unique_ptr<Backend> backend = makeJackMidiBackend("libjack-that-isnt-there.so");
	CHECK(backend->ports().empty());
	Inbox inbox;
	CHECK_THROWS_AS(backend->openInput("system:midi_capture_1", inbox.receiver()), std::runtime_error);
	CHECK_THROWS_AS(backend->openOutput("system:midi_playback_1"), std::runtime_error);
}

// Under PipeWire's JACK layer the ALSA sequencer's ports, which the ALSA backend lists too, show up as ports of a
// bridge node: a keyboard in both lists would play each note twice (#2942).
TEST_CASE("the JACK MIDI backend leaves the ALSA sequencer's ports to the ALSA backend under PipeWire only", "[unit]")
{
	const JackAudioDeviceOpen open;
	const auto names = [](Backend& backend, bool input)
	{
		std::vector<std::string> ids;
		for (const PortInfo& port : backend.ports())
			if (port.input == input)
				ids.push_back(port.id);
		return ids;
	};
	const std::unique_ptr<Backend> pipeWire = makeJackMidiBackend(GNUBASE_FAKE_JACK_PIPEWIRE);
	CHECK(names(*pipeWire, true) == std::vector<std::string>{"Synth:midi_out"});
	CHECK(names(*pipeWire, false) == std::vector<std::string>{"Synth:midi_in"});
	Inbox inbox;
	CHECK(pipeWire->openInput("Synth:midi_out", inbox.receiver()) != nullptr);
	CHECK(pipeWire->openOutput("Synth:midi_in") != nullptr);
	CHECK_THROWS_AS(
		pipeWire->openInput("Midi-Bridge:Keys:(capture_0) Keys MIDI 1", inbox.receiver()), std::runtime_error);

	const std::unique_ptr<Backend> jackd = makeJackMidiBackend(GNUBASE_FAKE_JACK_JACKD);
	CHECK(
		names(*jackd, true) == std::vector<std::string>{"Midi-Bridge:Keys:(capture_0) Keys MIDI 1", "Synth:midi_out"});
	CHECK(
		names(*jackd, false) == std::vector<std::string>{"Midi-Bridge:Keys:(playback_0) Keys MIDI 1", "Synth:midi_in"});
}
#endif

TEST_CASE("MIDI status bytes tell how long their message is", "[unit]")
{
	CHECK(messageSize(0x90) == 3); // note on
	CHECK(messageSize(0xb5) == 3); // controller
	CHECK(messageSize(0xc0) == 2); // program change
	CHECK(messageSize(0xdf) == 2); // channel pressure
	CHECK(messageSize(0xe0) == 3); // pitch bend
	CHECK(messageSize(0xf1) == 2); // time code quarter frame
	CHECK(messageSize(0xf2) == 3); // song position
	CHECK(messageSize(0xf3) == 2); // song select
	CHECK(messageSize(0xf8) == 1); // clock
	CHECK(messageSize(0xfe) == 1); // active sensing
	CHECK(messageSize(0xf0) == 0); // SysEx
	CHECK(messageSize(0x40) == 0); // a data byte
}

TEST_CASE("the MIDI backends of this build come with the dummy backend last", "[unit]")
{
	const auto environment = [](bool isolated)
	{
		return [isolated](const char* name) -> std::optional<std::filesystem::path>
		{
			if (isolated && std::string_view(name) == gnubase::midi::g_noSystemMidiVariable)
				return "1";
			return std::nullopt;
		};
	};
	const std::vector<std::unique_ptr<Backend>> backends = makeBackends(environment(false));
	REQUIRE(!backends.empty());
	CHECK(backends.back()->name() == "dummy");
#ifdef __linux__
	REQUIRE(backends.size() == 3);
	CHECK(backends[0]->name() == "alsa");
	CHECK(backends[1]->name() == "jack");
#endif

	// Without the system's, as the engines of the tests run.
	for (const auto& isolated : {makeBackends(environment(true)), makeBackends()})
	{
		REQUIRE(isolated.size() == 1);
		CHECK(isolated[0]->name() == "dummy");
	}
}

TEST_CASE("only inputs that belong to all MIDI inputs reach them", "[unit]")
{
	auto dummy = std::make_unique<DummyBackend>();
	DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	backend.addLoopback("Pads");
	std::vector<std::unique_ptr<Backend>> backends;
	backends.push_back(std::move(dummy));
	gnubase::engine::settings::Store settings(gnubase::engine::settings::userFormat());
	settings.set("midi.portSettings", gnubase::engine::Json{{"dummy/in/Pads", {{"inAllInputs", false}}}});
	gnubase::engine::MidiPorts ports(settings, std::move(backends));
	CHECK(ports.refresh()); // a single listing opens the inputs with their all MIDI inputs flags

	const auto keys = backend.openOutput("Keys");
	const auto pads = backend.openOutput("Pads");
	const HostTime now = hostTime();
	keys->send(noteOn(60), now - g_ms);
	pads->send(noteOn(61), now - g_ms);
	MidiBuffer midiIn(8);
	MidiBuffer midiOut(8);
	gnubase::engine::graph::EventBuffer allInputs(8);
	gnubase::engine::MidiPorts::PadBuffers padOutput;
	const DeviceBlock block{nullptr, nullptr, 480, 1000, now, midiIn, midiOut};
	// A track that plays the input outside all MIDI inputs on its own gets it (#641).
	gnubase::engine::PortInputs single(8);
	single.hashes[0] = gnubase::engine::chordPadPortHash("dummy/in/Pads");
	ports.take(block, 48000.0, allInputs, padOutput, gnubase::engine::ChordPadKeys(), single);
	REQUIRE(allInputs.size() == 1);
	CHECK(allInputs[0].key == 60);
	CHECK(allInputs[0].offset == 432); // 9 ms into the 10 ms before the block
	REQUIRE(single.events[0].size() == 1);
	CHECK(single.events[0][0].key == 61);
}

TEST_CASE("the device left of two with the same name goes on playing once the first is unplugged", "[unit]")
{
	auto owned = std::make_unique<TwinBackend>();
	TwinBackend& backend = *owned;
	std::vector<std::unique_ptr<Backend>> backends;
	backends.push_back(std::move(owned));
	const gnubase::engine::settings::Store settings(gnubase::engine::settings::userFormat());
	gnubase::engine::MidiPorts ports(settings, std::move(backends));
	backend.devices = {1, 2}; // "Keys" and "Keys #2"
	CHECK(ports.refresh());
	REQUIRE(ports.playOutput("twin/out/Keys", noteOn(50)));
	REQUIRE(ports.playOutput("twin/out/Keys #2", noteOn(51)));
	CHECK(backend.sent == std::vector<std::pair<int, int>>{{1, 50}, {2, 51}});

	// The notes that a device plays and reach all MIDI inputs, without the note-offs for what the closed inputs held.
	const auto play = [&backend, &ports](int device, uint8_t pitch)
	{
		const HostTime now = hostTime();
		backend.play(device, pitch, now - g_ms);
		MidiBuffer midiIn(8);
		MidiBuffer midiOut(8);
		gnubase::engine::graph::EventBuffer allInputs(8);
		gnubase::engine::MidiPorts::PadBuffers padOutput;
		const DeviceBlock block{nullptr, nullptr, 480, 1000, now, midiIn, midiOut};
		gnubase::engine::PortInputs single;
		ports.take(block, 48000.0, allInputs, padOutput, gnubase::engine::ChordPadKeys(), single);
		std::vector<int> keys;
		for (const auto& event : allInputs)
			if (event.type == gnubase::engine::graph::ProcessEvent::Type::NoteOn)
				keys.push_back(event.key);
		return keys;
	};
	CHECK(play(1, 60) == std::vector<int>{60});
	CHECK(play(2, 61) == std::vector<int>{61});

	backend.devices = {2}; // which is "Keys" now
	CHECK(ports.refresh());
	CHECK(play(2, 62) == std::vector<int>{62});
	backend.sent.clear();
	CHECK(ports.playOutput("twin/out/Keys", noteOn(52)));
	CHECK(backend.sent == std::vector<std::pair<int, int>>{{2, 52}});
	CHECK(!ports.playOutput("twin/out/Keys #2", noteOn(53)));

	// An unchanged list leaves the open ports alone.
	const int opened = backend.opened;
	CHECK(!ports.refresh());
	CHECK(backend.opened == opened);
}

TEST_CASE("a MIDI device plugged out and in again between two listings is opened again", "[unit]")
{
	auto dummy = std::make_unique<DummyBackend>();
	DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	std::vector<std::unique_ptr<Backend>> backends;
	backends.push_back(std::move(dummy));
	const gnubase::engine::settings::Store settings(gnubase::engine::settings::userFormat());
	gnubase::engine::MidiPorts ports(settings, std::move(backends));
	CHECK(ports.refresh());
	Inbox inbox;
	auto input = backend.openInput("Keys", inbox.receiver());
	REQUIRE(ports.playOutput("dummy/out/Keys", noteOn(60)));
	CHECK(inbox.messages().size() == 1);

	backend.removeLoopback("Keys");
	backend.addLoopback("Keys");
	input = backend.openInput("Keys", inbox.receiver());
	CHECK(ports.refresh());
	REQUIRE(ports.playOutput("dummy/out/Keys", noteOn(61))); // a removed loopback's outputs stay silent
	CHECK(inbox.messages().size() == 2);
}

TEST_CASE("a hidden input that becomes visible reaches all MIDI inputs", "[unit]")
{
	auto dummy = std::make_unique<DummyBackend>();
	DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	std::vector<std::unique_ptr<Backend>> backends;
	backends.push_back(std::move(dummy));
	gnubase::engine::settings::Store settings(gnubase::engine::settings::userFormat());
	settings.set("midi.portSettings", gnubase::engine::Json{{"dummy/in/Keys", {{"visible", false}}}});
	gnubase::engine::MidiPorts ports(settings, std::move(backends));
	CHECK(ports.refresh()); // lists the hidden input, doesn't open it

	settings.set("midi.portSettings", gnubase::engine::Json::object());
	const gnubase::engine::Json parameters = gnubase::engine::Json::object();
	gnubase::engine::CommandContext context(parameters);
	ports.applySettings(context); // opens the input for the first time, no further listing

	const auto keys = backend.openOutput("Keys");
	const HostTime now = hostTime();
	keys->send(noteOn(60), now - g_ms);
	MidiBuffer midiIn(8);
	MidiBuffer midiOut(8);
	gnubase::engine::graph::EventBuffer allInputs(8);
	gnubase::engine::MidiPorts::PadBuffers padOutput;
	const DeviceBlock block{nullptr, nullptr, 480, 1000, now, midiIn, midiOut};
	gnubase::engine::PortInputs single;
	ports.take(block, 48000.0, allInputs, padOutput, gnubase::engine::ChordPadKeys(), single);
	REQUIRE(allInputs.size() == 1);
	CHECK(allInputs[0].key == 60);
}

// Its releases can't come any more (#2938).
TEST_CASE("what is held from a MIDI input ends when the input closes or leaves all MIDI inputs", "[unit]")
{
	HeldInputs inputs;
	for (const std::array<uint8_t, MidiMessage::g_maxBytes>& bytes :
		{std::array<uint8_t, MidiMessage::g_maxBytes>{0x90, 60, 100}, {0x93, 62, 100}, {0x90, 64, 100}, {0xB0, 64, 127},
			{0xB3, 66, 127}, {0xB0, 69, 64}, {0xB0, 1, 127}, {0x90, 65, 100}, {0x80, 65, 0}})
		HeldInputs::send(*inputs.keys, bytes);
	// Another input holds one of the notes and one of the pedals too, and a note of its own.
	for (const std::array<uint8_t, MidiMessage::g_maxBytes>& bytes :
		{std::array<uint8_t, MidiMessage::g_maxBytes>{0x90, 64, 100}, {0xB3, 66, 127}, {0x90, 70, 100}})
		HeldInputs::send(*inputs.other, bytes);
	CHECK(inputs.take().size() == 12);
	CHECK(inputs.single.size() == 9);

	const HeldInputs::Events ended = {{0x80, 60, 0}, {0x83, 62, 0}, {0xB0, 64, 0}, {0xB0, 69, 0}};
	const HeldInputs::Events allEnded = {
		{0x80, 60, 0}, {0x80, 64, 0}, {0x83, 62, 0}, {0xB0, 64, 0}, {0xB0, 69, 0}, {0xB3, 66, 0}};
	// What both inputs hold: what was dropped as a device starts may have released any of it.
	const HeldInputs::Events everythingEnded = {
		{0x80, 60, 0}, {0x83, 62, 0}, {0xB0, 64, 0}, {0xB0, 69, 0}, {0x80, 64, 0}, {0x80, 70, 0}, {0xB3, 66, 0}};
	SECTION("unplugged")
	{
		inputs.unplugKeys();
		CHECK(inputs.take() == ended);
		CHECK(inputs.single == allEnded); // a track that plays this input alone
	}
	SECTION("plugged out and in again between two listings")
	{
		inputs.backend->removeLoopback("Keys");
		inputs.backend->addLoopback("Keys");
		inputs.ports->refresh();
		CHECK(inputs.take() == ended);
		CHECK(inputs.single == allEnded);
	}
	SECTION("unplugged while no audio device runs")
	{
		inputs.unplugKeys();
		inputs.ports->clear(); // as a device starts
		CHECK(inputs.take() == everythingEnded);
		CHECK(inputs.single == allEnded);
	}
	SECTION("released while no audio device runs")
	{
		HeldInputs::send(*inputs.keys, {0x80, 60, 0});
		inputs.ports->clear(); // drops the release, though the input is still open
		CHECK(inputs.take() == everythingEnded);
		CHECK(inputs.single == allEnded);
		// Keys no longer seems to hold the note, so it ends with the other input.
		HeldInputs::send(*inputs.other, {0x90, 60, 100});
		CHECK(inputs.take().size() == 1);
		inputs.backend->removeLoopback("Other");
		inputs.ports->refresh();
		CHECK(inputs.take() == HeldInputs::Events{{0x80, 60, 0}});
		return;
	}
	SECTION("hidden")
	{
		inputs.setKeys({{"visible", false}});
		CHECK(inputs.take() == ended);
		CHECK(inputs.single == allEnded);
	}
	SECTION("no longer a remote control's input")
	{
		inputs.ports->setRemoteControlInput("dummy/in/Keys");
		inputs.setKeys({{"visible", false}}); // stays open for the remote control
		CHECK(inputs.take().empty());
		inputs.ports->setRemoteControlInput("");
		CHECK(inputs.take() == ended);
		CHECK(inputs.single == allEnded);
	}
	SECTION("out of all MIDI inputs")
	{
		inputs.setKeys({{"inAllInputs", false}});
		CHECK(inputs.take() == ended);
		CHECK(inputs.single.empty()); // the input is still open: its own releases come there
		HeldInputs::send(*inputs.keys, {0x80, 60, 0});
		CHECK(inputs.take().empty());
		CHECK(inputs.single == HeldInputs::Events{{0x80, 60, 0}});
	}
	CHECK(inputs.take().empty()); // once

	// What the other input holds ends with its own releases.
	for (const std::array<uint8_t, MidiMessage::g_maxBytes>& bytes :
		{std::array<uint8_t, MidiMessage::g_maxBytes>{0x80, 64, 0}, {0xB3, 66, 0}, {0x80, 70, 0}})
		HeldInputs::send(*inputs.other, bytes);
	CHECK(inputs.take() == HeldInputs::Events{{0x80, 64, 0}, {0xB3, 66, 0}, {0x80, 70, 0}});
}

TEST_CASE(
	"a chord pad that a MIDI input's remote key holds ends when the input closes or leaves all MIDI inputs", "[unit]")
{
	HeldInputs inputs;
	inputs.padKeys.active = true;
	inputs.padKeys.counts[0][36] = 1;
	inputs.padKeys.pitches[0][36][0] = 48;
	const bool chosen = GENERATE(false, true); // as the remote's input, or one of all MIDI inputs
	CAPTURE(chosen);
	if (chosen)
		inputs.padKeys.portHash = gnubase::engine::chordPadPortHash("dummy/in/Keys");
	HeldInputs::send(*inputs.keys, {0x90, 36, 100});
	CHECK(inputs.take().empty());
	REQUIRE(inputs.pads == HeldInputs::Events{{0x90, 48}});
	const HeldInputs::Events ended = {{0x80, 48}};

	SECTION("unplugged")
	{
		inputs.unplugKeys();
		CHECK(inputs.take().empty());
		CHECK(inputs.pads == ended);
	}
	SECTION("out of all MIDI inputs")
	{
		inputs.setKeys({{"inAllInputs", false}});
		CHECK(inputs.take().empty());
		CHECK(inputs.pads == (chosen ? HeldInputs::Events() : ended)); // the chosen input may be outside them
	}
	SECTION("another input holds the key too")
	{
		if (chosen)
			return;
		HeldInputs::send(*inputs.other, {0x90, 36, 100});
		inputs.take();
		inputs.unplugKeys();
		CHECK(inputs.take().empty());
		CHECK(inputs.pads.empty());
		HeldInputs::send(*inputs.other, {0x80, 36, 0});
		inputs.take();
		CHECK(inputs.pads == ended);
	}
	inputs.take();
	CHECK(inputs.pads.empty());
}
