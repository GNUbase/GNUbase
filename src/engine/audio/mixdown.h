// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

namespace gnubase::engine
{
	// Shared by mixdown.export and project-saved export queue definitions, on the command thread.
	Json mixdownParameters();
	void checkMixdownFormat(const Json& parameters, double projectRate);
}
