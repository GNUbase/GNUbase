// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>
#include <vector>

// The media library (#196, docs/features/media-library.md): a database of the media files in the folders the user had
// scanned, with their attributes, which the media rack searches. The mediaLibrary.* commands are all of it.
namespace gnubase::engine
{
	class Engine;
	class Jobs;
	class ProjectModel;

	void registerMediaLibraryCommands(Engine& engine, Jobs& jobs, ProjectModel& project);

	// Whether a media library category or sub category tag names drums or effects (reference manual pp. 421, 782): a
	// word that starts with drum, percussion or effect, or that is FX or SFX, except percussion called chromatic. Audio
	// events made from files whose category or sub category says so start with Global Transpose Independent.
	bool drumsOrEffectsTag(const std::string& tag);

	// A text search (reference manual pp. 782-783): words that must all be there, with "and" or +, "or" or a comma,
	// "not" or -, parentheses, and quotation marks around a sequence of words. An operator without anything after it,
	// as while the user types, doesn't count.
	class TextSearch
	{
	public:
		explicit TextSearch(const std::string& search);

		// Whether text, in lower case (text::asciiLower), fits the search. An empty search fits everything.
		bool matches(const std::string& text) const;

		enum class Token : unsigned char
		{
			Text,
			And,
			Or,
			Not,
			Open,
			Close,
		};
		struct Part
		{
			Token token = Token::Text;
			std::string text; // in lower case
		};

	private:
		std::vector<Part> m_parts;
	};
}
