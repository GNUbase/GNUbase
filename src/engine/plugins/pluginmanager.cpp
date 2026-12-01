// SPDX-License-Identifier: GPL-3.0-or-later
// The plugin manager window's engine side (#117, reference manual pp. 999-1006): the plugins.* commands, which list
// the known plugins per format, hide them, reactivate blocklisted ones, and manage the plug-in collections. The
// window itself is the UI's; everything it shows comes from these commands.
#include "engine/plugins/pluginmanager.h"

#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/processors/builtin.h"
#include "engine/settings/store.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::plugins
{
	namespace
	{
		constexpr const char* g_hiddenKey = "plugins.hidden";
		constexpr const char* g_blocklistKey = "plugins.blocklist";
		constexpr const char* g_collectionsKey = "plugins.collections";
		constexpr const char* g_defaultCollection = "Default";

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		Json pluginSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"id", {{"type", "string"}}}, {"format", {{"type", "string"}}}, {"formatId", {{"type", "string"}}},
						{"name", {{"type", "string"}}}, {"vendor", {{"type", "string"}}},
						{"version", {{"type", "string"}}}, {"path", {{"type", "string"}}},
						{"kind",
							{{"type", "string"},
								{"enum", Json::array({"effect", "instrument", "note-effect", "other"})}}},
						{"features", {{"type", "array"}, {"items", {{"type", "string"}}}}},
						{"hidden", {{"type", "boolean"}}}, {"blocklisted", {{"type", "boolean"}}},
						{"collections", {{"type", "array"}, {"items", {{"type", "string"}}}}},
						{"instances", {{"type", "integer"}, {"minimum", 0}}}}},
				{"required", Json::array({"id", "format", "name", "kind", "hidden", "blocklisted", "collections"})},
				{"additionalProperties", false}};
		}

		Json entrySchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"type", {{"type", "string"}, {"enum", Json::array({"plugin", "folder", "separator"})}}},
						{"id", {{"type", "string"}, {"minLength", 1}}},
						{"name", {{"type", "string"}, {"minLength", 1}}},
						{"plugins", {{"type", "array"}, {"items", {{"type", "string"}}}}}}},
				{"required", Json::array({"type"})}, {"additionalProperties", false}};
		}

		Json collectionSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"name", {{"type", "string"}}}, {"default", {{"type", "boolean"}}},
						{"entries", {{"type", "array"}, {"items", entrySchema()}}}}},
				{"required", Json::array({"name", "default", "entries"})}, {"additionalProperties", false}};
		}

		Json stateSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"collections", {{"type", "array"}, {"items", collectionSchema()}}},
						{"activeCollection", {{"type", "string"}}}}},
				{"required", Json::array({"collections", "activeCollection"})}, {"additionalProperties", false}};
		}

		Json pluginIdSchema()
		{
			return {{"type", "string"}, {"minLength", 1}};
		}

		// The ids a blocklist holds.
		std::vector<std::string> blocklisted(const Json& blocklist)
		{
			std::vector<std::string> ids;
			for (const Json& entry : blocklist)
				ids.push_back(entry.at("id").get<std::string>());
			return ids;
		}

		bool contains(const Json& ids, const std::string& id)
		{
			return std::find(ids.begin(), ids.end(), id) != ids.end();
		}

		// Whether a collection's entries hold a plugin, directly or in a folder.
		bool holdsPlugin(const Json& entries, const std::string& id)
		{
			return std::any_of(entries.begin(), entries.end(),
				[&id](const Json& entry)
				{
					return (entry.at("type") == "plugin" && entry.at("id") == id) ||
						(entry.at("type") == "folder" && contains(entry.at("plugins"), id));
				});
		}
	}

	PluginManager::PluginManager(Engine& engine, settings::Store& store, HostManager& hosts)
		: m_engine(engine), m_store(store), m_hosts(hosts)
	{
		for (const processors::BuiltinInfo& info : processors::builtins())
		{
			plugin::Descriptor descriptor;
			descriptor.id = "builtin:" + info.id;
			descriptor.format = "builtin";
			descriptor.formatId = info.id;
			descriptor.name = info.name;
			descriptor.vendor = "GNUbase";
			descriptor.features = {info.instrument ? "instrument" : "audio-effect"};
			m_known.emplace(descriptor.id, Known{descriptor, {}});
		}
	}

	bool PluginManager::noteLoaded(const PluginRef& ref, const plugin::Descriptor& descriptor)
	{
		const std::scoped_lock lock(m_mutex);
		const auto [it, inserted] = m_known.try_emplace(ref.id, Known{descriptor, ref.path});
		if (!inserted && it->second.path.empty() && !ref.path.empty())
			it->second.path = ref.path; // the scan's entry had no file yet
		return inserted;
	}

	std::string PluginManager::kindOf(const plugin::Descriptor& descriptor)
	{
		for (const std::string& feature : descriptor.features)
		{
			if (feature == "instrument")
				return "instrument";
			if (feature == "audio-effect")
				return "effect";
			if (feature == "note-effect")
				return "note-effect";
		}
		return "other";
	}

	// The collections as a list: the Default one first, with its stored entries or, until they are set, every known
	// plugin that is not blocklisted, then the others by name.
	std::vector<std::pair<std::string, Json>> PluginManager::collectionList(const Json& collectionsValue) const
	{
		std::vector<std::pair<std::string, Json>> list;
		const Json& collections = collectionsValue.at("collections");
		if (collections.contains(g_defaultCollection))
			list.emplace_back(g_defaultCollection, collections.at(g_defaultCollection));
		else
			list.emplace_back(g_defaultCollection, defaultEntries());
		for (const auto& item : collections.items())
			if (item.key() != g_defaultCollection)
				list.emplace_back(item.key(), item.value());
		return list;
	}

	Json PluginManager::defaultEntries() const
	{
		std::vector<std::pair<std::string, std::string>> byName; // name, id
		{
			const std::scoped_lock lock(m_mutex);
			for (const auto& [id, known] : m_known)
				byName.emplace_back(known.descriptor.name, id);
		}
		std::sort(byName.begin(), byName.end());
		const std::vector<std::string> blocked = blocklisted(m_store.value(g_blocklistKey));
		Json entries = Json::array();
		for (const auto& [name, id] : byName)
			if (std::find(blocked.begin(), blocked.end(), id) == blocked.end())
				entries.push_back({{"type", "plugin"}, {"id", id}});
		return entries;
	}

	Json PluginManager::entryJson(const std::string& id, const Known& known, const Json& settingsValue) const
	{
		const Json& hidden = settingsValue.at("hidden");
		const Json& blocklist = settingsValue.at("blocklist");
		const Json& collections = settingsValue.at("collections");
		Json names = Json::array();
		for (const auto& [name, entries] : collectionList(collections))
			if (holdsPlugin(entries, id))
				names.push_back(name);
		return {{"id", id}, {"format", known.descriptor.format}, {"formatId", known.descriptor.formatId},
			{"name", known.descriptor.name}, {"vendor", known.descriptor.vendor}, {"version", known.descriptor.version},
			{"path", known.path}, {"kind", kindOf(known.descriptor)}, {"features", known.descriptor.features},
			{"hidden", contains(hidden, id)}, {"blocklisted", contains(Json(blocklisted(blocklist)), id)},
			{"collections", std::move(names)}};
	}

	Json PluginManager::entry(const std::string& id) const
	{
		Known known;
		{
			const std::scoped_lock lock(m_mutex);
			const auto found = m_known.find(id);
			if (found == m_known.end())
				return nullptr;
			known = found->second;
		}
		const Json settingsValue = Json{{"hidden", m_store.value(g_hiddenKey)},
			{"blocklist", m_store.value(g_blocklistKey)}, {"collections", m_store.value(g_collectionsKey)}};
		return entryJson(id, known, settingsValue);
	}

	Json PluginManager::collectionsState(const Json& value) const
	{
		Json list = Json::array();
		for (const auto& [name, entries] : collectionList(value))
			list.push_back({{"name", name}, {"default", name == g_defaultCollection}, {"entries", entries}});
		return {{"activeCollection", value.at("active")}, {"collections", std::move(list)}};
	}

	Json PluginManager::collectionsEvent(const Json& value) const
	{
		const Json state = collectionsState(value);
		return {{"collections", state.at("collections")}, {"activeCollection", state.at("activeCollection")}};
	}

	Json PluginManager::get() const
	{
		const Json settingsValue = Json{{"hidden", m_store.value(g_hiddenKey)},
			{"blocklist", m_store.value(g_blocklistKey)}, {"collections", m_store.value(g_collectionsKey)}};
		std::map<std::string, Known> known;
		{
			const std::scoped_lock lock(m_mutex);
			known = m_known;
		}
		std::vector<Json> plugins;
		std::vector<std::string> formats;
		for (const auto& [id, entry] : known)
		{
			plugins.push_back(entryJson(id, entry, settingsValue));
			if (std::find(formats.begin(), formats.end(), entry.descriptor.format) == formats.end())
				formats.push_back(entry.descriptor.format);
		}
		std::sort(plugins.begin(), plugins.end(),
			[](const Json& a, const Json& b)
			{
				if (a.at("format") != b.at("format"))
					return a.at("format") < b.at("format");
				if (a.at("name") != b.at("name"))
					return a.at("name") < b.at("name");
				return a.at("id") < b.at("id");
			});
		std::sort(formats.begin(), formats.end());
		const Json state = collectionsState(settingsValue.at("collections"));
		return {{"formats", std::move(formats)}, {"plugins", std::move(plugins)},
			{"blocklist", settingsValue.at("blocklist")}, {"collections", state.at("collections")},
			{"activeCollection", state.at("activeCollection")}};
	}

	void PluginManager::checkEntry(const Json& entry)
	{
		const std::string& type = entry.at("type").get<std::string>();
		if (type == "plugin")
			require(entry.size() == 2 && entry.contains("id"), R"(a plugin entry is {"type": "plugin", "id": ...})");
		else if (type == "folder")
			require(entry.size() == 3 && entry.contains("name") && entry.contains("plugins"),
				R"(a folder entry is {"type": "folder", "name": ..., "plugins": [...]})");
		else
			require(entry.size() == 1, R"(a separator entry is {"type": "separator"})");
	}

	Json PluginManager::setCollections(CommandContext& context, const std::function<Json(Json&)>& change)
	{
		const Json value = m_engine.modifySetting(context, g_collectionsKey,
			[&change](const Json& current)
			{
				Json value = current.is_object()
					? current
					: Json{{"active", g_defaultCollection}, {"collections", Json::object()}};
				return change(value);
			});
		context.emit("plugins.changed", collectionsEvent(value));
		return collectionsState(value);
	}

	void PluginManager::registerCommands(Engine& engine)
	{
		engine.registerCommand(
			{"plugins.get", 1,
				"The plugin manager window's data (reference manual pp. 999-1006): formats, the plugins the engine "
				"knows per format with their hidden and blocklisted flags and the collections they are in, the "
				"blocklist, the collections and the active one. The built-in plugins are always known; third-party "
				"ones are the plugin scan's (#66) and, until then, the ones a host process created.",
				CommandInfo{}.parameters,
				Json{{"type", "object"},
					{"properties",
						{{"formats", {{"type", "array"}, {"items", {{"type", "string"}}}}},
							{"plugins", {{"type", "array"}, {"items", pluginSchema()}}},
							{"blocklist", {{"type", "array"}, {"items", {{"type", "object"}}}}},
							{"collections", {{"type", "array"}, {"items", collectionSchema()}}},
							{"activeCollection", {{"type", "string"}}}}},
					{"required", Json::array({"formats", "plugins", "blocklist", "collections", "activeCollection"})},
					{"additionalProperties", false}},
				true},
			[this](CommandContext&) { return get(); });

		engine.registerCommand(
			{"plugins.info", 1,
				"One known plugin's information, as the plugin manager window's information pane shows it (reference "
				"manual pp. 1000-1001): everything plugins.get lists for it, plus the instances of it that run in "
				"plugin host processes.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"plugin"})},
					{"properties", {{"plugin", pluginIdSchema()}}}},
				pluginSchema(), true},
			[this](CommandContext& context)
			{
				const std::string& id = context.parameters().at("plugin").get<std::string>();
				Json result = entry(id);
				require(!result.is_null(), "no plugin " + id);
				uint32_t instances = 0;
				for (const HostManager::HostStatus& host : m_hosts.hosts())
					for (const HostManager::InstanceStatus& instance : host.instances)
						if (instance.plugin == id)
							++instances;
				result["instances"] = instances;
				return result;
			});

		engine.registerCommand(
			{"plugins.setHidden", 1,
				"Hides a plugin from all collections, or shows it again (reference manual p. 1005): a hidden plugin "
				"stays out of the plugin selectors, grayed out in the collections. Emits plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false},
					{"required", Json::array({"plugin", "hidden"})},
					{"properties", {{"plugin", pluginIdSchema()}, {"hidden", {{"type", "boolean"}}}}}},
				Json{{"type", "object"}, {"properties", {{"plugin", pluginSchema()}}},
					{"required", Json::array({"plugin"})}, {"additionalProperties", false}},
				false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string& id = parameters.at("plugin").get<std::string>();
				const bool hidden = parameters.at("hidden").get<bool>();
				require(!entry(id).is_null(), "no plugin " + id);
				m_engine.modifySetting(context, g_hiddenKey,
					[&id, hidden](const Json& current)
					{
						Json list = current.is_array() ? current : Json::array();
						list.erase(std::remove(list.begin(), list.end(), id), list.end());
						if (hidden)
							list.push_back(id);
						return list;
					});
				Json plugin = entry(id);
				context.emit("plugins.changed", {{"plugins", Json::array({plugin})}});
				return Json{{"plugin", std::move(plugin)}};
			});

		engine.registerCommand(
			{"plugins.reactivate", 1,
				"Takes plugins off the blocklist (reference manual pp. 1005-1006): each must be on it. The plugin "
				"scan (#66) then rescans them; until it does, they stay unknown to plugin.insert. Emits "
				"plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"plugins"})},
					{"properties", {{"plugins", {{"type", "array"}, {"minItems", 1}, {"items", pluginIdSchema()}}}}}},
				Json{{"type", "object"},
					{"properties", {{"reactivated", {{"type", "array"}, {"items", {{"type", "string"}}}}}}},
					{"required", Json::array({"reactivated"})}, {"additionalProperties", false}},
				false},
			[this](CommandContext& context)
			{
				const std::vector<std::string> ids = context.parameters().at("plugins").get<std::vector<std::string>>();
				const std::vector<std::string> blocked = blocklisted(m_store.value(g_blocklistKey));
				for (const std::string& id : ids)
					require(std::find(blocked.begin(), blocked.end(), id) != blocked.end(),
						"plugin " + id + " is not on the blocklist");
				m_engine.modifySetting(context, g_blocklistKey,
					[&ids](const Json& current)
					{
						Json list = current.is_array() ? current : Json::array();
						list.erase(std::remove_if(list.begin(), list.end(),
									   [&ids](const Json& entry)
									   {
										   return std::find(ids.begin(), ids.end(),
													  entry.at("id").get<std::string>()) != ids.end();
									   }),
							list.end());
						return list;
					});
				Json changed = Json::array();
				for (const std::string& id : ids)
					changed.push_back({{"id", id}, {"blocklisted", false}});
				context.emit("plugins.changed", {{"plugins", std::move(changed)}});
				return Json{{"reactivated", Json(ids)}};
			});

		engine.registerCommand(
			{"plugins.collectionAdd", 1,
				"Creates a plug-in collection (reference manual pp. 1002-1004): empty, with every known plugin "
				"(all: true), or with another collection's entries (copy: its name, \"Default\" for the default "
				"one). Emits plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"name"})},
					{"properties",
						{{"name", {{"type", "string"}, {"minLength", 1}}},
							{"copy", {{"type", "string"}, {"minLength", 1}}}, {"all", {{"type", "boolean"}}}}}},
				stateSchema(), false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string& name = parameters.at("name").get<std::string>();
				const bool hasCopy = parameters.contains("copy");
				const bool hasAll = parameters.contains("all");
				require(!hasCopy || !hasAll, "copy and all exclude each other");
				return setCollections(context,
					[this, &name, &parameters, hasCopy, hasAll](Json& value)
					{
						Json& collections = value.at("collections");
						require(name != g_defaultCollection && !collections.contains(name),
							"collection " + name + " exists already");
						Json entries = Json::array();
						if (hasAll)
						{
							entries = defaultEntries();
						}
						else if (hasCopy)
						{
							const std::string& source = parameters.at("copy").get<std::string>();
							if (source == g_defaultCollection && !collections.contains(source))
							{
								entries = defaultEntries();
							}
							else
							{
								require(collections.contains(source), "no collection " + source);
								entries = collections.at(source);
							}
						}
						collections[name] = std::move(entries);
						return value;
					});
			});

		engine.registerCommand(
			{"plugins.collectionRemove", 1,
				"Deletes a plug-in collection, except the Default one (reference manual p. 1002). If it was the "
				"active one, the Default becomes active. Emits plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"name"})},
					{"properties", {{"name", {{"type", "string"}, {"minLength", 1}}}}}},
				stateSchema(), false},
			[this](CommandContext& context)
			{
				const std::string& name = context.parameters().at("name").get<std::string>();
				return setCollections(context,
					[&name](Json& value)
					{
						Json& collections = value.at("collections");
						require(name != g_defaultCollection, "the Default collection stays");
						require(collections.contains(name), "no collection " + name);
						collections.erase(name);
						if (value.at("active") == name)
							value["active"] = g_defaultCollection;
						return value;
					});
			});

		engine.registerCommand(
			{"plugins.collectionRename", 1,
				"Renames a plug-in collection, except the Default one (reference manual p. 1003). Emits "
				"plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false},
					{"required", Json::array({"name", "newName"})},
					{"properties",
						{{"name", {{"type", "string"}, {"minLength", 1}}},
							{"newName", {{"type", "string"}, {"minLength", 1}}}}}},
				stateSchema(), false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string& name = parameters.at("name").get<std::string>();
				const std::string& newName = parameters.at("newName").get<std::string>();
				return setCollections(context,
					[&](Json& value)
					{
						Json& collections = value.at("collections");
						require(name != g_defaultCollection, "the Default collection keeps its name");
						require(collections.contains(name), "no collection " + name);
						require(newName != g_defaultCollection && !collections.contains(newName),
							"collection " + newName + " exists already");
						Json entries = std::move(collections.at(name));
						collections.erase(name);
						collections[newName] = std::move(entries);
						if (value.at("active") == name)
							value["active"] = newName;
						return value;
					});
			});

		engine.registerCommand(
			{"plugins.collectionActivate", 1,
				"Activates a plug-in collection (reference manual pp. 999, 1002): only the active collection's "
				"plugins are shown in the plugin selectors. Emits plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"name"})},
					{"properties", {{"name", {{"type", "string"}, {"minLength", 1}}}}}},
				stateSchema(), false},
			[this](CommandContext& context)
			{
				const std::string& name = context.parameters().at("name").get<std::string>();
				return setCollections(context,
					[&name](Json& value)
					{
						const Json& collections = value.at("collections");
						require(name == g_defaultCollection || collections.contains(name), "no collection " + name);
						value["active"] = name;
						return value;
					});
			});

		engine.registerCommand(
			{"plugins.collectionSetEntries", 1,
				"Sets a plug-in collection's entries (reference manual pp. 1002-1004): its whole ordered list, of "
				"plug-ins, folders of plug-ins and separators, as the window's drag and drop leaves them. Plugin ids "
				"the engine doesn't know stay, grayed out. Emits plugins.changed.",
				Json{{"type", "object"}, {"additionalProperties", false},
					{"required", Json::array({"name", "entries"})},
					{"properties",
						{{"name", {{"type", "string"}, {"minLength", 1}}},
							{"entries", {{"type", "array"}, {"items", entrySchema()}}}}}},
				stateSchema(), false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string& name = parameters.at("name").get<std::string>();
				const Json& entries = parameters.at("entries");
				for (const Json& entry : entries)
					checkEntry(entry);
				return setCollections(context,
					[&](Json& value)
					{
						Json& collections = value.at("collections");
						require(name == g_defaultCollection || collections.contains(name), "no collection " + name);
						collections[name] = entries;
						return value;
					});
			});
	}
}
