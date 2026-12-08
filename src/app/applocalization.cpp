// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/appui.h"

#include <cstdint>
#include <stdexcept>
#include <string>

namespace gnubase::app
{
	void AppUi::addLocalizationFunctions()
	{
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
