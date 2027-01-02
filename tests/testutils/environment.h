// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdlib>
#include <optional>
#include <string>

namespace gnubase::test
{
	// An environment variable for as long as a test runs, for this process and those it starts. Not for Windows.
	class Environment
	{
	public:
		Environment(const char* name, const std::string& value) : m_name(name)
		{
			if (const char* before = std::getenv(name))
				m_before = before;
			setenv(name, value.c_str(), 1);
		}
		~Environment()
		{
			if (m_before)
				setenv(m_name, m_before->c_str(), 1);
			else
				unsetenv(m_name);
		}
		Environment(const Environment&) = delete;
		Environment& operator=(const Environment&) = delete;
		Environment(Environment&&) = delete;
		Environment& operator=(Environment&&) = delete;

	private:
		const char* m_name;
		std::optional<std::string> m_before;
	};
}
