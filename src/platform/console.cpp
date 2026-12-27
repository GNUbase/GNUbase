// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/console.h"

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <array>
#include <cstdio>
#include <io.h>
#endif

namespace gnubase::platform
{
#ifdef _WIN32
	namespace
	{
		// How many processes are on this process's console: 0 if it has none.
		DWORD consoleProcesses() noexcept
		{
			std::array<DWORD, 2> ids{}; // the count is right also when the list is too short for it
			return GetConsoleProcessList(ids.data(), static_cast<DWORD>(ids.size()));
		}

		// The handle a standard stream writes to or reads from, or null.
		HANDLE handleOf(std::FILE* stream) noexcept
		{
			const int descriptor = _fileno(stream);
			if (descriptor < 0)
				return nullptr;
			const intptr_t handle = _get_osfhandle(descriptor);
			return handle == -1 || handle == -2 ? nullptr : reinterpret_cast<HANDLE>(handle);
		}

		bool isConsole(HANDLE handle) noexcept
		{
			DWORD mode = 0;
			return handle != nullptr && GetConsoleMode(handle, &mode) != FALSE;
		}

		void reopen(std::FILE* stream, const char* device) noexcept
		{
			std::FILE* reopened = nullptr;
			// On failure the stream is closed, and what is printed to it is lost, as without a console.
			(void)freopen_s(&reopened, device, stream == stdin ? "r" : "w", stream);
		}

		// Opens the console that whoever started this process asked for and that the manifest's consoleAllocationPolicy
		// kept back: none for a process that was started detached or without a window. AllocConsoleWithOptions came
		// with that policy; an older Windows has opened the console already.
		void openRequestedConsole() noexcept
		{
			using Allocate = HRESULT(WINAPI*)(void* options, int* result);
			const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
			if (kernel == nullptr)
				return;
			// Through void*, as GCC and Clang warn of a cast between function types.
			const auto allocate =
				reinterpret_cast<Allocate>(reinterpret_cast<void*>(GetProcAddress(kernel, "AllocConsoleWithOptions")));
			int result = 0; // ALLOC_CONSOLE_RESULT_NO_CONSOLE
			// Without options it is ALLOC_CONSOLE_MODE_DEFAULT: as whoever started the process asked for.
			if (allocate == nullptr || FAILED(allocate(nullptr, &result)) || result == 0)
				return;
			// The C runtime started without the console's handles.
			if (handleOf(stdin) == nullptr)
				reopen(stdin, "CONIN$");
			for (std::FILE* stream : {stdout, stderr})
				if (handleOf(stream) == nullptr)
					reopen(stream, "CONOUT$");
		}
	}
#endif

	void settleConsole([[maybe_unused]] bool prints) noexcept
	{
#ifdef _WIN32
		HANDLE output = handleOf(stdout);
		const bool shown = prints && (output == nullptr || isConsole(output));
		const DWORD processes = consoleProcesses();
		if (shown && processes == 0)
		{
			openRequestedConsole();
		}
		else if (!shown && processes == 1)
		{
			// The console's handles close with it, and Windows may give their values to other files.
			for (std::FILE* stream : {stdin, stdout, stderr})
				if (isConsole(handleOf(stream)))
					reopen(stream, "NUL");
			FreeConsole();
		}
#endif
	}

	bool hasConsole() noexcept
	{
#ifdef _WIN32
		return consoleProcesses() > 0;
#else
		return false;
#endif
	}
}
