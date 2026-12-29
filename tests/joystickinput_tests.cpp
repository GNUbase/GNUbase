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

	// Keeps only the devices whose id is one of the test's virtual joysticks, by the GUIDs of the SDL instance ids they
	// were attached with, so that other joysticks SDL finds on the machine don't count, and counts the reports that
	// changed them.
	void recordDevices(
		Received& received, const std::vector<std::string>& guids, const std::vector<JoystickDeviceInfo>& reported)
	{
		std::vector<JoystickDeviceInfo> own;
		for (const JoystickDeviceInfo& device : reported)
			for (const std::string& guid : guids)
				if (device.id == guid || device.id.rfind(guid + "#", 0) == 0)
				{
					own.push_back(device);
					break;
				}
		if (own.size() == received.devices.size() &&
			std::equal(own.begin(), own.end(), received.devices.begin(),
				[](const JoystickDeviceInfo& a, const JoystickDeviceInfo& b)
				{ return a.id == b.id && a.name == b.name; }))
			return;
		received.devices = std::move(own);
		++received.deviceReports;
	}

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
			instance = SDL_AttachVirtualJoystick(&desc);
			REQUIRE(instance != 0);
			handle = SDL_OpenJoystick(instance);
			REQUIRE(handle != nullptr);
		}

		~VirtualStick()
		{
			if (handle != nullptr)
				SDL_CloseJoystick(handle);
			if (instance != 0)
				SDL_DetachVirtualJoystick(instance);
		}

		void axis(int which, Sint16 value) const
		{
			REQUIRE(SDL_SetJoystickVirtualAxis(handle, which, value));
			SDL_UpdateJoysticks();
		}

		void button(int which, bool down) const
		{
			REQUIRE(SDL_SetJoystickVirtualButton(handle, which, down));
			SDL_UpdateJoysticks();
		}

		void detach()
		{
			REQUIRE(SDL_DetachVirtualJoystick(instance));
			instance = 0;
		}

		std::string guid() const
		{
			char text[33] = {};
			SDL_GUIDToString(SDL_GetJoystickGUIDForID(instance), text, static_cast<int>(sizeof(text)));
			return text;
		}

		SDL_JoystickID instance = 0;
		SDL_Joystick* handle = nullptr;
	};
}

TEST_CASE("JoystickInput reads the front axis and the trigger press and release", "[unit]")
{
	Received received;
	std::vector<std::string> guids;
	JoystickInput input([&](const std::vector<JoystickDeviceInfo>& devices)
		{ recordDevices(received, guids, devices); },
		[&](const std::string& device, double pan, double front, bool trigger)
		{ received.inputs.push_back({device, pan, front, trigger}); });
	const VirtualStick stick("Flight Stick");
	guids.push_back(stick.guid());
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
	std::vector<std::string> guids;
	JoystickInput input([&](const std::vector<JoystickDeviceInfo>& devices)
		{ recordDevices(received, guids, devices); },
		[&](const std::string& device, double pan, double front, bool trigger)
		{ received.inputs.push_back({device, pan, front, trigger}); });
	VirtualStick stick("Flight Stick");
	guids.push_back(stick.guid());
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
	std::vector<std::string> guids;
	JoystickInput input([&](const std::vector<JoystickDeviceInfo>& devices)
		{ recordDevices(received, guids, devices); }, [&](const std::string&, double, double, bool) {});
	const VirtualStick first("Twin Stick");
	const VirtualStick second("Twin Stick");
	guids.push_back(first.guid());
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
