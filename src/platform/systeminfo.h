// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>

namespace gnubase
{
	// The operating system with its version, the processor architecture and the number of logical processors, on one
	// line, for reports to people: "Windows 10.0.26100, x64, 16 logical processors".
	std::string describeSystem();
}
