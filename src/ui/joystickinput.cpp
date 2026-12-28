// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/joystickinput.h"

#include "platform/log.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <set>
#include <string>
#include <utility>

namespace gnubase::ui
{
	struct JoystickInput::Device
	{
		SDL_JoystickID instance = 0;
		SDL_Joystick* handle = nullptr;
		std::string id;
		std::string name;
		bool sentTrigger = false;
		Sint16 sentX = 0;
		Sint16 sentY = 0;
		double sentPan = 0.0;
		double sentFront = 0.0;
	};

	namespace
	{
		// SDL's first joystick button is the trigger, and its first two axes are left-right and front-rear.
		constexpr int g_triggerButton = 0;
		constexpr int g_panAxis = 0;
		constexpr int g_frontAxis = 1;

		double shareOf(double raw)
		{
			return std::clamp(raw / 32767.0, -1.0, 1.0);
		}

		bool sameDevices(const std::vector<JoystickDeviceInfo>& a, const std::vector<JoystickDeviceInfo>& b)
		{
			if (a.size() != b.size())
				return false;
			return std::equal(a.begin(), a.end(), b.begin(),
				[](const JoystickDeviceInfo& left, const JoystickDeviceInfo& right)
				{ return left.id == right.id && left.name == right.name; });
		}
	}

	JoystickInput::JoystickInput(DevicesHandler devices, InputHandler input)
		: m_onDevices(std::move(devices)), m_onInput(std::move(input))
	{
		SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
		if (!SDL_InitSubSystem(SDL_INIT_JOYSTICK))
			logging::warning("SDL cannot start its joystick subsystem: {}", SDL_GetError());
		else
			m_started = true;
	}

	JoystickInput::~JoystickInput()
	{
		for (const std::unique_ptr<Device>& device : m_devices)
			if (device->handle != nullptr)
				SDL_CloseJoystick(device->handle);
		m_devices.clear();
		if (m_started)
			SDL_QuitSubSystem(SDL_INIT_JOYSTICK);
	}

	void JoystickInput::poll()
	{
		if (!m_started)
			return;
		int count = 0;
		SDL_JoystickID* listed = SDL_GetJoysticks(&count);
		if (listed == nullptr)
			count = 0;
		std::set<SDL_JoystickID> present;
		for (int index = 0; index < count; ++index)
			present.insert(listed[index]);
		// Joysticks that went away close, releasing what they held.
		for (auto it = m_devices.begin(); it != m_devices.end();)
		{
			const Device& device = **it;
			if (present.count(device.instance) != 0 && SDL_JoystickConnected(device.handle))
			{
				++it;
				continue;
			}
			if (device.sentTrigger)
				m_onInput(device.id, device.sentPan, device.sentFront, false);
			SDL_CloseJoystick(device.handle);
			it = m_devices.erase(it);
		}
		// New joysticks open, with their GUID as their id.
		for (int index = 0; index < count; ++index)
		{
			const SDL_JoystickID instance = listed[index];
			if (std::any_of(m_devices.begin(), m_devices.end(),
					[instance](const std::unique_ptr<Device>& device) { return device->instance == instance; }))
				continue;
			SDL_Joystick* handle = SDL_OpenJoystick(instance);
			if (handle == nullptr)
			{
				logging::debug("SDL cannot open joystick {}: {}", instance, SDL_GetError());
				continue;
			}
			char guid[33] = {};
			SDL_GUIDToString(SDL_GetJoystickGUID(handle), guid, static_cast<int>(sizeof(guid)));
			auto device = std::make_unique<Device>();
			device->instance = instance;
			device->handle = handle;
			const std::string guidText = guid;
			std::string id = guidText;
			for (int suffix = 2; std::any_of(m_devices.begin(), m_devices.end(),
					 [&id](const std::unique_ptr<Device>& each) { return each->id == id; });
				++suffix)
				id = guidText + "#" + std::to_string(suffix);
			device->id = std::move(id);
			const char* name = SDL_GetJoystickName(handle);
			device->name = name != nullptr ? name : "Joystick";
			m_devices.push_back(std::move(device));
		}
		if (listed != nullptr)
			SDL_free(listed);
		std::vector<JoystickDeviceInfo> devices;
		devices.reserve(m_devices.size());
		for (const std::unique_ptr<Device>& device : m_devices)
			devices.push_back({device->id, device->name});
		if (!sameDevices(devices, m_reported))
		{
			m_reported = devices;
			if (m_onDevices)
				m_onDevices(m_reported);
		}
		for (const std::unique_ptr<Device>& devicePtr : m_devices)
		{
			Device& device = *devicePtr;
			const bool trigger = SDL_GetJoystickButton(device.handle, g_triggerButton);
			const Sint16 rawX = SDL_GetJoystickAxis(device.handle, g_panAxis);
			const Sint16 rawY = SDL_GetJoystickAxis(device.handle, g_frontAxis);
			const double pan = shareOf(rawX);
			const double front = shareOf(-static_cast<double>(rawY));
			if (trigger)
			{
				if (!device.sentTrigger || rawX != device.sentX || rawY != device.sentY)
				{
					m_onInput(device.id, pan, front, true);
					device.sentTrigger = true;
					device.sentX = rawX;
					device.sentY = rawY;
					device.sentPan = pan;
					device.sentFront = front;
				}
			}
			else if (device.sentTrigger)
			{
				m_onInput(device.id, device.sentPan, device.sentFront, false);
				device.sentTrigger = false;
			}
		}
	}
}
