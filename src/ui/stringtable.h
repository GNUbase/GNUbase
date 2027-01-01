// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace gnubase::ui
{
	// English UI messages, translated or pseudo-localized, from JSON string tables. See docs/features/localization.md.
	// For the UI thread, never an audio thread: construction reads a file and lookup allocates. Results are plain
	// UTF-8 text, so callers must encode them when inserting them into RML.
	class StringTable
	{
	public:
		using Arguments = std::map<std::string, std::string, std::less<>>;

		// Validates the whole catalog. Throws std::runtime_error naming the file if it can't be read or is invalid.
		explicit StringTable(const std::filesystem::path& file);

		// Puts the messages of a translation, a catalog with some or all of the English ids, in place of the English
		// ones, which stay where it lacks them. Returns why it left entries out: an id that English doesn't have, or
		// one that isn't valid or hasn't English's kind and arguments. Throws std::runtime_error naming the file if it
		// can't be read or isn't an object. Changes subsequent lookups only.
		std::vector<std::string> translate(const std::filesystem::path& file);

		// A plain message, with named arguments substituted once. Unknown ids return the id unchanged and warn once
		// per id, including in pseudo mode. Wrong lookup kinds and missing or unused arguments throw invalid_argument.
		std::string text(std::string_view id, const Arguments& arguments = {}) const;
		bool contains(std::string_view id) const { return m_entries.find(id) != m_entries.end(); }

		// A whole plural message: "one" for 1, "other" for every other count, as in English and German. Supplies
		// {count} automatically; arguments must not supply it. Both forms have the same named arguments, which may omit
		// {count}.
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
		static Entry parse(const std::string& id, const engine::Json& value);

		const Entry* entry(std::string_view id, bool counted) const;
		std::string format(std::string_view id, const Entry& message, const std::string& value,
			const Arguments& arguments, std::optional<uint64_t> count = std::nullopt) const;

		std::map<std::string, Entry, std::less<>> m_entries;
		mutable std::set<std::string, std::less<>> m_missing;
		bool m_pseudoLocalized = false;
	};

	// A language that the UI speaks: a string table in the folder resources/strings.
	struct Language
	{
		std::string id;   // the file's name, such as de
		std::string name; // what the language calls itself (its message language.name), such as Deutsch
	};

	// The languages there are, English first, the others by name. A catalog that can't be read or has no name is left
	// out with a warning.
	std::vector<Language> languages(const std::filesystem::path& strings);
}
