// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Windows only: a stand-in for the Windows MIDI Services API (platform/midi/wmsabi.h), which most machines and CI
// don't have, for the backend wms. Its endpoints loop back: what is sent to one arrives at each connection to its peer
// at once, with the time it is due.

#include "platform/midi/wms.h"
#include "platform/midi/wmsabi.h"

#include <windows.foundation.h>
#include <winstring.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::test
{
	namespace wms = midi::wms;

	// IInspectable's methods, which nothing calls.
	template <typename T> struct Inspectable : T
	{
		HRESULT STDMETHODCALLTYPE GetIids(ULONG*, IID**) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING*) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel*) override { return E_NOTIMPL; }
	};

	template <typename T> struct InterfaceOf
	{
		using Type = T;
	};
	template <typename T> struct InterfaceOf<Inspectable<T>>
	{
		using Type = T;
	};

	// An object with the interfaces I, which starts without a reference.
	template <typename... I> class FakeObject : public I...
	{
	public:
		FakeObject() = default;
		virtual ~FakeObject() = default;
		FakeObject(const FakeObject&) = delete;
		FakeObject& operator=(const FakeObject&) = delete;

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override
		{
			*object = nullptr;
			(void)((id == __uuidof(typename InterfaceOf<I>::Type) && (*object = static_cast<I*>(this)) != nullptr) ||
				...);
			if (*object == nullptr)
				return E_NOINTERFACE;
			AddRef();
			return S_OK;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return ++m_references; }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG left = --m_references;
			if (left == 0)
				delete this;
			return left;
		}

	private:
		std::atomic<ULONG> m_references{0};
	};

	template <typename T, typename Made> HRESULT give(Made* made, T** out)
	{
		made->AddRef();
		*out = made;
		return S_OK;
	}

	inline HRESULT give(const std::wstring& text, HSTRING* out)
	{
		return WindowsCreateString(text.c_str(), static_cast<UINT32>(text.size()), out);
	}

	inline std::wstring textOf(HSTRING text)
	{
		UINT32 length = 0;
		const wchar_t* characters = WindowsGetStringRawBuffer(text, &length);
		return {characters, length};
	}

	class FakeWms
	{
	public:
		struct Block
		{
			std::wstring name;
			uint8_t firstGroup = 0;
			uint8_t groups = 1;
			int32_t direction = 3; // 1 receives, 2 sends
			bool active = true;
			int32_t midi1 = 0; // MidiFunctionBlockRepresentsMidi10Connection: 1 and 2 are MIDI 1.0
		};
		struct Endpoint
		{
			std::wstring id;
			std::wstring name;
			bool midi2 = true;
			std::vector<Block> functionBlocks;
			std::vector<Block> terminalBlocks;
			std::wstring peer;    // where what is sent to it arrives; empty: at itself
			int32_t protocol = 0; // MidiProtocol it is configured for: 1 is MIDI 1.0, 2 is MIDI 2.0
		};
		struct Sent
		{
			std::wstring endpoint;
			std::vector<uint32_t> words;
		};

		FakeWms() : m_state(std::make_shared<State>()) {}

		void setApiMode(int32_t mode) { m_state->mode = mode; }
		void setInstalled(bool installed) { m_state->installed = installed; }
		int connections() const
		{
			const std::scoped_lock lock(m_state->mutex);
			return static_cast<int>(m_state->connections.size());
		}
		std::vector<Sent> sent() const
		{
			const std::scoped_lock lock(m_state->mutex);
			return m_state->sent;
		}

		// Plugging in, changing and unplugging, as the API's watcher reports them.
		void plug(Endpoint endpoint)
		{
			{
				const std::scoped_lock lock(m_state->mutex);
				m_state->endpoints.push_back(std::move(endpoint));
			}
			m_state->notify(0, {});
		}
		void setFunctionBlocks(const std::wstring& id, std::vector<Block> blocks)
		{
			{
				const std::scoped_lock lock(m_state->mutex);
				for (Endpoint& endpoint : m_state->endpoints)
					if (endpoint.id == id)
						endpoint.functionBlocks = std::move(blocks);
			}
			m_state->notify(2, {});
		}
		void unplug(const std::wstring& id)
		{
			Endpoint gone;
			{
				const std::scoped_lock lock(m_state->mutex);
				const auto found = std::find_if(m_state->endpoints.begin(), m_state->endpoints.end(),
					[&id](const Endpoint& endpoint) { return endpoint.id == id; });
				if (found == m_state->endpoints.end())
					return;
				gone = *found;
				m_state->endpoints.erase(found);
			}
			const Microsoft::WRL::ComPtr<IInspectable> arguments =
				static_cast<wms::IRemovedEventArgs*>(new Removed(new Information(gone)));
			m_state->notify(1, arguments);
		}

		// Packets from an endpoint's device, at a performance counter time.
		void play(const std::wstring& endpoint, const std::vector<uint32_t>& words, uint64_t timestamp)
		{
			m_state->deliver(endpoint, words, timestamp);
		}

		midi::WmsFactories factories() const
		{
			return [state = m_state](const wchar_t* name, const GUID& id, void** factory) -> long
			{
				*factory = nullptr;
				if (!state->installed)
					return REGDB_E_CLASSNOTREG;
				const std::wstring runtimeClass = name;
				Microsoft::WRL::ComPtr<IUnknown> made;
				if (runtimeClass == wms::g_apiClass)
					made = static_cast<wms::IMidiApiStatics*>(new Api(state));
				else if (runtimeClass == wms::g_sessionClass)
					made = static_cast<wms::IMidiSessionStatics*>(new Sessions(state));
				else if (runtimeClass == wms::g_deviceClass)
					made = static_cast<wms::IMidiEndpointDeviceInformationStatics*>(new Devices(state));
				else if (runtimeClass == wms::g_watcherClass)
					made = static_cast<wms::IMidiEndpointDeviceWatcherStatics*>(new Watchers(state));
				return made == nullptr ? REGDB_E_CLASSNOTREG : made->QueryInterface(id, factory);
			};
		}

	private:
		using Callback = wms::IMessagesReceivedCallback*; // the API takes no reference to it either
		using Handler = Microsoft::WRL::ComPtr<wms::IWatcherHandler>;

		struct State
		{
			mutable std::mutex mutex; // guards the containers
			std::atomic<bool> installed{true};
			std::atomic<int32_t> mode{0};
			std::vector<Endpoint> endpoints;
			std::vector<Sent> sent;
			std::map<uint32_t, std::pair<std::wstring, Callback>> connections; // the open ones: endpoint and callback
			uint32_t nextConnection = 1;
			std::map<int, Handler> handlers; // by event: added, removed, updated, enumeration completed
			bool watching = false;

			void deliver(const std::wstring& endpoint, const std::vector<uint32_t>& words, uint64_t timestamp)
			{
				std::vector<Callback> callbacks;
				{
					const std::scoped_lock lock(mutex);
					for (const auto& [number, connection] : connections)
						if (connection.first == endpoint)
							callbacks.push_back(connection.second);
				}
				for (const Callback& callback : callbacks)
					callback->messagesReceived({}, {}, timestamp, static_cast<UINT32>(words.size()), words.data());
			}

			void notify(int event, const Microsoft::WRL::ComPtr<IInspectable>& arguments)
			{
				Handler handler;
				{
					const std::scoped_lock lock(mutex);
					if (!watching)
						return;
					handler = handlers[event];
				}
				if (handler != nullptr)
					handler->invoke(nullptr, arguments.Get());
			}
		};
		using Shared = std::shared_ptr<State>;

		class Api : public FakeObject<Inspectable<wms::IMidiApiStatics>>
		{
		public:
			explicit Api(Shared state) : m_state(std::move(state)) {}
			HRESULT STDMETHODCALLTYPE ensureServiceAvailable(boolean* available) override
			{
				*available = 1;
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE getCurrentlySelectedApiMode(int32_t* mode) override
			{
				*mode = m_state->mode;
				return S_OK;
			}

		private:
			Shared m_state;
		};

		class Group : public FakeObject<Inspectable<wms::IMidiGroup>>
		{
		public:
			explicit Group(uint8_t index) : m_index(index) {}
			HRESULT STDMETHODCALLTYPE index(BYTE* index) override
			{
				*index = m_index;
				return S_OK;
			}

		private:
			uint8_t m_index;
		};

		class FunctionBlock : public FakeObject<Inspectable<wms::IMidiFunctionBlock>>
		{
		public:
			explicit FunctionBlock(Block block) : m_block(std::move(block)) {}
			HRESULT STDMETHODCALLTYPE name(HSTRING* name) override { return give(m_block.name, name); }
			HRESULT STDMETHODCALLTYPE isActive(boolean* active) override
			{
				*active = m_block.active ? 1 : 0;
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE direction(int32_t* direction) override
			{
				*direction = m_block.direction;
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE representsMidi10Connection(int32_t* represents) override
			{
				*represents = m_block.midi1;
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE firstGroup(wms::IMidiGroup** group) override
			{
				return give(new Group(m_block.firstGroup), group);
			}
			HRESULT STDMETHODCALLTYPE groupCount(BYTE* count) override
			{
				*count = m_block.groups;
				return S_OK;
			}

		private:
			Block m_block;
		};

		class TerminalBlock : public FakeObject<Inspectable<wms::IMidiGroupTerminalBlock>>
		{
		public:
			explicit TerminalBlock(Block block) : m_block(std::move(block)) {}
			HRESULT STDMETHODCALLTYPE asEquivalentFunctionBlock(wms::IMidiFunctionBlock** block) override
			{
				return give(new FunctionBlock(m_block), block);
			}

		private:
			Block m_block;
		};

		// An IVectorView has no id of its own here (wmsabi.h), so it answers for IInspectable's.
		template <typename T> class List : public FakeObject<Inspectable<wms::IVectorView<T>>>
		{
		public:
			explicit List(std::vector<Microsoft::WRL::ComPtr<T>> items) : m_items(std::move(items)) {}
			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** object) override
			{
				*object = nullptr;
				return E_NOINTERFACE;
			}
			HRESULT STDMETHODCALLTYPE getAt(UINT32 index, T** item) override
			{
				return index < m_items.size() ? m_items[index].CopyTo(item) : E_BOUNDS;
			}
			HRESULT STDMETHODCALLTYPE size(UINT32* size) override
			{
				*size = static_cast<UINT32>(m_items.size());
				return S_OK;
			}

		private:
			std::vector<Microsoft::WRL::ComPtr<T>> m_items;
		};

		class StreamConfiguration : public FakeObject<Inspectable<wms::IMidiDeclaredStreamConfiguration>>
		{
		public:
			explicit StreamConfiguration(int32_t protocol) : m_protocol(protocol) {}
			HRESULT STDMETHODCALLTYPE protocol(int32_t* protocol) override
			{
				*protocol = m_protocol;
				return S_OK;
			}

		private:
			int32_t m_protocol;
		};

		class Information : public FakeObject<Inspectable<wms::IMidiEndpointDeviceInformation>>
		{
		public:
			explicit Information(Endpoint endpoint) : m_endpoint(std::move(endpoint)) {}
			HRESULT STDMETHODCALLTYPE endpointDeviceId(HSTRING* id) override { return give(m_endpoint.id, id); }
			HRESULT STDMETHODCALLTYPE name(HSTRING* name) override { return give(m_endpoint.name, name); }
			HRESULT STDMETHODCALLTYPE getDeclaredStreamConfiguration(
				wms::IMidiDeclaredStreamConfiguration** configuration) override
			{
				return give(new StreamConfiguration(m_endpoint.protocol), configuration);
			}
			HRESULT STDMETHODCALLTYPE getDeclaredFunctionBlocks(
				wms::IVectorView<wms::IMidiFunctionBlock>** blocks) override
			{
				std::vector<Microsoft::WRL::ComPtr<wms::IMidiFunctionBlock>> items;
				for (const Block& block : m_endpoint.functionBlocks)
					items.emplace_back(new FunctionBlock(block));
				return give(new List<wms::IMidiFunctionBlock>(std::move(items)), blocks);
			}
			HRESULT STDMETHODCALLTYPE getGroupTerminalBlocks(
				wms::IVectorView<wms::IMidiGroupTerminalBlock>** blocks) override
			{
				std::vector<Microsoft::WRL::ComPtr<wms::IMidiGroupTerminalBlock>> items;
				for (const Block& block : m_endpoint.terminalBlocks)
					items.emplace_back(new TerminalBlock(block));
				return give(new List<wms::IMidiGroupTerminalBlock>(std::move(items)), blocks);
			}

		private:
			Endpoint m_endpoint;
		};

		class Removed : public FakeObject<Inspectable<wms::IRemovedEventArgs>>
		{
		public:
			explicit Removed(wms::IMidiEndpointDeviceInformation* device) : m_device(device) {}
			HRESULT STDMETHODCALLTYPE removedDevice(wms::IMidiEndpointDeviceInformation** device) override
			{
				return m_device.CopyTo(device);
			}

		private:
			Microsoft::WRL::ComPtr<wms::IMidiEndpointDeviceInformation> m_device;
		};

		class Devices : public FakeObject<Inspectable<wms::IMidiEndpointDeviceInformationStatics>>
		{
		public:
			explicit Devices(Shared state) : m_state(std::move(state)) {}
			HRESULT STDMETHODCALLTYPE findAll(int32_t /*sortOrder*/, uint32_t filters,
				wms::IVectorView<wms::IMidiEndpointDeviceInformation>** devices) override
			{
				std::vector<Microsoft::WRL::ComPtr<wms::IMidiEndpointDeviceInformation>> items;
				const std::scoped_lock lock(m_state->mutex);
				for (const Endpoint& endpoint : m_state->endpoints)
					if ((filters & (endpoint.midi2 ? wms::g_nativeUmp : wms::g_nativeMidi1)) != 0)
						items.emplace_back(new Information(endpoint));
				return give(new List<wms::IMidiEndpointDeviceInformation>(std::move(items)), devices);
			}

		private:
			Shared m_state;
		};

		class Watcher : public FakeObject<Inspectable<wms::IMidiEndpointDeviceWatcher>>
		{
		public:
			explicit Watcher(Shared state) : m_state(std::move(state)) {}
			HRESULT STDMETHODCALLTYPE start() override
			{
				{
					const std::scoped_lock lock(m_state->mutex);
					m_state->watching = true;
				}
				m_state->notify(3, {});
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE stop() override
			{
				const std::scoped_lock lock(m_state->mutex);
				m_state->watching = false;
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE addAdded(wms::IWatcherHandler* handler, INT64* token) override
			{
				return add(0, handler, __uuidof(wms::IAddedHandler), token);
			}
			HRESULT STDMETHODCALLTYPE addRemoved(wms::IWatcherHandler* handler, INT64* token) override
			{
				return add(1, handler, __uuidof(wms::IRemovedHandler), token);
			}
			HRESULT STDMETHODCALLTYPE addUpdated(wms::IWatcherHandler* handler, INT64* token) override
			{
				return add(2, handler, __uuidof(wms::IUpdatedHandler), token);
			}
			HRESULT STDMETHODCALLTYPE addEnumerationCompleted(wms::IWatcherHandler* handler, INT64* token) override
			{
				return add(3, handler, __uuidof(wms::ICompletedHandler), token);
			}
			HRESULT STDMETHODCALLTYPE removeAdded(INT64 /*token*/) override { return remove(0); }
			HRESULT STDMETHODCALLTYPE removeRemoved(INT64 /*token*/) override { return remove(1); }
			HRESULT STDMETHODCALLTYPE removeUpdated(INT64 /*token*/) override { return remove(2); }
			HRESULT STDMETHODCALLTYPE removeEnumerationCompleted(INT64 /*token*/) override { return remove(3); }

		private:
			// As the API does, asks the handler for the event's own interface, and whether any thread may call it.
			HRESULT add(int event, wms::IWatcherHandler* handler, const GUID& id, INT64* token)
			{
				Handler typed;
				if (const HRESULT result = handler->QueryInterface(id, reinterpret_cast<void**>(typed.GetAddressOf()));
					FAILED(result))
					return result;
				Microsoft::WRL::ComPtr<IAgileObject> agile;
				if (const HRESULT result = typed.As(&agile); FAILED(result))
					return result;
				const std::scoped_lock lock(m_state->mutex);
				m_state->handlers[event] = std::move(typed);
				*token = event + 1;
				return S_OK;
			}
			HRESULT remove(int event)
			{
				const std::scoped_lock lock(m_state->mutex);
				m_state->handlers.erase(event);
				return S_OK;
			}

			Shared m_state;
		};

		class Watchers : public FakeObject<Inspectable<wms::IMidiEndpointDeviceWatcherStatics>>
		{
		public:
			explicit Watchers(Shared state) : m_state(std::move(state)) {}
			HRESULT STDMETHODCALLTYPE create(uint32_t /*filters*/, wms::IMidiEndpointDeviceWatcher** watcher) override
			{
				return give(new Watcher(m_state), watcher);
			}

		private:
			Shared m_state;
		};

		class Connection : public FakeObject<Inspectable<wms::IMidiEndpointConnection>,
							   Inspectable<wms::IMidiEndpointConnectionSource>, wms::IMidiEndpointConnectionRaw>
		{
		public:
			Connection(Shared state, std::wstring endpoint) : m_state(std::move(state)), m_endpoint(std::move(endpoint))
			{
				const std::scoped_lock lock(m_state->mutex);
				m_number = m_state->nextConnection++;
			}

			HRESULT STDMETHODCALLTYPE connectionId(GUID* id) override
			{
				*id = {};
				id->Data1 = m_number;
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE open(boolean* opened) override
			{
				const std::scoped_lock lock(m_state->mutex);
				m_opened = std::any_of(m_state->endpoints.begin(), m_state->endpoints.end(),
					[this](const Endpoint& endpoint) { return endpoint.id == m_endpoint; });
				if (m_opened)
					m_state->connections[m_number] = {m_endpoint, m_callback};
				*opened = m_opened ? 1 : 0;
				return S_OK;
			}
			UINT32 STDMETHODCALLTYPE getSupportedMaxMidiWordsPerTransmission() override { return 1024; }
			BOOL STDMETHODCALLTYPE validateBufferHasOnlyCompleteUmps(UINT32, const UINT32*) override { return TRUE; }
			HRESULT STDMETHODCALLTYPE sendMidiMessagesRaw(
				UINT64 timestamp, UINT32 wordCount, const UINT32* words) override
			{
				const std::vector<uint32_t> message(words, words + wordCount);
				std::wstring to;
				{
					const std::scoped_lock lock(m_state->mutex);
					const auto endpoint = std::find_if(m_state->endpoints.begin(), m_state->endpoints.end(),
						[this](const Endpoint& each) { return each.id == m_endpoint; });
					if (endpoint == m_state->endpoints.end())
						return E_FAIL;
					m_state->sent.push_back({m_endpoint, message});
					to = endpoint->peer.empty() ? m_endpoint : endpoint->peer;
				}
				LARGE_INTEGER now{};
				QueryPerformanceCounter(&now);
				m_state->deliver(to, message, std::max(timestamp, static_cast<uint64_t>(now.QuadPart)));
				return S_OK;
			}
			// Only before the connection opens, as the API has it.
			HRESULT STDMETHODCALLTYPE setMessagesReceivedCallback(wms::IMessagesReceivedCallback* callback) override
			{
				if (m_opened)
					return E_ILLEGAL_METHOD_CALL;
				m_callback = callback;
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE removeMessagesReceivedCallback() override
			{
				const std::scoped_lock lock(m_state->mutex);
				m_state->connections.erase(m_number);
				m_callback = nullptr;
				return S_OK;
			}

		private:
			Shared m_state;
			std::wstring m_endpoint;
			uint32_t m_number = 0;
			bool m_opened = false;
			Callback m_callback = nullptr;
		};

		class Session : public FakeObject<Inspectable<wms::IMidiSession>>
		{
		public:
			explicit Session(Shared state) : m_state(std::move(state)) {}
			HRESULT STDMETHODCALLTYPE createEndpointConnection(
				HSTRING endpoint, wms::IMidiEndpointConnection** connection) override
			{
				return give(new Connection(m_state, textOf(endpoint)), connection);
			}
			HRESULT STDMETHODCALLTYPE disconnectEndpointConnection(GUID id) override
			{
				const std::scoped_lock lock(m_state->mutex);
				m_state->connections.erase(id.Data1);
				return S_OK;
			}

		private:
			Shared m_state;
		};

		class Sessions : public FakeObject<Inspectable<wms::IMidiSessionStatics>>
		{
		public:
			explicit Sessions(Shared state) : m_state(std::move(state)) {}
			HRESULT STDMETHODCALLTYPE create(HSTRING /*name*/, wms::IMidiSession** session) override
			{
				return give(new Session(m_state), session);
			}

		private:
			Shared m_state;
		};

		Shared m_state;
	};
}
