// SPDX-License-Identifier: GPL-3.0-or-later
// The accessibility tree (#1921, docs/features/accessibility.md): the roles, names, states and focus that a screen
// reader gets of the widgets and of the core dialogs, and what it can do to them, through ui::Automation as MCP's
// ui_accessibility and ui_accessibility_action reach them.
#include "engine/engine.h"
#include "ui/automation.h"
#include "ui/keycommands.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	Json tree(test::UiApp& app)
	{
		return app.ui().accessibility(std::nullopt).at("window");
	}

	void collect(const Json& node, std::vector<Json>& nodes)
	{
		nodes.push_back(node);
		for (const Json& child : node.value("children", Json::array()))
			collect(child, nodes);
	}

	// The nodes of the role with the name, wherever they are.
	std::vector<Json> nodes(const Json& root, const std::string& role, const std::string& name)
	{
		std::vector<Json> all;
		collect(root, all);
		std::vector<Json> found;
		for (const Json& node : all)
			if (node.at("role") == role && node.at("name") == name)
				found.push_back(node);
		return found;
	}

	Json node(const Json& root, const std::string& role, const std::string& name)
	{
		const std::vector<Json> found = nodes(root, role, name);
		INFO(role << " " << name << " in " << root.dump(1));
		REQUIRE(found.size() == 1);
		return found.front();
	}

	void act(test::UiApp& app, const Json& node, const std::string& action)
	{
		app.ui().act(std::nullopt, node.at("id").get<uint64_t>(), action);
		app.shell().step(std::chrono::milliseconds(0));
	}

	// The names of the nodes that take the keyboard focus but have none.
	std::vector<std::string> unnamed(const Json& root)
	{
		std::vector<Json> all;
		collect(root, all);
		std::vector<std::string> found;
		for (const Json& node : all)
			if (node.value("focusable", false) && node.at("name").get<std::string>().empty())
				found.push_back(node.dump());
		return found;
	}

	Rml::ElementDocument& show(test::UiApp& app, const std::string& body)
	{
		Rml::ElementDocument* document = app.main().context().LoadDocumentFromMemory(
			"<rml><head><title>Page</title></head><body>" + body + "</body></rml>");
		REQUIRE(document != nullptr);
		document->Show();
		app.shell().step(std::chrono::milliseconds(0));
		return *document;
	}
}

TEST_CASE("the accessibility tree has the widgets' roles, names, values and states (#1921)", "[ui]")
{
	test::UiApp app({640, 480});
	show(app, R"(
		<p>Some <em>plain</em> text</p>
		<button id="b">Save <span>now</span></button>
		<button title="Undo"/>
		<button title="More" disabled>Off</button>
		<button type="toggle" checked>Cycle</button>
		<label for="c">Keep open</label><input type="checkbox" id="c" checked/>
		<div class="field"><span class="label">Count</span><valuefield value="3" min="1" max="9" decimals="0" unit=" x"/></div>
		<div><span>Name</span><input type="text" value="Drums"/></div>
		<div><input type="radio" name="r"/><span>Left</span></div>
		<label>Format<select><option value="a">Mono</option><option value="b" selected>Stereo</option></select></label>
		<knob title="Pan" value="0.25" min="-1" max="1"/>
		<listview title="Tracks" value="2">
			<listitem value="1" level="0" expanded>Folder</listitem>
			<listitem value="2" level="1" class="selected">Bass <button>M</button></listitem>
		</listview>
		<listview title="Files"><table><thead><tr><td>Name</td><td>Size</td></tr></thead><tbody><tr value="x"><td>One</td><td>Two</td></tr></tbody></table></listview>
		<div style="display: none">Hidden <button>Gone</button></div>
		<button menu="m">Options</button>
		<menu id="m"><menuitem type="toggle" checked>Snap <span class="menu-keys">J</span></menuitem></menu>)");
	Json root = tree(app);
	CHECK(root.at("role") == "window");
	CHECK(root.at("name") == "Page");
	CHECK(root.at("box") == Json({{"x", 0}, {"y", 0}, {"width", 640}, {"height", 480}}));

	node(root, "text", "Some plain text");
	const Json save = node(root, "button", "Save now");
	CHECK(save.value("focusable", false));
	CHECK(save.at("box") == app.ui().dom(std::nullopt, "#b", 0).at("elements")[0].at("box"));
	node(root, "button", "Undo"); // an icon's tooltip
	const Json off = node(root, "button", "Off");
	CHECK(off.at("disabled") == true);
	CHECK(!off.contains("focusable"));
	CHECK(off.at("description") == "More");
	CHECK(node(root, "toggleButton", "Cycle").at("checked") == true);
	CHECK(node(root, "checkBox", "Keep open").at("checked") == true);
	CHECK(nodes(root, "text", "Keep open").empty()); // said with its control
	const Json count = node(root, "valueField", "Count");
	CHECK(count.at("number") == 3.0);
	CHECK(count.at("minimum") == 1.0);
	CHECK(count.at("maximum") == 9.0);
	CHECK(count.at("value") == "3 x");
	CHECK(node(root, "textField", "Name").at("value") == "Drums");
	CHECK(node(root, "radioButton", "Left").at("checked") == false);
	const Json format = node(root, "comboBox", "Format");
	CHECK(format.at("value") == "Stereo");
	CHECK(format.at("expanded") == false);
	CHECK(node(root, "slider", "Pan").at("number") == 0.25);
	const Json list = node(root, "list", "Tracks");
	REQUIRE(list.at("children").size() == 2);
	CHECK(list.at("children")[0].at("expanded") == true);
	CHECK(list.at("children")[1].at("name") == "Bass");
	CHECK(list.at("children")[1].at("selected") == true);
	CHECK(list.at("children")[1].at("children")[0].at("name") == "M"); // a control in a row
	const Json table = node(root, "table", "Files");
	REQUIRE(table.at("children").size() == 1); // not its header
	CHECK(table.at("children")[0].at("name") == "One Two");
	CHECK(nodes(root, "button", "Gone").empty());
	CHECK(unnamed(root).empty());

	// A closed menu isn't there; an open one has its items.
	CHECK(nodes(root, "menuItem", "Snap").empty());
	CHECK(node(root, "button", "Options").at("expanded") == false);
	act(app, node(root, "button", "Options"), "press");
	root = tree(app);
	CHECK(node(root, "button", "Options").at("expanded") == true);
	CHECK(node(root, "menuItem", "Snap").at("checked") == true);
}

TEST_CASE("a screen reader's actions do what the mouse and the keys do, and ids stay with their nodes (#1921)", "[ui]")
{
	test::UiApp app({640, 480});
	Rml::ElementDocument& document = show(app, R"(
		<div id="holder"><button title="First"/></div>
		<input type="checkbox" title="Box"/>
		<knob title="Pan" value="0" min="0" max="1" step="0.1"/>
		<select title="List"><option value="a">A</option><option value="b">B</option></select>
		<button title="Off" disabled/>)");
	Json root = tree(app);
	const Json first = node(root, "button", "First");
	const Json box = node(root, "checkBox", "Box");
	act(app, box, "press");
	act(app, node(root, "slider", "Pan"), "increment");
	act(app, node(root, "slider", "Pan"), "increment");
	act(app, node(root, "slider", "Pan"), "decrement");
	act(app, node(root, "comboBox", "List"), "press");
	root = tree(app);
	CHECK(node(root, "checkBox", "Box").at("checked") == true);
	CHECK(node(root, "checkBox", "Box").at("id") == box.at("id"));
	CHECK(node(root, "slider", "Pan").at("number").get<double>() > 0.09);
	CHECK(node(root, "slider", "Pan").at("number").get<double>() < 0.11);
	CHECK(node(root, "comboBox", "List").at("expanded") == true);

	// The focus moves by the reader and by the keys, and the tree says where it is.
	act(app, first, "focus");
	CHECK(node(tree(app), "button", "First").value("focused", false));
	app.ui().key(std::nullopt, "Tab");
	root = tree(app);
	CHECK(!node(root, "button", "First").contains("focused"));
	CHECK(node(root, "checkBox", "Box").value("focused", false));

	// What can't be done says so, also to a node whose element is gone; one in its place has an id of its own.
	const auto refused = [&app](const Json& target, const std::string& action)
	{ CHECK_THROWS_AS(app.ui().act(std::nullopt, target.at("id").get<uint64_t>(), action), std::invalid_argument); };
	refused(node(root, "button", "Off"), "press");
	refused(first, "increment");
	refused(root, "press");
	refused(first, "dance");
	document.GetElementById("holder")->SetInnerRML(R"(<button title="First"/>)");
	app.shell().step(std::chrono::milliseconds(0));
	refused(first, "press");
	CHECK(node(tree(app), "button", "First").at("id") != first.at("id"));
}

TEST_CASE("a screen reader gets the core dialogs with every control named, and can use them (#1921)", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	const auto run = [&app](const char* command)
	{
		app.keys().run(command, Json::object(), app.main(), nullptr);
		app.shell().step(std::chrono::milliseconds(0));
	};

	run("project.addTrack");
	REQUIRE(app.waitUntil([&] { return !nodes(tree(app), "dialog", "Add Track").empty(); }));
	Json root = tree(app);
	CHECK(node(root, "dialog", "Add Track").at("modal") == true);
	CHECK(root.at("children").size() == 1); // the project window behind it takes no input
	CHECK(node(root, "listItem", "Audio").at("selected") == true);
	CHECK(node(root, "checkBox", "Keep Dialog Open").at("checked") == false);
	node(root, "list", "Track Type");
	CHECK(unnamed(root).empty());
	act(app, node(root, "checkBox", "Keep Dialog Open"), "press");
	CHECK(node(tree(app), "checkBox", "Keep Dialog Open").at("checked") == true);
	act(app, node(root, "listItem", "MIDI"), "press");
	root = tree(app);
	CHECK(node(root, "listItem", "MIDI").at("selected") == true);
	const size_t tracks = app.call("project.get").at("tracks").size();
	act(app, node(root, "button", "Add Track"), "press");
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("tracks").size() == tracks + 1; }));
	act(app, node(tree(app), "button", "Cancel"), "press");
	REQUIRE(app.waitUntil([&] { return nodes(tree(app), "dialog", "Add Track").empty(); }));

	run("file.saveTemplate");
	REQUIRE(app.waitUntil([&] { return !nodes(tree(app), "dialog", "Save as Template").empty(); }));
	root = tree(app);
	CHECK(unnamed(root).empty());
	CHECK(node(root, "textField", "Template Name").value("focused", false));
	act(app, node(root, "button", "Cancel"), "press");

	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&] { return !nodes(tree(app), "dialog", "Projects").empty(); }));
	CHECK(unnamed(tree(app)) == std::vector<std::string>());
}
