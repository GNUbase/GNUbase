// SPDX-License-Identifier: GPL-3.0-or-later
#include "testutils/xvfb.h"

#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace std::chrono_literals;

namespace gnubase::test
{
	Xvfb::Xvfb()
	{
		if (start())
			return;
		end();
		const char* const required = std::getenv("GNUBASE_REQUIRE_XVFB");
		if (required != nullptr && std::string_view(required) == "1")
			FAIL("Xvfb doesn't start");
		SKIP("Xvfb doesn't start");
	}

	Xvfb::~Xvfb()
	{
		end();
	}

	bool Xvfb::start()
	{
		std::array<int, 2> pipe{};
		if (pipe2(pipe.data(), O_CLOEXEC) != 0)
			return false;
		posix_spawn_file_actions_t actions;
		posix_spawn_file_actions_init(&actions);
		constexpr int displayFd = 100;
		posix_spawn_file_actions_adddup2(&actions, pipe[1], displayFd);
		posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
		posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
		std::vector<std::string> arguments = {"Xvfb", "-displayfd", std::to_string(displayFd), "-screen", "0",
			"1280x1024x24", "-nolisten", "tcp", "-terminate"};
		std::vector<char*> argv;
		argv.reserve(arguments.size() + 1);
		for (std::string& argument : arguments)
			argv.push_back(argument.data());
		argv.push_back(nullptr);
		if (posix_spawnp(&m_process, "Xvfb", &actions, nullptr, argv.data(), environ) != 0)
			m_process = 0;
		posix_spawn_file_actions_destroy(&actions);
		close(pipe[1]);
		// It writes the number of its display, and a line end, once it takes connections.
		const auto deadline = std::chrono::steady_clock::now() + g_waitTimeout;
		bool started = false;
		while (m_process != 0 && !started)
		{
			const auto left =
				std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
			pollfd ready{pipe[0], POLLIN, 0};
			char next = 0;
			if (left <= 0ms || poll(&ready, 1, static_cast<int>(left.count())) <= 0 || read(pipe[0], &next, 1) != 1)
				break;
			started = next == '\n';
			if (!started)
				m_name += next;
		}
		close(pipe[0]);
		return started;
	}

	void Xvfb::end()
	{
		if (m_process == 0)
			return;
		kill(m_process, SIGTERM);
		int status = 0;
		waitpid(m_process, &status, 0);
		m_process = 0;
	}
}
