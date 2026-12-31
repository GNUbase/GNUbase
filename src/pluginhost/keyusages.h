// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>

namespace gnubase::pluginhost
{
	// A key's USB HID usage (plugin::KeyEvent::scancode) by its code in scan code set 1 without a prefix, which is
	// also evdev's code for it, except for 0x45: Pause here, Num Lock there. 0 for the modifiers and for codes no key
	// has.
	inline uint32_t usageOfScanCode(uint32_t code)
	{
		// clang-format off: a row for 16 codes
		static constexpr std::array<uint8_t, 0x77> usages = {
			0, 41, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 45, 46, 42, 43, // Escape, 1 to 0, -, =, Backspace, Tab
			20, 26, 8, 21, 23, 28, 24, 12, 18, 19, 47, 48, 40, 0, 4, 22, // Q to P, [, ], Enter, A, S
			7, 9, 10, 11, 13, 14, 15, 51, 52, 53, 0, 49, 29, 27, 6, 25, // D to L, ;, ', `, \, Z to V
			5, 17, 16, 54, 55, 56, 0, 85, 0, 44, 57, 58, 59, 60, 61, 62, // B to /, keypad *, Space, Caps, F1 to F5
			63, 64, 65, 66, 67, 72, 71, 95, 96, 97, 86, 92, 93, 94, 87, 89, // F6 to F10, Pause, the keypad's 7 to 1
			90, 91, 98, 99, 70, 0, 100, 68, 69, 0, 0, 0, 0, 0, 0, 0, // its 2, 3, 0 and ., Print Screen, F11, F12
			0, 0, 0, 0, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 0, // F13 to F23
			0, 0, 0, 0, 0, 0, 115 // F24
		};
		// clang-format on
		return code < usages.size() ? usages[code] : 0;
	}
}
