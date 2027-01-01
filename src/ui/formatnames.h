// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>

namespace gnubase::ui
{
	class StringTable;

	// The name a channel format is shown by, from one of the engine's (engine::formatName), such as "stereo" or "5.1":
	// the string table's where it has one (format.*), so that a translation reaches every place that shows it, and the
	// engine's own name for the formats it has none for, such as the surround ones.
	std::string formatLabel(const std::string& format, const StringTable& strings);
}
