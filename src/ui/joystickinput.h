// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

// The joysticks connected to the computer (#194, docs/features/joystick.md, reference manual pp. 831, 1087): SDL
// tells of their connection and movement, and the app reports them to the engine and hands their trigger and axes to
// joystick.input.
namespace gnubase::ui
{
	struct JoystickDeviceInfo
	{
		std::string id; // the device's GUID, stable while it stays connected and across restarts
		std::string name;
	};

	// Polls SDL's joysticks on the UI thread. Reports the connected ones when the list changes, and each joystick's
	// trigger and position when they change: pan (-1 to 1) and front (-1 to 1), with trigger held or released. The
	// trigger is the joystick's first button (button 0), the axes its first two (X and Y). Starts SDL's joystick
	// subsystem for its lifetime; without one, polling does nothing.
	class JoystickInput
	{
	public:
		using DevicesHandler = std::function<void(const std::vector<JoystickDeviceInfo>& devices)>;
		using InputHandler = std::function<void(const std::string& device, double pan, double front, bool trigger)>;

		JoystickInput(DevicesHandler devices, InputHandler input);
		~JoystickInput();
		JoystickInput(const JoystickInput&) = delete;
		JoystickInput& operator=(const JoystickInput&) = delete;
		JoystickInput(JoystickInput&&) = delete;
		JoystickInput& operator=(JoystickInput&&) = delete;

		// Opens and closes joysticks as they connect and go, reports them and sends changed trigger and axis states.
		// Call on the UI thread, in the shell's steps.
		void poll();

	private:
		struct Device;

		std::vector<std::unique_ptr<Device>> m_devices;
		std::vector<JoystickDeviceInfo> m_reported;
		DevicesHandler m_onDevices;
		InputHandler m_onInput;
		bool m_started = false;
	};
}
