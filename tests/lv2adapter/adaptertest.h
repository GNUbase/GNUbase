// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lv2/ui/ui.h>
#include <lv2/urid/urid.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

// The test bundle's editor and hooks as the tests see them: they load adaptertest.so themselves and call
// gnubaseTestEditor() and gnubaseTestHooks().
namespace gnubase::lv2test
{
	inline constexpr size_t g_ports = 16; // of the effect

	// How the synth's calls behave, set by the tests, and what they saw.
	struct Hooks
	{
		std::atomic<int> pause{0};            // ms that work(), activate() and deactivate() take
		std::atomic<bool> working{false};     // work() runs
		std::atomic<bool> overlapped{false};  // two of these calls came at the same time for one instance
		std::atomic<bool> holdRestore{false}; // restore() waits until this is false
		std::atomic<bool> restoring{false};   // it does
		std::atomic<int> workRuns{0};         // how often the properties plugin's work() ran

		// One event of the atom sequence the properties plugin's input port held in its last run(), in order.
		struct AtomEvent
		{
			int64_t frame = 0;
			uint32_t kind = 0; // 1 MIDI, 2 patch:Set, 3 patch:Get, 4 position, else 0
			uint32_t key = 0;  // a patch: event's property
		};
		static constexpr size_t g_maxAtomLog = 64;
		std::array<AtomEvent, g_maxAtomLog> atomLog{}; // written in run(), read after it returned
		size_t atomLogSize = 0;
	};

	struct Editor
	{
		LV2UI_Write_Function write = nullptr;
		LV2UI_Controller controller = nullptr;
		const LV2UI_Touch* touch = nullptr;
		const LV2_URID_Map* map = nullptr;
		uintptr_t parent = 0;
		uint32_t gainPort = 0;
		uint32_t unknownPort = 0;
		std::array<float, g_ports> values{}; // the last value the host said, by port
		std::vector<uint8_t> atom;           // the last atom the plugin sent
		uint32_t atomPort = 0;
		uint32_t atomFormat = 0;
		int idles = 0;
		int width = 0; // set by the host
		int height = 0;
		bool closing = false; // set by the test: the user closes the editor
	};
}
