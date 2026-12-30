// SPDX-License-Identifier: GPL-3.0-or-later
// Text helpers (src/platform/text.h), which the engine and the UI share.
#include "platform/text.h"

#include <catch2/catch_test_macros.hpp>

#include <string>

namespace
{
	TEST_CASE("asciiLower folds ASCII letters only and keeps UTF-8 as it is", "[unit]")
	{
		using gnubase::text::asciiLower;
		CHECK(asciiLower("Song.DAWPROJECT") == "song.dawproject");
		CHECK(asciiLower("AZaz@[`{09 -_") == "azaz@[`{09 -_");
		CHECK(asciiLower("").empty());
		// Non-ASCII letters, and the bytes of their UTF-8, which std::tolower may change in a locale such as Latin-1.
		CHECK(asciiLower(u8"ÜBUNG Ä") == u8"Übung Ä");
		const std::string bytes = {'\xc3', '\x9c', '\xc4', 'A', '\x80', '\xff'};
		CHECK(asciiLower(bytes) == std::string{'\xc3', '\x9c', '\xc4', 'a', '\x80', '\xff'});
	}

	TEST_CASE("isUtf8 tells valid UTF-8 from other bytes", "[unit]")
	{
		using gnubase::text::isUtf8;
		CHECK(isUtf8(""));
		CHECK(isUtf8("Cafe"));
		CHECK(isUtf8("Caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x8E\xB5"));
		CHECK_FALSE(isUtf8("Caf\xE9"));          // Latin-1, cut short
		CHECK_FALSE(isUtf8("Caf\xE9.wav"));      // Latin-1
		CHECK_FALSE(isUtf8("\x80"));             // a sequence's second byte
		CHECK_FALSE(isUtf8("\xC1\x81"));         // overlong
		CHECK_FALSE(isUtf8("\xED\xA0\x80"));     // a surrogate
		CHECK_FALSE(isUtf8("\xF4\x90\x80\x80")); // above U+10FFFF
	}

	TEST_CASE("validUtf8 replaces each byte that isn't UTF-8 and cuts after a whole character", "[unit]")
	{
		using gnubase::text::validUtf8;
		CHECK(validUtf8("").empty());
		CHECK(validUtf8("Caf\xC3\xA9 \xF0\x9F\x8E\xB5") == "Caf\xC3\xA9 \xF0\x9F\x8E\xB5");
		CHECK(validUtf8("Caf\xE9") == "Caf\xEF\xBF\xBD");
		CHECK(validUtf8("\xE9t\xE9") == "\xEF\xBF\xBDt\xEF\xBF\xBD");
		CHECK(validUtf8("\xE2\x82") == "\xEF\xBF\xBD\xEF\xBF\xBD"); // cut short: both bytes

		CHECK(validUtf8("Cafe", 4) == "Cafe");
		CHECK(validUtf8("Cafe", 3) == "Caf");
		CHECK(validUtf8("Caf\xC3\xA9", 5) == "Caf\xC3\xA9");
		CHECK(validUtf8("Caf\xC3\xA9", 4) == "Caf");
		CHECK(validUtf8("Caf\xE9", 5) == "Caf"); // the replacement has three bytes
		CHECK(validUtf8("Cafe", 0).empty());
	}
}
