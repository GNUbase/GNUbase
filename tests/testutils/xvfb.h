// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>

#include <sys/types.h>

namespace gnubase::test
{
	// An X server of a test's own that shows nothing (Xvfb, Linux). It ends with the last client's connection, also
	// when the test crashes.
	class Xvfb
	{
	public:
		// Skips the test where Xvfb doesn't start, or fails it if GNUBASE_REQUIRE_XVFB is 1, as in CI.
		Xvfb();
		~Xvfb();
		Xvfb(const Xvfb&) = delete;
		Xvfb& operator=(const Xvfb&) = delete;
		Xvfb(Xvfb&&) = delete;
		Xvfb& operator=(Xvfb&&) = delete;

		// What DISPLAY names it by, e.g. ":1".
		const std::string& name() const { return m_name; }

		// Ends it, as a crash does, if it still runs.
		void end();

	private:
		bool start();

		pid_t m_process = 0;
		std::string m_name = ":";
	};
}
