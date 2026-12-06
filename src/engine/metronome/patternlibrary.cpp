// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/metronome/patternlibrary.h"

#include "engine/engine.h"
#include "engine/metronome/metronomesettings.h"
#include "engine/settings/store.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>

namespace gnubase::engine::metronome
{
	namespace
	{
		constexpr const char* g_key = "metronome.patternLibrary";

		Json object(Json properties, Json required = Json::array())
		{
			return {{"type", "object"}, {"additionalProperties", false}, {"properties", std::move(properties)},
				{"required", std::move(required)}};
		}

		Json patternSchema()
		{
			return object({{"name", {{"type", "string"}, {"minLength", 1}}}, {"default", {{"type", "boolean"}}},
							  {"accents",
								  {{"type", "array"}, {"minItems", 1}, {"maxItems", g_maxClicks},
									  {"items", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_accents}}}}}},
				{"name", "accents"});
		}

		bool signature(const std::string& key, time::TimeSignature& result)
		{
			const size_t slash = key.find('/');
			if (slash == std::string::npos)
				return false;
			const auto n = std::from_chars(key.data(), key.data() + slash, result.numerator);
			const auto d = std::from_chars(key.data() + slash + 1, key.data() + key.size(), result.denominator);
			return n.ec == std::errc{} && n.ptr == key.data() + slash && d.ec == std::errc{} &&
				d.ptr == key.data() + key.size() && result.numerator >= 1 && result.numerator <= g_maxClicks &&
				(result.denominator == 1 || result.denominator == 2 || result.denominator == 4 ||
					result.denominator == 8 || result.denominator == 16) &&
				key == std::to_string(result.numerator) + "/" + std::to_string(result.denominator);
		}

		Json defaults(time::TimeSignature sig)
		{
			return Json::array({{{"name", "Default"}, {"accents", defaultPattern(sig).accents}}});
		}

		bool named(const Json& item, const std::string& name)
		{
			return item.is_object() && item.contains("name") && item.at("name") == name;
		}

		Json defaultName(const Json& list)
		{
			Json fallback = nullptr;
			for (const Json& item : list)
			{
				if (!validate(item, patternSchema()).empty())
					continue;
				if (item.value("default", false))
					return item.at("name");
				// Libraries written before default selection used the factory pattern named Default.
				if (!item.contains("default") && named(item, "Default"))
					fallback = item.at("name");
			}
			return fallback;
		}

		class PatternLibrary
		{
		public:
			explicit PatternLibrary(const std::filesystem::path& directory)
				: m_store(settings::Format{"metronome-patterns", 1,
							  {{g_key, "Click patterns grouped by time signature.",
								  {{"type", "object"}, {"additionalProperties", {{"type", "array"}}}}, Json::object()}},
							  {}},
					  directory)
			{
			}

			Json get() const
			{
				const auto& report = m_store.loadReport();
				Json groups = m_store.value(g_key);
				if (!groups.contains("4/4"))
					groups["4/4"] = defaults({4, 4});
				Json result = Json::array();
				Json problems = report.problems;
				for (const auto& [key, entries] : groups.items())
				{
					time::TimeSignature sig;
					if (!signature(key, sig))
					{
						problems.push_back("Unknown signature " + key + "; retained in the library");
						continue;
					}
					Json patterns = Json::array();
					std::set<std::string> names;
					for (const Json& item : entries)
					{
						if (!validate(item, patternSchema(), "pattern").empty() ||
							!names.insert(item.at("name").get<std::string>()).second)
							problems.push_back(
								"Unreadable or duplicate pattern in " + key + "; retained in the library");
						else
							patterns.push_back(item);
					}
					const Json selected = defaultName(patterns);
					result.push_back({{"numerator", sig.numerator}, {"denominator", sig.denominator},
						{"default", selected}, {"patterns", std::move(patterns)}});
				}
				std::sort(result.begin(), result.end(),
					[](const Json& a, const Json& b)
					{
						return std::make_pair(a.at("numerator").get<int>(), a.at("denominator").get<int>()) <
							std::make_pair(b.at("numerator").get<int>(), b.at("denominator").get<int>());
					});
				return {{"signatures", std::move(result)}, {"problems", std::move(problems)},
					{"file", m_store.file().empty() ? Json(nullptr) : Json(m_store.file().u8string())},
					{"readOnly", report.readOnly}};
			}

			void edit(CommandContext& context, const std::function<void(Json&)>& change)
			{
				const Json& p = context.parameters();
				const time::TimeSignature sig{p.at("numerator").get<int>(), p.at("denominator").get<int>()};
				const std::string key = std::to_string(sig.numerator) + "/" + std::to_string(sig.denominator);
				m_store.modify(g_key,
					[&](const Json& value)
					{
						Json groups = value;
						if (!groups.contains(key))
							groups[key] = defaults(sig);
						change(groups[key]);
						return groups;
					});
				context.emit("metronome.patternLibraryChanged", Json::object());
			}

		private:
			settings::Store m_store;
		};
	}

	std::vector<ClickPattern> patternDefaults(const Json& library)
	{
		std::vector<ClickPattern> result;
		for (const Json& group : library.at("signatures"))
		{
			const time::TimeSignature sig{group.at("numerator").get<int>(), group.at("denominator").get<int>()};
			for (const Json& pattern : group.at("patterns"))
				if (pattern.at("name") == group.at("default"))
				{
					const auto accents = pattern.at("accents").get<std::vector<uint8_t>>();
					if (accents != defaultPattern(sig).accents)
						result.push_back({sig, accents});
					break;
				}
		}
		return result;
	}

	bool hasPatternDefaults(const std::filesystem::path& directory)
	{
		return !patternDefaults(PatternLibrary(directory).get()).empty();
	}

	void registerPatternLibrary(Engine& engine)
	{
		const auto library = std::make_shared<PatternLibrary>(engine.settingsDirectory());
		const Json sigFields = {{"numerator", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxClicks}}},
			{"denominator", {{"type", "integer"}, {"enum", {1, 2, 4, 8, 16}}}}};
		const Json group =
			object({{"numerator", sigFields.at("numerator")}, {"denominator", sigFields.at("denominator")},
					   {"default", {{"type", {"string", "null"}}}},
					   {"patterns", {{"type", "array"}, {"items", patternSchema()}}}},
				{"numerator", "denominator", "patterns", "default"});
		engine.registerCommand(
			{"metronome.patternLibrary", 1,
				"Lists named click patterns grouped by signature. Each signature starts with factory Default: "
				"one click per beat, accent 1 then 2. Patterns, including Default, can be edited, renamed and removed. "
				"An empty group stays empty. Names are unique within each signature. file, readOnly and problems "
				"describe the user library; unreadable entries stay in the file. default is the selected new-project "
				"pattern name, or null for the standard one-click-per-beat fallback. Older libraries use the pattern "
				"named Default. This library never edits an existing project.",
				object(Json::object()),
				object({{"signatures", {{"type", "array"}, {"items", group}}}, {"file", {{"type", {"string", "null"}}}},
						   {"readOnly", {{"type", "boolean"}}},
						   {"problems", {{"type", "array"}, {"items", {{"type", "string"}}}}}},
					{"signatures", "file", "readOnly", "problems"}),
				true},
			[library](CommandContext&) { return library->get(); });
		const std::map<std::string, std::string> actions = {
			{"addPatternSignature", "Adds a signature with a Default pattern."},
			{"savePatternPreset", "Saves or replaces a named pattern: 1-64 clicks, accents 1-4 or 0 for mute."},
			{"renamePatternPreset", "Renames a pattern; refuses a name already used in that signature."},
			{"removePatternPreset", "Removes a named pattern, including unreadable entries; keeps the signature."},
			{"setDefaultPattern",
				"Selects a named pattern for new empty projects. Empty name or null restores the "
				"standard one-click-per-beat pattern. Existing projects and templates keep their patterns."}};
		for (const auto& entry : actions)
		{
			const std::string& action = entry.first;
			Json fields = sigFields;
			Json required = {"numerator", "denominator"};
			if (action != "addPatternSignature")
			{
				fields["name"] = patternSchema().at("properties").at("name");
				if (action == "setDefaultPattern")
					fields["name"] = {{"type", {"string", "null"}}};
				required.push_back("name");
			}
			if (action == "savePatternPreset" || action == "renamePatternPreset")
			{
				const std::string field = action == "savePatternPreset" ? "accents" : "newName";
				fields[field] = patternSchema().at("properties").at(field == "accents" ? "accents" : "name");
				required.push_back(field);
			}
			engine.registerCommand(
				{"metronome." + action, 1,
					entry.second +
						" Changes the persistent user library, never the project or transport. "
						"Emits metronome.patternLibraryChanged. A selected default follows rename and replacement; "
						"removing it restores the standard one-click-per-beat pattern for new projects.",
					object(std::move(fields), std::move(required)), object(Json::object()), false},
				[library, action = std::string(action)](CommandContext& context)
				{
					const Json& p = context.parameters();
					library->edit(context,
						[&](Json& list)
						{
							if (action == "addPatternSignature")
								return;
							if (action == "setDefaultPattern")
							{
								const Json& name = p.at("name");
								const bool reset = name.is_null() || name.get_ref<const std::string&>().empty();
								if (!reset &&
									!std::any_of(list.begin(), list.end(), [&](const Json& item)
										{ return validate(item, patternSchema()).empty() && item.at("name") == name; }))
									throw CommandError("no readable click pattern " + name.get<std::string>());
								for (Json& item : list)
									if (validate(item, patternSchema()).empty())
										item["default"] = !reset && item.at("name") == name;
								return;
							}
							const std::string name = p.at("name").get<std::string>();
							const bool selected = defaultName(list) == name;
							const auto found = std::find_if(
								list.begin(), list.end(), [&](const Json& item) { return named(item, name); });
							if (action == "savePatternPreset")
							{
								const Json item = {{"name", name}, {"accents", p.at("accents")}, {"default", selected}};
								if (found == list.end())
									list.push_back(item);
								else
									*found = item;
							}
							else
							{
								if (found == list.end())
									throw CommandError("no click pattern " + name);
								if (action == "removePatternPreset")
								{
									list.erase(std::remove_if(list.begin(), list.end(),
												   [&](const Json& item) { return named(item, name); }),
										list.end());
								}
								else
								{
									const std::string next = p.at("newName").get<std::string>();
									if (!validate(*found, patternSchema()).empty())
										throw CommandError("unreadable pattern");
									if (next != name &&
										std::any_of(list.begin(), list.end(),
											[&](const Json& item) { return named(item, next); }))
										throw CommandError("click pattern name already used");
									(*found)["name"] = next;
									(*found)["default"] = selected;
								}
							}
						});
					return Json::object();
				});
		}
	}
}
