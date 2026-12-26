// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Windows only: the interfaces of the Windows MIDI Services API (Windows.Devices.Midi2, #1871) that the backend wms
// calls. The API is a part of Windows that is loaded at run time, and the Windows SDK that GNUbase builds with doesn't
// have it yet, so its interfaces are declared here, as its interface definitions have them (Preview 15, which locked
// them; MIT license, docs/third-party.md). Methods that the backend doesn't call only keep their place: they have no
// parameters, are called unusedN and are never called.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <hstring.h>
#include <inspectable.h>

#include <cstdint>

namespace gnubase::midi::wms
{
	inline constexpr const wchar_t* g_apiClass = L"Windows.Devices.Midi2.MidiApi";
	inline constexpr const wchar_t* g_sessionClass = L"Windows.Devices.Midi2.MidiSession";
	inline constexpr const wchar_t* g_deviceClass = L"Windows.Devices.Midi2.Enumeration.MidiEndpointDeviceInformation";
	inline constexpr const wchar_t* g_watcherClass = L"Windows.Devices.Midi2.Enumeration.MidiEndpointDeviceWatcher";

	// MidiApiMode: anything but this one leaves MIDI devices to the older APIs, such as WinMM.
	inline constexpr int32_t g_fullServicesMode = 0;

	// MidiEndpointDeviceInformationFilters.
	inline constexpr uint32_t g_nativeUmp = 0x1;      // MIDI 2.0 endpoints
	inline constexpr uint32_t g_nativeMidi1 = 0x2;    // MIDI 1.0 devices, which the service translates
	inline constexpr uint32_t g_diagnostic = 0x10000; // the service's own loopback endpoints
	inline constexpr int32_t g_sortByName = 1;        // MidiEndpointDeviceInformationSortOrder
	inline constexpr uint64_t g_sendImmediately = 0;  // MidiClock.TimestampConstantSendImmediately
	inline constexpr int32_t g_blockReceives = 1;     // MidiFunctionBlockDirection, seen from the device: a bit
	inline constexpr int32_t g_blockSends = 2;        // each, both for a bidirectional block
	inline constexpr int32_t g_not10 = 0;             // MidiFunctionBlockRepresentsMidi10Connection: others do
	inline constexpr int32_t g_midi1Protocol = 1;     // MidiProtocol: the endpoint is configured for MIDI 1.0

	struct __declspec(uuid("8087b303-0519-c0de-31d1-ee0010000000")) IMidiApiStatics : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE ensureServiceAvailable(boolean* available) = 0;
		virtual HRESULT STDMETHODCALLTYPE getCurrentlySelectedApiMode(int32_t* mode) = 0;
	};

	struct __declspec(uuid("8087b303-0519-31d1-31d1-000000000010")) IMessagesReceivedCallback : IUnknown
	{
		virtual HRESULT STDMETHODCALLTYPE messagesReceived(
			GUID session, GUID connection, UINT64 timestamp, UINT32 wordCount, const UINT32* messages) = 0;
	};

	struct __declspec(uuid("8087b303-0519-31d1-31d1-000000000020")) IMidiEndpointConnectionRaw : IUnknown
	{
		virtual UINT32 STDMETHODCALLTYPE getSupportedMaxMidiWordsPerTransmission() = 0;
		virtual BOOL STDMETHODCALLTYPE validateBufferHasOnlyCompleteUmps(UINT32 wordCount, const UINT32* messages) = 0;
		virtual HRESULT STDMETHODCALLTYPE sendMidiMessagesRaw(
			UINT64 timestamp, UINT32 wordCount, const UINT32* completeMessages) = 0;
		// Takes no reference to the callback, which has to be there until it is removed.
		virtual HRESULT STDMETHODCALLTYPE setMessagesReceivedCallback(IMessagesReceivedCallback* callback) = 0;
		virtual HRESULT STDMETHODCALLTYPE removeMessagesReceivedCallback() = 0;
	};

	// The events before the id take a handler and give a token, or take the token.
	struct __declspec(uuid("8087b303-0519-c0de-31d1-cc001000f030")) IMidiEndpointConnectionSource : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE unused1() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused2() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused3() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused4() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused5() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused6() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE connectionId(GUID* id) = 0;
	};

	struct __declspec(uuid("8087b303-0519-c0de-31d1-dd0010006000")) IMidiEndpointConnection : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE unused1() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused2() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE open(boolean* opened) = 0;
	};

	struct __declspec(uuid("8087b303-0519-c0de-31d1-dd0010009000")) IMidiSession : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE unused1() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused2() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused3() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused4() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE createEndpointConnection(
			HSTRING endpointDeviceId, IMidiEndpointConnection** connection) = 0;
		virtual HRESULT STDMETHODCALLTYPE unused5() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE disconnectEndpointConnection(GUID connectionId) = 0;
	};

	struct __declspec(uuid("8087b303-0519-c0de-31d1-ee0010009000")) IMidiSessionStatics : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE create(HSTRING name, IMidiSession** session) = 0;
	};

	struct __declspec(uuid("8087b303-0519-c0de-31d1-dd0010002000")) IMidiGroup : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE index(BYTE* index) = 0;
	};

	struct __declspec(uuid("8087b303-0519-c0de-31d1-dd004000f000")) IMidiFunctionBlock : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE unused1() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused2() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused3() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE name(HSTRING* name) = 0;
		virtual HRESULT STDMETHODCALLTYPE unused4() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE isActive(boolean* active) = 0;
		virtual HRESULT STDMETHODCALLTYPE unused5() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE direction(int32_t* direction) = 0;
		virtual HRESULT STDMETHODCALLTYPE unused6() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused7() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused8() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE representsMidi10Connection(int32_t* represents) = 0;
		virtual HRESULT STDMETHODCALLTYPE unused9() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE firstGroup(IMidiGroup** group) = 0;
		virtual HRESULT STDMETHODCALLTYPE unused10() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE groupCount(BYTE* count) = 0;
	};

	struct __declspec(uuid("8087b303-0519-c0de-31d1-dd0040010000")) IMidiGroupTerminalBlock : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE unused1() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused2() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused3() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused4() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused5() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused6() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused7() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused8() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused9() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused10() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused11() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE asEquivalentFunctionBlock(IMidiFunctionBlock** block) = 0;
	};

	// Windows.Foundation.Collections.IVectorView of objects with the interface T. Its id depends on T and isn't
	// needed: the API's methods return the interface itself.
	template <typename T> struct IVectorView : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE getAt(UINT32 index, T** item) = 0;
		virtual HRESULT STDMETHODCALLTYPE size(UINT32* size) = 0;
	};

	struct __declspec(uuid("8087b303-0519-c0de-31d1-dd0040013000")) IMidiDeclaredStreamConfiguration : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE unused1() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE protocol(int32_t* protocol) = 0;
	};

	struct __declspec(uuid("8087b303-0519-c0de-31d1-dd004000a000")) IMidiEndpointDeviceInformation : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE endpointDeviceId(HSTRING* id) = 0;
		virtual HRESULT STDMETHODCALLTYPE name(HSTRING* name) = 0;
		virtual HRESULT STDMETHODCALLTYPE unused1() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused2() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused3() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused4() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused5() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused6() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused7() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE getDeclaredStreamConfiguration(
			IMidiDeclaredStreamConfiguration** configuration) = 0;
		virtual HRESULT STDMETHODCALLTYPE unused8() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE getDeclaredFunctionBlocks(IVectorView<IMidiFunctionBlock>** blocks) = 0;
		virtual HRESULT STDMETHODCALLTYPE unused9() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE getGroupTerminalBlocks(IVectorView<IMidiGroupTerminalBlock>** blocks) = 0;
	};

	struct __declspec(uuid("8087b303-0519-c0de-31d1-ee004000a000")) IMidiEndpointDeviceInformationStatics : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE unused1() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused2() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused3() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE findAll(
			int32_t sortOrder, uint32_t filters, IVectorView<IMidiEndpointDeviceInformation>** devices) = 0;
	};

	// The watcher's events' arguments: what was removed.
	struct __declspec(uuid("8087b303-0519-c0de-31d1-dd004000c000")) IRemovedEventArgs : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE removedDevice(IMidiEndpointDeviceInformation** device) = 0;
	};

	// Windows.Foundation.TypedEventHandler of the watcher and an event's arguments, with an id for each event.
	struct IWatcherHandler : IUnknown
	{
		virtual HRESULT STDMETHODCALLTYPE invoke(IInspectable* sender, IInspectable* arguments) = 0;
	};
	struct __declspec(uuid("2090c2dd-1b17-5081-a8ec-58b12025b6ab")) IAddedHandler : IWatcherHandler
	{
	};
	struct __declspec(uuid("ee9233ba-4709-5ca2-9d27-4ccf5fd7c174")) IRemovedHandler : IWatcherHandler
	{
	};
	struct __declspec(uuid("881e20fa-5e00-5d6c-b3af-214dd9d8b777")) IUpdatedHandler : IWatcherHandler
	{
	};
	struct __declspec(uuid("5f92f2c9-3af9-57c5-81d9-3af4a977ff70")) ICompletedHandler : IWatcherHandler
	{
	};

	struct __declspec(uuid("8087b303-0519-c0de-31d1-dd004000e000")) IMidiEndpointDeviceWatcher : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE start() = 0;
		virtual HRESULT STDMETHODCALLTYPE stop() = 0;
		virtual HRESULT STDMETHODCALLTYPE unused1() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE unused2() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE addAdded(IWatcherHandler* handler, INT64* token) = 0;
		virtual HRESULT STDMETHODCALLTYPE removeAdded(INT64 token) = 0;
		virtual HRESULT STDMETHODCALLTYPE addRemoved(IWatcherHandler* handler, INT64* token) = 0;
		virtual HRESULT STDMETHODCALLTYPE removeRemoved(INT64 token) = 0;
		virtual HRESULT STDMETHODCALLTYPE addUpdated(IWatcherHandler* handler, INT64* token) = 0;
		virtual HRESULT STDMETHODCALLTYPE removeUpdated(INT64 token) = 0;
		virtual HRESULT STDMETHODCALLTYPE addEnumerationCompleted(IWatcherHandler* handler, INT64* token) = 0;
		virtual HRESULT STDMETHODCALLTYPE removeEnumerationCompleted(INT64 token) = 0;
	};

	struct __declspec(uuid("8087b303-0519-c0de-31d1-ee004000e000")) IMidiEndpointDeviceWatcherStatics : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE unused1() { return E_NOTIMPL; }
		virtual HRESULT STDMETHODCALLTYPE create(uint32_t filters, IMidiEndpointDeviceWatcher** watcher) = 0;
	};
}
