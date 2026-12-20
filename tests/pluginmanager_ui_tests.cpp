// SPDX-License-Identifier: GPL-3.0-or-later
// The Plug-in Manager window (#117, docs/features/plugin-manager.md, reference manual pp. 999-1006), driven with
// ui::Automation as MCP's UI tools drive it: Studio > Plug-in Manager, the lists per kind with search and information,
// hiding, the collections pane and the Blocklist tab, all through the engine's plugins.* commands.
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	bool shown(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		return !found.empty() && found[0].value("visible", false);
	}

	void click(test::UiApp& app, const std::string& selector)
	{
		INFO(selector);
		REQUIRE(app.waitUntil([&app, &selector] { return shown(app, selector); }));
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	std::string text(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		return found.empty() ? std::string() : found[0].value("text", std::string());
	}

	bool disabled(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		REQUIRE(found.size() == 1);
		return found[0].value("attributes", Json::object()).contains("disabled");
	}

	void open(test::UiApp& app)
	{
		app.appUi().showProject();
		app.setDpRatio(1.0F);
		click(app, "#menu-bar button[menu=studio-menu]");
		click(app, "menuitem[command=\"window.pluginManager\"]");
		REQUIRE(app.waitUntil([&] { return shown(app, "#plugin-manager-dialog"); }));
		app.shell().step(std::chrono::milliseconds(0));
	}

	Json known(test::UiApp& app, const std::string& id)
	{
		const Json state = app.call("plugins.get");
		for (const Json& each : state.at("plugins"))
			if (each.at("id") == id)
				return each;
		FAIL("no plugin " << id);
	}

	// The value of the effects list's row that shows the plugin, once the list has it.
	std::string rowOf(test::UiApp& app, const std::string& name)
	{
		std::string value;
		REQUIRE(app.waitUntil(
			[&]
			{
				for (const Json& row : elements(app, "#pm-rows-effect tr"))
					if (row.value("text", std::string()).rfind(name, 0) == 0)
						value = row.at("attributes").value("value", std::string());
				return !value.empty();
			}));
		return value;
	}

	// The collection of the kind in plugins.get.
	Json collection(test::UiApp& app, const std::string& kind, const std::string& name)
	{
		const Json state = app.call("plugins.get");
		for (const Json& each : state.at("collections").at(kind).at("collections"))
			if (each.at("name") == name)
				return each;
		return nullptr;
	}

	bool holds(const Json& collection, const std::string& id)
	{
		return !collection.is_null() &&
			std::any_of(collection.at("entries").begin(), collection.at("entries").end(),
				[&](const Json& entry) { return entry.value("id", std::string()) == id; });
	}

	void type(test::UiApp& app, const std::string& selector, const std::string& value)
	{
		click(app, selector);
		app.ui().key(std::nullopt, "Ctrl+A");
		app.ui().text(std::nullopt, value);
	}
}

TEST_CASE("Studio > Plug-in Manager lists, searches and hides the known plugins", "[ui]")
{
	test::UiApp app{{1280, 900}};
	open(app);

	// The Effects tab lists every known, not blocklisted effect.
	std::size_t effects = 0;
	const Json state = app.call("plugins.get");
	for (const Json& each : state.at("plugins"))
		effects += each.at("kind") == "effect" && !each.at("blocklisted").get<bool>() ? 1 : 0;
	REQUIRE(effects > 1);
	REQUIRE(app.waitUntil([&] { return elements(app, "#pm-rows-effect tr").size() == effects; }));

	// The search field keeps the plugins whose names contain what was typed.
	const std::string name = known(app, "builtin:limiter").at("name").get<std::string>();
	type(app, "#pm-search", name);
	REQUIRE(app.waitUntil([&] { return elements(app, "#pm-rows-effect tr").size() < effects; }));
	const std::string row = rowOf(app, name);

	// Selecting a row shows the plugin's information.
	click(app, "#pm-rows-effect tr[value=\"" + row + "\"]");
	REQUIRE(app.waitUntil([&] { return text(app, "#pm-info-name") == name; }));
	CHECK(text(app, "#pm-info-instances") == "0");
	CHECK(text(app, "#pm-info-collections") == "Default");

	// Hide takes the plugin out of the selectors, and shows in the list.
	click(app, "#pm-hide");
	REQUIRE(app.waitUntil([&] { return known(app, "builtin:limiter").at("hidden").get<bool>(); }));
	REQUIRE(app.waitUntil(
		[&] { return text(app, "#pm-rows-effect tr[value=\"" + row + "\"]").find("Hidden") != std::string::npos; }));
	click(app, "#pm-hide");
	REQUIRE(app.waitUntil([&] { return !known(app, "builtin:limiter").at("hidden").get<bool>(); }));
}

TEST_CASE("the Plug-in Manager's collections pane makes, fills and removes a collection", "[ui]")
{
	test::UiApp app{{1280, 900}};
	open(app);

	// The Default collection holds every plugin and is not edited.
	REQUIRE(app.waitUntil([&] { return !elements(app, "#pm-entries listitem").empty(); }));
	CHECK(disabled(app, "#pm-add-selected"));
	CHECK(disabled(app, "#pm-delete"));

	type(app, "#pm-name", "Mine");
	click(app, "#pm-add-empty");
	REQUIRE(app.waitUntil(
		[&]
		{
			return !collection(app, "effect", "Mine").is_null() &&
				app.call("plugins.get").at("collections").at("effect").at("activeCollection") == "Mine";
		}));
	REQUIRE(
		app.waitUntil([&] { return elements(app, "#pm-entries listitem").empty() && !disabled(app, "#pm-delete"); }));

	// Add Selected puts the selected plugin in it, a folder and a separator follow, Remove takes entries out.
	const std::string name = known(app, "builtin:limiter").at("name").get<std::string>();
	click(app, "#pm-rows-effect tr[value=\"" + rowOf(app, name) + "\"]");
	click(app, "#pm-add-selected");
	REQUIRE(app.waitUntil([&] { return holds(collection(app, "effect", "Mine"), "builtin:limiter"); }));
	type(app, "#pm-name", "Dynamics");
	click(app, "#pm-folder");
	REQUIRE(app.waitUntil([&] { return collection(app, "effect", "Mine").at("entries").size() == 2; }));
	CHECK(collection(app, "effect", "Mine").at("entries").at(1).at("name") == "Dynamics");
	click(app, "#pm-separator");
	REQUIRE(app.waitUntil([&] { return collection(app, "effect", "Mine").at("entries").size() == 3; }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#pm-entries listitem").size() == 3; }));
	click(app, "#pm-entries listitem[value=\"1\"]");
	click(app, "#pm-remove");
	REQUIRE(app.waitUntil([&] { return collection(app, "effect", "Mine").at("entries").size() == 2; }));
	CHECK(!holds(collection(app, "effect", "Mine"), "builtin:limiter"));

	// Rename, then Delete Collection brings the Default back.
	type(app, "#pm-name", "Theirs");
	click(app, "#pm-rename");
	REQUIRE(app.waitUntil([&] { return !collection(app, "effect", "Theirs").is_null(); }));
	CHECK(collection(app, "effect", "Mine").is_null());
	click(app, "#pm-delete");
	REQUIRE(app.waitUntil([&] { return collection(app, "effect", "Theirs").is_null(); }));
	CHECK(app.call("plugins.get").at("collections").at("effect").at("activeCollection") == "Default");
}

TEST_CASE("the Plug-in Manager's Blocklist tab reactivates a blocklisted plugin", "[ui]")
{
	test::UiApp app{{1280, 900}};
	app.call("settings.set",
		{{"key", "plugins.blocklist"},
			{"value",
				Json::array({{{"id", "builtin:eq"}, {"path", "eq.dll"}, {"reason", "crashed during the scan"}}})}});
	open(app);

	click(app, "#pm-tab-blocklist");
	REQUIRE(app.waitUntil([&] { return elements(app, "#pm-blocklist-rows tr").size() == 1; }));
	CHECK(text(app, "#pm-blocklist-rows tr").find("crashed during the scan") != std::string::npos);
	CHECK(disabled(app, "#pm-reactivate"));

	click(app, "#pm-blocklist-rows tr");
	REQUIRE(app.waitUntil([&] { return !disabled(app, "#pm-reactivate"); }));
	click(app, "#pm-reactivate");
	REQUIRE(app.waitUntil([&] { return app.call("plugins.get").at("blocklist").empty(); }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#pm-blocklist-rows tr").empty(); }));
	CHECK(!known(app, "builtin:eq").at("blocklisted").get<bool>());
}
