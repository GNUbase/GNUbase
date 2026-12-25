// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <algorithm>
#include <cstddef>
#include <string>

// The pseudo-localization audit of UI tests (docs/features/localization.md): with the string table in pseudo mode, a
// translated surface shows no plain English words and no unknown ids.
namespace gnubase::test
{
	// Whether visible text, or a tooltip, came from the string table: no ASCII letters, and pseudo-localized text in
	// its brackets, which a value field's number may come before, with its unit in them.
	inline bool translated(const std::string& text)
	{
		const bool hasLetters = std::any_of(
			text.begin(), text.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); });
		const bool hasUnicode = std::any_of(text.begin(), text.end(), [](unsigned char c) { return c >= 128; });
		if (!hasUnicode)
			return !hasLetters;
		const size_t start = text.find_first_not_of("+-.0123456789 ");
		return !hasLetters && start != std::string::npos && text[start] == '[' && text.back() == ']';
	}

	// Whether a node of ui::Automation::dom and what it holds are translated: its text, its tooltip, a drop-down list's
	// options, which must have text, its text nodes together and its visible children. User-authored text is explicitly
	// marked with data-i18n-user, which skips the subtree; on a drop-down list's option it skips only that option.
	inline bool translatedTree(const engine::Json& node)
	{
		const engine::Json attributes = node.value("attributes", engine::Json::object());
		if (!node.value("visible", true) || attributes.contains("data-i18n-user"))
			return true;
		if (!translated(attributes.value("title", std::string())) || !translated(node.value("text", std::string())))
			return false;
		const engine::Json options = node.value("options", engine::Json::array());
		if (!std::all_of(options.begin(), options.end(),
				[](const engine::Json& option)
				{
					if (option.value("userData", false))
						return true;
					const std::string text = option.value("text", std::string());
					return !text.empty() && translated(text);
				}))
			return false;
		// A message with user data in it, such as a file name in a span, comes as several text nodes around it: they
		// are checked together.
		std::string text;
		for (const engine::Json& child : node.value("children", engine::Json::array()))
			if (!child.contains("tag"))
				text += child.value("text", std::string());
			else if (!translatedTree(child))
				return false;
		return text.empty() || translated(text);
	}
}
