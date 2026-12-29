// SPDX-License-Identifier: GPL-3.0-or-later
// The joystick input that reads SDL's joysticks for the surround panner (#194, docs/features/joystick.md): front axis
// direction, trigger press and release, a joystick pulled out while the trigger is held, and two equal joysticks' ids,
// through SDL's virtual joysticks.
#include "ui/joystickinput.h"

#include <SDL3/SDL.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using Catch::Approx;
using gnubase::ui::JoystickDeviceInfo;
using gnubase::ui::JoystickInput;

namespace
{
	struct Input
	{
		std::string device;
		double pan = 0.0;
		double front = 0.0;
		bool trigger = false;
	};

	struct Received
	{
		std::vector<JoystickDeviceInfo> devices;
		std::vector<Input> inputs;
		size_t deviceReports = 0;
	};

	// A virtual joystick with two axes and one trigger button, reported by SDL like a connected device.
	struct VirtualStick
	{
		VirtualStick(const char* name, Uint16 vendor = 0x1234, Uint16 product = 0x5678)
		{
			SDL_VirtualJoystickDesc desc;
			SDL_INIT_INTERFACE(&desc);
			desc.type = SDL_JOYSTICK_TYPE_FLIGHT_STICK;
			desc.vendor_id = vendor;
			desc.product_id = product;
			desc.naxes = 2;
			desc.nbuttons = 1;
			desc.name = name;
			m_instance = SDL_AttachVirtualJoystick(&desc);
			REQUIRE(m_instance != 0);
			m_handle = SDL_OpenJoystick(m_instance);
			REQUIRE(m_handle != nullptr);
		}

		~VirtualStick()
		{
			if (m_handle != nullptr)
				SDL_CloseJoystick(m_handle);
			if (m_instance != 0)
				SDL_DetachVirtualJoystick(m_instance);
		}

		void axis(int which, Sint16 value)
		{
			REQUIRE(SDL_SetJoystickVirtualAxis(m_handle, which, value));
			SDL_UpdateJoysticks();
		}

		void button(int which, bool down)
		{
			REQUIRE(SDL_SetJoystickVirtualButton(m_handle, which, down));
			SDL_UpdateJoysticks();
		}

		void detach()
		{
			REQUIRE(SDL_DetachVirtualJoystick(m_instance));
			m_instance = 0;
		}

		std::string guid() const
		{
			char text[33] = {};
			SDL_GUIDToString(SDL_GetJoystickGUID(m_handle), text, static_cast<int>(sizeof(text)));
			return text;
		}

		SDL_JoystickID m_instance = 0;
		SDL_Joystick* m_handle = nullptr;
	};
}

TEST_CASE("JoystickInput reads the front axis and the trigger press and release", "[unit]")
{
	Received received;
	JoystickInput input(
		[&](const std::vector<JoystickDeviceInfo>& devices)
		{
			received.devices = devices;
			++received.deviceReports;
		},
		[&](const std::string& device, double pan, double front, bool trigger)
		{ received.inputs.push_back({device, pan, front, trigger}); });
	VirtualStick stick("Flight Stick");
	input.poll();
	REQUIRE(received.devices.size() == 1);
	CHECK(received.devices[0].name == "Flight Stick");
	const std::string id = received.devices[0].id;
	CHECK(received.inputs.empty());

	// Moving the axes without the trigger held sends nothing.
	stick.axis(0, 32767);
	stick.axis(1, -32767);
	input.poll();
	CHECK(received.inputs.empty());

	// Axis 1 negative is front: the joystick's axes move front-rear, not up-down.
	stick.button(0, true);
	input.poll();
	REQUIRE(received.inputs.size() == 1);
	CHECK(received.inputs.back().device == id);
	CHECK(received.inputs.back().trigger == true);
	CHECK(received.inputs.back().pan == Approx(1.0));
	CHECK(received.inputs.back().front == Approx(1.0));

	// The same state sends nothing more; moving while held sends the new position.
	input.poll();
	CHECK(received.inputs.size() == 1);
	stick.axis(0, -32767);
	stick.axis(1, 32767);
	input.poll();
	REQUIRE(received.inputs.size() == 2);
	CHECK(received.inputs.back().device == id);
	CHECK(received.inputs.back().trigger == true);
	CHECK(received.inputs.back().pan == Approx(-1.0));
	CHECK(received.inputs.back().front == Approx(-1.0));

	// Releasing the trigger ends the gesture once, with the last position.
	stick.button(0, false);
	input.poll();
	REQUIRE(received.inputs.size() == 3);
	CHECK(received.inputs.back().device == id);
	CHECK(received.inputs.back().trigger == false);
	CHECK(received.inputs.back().pan == Approx(-1.0));
	CHECK(received.inputs.back().front == Approx(-1.0));
	input.poll();
	CHECK(received.inputs.size() == 3);
}

TEST_CASE("JoystickInput releases the trigger of a joystick pulled out while held", "[unit]")
{
	Received received;
	JoystickInput input(
		[&](const std::vector<JoystickDeviceInfo>& devices)
		{
			received.devices = devices;
			++received.deviceReports;
		},
		[&](const std::string& device, double pan, double front, bool trigger)
		{ received.inputs.push_back({device, pan, front, trigger}); });
	VirtualStick stick("Flight Stick");
	input.poll();
	REQUIRE(received.devices.size() == 1);
	const std::string id = received.devices[0].id;
	stick.axis(0, 16384);
	stick.button(0, true);
	input.poll();
	REQUIRE(received.inputs.size() == 1);
	CHECK(received.inputs.back().device == id);
	CHECK(received.inputs.back().trigger == true);

	stick.detach();
	input.poll();
	REQUIRE(received.inputs.size() == 2);
	CHECK(received.inputs.back().device == id);
	CHECK(received.inputs.back().trigger == false);
	CHECK(received.inputs.back().pan == Approx(16384 / 32767.0));
	CHECK(received.devices.empty());
	CHECK(received.deviceReports == 2);
}

TEST_CASE("JoystickInput gives two equal joysticks different ids", "[unit]")
{
	Received received;
	JoystickInput input(
		[&](const std::vector<JoystickDeviceInfo>& devices)
		{
			received.devices = devices;
			++received.deviceReports;
		},
		[&](const std::string&, double, double, bool) {});
	VirtualStick first("Twin Stick");
	VirtualStick second("Twin Stick");
	input.poll();
	REQUIRE(received.devices.size() == 2);
	std::vector<std::string> ids;
	for (const JoystickDeviceInfo& device : received.devices)
	{
		CHECK(device.name == "Twin Stick");
		ids.push_back(device.id);
	}
	std::sort(ids.begin(), ids.end());
	const std::string base = first.guid();
	CHECK(base == second.guid());
	std::vector<std::string> expected = {base, base + "#2"};
	std::sort(expected.begin(), expected.end());
	CHECK(ids == expected);

	// The ids and order stay put while both remain connected.
	input.poll();
	CHECK(received.deviceReports == 1);
}
