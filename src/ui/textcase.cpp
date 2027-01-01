// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/textcase.h"

#include <cstddef>

namespace gnubase::ui
{
	namespace
	{
		// A letter in lower case: those of ASCII, Latin-1, Latin Extended-A, Greek and Cyrillic, which have capital and
		// small forms in pairs (no locale is needed). Anything else stays.
		char32_t smallLetter(char32_t c)
		{
			const bool pairs = (c >= 0x100 && c <= 0x137 && c != 0x130) || (c >= 0x14A && c <= 0x177);
			const bool oddPairs = (c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E);
			if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) ||
				(c >= 0x410 && c <= 0x42F))
				return c + 0x20;
			if (c >= 0x400 && c <= 0x40F)
				return c + 0x50;
			if (c == 0x178)
				return 0xFF;
			return (pairs && (c % 2) == 0) || (oddPairs && (c % 2) == 1) ? c + 1 : c;
		}
	}

	std::u32string lowerCase(const std::string& value)
	{
		std::u32string folded;
		for (size_t i = 0; i < value.size();)
		{
			const auto lead = static_cast<unsigned char>(value[i]);
			size_t length = 1;
			if (lead >= 0xF0)
				length = 4;
			else if (lead >= 0xE0)
				length = 3;
			else if (lead >= 0xC0)
				length = 2;
			char32_t c = length == 1 ? lead : (lead & (0xFFU >> (length + 1)));
			size_t used = 1;
			for (; used < length && i + used < value.size() &&
				(static_cast<unsigned char>(value[i + used]) & 0xC0U) == 0x80U;
				++used)
				c = (c << 6) | (static_cast<unsigned char>(value[i + used]) & 0x3FU);
			if (used != length)
				c = lead; // not a whole sequence
			folded.push_back(smallLetter(c));
			i += used == length ? length : 1;
		}
		return folded;
	}
}
