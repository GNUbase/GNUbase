// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/stringtable.h"

#include "platform/files.h"
#include "platform/log.h"
#include "ui/pseudolocale.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		using Json = nlohmann::json;
		using Names = std::set<std::string, std::less<>>;

		std::invalid_argument messageError(std::string_view id, const std::string& reason)
		{
			return std::invalid_argument("string table entry '" + std::string(id) + "': " + reason);
		}

		bool nameStart(char character)
		{
			return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || character == '_';
		}

		bool nameCharacter(char character)
		{
			return nameStart(character) || (character >= '0' && character <= '9');
		}

		Names parameters(std::string_view id, const std::string& text)
		{
			Names names;
			for (size_t position = 0; position < text.size(); ++position)
			{
				if (text[position] == '}')
					throw messageError(id, "unmatched closing brace");
				if (text[position] != '{')
					continue;
				const size_t end = text.find('}', position + 1);
				if (end == std::string::npos)
					throw messageError(id, "unmatched opening brace");
				const std::string name = text.substr(position + 1, end - position - 1);
				if (name.empty() || !nameStart(name.front()) || !std::all_of(name.begin(), name.end(), nameCharacter))
					throw messageError(id, "invalid argument name '" + name + "'");
				names.insert(name);
				position = end;
			}
			return names;
		}

		Json readCatalog(const std::filesystem::path& file)
		{
			const auto contents = files::readFile(file);
			if (!contents)
				throw std::runtime_error("cannot read the file");
			// JSON normally keeps only the last value of a duplicate key. Reject duplicates at every object depth
			// before that can conceal a conflicting message or plural form.
			std::vector<Names> objects;
			return Json::parse(*contents,
				[&objects](int /*depth*/, Json::parse_event_t event, Json& value)
				{
					if (event == Json::parse_event_t::object_start)
						objects.emplace_back();
					else if (event == Json::parse_event_t::object_end)
						objects.pop_back();
					else if (event == Json::parse_event_t::key &&
						!objects.back().insert(value.get<std::string>()).second)
						throw std::runtime_error("duplicate key '" + value.get<std::string>() + "'");
					return true;
				});
		}
	}

	StringTable::StringTable(const std::filesystem::path& file)
	{
		try
		{
			const Json catalog = readCatalog(file);
			if (!catalog.is_object() || catalog.empty())
				throw std::runtime_error("expected a nonempty object of messages");
			for (const auto& item : catalog.items())
			{
				const std::string& id = item.key();
				const Json& value = item.value();
				if (id.empty())
					throw std::runtime_error("message ids must not be empty");
				Entry& entry = m_entries[id];
				if (value.is_string())
				{
					entry.one = value.get<std::string>();
				}
				else if (value.is_object() && value.size() == 2 && value.contains("one") &&
					value.at("one").is_string() && value.contains("other") && value.at("other").is_string())
				{
					entry.one = value.at("one").get<std::string>();
					entry.other = value.at("other").get<std::string>();
					entry.plural = true;
				}
				else
				{
					throw messageError(id, "expected a string or exactly the string forms 'one' and 'other'");
				}
				entry.parameters = parameters(id, entry.one);
				if (entry.plural && entry.parameters != parameters(id, entry.other))
					throw messageError(id, "plural forms must have the same arguments");
			}
		}
		catch (const std::exception& error)
		{
			throw std::runtime_error("cannot load string table " + file.u8string() + ": " + error.what());
		}
	}

	const StringTable::Entry* StringTable::entry(std::string_view id, bool counted) const
	{
		const auto found = m_entries.find(id);
		if (found == m_entries.end())
		{
			if (m_missing.emplace(id).second)
				logging::warning("Unknown UI string id: {}", id);
			return nullptr;
		}
		if (found->second.plural != counted)
			throw messageError(id, counted ? "use text for a plain message" : "use plural for a counted message");
		return &found->second;
	}

	std::string StringTable::text(std::string_view id, const Arguments& arguments) const
	{
		const Entry* message = entry(id, false);
		return message != nullptr ? format(id, *message, message->one, arguments) : std::string(id);
	}

	std::string StringTable::plural(std::string_view id, uint64_t count, const Arguments& arguments) const
	{
		const Entry* message = entry(id, true);
		return message != nullptr ? format(id, *message, count == 1 ? message->one : message->other, arguments, count)
								  : std::string(id);
	}

	std::string StringTable::format(std::string_view id, const Entry& message, const std::string& value,
		const Arguments& arguments, std::optional<uint64_t> count) const
	{
		for (const auto& [name, argument] : arguments)
		{
			if (count && name == "count")
				throw messageError(id, "argument 'count' is supplied by plural");
			if (message.parameters.count(name) == 0)
				throw messageError(id, "unused argument '" + name + "'");
		}
		for (const std::string& name : message.parameters)
			if (!(count && name == "count") && arguments.count(name) == 0)
				throw messageError(id, "missing argument '" + name + "'");
		const std::string source = m_pseudoLocalized ? pseudoLocalize(value) : value;
		std::string result;
		size_t position = 0;
		while (position < source.size())
		{
			const size_t start = source.find('{', position);
			if (start == std::string::npos)
			{
				result.append(source, position, source.size() - position);
				break;
			}
			result.append(source, position, start - position);
			const size_t end = source.find('}', start + 1); // validated at construction; pseudoLocalize keeps arguments
			const std::string name = source.substr(start + 1, end - start - 1);
			result += count && name == "count" ? std::to_string(*count) : arguments.at(name);
			position = end + 1;
		}
		return result;
	}
}
