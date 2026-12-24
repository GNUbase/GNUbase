// SPDX-License-Identifier: GPL-3.0-or-later
// Windows shows a message ("<program> - Bad Image") when a program loads a file that is no library, and the load waits
// until somebody presses OK. Whether it does depends on the process's error mode, which a process inherits from the one
// that starts it. A plugin host turns these messages off for itself, so a broken plugin file fails to load at once.
// Windows only. The programs run under a name of their own, so their messages can be told from those of other programs.
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "platform/process.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// CMake passes the programs' full paths; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#ifndef GNUBASE_TESTS
#define GNUBASE_TESTS "gnubase-tests"
#endif

using namespace gnubase;
using namespace gnubase::engine;
using namespace std::chrono_literals;
using Catch::Matchers::StartsWith;

namespace
{
	// The error mode 0, which shows every message, while it exists. Processes that start meanwhile inherit it.
	class ShowErrorDialogs
	{
	public:
		ShowErrorDialogs() : m_before(SetErrorMode(0)) {}
		~ShowErrorDialogs() { SetErrorMode(m_before); }
		ShowErrorDialogs(const ShowErrorDialogs&) = delete;
		ShowErrorDialogs& operator=(const ShowErrorDialogs&) = delete;
		ShowErrorDialogs(ShowErrorDialogs&&) = delete;
		ShowErrorDialogs& operator=(ShowErrorDialogs&&) = delete;

	private:
		UINT m_before;
	};

	// Looks for the system's message about a program and closes it, so that a failing test leaves none open: the
	// message belongs to the system and can outlive the program it is about. The system shows one message at a time. If
	// it shows another program's, this one isn't seen, but the load waits all the same. The title is that of an English
	// Windows: in another language a failing test may leave its message open.
	class BadImageWatch
	{
	public:
		explicit BadImageWatch(const std::filesystem::path& program)
			: m_title(program.filename().wstring() + L" - Bad Image"), m_thread([this] { watch(); })
		{
		}
		~BadImageWatch() { finish(); }
		BadImageWatch(const BadImageWatch&) = delete;
		BadImageWatch& operator=(const BadImageWatch&) = delete;
		BadImageWatch(BadImageWatch&&) = delete;
		BadImageWatch& operator=(BadImageWatch&&) = delete;

		// Call it when the program has loaded the file or is gone. Returns whether there was a message.
		bool finish()
		{
			if (m_thread.joinable())
			{
				{
					const std::scoped_lock lock(m_mutex);
					m_stop = true;
				}
				m_wake.notify_all();
				m_thread.join();
				const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
				while (closeMessage() && std::chrono::steady_clock::now() < deadline)
					std::this_thread::sleep_for(g_poll);
			}
			return m_seen;
		}

	private:
		static constexpr auto g_poll = 20ms;

		// Asks an open message to close. Returns whether there is one.
		bool closeMessage()
		{
			HWND message = FindWindowW(nullptr, m_title.c_str());
			if (message == nullptr)
				return false;
			m_seen = true;
			PostMessageW(message, WM_CLOSE, 0, 0);
			return true;
		}

		void watch()
		{
			std::unique_lock lock(m_mutex);
			while (!m_wake.wait_for(lock, g_poll, [this] { return m_stop; }))
				closeMessage();
		}

		std::wstring m_title;
		bool m_seen = false; // the thread's until it ended
		bool m_stop = false;
		std::mutex m_mutex;
		std::condition_variable m_wake;
		std::thread m_thread; // last: it uses the others
	};

	// Copies a program into the folder under a name that no other process has.
	std::filesystem::path copyProgram(const char* program, const std::filesystem::path& folder)
	{
		std::filesystem::path copy =
			folder / ("gnubase-dialogtest-" + std::to_string(platform::currentProcessId()) + ".exe");
		std::filesystem::copy_file(std::filesystem::u8path(program), copy);
		return copy;
	}

	std::filesystem::path writeBrokenPlugin(const std::filesystem::path& file)
	{
		std::ofstream(file, std::ios::binary) << "no plugin";
		return file;
	}
}

TEST_CASE("a scan of a broken plugin file fails with the host's error and shows no system message", "[integration]")
{
	const bool vst3 = GENERATE(false, true);
	const test::TempDir dir;
	const std::string broken = writeBrokenPlugin(dir.path() / (vst3 ? "broken.vst3" : "broken.clap")).u8string();
	const std::filesystem::path program = copyProgram(GNUBASE_PLUGINHOST, dir.path());

	const ShowErrorDialogs showErrorDialogs;
	BadImageWatch watch(program);
	Json scanned;
	{
		Engine engine;
		engine.pluginHosts().setExecutable(program);
		Client client(engine);
		const Result started = client.call("plugins.scan", {{"paths", Json::array({broken})}});
		INFO(started.error);
		REQUIRE(started.ok());
		scanned = test::waitForEvent(client, "plugins.scanned").value_or(Json());
	}
	CHECK(!watch.finish());
	REQUIRE(scanned.is_object());
	REQUIRE(scanned.at("blocklisted").size() == 1);
	// Not "hung", which it is when the load waits for a message.
	CHECK_THAT(scanned.at("blocklisted").at(0).at("reason").get<std::string>(),
		StartsWith((vst3 ? "cannot load the VST3 module " : "cannot load the CLAP plugin ") + broken + ": "));
}

// Run by the test below in a child process with the error mode 0: loads the file "broken.clap" next to the program.
TEST_CASE("a process without error dialogs loads a broken file", "[.][unit][error-dialogs-child]")
{
	platform::disableErrorDialogs();
	CHECK((GetErrorMode() & SEM_FAILCRITICALERRORS) != 0); // for the threads that plugins start
	SetErrorMode(0);                                       // as a plugin may do
	const std::filesystem::path broken = platform::currentExecutablePath().replace_filename("broken.clap");
	if (!std::filesystem::exists(broken))
		SKIP("only the test below runs this");
	HMODULE library = LoadLibraryW(broken.c_str());
	const DWORD error = GetLastError();
	CHECK(library == nullptr);
	CHECK(error == ERROR_BAD_EXE_FORMAT);
}

TEST_CASE("error dialogs stay off for the calling thread when a plugin changes the error mode", "[integration]")
{
	const test::TempDir dir;
	writeBrokenPlugin(dir.path() / "broken.clap");
	const std::filesystem::path program = copyProgram(GNUBASE_TESTS, dir.path());

	const ShowErrorDialogs showErrorDialogs;
	BadImageWatch watch(program);
	platform::ChildProcess child =
		platform::ChildProcess::start(program, {"[error-dialogs-child]"}, dir.path() / "stderr.txt");
	const std::optional<int> code = child.wait(test::g_waitTimeout);
	child.kill();
	CHECK(!watch.finish());
	CHECK(code == 0);
}
