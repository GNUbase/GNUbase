// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/audio/device.h"

#include <functional>
#include <memory>
#include <string>

namespace gnubase::audio
{
	// WASAPI, Windows' own audio API. In shared mode (backend "wasapi") Windows mixes GNUbase with other programs and
	// converts the sample rate; in exclusive mode ("wasapi-exclusive") GNUbase has the device to itself, at its own
	// formats and with less latency.
	//
	// A device is an output endpoint, optionally with an input endpoint: "default" is the default output with the
	// default input, an output endpoint's id is that output alone, and "<output id>|<input id>" pairs the two. The
	// output's clock drives processing; the input follows it through an InputFifo, which compensates their drift. Block
	// sizes are free: each period of the output is processed in blocks of at most the block size. The device asks for a
	// reset when one of its endpoints goes away or, for "default", when the default endpoints change.
	//
	// "default" opens with its output alone when its input can't be opened (openWithInput).
	std::unique_ptr<Backend> makeWasapiBackend(bool exclusive);

	// Opens a device that has an input. open opens it with the input, or, without it, with why it is missing
	// (Device::missingInputReason). An optional input, such as the default device's, may fail: the output opens alone
	// then, so that playback works while e.g. another application holds the input (#2935). Throws what open throws.
	std::unique_ptr<Device> openWithInput(
		bool optional, const std::function<std::unique_ptr<Device>(bool input, const std::string& missing)>& open);

	// Why a device's audio thread gave up on its endpoint and asked for a reset.
	enum class WasapiGaveUp
	{
		Hung,      // the endpoint stopped responding
		CallFailed // a WASAPI call failed
	};

	// Whether that was a dropout (Device::overloads): only a hang. A call fails also when Windows invalidates the
	// stream because the endpoint was reconfigured, e.g. its format changed in the sound settings, which is a settings
	// change (#418, #431).
	bool wasapiDropout(WasapiGaveUp why);
}
