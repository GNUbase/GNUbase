// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/midi/wms.h"

#include "platform/log.h"
#include "platform/midi/ump.h"
#include "platform/midi/wmsabi.h"
#include "platform/winutf8.h"

#include <combaseapi.h>
#include <roapi.h>
#include <windows.foundation.h>
#include <winstring.h>
#include <wrl/client.h>
#include <wrl/ftm.h>
#include <wrl/implements.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace gnubase::midi
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		std::runtime_error failure(const std::string& what, HRESULT result)
		{
			std::array<char, 16> code{};
			std::snprintf(code.data(), code.size(), "0x%08lx", static_cast<unsigned long>(result));
			return std::runtime_error(what + " (error " + code.data() + ")");
		}

		void check(HRESULT result, const char* what)
		{
			if (FAILED(result))
				throw failure(what, result);
		}

		// A string for one call to the API.
		class StringReference
		{
		public:
			explicit StringReference(const std::wstring& text)
			{
				check(
					WindowsCreateStringReference(text.c_str(), static_cast<UINT32>(text.size()), &m_header, &m_string),
					"cannot make a string");
			}
			HSTRING get() const { return m_string; }

		private:
			HSTRING_HEADER m_header{};
			HSTRING m_string = nullptr;
		};

		// Takes a string that the API returned.
		std::wstring taken(HSTRING string)
		{
			UINT32 length = 0;
			const wchar_t* text = WindowsGetStringRawBuffer(string, &length);
			std::wstring result(text, length);
			WindowsDeleteString(string);
			return result;
		}

		template <typename T> std::wstring nameOf(T& object)
		{
			HSTRING name = nullptr;
			return SUCCEEDED(object.name(&name)) ? taken(name) : std::wstring();
		}

		std::wstring idOf(wms::IMidiEndpointDeviceInformation& device)
		{
			HSTRING id = nullptr;
			return SUCCEEDED(device.endpointDeviceId(&id)) ? taken(id) : std::wstring();
		}

		// What a list that the API returned holds.
		template <typename T> std::vector<ComPtr<T>> itemsOf(const ComPtr<wms::IVectorView<T>>& list)
		{
			std::vector<ComPtr<T>> items;
			UINT32 size = 0;
			if (list == nullptr || FAILED(list->size(&size)))
				return items;
			for (UINT32 i = 0; i < size; ++i)
			{
				ComPtr<T> item;
				if (SUCCEEDED(list->getAt(i, &item)) && item != nullptr)
					items.push_back(std::move(item));
			}
			return items;
		}

		// The service stamps with the performance counter, which steady_clock, and so host time, counts in too.
		int64_t ticksPerSecond()
		{
			static const int64_t frequency = []
			{
				LARGE_INTEGER value{};
				QueryPerformanceFrequency(&value);
				return value.QuadPart;
			}();
			return frequency;
		}

		constexpr int64_t g_second = 1000000000;

		HostTime fromTicks(uint64_t timestamp)
		{
			if (timestamp == 0)
				return hostTime();
			const auto ticks = static_cast<int64_t>(timestamp);
			return (ticks / ticksPerSecond() * g_second) + (ticks % ticksPerSecond() * g_second / ticksPerSecond());
		}

		uint64_t toTicks(HostTime time)
		{
			if (time <= hostTime())
				return wms::g_sendImmediately;
			return static_cast<uint64_t>(
				(time / g_second * ticksPerSecond()) + (time % g_second * ticksPerSecond() / g_second));
		}

		// Keeps the process's multithreaded apartment, in which every thread that hasn't chosen another one calls the
		// API, for as long as the API's objects are there.
		class Apartment
		{
		public:
			Apartment() { check(CoIncrementMTAUsage(&m_cookie), "cannot start COM"); }
			~Apartment() { CoDecrementMTAUsage(m_cookie); }
			Apartment(const Apartment&) = delete;
			Apartment& operator=(const Apartment&) = delete;

		private:
			CO_MTA_USAGE_COOKIE m_cookie = nullptr;
		};

		// Gives an endpoint's messages to the open inputs of their groups, on the API's thread.
		class Listener
			: public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
				  Microsoft::WRL::FtmBase, wms::IMessagesReceivedCallback>
		{
		public:
			int add(uint8_t group, Receiver receiver)
			{
				const std::scoped_lock lock(m_mutex);
				m_inputs[m_next] = {group, std::move(receiver)};
				return m_next++;
			}

			void remove(int number)
			{
				const std::scoped_lock lock(m_mutex);
				m_inputs.erase(number);
			}

			HRESULT STDMETHODCALLTYPE messagesReceived(GUID /*session*/, GUID /*connection*/, UINT64 timestamp,
				UINT32 wordCount, const UINT32* messages) override
			{
				const HostTime time = fromTicks(timestamp);
				const std::scoped_lock lock(m_mutex);
				readPackets(messages, wordCount, m_sysex,
					[this, time](uint8_t group, const audio::MidiMessage& message)
					{
						for (const auto& [number, input] : m_inputs)
							if (input.first == group)
								input.second(message, time);
					});
				return S_OK;
			}

		private:
			std::mutex m_mutex; // guards the inputs; receivers are called with it held
			std::map<int, std::pair<uint8_t, Receiver>> m_inputs; // group and receiver
			std::array<SysexInput, 16> m_sysex;                   // the SysEx each group's packets assemble to
			int m_next = 0;
		};

		// The connection to an endpoint, which all its open ports share.
		class Connection
		{
		public:
			Connection(
				std::shared_ptr<Apartment> apartment, ComPtr<wms::IMidiSession> session, const std::wstring& endpoint)
				: m_apartment(std::move(apartment)), m_session(std::move(session)),
				  m_listener(Microsoft::WRL::Make<Listener>())
			{
				if (m_listener == nullptr)
					throw failure("cannot listen to the MIDI endpoint", E_OUTOFMEMORY);
				check(m_session->createEndpointConnection(StringReference(endpoint).get(), &m_connection),
					"cannot connect to the MIDI endpoint");
				if (m_connection == nullptr)
					throw failure("cannot connect to the MIDI endpoint", E_FAIL);
				try
				{
					check(m_connection.As(&m_raw), "cannot exchange packets with the MIDI endpoint");
					// Before it opens, as the API wants it.
					check(m_raw->setMessagesReceivedCallback(m_listener.Get()), "cannot listen to the MIDI endpoint");
					boolean opened = 0;
					check(m_connection->open(&opened), "cannot open the MIDI endpoint");
					if (opened == 0)
						throw failure("cannot open the MIDI endpoint", E_FAIL);
				}
				catch (...)
				{
					close();
					throw;
				}
			}

			~Connection() { close(); }

			Connection(const Connection&) = delete;
			Connection& operator=(const Connection&) = delete;

			Listener& listener() { return *m_listener.Get(); }

			// Whether the device takes MIDI 2.0 messages on a group. Changes while outputs are open, as a device may
			// declare its blocks only some time after it came.
			void setMidi2(uint8_t group, bool midi2) { m_midi2.at(group) = midi2; }
			bool midi2(uint8_t group) const { return m_midi2.at(group); }

			void send(const uint32_t* words, uint32_t count, HostTime time)
			{
				check(m_raw->sendMidiMessagesRaw(toTicks(time), count, words), "cannot send to the MIDI endpoint");
			}

		private:
			void close()
			{
				if (m_raw != nullptr)
					m_raw->removeMessagesReceivedCallback(); // waits until it doesn't run
				ComPtr<wms::IMidiEndpointConnectionSource> source;
				GUID id{};
				if (SUCCEEDED(m_connection.As(&source)) && SUCCEEDED(source->connectionId(&id)))
					m_session->disconnectEndpointConnection(id);
			}

			std::shared_ptr<Apartment> m_apartment; // outlives the API's objects
			ComPtr<wms::IMidiSession> m_session;
			ComPtr<Listener> m_listener;
			ComPtr<wms::IMidiEndpointConnection> m_connection;
			ComPtr<wms::IMidiEndpointConnectionRaw> m_raw;
			std::array<std::atomic<bool>, 16> m_midi2{}; // by group
		};

		class WmsInput : public Input
		{
		public:
			WmsInput(std::shared_ptr<Connection> connection, uint8_t group, Receiver receiver)
				: m_connection(std::move(connection)),
				  m_number(m_connection->listener().add(group, std::move(receiver)))
			{
			}
			~WmsInput() override { m_connection->listener().remove(m_number); }
			WmsInput(const WmsInput&) = delete;
			WmsInput& operator=(const WmsInput&) = delete;

		private:
			std::shared_ptr<Connection> m_connection;
			int m_number;
		};

		// The service schedules what is sent for later.
		class WmsOutput : public Output
		{
		public:
			WmsOutput(std::shared_ptr<Connection> connection, uint8_t group)
				: m_connection(std::move(connection)), m_group(group)
			{
			}

			void send(const audio::MidiMessage& message, HostTime time) override
			{
				if (message.bytes[0] == 0xf0) // a SysEx goes out as data packets (UMP type 3)
				{
					std::array<uint32_t, 16> words{};
					const size_t packets = sysex7Packets(message, m_group, words.data(), words.size() / 2);
					if (packets != 0)
					{
						m_connection->send(words.data(), static_cast<uint32_t>(packets * 2), time);
						m_last = std::max(m_last, time);
					}
					return;
				}
				std::array<uint32_t, 2> words =
					m_connection->midi2(m_group) ? midi2Packet(message) : midi1Packet(message);
				if (words[0] == 0)
					return; // nothing to say in this protocol
				words[0] |= uint32_t{m_group} << 24U;
				m_connection->send(words.data(), g_packetWords.at(words[0] >> 28U), time);
				m_last = std::max(m_last, time);
			}

			// The service doesn't tell when it has sent a message: the last one is out a moment after it was due.
			void flush(HostTime until) override
			{
				constexpr HostTime moment = 10000000;
				const HostTime wait = std::min(until, m_last + moment) - hostTime();
				if (wait > 0)
					std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
			}

		private:
			std::shared_ptr<Connection> m_connection;
			uint8_t m_group;
			HostTime m_last = 0; // when the last message is due
		};

		enum class Change
		{
			Added,
			Removed,
			Updated,
			Completed, // the endpoints there were when the watcher started are all added
		};

		// What the watcher's handlers call, until it ends.
		struct Watching
		{
			std::mutex mutex; // guards the others
			// Gets the device id of an endpoint that went, or an empty one for another change.
			std::function<void(const std::wstring& gone)> changed;
			bool completed = false;
		};

		// The handler of one of the watcher's events, with that event's interface I. Any thread may call it.
		template <typename I> class WatcherHandler
			: public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
				  Microsoft::WRL::FtmBase, I>
		{
		public:
			WatcherHandler(std::shared_ptr<Watching> watching, Change change)
				: m_watching(std::move(watching)), m_change(change)
			{
			}

			HRESULT STDMETHODCALLTYPE invoke(IInspectable* /*sender*/, IInspectable* arguments) override
			{
				std::wstring gone;
				if (m_change == Change::Removed && arguments != nullptr)
				{
					ComPtr<wms::IRemovedEventArgs> removed;
					ComPtr<wms::IMidiEndpointDeviceInformation> device;
					if (SUCCEEDED(arguments->QueryInterface(IID_PPV_ARGS(&removed))) &&
						SUCCEEDED(removed->removedDevice(&device)) && device != nullptr)
						gone = idOf(*device.Get());
				}
				const std::scoped_lock lock(m_watching->mutex);
				m_watching->completed = m_watching->completed || m_change == Change::Completed;
				// Those there were at the start are listed anyway: one change for them all, once they are complete.
				if (m_watching->changed && m_watching->completed)
					m_watching->changed(gone);
				return S_OK;
			}

		private:
			std::shared_ptr<Watching> m_watching;
			Change m_change;
		};

		// Reports endpoints that come, go and change: their names and their function blocks, which a device may
		// declare only some time after it came.
		class Watcher
		{
		public:
			// Calls changed on the API's threads.
			Watcher(ComPtr<wms::IMidiEndpointDeviceWatcher> watcher, std::function<void(const std::wstring&)> changed)
				: m_watcher(std::move(watcher)), m_watching(std::make_shared<Watching>())
			{
				m_watching->changed = std::move(changed);
				using W = wms::IMidiEndpointDeviceWatcher;
				HRESULT result = add<wms::IAddedHandler>(&W::addAdded, Change::Added, m_added);
				if (SUCCEEDED(result))
					result = add<wms::IRemovedHandler>(&W::addRemoved, Change::Removed, m_removed);
				if (SUCCEEDED(result))
					result = add<wms::IUpdatedHandler>(&W::addUpdated, Change::Updated, m_updated);
				if (SUCCEEDED(result))
					result = add<wms::ICompletedHandler>(&W::addEnumerationCompleted, Change::Completed, m_completed);
				if (SUCCEEDED(result))
					result = m_watcher->start();
				if (FAILED(result))
					logging::warning("Windows MIDI Services won't report MIDI devices plugged in or out");
			}

			~Watcher()
			{
				{
					const std::scoped_lock lock(m_watching->mutex);
					m_watching->changed = nullptr;
				}
				m_watcher->stop();
				if (m_added != 0)
					m_watcher->removeAdded(m_added);
				if (m_removed != 0)
					m_watcher->removeRemoved(m_removed);
				if (m_updated != 0)
					m_watcher->removeUpdated(m_updated);
				if (m_completed != 0)
					m_watcher->removeEnumerationCompleted(m_completed);
			}

			Watcher(const Watcher&) = delete;
			Watcher& operator=(const Watcher&) = delete;

		private:
			template <typename I, typename Method> HRESULT add(Method method, Change change, INT64& token)
			{
				const auto handler = Microsoft::WRL::Make<WatcherHandler<I>>(m_watching, change);
				return handler == nullptr ? E_OUTOFMEMORY : (m_watcher.Get()->*method)(handler.Get(), &token);
			}

			ComPtr<wms::IMidiEndpointDeviceWatcher> m_watcher;
			std::shared_ptr<Watching> m_watching;
			INT64 m_added = 0;
			INT64 m_removed = 0;
			INT64 m_updated = 0;
			INT64 m_completed = 0;
		};

		// How an endpoint uses a group in one direction.
		struct Direction
		{
			bool used = false;
			bool midi2 = true; // false where a block there stands for a MIDI 1.0 connection
		};

		// The directions of a group, seen from the device, and the block that names it.
		struct Group
		{
			Direction receives;
			Direction sends;
			std::wstring block;
		};

		void addBlock(wms::IMidiFunctionBlock& block, std::map<uint8_t, Group>& groups)
		{
			boolean active = 0;
			int32_t direction = 0;
			ComPtr<wms::IMidiGroup> first;
			BYTE index = 0;
			BYTE count = 0;
			if (FAILED(block.isActive(&active)) || active == 0 || FAILED(block.direction(&direction)) ||
				FAILED(block.firstGroup(&first)) || first == nullptr || FAILED(first->index(&index)) ||
				FAILED(block.groupCount(&count)))
				return;
			int32_t midi1 = wms::g_not10;
			const bool midi2 = FAILED(block.representsMidi10Connection(&midi1)) || midi1 == wms::g_not10;
			const auto use = [midi2](Direction& way)
			{
				way.used = true;
				way.midi2 = way.midi2 && midi2;
			};
			for (int i = index; i < std::min(index + count, 16); ++i)
			{
				Group& group = groups[static_cast<uint8_t>(i)]; // blocks may share a group
				if ((direction & wms::g_blockReceives) != 0)
					use(group.receives);
				if ((direction & wms::g_blockSends) != 0)
					use(group.sends);
				if (group.block.empty())
					group.block = nameOf(block);
			}
		}

		// The groups an endpoint uses. Function blocks count before the group terminal blocks of a USB device; an
		// endpoint that has declared neither (yet) uses its first group both ways.
		std::map<uint8_t, Group> groupsOf(wms::IMidiEndpointDeviceInformation& device)
		{
			std::map<uint8_t, Group> groups;
			ComPtr<wms::IVectorView<wms::IMidiFunctionBlock>> functionBlocks;
			device.getDeclaredFunctionBlocks(&functionBlocks);
			const auto declared = itemsOf(functionBlocks);
			for (const ComPtr<wms::IMidiFunctionBlock>& block : declared)
				addBlock(*block.Get(), groups);
			if (!declared.empty())
				return groups;
			ComPtr<wms::IVectorView<wms::IMidiGroupTerminalBlock>> terminalBlocks;
			device.getGroupTerminalBlocks(&terminalBlocks);
			for (const ComPtr<wms::IMidiGroupTerminalBlock>& terminal : itemsOf(terminalBlocks))
			{
				ComPtr<wms::IMidiFunctionBlock> block;
				if (SUCCEEDED(terminal->asEquivalentFunctionBlock(&block)) && block != nullptr)
					addBlock(*block.Get(), groups);
			}
			if (groups.empty())
				groups[0] = {{true, true}, {true, true}, {}};
			return groups;
		}

		// Whether an endpoint is configured for MIDI 1.0, whatever its blocks say.
		bool configuredForMidi1(wms::IMidiEndpointDeviceInformation& device)
		{
			ComPtr<wms::IMidiDeclaredStreamConfiguration> configuration;
			int32_t protocol = 0;
			return SUCCEEDED(device.getDeclaredStreamConfiguration(&configuration)) && configuration != nullptr &&
				SUCCEEDED(configuration->protocol(&protocol)) && protocol == wms::g_midi1Protocol;
		}

		class WmsBackend : public Backend
		{
		public:
			explicit WmsBackend(WmsOptions options) : m_options(std::move(options))
			{
				if (!m_options.factories)
					m_options.factories = [](const wchar_t* runtimeClass, const GUID& id, void** factory) -> long
					{ return RoGetActivationFactory(StringReference(runtimeClass).get(), id, factory); };
			}

			// Its ports are closed by now, so the session has no connections left.
			~WmsBackend() override
			{
				m_watcher.reset();
				ComPtr<ABI::Windows::Foundation::IClosable> session;
				if (m_session != nullptr && SUCCEEDED(m_session.As(&session)))
					session->Close();
			}

			WmsBackend(const WmsBackend&) = delete;
			WmsBackend& operator=(const WmsBackend&) = delete;

			std::string name() const override { return "wms"; }
			std::string replaces() const override { return "winmm"; }

			std::vector<PortInfo> ports() override
			{
				start();
				watch();
				m_ports = list();
				std::vector<PortInfo> ports;
				ports.reserve(m_ports.size());
				for (const Listed& port : m_ports)
				{
					ports.push_back(port.info);
					const auto open = m_connections.find(port.info.device);
					if (port.info.input || open == m_connections.end())
						continue;
					if (const std::shared_ptr<Connection> connection = open->second.lock())
						connection->setMidi2(port.group, port.info.midi2); // open outputs follow a change
				}
				return ports;
			}

			std::unique_ptr<Input> openInput(const std::string& id, Receiver receiver) override
			{
				const Listed port = find(id, true);
				return std::make_unique<WmsInput>(connect(port), port.group, std::move(receiver));
			}

			std::unique_ptr<Output> openOutput(const std::string& id) override
			{
				const Listed port = find(id, false);
				std::shared_ptr<Connection> connection = connect(port);
				connection->setMidi2(port.group, port.info.midi2);
				return std::make_unique<WmsOutput>(std::move(connection), port.group);
			}

		private:
			struct Listed
			{
				PortInfo info;
				std::wstring endpoint; // its device id
				uint8_t group = 0;
			};

			template <typename T> ComPtr<T> factory(const wchar_t* runtimeClass) const
			{
				ComPtr<T> result;
				check(m_options.factories(runtimeClass, __uuidof(T), reinterpret_cast<void**>(result.GetAddressOf())),
					"this Windows doesn't have the API of Windows MIDI Services");
				return result;
			}

			// Throws where the API is missing, or the user of this Windows chose the older APIs for MIDI.
			void start()
			{
				if (m_session != nullptr)
					return;
				if (m_apartment == nullptr)
					m_apartment = std::make_shared<Apartment>();
				const auto api = factory<wms::IMidiApiStatics>(wms::g_apiClass);
				int32_t mode = 0;
				check(api->getCurrentlySelectedApiMode(&mode), "cannot ask for the MIDI mode of Windows");
				if (mode != wms::g_fullServicesMode)
					throw std::runtime_error("Windows is set to its older MIDI interfaces");
				boolean available = 0;
				if (FAILED(api->ensureServiceAvailable(&available)) || available == 0)
					throw std::runtime_error("the MIDI service of Windows doesn't run");
				check(factory<wms::IMidiSessionStatics>(wms::g_sessionClass)
						  ->create(StringReference(L"GNUbase").get(), &m_session),
					"cannot start a MIDI session");
				if (m_session == nullptr)
					throw failure("cannot start a MIDI session", E_FAIL);
			}

			uint32_t filters() const
			{
				return m_options.diagnosticPorts ? wms::g_diagnostic : wms::g_nativeUmp | wms::g_nativeMidi1;
			}

			void watch()
			{
				if (m_watcher != nullptr)
					return;
				ComPtr<wms::IMidiEndpointDeviceWatcher> watcher;
				check(factory<wms::IMidiEndpointDeviceWatcherStatics>(wms::g_watcherClass)->create(filters(), &watcher),
					"cannot watch the MIDI endpoints");
				if (watcher == nullptr)
					throw failure("cannot watch the MIDI endpoints", E_FAIL);
				m_watcher = std::make_unique<Watcher>(std::move(watcher),
					[this](const std::wstring& gone)
					{
						if (!gone.empty())
						{
							const std::scoped_lock lock(m_goneMutex);
							++m_gone[gone];
						}
						portsChanged();
					});
			}

			std::vector<Listed> list()
			{
				const auto devices = factory<wms::IMidiEndpointDeviceInformationStatics>(wms::g_deviceClass);
				std::vector<Listed> ports;
				// MIDI 1.0 devices apart, as nothing else tells them from MIDI 2.0 ones.
				for (const uint32_t filter :
					{filters() & (wms::g_nativeUmp | wms::g_diagnostic), filters() & wms::g_nativeMidi1})
				{
					if (filter == 0)
						continue;
					ComPtr<wms::IVectorView<wms::IMidiEndpointDeviceInformation>> found;
					check(devices->findAll(wms::g_sortByName, filter, &found), "cannot list the MIDI endpoints");
					for (const ComPtr<wms::IMidiEndpointDeviceInformation>& device : itemsOf(found))
						add(*device.Get(), filter != wms::g_nativeMidi1 && !configuredForMidi1(*device.Get()), ports);
				}
				// Inputs first, as every backend lists them.
				std::stable_partition(ports.begin(), ports.end(), [](const Listed& port) { return port.info.input; });
				return ports;
			}

			// midi2: whether the endpoint speaks MIDI 2.0 where its blocks don't say otherwise. The service doesn't
			// translate what is sent for the blocks of an endpoint, so each port has to have the right protocol.
			void add(wms::IMidiEndpointDeviceInformation& device, bool midi2, std::vector<Listed>& ports)
			{
				const std::wstring endpoint = idOf(device);
				if (endpoint.empty())
					return;
				const std::string id = utf8(endpoint.c_str());
				const std::string deviceName = utf8(nameOf(device).c_str());
				std::string connected; // changes when the endpoint went and came back
				{
					const std::scoped_lock lock(m_goneMutex);
					const auto gone = m_gone.find(endpoint);
					connected = id + ' ' + std::to_string(gone == m_gone.end() ? 0 : gone->second);
				}
				const std::map<uint8_t, Group> groups = groupsOf(device);
				for (const auto& [index, group] : groups)
				{
					const std::string number = std::to_string(index + 1);
					std::string name = deviceName.empty() ? id : deviceName;
					if (groups.size() > 1)
						name += " (Group " + number +
							(group.block.empty() ? std::string() : ", " + utf8(group.block.c_str())) + ")";
					for (const bool input : {true, false})
						if (const Direction& way = input ? group.sends : group.receives; way.used)
							ports.push_back({{id + " group " + number, name, input, midi2 && way.midi2, connected},
								endpoint, index});
				}
			}

			// A port as the last listing had it, as MidiPorts opens many after one listing.
			Listed find(const std::string& id, bool input)
			{
				const auto search = [this, &id, input]
				{
					return std::find_if(m_ports.begin(), m_ports.end(),
						[&id, input](const Listed& port) { return port.info.id == id && port.info.input == input; });
				};
				auto found = search();
				if (found == m_ports.end())
				{
					ports();
					found = search();
				}
				if (found == m_ports.end())
					throw std::runtime_error(std::string(input ? "no MIDI input " : "no MIDI output ") + id);
				return *found;
			}

			// By PortInfo::device, so that a port of an endpoint that came back doesn't share the connection that
			// ports from before keep.
			std::shared_ptr<Connection> connect(const Listed& port)
			{
				std::weak_ptr<Connection>& shared = m_connections[port.info.device];
				std::shared_ptr<Connection> connection = shared.lock();
				if (connection == nullptr)
				{
					connection = std::make_shared<Connection>(m_apartment, m_session, port.endpoint);
					shared = connection;
				}
				return connection;
			}

			WmsOptions m_options;
			std::shared_ptr<Apartment> m_apartment; // before the API's objects
			ComPtr<wms::IMidiSession> m_session;
			std::vector<Listed> m_ports; // the last listing
			std::map<std::string, std::weak_ptr<Connection>> m_connections;
			std::mutex m_goneMutex;             // guards m_gone
			std::map<std::wstring, int> m_gone; // how often each endpoint went, by its device id
			std::unique_ptr<Watcher> m_watcher; // last: its handlers use the others
		};
	}

	std::unique_ptr<Backend> makeWmsBackend(WmsOptions options)
	{
		return std::make_unique<WmsBackend>(std::move(options));
	}
}
