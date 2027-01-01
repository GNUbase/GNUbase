// SPDX-License-Identifier: GPL-3.0-or-later
// The Plug-in Manager window (#117, docs/features/plugin-manager.md, reference manual pp. 999-1006), driven with
// ui::Automation as MCP's UI tools drive it: Studio > Plug-in Manager, the lists per kind with search and information,
// hiding, the collections pane and the Blocklist tab, all through the engine's plugins.* commands.
#include "engine/plugins/hostmanager.h"
#include "plugin/remote/proxy.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// CMake passes the tests' host's full path; the fallback only serves tools that compile this file on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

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

	void click(test::UiApp& app, const std::string& selector, const std::vector<std::string>& modifiers = {})
	{
		INFO(selector);
		REQUIRE(app.waitUntil([&app, &selector] { return shown(app, selector); }));
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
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

	// The value of the kind's list's row that shows the plugin, once the list has it.
	std::string rowOf(test::UiApp& app, const std::string& name, const std::string& kind = "effect")
	{
		std::string value;
		REQUIRE(app.waitUntil(
			[&]
			{
				for (const Json& row : elements(app, "#pm-rows-" + kind + " tr"))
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

	// The entries of the active effect collection, short: "eq" for builtin:eq, "-" for a separator, and a folder with
	// its plugins in parentheses, "F(gate limiter)".
	std::string entriesOf(test::UiApp& app, const std::string& name)
	{
		const auto brief = [](const Json& id)
		{
			const auto text = id.get<std::string>();
			return text.substr(text.find(':') + 1);
		};
		std::string text;
		const Json found = collection(app, "effect", name);
		for (const Json& entry : found.at("entries"))
		{
			text += text.empty() ? "" : " ";
			if (entry.at("type") == "separator")
			{
				text += "-";
			}
			else if (entry.at("type") == "plugin")
			{
				text += brief(entry.at("id"));
			}
			else
			{
				text += entry.at("name").get<std::string>() + "(";
				for (const Json& id : entry.at("plugins"))
					text += (text.back() == '(' ? "" : " ") + brief(id);
				text += ")";
			}
		}
		return text;
	}

	// Brings an element of a scrolled list into the list's view, as a user scrolls it there: the UI tools scroll a
	// target their point would miss into view first, so moving the mouse to it scrolls the list to show it. A row
	// below the visible part of its list has no box the press could land in until then.
	void intoView(test::UiApp& app, const std::string& selector)
	{
		app.ui().move(std::nullopt, {selector, 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Where in an element: 0 at its top, 1 at its bottom.
	ui::Point inside(test::UiApp& app, const std::string& selector, double height)
	{
		const Json found = elements(app, selector);
		REQUIRE(found.size() == 1);
		const Json box = found[0].at("box");
		return {static_cast<int>(box.at("x").get<double>() + (box.at("width").get<double>() / 2.0)),
			static_cast<int>(box.at("y").get<double>() + (box.at("height").get<double>() * height))};
	}

	// Drags a row onto a height of another element, both scrolled into view first.
	void dragTo(test::UiApp& app, const std::string& from, const std::string& to, double height)
	{
		INFO(from << " to " << to << " at " << height);
		intoView(app, from);
		intoView(app, to);
		app.ui().drag(std::nullopt, {"", 0, inside(app, from, 0.5)}, {"", 0, inside(app, to, height)});
		app.shell().step(std::chrono::milliseconds(0));
	}

	void type(test::UiApp& app, const std::string& selector, const std::string& value)
	{
		click(app, selector);
		app.ui().key(std::nullopt, "Ctrl+A");
		app.ui().text(std::nullopt, value);
	}

#ifndef GNUBASE_NO_TEST_PLUGINS
	std::string lower(std::string text)
	{
		std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
		return text;
	}

	// Searches for the plugin by its name, waits until the list is filtered, and selects its row.
	void select(test::UiApp& app, const std::string& name, const std::string& kind = "effect")
	{
		type(app, "#pm-search", name);
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json rows = elements(app, "#pm-rows-" + kind + " tr");
				return !rows.empty() &&
					std::all_of(rows.begin(), rows.end(), [&](const Json& row)
						{ return lower(row.value("text", std::string())).find(lower(name)) != std::string::npos; });
			}));
		click(app, "#pm-rows-" + kind + " tr[value=\"" + rowOf(app, name, kind) + "\"]");
	}

	// The texts of the cells of the row that shows the plugin; empty while the list doesn't show it.
	std::vector<std::string> cellsOf(test::UiApp& app, const std::string& name, const std::string& kind = "effect")
	{
		std::string row;
		for (const Json& each : elements(app, "#pm-rows-" + kind + " tr"))
			if (each.value("text", std::string()).rfind(name, 0) == 0)
				row = each.at("attributes").value("value", std::string());
		std::vector<std::string> texts;
		std::string cells = "#pm-rows-" + kind + " tr[value=\"";
		cells += row + "\"] td";
		if (!row.empty())
			for (const Json& cell : elements(app, cells))
				texts.push_back(cell.value("text", std::string()));
		return texts;
	}

	// Whether the plugin's row shows Hidden in its last cell.
	bool listedHidden(test::UiApp& app, const std::string& name, const std::string& kind = "effect")
	{
		const std::vector<std::string> cells = cellsOf(app, name, kind);
		return !cells.empty() && cells.back().find("Hidden") != std::string::npos;
	}

	// Picks the option of a drop-down list with the keys, as a user does.
	void choose(test::UiApp& app, const std::string& selector, const std::string& value)
	{
		const Json options = test::selectOptions(app, selector);
		const auto found = std::find_if(
			options.begin(), options.end(), [&value](const Json& option) { return option.at("value") == value; });
		REQUIRE(found != options.end());
		const auto selected = std::find_if(
			options.begin(), options.end(), [](const Json& option) { return option.at("selected").get<bool>(); });
		REQUIRE(selected != options.end());
		click(app, selector);
		for (auto it = selected; it != found; it += found > selected ? 1 : -1)
			app.ui().key(std::nullopt, found > selected ? "Down" : "Up");
		click(app, selector);
	}

	// The ids of the plugins in a folder of the collection, by the folder's name.
	Json folderOf(test::UiApp& app, const std::string& kind, const std::string& name, const std::string& folder)
	{
		const Json entries = collection(app, kind, name).at("entries");
		for (const Json& entry : entries)
			if (entry.value("type", std::string()) == "folder" && entry.at("name") == folder)
				return entry.at("plugins");
		return nullptr;
	}

	using Loaded = std::vector<std::unique_ptr<plugin::remote::RemotePlugin>>;

	// Loads the test gain effect and the test synth through the tests' plugin host, while the window is open, and
	// waits until the window lists the gain.
	Loaded loadTestPlugins(test::UiApp& app)
	{
		Loaded loaded;
		app.engine().pluginHosts().setLaunchTimeout(std::chrono::seconds(60)); // on a loaded machine
		loaded.push_back(app.engine().pluginHosts().load({"test:gain", "", "GNUbase"}).get());
		loaded.push_back(app.engine().pluginHosts().load({"test:synth", "", "GNUbase"}).get());
		const std::string gain = known(app, "test:gain").at("name").get<std::string>();
		REQUIRE(app.waitUntil([&] { return !cellsOf(app, gain).empty(); }));
		return loaded;
	}
#endif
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

TEST_CASE("the Plug-in Manager's collections take plugins, folders and separators by drag and drop", "[ui]")
{
	// CI's Linux runner opens the window at 1024 x 768: the lists are shorter than the rows of all the effects, so
	// the test scrolls each row into view before it presses it.
	test::UiApp app{{1024, 768}};
	app.call("plugins.collectionAdd", {{"kind", "effect"}, {"name", "Mine"}});
	app.call("plugins.collectionSetEntries",
		{{"kind", "effect"}, {"name", "Mine"},
			{"entries",
				Json::array({{{"type", "plugin"}, {"id", "builtin:eq"}},
					{{"type", "folder"}, {"name", "F"}, {"plugins", Json::array({"builtin:gate"})}},
					{{"type", "separator"}}})}});
	open(app);
	const auto row = [](const std::string& value) { return "#pm-entries listitem[value=\"" + value + "\"]"; };
	const auto becomes = [&app](const std::string& entries)
	{
		const bool stored = app.waitUntil([&] { return entriesOf(app, "Mine") == entries; });
		INFO(entriesOf(app, "Mine"));
		CHECK(stored);
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto listRow = [&app](const std::string& id)
	{ return "#pm-rows-effect tr[value=\"" + rowOf(app, known(app, id).at("name").get<std::string>()) + "\"]"; };

	// The Default collection takes nothing.
	const Json before = collection(app, "effect", "Default");
	dragTo(app, listRow("builtin:limiter"), row("1"), 0.9);
	CHECK(collection(app, "effect", "Default") == before);

	app.call("plugins.collectionActivate", {{"kind", "effect"}, {"name", "Mine"}});
	REQUIRE(app.waitUntil([&] { return elements(app, "#pm-entries listitem").size() == 4; }));
	app.shell().step(std::chrono::milliseconds(0));

	// A plugin of the list, into the folder, and selected ones together before the first entry; the row under the
	// mouse shows meanwhile where the drop goes.
	intoView(app, listRow("builtin:limiter"));
	const ui::Point from = inside(app, listRow("builtin:limiter"), 0.5);
	app.ui().press(std::nullopt, {"", 0, from}, ui::MouseButton::Left);
	app.ui().move(std::nullopt, {"", 0, ui::Point{from.x + 20, from.y}});
	app.ui().move(std::nullopt, {"", 0, inside(app, row("2"), 0.1)});
	CHECK(elements(app, row("2") + ".drop-before").size() == 1);
	app.ui().move(std::nullopt, {"", 0, inside(app, row("1"), 0.9)});
	CHECK(elements(app, row("1") + ".drop-after").size() == 1);
	CHECK(elements(app, row("2") + ".drop-before").empty());
	app.ui().move(std::nullopt, {"", 0, inside(app, row("2"), 0.7)});
	CHECK(elements(app, row("2") + ".drop-into").size() == 1);
	app.ui().release(std::nullopt, {"", 0, inside(app, row("2"), 0.7)}, ui::MouseButton::Left);
	becomes("eq F(gate limiter) -");
	click(app, listRow("builtin:compressor"));
	click(app, listRow("builtin:reverb"), {"ctrl"});
	dragTo(app, listRow("builtin:reverb"), row("1"), 0.2);
	becomes("compressor reverb eq F(gate limiter) -");

	// Entries: below the last row they go to the end, a plugin out of the folder and into it before another, and one
	// that the collection has already moves.
	dragTo(app, row("1"), "#pm-entries", 0.95);
	becomes("reverb eq F(gate limiter) - compressor");
	dragTo(app, row("3.2"), row("2"), 0.8);
	becomes("reverb eq limiter F(gate) - compressor");
	dragTo(app, row("1"), row("4.1"), 0.2);
	becomes("eq limiter F(reverb gate) - compressor");
	dragTo(app, listRow("builtin:eq"), row("3.1"), 0.8);
	becomes("limiter F(reverb eq gate) - compressor");

	// A folder and a separator move, but never into a folder, and a folder takes its plugins with it.
	dragTo(app, row("3"), row("2"), 0.7);
	becomes("limiter F(reverb eq gate) - compressor");
	dragTo(app, row("3"), row("1"), 0.2);
	becomes("- limiter F(reverb eq gate) compressor");
	click(app, row("3"));
	click(app, row("3.1"), {"ctrl"});
	dragTo(app, row("3"), row("2"), 0.2);
	becomes("- F(reverb eq gate) limiter compressor");
	dragTo(app, row("2"), row("2.2"), 0.8); // onto itself
	becomes("- F(reverb eq gate) limiter compressor");
}

TEST_CASE("the Plug-in Manager sorts the Default collection and removes unavailable plug-ins", "[ui]")
{
	test::UiApp app{{1280, 1000}};
	app.call("plugins.collectionAdd", {{"kind", "effect"}, {"name", "Mine"}});
	app.call("plugins.collectionSetEntries",
		{{"kind", "effect"}, {"name", "Mine"},
			{"entries",
				Json::array({{{"type", "plugin"}, {"id", "clap:gone"}}, {{"type", "plugin"}, {"id", "builtin:eq"}}})}});
	open(app);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#pm-entries listitem").empty(); }));

	const auto firstRow = [&app] { return text(app, "#pm-entries listitem[value=\"1\"]"); };
	click(app, "#pm-sort-vendor");
	REQUIRE(app.waitUntil([&] { return firstRow() == "GNUbase"; }));
	click(app, "#pm-sort-category");
	REQUIRE(app.waitUntil([&] { return firstRow() == "Compressor"; }));
	CHECK(text(app, "#pm-entries listitem[value=\"1.1\"]") == "Compressor");

	click(app, "#pm-cleanup");
	REQUIRE(app.waitUntil([&] { return entriesOf(app, "Mine") == "eq"; }));
	CHECK(app.waitUntil([&] { return text(app, "#pm-message") == "Unavailable plug-ins removed: 1"; }));

	// Only the Default collection is sorted.
	app.call("plugins.collectionActivate", {{"kind", "effect"}, {"name", "Mine"}});
	REQUIRE(app.waitUntil([&] { return disabled(app, "#pm-sort-vendor"); }));
	CHECK(disabled(app, "#pm-sort-category"));
}

TEST_CASE("the Plug-in Manager saves the plug-in report into the file chosen", "[ui]")
{
	test::UiApp app{{1280, 1000}};
	const test::TempDir dir;
	open(app);
	click(app, "#pm-report");
	REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Save);
	app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {dir.path() / "report"});
	const std::filesystem::path file = dir.path() / "report.txt";
	REQUIRE(app.waitUntil([&] { return std::filesystem::exists(file); }));
	std::ifstream in(file, std::ios::binary);
	CHECK(std::string(std::istreambuf_iterator<char>(in), {}) == app.call("plugins.report").at("text"));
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

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("the Plug-in Manager's display options choose the plugins listed", "[ui]")
{
	test::UiApp app{{1280, 1000}};
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	open(app);
	const Loaded loaded = loadTestPlugins(app);
	const auto names = [&app]
	{
		std::vector<std::string> found;
		for (const Json& cell : elements(app, "#pm-rows-effect tr td:first-child"))
			found.push_back(cell.value("text", std::string()));
		return found;
	};
	const auto name = [&app](const std::string& id) { return known(app, id).at("name").get<std::string>(); };
	const std::vector<std::string> all = names();
	REQUIRE(all.size() > 2);

	// Those that support 64-bit float processing: of these, only the test gain; the information says so too.
	choose(app, "#pm-display", "doublePrecision");
	CHECK(app.waitUntil([&] { return names() == std::vector<std::string>{name("test:gain")}; }));
	click(app, "#pm-rows-effect tr");
	CHECK(app.waitUntil([&] { return text(app, "#pm-info-precision") == "Supported"; }));

	// Those used in the project, also as it changes.
	choose(app, "#pm-display", "inProject");
	CHECK(app.waitUntil([&] { return names().empty(); }));
	const uint64_t channel = app.call("track.add", {{"type", "audio"}}).at("track").at("channel").get<uint64_t>();
	app.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}});
	CHECK(app.waitUntil([&] { return names() == std::vector<std::string>{name("builtin:eq")}; }));

	// Also what changed while another option was chosen.
	choose(app, "#pm-display", "all");
	CHECK(app.waitUntil([&] { return names() == all; }));
	const Json gate = app.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gate"}}).at("slot").at("id");
	choose(app, "#pm-display", "inProject");
	std::vector<std::string> used = {name("builtin:eq"), name("builtin:gate")};
	std::sort(used.begin(), used.end());
	CHECK(app.waitUntil([&] { return names() == used; }));
	choose(app, "#pm-display", "all");
	CHECK(app.waitUntil([&] { return names() == all; }));
	app.call("plugin.remove", {{"slot", gate}});
	choose(app, "#pm-display", "inProject");
	CHECK(app.waitUntil([&] { return names() == std::vector<std::string>{name("builtin:eq")}; }));

	// Those not in the active collection: none while that is the Default one, which has them all.
	choose(app, "#pm-display", "notActive");
	CHECK(app.waitUntil([&] { return names().empty(); }));
	app.call("plugins.collectionAdd", {{"kind", "effect"}, {"name", "Mine"}});
	app.call("plugins.collectionSetEntries",
		{{"kind", "effect"}, {"name", "Mine"}, {"entries", Json::array({{{"type", "plugin"}, {"id", "builtin:eq"}}})}});
	app.call("plugins.collectionActivate", {{"kind", "effect"}, {"name", "Mine"}});
	std::vector<std::string> others = all;
	others.erase(std::remove(others.begin(), others.end(), name("builtin:eq")), others.end());
	CHECK(app.waitUntil([&] { return names() == others; }));

	choose(app, "#pm-display", "all");
	CHECK(app.waitUntil([&] { return names() == all; }));
}

TEST_CASE("the Plug-in Manager lists the test plugins with their vendor, format and version", "[ui]")
{
	test::UiApp app{{1280, 900}};
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	open(app);
	const Loaded loaded = loadTestPlugins(app);

	// The gain is an effect, the synth an instrument, each on its own tab.
	const Json gain = known(app, "test:gain");
	const Json synth = known(app, "test:synth");
	const auto cells = [](const Json& plugin)
	{
		return std::vector<std::string>{plugin.at("name").get<std::string>(), plugin.at("vendor").get<std::string>(),
			plugin.at("format").get<std::string>(), plugin.at("version").get<std::string>(), ""};
	};
	CHECK(cellsOf(app, gain.at("name").get<std::string>()) == cells(gain));
	CHECK(gain.at("vendor") == "GNUbase");
	CHECK(gain.at("format") == "test");
	click(app, "#pm-tab-instrument");
	REQUIRE(app.waitUntil([&] { return !cellsOf(app, synth.at("name").get<std::string>(), "instrument").empty(); }));
	CHECK(cellsOf(app, synth.at("name").get<std::string>(), "instrument") == cells(synth));

	// The information shows the running instance, and Hide hides the plugin.
	select(app, synth.at("name").get<std::string>(), "instrument");
	REQUIRE(app.waitUntil([&] { return text(app, "#pm-info-name") == synth.at("name").get<std::string>(); }));
	CHECK(text(app, "#pm-info-vendor") == "GNUbase");
	CHECK(text(app, "#pm-info-format") == "test");
	CHECK(text(app, "#pm-info-version") == synth.at("version").get<std::string>());
	CHECK(text(app, "#pm-info-instances") == "1");
	click(app, "#pm-hide");
	REQUIRE(app.waitUntil([&] { return known(app, "test:synth").at("hidden").get<bool>(); }));
	CHECK(!known(app, "test:gain").at("hidden").get<bool>());
	REQUIRE(app.waitUntil([&] { return listedHidden(app, synth.at("name").get<std::string>(), "instrument"); }));
}

TEST_CASE("the Plug-in Manager keeps the selected plugin through a sort, a search and a reload", "[ui]")
{
	test::UiApp app{{1280, 900}};
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	open(app);
	const Loaded loaded = loadTestPlugins(app);
	const std::string gain = known(app, "test:gain").at("name").get<std::string>();

	const auto selectedRow = [&]
	{
		const Json rows = elements(app, "#pm-rows-effect tr.selected");
		REQUIRE(rows.size() == 1);
		return rows[0].at("attributes").value("value", std::string());
	};

	click(app, "#pm-rows-effect tr[value=\"" + rowOf(app, gain) + "\"]");
	REQUIRE(app.waitUntil([&] { return text(app, "#pm-info-name") == gain; }));
	const std::string before = rowOf(app, gain);

	// A click on a column head sorts by it: the gain moves, and stays selected.
	click(app, "#pm-head-effect-format");
	const std::string sorted = rowOf(app, gain);
	REQUIRE(sorted != before);
	CHECK(selectedRow() == sorted);
	CHECK(text(app, "#pm-info-name") == gain);

	// A reload from plugins.changed (another plugin is hidden) leaves the selection on the gain.
	const std::string limiter = known(app, "builtin:limiter").at("name").get<std::string>();
	app.call("plugins.setHidden", {{"plugin", "builtin:limiter"}, {"hidden", true}});
	REQUIRE(app.waitUntil([&] { return listedHidden(app, limiter); }));
	CHECK(selectedRow() == rowOf(app, gain));
	CHECK(text(app, "#pm-info-name") == gain);
	app.call("plugins.setHidden", {{"plugin", "builtin:limiter"}, {"hidden", false}});
	REQUIRE(app.waitUntil([&] { return !listedHidden(app, limiter); }));

	// A search that narrows the list moves it again.
	type(app, "#pm-search", gain);
	REQUIRE(app.waitUntil([&] { return elements(app, "#pm-rows-effect tr").size() == 1; }));
	CHECK(selectedRow() == rowOf(app, gain));
	CHECK(text(app, "#pm-info-name") == gain);

	// Hide hides the plugin that is selected, not the one that took its place in the list.
	click(app, "#pm-hide");
	REQUIRE(app.waitUntil([&] { return known(app, "test:gain").at("hidden").get<bool>(); }));
	CHECK(!known(app, "builtin:limiter").at("hidden").get<bool>());
	CHECK(!known(app, "test:synth").at("hidden").get<bool>());
}

TEST_CASE("the Plug-in Manager's collections pane chooses, fills and empties collections of test plugins", "[ui]")
{
	test::UiApp app{{1280, 900}};
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	open(app);
	const Loaded loaded = loadTestPlugins(app);
	const std::string gain = known(app, "test:gain").at("name").get<std::string>();
	const std::string limiter = known(app, "builtin:limiter").at("name").get<std::string>();
	const std::string eq = known(app, "builtin:eq").at("name").get<std::string>();
	const auto active = [&] { return app.call("plugins.get").at("collections").at("effect").at("activeCollection"); };

	// Add All Plug-ins makes a collection of every plugin of the kind, Copy Collection a copy of the active one.
	type(app, "#pm-name", "Everything");
	click(app, "#pm-add-all");
	REQUIRE(app.waitUntil([&] { return active() == "Everything"; }));
	CHECK(holds(collection(app, "effect", "Everything"), "test:gain"));
	CHECK(holds(collection(app, "effect", "Everything"), "builtin:limiter"));
	type(app, "#pm-name", "Duplicate");
	click(app, "#pm-add-copy");
	REQUIRE(app.waitUntil([&] { return active() == "Duplicate"; }));
	CHECK(
		collection(app, "effect", "Duplicate").at("entries") == collection(app, "effect", "Everything").at("entries"));

	// Choosing a collection in the selector activates it and shows its entries.
	choose(app, "#pm-collection", "Default");
	REQUIRE(app.waitUntil([&] { return active() == "Default"; }));
	CHECK(disabled(app, "#pm-add-selected"));
	choose(app, "#pm-collection", "Everything");
	REQUIRE(app.waitUntil([&] { return active() == "Everything"; }));
	REQUIRE(app.waitUntil([&] { return !disabled(app, "#pm-add-selected"); }));

	// Add Selected goes into the selected folder: two plugins into the first, one into the second.
	type(app, "#pm-name", "Mine");
	click(app, "#pm-add-empty");
	REQUIRE(app.waitUntil([&] { return active() == "Mine"; }));
	for (const std::string folder : {"First", "Second"})
	{
		type(app, "#pm-name", folder);
		click(app, "#pm-folder");
	}
	REQUIRE(app.waitUntil([&] { return elements(app, "#pm-entries listitem").size() == 2; }));
	click(app, "#pm-entries listitem[value=\"1\"]");
	select(app, gain);
	click(app, "#pm-add-selected");
	REQUIRE(app.waitUntil([&] { return folderOf(app, "effect", "Mine", "First").size() == 1; }));
	select(app, limiter);
	click(app, "#pm-add-selected");
	REQUIRE(app.waitUntil([&] { return folderOf(app, "effect", "Mine", "First").size() == 2; }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#pm-entries listitem").size() == 4; }));
	click(app, "#pm-entries listitem[value=\"2\"]");
	select(app, eq);
	click(app, "#pm-add-selected");
	REQUIRE(app.waitUntil([&] { return folderOf(app, "effect", "Mine", "Second").size() == 1; }));
	CHECK(folderOf(app, "effect", "Mine", "First") == Json::array({"test:gain", "builtin:limiter"}));
	CHECK(folderOf(app, "effect", "Mine", "Second") == Json::array({"builtin:eq"}));

	// Remove takes plugins out of both folders at once, and leaves the others where they are.
	REQUIRE(app.waitUntil([&] { return elements(app, "#pm-entries listitem").size() == 5; }));
	click(app, "#pm-entries listitem[value=\"1.2\"]");
	click(app, "#pm-entries listitem[value=\"2.1\"]", {"ctrl"});
	click(app, "#pm-remove");
	REQUIRE(app.waitUntil([&] { return folderOf(app, "effect", "Mine", "Second").empty(); }));
	CHECK(folderOf(app, "effect", "Mine", "First") == Json::array({"test:gain"}));
}

TEST_CASE("the Plug-in Manager reactivates a blocklisted test plugin and shows or hides the information", "[ui]")
{
	test::UiApp app{{1280, 900}};
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	open(app);
	const Loaded loaded = loadTestPlugins(app);
	const std::string gain = known(app, "test:gain").at("name").get<std::string>();

	// Show Plug-in Information off takes the information away, on brings it back.
	REQUIRE(shown(app, "#pm-info"));
	click(app, "#pm-show-info");
	REQUIRE(app.waitUntil([&] { return !shown(app, "#pm-info"); }));
	click(app, "#pm-show-info");
	REQUIRE(app.waitUntil([&] { return shown(app, "#pm-info"); }));

	// A blocklisted plugin leaves the Effects tab for the Blocklist tab, and Reactivate brings it back.
	app.call("settings.set",
		{{"key", "plugins.blocklist"}, {"value", Json::array({{{"id", "test:gain"}, {"path", "gain.test"}}})}});
	app.call("plugins.setHidden", {{"plugin", "builtin:limiter"}, {"hidden", true}}); // the window follows this
	REQUIRE(app.waitUntil([&] { return elements(app, "#pm-blocklist-rows tr").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return cellsOf(app, gain).empty(); }));
	click(app, "#pm-tab-blocklist");
	CHECK(text(app, "#pm-blocklist-rows tr").find("test:gain") != std::string::npos);
	click(app, "#pm-blocklist-rows tr");
	REQUIRE(app.waitUntil([&] { return !disabled(app, "#pm-reactivate"); }));
	click(app, "#pm-reactivate");
	REQUIRE(app.waitUntil([&] { return app.call("plugins.get").at("blocklist").empty(); }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#pm-blocklist-rows tr").empty(); }));
	CHECK(!known(app, "test:gain").at("blocklisted").get<bool>());
	click(app, "#pm-tab-effect");
	REQUIRE(app.waitUntil([&] { return !cellsOf(app, gain).empty(); }));
}
#endif
