// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/midi/dummyport.h"

#include "platform/midi/ump.h"

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace gnubase::midi
{
	struct DummyBackend::State
	{
		struct Loopback
		{
			std::string name;
			bool midi2 = false;
		};
		std::mutex mutex; // guards everything below; receivers are called with it held
		std::vector<Loopback> loopbacks;
		std::map<std::string, int> unplugged;                   // how often each loopback was removed
		std::map<int, std::pair<std::string, Receiver>> inputs; // the open inputs: their loopback and receiver
		int nextInput = 0;

		const Loopback* find(const std::string& name) const
		{
			const auto found = std::find_if(loopbacks.begin(), loopbacks.end(),
				[&name](const Loopback& loopback) { return loopback.name == name; });
			return found == loopbacks.end() ? nullptr : &*found;
		}

		bool has(const std::string& name) const { return find(name) != nullptr; }
	};

	namespace
	{
		class DummyInput : public Input
		{
		public:
			DummyInput(std::shared_ptr<DummyBackend::State> state, int number)
				: m_state(std::move(state)), m_number(number)
			{
			}

			~DummyInput() override
			{
				const std::scoped_lock lock(m_state->mutex);
				m_state->inputs.erase(m_number);
			}

		private:
			std::shared_ptr<DummyBackend::State> m_state;
			int m_number;
		};

		class DummyOutput : public Output
		{
		public:
			DummyOutput(std::shared_ptr<DummyBackend::State> state, std::string name, bool midi2)
				: m_state(std::move(state)), m_name(std::move(name)), m_midi2(midi2),
				  m_unplugged(m_state->unplugged[m_name])
			{
			}

			void send(const audio::MidiMessage& message, HostTime time) override
			{
				const std::scoped_lock lock(m_state->mutex);
				if (!m_state->has(m_name) || m_state->unplugged[m_name] != m_unplugged)
					return;
				std::array<audio::MidiMessage, 4> messages{message};
				size_t count = 1;
				if (m_midi2 && message.packet[0] != 0)
				{
					count = receiveMidi2Voice(message.packet[0], message.packet[1], messages);
				}
				else if (!m_midi2)
				{
					messages[0].attributeType = 0;
					messages[0].attributeData = 0;
					messages[0].packet = {};
					count = message.size > 0 ? 1 : 0; // MIDI 1.0 has no per-note controllers
				}
				for (size_t i = 0; i < count; ++i)
					for (const auto& [number, input] : m_state->inputs)
						if (input.first == m_name)
							input.second(messages.at(i), time);
			}

		private:
			std::shared_ptr<DummyBackend::State> m_state;
			std::string m_name;
			bool m_midi2;
			int m_unplugged; // the loopback's removals when it opened
		};
	}

	DummyBackend::DummyBackend() : m_state(std::make_shared<State>())
	{
	}

	DummyBackend::~DummyBackend() = default;

	std::vector<PortInfo> DummyBackend::ports()
	{
		const std::scoped_lock lock(m_state->mutex);
		std::vector<PortInfo> ports;
		for (const State::Loopback& loopback : m_state->loopbacks)
		{
			const std::string device = std::to_string(m_state->unplugged[loopback.name]);
			ports.push_back({loopback.name, loopback.name, true, loopback.midi2, device});
			ports.push_back({loopback.name, loopback.name, false, loopback.midi2, device});
		}
		return ports;
	}

	std::unique_ptr<Input> DummyBackend::openInput(const std::string& id, Receiver receiver)
	{
		const std::scoped_lock lock(m_state->mutex);
		if (!m_state->has(id))
			throw std::runtime_error("no MIDI input " + id);
		const int number = m_state->nextInput++;
		m_state->inputs[number] = {id, std::move(receiver)};
		return std::make_unique<DummyInput>(m_state, number);
	}

	std::unique_ptr<Output> DummyBackend::openOutput(const std::string& id)
	{
		const std::scoped_lock lock(m_state->mutex);
		const State::Loopback* loopback = m_state->find(id);
		if (loopback == nullptr)
			throw std::runtime_error("no MIDI output " + id);
		return std::make_unique<DummyOutput>(m_state, id, loopback->midi2);
	}

	void DummyBackend::addLoopback(const std::string& name, bool midi2)
	{
		{
			const std::scoped_lock lock(m_state->mutex);
			if (m_state->has(name))
				return;
			m_state->loopbacks.push_back({name, midi2});
		}
		portsChanged();
	}

	void DummyBackend::removeLoopback(const std::string& name)
	{
		{
			const std::scoped_lock lock(m_state->mutex);
			auto& loopbacks = m_state->loopbacks;
			const auto found = std::find_if(loopbacks.begin(), loopbacks.end(),
				[&name](const State::Loopback& loopback) { return loopback.name == name; });
			if (found == loopbacks.end())
				return;
			loopbacks.erase(found);
			++m_state->unplugged[name];
		}
		portsChanged();
	}
}
