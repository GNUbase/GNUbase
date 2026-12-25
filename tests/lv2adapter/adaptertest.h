// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lv2/ui/ui.h>

#include <array>
#include <cstddef>
#include <cstdint>

// The test bundle's editor as the tests see it: they load adaptertest.so themselves and call gnubaseTestEditor().
namespace gnubase::lv2test
{
	inline constexpr size_t g_ports = 14; // of the effect

	struct Editor
	{
		LV2UI_Write_Function write = nullptr;
		LV2UI_Controller controller = nullptr;
		const LV2UI_Touch* touch = nullptr;
		uintptr_t parent = 0;
		uint32_t gainPort = 0;
		uint32_t unknownPort = 0;
		std::array<float, g_ports> values{}; // the last value the host said, by port
		int idles = 0;
		int width = 0; // set by the host
		int height = 0;
		bool closing = false; // set by the test: the user closes the editor
	};
}
