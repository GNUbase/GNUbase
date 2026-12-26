// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/midi/port.h"

#include <functional>
#include <memory>

struct _GUID;

namespace gnubase::midi
{
	// Gives the activation factory of a runtime class, with the interface id asks for, as RoGetActivationFactory
	// does, and returns its HRESULT.
	using WmsFactories = std::function<long(const wchar_t* runtimeClass, const _GUID& id, void** factory)>;

	struct WmsOptions
	{
		WmsFactories factories;       // Windows' own if empty; a test's stand-in for the API
		bool diagnosticPorts = false; // only the service's diagnostic loopback endpoints, for tests with the service
	};

	// Windows MIDI Services (backend "wms", #1871, docs/features/windows-midi-services.md): Universal MIDI Packets
	// with MIDI 2.0 resolution, stamped by the service. A port is a group of an endpoint that a function block (or a
	// group terminal block, where the device declares none) uses in the port's direction; its id is the endpoint's
	// device id and the group. Replaces the backend winmm where the user chose it and Windows has the API: ports()
	// throws where it is missing, or set to the older APIs.
	std::unique_ptr<Backend> makeWmsBackend(WmsOptions options = {});
}
