// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>

namespace gnubase::ui
{
	// The code points of a UTF-8 text in lower case, to compare or search texts without regard to case: the letters of
	// ASCII, Latin-1, Latin Extended-A, Greek and Cyrillic; anything else stays. Bytes that aren't UTF-8 count as the
	// characters they stand for in Latin-1.
	std::u32string lowerCase(const std::string& value);
}
