// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/audio/coreaudiosettings.h"

#include "platform/audio/device.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreServices/CoreServices.h>

#include <algorithm>
#include <cstddef>
#include <thread>
#include <utility>

namespace gnubase::audio
{
	namespace
	{
		AudioObjectPropertyAddress globalAddress(AudioObjectPropertySelector selector)
		{
			return {selector, kAudioObjectPropertyScopeGlobal, 0}; // the main element, so named from macOS 12 on
		}

		// The string as UTF-8, released.
		std::string take(CFStringRef string)
		{
			if (string == nullptr)
				return {};
			const CFIndex capacity =
				CFStringGetMaximumSizeForEncoding(CFStringGetLength(string), kCFStringEncodingUTF8) + 1;
			std::string result(static_cast<size_t>(capacity), '\0');
			if (!CFStringGetCString(string, result.data(), capacity, kCFStringEncodingUTF8))
				result.clear();
			CFRelease(string);
			result.resize(std::char_traits<char>::length(result.c_str()));
			return result;
		}

		std::string clockSourceName(AudioObjectID device, UInt32 id, const CoreAudioCalls& calls)
		{
			CFStringRef name = nullptr;
			AudioValueTranslation translation{&id, sizeof(id), static_cast<void*>(&name), sizeof(name)};
			UInt32 size = sizeof(translation);
			const AudioObjectPropertyAddress where = globalAddress(kAudioDevicePropertyClockSourceNameForIDCFString);
			if (calls.getData(device, &where, 0, nullptr, &size, &translation) != noErr)
				return {};
			return take(name);
		}

		int currentClockSource(AudioObjectID device, const std::vector<UInt32>& ids, const CoreAudioCalls& calls)
		{
			UInt32 id = 0;
			UInt32 size = sizeof(id);
			const AudioObjectPropertyAddress where = globalAddress(kAudioDevicePropertyClockSource);
			if (calls.getData(device, &where, 0, nullptr, &size, &id) != noErr || size != sizeof(id))
				return -1;
			const auto found = std::find(ids.begin(), ids.end(), id);
			return found == ids.end() ? -1 : static_cast<int>(found - ids.begin());
		}

		bool openWithLaunchServices(const std::string& bundleId)
		{
			CFStringRef id = CFStringCreateWithCString(nullptr, bundleId.c_str(), kCFStringEncodingUTF8);
			if (id == nullptr)
				return false;
			CFArrayRef urls = LSCopyApplicationURLsForBundleIdentifier(id, nullptr);
			CFRelease(id);
			if (urls == nullptr)
				return false;
			const bool opened = CFArrayGetCount(urls) > 0 &&
				LSOpenCFURLRef(static_cast<CFURLRef>(CFArrayGetValueAtIndex(urls, 0)), nullptr) == noErr;
			CFRelease(urls);
			return opened;
		}
	}

	ClockSources clockSources(AudioObjectID device, const CoreAudioCalls& calls)
	{
		ClockSources sources;
		const AudioObjectPropertyAddress where = globalAddress(kAudioDevicePropertyClockSources);
		UInt32 size = 0;
		if (calls.dataSize(device, &where, 0, nullptr, &size) != noErr)
			return sources;
		sources.ids.resize(size / sizeof(UInt32));
		size = static_cast<UInt32>(sources.ids.size() * sizeof(UInt32));
		if (size == 0 || calls.getData(device, &where, 0, nullptr, &size, sources.ids.data()) != noErr)
			size = 0;
		sources.ids.resize(size / sizeof(UInt32));
		for (const UInt32 id : sources.ids)
		{
			std::string name = clockSourceName(device, id, calls);
			if (name.empty())
				name = "Clock source " + std::to_string(sources.names.size() + 1);
			sources.names.push_back(std::move(name));
		}
		sources.current = currentClockSource(device, sources.ids, calls);
		return sources;
	}

	void selectClockSource(
		AudioObjectID device, const std::string& name, const CoreAudioCalls& calls, std::chrono::milliseconds timeout)
	{
		const ClockSources sources = clockSources(device, calls);
		const auto found = std::find(sources.names.begin(), sources.names.end(), name);
		if (found == sources.names.end())
			throw DeviceError("CoreAudio: the device has no clock source " + name);
		const auto index = static_cast<int>(found - sources.names.begin());
		if (index == sources.current)
			return;
		const UInt32 id = sources.ids[static_cast<size_t>(index)];
		const AudioObjectPropertyAddress where = globalAddress(kAudioDevicePropertyClockSource);
		if (const OSStatus status = calls.setData(device, &where, 0, nullptr, sizeof(id), &id); status != noErr)
			throw DeviceError(
				"CoreAudio: setting the clock source " + name + " failed (" + std::to_string(status) + ")");
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (currentClockSource(device, sources.ids, calls) != index)
		{
			if (std::chrono::steady_clock::now() > deadline)
				throw DeviceError("CoreAudio: the device didn't change to the clock source " + name);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}

	std::string configurationApplication(AudioObjectID device, const CoreAudioCalls& calls)
	{
		CFStringRef id = nullptr;
		UInt32 size = sizeof(id);
		const AudioObjectPropertyAddress where = globalAddress(kAudioDevicePropertyConfigurationApplication);
		if (calls.getData(device, &where, 0, nullptr, &size, static_cast<void*>(&id)) != noErr)
			return {};
		std::string bundleId = take(id);
		return bundleId == "com.apple.audio.AudioMIDISetup" ? std::string() : bundleId;
	}

	void openConfigurationApplication(AudioObjectID device, const CoreAudioCalls& calls)
	{
		const std::string bundleId = configurationApplication(device, calls);
		if (bundleId.empty())
			throw DeviceError("CoreAudio: the device has no configuration application");
		if (!(calls.openApplication != nullptr ? calls.openApplication : &openWithLaunchServices)(bundleId))
			throw DeviceError(
				"CoreAudio: the device's configuration application " + bundleId + " can't be opened; is it installed?");
	}
}
