// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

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

	// The length of the UTF-8 character at the start of a text that isn't empty, 0 if it isn't valid.
	inline size_t utf8Length(std::string_view text) noexcept
	{
		const auto byte = [text](size_t i) { return static_cast<unsigned char>(text[i]); };
		const unsigned char first = byte(0);
		if (first < 0x80)
			return 1;
		if (first < 0xc2 || first > 0xf4)
			return 0;
		size_t length = 2;
		if (first >= 0xf0)
			length = 4;
		else if (first >= 0xe0)
			length = 3;
		if (text.size() < length)
			return 0;
		for (size_t i = 1; i < length; ++i)
		{
			if ((byte(i) & 0xc0) != 0x80)
				return 0;
		}
		// Overlong forms, surrogates and what is beyond Unicode.
		const unsigned char second = byte(1);
		if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second > 0x9f) || (first == 0xf0 && second < 0x90) ||
			(first == 0xf4 && second > 0x8f))
			return 0;
		return length;
	}

	// Whether text is valid UTF-8.
	inline bool isUtf8(std::string_view text) noexcept
	{
		while (!text.empty())
		{
			const size_t length = utf8Length(text);
			if (length == 0)
				return false;
			text.remove_prefix(length);
		}
		return true;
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

	// The length of the UTF-8 sequence at text[at], or 0 where it isn't valid UTF-8: cut short, overlong, a surrogate
	// or above U+10FFFF.
	inline size_t utf8Length(const std::string& text, size_t at)
	{
		const auto byte = [&text](size_t i) { return static_cast<uint8_t>(text[i]); };
		const uint8_t first = byte(at);
		if (first < 0x80)
			return 1;
		size_t length = 4;
		uint32_t codePoint = first & 0x07U;
		uint32_t smallest = 0x10000;
		if ((first & 0xE0U) == 0xC0)
		{
			length = 2;
			codePoint = first & 0x1FU;
			smallest = 0x80;
		}
		else if ((first & 0xF0U) == 0xE0)
		{
			length = 3;
			codePoint = first & 0x0FU;
			smallest = 0x800;
		}
		else if ((first & 0xF8U) != 0xF0)
		{
			return 0;
		}
		if (length > text.size() - at)
			return 0;
		for (size_t i = 1; i < length; ++i)
		{
			const uint8_t next = byte(at + i);
			if ((next & 0xC0U) != 0x80)
				return 0;
			codePoint = (codePoint << 6) | (next & 0x3FU);
		}
		const bool surrogate = codePoint >= 0xD800 && codePoint <= 0xDFFF;
		return codePoint < smallest || codePoint > 0x10FFFF || surrogate ? 0 : length;
	}

	// Whether text is valid UTF-8, which text from outside, such as a file's name or content, needn't be. JSON takes
	// nothing else.
	inline bool isUtf8(const std::string& text)
	{
		for (size_t at = 0; at < text.size();)
		{
			const size_t length = utf8Length(text, at);
			if (length == 0)
				return false;
			at += length;
		}
		return true;
	}
}
