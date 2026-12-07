// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace gnubase::ui
{
	// English UI messages, optionally pseudo-localized, from a JSON string table. See docs/features/localization.md.
	// For the UI thread, never an audio thread: construction reads a file and lookup allocates. Results are plain
	// UTF-8 text, so callers must encode them when inserting them into RML.
	class StringTable
	{
	public:
		using Arguments = std::map<std::string, std::string, std::less<>>;

		// Validates the whole catalog. Throws std::runtime_error naming the file if it can't be read or is invalid.
		explicit StringTable(const std::filesystem::path& file);

		// A plain message, with named arguments substituted once. Missing ids, wrong lookup kinds and missing or
		// unused arguments throw std::invalid_argument rather than hiding a mistake behind fallback text.
		std::string text(std::string_view id, const Arguments& arguments = {}) const;

		// A whole plural message: English "one" for 1, "other" for every other count. Supplies {count} automatically;
		// arguments must not supply it. Both forms have the same named arguments, which may omit {count}.
		std::string plural(std::string_view id, uint64_t count, const Arguments& arguments = {}) const;

		// Changes subsequent lookups; callers refresh their own views. Transforms the template before substituting
		// arguments, so that user data stays as it is. Does not reread the file.
		void setPseudoLocalized(bool enabled) { m_pseudoLocalized = enabled; }

	private:
		struct Entry
		{
			std::string one;
			std::string other;
			std::set<std::string, std::less<>> parameters;
			bool plural = false;
		};

		const Entry& entry(std::string_view id, bool counted) const;
		std::string format(std::string_view id, const Entry& message, const std::string& value,
			const Arguments& arguments, std::optional<uint64_t> count = std::nullopt) const;

		std::map<std::string, Entry, std::less<>> m_entries;
		bool m_pseudoLocalized = false;
	};
}
