// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/hardwarerender.h"

#include "engine/audio/audioengine.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <thread>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr double g_bufferSeconds = 1.0;                  // how late a block of the render may be
		constexpr auto g_offlineWait = std::chrono::seconds(30); // for a render before an offline block
		constexpr const char* g_tooManyMessages =
			"there were too many MIDI messages for the external instrument at once";
	}

	class HardwareRender::MidiOutput final : public gnubase::midi::Output
	{
	public:
		MidiOutput(HardwareRender& render, int slot) : m_render(render), m_slot(slot) {}
		void send(const audio::MidiMessage& message, HostTime time) override
		{
			m_render.sendMidi(m_slot, message, time);
		}

	private:
		HardwareRender& m_render;
		int m_slot;
	};

	// One port under its live backend's name, so that it has the same key.
	class HardwareRender::MidiBackend final : public gnubase::midi::Backend
	{
	public:
		MidiBackend(HardwareRender& render, std::string name, std::string port, int slot)
			: m_render(render), m_name(std::move(name)), m_port(std::move(port)), m_slot(slot)
		{
		}
		std::string name() const override { return m_name; }
		std::vector<gnubase::midi::PortInfo> ports() override { return {{m_port, m_port, false, false, {}}}; }
		std::unique_ptr<gnubase::midi::Input> openInput(
			const std::string& /*id*/, gnubase::midi::Receiver /*receiver*/) override
		{
			throw std::runtime_error("a render has no MIDI input");
		}
		std::unique_ptr<gnubase::midi::Output> openOutput(const std::string& /*id*/) override
		{
			return std::make_unique<MidiOutput>(m_render, m_slot);
		}

	private:
		HardwareRender& m_render;
		std::string m_name;
		std::string m_port;
		int m_slot;
	};

	HardwareRender::HardwareRender(Setup setup)
		: m_setup(std::move(setup)),
		  m_buffered(std::max(static_cast<uint32_t>(std::lround(g_bufferSeconds * m_setup.sampleRate)),
			  uint32_t{8} * m_setup.blockSize)),
		  m_frames(size_t{m_buffered} + m_setup.blockSize), m_inputRing(m_setup.inputPorts.size() * m_frames),
		  m_outputRing(m_setup.outputPorts.size() * m_frames),
		  m_inputBlock(m_setup.inputPorts.size() * m_setup.blockSize),
		  m_sendBlock(m_setup.outputPorts.size() * m_setup.blockSize)
	{
		for (size_t c = 0; c < m_setup.inputPorts.size(); ++c)
			m_inputs.push_back(m_inputBlock.data() + (c * m_setup.blockSize));
		for (size_t c = 0; c < m_setup.outputPorts.size(); ++c)
			m_sends.push_back(m_sendBlock.data() + (c * m_setup.blockSize));
		for (const auto& [key, slot] : m_setup.midi)
			m_midiSlots.push_back(slot);
		m_held.resize(m_midiSlots.size());
		m_pending.reserve(m_messages.capacity());
	}

	std::vector<std::unique_ptr<gnubase::midi::Backend>> HardwareRender::midiBackends()
	{
		std::vector<std::unique_ptr<gnubase::midi::Backend>> backends;
		const std::string separator = "/out/"; // MidiPorts' keys: backend/out/id
		const auto add = [this, &backends, &separator](const std::pair<const std::string, int>& port)
		{
			if (const size_t at = port.first.find(separator); at != std::string::npos)
				backends.push_back(std::make_unique<MidiBackend>(
					*this, port.first.substr(0, at), port.first.substr(at + separator.size()), port.second));
		};
		for (const auto& port : m_setup.midi)
			add(port);
		// A destination that an external instrument plays too has one backend, and the port once.
		for (const auto& port : m_setup.sync)
			if (m_setup.midi.find(port.first) == m_setup.midi.end())
				add(port);
		return backends;
	}

	HostTime HardwareRender::timeOf(uint64_t frame) const noexcept
	{
		return static_cast<HostTime>(std::llround(static_cast<double>(frame) * 1e9 / m_setup.sampleRate));
	}

	void HardwareRender::sendMidi(int slot, const audio::MidiMessage& message, HostTime time)
	{
		const double frame = static_cast<double>(std::max<HostTime>(time, 0)) * m_setup.sampleRate / 1e9;
		if (!m_messages.tryPush(Message{static_cast<uint64_t>(std::llround(frame)), slot, message}))
			fail(g_tooManyMessages);
	}

	void HardwareRender::begin(uint32_t frames, const JobContext& job)
	{
		const uint64_t from = m_rendered.load(std::memory_order_relaxed);
		for (;;)
		{
			if (const char* failure = m_failure.load(std::memory_order_acquire))
				throw CommandError(std::string("the render through external hardware failed: ") + failure);
			if (m_captured.load(std::memory_order_acquire) >= from + frames)
				break;
			job.checkCancelled();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		for (size_t c = 0; c < m_inputs.size(); ++c)
			for (uint32_t i = 0; i < frames; ++i)
				m_inputBlock[(c * m_setup.blockSize) + i] = m_inputRing[(c * m_frames) + ((from + i) % m_frames)];
		std::fill(m_sendBlock.begin(), m_sendBlock.end(), 0.0f);
	}

	void HardwareRender::end(uint32_t frames) noexcept
	{
		const uint64_t from = m_rendered.load(std::memory_order_relaxed);
		for (size_t c = 0; c < m_sends.size(); ++c)
			for (uint32_t i = 0; i < frames; ++i)
				m_outputRing[(c * m_frames) + ((from + i) % m_frames)] = m_sendBlock[(c * m_setup.blockSize) + i];
		m_rendered.store(from + frames, std::memory_order_release);
	}

	bool HardwareRender::ready(uint32_t frames) const noexcept
	{
		return m_failure.load(std::memory_order_acquire) != nullptr ||
			m_captured.load(std::memory_order_acquire) + frames <=
			m_rendered.load(std::memory_order_acquire) + m_buffered;
	}

	void HardwareRender::fail(const char* reason) noexcept
	{
		const char* none = nullptr;
		m_failure.compare_exchange_strong(none, reason, std::memory_order_acq_rel);
	}

	bool HardwareRender::plays(int midiSlot) const noexcept
	{
		return std::find(m_midiSlots.begin(), m_midiSlots.end(), midiSlot) != m_midiSlots.end();
	}

	void HardwareRender::process(
		const audio::DeviceBlock& block, MidiPorts& midi, HostTime portTime, uint64_t overloads) noexcept
	{
		if (!m_started)
		{
			m_started = true;
			m_overloads = overloads;
		}
		if (overloads != m_overloads)
			fail("the audio device had a dropout");
		if (!ready(block.frames))
			fail("the computer couldn't keep up with it");
		if (m_failure.load(std::memory_order_relaxed) != nullptr)
			return;
		const uint64_t now = m_captured.load(std::memory_order_relaxed);
		for (size_t c = 0; c < m_setup.inputPorts.size(); ++c)
			for (uint32_t i = 0; i < block.frames; ++i)
				m_inputRing[(c * m_frames) + ((now + i) % m_frames)] = block.inputs[c][i];
		// The first frames of the render leave after as many frames as are buffered.
		for (uint32_t i = now < m_buffered ? static_cast<uint32_t>(std::min<uint64_t>(m_buffered - now, block.frames))
										   : 0;
			i < block.frames; ++i)
			for (size_t c = 0; c < m_setup.outputPorts.size(); ++c)
				block.outputs[c][i] += m_outputRing[(c * m_frames) + ((now + i - m_buffered) % m_frames)];
		for (Message message; m_messages.tryPop(message);)
		{
			if (m_pending.size() == m_pending.capacity())
			{
				fail(g_tooManyMessages);
				return;
			}
			m_pending.push_back(message);
		}
		size_t kept = 0;
		for (Message message : m_pending)
		{
			const uint64_t due = message.frame + m_buffered;
			if (due >= now + block.frames)
			{
				m_pending[kept++] = message;
				continue;
			}
			message.message.offset = static_cast<uint32_t>(std::max(due, now) - now);
			m_message.clear();
			m_message.add(message.message);
			midi.send(message.slot, m_message, portTime, m_setup.sampleRate);
			const int status = message.message.bytes[0] & 0xF0;
			if (message.message.size == 3 && (status == 0x90 || status == 0x80))
				for (size_t s = 0; s < m_midiSlots.size(); ++s)
					if (m_midiSlots[s] == message.slot)
						m_held[s].set(((message.message.bytes[0] & 0x0Fu) * 128u) + (message.message.bytes[1] & 0x7Fu),
							status == 0x90 && message.message.bytes[2] != 0);
		}
		m_pending.erase(m_pending.begin() + static_cast<std::ptrdiff_t>(kept), m_pending.end());
		m_captured.store(now + block.frames, std::memory_order_release);
	}

	void HardwareRender::resetMidi(MidiPorts& midi, HostTime portTime) noexcept
	{
		for (size_t s = 0; s < m_midiSlots.size(); ++s)
		{
			midi.release(m_midiSlots[s], m_held[s], {}, portTime);
			for (uint8_t channel = 0; channel < 16; ++channel)
				for (const uint8_t controller : {uint8_t{123}, uint8_t{121}}) // All Notes Off, Reset All Controllers
				{
					audio::MidiMessage message;
					message.size = 3;
					message.bytes = {static_cast<uint8_t>(0xB0 | channel), controller, 0};
					m_message.clear();
					m_message.add(message);
					midi.send(m_midiSlots[s], m_message, portTime, m_setup.sampleRate);
				}
		}
	}

	HardwareRender::Setup AudioEngine::hardwareSetup(const RenderSnapshot& snapshot)
	{
		HardwareRender::Setup setup;
		setup.inputPorts = m_inputPorts;
		setup.outputPorts = m_outputPorts;
		setup.roundTrip = deviceRoundTrip();
		setup.sampleRate = m_device->format().sampleRate;
		setup.blockSize = m_device->format().blockSize;
		setup.offline = m_dummy != nullptr;
		for (const RenderChannel& channel : snapshot.channels)
			if (channel.instrumentSlot && externalInstrumentName(channel.instrumentSlot->plugin))
				if (const std::string port = midiOutputPort(channel); !port.empty())
					setup.midi[port] = m_midi.outputSlot(port);
		// The render clocks and timecodes the project's synchronization destinations itself (#3334).
		for (const std::string& port : m_sync.destinations())
			setup.sync[port] = m_midi.outputSlot(port);
		const std::scoped_lock lock(m_hardwareAccess.mutex);
		setup.device = m_hardwareAccess.device;
		return setup;
	}

	void AudioEngine::connectHardware(const std::shared_ptr<HardwareRender>& render, const JobContext& job)
	{
		for (;; std::this_thread::sleep_for(std::chrono::milliseconds(5)))
		{
			job.checkCancelled();
			const std::scoped_lock lock(m_hardwareAccess.mutex);
			if (m_hardwareAccess.device != render->setup().device)
				throw CommandError("the audio device changed before the render through external hardware began");
			if (!m_hardwareAccess.running && !render->setup().offline)
				throw CommandError("the audio device stopped before the render through external hardware began");
			if (m_hardwareAccess.render.load(std::memory_order_acquire) != nullptr ||
				m_measurement.load(std::memory_order_acquire) != nullptr)
				continue;
			m_hardwareAccess.owner = render;
			m_hardwareAccess.render.store(render.get(), std::memory_order_release);
			return;
		}
	}

	void AudioEngine::disconnectHardware(const HardwareRender& render)
	{
		const std::scoped_lock lock(m_hardwareAccess.mutex);
		HardwareRender* const playing = m_hardwareAccess.render.load(std::memory_order_acquire);
		if (playing != &render)
			return;
		// The audio thread lets go of it at its next block, and owner keeps it until the next render. Without one, the
		// mutex keeps offline blocks away.
		playing->finish();
		if (m_hardwareAccess.running)
			return;
		playing->resetMidi(m_midi, hostTime());
		// No block ends the render's clock now: the destinations get its Stop at once (#3334).
		if (m_device != nullptr)
			m_sync.stopDestinations(m_midi, hostTime(), m_device->format().sampleRate);
		m_hardwareAccess.render.store(nullptr, std::memory_order_release);
	}

	void AudioEngine::abortHardware()
	{
		const std::scoped_lock lock(m_hardwareAccess.mutex);
		m_hardwareAccess.running = false;
		HardwareRender* const playing = m_hardwareAccess.render.exchange(nullptr);
		if (playing == nullptr)
			return;
		playing->resetMidi(m_midi, hostTime());
		// The render drove the synchronization destinations while it played, and no block ends its clock now: they
		// get its Stop at once (#3334).
		if (m_device != nullptr)
			m_sync.stopDestinations(m_midi, hostTime(), m_device->format().sampleRate);
		playing->fail("the audio device stopped");
	}

	void AudioEngine::failHardware(const char* reason)
	{
		const std::scoped_lock lock(m_hardwareAccess.mutex);
		++m_hardwareAccess.device;
		if (HardwareRender* const playing = m_hardwareAccess.render.load(std::memory_order_acquire))
			playing->fail(reason);
	}

	void AudioEngine::waitForHardware(uint32_t frames)
	{
		const auto deadline = std::chrono::steady_clock::now() + g_offlineWait;
		for (; std::chrono::steady_clock::now() < deadline; std::this_thread::sleep_for(std::chrono::milliseconds(1)))
		{
			const std::scoped_lock lock(m_hardwareAccess.mutex);
			const HardwareRender* const playing = m_hardwareAccess.render.load(std::memory_order_acquire);
			if (playing == nullptr || playing->ready(frames))
				return;
		}
	}

	void AudioEngine::processHardware(
		HardwareRender& render, const audio::DeviceBlock& block, HostTime portTime) noexcept
	{
		if (!render.finished())
		{
			render.process(block, m_midi, portTime, m_device->overloads());
			return;
		}
		render.resetMidi(m_midi, portTime);
		// The render drove the synchronization destinations while it played: they get the Stop that ends its clock,
		// and the live engine starts afresh from here on (#3334).
		m_sync.stopDestinations(m_midi, portTime, m_device->format().sampleRate);
		m_hardwareAccess.render.store(nullptr, std::memory_order_release); // last: another render may free it now
	}
}
