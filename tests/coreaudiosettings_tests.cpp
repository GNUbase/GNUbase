// SPDX-License-Identifier: GPL-3.0-or-later
// A CoreAudio device's clock sources and configuration application (#358), against a fake of the HAL's property calls
// for a device that has them. The contract suite in device_tests.cpp opens real devices with each clock source.
#include "platform/audio/coreaudiosettings.h"
#include "platform/audio/device.h"

#include <CoreFoundation/CoreFoundation.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <map>
#include <string>
#include <vector>

using namespace gnubase::audio;
using Catch::Matchers::ContainsSubstring;

namespace
{
	constexpr AudioObjectID g_device = 42;

	struct FakeHal
	{
		std::vector<UInt32> sources;
		std::map<UInt32, std::string> names;
		UInt32 current = 0;
		int readsUntilChange = 0; // the current source changes only after this many reads
		UInt32 wanted = 0;
		int sets = 0;
		OSStatus setStatus = noErr;
		std::string application; // empty: the device doesn't have the property
		std::vector<std::string> opened;
		bool installed = true;
	};
	FakeHal g_hal; // the property calls take no context

	CFStringRef makeString(const std::string& text)
	{
		return CFStringCreateWithCString(nullptr, text.c_str(), kCFStringEncodingUTF8);
	}

	OSStatus dataSize(AudioObjectID device, const AudioObjectPropertyAddress* where, UInt32 /*qualifierSize*/,
		const void* /*qualifier*/, UInt32* size)
	{
		if (device != g_device || where->mSelector != kAudioDevicePropertyClockSources || g_hal.sources.empty())
			return kAudioHardwareUnknownPropertyError;
		*size = static_cast<UInt32>(g_hal.sources.size() * sizeof(UInt32));
		return noErr;
	}

	OSStatus getData(AudioObjectID device, const AudioObjectPropertyAddress* where, UInt32 /*qualifierSize*/,
		const void* /*qualifier*/, UInt32* size, void* data)
	{
		if (device != g_device || where->mScope != kAudioObjectPropertyScopeGlobal)
			return kAudioHardwareBadObjectError;
		switch (where->mSelector)
		{
		case kAudioDevicePropertyClockSources:
			*size = std::min(*size, static_cast<UInt32>(g_hal.sources.size() * sizeof(UInt32)));
			std::copy_n(g_hal.sources.begin(), *size / sizeof(UInt32), static_cast<UInt32*>(data));
			return noErr;
		case kAudioDevicePropertyClockSource:
			if (g_hal.sources.empty())
				return kAudioHardwareUnknownPropertyError;
			if (g_hal.wanted != 0 && g_hal.readsUntilChange-- <= 0)
				g_hal.current = g_hal.wanted;
			*static_cast<UInt32*>(data) = g_hal.current;
			return noErr;
		case kAudioDevicePropertyClockSourceNameForIDCFString:
		{
			const auto* translation = static_cast<const AudioValueTranslation*>(data);
			const auto name = g_hal.names.find(*static_cast<const UInt32*>(translation->mInputData));
			if (name == g_hal.names.end())
				return kAudioHardwareIllegalOperationError;
			*static_cast<CFStringRef*>(translation->mOutputData) = makeString(name->second);
			return noErr;
		}
		case kAudioDevicePropertyConfigurationApplication:
			if (g_hal.application.empty())
				return kAudioHardwareUnknownPropertyError;
			*static_cast<CFStringRef*>(data) = makeString(g_hal.application);
			return noErr;
		default:
			return kAudioHardwareUnknownPropertyError;
		}
	}

	OSStatus setData(AudioObjectID device, const AudioObjectPropertyAddress* where, UInt32 /*qualifierSize*/,
		const void* /*qualifier*/, UInt32 size, const void* data)
	{
		if (device != g_device || where->mSelector != kAudioDevicePropertyClockSource || size != sizeof(UInt32))
			return kAudioHardwareUnknownPropertyError;
		++g_hal.sets;
		if (g_hal.setStatus == noErr)
			g_hal.wanted = *static_cast<const UInt32*>(data);
		return g_hal.setStatus;
	}

	CoreAudioCalls fakeCalls()
	{
		return {&dataSize, &getData, &setData, [](const std::string& bundleId)
			{
				g_hal.opened.push_back(bundleId);
				return g_hal.installed;
			}};
	}
}

TEST_CASE("a CoreAudio device's clock sources are listed by name with the current one", "[unit]")
{
	g_hal = {};
	CHECK(clockSources(g_device, fakeCalls()).names.empty());
	CHECK(clockSources(g_device, fakeCalls()).current == -1);

	g_hal.sources = {10, 20, 30};
	g_hal.names = {{10, "Internal"}, {30, "W\xC3\xB6rd clock"}};
	g_hal.current = 30;
	const ClockSources sources = clockSources(g_device, fakeCalls());
	CHECK(sources.ids == std::vector<UInt32>{10, 20, 30});
	CHECK(sources.names == std::vector<std::string>{"Internal", "Clock source 2", "W\xC3\xB6rd clock"});
	CHECK(sources.current == 2);

	g_hal.current = 99; // none of them
	CHECK(clockSources(g_device, fakeCalls()).current == -1);
}

TEST_CASE("selecting a CoreAudio clock source waits until the device has it", "[unit]")
{
	g_hal = {};
	g_hal.sources = {10, 20};
	g_hal.names = {{10, "Internal"}, {20, "ADAT"}};
	g_hal.current = 10;
	selectClockSource(g_device, "Internal", fakeCalls()); // it is already
	CHECK(g_hal.sets == 0);
	g_hal.readsUntilChange = 3;
	selectClockSource(g_device, "ADAT", fakeCalls());
	CHECK(g_hal.sets == 1);
	CHECK(g_hal.current == 20);

	CHECK_THROWS_WITH(selectClockSource(g_device, "S/PDIF", fakeCalls()), ContainsSubstring("no clock source S/PDIF"));
	g_hal.setStatus = kAudioHardwareIllegalOperationError;
	CHECK_THROWS_WITH(selectClockSource(g_device, "Internal", fakeCalls()), ContainsSubstring("setting"));
	g_hal.setStatus = noErr;
	g_hal.readsUntilChange = 1'000'000;
	CHECK_THROWS_WITH(selectClockSource(g_device, "Internal", fakeCalls(), std::chrono::milliseconds(0)),
		ContainsSubstring("didn't change"));
}

TEST_CASE("a CoreAudio device's configuration application opens by its bundle identifier", "[unit]")
{
	g_hal = {};
	CHECK(configurationApplication(g_device, fakeCalls()).empty());
	CHECK_THROWS_AS(openConfigurationApplication(g_device, fakeCalls()), DeviceError);

	// What the HAL names for a device whose driver has no application of its own.
	g_hal.application = "com.apple.audio.AudioMIDISetup";
	CHECK(configurationApplication(g_device, fakeCalls()).empty());
	CHECK_THROWS_AS(openConfigurationApplication(g_device, fakeCalls()), DeviceError);
	CHECK(g_hal.opened.empty());

	g_hal.application = "org.example.interface";
	CHECK(configurationApplication(g_device, fakeCalls()) == "org.example.interface");
	openConfigurationApplication(g_device, fakeCalls());
	CHECK(g_hal.opened == std::vector<std::string>{"org.example.interface"});
	g_hal.installed = false;
	CHECK_THROWS_WITH(openConfigurationApplication(g_device, fakeCalls()), ContainsSubstring("org.example.interface"));

	// Launch Services itself, with an application that nobody has.
	CoreAudioCalls system = fakeCalls();
	system.openApplication = nullptr;
	CHECK_THROWS_WITH(openConfigurationApplication(g_device, system), ContainsSubstring("can't be opened"));
}
