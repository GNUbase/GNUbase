// SPDX-License-Identifier: GPL-3.0-or-later
// Reads the archive of the ARA test plugin (tests/plugins/common/ara.cpp): the state Document::save writes for a
// plugin's edits. Tests check the musical context that the plugin observed through it.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace gnubase::test
{
	struct AraObserved
	{
		uint32_t updates = 0;
		uint32_t tempoCount = 0;
		double tempoFirstSeconds = 0.0;
		double tempoFirstQuarters = 0.0;
		double tempoLastSeconds = 0.0;
		double tempoLastQuarters = 0.0;
		uint32_t barCount = 0;
		int32_t barFirstNumerator = 0;
		int32_t barFirstDenominator = 0;
		double barFirstQuarters = 0.0;
		int32_t barLastNumerator = 0;
		int32_t barLastDenominator = 0;
		double barLastQuarters = 0.0;
		uint32_t keyCount = 0;
		int32_t keyFirstRoot = 0;
		double keyFirstQuarters = 0.0;
		std::array<uint8_t, 12> keyFirstIntervals{};
		uint32_t chordCount = 0;
		int32_t chordFirstRoot = 0;
		int32_t chordFirstBass = 0;
		std::array<uint8_t, 12> chordFirstIntervals{};
		std::string chordFirstName;
		double chordFirstQuarters = 0.0;
		int32_t chordLastRoot = 0;
		int32_t chordLastBass = 0;
		std::array<uint8_t, 12> chordLastIntervals{};
		std::string chordLastName;
		double chordLastQuarters = 0.0;
		float concertPitch = 0.0f;
	};

	namespace detail
	{
		inline bool readAraBytes(const std::vector<uint8_t>& bytes, size_t& at, void* data, size_t size)
		{
			if (size > bytes.size() - at)
				return false;
			if (size > 0)
				std::memcpy(data, bytes.data() + at, size);
			at += size;
			return true;
		}

		template <typename T> inline bool readAraValue(const std::vector<uint8_t>& bytes, size_t& at, T& value)
		{
			return readAraBytes(bytes, at, &value, sizeof(T));
		}

		inline bool readAraString(const std::vector<uint8_t>& bytes, size_t& at, std::string& value)
		{
			uint32_t size = 0;
			if (!readAraValue(bytes, at, size) || size > 4096 || size > bytes.size() - at)
				return false;
			value.assign(reinterpret_cast<const char*>(bytes.data() + at), size);
			at += size;
			return true;
		}
	}

	// The state starts with the archive ID and a zero byte, as Document::save writes it.
	inline bool readAraState(const std::vector<uint8_t>& state, AraObserved& observed)
	{
		const auto end = std::find(state.begin(), state.end(), uint8_t{0});
		if (end == state.end())
			return false;
		size_t at = static_cast<size_t>(end - state.begin()) + 1;
		uint32_t magic = 0;
		uint32_t version = 0;
		if (!detail::readAraValue(state, at, magic) || magic != 0x41524132 ||
			!detail::readAraValue(state, at, version) || version != 1)
			return false;
		using detail::readAraString;
		using detail::readAraValue;
		if (!readAraValue(state, at, observed.updates) || !readAraValue(state, at, observed.tempoCount) ||
			!readAraValue(state, at, observed.tempoFirstSeconds) ||
			!readAraValue(state, at, observed.tempoFirstQuarters) ||
			!readAraValue(state, at, observed.tempoLastSeconds) ||
			!readAraValue(state, at, observed.tempoLastQuarters) || !readAraValue(state, at, observed.barCount) ||
			!readAraValue(state, at, observed.barFirstNumerator) ||
			!readAraValue(state, at, observed.barFirstDenominator) ||
			!readAraValue(state, at, observed.barFirstQuarters) ||
			!readAraValue(state, at, observed.barLastNumerator) ||
			!readAraValue(state, at, observed.barLastDenominator) ||
			!readAraValue(state, at, observed.barLastQuarters) || !readAraValue(state, at, observed.keyCount) ||
			!readAraValue(state, at, observed.keyFirstRoot) || !readAraValue(state, at, observed.keyFirstQuarters) ||
			!readAraValue(state, at, observed.keyFirstIntervals) || !readAraValue(state, at, observed.chordCount) ||
			!readAraValue(state, at, observed.chordFirstRoot) || !readAraValue(state, at, observed.chordFirstBass) ||
			!readAraValue(state, at, observed.chordFirstIntervals) ||
			!readAraString(state, at, observed.chordFirstName) ||
			!readAraValue(state, at, observed.chordFirstQuarters) || !readAraValue(state, at, observed.chordLastRoot) ||
			!readAraValue(state, at, observed.chordLastBass) || !readAraValue(state, at, observed.chordLastIntervals) ||
			!readAraString(state, at, observed.chordLastName) || !readAraValue(state, at, observed.chordLastQuarters) ||
			!readAraValue(state, at, observed.concertPitch))
			return false;
		uint32_t modifications = 0;
		if (!readAraValue(state, at, modifications) || modifications > 1024)
			return false;
		for (uint32_t i = 0; i < modifications; ++i)
		{
			float gain = 0.0f;
			std::string id;
			if (!readAraValue(state, at, gain) || !readAraString(state, at, id))
				return false;
		}
		return true;
	}
}
