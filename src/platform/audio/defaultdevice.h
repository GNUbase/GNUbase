// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>

// Following the system's default device: a device opened as "the default device" asks for a reset when the default
// changes, so that the engine opens the new one (#359). The HAL calls are behind a seam, so that tests can fake them.
namespace gnubase::audio
{
	enum class DefaultDirection : uint8_t
	{
		Output,
		Input,
	};

	// What following the default device needs of the system's audio HAL (macOS: the CoreAudio system object).
	class DefaultDeviceHal
	{
	public:
		// Called on a thread of the HAL's own: it may only post (no locks, no allocation, no system calls that block).
		using Listener = void (*)(void* context) noexcept;
		// What a listener posts with, under the same rules.
		using Post = void (*)(void* context) noexcept;

		DefaultDeviceHal() = default;
		virtual ~DefaultDeviceHal() = default;
		DefaultDeviceHal(const DefaultDeviceHal&) = delete;
		DefaultDeviceHal& operator=(const DefaultDeviceHal&) = delete;

		// The default device's object id, or 0 if there is none.
		virtual uint32_t defaultDevice(DefaultDirection direction) = 0;

		// Calls listener(context) whenever the default device of the direction changes, for the rest of the
		// process: a notification may still be on its way after a listener is removed, so none is. False if it can't.
		virtual bool listen(DefaultDirection direction, Listener listener, void* context) = 0;
	};

	// Tells devices that follow the default device when it is no longer the one they opened. The CoreAudio backend
	// makes one for the whole process when it first opens a device with an empty id, listening for good, like the
	// WASAPI backend's notifications. A device opened with an empty id is the default output device, or the default
	// input device where there is no default output, so both are listened to.
	//
	// The listener only posts: post(context) is called on the HAL's thread and keeps to the same rules, e.g. by merging
	// data into a dispatch source. What it posts calls deliver later, on a thread that may lock; deliver reads the
	// defaults and calls the subscribers whose device they no longer are.
	class DefaultDevices
	{
	public:
		// Listens to the HAL's default output and input devices. What post's context points to must outlive the
		// listening, i.e. the process.
		DefaultDevices(DefaultDeviceHal& hal, DefaultDeviceHal::Post post, void* context);
		~DefaultDevices() = default;
		DefaultDevices(const DefaultDevices&) = delete;
		DefaultDevices& operator=(const DefaultDevices&) = delete;

		// What a device opened with an empty id is now: the default output device, else the default input device;
		// 0 if there is neither.
		uint32_t current();

		// Calls changed once, in deliver, when the default is no longer the device opened; never after
		// unsubscribe(key) returns. Posts once, so that a default that changed while the device was being opened is
		// noticed too.
		void subscribe(const void* key, uint32_t opened, std::function<void()> changed);

		// No more calls for key after this returns.
		void unsubscribe(const void* key);

		// On the thread that post wakes, never on the HAL's. What a subscriber's changed sets off may unsubscribe it,
		// on this thread too, e.g. by destroying its device.
		void deliver();

	private:
		struct Subscriber
		{
			uint32_t opened;
			std::function<void()> changed;
			bool told = false;
		};

		static void notified(void* context) noexcept;

		DefaultDeviceHal& m_hal;
		DefaultDeviceHal::Post m_post;
		void* m_postContext;
		std::recursive_mutex m_mutex; // guards m_subscribers; recursive for changed calls that unsubscribe
		std::map<const void*, Subscriber> m_subscribers;
	};
}
