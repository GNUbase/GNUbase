// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <CoreAudio/CoreAudio.h>

#include <chrono>
#include <string>
#include <vector>

// The settings of a CoreAudio device besides its format (#358): its clock sources and the application that configures
// it. The calls to the HAL and to Launch Services are behind a seam, so that tests can fake a device that has them.
namespace gnubase::audio
{
	// The system's functions: the HAL's property calls as CoreAudio declares them, and opening an application by its
	// bundle identifier, false if it isn't installed or can't be opened.
	struct CoreAudioCalls
	{
		decltype(&AudioObjectGetPropertyDataSize) dataSize = &AudioObjectGetPropertyDataSize;
		decltype(&AudioObjectGetPropertyData) getData = &AudioObjectGetPropertyData;
		decltype(&AudioObjectSetPropertyData) setData = &AudioObjectSetPropertyData;
		bool (*openApplication)(const std::string& bundleId) = nullptr; // null: Launch Services
	};

	struct ClockSources
	{
		std::vector<UInt32> ids;
		std::vector<std::string> names; // of the ids; "Clock source <n>" for one the driver has no name for
		int current = -1;               // an index into both; -1 if there are none or the driver names none of them
	};

	ClockSources clockSources(AudioObjectID device, const CoreAudioCalls& calls = {});

	// Makes the clock source with that name the device's and waits until it is, as the HAL may change it later. It
	// stays set when the device closes, like a choice made in Audio MIDI Setup. Throws DeviceError for a name the
	// device doesn't have, or if it doesn't change within the timeout.
	void selectClockSource(AudioObjectID device, const std::string& name, const CoreAudioCalls& calls = {},
		std::chrono::milliseconds timeout = std::chrono::seconds(3));

	// The bundle identifier of the application that configures the device. Empty for Audio MIDI Setup, which the HAL
	// names for every device whose driver has no application of its own.
	std::string configurationApplication(AudioObjectID device, const CoreAudioCalls& calls = {});

	// Opens that application. Throws DeviceError if the device has none or it can't be opened, e.g. as it isn't
	// installed.
	void openConfigurationApplication(AudioObjectID device, const CoreAudioCalls& calls = {});
}
