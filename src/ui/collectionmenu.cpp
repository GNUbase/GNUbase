// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/collectionmenu.h"

#include "platform/text.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>

namespace gnubase::ui
{
	using engine::Json;

	std::string pluginFormatName(const StringTable& strings, const std::string& format)
	{
		if (format == "builtin")
			return strings.text("plugin.builtIn");
		std::string name = format;
		std::transform(name.begin(), name.end(), name.begin(),
			[](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; });
		return name;
	}

	const Json* activeCollection(const Json& plugins, const std::string& kind)
	{
		if (!plugins.contains("collections")) // not an object either
			return nullptr;
		const Json& state = plugins.at("collections").at(kind);
		for (const Json& collection : state.at("collections"))
			if (collection.at("name") == state.at("activeCollection"))
				return &collection;
		return nullptr;
	}

	std::string collectionHeaderRml(const std::string& kind, const std::string& name)
	{
		return R"(<menuitem class=")" + kind + R"(-group" disabled data-i18n-user="">)" +
			Rml::StringUtilities::EncodeRml(name) + "</menuitem>";
	}

	std::string collectionRml(
		const Json& collection, const std::string& kind, const std::function<std::string(const std::string& id)>& item)
	{
		std::string rml;
		bool separate = false; // a separator entry since the last item: written once an item follows
		bool inFolder = false; // the last item is a folder's
		for (const Json& entry : collection.at("entries"))
		{
			if (entry.at("type") == "separator")
			{
				separate = true;
				continue;
			}
			const bool folder = entry.at("type") == "folder";
			std::string items;
			if (folder)
				for (const Json& id : entry.at("plugins"))
					items += item(id.get<std::string>());
			else
				items = item(entry.at("id").get<std::string>());
			if (items.empty())
				continue;
			if (!rml.empty() && (separate || (inFolder && !folder)))
				rml += R"(<menuseparator class=")" + kind + R"(-separator"/>)";
			if (folder)
				rml += collectionHeaderRml(kind, entry.at("name").get<std::string>());
			rml += items;
			separate = false;
			inFolder = folder;
		}
		return rml;
	}

	void filterCollectionMenu(const Rml::Element& menu, const std::string& kind, const std::string& search)
	{
		const std::string text = text::asciiLower(search);
		bool below = false; // a kept item after this one, up to the next header or separator
		for (int i = menu.GetNumChildren() - 1; i >= 0; --i)
		{
			Rml::Element* item = menu.GetChild(i);
			if (item->HasAttribute("match"))
			{
				const bool kept = item->GetAttribute<Rml::String>("match", "").find(text) != std::string::npos;
				item->SetClass("hidden", !kept);
				below = below || kept;
			}
			else if (item->IsClassSet(kind + "-group"))
			{
				item->SetClass("hidden", !below);
				below = false;
			}
			else if (item->GetTagName() == "menuseparator")
			{
				item->SetClass("hidden", item->IsClassSet(kind + "-separator") && !text.empty());
				below = false;
			}
		}
	}
}
