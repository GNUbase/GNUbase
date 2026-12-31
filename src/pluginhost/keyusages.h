// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>

namespace gnubase::pluginhost
{
	// A key's USB HID usage by its virtual key code on macOS, which is the key's place, except that an ISO keyboard has
	// the codes of the key under Escape and the one next to the left Shift swapped. 0 for the modifiers, media keys and
	// codes no key has.
	inline uint32_t usageOfMacKeyCode(uint32_t code, bool isoKeyboard)
	{
		if (isoKeyboard && (code == 10 || code == 50))
			code = 60 - code;
		// clang-format off: a row for 16 codes
		static constexpr std::array<uint8_t, 0x80> usages = {
			4, 22, 7, 9, 11, 10, 29, 27, 6, 25, 100, 5, 20, 26, 8, 21, // A S D F H G Z X C V, the ISO key, B Q W E R
			28, 23, 30, 31, 32, 33, 35, 34, 46, 38, 36, 45, 37, 39, 48, 18, // Y T 1 2 3 4 6 5 = 9 7 - 8 0 ] O
			24, 47, 12, 19, 40, 15, 13, 52, 14, 51, 49, 54, 56, 17, 16, 55, // U [ I P Return L J ' K ; \\ , / N M .
			43, 44, 53, 42, 88, 41, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // Tab, Space, `, Backspace, Enter, Escape
			108, 99, 0, 85, 0, 87, 0, 83, 0, 0, 0, 84, 88, 0, 86, 109, // F17, the keypad's . * + Clear / Enter -, F18
			110, 103, 98, 89, 90, 91, 92, 93, 94, 95, 0, 96, 97, 137, 135, 140, // F19, the keypad's = and 0 to 9, JIS
			62, 63, 64, 60, 65, 66, 145, 68, 144, 70, 107, 71, 0, 67, 101, 69, // F5-7 F3 F8 F9, F11, F13 F16 F14, F10, F12
			0, 72, 73, 74, 75, 76, 61, 77, 59, 78, 58, 80, 79, 81, 82, 0 // F15, Help, Home to F1, the arrows
		};
		// clang-format on
		return code < usages.size() ? usages[code] : 0;
	}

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
