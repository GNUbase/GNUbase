// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/appui.h"
#include "platform/log.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <utility>

namespace gnubase::app
{
	void AppUi::chooseLanguage(const std::filesystem::path& strings)
	{
		m_languages = ui::languages(strings);
		const engine::Result setting = engine::Client(m_engine).call("settings.get", {{"key", "ui.language"}});
		const std::string wanted = setting.ok() ? setting.value.at("value").get<std::string>() : "en";
		if (wanted == "en")
			return;
		if (std::none_of(m_languages.begin(), m_languages.end(),
				[&wanted](const ui::Language& language) { return language.id == wanted; }))
		{
			logging::warning("There is no translation for the language {}; using English", wanted);
			return;
		}
		try
		{
			for (const std::string& problem : m_strings.translate(strings / (wanted + ".json")))
				logging::warning("Left in English: {}", problem);
		}
		catch (const std::runtime_error& error)
		{
			logging::error("{}", error.what());
		}
	}

	void AppUi::addLocalizationFunctions()
	{
		// For the preferences' Language list.
		m_lua.addFunction("ui.languages",
			[this](const engine::Json&)
			{
				engine::Json languages = engine::Json::array();
				for (const ui::Language& language : m_languages)
					languages.push_back({{"id", language.id}, {"name", language.name}});
				return engine::Json{{"languages", std::move(languages)}};
			});
		m_lua.addFunction("ui.translate",
			[this](const engine::Json& parameters) -> engine::Json
			{
				if (!parameters.is_object() || !parameters.contains("id") || !parameters.at("id").is_string())
					throw std::invalid_argument("ui.translate needs a table with a string id");
				for (const auto& item : parameters.items())
					if (item.key() != "id" && item.key() != "count" && item.key() != "arguments")
						throw std::invalid_argument("ui.translate does not take " + item.key());
				const std::string id = parameters.at("id").get<std::string>();
				const auto arguments =
					parameters.value("arguments", engine::Json::object()).get<ui::StringTable::Arguments>();
				const auto count = parameters.find("count");
				if (count == parameters.end())
					return m_strings.text(id, arguments);
				if (!count->is_number_integer() || (!count->is_number_unsigned() && count->get<int64_t>() < 0))
					throw std::invalid_argument("ui.translate count must be a nonnegative integer");
				return m_strings.plural(id, count->get<uint64_t>(), arguments);
			});
	}
}
