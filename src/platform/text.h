// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <string>

// Text helpers for the engine and the UI, which keep text in UTF-8.
namespace gnubase::text
{
	// text with its ASCII letters in lower case, for comparing names, file extensions and searches without regard to
	// case. Every other byte stays as it is, so UTF-8 stays valid and "Ü" doesn't fold to "ü"; unlike std::tolower, it
	// doesn't depend on the locale.
	inline char asciiLower(char c)
	{
		return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
	}

	inline std::string asciiLower(std::string text)
	{
		std::transform(text.begin(), text.end(), text.begin(), [](char c) { return asciiLower(c); });
		return text;
	}

	// Whether text ends with end, ignoring the case of ASCII letters.
	inline bool endsWith(const std::string& text, const std::string& end)
	{
		if (text.size() < end.size())
			return false;
		const size_t offset = text.size() - end.size();
		for (size_t i = 0; i < end.size(); ++i)
			if (asciiLower(text[offset + i]) != asciiLower(end[i]))
				return false;
		return true;
	}
}
