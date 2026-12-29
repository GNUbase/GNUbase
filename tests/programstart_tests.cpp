// SPDX-License-Identifier: GPL-3.0-or-later
// How GNUbase starts (docs/features/program-start.md): the windows' icon, and on Windows the executable's icon and its
// console when a double click, a terminal and another program start it.
#ifdef _WIN32
#include "platform/winutf8.h"
#endif

#include "app/options.h"
#include "testutils/testutils.h"
#include "ui/sdlwindowsystem.h"
#include "uiapp.h"

#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using namespace gnubase;

TEST_CASE("every window gets the program icon", "[ui]")
{
	test::useTestDisplay();
	ui::SdlWindowSystem windows;
	const std::filesystem::path icons = std::filesystem::path(GNUBASE_RESOURCES_DIR) / "icon";
	CHECK(!windows.loadIcon(icons / "missing.png"));
	REQUIRE(windows.loadIcon(icons / "gnubase.png"));
	ui::WindowSpec spec;
	spec.size = {200, 100};
	spec.hidden = true;
	for (int i = 0; i < 2; ++i) // also a window opened later
	{
		[[maybe_unused]] const ui::WindowId id = windows.createWindow(spec);
#ifdef _WIN32
		auto* window = static_cast<HWND>(SDL_GetPointerProperty(
			SDL_GetWindowProperties(ui::SdlWindowSystem::sdlWindow(id)), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
		CHECK(SendMessageW(window, WM_GETICON, ICON_SMALL, 0) != 0);
#endif
		CHECK(ui::SdlWindowSystem::sdlWindow(id) != nullptr);
	}
}

#if defined(_WIN32) && defined(GNUBASE_APP)
using Catch::Matchers::ContainsSubstring;

namespace
{
	// This process's environment with the log files in `logs` and a video driver that doesn't exist, so that a start
	// with the UI ends with exit code 3 before a window opens. As CreateProcess takes it.
	std::wstring environment(const std::filesystem::path& logs)
	{
		std::wstring block;
		wchar_t* const own = GetEnvironmentStringsW();
		for (const wchar_t* entry = own; *entry != L'\0'; entry += std::wcslen(entry) + 1)
		{
			const std::wstring_view variable(entry);
			if (variable.rfind(L"LOCALAPPDATA=", 0) != 0 && variable.rfind(L"SDL_VIDEO_DRIVER=", 0) != 0)
				block.append(variable).push_back(L'\0');
		}
		FreeEnvironmentStringsW(own);
		block.append(L"LOCALAPPDATA=" + logs.wstring()).push_back(L'\0');
		block.append(L"SDL_VIDEO_DRIVER=none-for-tests").push_back(L'\0');
		block.push_back(L'\0');
		return block;
	}

	struct Run
	{
		DWORD exitCode = 0;
		std::string log; // the run's log file
	};

	// Runs a command line that starts gnubase, with the flags for its console, and with a file as standard output if
	// one is given. The console windows it opens stay hidden.
	Run run(const std::string& commandLine, DWORD consoleFlags, const std::filesystem::path& output = {})
	{
		const test::TempDir logs;
		STARTUPINFOW startup{};
		startup.cb = sizeof(startup);
		startup.dwFlags = STARTF_USESHOWWINDOW;
		startup.wShowWindow = SW_HIDE;
		HANDLE file = nullptr;
		if (!output.empty())
		{
			SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
			file = CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inheritable, CREATE_ALWAYS,
				FILE_ATTRIBUTE_NORMAL, nullptr);
			REQUIRE(file != INVALID_HANDLE_VALUE);
			startup.dwFlags |= STARTF_USESTDHANDLES;
			startup.hStdOutput = file;
		}
		std::wstring command = wide(commandLine);
		std::wstring variables = environment(logs.path());
		PROCESS_INFORMATION process{};
		const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, file != nullptr ? TRUE : FALSE,
			consoleFlags | CREATE_UNICODE_ENVIRONMENT, variables.data(), nullptr, &startup, &process);
		if (file != nullptr)
			CloseHandle(file);
		REQUIRE(started != FALSE);
		CloseHandle(process.hThread);
		Run result;
		const bool ended =
			WaitForSingleObject(process.hProcess, static_cast<DWORD>(test::g_waitTimeout.count())) == WAIT_OBJECT_0;
		if (!ended)
			TerminateProcess(process.hProcess, 1);
		GetExitCodeProcess(process.hProcess, &result.exitCode);
		CloseHandle(process.hProcess);
		REQUIRE(ended);
		for (const char* name : {"gnubase.log", "gnubase-headless.log"})
			if (const auto log = logs.path() / "GNUbase" / "logs" / name; std::filesystem::exists(log))
				result.log += test::readText(log);
		return result;
	}

	std::string gnubaseWith(const std::string& arguments)
	{
		return "\"" + std::string(GNUBASE_APP) + "\" " + arguments;
	}
}

TEST_CASE("a normal start on Windows leaves no console window, and a run that prints has one", "[integration]")
{
	const test::TempDir dir;
	const std::string settings = " --settings \"" + (dir.path() / "settings").u8string() + "\"";
	const auto script = dir.path() / "print.lua";
	std::ofstream(script) << "print('from the script')\n";
	const std::string withUi = gnubaseWith("--audio dummy" + settings);
	const std::string headless = gnubaseWith("--headless --script \"" + script.u8string() + "\"" + settings);

	// As Windows Explorer starts a console program.
	Run started = run(withUi, CREATE_NEW_CONSOLE);
	CHECK(started.exitCode == app::g_exitSetup);
	CHECK_THAT(started.log, ContainsSubstring("Cannot show the UI"));
	CHECK_THAT(started.log, ContainsSubstring("Console: none"));

	// From a terminal, here cmd.exe in a console of its own: that console stays, and the exit code comes through.
	started = run("cmd.exe /d /s /c \"" + withUi + "\"", CREATE_NEW_CONSOLE);
	CHECK(started.exitCode == app::g_exitSetup);
	CHECK_THAT(started.log, ContainsSubstring("Console: yes"));

	// What prints for its user has a console to print to: the MCP server its address and token, a script its text.
	started = run(withUi + " --mcp-http", CREATE_NEW_CONSOLE);
	CHECK(started.exitCode == app::g_exitSetup);
	CHECK_THAT(started.log, ContainsSubstring("Console: yes"));
	started = run(headless, CREATE_NEW_CONSOLE);
	CHECK(started.exitCode == app::g_exitOk);
	CHECK_THAT(started.log, ContainsSubstring("Console: yes"));

	// Not when that goes into a file, as an MCP client reads it through a pipe, or when the program that starts it
	// wants no console.
	const auto output = dir.path() / "output.txt";
	started = run(headless, CREATE_NEW_CONSOLE, output);
	CHECK(started.exitCode == app::g_exitOk);
	CHECK_THAT(started.log, ContainsSubstring("Console: none"));
	CHECK_THAT(test::readText(output), ContainsSubstring("from the script"));
	started = run(headless, DETACHED_PROCESS);
	CHECK(started.exitCode == app::g_exitOk);
	CHECK_THAT(started.log, ContainsSubstring("Console: none"));
}

TEST_CASE("a console window that an older Windows opened for a normal start closes", "[integration]")
{
	// The helper has no manifest that keeps Windows from opening one. Its exit code is 9 if it has a console, 8 if not.
	const std::string helper = "\"" + std::string(GNUBASE_CRASHTEST) + "\" . ";
	CHECK(run(helper + "console", CREATE_NEW_CONSOLE).exitCode == 8);
	CHECK(run(helper + "printing", CREATE_NEW_CONSOLE).exitCode == 9);
	CHECK(run("cmd.exe /d /s /c \"" + helper + "console\"", CREATE_NEW_CONSOLE).exitCode == 9); // cmd.exe's
}

TEST_CASE("the executable has the program icon in the sizes Windows shows", "[integration]")
{
	const HMODULE program =
		LoadLibraryExW(wide(GNUBASE_APP).c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
	REQUIRE(program != nullptr);
	// The first icon group, which Windows Explorer shows and SDL gives its windows.
	HRSRC found = FindResourceW(program, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(14)); // RT_GROUP_ICON
	REQUIRE(found != nullptr);
	const auto* data = static_cast<const uint8_t*>(LockResource(LoadResource(program, found)));
	REQUIRE(data != nullptr);
	uint16_t count = 0;
	std::memcpy(&count, data + 4, sizeof(count));
	std::vector<int> widths;
	widths.reserve(count);
	for (size_t i = 0; i < count; ++i) // 14 bytes for each picture, after the 6 of the header
		widths.push_back(data[6 + (i * 14)] == 0 ? 256 : data[6 + (i * 14)]);
	CHECK(widths == std::vector<int>{16, 20, 24, 32, 40, 48, 64, 128, 256});
	FreeLibrary(program);
}
#endif
