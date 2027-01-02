// SPDX-License-Identifier: GPL-3.0-or-later
// UI tests of the docking system (#56, #372, ui/docking.h): the project window's zones, splitters, tab groups and
// strips, panels in windows of their own and a test window's sections in a setup pane, driven through ui::Automation as
// MCP's UI tools drive them (tests/uiapp.h), through key commands and through the user setting ui.layout, and the
// layout after a restart. Which window is in front, minimized or has the focus, on the fake window system.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/fakeui.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/keycommands.h"
#include "ui/livereload.h"
#include "ui/rmlui.h"
#include "ui/shell.h"
#include "ui/stringtable.h"
#include "ui/themes.h"
#include "ui/widgets.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/Variant.h>
#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	ui::Target at(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	ui::Target point(int x, int y)
	{
		return {"", 0, ui::Point{x, y}};
	}

	// The elements that the selector matches in the window, as MCP's ui_dom shows them.
	Json elements(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	Json element(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		const Json found = elements(app, selector, window);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	bool has(const Json& element, const std::string& name)
	{
		const Json names = element.value("classes", Json::array());
		return std::find(names.begin(), names.end(), name) != names.end();
	}

	bool shown(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		return found.size() == 1 && found[0].at("visible").get<bool>();
	}

	int boxOf(test::UiApp& app, const std::string& selector, const char* side)
	{
		return element(app, selector).at("box").at(side).get<int>();
	}

	// The middle of the element, in the window's pixels.
	ui::Target middle(test::UiApp& app, const std::string& selector)
	{
		const Json box = element(app, selector).at("box");
		return point(box.at("x").get<int>() + (box.at("width").get<int>() / 2),
			box.at("y").get<int>() + (box.at("height").get<int>() / 2));
	}

	ui::Target moved(const ui::Target& from, int dx, int dy)
	{
		const ui::Point at = from.point.value_or(ui::Point{});
		return point(at.x + dx, at.y + dy);
	}

	// The panels of the zone's tabs, in order.
	std::vector<std::string> tabs(test::UiApp& app, const std::string& zone)
	{
		std::vector<std::string> result;
		for (const Json& tab : elements(app, "#" + zone + "-zone tab"))
			result.push_back(tab.at("attributes").at("panel").get<std::string>());
		return result;
	}

	Json savedLayout(test::UiApp& app)
	{
		return app.call("settings.get", {{"key", "ui.layout"}}).at("value");
	}

	// Waits until ui.layout has what the docking system has, so that nothing is still on its way to the engine.
	void waitUntilSaved(test::UiApp& app)
	{
		REQUIRE(app.waitUntil([&app] { return savedLayout(app) == app.appUi().docking().layout(); }));
	}

	// A test panel in the lower zone, which marks what it fills with #<id>-content, counts how many of it there are and
	// how many went after the element they filled.
	struct TestPanel
	{
		explicit TestPanel(test::UiApp& app, const std::string& id = "test")
		{
			app.appUi().docking().add({id, "panel.mixer", "project", "lower",
				[this, created = created, content = id + "-content"](Rml::Element& element)
				{
					++*created;
					element.SetInnerRML("<div id='" + content + "'>Test</div>");
					++*alive;
					return std::shared_ptr<void>(nullptr,
						[count = alive, late = late, filled = element.GetObserverPtr()](void*)
						{
							--*count;
							if (!filled)
								++*late;
						});
				}});
		}

		std::shared_ptr<int> created = std::make_shared<int>(0);
		std::shared_ptr<int> alive = std::make_shared<int>(0);
		std::shared_ptr<int> late = std::make_shared<int>(0);
	};

	// tests/data/ui/sections.rml as the docking window "test".
	void showSections(test::UiApp& app)
	{
		app.appUi().docking().attach("test", app.show("sections.rml"));
		app.shell().step(std::chrono::milliseconds(0));
	}

	// The sections of the element, in order: those shown, or with all, the hidden ones too.
	std::vector<std::string> sections(test::UiApp& app, const std::string& selector, bool all = false)
	{
		std::vector<std::string> result;
		for (const Json& section : elements(app, selector + " [section]"))
			if (all || section.at("visible").get<bool>())
				result.push_back(section.at("attributes").at("section").get<std::string>());
		return result;
	}

	// The setup pane's items, in order, with the checked ones marked by a *.
	std::vector<std::string> paneItems(test::UiApp& app)
	{
		std::vector<std::string> result;
		for (const Json& item : elements(app, "[setup=channel] [setup-section]"))
			result.push_back(item.at("attributes").at("setup-section").get<std::string>() +
				(item.at("attributes").contains("checked") ? "*" : ""));
		return result;
	}

	using Names = std::vector<std::string>;

	// Appends a channel with the sections of tests/data/ui/sections.rml to the window's main zone, as the mixer adds
	// one for a new track, and has the docking system arrange it; without eq, one without an EQ section, as a MIDI
	// channel (reference manual p. 479).
	Rml::Element& addChannel(test::UiApp& app, Rml::ElementDocument& document, const std::string& id, bool eq = true)
	{
		Rml::Element* zone = document.GetElementById("main-zone");
		REQUIRE(zone != nullptr);
		Rml::Element* channel = zone->AppendChild(document.CreateElement("div"));
		channel->SetId(id);
		channel->SetClass("channel", true);
		channel->SetAttribute("sections", "channel");
		channel->SetInnerRML(R"(<div class="channel-name">New</div>
			<div section="routing" label="Routing"/>
			<div section="inserts" label="Inserts"/>)" +
			std::string(eq ? R"(<div section="eq" label="EQ" default="hidden"/>)" : "") + R"(
			<div section="sends" label="Sends"/>
			<div section="fader" label="Fader"/>
			<div class="channel-footer"/>)");
		app.appUi().docking().arrangeSections(*channel);
		return *channel;
	}

	void closeRequest(ui::WindowId window)
	{
		SDL_Event event{};
		event.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
		event.window.windowID = window;
		REQUIRE(SDL_PushEvent(&event));
	}

	// The docking system on the fake window system, which knows which window is in front, minimized or has the focus,
	// with a main window as the project window and a test panel in its lower zone.
	struct FakeDocking
	{
		FakeDocking() { docking.add({"test", "panel.mixer", "project", "lower", {}}); }

		engine::Engine engine;
		test::FakeUi ui{{{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 1.0F}}};
		ui::WindowId main = ui.shell.open({}).id();
		ui::EngineBinding binding{engine, [this] { ui.shell.wake(); }};
		ui::StringTable strings{std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json"};
		ui::Docking docking{engine, binding, ui.shell, strings,
			std::filesystem::path(GNUBASE_RESOURCES_DIR) / "ui" / "panel-window.rml"};
	};
}

TEST_CASE("opening a panel in a window of its own brings that window to the front with the focus", "[unit]")
{
	FakeDocking fixture;
	test::FakeWindowSystem& windows = fixture.ui.windows;
	fixture.docking.setFloating("test", true);
	const ui::Window* window = fixture.docking.windowOf("test");
	REQUIRE(window != nullptr);
	const ui::WindowId panel = window->id();
	CHECK(windows.front() == panel);

	SECTION("behind the project window")
	{
		windows.raise(fixture.main); // the user clicks the project window
		CHECK(windows.front() == fixture.main);
		CHECK(windows.focused() == fixture.main);
	}
	SECTION("minimized")
	{
		windows.minimize(panel);
		CHECK(windows.minimized(panel));
		CHECK(windows.focused() == fixture.main);
	}
	SECTION("minimized behind the project window")
	{
		windows.minimize(panel);
		windows.raise(fixture.main);
		CHECK(windows.minimized(panel));
	}
	const Json layout = fixture.docking.layout();
	fixture.docking.open("test");
	CHECK(!windows.minimized(panel));
	CHECK(windows.front() == panel);
	CHECK(windows.focused() == panel);
	// It stays in its window, and the layout stays as it was: the zone it docks in doesn't show.
	CHECK(fixture.docking.windowOf("test") == window);
	CHECK(fixture.docking.layout() == layout);
}

TEST_CASE("the app's panel commands and pool results raise a floating panel's window", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	std::vector<ui::WindowId> raised;
	app.shell().onRaise([&raised](ui::WindowId id) { raised.push_back(id); });
	const auto wasRaised = [&raised](ui::WindowId id)
	{ return std::find(raised.begin(), raised.end(), id) != raised.end(); };
	const auto clear = [&raised] { raised.clear(); };
	for (const auto& [command, panel] : {std::pair<const char*, const char*>{"window.history", "history"},
			 {"window.pool", "pool"}, {"window.lowerZoneMixer", "mixer"}})
	{
		INFO(command);
		docking.setFloating(panel, true);
		REQUIRE(docking.windowOf(panel) != nullptr);
		const ui::WindowId window = docking.windowOf(panel)->id();
		app.shell().step(std::chrono::milliseconds(0));
		clear();
		app.keys().run(command, Json::object(), app.main(), nullptr);
		CHECK(wasRaised(window));
		CHECK(raised.back() == window);
	}

	// Pool command results bring the pool's window to the front too.
	REQUIRE(docking.windowOf("pool") != nullptr);
	const ui::WindowId pool = docking.windowOf("pool")->id();
	ui::EngineBinding& binding = app.appUi().binding();
	for (const auto& [command, parameters] :
		std::vector<std::pair<std::string, Json>>{{"pool.removeUnused", Json::object()},
			{"media.removeMissing", Json::object()}, {"media.conform", Json::object()}})
	{
		INFO(command);
		clear();
		binding.send(command, parameters);
		REQUIRE(app.waitUntil([&] { return wasRaised(pool); }));
		CHECK(raised.back() == pool);
	}
}

TEST_CASE("the project window's zones and strips show and hide with buttons, keys, menus and ui.layout", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0)); // fit the toolbar before clicking its zone controls
	for (const char* zone : {"#channel-zone", "#left-zone", "#lower-zone", "#right-zone", "#info-line", "#status-line"})
	{
		INFO(zone);
		CHECK(!shown(app, zone)); // the defaults
	}
	CHECK(shown(app, "#toolbar"));
	CHECK(shown(app, "#transport-bar"));
	CHECK(shown(app, ".overview"));

	app.ui().click(std::nullopt, at("#show-left-zone"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#left-zone"); }));
	CHECK(element(app, "#show-left-zone").at("attributes").contains("checked"));
	CHECK(shown(app, "splitter[for=left]"));

	app.ui().key(std::nullopt, "Mod+Alt+R");
	CHECK(shown(app, "#right-zone"));
	app.ui().key(std::nullopt, "Mod+Alt+E");
	CHECK(shown(app, "#lower-zone"));
	CHECK(element(app, "#show-lower-zone").at("attributes").contains("checked"));
	app.ui().key(std::nullopt, "Mod+I");
	CHECK(shown(app, "#info-line"));
	app.ui().key(std::nullopt, "Mod+Alt+T");
	CHECK(!shown(app, "#transport-bar"));
	app.ui().key(std::nullopt, "Mod+Alt+T");
	CHECK(shown(app, "#transport-bar"));
	app.ui().key(std::nullopt, "Alt+O");
	CHECK(!shown(app, ".overview"));
	CHECK(has(element(app, "body"), "no-overviewLine"));

	// Set up Window Layout
	app.ui().click(std::nullopt, at("#window-layout"), ui::MouseButton::Left, 1, {});
	app.ui().click(std::nullopt, at("menuitem[toggle=statusLine]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#status-line"); }));
	CHECK(element(app, "menuitem[toggle=left]").at("attributes").contains("checked"));
	CHECK(!element(app, "menuitem[toggle=overviewLine]").at("attributes").contains("checked"));

	waitUntilSaved(app);
	const Json layout = savedLayout(app);
	CHECK(layout.at("windows").at("project").at("zones").at("lower").at("visible") == true);
	CHECK(layout.at("windows").at("project").at("strips").at("overviewLine") == false);

	// Any client changes the layout through the user setting, as MCP and Lua do.
	Json hidden = layout;
	hidden["windows"]["project"]["strips"]["toolbar"] = false;
	hidden["windows"]["project"]["zones"]["left"]["visible"] = false;
	app.call("settings.set", {{"key", "ui.layout"}, {"value", hidden}});
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#toolbar") && !shown(app, "#left-zone"); }));
	CHECK(app.appUi().docking().layout() == hidden);

	// Back to the defaults.
	app.call("settings.reset", {{"key", "ui.layout"}});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#toolbar") && !shown(app, "#lower-zone"); }));
	CHECK(shown(app, ".overview"));
}

TEST_CASE("splitters size the zones down to their minimum, and a double click hides one", "[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	docking.setVisible("project", "left", true);
	docking.setVisible("project", "lower", true);
	docking.setVisible("project", "right", true);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(boxOf(app, "#left-zone", "width") == 240);
	CHECK(boxOf(app, "#right-zone", "width") == 240);
	CHECK(boxOf(app, "#lower-zone", "height") == 240);

	const ui::Target left = middle(app, "splitter[for=left]");
	app.ui().drag(std::nullopt, left, moved(left, 60, 0));
	CHECK(boxOf(app, "#left-zone", "width") == 300);
	const ui::Target right = middle(app, "splitter[for=right]");
	app.ui().drag(std::nullopt, right, moved(right, -20, 0)); // the zone after the splitter grows
	CHECK(boxOf(app, "#right-zone", "width") == 260);
	const ui::Target lower = middle(app, "splitter[for=lower]");
	app.ui().drag(std::nullopt, lower, moved(lower, 0, -40));
	CHECK(boxOf(app, "#lower-zone", "height") == 280);
	waitUntilSaved(app);
	const Json zones = savedLayout(app).at("windows").at("project").at("zones");
	CHECK(zones.at("left").at("size") == 300);
	CHECK(zones.at("right").at("size") == 260);
	CHECK(zones.at("lower").at("size") == 280);

	// Not below a zone's minimum, nor so far that the main zone goes below its own.
	const ui::Target left2 = middle(app, "splitter[for=left]");
	app.ui().drag(std::nullopt, left2, moved(left2, -400, 0));
	CHECK(boxOf(app, "#left-zone", "width") == 120);
	const ui::Target left3 = middle(app, "splitter[for=left]");
	app.ui().drag(std::nullopt, left3, moved(left3, 900, 0));
	// The column keeps 200 dp, and the zones 4 dp to the window's sides.
	CHECK(boxOf(app, "#left-zone", "width") == 1000 - (2 * 4) - 260 - (2 * 8) - 200);

	// A double click collapses the zone; showing it again restores its size.
	app.ui().click(std::nullopt, middle(app, "splitter[for=lower]"), ui::MouseButton::Left, 2, {});
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#lower-zone"); }));
	CHECK(!shown(app, "splitter[for=lower]"));
	app.ui().key(std::nullopt, "Mod+Alt+E");
	CHECK(boxOf(app, "#lower-zone", "height") == 280);
}

TEST_CASE("a splitter sizes the height of a resizable element in a flex column", "[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	app.appUi().docking().attach("test", app.show("resizable-column.rml"));
	app.shell().step(std::chrono::milliseconds(0));
	ui::Docking& docking = app.appUi().docking();
	const auto height = [&app](const std::string& selector) { return boxOf(app, selector, "height"); };
	const auto saved = [&app]
	{
		return savedLayout(app)
			.value("windows", Json::object())
			.value("test", Json::object())
			.value("sizes", Json::object());
	};
	// Its size attribute is its height, not its width, since its parent is a column; the rest of the column follows.
	const int room = height("#main-zone") - boxOf(app, "splitter[for=notes]", "height");
	CHECK(height("#notes") == 100);
	CHECK(height("#rest") == room - 100);
	CHECK(boxOf(app, "#notes", "width") == boxOf(app, "#main-zone", "width"));

	// Dragging the splitter sizes it, and ui.layout keeps the height.
	const ui::Target splitter = middle(app, "splitter[for=notes]");
	app.ui().drag(std::nullopt, splitter, moved(splitter, 0, 50));
	CHECK(height("#notes") == 150);
	CHECK(height("#rest") == room - 150);
	waitUntilSaved(app);
	CHECK(saved().at("notes") == 150.0);

	// Not below its minimum, nor so far that the rest of the column goes below its own.
	const ui::Target up = middle(app, "splitter[for=notes]");
	app.ui().drag(std::nullopt, up, moved(up, 0, -1000));
	CHECK(height("#notes") == 40);
	const ui::Target down = middle(app, "splitter[for=notes]");
	app.ui().drag(std::nullopt, down, moved(down, 0, 2000));
	CHECK(height("#notes") == room - 60);
	CHECK(height("#rest") == 60);

	// A double click leaves it alone, as it leaves the track list.
	app.ui().click(std::nullopt, middle(app, "splitter[for=notes]"), ui::MouseButton::Left, 2, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(shown(app, "#notes"));
	CHECK(height("#notes") == room - 60);

	// ui.layout and Docking::setSize size its height too.
	app.call(
		"settings.set", {{"key", "ui.layout"}, {"value", {{"windows", {{"test", {{"sizes", {{"notes", 120}}}}}}}}}});
	REQUIRE(app.waitUntil([&] { return height("#notes") == 120; }));
	docking.setSize("test", "notes", 200);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(height("#notes") == 200);
	CHECK(height("#rest") == room - 200);
}

TEST_CASE(
	"the Channel zone, left of the left zone, shows and hides with its button, the menu, its key and ui.layout", "[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0)); // fit the toolbar before clicking its zone controls
	CHECK(!shown(app, "#channel-zone"));
	CHECK(!shown(app, "splitter[for=channel]"));

	app.ui().click(std::nullopt, at("#show-channel-zone"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#channel-zone"); }));
	CHECK(element(app, "#show-channel-zone").at("attributes").contains("checked"));
	CHECK(shown(app, "splitter[for=channel]"));
	CHECK(tabs(app, "channel") == std::vector<std::string>{"channel"});
	CHECK(boxOf(app, "#channel-zone", "width") == 200);

	// Its splitter sizes it, taking the room from the main zone, whether the left zone shows or not.
	const ui::Target splitter = middle(app, "splitter[for=channel]");
	app.ui().drag(std::nullopt, splitter, moved(splitter, 50, 0));
	CHECK(boxOf(app, "#channel-zone", "width") == 250);
	app.ui().key(std::nullopt, "Mod+Alt+L");
	REQUIRE(shown(app, "#left-zone"));
	CHECK(boxOf(app, "#channel-zone", "x") + boxOf(app, "#channel-zone", "width") <= boxOf(app, "#left-zone", "x"));
	const ui::Target again = middle(app, "splitter[for=channel]");
	app.ui().drag(std::nullopt, again, moved(again, 150, 0));
	CHECK(boxOf(app, "#channel-zone", "width") == 400);
	CHECK(boxOf(app, "#left-zone", "width") == 240);
	waitUntilSaved(app);
	CHECK(savedLayout(app).at("windows").at("project").at("zones").at("channel").at("size") == 400);

	// It is a focus zone, with key commands of its own.
	std::string ranIn;
	app.keys().add(
		{"test.channelZone", "Records the focus zone it ran in.", [&ranIn](ui::Window& /*window*/, Rml::Element* zone)
			{ ranIn = zone == nullptr ? std::string() : zone->GetAttribute<Rml::String>("focuszone", ""); }});
	app.keys().bind({"F9", "test.channelZone", Json::object(), "channel"});
	app.ui().click(std::nullopt, at("#channel-zone panels"), ui::MouseButton::Left, 1, {});
	CHECK(has(element(app, "#channel-zone"), "focused"));
	CHECK(!has(element(app, "#main-zone"), "focused"));
	app.ui().key(std::nullopt, "F9");
	CHECK(ranIn == "channel");

	app.ui().key(std::nullopt, "Mod+Alt+C");
	CHECK(!shown(app, "#channel-zone"));
	CHECK(!shown(app, "splitter[for=channel]"));
	CHECK(!element(app, "#show-channel-zone").at("attributes").contains("checked"));

	// Set up Window Layout
	app.ui().click(std::nullopt, at("#window-layout"), ui::MouseButton::Left, 1, {});
	app.ui().click(std::nullopt, at("menuitem[toggle=channel]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#channel-zone"); }));
	CHECK(boxOf(app, "#channel-zone", "width") == 400);
	waitUntilSaved(app);
	CHECK(savedLayout(app).at("windows").at("project").at("zones").at("channel").at("visible") == true);

	// Any client shows and hides it through the user setting.
	Json layout = savedLayout(app);
	layout["windows"]["project"]["zones"]["channel"]["visible"] = false;
	app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#channel-zone"); }));
	layout["windows"]["project"]["zones"]["channel"] = {{"visible", true}, {"size", 180}};
	app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#channel-zone"); }));
	CHECK(boxOf(app, "#channel-zone", "width") == 180);
}

TEST_CASE("the lower zone has its tabs at its bottom, with Close Lower Zone to their left", "[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.ui().key(std::nullopt, "Mod+Alt+E");
	REQUIRE(shown(app, "#lower-zone"));
	app.shell().step(std::chrono::milliseconds(0));

	const int zoneBottom = boxOf(app, "#lower-zone", "y") + boxOf(app, "#lower-zone", "height");
	const int tabsTop = boxOf(app, "#lower-zone tabs", "y");
	CHECK(boxOf(app, "#lower-zone panels", "y") + boxOf(app, "#lower-zone panels", "height") <= tabsTop);
	CHECK(tabsTop + boxOf(app, "#lower-zone tabs", "height") == zoneBottom);
	const Json lowerTabs = elements(app, "#lower-zone tab");
	REQUIRE(!lowerTabs.empty());
	const Json first = lowerTabs[0].at("box");
	CHECK(first.at("y").get<int>() >= tabsTop);
	// The other zones keep theirs at the top.
	app.ui().key(std::nullopt, "Mod+Alt+R");
	CHECK(boxOf(app, "#right-zone tabs", "y") == boxOf(app, "#right-zone", "y"));

	// Close Lower Zone, left of the tabs and in their row, hides the zone, and the focus goes to the main zone, so that
	// the lower zone's keys no longer apply.
	REQUIRE(shown(app, "#close-lower-zone"));
	const Json close = element(app, "#close-lower-zone").at("box");
	CHECK(close.at("x").get<int>() + close.at("width").get<int>() <= first.at("x").get<int>());
	CHECK(close.at("y").get<int>() >= tabsTop);
	CHECK(close.at("y").get<int>() + close.at("height").get<int>() <= zoneBottom);
	app.ui().click(std::nullopt, at("#close-lower-zone"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#lower-zone"); }));
	CHECK(!element(app, "#show-lower-zone").at("attributes").contains("checked"));
	CHECK(has(element(app, "#main-zone"), "focused"));
	CHECK(!has(element(app, "#lower-zone"), "focused"));
	const Json active =
		app.appUi().docking().layout().at("windows").at("project").at("zones").at("lower").value("active", Json());
	app.ui().key(std::nullopt, "Mod+Alt+Right");
	CHECK(app.appUi().docking().layout().at("windows").at("project").at("zones").at("lower").value("active", Json()) ==
		active);
	waitUntilSaved(app);
	CHECK(savedLayout(app).at("windows").at("project").at("zones").at("lower").at("visible") == false);
}

TEST_CASE("the tabs of a narrow side zone wrap without overlapping, and the lower zone's stay on one line", "[ui]")
{
	test::UiApp app({700, 700});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	for (const char* zone : {"left", "right", "lower"})
		docking.setVisible("project", zone, true);
	app.shell().step(std::chrono::milliseconds(0));
	for (const std::string zone : {"left", "right", "lower"})
	{
		INFO(zone);
		if (zone == "lower") // beside one side zone, still too narrow for all its tabs' names
		{
			docking.setVisible("project", "right", false);
			app.shell().step(std::chrono::milliseconds(0));
		}
		const Json strip = element(app, "#" + zone + "-zone tabs").at("box");
		std::vector<Json> tabs;
		for (const Json& tab : elements(app, "#" + zone + "-zone tab"))
			if (tab.at("visible").get<bool>())
				tabs.push_back(tab.at("box"));
		REQUIRE(tabs.size() > 1);
		std::set<int> lines;
		const auto end = [](const Json& box, const char* from, const char* size)
		{ return box.at(from).get<int>() + box.at(size).get<int>(); };
		for (size_t i = 0; i < tabs.size(); ++i)
		{
			lines.insert(tabs[i].at("y").get<int>());
			CHECK(end(tabs[i], "x", "width") <= end(strip, "x", "width"));
			CHECK(end(tabs[i], "y", "height") <= end(strip, "y", "height"));
			for (size_t other = 0; other < i; ++other)
			{
				INFO(tabs[other].dump() << " and " << tabs[i].dump());
				CHECK((end(tabs[other], "x", "width") <= tabs[i].at("x").get<int>() ||
					end(tabs[other], "y", "height") <= tabs[i].at("y").get<int>()));
			}
		}
		// The right zone has more tabs than fit next to each other, and so has the lower one.
		if (zone == "lower")
			CHECK(lines.size() == 1);
		else if (zone == "right")
			CHECK(lines.size() > 1);
	}
}

TEST_CASE("a Close button in a zone with tabs at the top sits in its tab row", "[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.ui().key(std::nullopt, "Mod+Alt+R");
	REQUIRE(shown(app, "#right-zone"));
	Rml::ElementDocument* document = nullptr;
	for (int i = 0; i < app.main().context().GetNumDocuments(); ++i)
		if (Rml::ElementDocument* each = app.main().context().GetDocument(i);
			each != nullptr && each->GetElementById("right-zone") != nullptr)
			document = each;
	REQUIRE(document != nullptr);
	Rml::Element* close = document->GetElementById("right-zone")->AppendChild(document->CreateElement("button"));
	close->SetId("right-close");
	close->SetClass("zone-close", true);
	app.shell().step(std::chrono::milliseconds(0));
	const Json zone = element(app, "#right-zone").at("box");
	const Json tabs = element(app, "#right-zone tabs").at("box");
	const Json button = element(app, "#right-close").at("box");
	CHECK(button.at("y").get<int>() >= zone.at("y").get<int>());
	CHECK(button.at("y").get<int>() + button.at("height").get<int>() <=
		tabs.at("y").get<int>() + tabs.at("height").get<int>());
}

TEST_CASE("side zones shrink toward their minimums in a narrow window", "[ui]")
{
	test::UiApp app({800, 700});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	docking.setVisible("project", "channel", true);
	docking.setVisible("project", "left", true);
	docking.setVisible("project", "right", true);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(shown(app, "#channel-zone"));
	CHECK(shown(app, "#left-zone"));
	CHECK(shown(app, "#right-zone"));
	CHECK(boxOf(app, "#channel-zone", "width") >= 120);
	CHECK(boxOf(app, "#channel-zone", "width") < 200);
	CHECK(boxOf(app, "#left-zone", "width") >= 120);
	CHECK(boxOf(app, "#left-zone", "width") < 240);
	CHECK(boxOf(app, "#right-zone", "width") >= 120);
	CHECK(boxOf(app, "#right-zone", "width") < 240);
	CHECK(boxOf(app, "#main-zone", "width") >= 200);
	CHECK(boxOf(app, "#right-zone", "x") + boxOf(app, "#right-zone", "width") <=
		boxOf(app, ".zones", "x") + boxOf(app, ".zones", "width"));
}

TEST_CASE("tab groups move, hide and step through their tabs and remember the active one", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "lower", true);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(tabs(app, "lower") ==
		std::vector<std::string>{
			"editor", "mixer", "pool", "chordPads", "sampler", "drumMachine", "modulators", "midiRemote"});

	app.ui().click(std::nullopt, at("tab[panel=mixer]"), ui::MouseButton::Left, 1, {});
	waitUntilSaved(app);
	CHECK(savedLayout(app).at("windows").at("project").at("zones").at("lower").at("active") == "mixer");

	// Dragged onto another tab, a tab takes its place.
	app.ui().drag(std::nullopt, middle(app, "tab[panel=mixer]"), middle(app, "tab[panel=editor]"));
	REQUIRE(app.waitUntil(
		[&app]
		{
			return tabs(app, "lower") ==
				std::vector<std::string>{
					"mixer", "editor", "pool", "chordPads", "sampler", "drumMachine", "modulators", "midiRemote"};
		}));
	CHECK(element(app, "tab[panel=mixer]").value("pseudoClasses", Json::array()).dump().find("selected") !=
		std::string::npos);

	// The tab menu shows and hides tabs.
	app.ui().click(std::nullopt, at("tab[panel=editor]"), ui::MouseButton::Right, 1, {});
	CHECK(has(element(app, "#tab-menu-lower"), "open"));
	app.ui().click(std::nullopt, at("menuitem[tab=editor]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&app]
		{
			return tabs(app, "lower") ==
				std::vector<std::string>{
					"mixer", "pool", "chordPads", "sampler", "drumMachine", "modulators", "midiRemote"};
		}));
	app.appUi().docking().setTabHidden("editor", false);
	CHECK(tabs(app, "lower") ==
		std::vector<std::string>{
			"mixer", "editor", "pool", "chordPads", "sampler", "drumMachine", "modulators", "midiRemote"});

	// The keys go through the tabs of the zone with the focus, which shows it.
	app.ui().click(std::nullopt, at("#lower-zone panels"), ui::MouseButton::Left, 1, {});
	CHECK(has(element(app, "#lower-zone"), "focused"));
	CHECK(!has(element(app, "#main-zone"), "focused"));
	app.ui().key(std::nullopt, "Mod+Alt+Right");
	CHECK(app.appUi().docking().layout().at("windows").at("project").at("zones").at("lower").at("active") == "editor");
	app.ui().key(std::nullopt, "Mod+Alt+Right");
	CHECK(app.appUi().docking().layout().at("windows").at("project").at("zones").at("lower").at("active") == "pool");
	app.ui().key(std::nullopt, "Mod+Alt+Right");
	CHECK(
		app.appUi().docking().layout().at("windows").at("project").at("zones").at("lower").at("active") == "chordPads");
	app.ui().key(std::nullopt, "Mod+Alt+Right");
	CHECK(app.appUi().docking().layout().at("windows").at("project").at("zones").at("lower").at("active") == "sampler");
	app.ui().key(std::nullopt, "Mod+Alt+Right");
	CHECK(app.appUi().docking().layout().at("windows").at("project").at("zones").at("lower").at("active") ==
		"drumMachine");
	app.ui().key(std::nullopt, "Mod+Alt+Right");
	CHECK(app.appUi().docking().layout().at("windows").at("project").at("zones").at("lower").at("active") ==
		"modulators");
	app.ui().key(std::nullopt, "Mod+Alt+Right");
	CHECK(app.appUi().docking().layout().at("windows").at("project").at("zones").at("lower").at("active") ==
		"midiRemote");
	app.ui().key(std::nullopt, "Mod+Alt+Right"); // around to the first
	CHECK(app.appUi().docking().layout().at("windows").at("project").at("zones").at("lower").at("active") == "mixer");
	app.ui().click(std::nullopt, at("#event-display"), ui::MouseButton::Left, 1, {});
	CHECK(has(element(app, "#main-zone"), "focused"));
}

TEST_CASE("Tab and Shift+Tab move the keyboard focus through the zones", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	for (const char* zone : {"left", "lower", "right"})
		docking.setVisible("project", zone, true);
	app.shell().step(std::chrono::milliseconds(0));
	const auto focused = [&app]
	{
		std::string found;
		for (const char* zone : {"#main-zone", "#channel-zone", "#left-zone", "#lower-zone", "#right-zone"})
			if (has(element(app, zone), "focused"))
				found += (found.empty() ? "" : ",") + std::string(zone);
		return found;
	};
	app.ui().click(std::nullopt, at("#event-display"), ui::MouseButton::Left, 1, {});
	CHECK(focused() == "#main-zone");

	// Forwards in the reference's order (p. 100), around to the project zone again, and back with Shift.
	app.ui().key(std::nullopt, "Tab");
	CHECK(focused() == "#left-zone");
	app.ui().key(std::nullopt, "Tab");
	CHECK(focused() == "#lower-zone");
	app.ui().key(std::nullopt, "Tab");
	CHECK(focused() == "#right-zone");
	app.ui().key(std::nullopt, "Tab");
	CHECK(focused() == "#main-zone");
	app.ui().key(std::nullopt, "Shift+Tab");
	CHECK(focused() == "#right-zone");
	app.ui().key(std::nullopt, "Shift+Tab");
	CHECK(focused() == "#lower-zone");

	// A key command of a focus zone runs in the zone that has the focus: the lower zone's next tab.
	app.ui().key(std::nullopt, "Mod+Alt+Right");
	CHECK(docking.layout().at("windows").at("project").at("zones").at("lower").value("active", "") == "mixer");

	// Hidden zones are skipped.
	docking.setVisible("project", "right", false);
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().key(std::nullopt, "Tab");
	CHECK(focused() == "#main-zone");
	app.ui().key(std::nullopt, "Shift+Tab");
	CHECK(focused() == "#lower-zone");

	// The Channel zone comes right after the project zone (#380).
	docking.setVisible("project", "channel", true);
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().click(std::nullopt, at("#event-display"), ui::MouseButton::Left, 1, {});
	app.ui().key(std::nullopt, "Tab");
	CHECK(focused() == "#channel-zone");
	app.ui().key(std::nullopt, "Tab");
	CHECK(focused() == "#left-zone");
	app.ui().key(std::nullopt, "Shift+Tab");
	CHECK(focused() == "#channel-zone");
	app.ui().key(std::nullopt, "Shift+Tab");
	CHECK(focused() == "#main-zone");

	// In a text field, Tab moves between controls as before, not to the next zone.
	Rml::Context& context = app.main().context();
	Rml::ElementDocument* document = context.GetFocusElement()->GetOwnerDocument();
	Rml::Element* field = document->GetElementById("lower-zone")->AppendChild(document->CreateElement("input"));
	field->SetAttribute("type", "text");
	REQUIRE(field->Focus());
	app.ui().key(std::nullopt, "Tab");
	CHECK(!context.GetFocusElement()->HasAttribute("zone"));

	// Ctrl+Tab isn't the zones' key.
	app.ui().click(std::nullopt, at("#event-display"), ui::MouseButton::Left, 1, {});
	app.ui().key(std::nullopt, "Ctrl+Tab");
	CHECK(!context.GetFocusElement()->HasAttribute("zone"));

	// An open menu keeps its keys: Tab and Shift+Tab step through its items and round its ends, without the focus
	// leaving it for a zone or a menu bar button (#524).
	app.ui().click(std::nullopt, at("button[menu=edit-menu]"), ui::MouseButton::Left, 1, {});
	REQUIRE(has(element(app, "#edit-menu"), "open"));
	Rml::Element* menu = document->GetElementById("edit-menu");
	REQUIRE(menu != nullptr);
	std::vector<Rml::Element*> items;
	for (int i = 0; i < menu->GetNumChildren(); ++i)
		if (menu->GetChild(i)->GetTagName() == "menuitem" && !menu->GetChild(i)->HasAttribute("disabled"))
			items.push_back(menu->GetChild(i));
	REQUIRE(items.size() > 1);
	for (const char* key : {"Tab", "Shift+Tab"})
	{
		const bool forwards = std::string(key) == "Tab";
		for (size_t step = 0; step <= items.size(); ++step)
		{
			app.ui().key(std::nullopt, key);
			// From the menu itself, the first or last item, then the others in turn, and round to the first or last.
			const size_t index = step % items.size();
			CHECK(context.GetFocusElement() == items[forwards ? index : items.size() - 1 - index]);
		}
		CHECK(has(element(app, "#edit-menu"), "open"));
		menu->Focus();
	}
	app.ui().key(std::nullopt, "Escape");
}

TEST_CASE("Tab and Shift+Tab are the key commands Focus Next and Previous, and focus a control in the zone", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	for (const char* zone : {"left", "lower", "right"})
		docking.setVisible("project", zone, true);
	app.shell().step(std::chrono::milliseconds(0));
	Rml::Context& context = app.main().context();
	const auto focusedZone = [&context]
	{
		const Rml::Element* focus = context.GetFocusElement();
		while (focus != nullptr && !focus->HasAttribute("zone"))
			focus = focus->GetParentNode();
		return focus == nullptr ? std::string() : focus->GetAttribute<Rml::String>("zone", "");
	};
	CHECK(app.keys().keysFor("focus.next") == std::vector<std::string>{"Tab"});
	CHECK(app.keys().keysFor("focus.previous") == std::vector<std::string>{"Shift+Tab"});

	// Another key does what Tab does, and a key bound to the commands in a zone does it there only.
	app.keys().bind({"F6", "focus.next"});
	app.keys().bind({"Shift+F6", "focus.previous"});
	app.ui().click(std::nullopt, at("#event-display"), ui::MouseButton::Left, 1, {});
	REQUIRE(focusedZone() == "main");
	app.ui().key(std::nullopt, "F6");
	CHECK(focusedZone() == "left");
	app.ui().key(std::nullopt, "Shift+F6");
	CHECK(focusedZone() == "main");

	// A key command of one focus zone runs once Tab reaches that zone, and no longer after Tab leaves it.
	int ran = 0;
	app.keys().add({"test.lowerOnly", "Counts how often it ran.", [&ran](ui::Window&, Rml::Element*) { ++ran; }});
	app.keys().bind({"F9", "test.lowerOnly", Json::object(), "lower"});
	app.ui().key(std::nullopt, "F9");
	CHECK(ran == 0);
	app.ui().key(std::nullopt, "Tab");
	app.ui().key(std::nullopt, "Tab");
	REQUIRE(focusedZone() == "lower");
	app.ui().key(std::nullopt, "F9");
	CHECK(ran == 1);
	app.ui().key(std::nullopt, "Tab");
	REQUIRE(focusedZone() == "right");
	app.ui().key(std::nullopt, "F9");
	CHECK(ran == 1);

	// Alt+Tab and Meta+Tab belong to the window manager and aren't taken, as Ctrl+Tab isn't.
	for (const char* keys : {"Alt+Tab", "Meta+Tab", "Ctrl+Tab"})
	{
		app.ui().click(std::nullopt, at("#event-display"), ui::MouseButton::Left, 1, {});
		app.ui().key(std::nullopt, keys);
		INFO(keys);
		CHECK(!context.GetFocusElement()->HasAttribute("zone"));
	}

	// A select box, like a text field, keeps Tab for moving between controls.
	Rml::ElementDocument* document = context.GetFocusElement()->GetOwnerDocument();
	Rml::Element* lower = document->GetElementById("lower-zone");
	REQUIRE(lower != nullptr);
	Rml::Element* select = lower->AppendChild(document->CreateElement("select"));
	select->SetInnerRML(R"(<option value="a">A</option><option value="b">B</option>)");
	REQUIRE(select->Focus());
	app.ui().key(std::nullopt, "Tab");
	CHECK(!context.GetFocusElement()->HasAttribute("zone"));
	lower->RemoveChild(select);

	// Tab gives the focus back to the control that had it last in the zone, while that is still there, and not to one
	// of the elements around it, which get its focus events too, in the order of their addresses. The right zone, whose
	// search field would keep Tab, is hidden.
	docking.setVisible("project", "right", false);
	Rml::Element* inner = lower;
	for (int i = 0; i < 12; ++i)
		inner = inner->AppendChild(document->CreateElement("div"));
	Rml::Element* button = inner->AppendChild(document->CreateElement("button"));
	button->SetId("remembered");
	button->SetInnerRML("Remembered");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(button->Focus());
	app.ui().key(std::nullopt, "Tab"); // to the project zone
	REQUIRE(focusedZone() == "main");
	app.ui().key(std::nullopt, "Shift+Tab");
	CHECK(focusedZone() == "lower");
	CHECK(context.GetFocusElement() == button);
	// A control that is gone doesn't: the zone has the focus then.
	app.ui().key(std::nullopt, "Tab");
	inner->RemoveChild(button);
	app.ui().key(std::nullopt, "Shift+Tab");
	CHECK(focusedZone() == "lower");
	CHECK(context.GetFocusElement() == lower);
}

TEST_CASE("Tab to the project zone focuses the track list, and a key command focuses the lower zone", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	docking.setVisible("project", "right", true);
	app.shell().step(std::chrono::milliseconds(0));
	Rml::Context& context = app.main().context();
	// Not clicked into yet, the project zone's main control is the track list, so that its arrow keys work at once.
	REQUIRE(docking.focus("project", "right"));
	app.ui().key(std::nullopt, "Tab");
	const Rml::Element* focus = context.GetFocusElement();
	REQUIRE(focus != nullptr);
	CHECK(focus->GetTagName() == "listview");
	CHECK(has(element(app, "#main-zone"), "focused"));
	CHECK(!docking.focus("project", "channel")); // hidden

	// Showing the lower zone with its key command gives it the keyboard focus (p. 100).
	app.ui().key(std::nullopt, "Mod+Alt+E");
	REQUIRE(docking.visible("project", "lower"));
	CHECK(has(element(app, "#lower-zone"), "focused"));
	CHECK(!has(element(app, "#main-zone"), "focused"));
}

TEST_CASE("a panel moves between its zone and a window of its own", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	const TestPanel panel(app);
	ui::Docking& docking = app.appUi().docking();
	docking.setVisible("project", "lower", true);
	docking.showTab("test");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(shown(app, "#test-content"));
	CHECK(*panel.alive == 1);
	// A panel shows while it is its zone's active tab and the zone shows, or while it has a window of its own.
	CHECK(docking.showing("test"));
	CHECK_FALSE(docking.showing("mixer"));
	docking.setVisible("project", "lower", false);
	CHECK_FALSE(docking.showing("test"));
	CHECK(*panel.alive == 1); // it stays while it is hidden
	docking.setVisible("project", "lower", true);

	app.ui().click(std::nullopt, at("tab[panel=test]"), ui::MouseButton::Right, 1, {});
	app.ui().click(std::nullopt, at("#tab-menu-lower menuitem[action=float]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&docking] { return docking.windowOf("test") != nullptr; }));
	const ui::WindowId window = docking.windowOf("test")->id();
	CHECK(docking.showing("test"));
	CHECK(elements(app, "tab[panel=test]").empty());
	CHECK(elements(app, "#test-content").empty());
	CHECK(element(app, "#test-content", window).at("visible") == true);
	CHECK(*panel.alive == 1); // the one in the zone went
	const Json windows = app.ui().windows().at("windows");
	REQUIRE(windows.size() == 2);
	CHECK(windows[1].at("documents")[0].at("title") == "Mixer");

	// Dock puts it back into its zone.
	app.ui().click(window, at("#dock"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&docking] { return docking.windowOf("test") == nullptr; }));
	CHECK(app.shell().find(window) == nullptr);
	CHECK(tabs(app, "lower") ==
		std::vector<std::string>{
			"editor", "mixer", "pool", "chordPads", "sampler", "drumMachine", "modulators", "midiRemote", "test"});
	CHECK(*panel.alive == 1);

	// So does closing its window, which keeps where it was for the next time.
	docking.setFloating("test", true);
	ui::Window* again = docking.windowOf("test");
	REQUIRE(again != nullptr);
	const ui::Rect bounds{120, 140, 640, 400};
	app.shell().setBounds(again->id(), bounds);
	const ui::Rect placed = app.shell().bounds(again->id());
	closeRequest(again->id());
	REQUIRE(app.waitUntil([&docking] { return docking.windowOf("test") == nullptr; }));
	CHECK(shown(app, "tab[panel=test]"));
	const Json saved = docking.layout().at("panels").at("test").at("bounds");
	CHECK(saved == Json{{"x", placed.x}, {"y", placed.y}, {"width", placed.width}, {"height", placed.height}});
	docking.setFloating("test", true);
	REQUIRE(docking.windowOf("test") != nullptr);
	CHECK(app.shell().bounds(docking.windowOf("test")->id()) == placed);
}

TEST_CASE("Tab and Shift+Tab move between the controls of a panel in a window of its own", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	docking.add({"controls", "panel.inspector", "project", "lower", [](Rml::Element& element)
		{
			element.SetInnerRML("<input type='text' id='controls-first'/><input type='text' id='controls-second'/>");
			return std::shared_ptr<void>();
		}});
	docking.setFloating("controls", true);
	app.shell().step(std::chrono::milliseconds(0));
	ui::Window* window = docking.windowOf("controls");
	REQUIRE(window != nullptr);
	app.ui().click(window->id(), at("#controls-first"), ui::MouseButton::Left, 1, {});
	Rml::Context& context = window->context();
	const auto focusedId = [&context]
	{ return context.GetFocusElement() != nullptr ? context.GetFocusElement()->GetId() : std::string(); };
	REQUIRE(focusedId() == "controls-first");

	// The panel's document has no zones: Tab is the document's, not Focus Next's.
	app.ui().key(window->id(), "Tab");
	CHECK(focusedId() == "controls-second");
	app.ui().key(window->id(), "Shift+Tab");
	CHECK(focusedId() == "controls-first");
}

TEST_CASE("documents that live reload loads again are docking windows again", "[ui]")
{
	// A copy of the resources, whose files the test can change.
	const test::TempDir resources;
	std::filesystem::copy(GNUBASE_RESOURCES_DIR, resources.path(), std::filesystem::copy_options::recursive);
	test::UiApp app({1000, 700}, resources.path());
	app.appUi().showProject();
	const TestPanel docked(app);
	const TestPanel floating(app, "floating");
	ui::Docking& docking = app.appUi().docking();
	docking.setVisible("project", "lower", true);
	docking.showTab("test");
	docking.setFloating("floating", true);
	docking.setSize("project", "lower", 200);
	docking.setVisible("project", "left", true);
	docking.showTab("inspector");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(docking.windowOf("floating") != nullptr);
	const ui::WindowId window = docking.windowOf("floating")->id();

	// Set the layout before the reloads: the lower zone's size, a tab hidden through its menu, and the inspector's
	// section order and hidden sections.
	REQUIRE(docking.sections("project", "inspector").size() > 1);
	const std::vector<std::string> inspector = docking.sections("project", "inspector");
	docking.moveSection("project", "inspector", inspector.back(), inspector.front());
	docking.setSectionHidden("project", "inspector", "notepad", true);
	app.ui().click(std::nullopt, at("tab[panel=chordPads]"), ui::MouseButton::Right, 1, {});
	CHECK(has(element(app, "#tab-menu-lower"), "open"));
	app.ui().click(std::nullopt, at("menuitem[tab=chordPads]"), ui::MouseButton::Left, 1, {});
	const std::vector<std::string> lowerTabs{
		"editor", "mixer", "pool", "sampler", "drumMachine", "modulators", "midiRemote", "test"};
	REQUIRE(app.waitUntil([&app, &lowerTabs] { return tabs(app, "lower") == lowerTabs; }));
	waitUntilSaved(app);
	const int lowerHeight = boxOf(app, "#lower-zone", "height");
	CHECK(lowerHeight == 200);
	const std::vector<std::string> inspectorOrder = docking.sections("project", "inspector");
	CHECK(inspectorOrder.front() == inspector.back());
	// The channel strip's and surround pan's sections are hidden by default; notepad was hidden above.
	const std::vector<std::string> hidden{"pre", "eq", "strip", "surround", "notepad"};

	// The project window's document and the panel window's are loaded again, once for each file that changes. What
	// the panels' create returned for the old documents goes, and they fill the new ones.
	for (const char* name : {"project.rml", "panel-window.rml"})
	{
		INFO(name);
		const std::filesystem::path file = resources.path() / "ui" / name;
		std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + std::chrono::seconds(3));
		CHECK(ui::reloadChangedDocuments(app.appUi().rmlui().files(), app.shell()) >= 2);
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(*docked.alive == 1);
		CHECK(*floating.alive == 1);
		CHECK(*docked.late == 0);
		CHECK(*floating.late == 0);
		CHECK(elements(app, "#test-content").size() == 1);
		CHECK(shown(app, "#test-content"));
		CHECK(docking.showing("test"));
		CHECK(element(app, "#floating-content", window).at("visible") == true);
		CHECK(boxOf(app, "#lower-zone", "height") == lowerHeight);
		CHECK(tabs(app, "lower") == lowerTabs);
		CHECK(docking.sections("project", "inspector") == inspectorOrder);
		CHECK(sections(app, ".inspector [sections=inspector]", true) == inspectorOrder);
		for (const Json& section : elements(app, ".inspector [sections=inspector] > [section]"))
		{
			const auto id = section.at("attributes").at("section").get<std::string>();
			CHECK(has(section, "hidden") == (std::count(hidden.begin(), hidden.end(), id) == 1));
		}
		CHECK(shown(app, "#lower-zone"));
	}

	// A project change after the reload runs the reloaded-away event display's project read, which shows the root
	// key: with the old document's elements freed, the display must not touch them, or its root key menu among
	// them (#2265).
	app.call("track.add", {{"type", "audio"}});
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").size() == 1; }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(*docked.alive == 1);
	CHECK(elements(app, "#test-content").size() == 1);
	CHECK(docking.showing("test"));

	// An event that names anything but another document of the same window changes nothing.
	Rml::ElementDocument* project = nullptr;
	for (int i = 0; i < app.main().context().GetNumDocuments(); ++i)
		if (Rml::ElementDocument* document = app.main().context().GetDocument(i);
			document->GetElementById("event-display") != nullptr)
			project = document;
	ui::Window* panelWindow = app.shell().find(window);
	REQUIRE(project != nullptr);
	REQUIRE(panelWindow != nullptr);
	const int dockedCreated = *docked.created;
	const int floatingCreated = *floating.created;
	for (void* named : {static_cast<void*>(project->GetElementById("event-display")),
			 static_cast<void*>(panelWindow->context().GetDocument(0)), static_cast<void*>(project),
			 static_cast<void*>(nullptr)})
	{
		project->DispatchEvent(ui::g_documentReloadEvent, {{"document", Rml::Variant(named)}});
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(*docked.created == dockedCreated);
		CHECK(*floating.created == floatingCreated);
		CHECK(*docked.alive == 1);
		CHECK(elements(app, "#test-content").size() == 1);
		CHECK(docking.showing("test"));
	}

	// A panel window document without #panel-content leaves the window empty. A later reload with #panel-content fills
	// it again, and docking the panel from the emptied window makes it again in its zone.
	const std::filesystem::path panelFile = resources.path() / "ui" / "panel-window.rml";
	const std::filesystem::file_time_type before = std::filesystem::last_write_time(panelFile);
	{
		std::ofstream out(panelFile, std::ios::binary);
		out << R"(<rml><head><title>Panel</title></head><body class="docking">
			<div id="toolbar" class="toolbar"><button id="dock">Dock</button></div></body></rml>)";
	}
	std::filesystem::last_write_time(panelFile, before + std::chrono::seconds(3));
	CHECK(ui::reloadChangedDocuments(app.appUi().rmlui().files(), app.shell()) >= 2);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(*floating.alive == 0);
	CHECK(*floating.late == 0);
	CHECK(!docking.showing("floating"));
	CHECK(app.shell().find(window) != nullptr);
	CHECK(*docked.alive == 1);

	// Loaded again with #panel-content, the window is filled again.
	std::filesystem::copy_file(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "ui" / "panel-window.rml", panelFile,
		std::filesystem::copy_options::overwrite_existing);
	std::filesystem::last_write_time(panelFile, before + std::chrono::seconds(6));
	CHECK(ui::reloadChangedDocuments(app.appUi().rmlui().files(), app.shell()) >= 2);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(*floating.alive == 1);
	CHECK(*floating.late == 0);
	CHECK(docking.showing("floating"));
	CHECK(app.shell().find(window) != nullptr);
	CHECK(elements(app, "#floating-content", window).size() == 1);
	CHECK(element(app, "#floating-content", window).at("visible") == true);
	CHECK(*docked.alive == 1);

	// Hide the left zone again for the toggles below.
	docking.setVisible("project", "left", false);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!shown(app, "#left-zone"));

	// Toggles, keys and splitters show and hide zones.
	app.ui().click(std::nullopt, at("#show-left-zone"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#left-zone"); }));
	CHECK(element(app, "#show-left-zone").at("attributes").contains("checked"));
	CHECK(shown(app, "splitter[for=left]"));
	app.ui().key(std::nullopt, "Mod+Alt+R");
	CHECK(shown(app, "#right-zone"));
	app.ui().click(std::nullopt, middle(app, "splitter[for=right]"), ui::MouseButton::Left, 2, {});
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#right-zone"); }));
	waitUntilSaved(app);
	CHECK(savedLayout(app).at("windows").at("project").at("zones").at("right").at("visible") == false);

	// A tab shows its panel, and the tab menu hides tabs.
	app.ui().click(std::nullopt, at("tab[panel=mixer]"), ui::MouseButton::Left, 1, {});
	waitUntilSaved(app);
	CHECK(savedLayout(app).at("windows").at("project").at("zones").at("lower").at("active") == "mixer");
	CHECK(!docking.showing("test"));
	app.ui().click(std::nullopt, at("tab[panel=pool]"), ui::MouseButton::Right, 1, {});
	CHECK(has(element(app, "#tab-menu-lower"), "open"));
	app.ui().click(std::nullopt, at("menuitem[tab=pool]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&app]
		{
			return tabs(app, "lower") ==
				std::vector<std::string>{
					"editor", "mixer", "sampler", "drumMachine", "modulators", "midiRemote", "test"};
		}));

	// Without #panel-content again, the window is empty and the panel has to be made again in its zone when the
	// window's Dock button puts it back.
	{
		std::ofstream out(panelFile, std::ios::binary);
		out << R"(<rml><head><title>Panel</title></head><body class="docking">
			<div id="toolbar" class="toolbar"><button id="dock">Dock</button></div></body></rml>)";
	}
	std::filesystem::last_write_time(panelFile, before + std::chrono::seconds(9));
	CHECK(ui::reloadChangedDocuments(app.appUi().rmlui().files(), app.shell()) >= 2);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(*floating.alive == 0);
	CHECK(*floating.late == 0);
	CHECK(!docking.showing("floating"));
	CHECK(app.shell().find(window) != nullptr);
	CHECK(*docked.alive == 1);
	app.ui().click(window, at("#dock"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&docking] { return docking.windowOf("floating") == nullptr; }));
	CHECK(app.shell().find(window) == nullptr);
	CHECK(tabs(app, "lower") ==
		std::vector<std::string>{
			"editor", "mixer", "sampler", "drumMachine", "modulators", "midiRemote", "test", "floating"});
	CHECK(*floating.alive == 1);
	CHECK(*floating.late == 0);
	CHECK(*docked.alive == 1);

	// The event display destroyed after the reload, with its old document closed and its listeners off it, ends
	// cleanly: the app restarts and shows a project window again.
	app.restart();
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, "#event-display").size() == 1);
	CHECK(app.call("project.get").at("tracks").size() == 0);

	// A reload and the app's end in the same frame, before the context's next update frees the old document:
	// every listener came off the old root and document in clearElements, so their going calls OnDetach on
	// nothing freed.
	const std::filesystem::path projectFile = resources.path() / "ui" / "project.rml";
	std::filesystem::last_write_time(
		projectFile, std::filesystem::last_write_time(projectFile) + std::chrono::seconds(3));
	CHECK(ui::reloadChangedDocuments(app.appUi().rmlui().files(), app.shell()) >= 1);
	app.restart(); // no step between the reload and this
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, "#event-display").size() == 1);
}

TEST_CASE("the layout comes back exactly after a restart", "[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	docking.setVisible("project", "channel", true);
	docking.setVisible("project", "left", true);
	docking.setVisible("project", "lower", true);
	docking.setVisible("project", "statusLine", true);
	docking.setVisible("project", "overviewLine", false);
	docking.setSize("project", "channel", 230);
	docking.setSize("project", "left", 310);
	docking.setSize("project", "lower", 190);
	docking.moveTab("visibility", "inspector");
	docking.showTab("inspector");
	docking.setTabHidden("meter", true);
	docking.setFloating("mixer", true);
	REQUIRE(docking.windowOf("mixer") != nullptr);
	app.shell().setBounds(docking.windowOf("mixer")->id(), {200, 150, 600, 380});
	const ui::Rect bounds = app.shell().bounds(docking.windowOf("mixer")->id());
	// The window's bounds are saved within half a second of a move.
	REQUIRE(app.waitUntil(
		[&docking, &bounds]
		{
			const Json saved = docking.layout().at("panels").at("mixer").value("bounds", Json());
			return saved == Json{{"x", bounds.x}, {"y", bounds.y}, {"width", bounds.width}, {"height", bounds.height}};
		}));
	waitUntilSaved(app);

	const auto snapshot = [&app]
	{
		Json result;
		for (const char* selector : {"#channel-zone", "#left-zone", "#main-zone", "#lower-zone", "#right-zone",
				 "#toolbar", "#status-line", "#info-line", "#transport-bar", ".overview"})
		{
			const Json found = elements(app, selector);
			result[selector] = found.size() == 1 && found[0].at("visible").get<bool>() ? found[0].at("box") : Json();
		}
		result["left"] = tabs(app, "left");
		result["lower"] = tabs(app, "lower");
		result["right"] = tabs(app, "right");
		result["active"] = element(app, "#left-zone tab:selected").at("attributes").at("panel");
		return result;
	};
	const Json before = snapshot();
	const Json layout = docking.layout();
	CHECK(before["left"] == Json{"visibility", "inspector", "lowerEditorInspector"});
	CHECK(before["lower"] == Json{"editor", "pool", "chordPads", "sampler", "drumMachine", "modulators", "midiRemote"});
	CHECK(before["right"] == Json{"media", "automation", "controlRoomPanel", "instruments", "history", "quantize"});
	CHECK(before["active"] == "inspector");

	app.restart();
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.appUi().docking().layout() == layout);
	CHECK(snapshot() == before);
	ui::Window* mixer = app.appUi().docking().windowOf("mixer");
	REQUIRE(mixer != nullptr);
	CHECK(app.shell().bounds(mixer->id()) == bounds);
}

TEST_CASE("a floating panel learns sections and follows its owning window's setup changes", "[ui]")
{
	const int height = GENERATE(600, 684);
	CAPTURE(height);
	bool added = false;
	test::UiApp app({1024, height});
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	ui::Docking& docking = app.appUi().docking();
	const auto fill = [&added](Rml::Element& root)
	{
		std::string rml =
			R"(<div sections="panelRouting"><div id="panel-source" section="source" label="Source">)"
			R"(Source</div><div id="panel-sends" section="sends" label="Sends" default="hidden">Sends</div>)";
		if (added)
			rml += R"(<div id="panel-destination" section="destination" label="Destination" default="hidden">)"
				   R"(Destination</div>)";
		rml += R"(</div><button id="panel-local" type="toggle" toggle="left">Local</button>)"
			   R"(<button id="panel-setup" menu="panel-routing-menu">Set up Routing</button>)"
			   R"(<menu id="panel-routing-menu" class="setup-pane"><div setup="panelRouting"/></menu>)";
		root.SetInnerRML(rml);
		ui::sectionsAdded(root);
	};
	docking.add({"routingSource", "panel.visibility", "project", "lower", [fill](Rml::Element& root)
		{
			fill(root);
			return std::shared_ptr<void>();
		}});
	const Json history = app.call("history.get").at("position");
	docking.setFloating("routingSource", true);
	const ui::Window* detached = docking.windowOf("routingSource");
	REQUIRE(detached != nullptr);
	const ui::WindowId window = detached->id();
	app.shell().setBounds(window, {0, 0, 1024, height});
	app.ui().screenshot(window, {});
	const bool left = docking.visible("project", "left");
	app.ui().click(window, at("#panel-local"), ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(docking.visible("project", "left") == left);
	CHECK(element(app, "#panel-local", window).at("attributes").contains("checked"));
	CHECK(docking.sections("project", "panelRouting") == Names{"source", "sends"});
	CHECK(has(element(app, "#panel-sends", window), "hidden"));
	app.ui().click(window, at("#panel-setup"), ui::MouseButton::Left, 1, {});
	REQUIRE(elements(app, "#panel-routing-menu [setup-section=sends]", window).size() == 1);
	app.ui().click(window, at("#panel-routing-menu [setup-section=sends]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return !has(element(app, "#panel-sends", window), "hidden"); }));
	docking.add({"routingPeer", "panel.editor", "project", "lower", [fill](Rml::Element& root)
		{
			fill(root);
			return std::shared_ptr<void>();
		}});
	docking.setFloating("routingPeer", true);
	const ui::Window* peer = docking.windowOf("routingPeer");
	REQUIRE(peer != nullptr);
	const ui::WindowId peerWindow = peer->id();
	app.shell().setBounds(peerWindow, {0, 0, 1024, height});
	CHECK(!has(element(app, "#panel-sends", peerWindow), "hidden"));
	// An edit outside this document refreshes both its content and the setup button.
	docking.setSectionHidden("project", "panelRouting", "sends", true);
	REQUIRE(app.waitUntil([&] { return has(element(app, "#panel-sends", window), "hidden"); }));
	CHECK(!element(app, "#panel-routing-menu [setup-section=sends]", window).at("attributes").contains("checked"));
	CHECK(has(element(app, "#panel-sends", peerWindow), "hidden"));
	CHECK(!element(app, "#panel-routing-menu [setup-section=sends]", peerWindow).at("attributes").contains("checked"));
	docking.setSectionHidden("project", "panelRouting", "sends", false);
	REQUIRE(app.waitUntil([&] { return !has(element(app, "#panel-sends", window), "hidden"); }));
	app.ui().key(window, "Escape");
	// A rebuilt component can add a section after the floating window was filled.
	added = true;
	Rml::Element* content = detached->context().GetDocument(0)->GetElementById("panel-content");
	REQUIRE(content != nullptr);
	fill(*content);
	CHECK(docking.sections("project", "panelRouting") == Names{"source", "sends", "destination"});
	CHECK(has(element(app, "#panel-destination", window), "hidden"));
	CHECK(!has(element(app, "#panel-sends", window), "hidden"));
	CHECK(elements(app, "#panel-routing-menu [setup-section=sends]", window).size() == 1);
	CHECK(elements(app, "#panel-routing-menu [setup-section=destination]", peerWindow).size() == 1);
	app.ui().click(window, at("#panel-setup"), ui::MouseButton::Left, 1, {});
	app.ui().click(window, at("#panel-routing-menu [setup-section=destination]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return !has(element(app, "#panel-destination", window), "hidden"); }));
	CHECK(element(app, "#panel-routing-menu [setup-section=destination]", peerWindow)
			.at("attributes")
			.contains("checked"));
	app.ui().key(window, "Escape");
	app.ui().click(window, at("#dock"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return docking.windowOf("routingSource") == nullptr; }));
	CHECK(!has(element(app, "#panel-destination"), "hidden"));
	CHECK(!has(element(app, "#panel-sends"), "hidden"));
	CHECK(app.call("history.get").at("position") == history);
}

TEST_CASE("a setup pane shows, hides and reorders a window's sections, as ui.layout does", "[ui]")
{
	test::UiApp app({1000, 700});
	showSections(app);
	CHECK(sections(app, "#channel-1") == Names{"routing", "inserts", "sends", "fader"}); // eq is hidden by default
	CHECK(sections(app, "#channel-2", true) == Names{"routing", "inserts", "eq", "sends", "fader"});
	CHECK(paneItems(app) == Names{"routing*", "inserts*", "eq", "sends*", "fader*"});
	CHECK(element(app, "[setup-section=eq]").at("text") == "EQ");

	// The pane stays open while its items show and hide sections.
	app.ui().click(std::nullopt, at("#window-layout"), ui::MouseButton::Left, 1, {});
	REQUIRE(has(element(app, "#layout-pane"), "open"));
	app.ui().click(std::nullopt, at("[setup-section=eq]"), ui::MouseButton::Left, 1, {});
	app.ui().click(std::nullopt, at("[setup-section=inserts]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return sections(app, "#channel-1") == Names{"routing", "eq", "sends", "fader"}; }));
	CHECK(sections(app, "#channel-2") == Names{"routing", "eq", "sends", "fader"});
	CHECK(paneItems(app) == Names{"routing*", "inserts", "eq*", "sends*", "fader*"});
	CHECK(has(element(app, "#layout-pane"), "open"));

	// An item dragged onto another takes its place, in the pane and in every channel, between the channel's name and
	// its footer.
	app.ui().drag(std::nullopt, middle(app, "[setup-section=fader]"), middle(app, "[setup-section=routing]"));
	REQUIRE(app.waitUntil(
		[&app] { return sections(app, "#channel-1", true) == Names{"fader", "routing", "inserts", "eq", "sends"}; }));
	CHECK(sections(app, "#channel-2", true) == Names{"fader", "routing", "inserts", "eq", "sends"});
	CHECK(paneItems(app) == Names{"fader*", "routing*", "inserts", "eq*", "sends*"});
	CHECK(has(element(app, "#layout-pane"), "open"));
	const Json children = elements(app, "#channel-1 > *");
	CHECK(has(children.front(), "channel-name"));
	CHECK(has(children.back(), "channel-footer"));

	// The pane's other items show and hide strips and zones.
	app.ui().click(std::nullopt, at("#layout-pane [toggle=left]"), ui::MouseButton::Left, 1, {});
	app.ui().click(std::nullopt, at("#layout-pane [toggle=meterBridge]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#left-zone") && !shown(app, "#meter-bridge"); }));

	waitUntilSaved(app);
	CHECK(savedLayout(app).at("windows").at("test").at("sections").at("channel") ==
		Json{{"order", {"fader", "routing", "inserts", "eq", "sends"}}, {"hidden", {"inserts"}}});

	// Any client changes them through the user setting, as MCP and Lua do. Names that aren't sections are ignored.
	Json layout = savedLayout(app);
	layout["windows"]["test"]["sections"]["channel"] = {
		{"order", {"sends", "mixer", "fader", "routing", "inserts", "eq"}}, {"hidden", {"routing"}}};
	app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	REQUIRE(app.waitUntil(
		[&app] { return sections(app, "#channel-1", true) == Names{"sends", "fader", "routing", "inserts", "eq"}; }));
	CHECK(sections(app, "#channel-2") == Names{"sends", "fader", "inserts", "eq"});
	CHECK(paneItems(app) == Names{"sends*", "fader*", "routing", "inserts*", "eq*"});

	// A set saved before some of its sections existed doesn't know them: one its order and hidden list don't name
	// goes after the section before it in the document, with its default, so EQ stays hidden.
	layout["windows"]["test"]["sections"]["channel"] = {{"order", {"sends", "fader"}}, {"hidden", {"routing"}}};
	app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	REQUIRE(app.waitUntil(
		[&app] { return sections(app, "#channel-1", true) == Names{"routing", "inserts", "eq", "sends", "fader"}; }));
	CHECK(sections(app, "#channel-2") == Names{"inserts", "sends", "fader"});
	CHECK(paneItems(app) == Names{"routing", "inserts*", "eq", "sends*", "fader*"});

	// Showing or hiding a section saves the order with the hidden list, so the set knows EQ from then on.
	app.appUi().docking().setSectionHidden("test", "channel", "inserts", true);
	waitUntilSaved(app);
	CHECK(savedLayout(app).at("windows").at("test").at("sections").at("channel") ==
		Json{{"order", {"routing", "inserts", "eq", "sends", "fader"}}, {"hidden", {"routing", "inserts", "eq"}}});

	// The engine API checks the setting's shape.
	Json bad = layout;
	bad["windows"]["test"]["sections"]["channel"]["order"] = "fader";
	CHECK(!engine::Client(app.engine()).call("settings.set", {{"key", "ui.layout"}, {"value", bad}}).ok());

	// Back to the defaults.
	app.call("settings.reset", {{"key", "ui.layout"}});
	REQUIRE(
		app.waitUntil([&app] { return sections(app, "#channel-1") == Names{"routing", "inserts", "sends", "fader"}; }));
	CHECK(paneItems(app) == Names{"routing*", "inserts*", "eq", "sends*", "fader*"});
}

TEST_CASE("keys go through a setup pane's buttons, show and hide sections and move them", "[ui]")
{
	test::UiApp app({1000, 700});
	showSections(app);
	app.ui().click(std::nullopt, at("#window-layout"), ui::MouseButton::Left, 1, {});
	REQUIRE(has(element(app, "#layout-pane"), "open"));
	// The zone, strip or section of the button that has the focus.
	const auto focused = [&app]
	{
		const Rml::Element* focus = app.main().context().GetFocusElement();
		REQUIRE(focus != nullptr);
		return focus->GetAttribute<Rml::String>("toggle", focus->GetAttribute<Rml::String>("setup-section", ""));
	};
	const auto press = [&app, &focused](const char* keys)
	{
		app.ui().key(std::nullopt, keys);
		app.shell().step(std::chrono::milliseconds(0));
		return focused();
	};

	// Down and Up go through the zone and strip toggles and the section buttons, round the ends.
	Names stops;
	for (int i = 0; i < 8; ++i)
		stops.push_back(press("Down"));
	CHECK(stops == Names{"meterBridge", "left", "routing", "inserts", "eq", "sends", "fader", "meterBridge"});
	CHECK(press("Up") == "fader");
	CHECK(press("Up") == "sends");
	CHECK(press("Up") == "eq");

	// Space and Enter show and hide the focused button's section, and the pane stays open.
	CHECK(press("Space") == "eq");
	REQUIRE(app.waitUntil(
		[&app] { return sections(app, "#channel-1") == Names{"routing", "inserts", "eq", "sends", "fader"}; }));
	CHECK(press("Up") == "inserts");
	CHECK(press("Enter") == "inserts");
	REQUIRE(app.waitUntil([&app] { return sections(app, "#channel-1") == Names{"routing", "eq", "sends", "fader"}; }));
	CHECK(paneItems(app) == Names{"routing*", "inserts", "eq*", "sends*", "fader*"});
	CHECK(has(element(app, "#layout-pane"), "open"));

	// Alt+Down and Alt+Up move the focused button's section one place, in the pane and in every channel, and the
	// button keeps the focus; at an end they do nothing.
	CHECK(press("Alt+Down") == "inserts");
	CHECK(paneItems(app) == Names{"routing*", "eq*", "inserts", "sends*", "fader*"});
	CHECK(sections(app, "#channel-2", true) == Names{"routing", "eq", "inserts", "sends", "fader"});
	CHECK(press("Alt+Up") == "inserts");
	CHECK(press("Alt+Up") == "inserts");
	CHECK(paneItems(app) == Names{"inserts", "routing*", "eq*", "sends*", "fader*"});
	CHECK(press("Alt+Up") == "inserts");
	CHECK(paneItems(app) == Names{"inserts", "routing*", "eq*", "sends*", "fader*"});
	CHECK(press("Down") == "routing"); // Up and Down follow the new order
	CHECK(has(element(app, "#layout-pane"), "open"));
	waitUntilSaved(app);
	CHECK(savedLayout(app).at("windows").at("test").at("sections").at("channel") ==
		Json{{"order", {"inserts", "routing", "eq", "sends", "fader"}}, {"hidden", {"inserts"}}});
}

TEST_CASE("the order and visibility of sections come back after a restart", "[ui]")
{
	test::UiApp app({1000, 700});
	showSections(app);
	ui::Docking& docking = app.appUi().docking();
	docking.moveSection("test", "channel", "sends", "routing");
	docking.setSectionHidden("test", "channel", "fader", true);
	docking.setSectionHidden("test", "channel", "eq", false);
	CHECK(docking.sections("test", "channel") == Names{"sends", "routing", "inserts", "eq", "fader"});
	const Names shownBefore = sections(app, "#channel-2");
	CHECK(shownBefore == Names{"sends", "routing", "inserts", "eq"});
	const Names itemsBefore = paneItems(app);
	waitUntilSaved(app);
	const Json layout = docking.layout();

	app.restart();
	showSections(app);
	CHECK(app.appUi().docking().layout() == layout);
	CHECK(sections(app, "#channel-1") == shownBefore);
	CHECK(sections(app, "#channel-2") == shownBefore);
	CHECK(paneItems(app) == itemsBefore);
}

TEST_CASE("containers of sections added or rebuilt after attach show the user's order and hidden sections", "[ui]")
{
	test::UiApp app({1000, 700});
	Rml::ElementDocument& document = app.show("sections.rml");
	ui::Docking& docking = app.appUi().docking();
	docking.attach("test", document);
	docking.moveSection("test", "channel", "fader", "routing");
	docking.setSectionHidden("test", "channel", "inserts", true);
	const Names order{"fader", "routing", "inserts", "eq", "sends"};
	const Names shownOrder{"fader", "routing", "sends"};

	// A new channel takes them at once, between its name and its footer.
	addChannel(app, document, "channel-3");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(sections(app, "#channel-3", true) == order);
	CHECK(sections(app, "#channel-3") == shownOrder);
	const Json children = elements(app, "#channel-3 > *");
	CHECK(has(children.front(), "channel-name"));
	CHECK(has(children.back(), "channel-footer"));

	// So does a channel whose sections were rebuilt.
	Rml::Element* rebuilt = document.GetElementById("channel-1");
	REQUIRE(rebuilt != nullptr);
	rebuilt->SetInnerRML(R"(<div section="routing" label="Routing"/><div section="inserts" label="Inserts"/>
		<div section="eq" label="EQ" default="hidden"/><div section="sends" label="Sends"/>
		<div section="fader" label="Fader"/>)");
	docking.arrangeSections(*rebuilt);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(sections(app, "#channel-1", true) == order);
	CHECK(sections(app, "#channel-1") == shownOrder);
	CHECK(paneItems(app) == Names{"fader*", "routing*", "inserts", "eq", "sends*"});

	// A setup pane that comes later gets the set's buttons in the user's order.
	Rml::Element* menu = document.GetElementById("layout-pane");
	REQUIRE(menu != nullptr);
	Rml::Element* pane = menu->AppendChild(document.CreateElement("div"));
	pane->SetId("later-pane");
	pane->SetAttribute("setup", "channel");
	docking.arrangeSections(*pane);
	Names items;
	for (const Json& item : elements(app, "#later-pane [setup-section]"))
		items.push_back(item.at("attributes").at("setup-section").get<std::string>() +
			(item.at("attributes").contains("checked") ? "*" : ""));
	CHECK(items == Names{"fader*", "routing*", "inserts", "eq", "sends*"});

	// A setup pane beside element gets its buttons in the user's order and checked when a channel is arranged.
	Rml::Element* outside =
		document.GetElementById("layout-pane")->GetParentNode()->AppendChild(document.CreateElement("div"));
	outside->SetId("outside-pane");
	outside->SetAttribute("setup", "channel");
	docking.arrangeSections(*rebuilt);
	Names outsideItems;
	for (const Json& item : elements(app, "#outside-pane [setup-section]"))
		outsideItems.push_back(item.at("attributes").at("setup-section").get<std::string>() +
			(item.at("attributes").contains("checked") ? "*" : ""));
	CHECK(outsideItems == Names{"fader*", "routing*", "inserts", "eq", "sends*"});

	// Later changes reach the new channel like the others.
	docking.setSectionHidden("test", "channel", "eq", false);
	CHECK(sections(app, "#channel-3") == Names{"fader", "routing", "eq", "sends"});
	CHECK(sections(app, "#channel-2") == Names{"fader", "routing", "eq", "sends"});
}

TEST_CASE("a window without containers of sections learns a set from the first container that appears", "[ui]")
{
	test::UiApp app({1000, 700});
	// The user's order and hidden sections from before, e.g. from a project that had channels.
	Json layout = Json::object();
	layout["windows"]["test"]["sections"]["channel"] = {
		{"order", {"sends", "fader", "routing", "inserts", "eq"}}, {"hidden", {"routing"}}};
	app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	ui::Docking& docking = app.appUi().docking();
	REQUIRE(app.waitUntil([&docking, &layout] { return docking.layout() == layout; }));

	Rml::ElementDocument& document = app.show("sections-later.rml");
	docking.attach("test", document);
	CHECK(paneItems(app).empty());
	CHECK(docking.sections("test", "channel").empty());
	const auto saveDisabled = [&app] { return element(app, "#save-preset").at("attributes").contains("disabled"); };
	CHECK(saveDisabled()); // a preset would have no order

	// An element that isn't in a docking window's document is left alone: no set is learned from it.
	const Rml::ElementPtr loose = document.CreateElement("div");
	loose->SetAttribute("sections", "channel");
	loose->AppendChild(document.CreateElement("div"))->SetAttribute("section", "routing");
	docking.arrangeSections(*loose);
	CHECK(paneItems(app).empty());

	// The first channel fills the setup pane and is arranged at once.
	addChannel(app, document, "channel-1");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(paneItems(app) == Names{"sends*", "fader*", "routing", "inserts*", "eq*"});
	CHECK(element(app, "[setup-section=eq]").at("text") == "EQ");
	CHECK(sections(app, "#channel-1") == Names{"sends", "fader", "inserts", "eq"});
	CHECK(docking.sections("test", "channel") == Names{"sends", "fader", "routing", "inserts", "eq"});
	CHECK(!saveDisabled());

	// The next one follows it, and the pane works as on a window that had channels from the start.
	addChannel(app, document, "channel-2");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(sections(app, "#channel-2") == Names{"sends", "fader", "inserts", "eq"});
	CHECK(paneItems(app).size() == 5);
	app.ui().click(std::nullopt, at("#window-layout"), ui::MouseButton::Left, 1, {});
	app.ui().click(std::nullopt, at("[setup-section=routing]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&app] { return sections(app, "#channel-2") == Names{"sends", "fader", "routing", "inserts", "eq"}; }));
	CHECK(sections(app, "#channel-1") == Names{"sends", "fader", "routing", "inserts", "eq"});
}

TEST_CASE("a container or setup pane with an empty set name is ignored", "[ui]")
{
	test::UiApp app({1000, 700});
	Rml::ElementDocument& document = app.show("sections.rml");
	ui::Docking& docking = app.appUi().docking();
	docking.attach("test", document);
	app.shell().step(std::chrono::milliseconds(0));

	Rml::Element* zone = document.GetElementById("main-zone");
	REQUIRE(zone != nullptr);
	Rml::Element* container = zone->AppendChild(document.CreateElement("div"));
	container->SetId("empty-set");
	container->SetAttribute("sections", "");
	container->SetInnerRML(R"(<div section="eq" label="EQ"/>)");
	Rml::Element* pane =
		document.GetElementById("layout-pane")->GetParentNode()->AppendChild(document.CreateElement("div"));
	pane->SetId("empty-setup");
	pane->SetAttribute("setup", "");
	docking.arrangeSections(*container);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(docking.sections("test", "").empty());
	CHECK(elements(app, "#empty-setup [setup-section]").empty());
	CHECK(paneItems(app) == Names{"routing*", "inserts*", "eq", "sends*", "fader*"});
}

TEST_CASE("a set learns the sections that later containers bring, and keeps saved ones it doesn't know", "[ui]")
{
	test::UiApp app({1000, 700});
	ui::Docking& docking = app.appUi().docking();
	const auto saved = [&app]
	{
		waitUntilSaved(app);
		return savedLayout(app).at("windows").at("test").at("sections").at("channel");
	};

	SECTION("with its defaults")
	{
		// The first channel has no EQ; the next one's comes in its place, hidden by default.
		Rml::ElementDocument& document = app.show("sections-later.rml");
		docking.attach("test", document);
		addChannel(app, document, "midi", false);
		addChannel(app, document, "audio");
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(paneItems(app) == Names{"routing*", "inserts*", "eq", "sends*", "fader*"});
		CHECK(sections(app, "#audio") == Names{"routing", "inserts", "sends", "fader"});
		CHECK(docking.sections("test", "channel") == Names{"routing", "inserts", "eq", "sends", "fader"});
	}

	SECTION("with the user's layout")
	{
		// From a project with audio channels: EQ first and shown.
		Json layout = Json::object();
		layout["windows"]["test"]["sections"]["channel"] = {
			{"order", {"eq", "routing", "inserts", "sends", "fader"}}, {"hidden", {"inserts"}}};
		app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
		REQUIRE(app.waitUntil([&docking, &layout] { return docking.layout() == layout; }));
		Rml::ElementDocument& document = app.show("sections-later.rml");
		docking.attach("test", document);
		addChannel(app, document, "midi", false);
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(paneItems(app) == Names{"routing*", "inserts", "sends*", "fader*"});

		// Changes in the pane keep EQ's place and visibility in ui.layout.
		docking.setSectionHidden("test", "channel", "sends", true);
		docking.moveSection("test", "channel", "fader", "routing");
		CHECK(saved() ==
			Json{{"order", {"eq", "fader", "routing", "inserts", "sends"}}, {"hidden", {"inserts", "sends"}}});

		// A channel with EQ brings it: the pane gets its button, and it shows where the user's layout has it.
		addChannel(app, document, "audio");
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(paneItems(app) == Names{"eq*", "fader*", "routing*", "inserts", "sends"});
		CHECK(element(app, "[setup-section=eq]").at("text") == "EQ");
		CHECK(sections(app, "#audio") == Names{"eq", "fader", "routing"});
		CHECK(sections(app, "#midi") == Names{"fader", "routing"});
		docking.setSectionHidden("test", "channel", "routing", true);
		CHECK(saved() ==
			Json{{"order", {"eq", "fader", "routing", "inserts", "sends"}},
				{"hidden", {"routing", "inserts", "sends"}}});
	}

	SECTION("with a saved order and no hidden list")
	{
		// After a drag that put EQ first: EQ, which the first channel doesn't have, still has its default, hidden,
		// and keeps its place.
		Json layout = Json::object();
		layout["windows"]["test"]["sections"]["channel"] = {{"order", {"eq", "routing", "sends", "inserts", "fader"}}};
		app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
		REQUIRE(app.waitUntil([&docking, &layout] { return docking.layout() == layout; }));
		Rml::ElementDocument& document = app.show("sections-later.rml");
		docking.attach("test", document);
		addChannel(app, document, "midi", false);
		app.shell().step(std::chrono::milliseconds(0));
		docking.setSectionHidden("test", "channel", "fader", true);
		CHECK(saved() ==
			Json{
				{"order", {"eq", "routing", "sends", "inserts", "fader"}}, {"hidden", {"fader"}}, {"default", {"eq"}}});

		// A channel with EQ brings it hidden, in its place.
		addChannel(app, document, "audio");
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(paneItems(app) == Names{"eq", "routing*", "sends*", "inserts*", "fader"});
		CHECK(sections(app, "#audio") == Names{"routing", "sends", "inserts"});

		// Showing another section, now that the window knows EQ, saves its visibility like any other's.
		docking.setSectionHidden("test", "channel", "fader", false);
		CHECK(saved() == Json{{"order", {"eq", "routing", "sends", "inserts", "fader"}}, {"hidden", {"eq"}}});
	}
}

TEST_CASE("a window learns a set from containers in a docked panel's content", "[ui]")
{
	test::UiApp app({1000, 700});
	Json layout = Json::object();
	layout["windows"]["test"]["sections"]["channel"] = {
		{"order", {"fader", "routing", "eq", "sends"}}, {"hidden", {"eq", "sends"}}};
	app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	ui::Docking& docking = app.appUi().docking();
	REQUIRE(app.waitUntil([&docking, &layout] { return docking.layout() == layout; }));

	// The panel makes its channel only when it shows, after attach has looked at the document.
	docking.add({"channels", "panel.channel", "test", "left", [](Rml::Element& element)
		{
			element.SetInnerRML(R"(<div id="panel-channel" class="channel" sections="channel">
				<div section="routing" label="Routing"/><div section="eq" label="EQ"/>
				<div section="sends" label="Sends"/><div section="fader" label="Fader"/></div>)");
			return std::shared_ptr<void>();
		}});
	docking.attach("test", app.show("sections-later.rml"));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(paneItems(app) == Names{"fader*", "routing*", "eq", "sends"});
	CHECK(sections(app, "#panel-channel") == Names{"fader", "routing"});
}

namespace
{
	ui::Display leftMonitor()
	{
		return {1, "Left", {0, 0, 1920, 1080}, {0, 0, 1920, 1040}, 1.0F};
	}

	ui::Display rightMonitor()
	{
		return {2, "Right", {1920, 0, 2560, 1440}, {1920, 0, 2560, 1400}, 1.0F};
	}

	// tests/data/ui/strips.rml as the docking window "test", on the fake window system with two monitors (#1322): two
	// strips above its zones (toolbar, infoBar) and one below them (statusBar), the last two registered as movable and
	// only statusBar with content that floats.
	struct FakeStrips
	{
		explicit FakeStrips(const Json& layout = Json::object(), bool ownMenu = false,
			std::vector<ui::Display> displays = {leftMonitor(), rightMonitor()},
			test::Coordinates coordinates = test::Coordinates::Points)
			: laidOut(layout.empty() || client.call("settings.set", {{"key", "ui.layout"}, {"value", layout}}).ok()),
			  ui(std::move(displays), coordinates)
		{
			// ownMenu: the strip's content makes a context menu of its own, as the transport bar's does.
			docking.addStrip({"statusBar", "test", "windowLayout.statusLine", [this, ownMenu](Rml::Element& element)
				{
					element.SetInnerRML(ownMenu
							? "<div id='status-content'>Status</div><menu id='status-menu'>"
							  "<menuitem type='toggle' strip-place='top'>Dock at Top</menuitem>"
							  "<menuitem type='toggle' strip-place='bottom'>Dock at Bottom</menuitem>"
							  "<menuitem type='toggle' strip-place='floating'>Float in Window</menuitem></menu>"
							: "<div id='status-content'>Status</div>");
					++*alive;
					return std::shared_ptr<void>(nullptr, [count = alive](void*) { --*count; });
				}});
			// The info strip can dock at the top or bottom but has no content to float.
			docking.addStrip({"infoBar", "test", "windowLayout.infoLine", {}});
			document = mainWindow.context().LoadDocument(
				(std::filesystem::path(GNUBASE_TEST_DATA_DIR) / "ui" / "strips.rml").generic_u8string());
			REQUIRE(document != nullptr);
			document->Show();
			docking.attach("test", *document);
		}

		// Steps until done() is true, as the app's event loop does.
		bool waitUntil(const std::function<bool()>& done)
		{
			const auto end = std::chrono::steady_clock::now() + test::g_waitTimeout;
			while (!done())
			{
				if (std::chrono::steady_clock::now() > end)
					return false;
				binding.update();
				ui.shell.step(std::chrono::milliseconds(1));
			}
			return true;
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			const engine::Result result = client.call(command, parameters);
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		Json saved() { return call("settings.get", {{"key", "ui.layout"}}).at("value"); }

		// The element's index among its parent's children.
		static int indexOf(Rml::Element& element)
		{
			int at = 0;
			for (const Rml::Element* child = element.GetParentNode()->GetFirstChild(); child != nullptr;
				child = child->GetNextSibling(), ++at)
				if (child == &element)
					return at;
			return -1;
		}

		// The document of the window a floating strip shows in: the one with #strip.
		Rml::ElementDocument* stripDocument()
		{
			const ui::Window* window = docking.stripWindow("statusBar");
			if (window == nullptr)
				return nullptr;
			for (int i = 0; i < window->context().GetNumDocuments(); ++i)
				if (Rml::ElementDocument* document = window->context().GetDocument(i))
					if (document->GetElementById("strip") != nullptr)
						return document;
			return nullptr;
		}

		engine::Engine engine;
		engine::Client client{engine};
		bool laidOut;
		test::FakeUi ui;
		ui::Window& mainWindow = ui.shell.open({});
		ui::WindowId main = mainWindow.id();
		ui::EngineBinding binding{engine, [this] { ui.shell.wake(); }};
		ui::StringTable strings{std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json"};
		ui::Docking docking{engine, binding, ui.shell, strings,
			std::filesystem::path(GNUBASE_RESOURCES_DIR) / "ui" / "panel-window.rml"};
		Rml::ElementDocument* document = nullptr;
		std::shared_ptr<int> alive = std::make_shared<int>(0);
	};
}

TEST_CASE("a strip docks at the top or bottom of its window, floats in a window of its own and docks back", "[unit]")
{
	FakeStrips f;
	REQUIRE(f.laidOut);
	Rml::Element* zones = f.document->QuerySelector(".zones");
	Rml::Element* toolbar = f.document->GetElementById("toolbar");
	Rml::Element* status = f.document->GetElementById("status");
	REQUIRE(zones != nullptr);
	REQUIRE(toolbar != nullptr);
	REQUIRE(status != nullptr);
	// The defaults: the toolbar above the zones, the status strip below them.
	CHECK(f.indexOf(*toolbar) < f.indexOf(*zones));
	CHECK(f.indexOf(*status) > f.indexOf(*zones));
	CHECK(f.docking.stripPlace("test", "statusBar") == "bottom");
	CHECK(f.docking.stripPlace("test", "toolbar") == "top");

	// Dock the status strip at the top, saved in ui.layout.
	f.docking.setStripPlace("test", "statusBar", "top");
	CHECK(f.indexOf(*status) < f.indexOf(*zones));
	CHECK(f.docking.stripPlace("test", "statusBar") == "top");
	REQUIRE(f.waitUntil([&f] { return f.saved() == f.docking.layout(); }));
	CHECK(f.saved().at("windows").at("test").at("strips").at("statusBar") == Json{{"visible", true}, {"place", "top"}});

	// Another client docks it at the bottom through ui.layout, as MCP and Lua do.
	Json layout = f.saved();
	layout["windows"]["test"]["strips"]["statusBar"] = {{"visible", true}, {"place", "bottom"}};
	f.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	REQUIRE(f.waitUntil([&f, status, zones] { return f.indexOf(*status) > f.indexOf(*zones); }));
	CHECK(f.docking.stripPlace("test", "statusBar") == "bottom");

	// The toolbar isn't registered as movable: ui.layout can't float it, only dock it.
	layout["windows"]["test"]["strips"]["toolbar"] = {{"visible", true}, {"place", "floating"}};
	f.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	REQUIRE(f.waitUntil([&f, layout] { return f.docking.layout() == layout; }));
	CHECK(f.docking.stripWindow("toolbar") == nullptr);
	CHECK(!toolbar->IsClassSet("hidden"));
	// A place the schema refuses.
	layout["windows"]["test"]["strips"]["statusBar"] = {{"place", "left"}};
	CHECK_FALSE(f.client.call("settings.set", {{"key", "ui.layout"}, {"value", layout}}).ok());

	// Float the status strip: a window of its own, the docked element hidden, the content made there.
	f.docking.setStripPlace("test", "statusBar", "floating");
	REQUIRE(f.waitUntil([&f] { return f.docking.stripWindow("statusBar") != nullptr; }));
	const ui::WindowId stripWindow = f.docking.stripWindow("statusBar")->id();
	CHECK(f.ui.shell.find(stripWindow) != nullptr);
	CHECK(status->IsClassSet("hidden"));
	CHECK(*f.alive == 1);
	REQUIRE(f.waitUntil([&f] { return f.saved() == f.docking.layout(); }));
	CHECK(f.saved().at("windows").at("test").at("strips").at("statusBar").at("place") == "floating");
	Rml::ElementDocument* floating = f.stripDocument();
	REQUIRE(floating != nullptr);
	CHECK(floating->QuerySelector("#status-content") != nullptr);
	CHECK(floating->GetElementById("strip") != nullptr);
	CHECK(floating->GetElementById("strip")->GetAttribute<Rml::String>("strip", "") == "statusBar");
	CHECK(floating->QuerySelector("menuitem[strip-place=bottom]") != nullptr);

	// Move the strip's window onto the right monitor: its bounds and monitor are kept in ui.layout.
	f.ui.windows.drag(stripWindow, {2200, 300, 600, 40});
	f.docking.saveWindows();
	REQUIRE(f.waitUntil([&f] { return f.saved() == f.docking.layout(); }));
	const Json entry = f.saved().at("windows").at("test").at("strips").at("statusBar");
	CHECK(entry.at("monitor") == "Right");
	CHECK(entry.at("bounds") == Json{{"x", 2200}, {"y", 300}, {"width", 600}, {"height", 40}});

	// A workspace keeps where the strip is; docking it back and activating the workspace floats it again, where it
	// was.
	f.call("workspace.add", {{"name", "W"}, {"type", "global"}});
	f.docking.setStripPlace("test", "statusBar", "bottom");
	REQUIRE(f.waitUntil([&f] { return f.docking.stripWindow("statusBar") == nullptr; }));
	CHECK(!status->IsClassSet("hidden"));
	CHECK(*f.alive == 0);
	CHECK(f.indexOf(*status) > f.indexOf(*zones));
	f.call("workspace.activate", {{"type", "global"}, {"name", "W"}});
	REQUIRE(f.waitUntil([&f] { return f.docking.stripWindow("statusBar") != nullptr; }));
	CHECK(f.ui.shell.bounds(f.docking.stripWindow("statusBar")->id()) == ui::Rect{2200, 300, 600, 40});
	CHECK(*f.alive == 1);

	// Without the right monitor, the floating strip's window goes onto a connected one, fully visible.
	f.ui.windows.setDisplays({leftMonitor()});
	f.docking.setStripPlace("test", "statusBar", "bottom");
	REQUIRE(f.waitUntil([&f] { return f.docking.stripWindow("statusBar") == nullptr; }));
	f.call("workspace.activate", {{"type", "global"}, {"name", "W"}});
	REQUIRE(f.waitUntil([&f] { return f.docking.stripWindow("statusBar") != nullptr; }));
	const ui::Rect placed = f.ui.shell.bounds(f.docking.stripWindow("statusBar")->id());
	CHECK(placed.x >= 0);
	CHECK(placed.y >= 0);
	CHECK(placed.x + placed.width <= 1920);
	CHECK(placed.y + placed.height <= 1040);
	CHECK(placed.size() == ui::Size{600, 40});

	// Closing the strip's window docks it where it was docked before.
	f.ui.windows.push(ui::WindowEvent(ui::WindowEventKind::CloseRequested, f.docking.stripWindow("statusBar")->id()));
	REQUIRE(f.waitUntil([&f] { return f.docking.stripWindow("statusBar") == nullptr; }));
	CHECK(f.docking.stripPlace("test", "statusBar") == "bottom");
	CHECK(!status->IsClassSet("hidden"));
	CHECK(*f.alive == 0);
}

TEST_CASE("a panel's and a strip's own windows open at their size in dp on a scaled display (#2959)", "[unit]")
{
	const bool pixels = GENERATE(true, false); // window coordinates, as on Windows or as on macOS
	CAPTURE(pixels);
	const ui::Display display = pixels ? ui::Display{1, "4K", {0, 0, 3840, 2160}, {0, 0, 3840, 2080}, 2.0F}
									   : ui::Display{1, "4K", {0, 0, 1920, 1080}, {0, 0, 1920, 1040}, 2.0F};
	FakeStrips f(Json::object(), false, {display}, pixels ? test::Coordinates::Pixels : test::Coordinates::Points);
	REQUIRE(f.laidOut);
	REQUIRE(f.mainWindow.pixelSize() == ui::Size{2560, 1600});

	f.docking.add({"panel", "panel.pool", "test", "main", {}});
	f.docking.setFloating("panel", true);
	const ui::Window* panel = f.docking.windowOf("panel");
	REQUIRE(panel != nullptr);
	CHECK(panel->pixelSize() == ui::Size{1600, 1000});
	CHECK(f.ui.shell.bounds(panel->id()).size() == (pixels ? ui::Size{1600, 1000} : ui::Size{800, 500}));

	// As wide as its window and as high as the strip was docked, 30 dp.
	Rml::Element* status = f.document->GetElementById("status");
	REQUIRE(status != nullptr);
	status->SetProperty("display", "block");
	status->SetProperty("height", "30dp");
	f.mainWindow.requestRender();
	f.ui.shell.step(std::chrono::milliseconds(0));
	f.docking.setStripPlace("test", "statusBar", "floating");
	REQUIRE(f.waitUntil([&f] { return f.docking.stripWindow("statusBar") != nullptr; }));
	const ui::Window* strip = f.docking.stripWindow("statusBar");
	CHECK(strip->pixelSize() == ui::Size{2560, 60});
	CHECK(f.ui.shell.bounds(strip->id()).size() == (pixels ? ui::Size{2560, 60} : ui::Size{1280, 30}));
}

TEST_CASE(
	"a movable strip has a grip that drags it to the window's top or bottom, with a drop indicator there", "[unit]")
{
	FakeStrips f;
	REQUIRE(f.laidOut);
	Rml::Element* zones = f.document->QuerySelector(".zones");
	Rml::Element* info = f.document->GetElementById("info");
	Rml::Element* status = f.document->GetElementById("status");
	REQUIRE(zones != nullptr);
	REQUIRE(info != nullptr);
	REQUIRE(status != nullptr);
	// The movable strips get a grip at their start and the state class .movable; the toolbar, which isn't, neither.
	for (const Rml::Element* movable : {info, status})
	{
		REQUIRE(movable->GetFirstChild() != nullptr);
		CHECK(movable->GetFirstChild()->IsClassSet("strip-grip"));
		CHECK(movable->IsClassSet("movable"));
	}
	CHECK(f.document->QuerySelector("#toolbar .strip-grip") == nullptr);
	CHECK(!f.document->GetElementById("toolbar")->IsClassSet("movable"));

	// The info strip's context menu gets Dock at Top and Dock at Bottom before its own items, checked at where it is;
	// it has no content to float, so no Float in Window, and it doesn't float.
	Rml::Element* menu = f.document->GetElementById("info-menu");
	REQUIRE(menu != nullptr);
	REQUIRE(menu->GetFirstChild() != nullptr);
	CHECK(menu->GetFirstChild()->GetAttribute<Rml::String>("strip-place", "") == "top");
	CHECK(f.document->QuerySelector("#info-menu menuitem[strip-place=top]")->HasAttribute("checked"));
	CHECK(!f.document->QuerySelector("#info-menu menuitem[strip-place=bottom]")->HasAttribute("checked"));
	CHECK(f.document->QuerySelector("#info-menu menuitem[strip-place=floating]") == nullptr);
	CHECK(f.document->GetElementById("info-item") != nullptr);
	// The status strip's menu had its dock items already: none come twice.
	Rml::ElementList items;
	f.document->QuerySelectorAll(items, "#status-menu menuitem[strip-place]");
	CHECK(items.size() == 3);
	f.docking.setStripPlace("test", "infoBar", "floating");
	CHECK(f.docking.stripPlace("test", "infoBar") == "top");
	CHECK(f.docking.stripWindow("infoBar") == nullptr);

	// Drag the info strip's grip: the drop indicator shows at the edge of the window the pointer is nearer, and the
	// strip docks there once it is dropped.
	f.ui.shell.step(std::chrono::milliseconds(0));
	Rml::Context& context = f.mainWindow.context();
	Rml::Element* grip = info->GetFirstChild();
	const Rml::Vector2f start = grip->GetAbsoluteOffset(Rml::BoxArea::Border) + (grip->GetBox().GetSize() / 2.0F);
	const int height = context.GetDimensions().y;
	context.ProcessMouseMove(static_cast<int>(start.x), static_cast<int>(start.y), 0);
	context.ProcessMouseButtonDown(0, 0);
	context.ProcessMouseMove(static_cast<int>(start.x), height - 4, 0);
	const Rml::Element* drop = f.document->QuerySelector(".strip-drop");
	REQUIRE(drop != nullptr);
	CHECK(!drop->IsClassSet("hidden"));
	CHECK(drop->IsClassSet("bottom"));
	CHECK(!drop->IsClassSet("top"));
	context.ProcessMouseMove(static_cast<int>(start.x), 4, 0);
	CHECK(drop->IsClassSet("top"));
	CHECK(!drop->IsClassSet("bottom"));
	context.ProcessMouseMove(static_cast<int>(start.x), height - 4, 0);
	context.ProcessMouseButtonUp(0, 0);
	CHECK(drop->IsClassSet("hidden"));
	REQUIRE(f.waitUntil([&f] { return f.docking.stripPlace("test", "infoBar") == "bottom"; }));
	CHECK(f.indexOf(*info) > f.indexOf(*zones));
	CHECK(f.document->QuerySelector("#info-menu menuitem[strip-place=bottom]")->HasAttribute("checked"));
	REQUIRE(f.waitUntil([&f] { return f.saved() == f.docking.layout(); }));
	CHECK(f.saved().at("windows").at("test").at("strips").at("infoBar").at("place") == "bottom");

	// Content made again, as the info line's is, gets its grip back before the window draws.
	info->SetInnerRML("<span>Again</span>");
	f.mainWindow.requestRender();
	f.ui.shell.step(std::chrono::milliseconds(0));
	REQUIRE(info->GetFirstChild() != nullptr);
	CHECK(info->GetFirstChild()->IsClassSet("strip-grip"));
}

TEST_CASE("a floating strip whose content makes a context menu of its own keeps it in its window", "[unit]")
{
	FakeStrips f(Json::object(), true); // the strip's create makes menu#status-menu, as the transport bar's does
	REQUIRE(f.laidOut);
	f.docking.setStripPlace("test", "statusBar", "floating");
	REQUIRE(f.waitUntil([&f] { return f.docking.stripWindow("statusBar") != nullptr; }));
	Rml::ElementDocument* floating = f.stripDocument();
	REQUIRE(floating != nullptr);
	const Rml::Element* content = floating->GetElementById("strip");
	REQUIRE(content != nullptr);
	// Its own menu, not the window's #strip-menu, which stays for strips whose content has none.
	CHECK(content->GetAttribute<Rml::String>("contextmenu", "") == "status-menu");
	CHECK(floating->GetElementById("strip-menu") != nullptr);
	// The menu's dock items check where the strip is.
	const Rml::Element* floatItem = floating->QuerySelector("menu#status-menu menuitem[strip-place=floating]");
	const Rml::Element* topItem = floating->QuerySelector("menu#status-menu menuitem[strip-place=top]");
	REQUIRE(floatItem != nullptr);
	REQUIRE(topItem != nullptr);
	CHECK(floatItem->HasAttribute("checked"));
	CHECK(!topItem->HasAttribute("checked"));
}

TEST_CASE("a menu that opens in a floating strip's window of one row gets the room it needs, and the window its bounds "
		  "back (#2443)",
	"[unit]")
{
	FakeStrips f(Json::object(), true); // the strip's own menu#status-menu
	REQUIRE(f.laidOut);
	// Menus that open and close, with their look, in the documents loaded from now on.
	const ui::StringTable strings(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json");
	ui::registerWidgets(f.ui.rmlui, strings);
	const ui::Themes themes(std::filesystem::path(GNUBASE_RESOURCES_DIR));
	f.docking.setStripPlace("test", "statusBar", "floating");
	REQUIRE(f.waitUntil([&f] { return f.docking.stripWindow("statusBar") != nullptr; }));
	const ui::WindowId window = f.docking.stripWindow("statusBar")->id();
	Rml::Context& context = f.docking.stripWindow("statusBar")->context();
	Rml::ElementDocument* floating = f.stripDocument();
	REQUIRE(floating != nullptr);
	Rml::Element* menu = floating->GetElementById("status-menu");
	REQUIRE(menu != nullptr);
	const float opens = 10.0F; // where the menu opens, in the window's pixels, as under a button
	// Opens the menu in a window of one row there and waits until it shows whole where it opened, without scrolling.
	const auto opensWhole = [&](const ui::Rect& row)
	{
		f.ui.shell.setBounds(window, row);
		REQUIRE(f.waitUntil([&] { return f.ui.shell.bounds(window) == row; }));
		REQUIRE(ui::openMenu(*menu, {10.0F, opens}));
		return f.waitUntil(
			[&]
			{
				const float top = menu->GetAbsoluteOffset(Rml::BoxArea::Border).y;
				const float height = menu->GetBox().GetSize(Rml::BoxArea::Border).y;
				return menu->IsVisible(true) && !menu->IsClassSet("scrolls") && std::abs(top - opens) < 0.5F &&
					opens + height > static_cast<float>(row.height) &&
					top + height <= static_cast<float>(context.GetDimensions().y);
			});
	};
	const auto closes = [&]
	{
		context.ProcessKeyDown(Rml::Input::KI_ESCAPE, 0);
		context.ProcessKeyUp(Rml::Input::KI_ESCAPE, 0);
		f.docking.stripWindow("statusBar")->requestRender(); // as for the window system's input
	};

	SECTION("the window grows down, and ui.layout keeps the row")
	{
		const ui::Rect row{100, 500, 600, 20};
		REQUIRE(opensWhole(row));
		const ui::Rect grown = f.ui.shell.bounds(window);
		CHECK(grown.x == row.x);
		CHECK(grown.y == row.y);
		CHECK(grown.width == row.width);
		f.docking.saveWindows();
		CHECK(f.docking.layout().at("windows").at("test").at("strips").at("statusBar").at("bounds").at("height") ==
			row.height);
		closes();
		REQUIRE(f.waitUntil([&] { return f.ui.shell.bounds(window) == row; }));
	}
	SECTION("at its monitor's bottom, the window grows up")
	{
		const ui::Rect row{100, 1020, 600, 20}; // the left monitor's usable area ends at 1040
		REQUIRE(opensWhole(row));
		const ui::Rect grown = f.ui.shell.bounds(window);
		CHECK(grown.y < row.y);
		CHECK(grown.y + grown.height == 1040);
		closes();
		REQUIRE(f.waitUntil([&] { return f.ui.shell.bounds(window) == row; }));
	}
	SECTION("on a monitor of scale 2, the window grows by the menu's pixels over the scale")
	{
		ui::Display right = rightMonitor();
		right.scale = 2.0F;
		f.ui.windows.setDisplays({leftMonitor(), right});
		const ui::Rect row{2100, 500, 600, 20};
		f.ui.shell.setBounds(window, row);
		REQUIRE(f.waitUntil([&] { return static_cast<int>(context.GetDimensions().y) == 2 * row.height; }));
		REQUIRE(opensWhole(row));
		const ui::Rect grown = f.ui.shell.bounds(window);
		const float needed = opens + menu->GetBox().GetSize(Rml::BoxArea::Border).y; // in pixels
		CHECK(grown.y == row.y);
		CHECK(grown.height == static_cast<int>(std::ceil(needed / 2.0F)));
		closes();
		REQUIRE(f.waitUntil([&] { return f.ui.shell.bounds(window) == row; }));
	}
	SECTION("on a window system that sizes windows later, the menu moves where it opened once the window grew")
	{
		const ui::Rect row{100, 500, 600, 20};
		f.ui.shell.setBounds(window, row);
		REQUIRE(f.waitUntil([&] { return f.ui.shell.bounds(window) == row; }));
		f.ui.windows.setBoundsLater(true);
		REQUIRE(ui::openMenu(*menu, {10.0F, opens}));
		f.ui.shell.step(std::chrono::milliseconds(0));
		CHECK(menu->IsClassSet("scrolls")); // the row's height, until the window grows
		f.ui.windows.applyBounds();
		REQUIRE(f.waitUntil(
			[&]
			{
				return !menu->IsClassSet("scrolls") &&
					std::abs(menu->GetAbsoluteOffset(Rml::BoxArea::Border).y - opens) < 0.5F;
			}));
		closes();
		REQUIRE(f.waitUntil(
			[&]
			{
				f.ui.windows.applyBounds();
				return f.ui.shell.bounds(window) == row;
			}));
	}
}

TEST_CASE("a floating strip whose content makes no context menu gets a copy of its docking window's one, or else the "
		  "window's #strip-menu",
	"[unit]")
{
	FakeStrips f;
	REQUIRE(f.laidOut);
	// The status strip's menu#status-menu is in the docking window's document, as the info line's setup pane is.
	f.docking.setStripPlace("test", "statusBar", "floating");
	REQUIRE(f.waitUntil([&f] { return f.docking.stripWindow("statusBar") != nullptr; }));
	Rml::ElementDocument* floating = f.stripDocument();
	REQUIRE(floating != nullptr);
	const Rml::Element* content = floating->GetElementById("strip");
	REQUIRE(content != nullptr);
	CHECK(content->GetAttribute<Rml::String>("contextmenu", "") == "status-menu");
	const Rml::Element* floatItem = floating->QuerySelector("menu#status-menu menuitem[strip-place=floating]");
	REQUIRE(floatItem != nullptr);
	CHECK(floatItem->HasAttribute("checked"));
	// Docked again and without a context menu, it gets the window's #strip-menu when it floats.
	f.docking.setStripPlace("test", "statusBar", "bottom");
	REQUIRE(f.waitUntil([&f] { return f.docking.stripWindow("statusBar") == nullptr; }));
	f.document->GetElementById("status")->RemoveAttribute("contextmenu");
	f.docking.setStripPlace("test", "statusBar", "floating");
	REQUIRE(f.waitUntil([&f] { return f.docking.stripWindow("statusBar") != nullptr; }));
	floating = f.stripDocument();
	REQUIRE(floating != nullptr);
	content = floating->GetElementById("strip");
	REQUIRE(content != nullptr);
	CHECK(content->GetAttribute<Rml::String>("contextmenu", "") == "strip-menu");
}

TEST_CASE(
	"the transport bar docks at the top of the project window, floats in a window of its own and docks back, and its "
	"controls work wherever it is",
	"[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	docking.setVisible("project", "transportBar", true);
	// Without the locators, the locator range and the punch points, the bar's other sections fit a 1000-pixel window.
	for (const char* section : {"locators", "locatorRange", "punchPoints"})
		docking.setSectionHidden("project", "transport", section, true);
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(shown(app, "#transport-bar"));
	REQUIRE(shown(app, "#transport-bar [section=click]"));
	// The default: at the bottom of the project window, below the zones.
	const auto belowZones = [&app]
	{
		return boxOf(app, "#transport-bar", "y") >=
			boxOf(app, ".zones", "y") + element(app, ".zones").at("box").at("height").get<int>();
	};
	CHECK(belowZones());

	// Its sections are centred in the strip, not packed to its left.
	const Json bar = element(app, "#transport-bar").at("box");
	int firstX = 1 << 30;
	int lastRight = 0;
	for (const Json& section : elements(app, "#transport-bar [section]"))
		if (section.at("visible").get<bool>())
		{
			const Json box = section.at("box");
			firstX = std::min(firstX, box.at("x").get<int>());
			lastRight = std::max(lastRight, box.at("x").get<int>() + box.at("width").get<int>());
		}
	REQUIRE(firstX < (1 << 30));
	const int leftGap = firstX - bar.at("x").get<int>();
	const int rightGap = bar.at("x").get<int>() + bar.at("width").get<int>() - lastRight;
	CHECK(std::abs(leftGap - rightGap) <= 2);

	// Dock it at the top through the engine, as MCP and Lua do.
	Json layout = savedLayout(app);
	layout["windows"]["project"]["strips"]["transportBar"] = {{"visible", true}, {"place", "top"}};
	app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	REQUIRE(app.waitUntil(
		[&app]
		{
			return boxOf(app, "#transport-bar", "y") +
				element(app, "#transport-bar").at("box").at("height").get<int>() <=
				boxOf(app, ".zones", "y");
		}));
	CHECK(shown(app, "#transport-bar"));
	CHECK(docking.stripPlace("project", "transportBar") == "top");
	// The context menu's Dock at Top is checked.
	app.ui().click(std::nullopt, at("#transport-bar [section=click]"), ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#transport-setup"); }));
	CHECK(element(app, "#transport-setup menuitem[strip-place=top]").at("attributes").contains("checked"));
	CHECK(!element(app, "#transport-setup menuitem[strip-place=bottom]").at("attributes").contains("checked"));
	app.ui().key(std::nullopt, "Escape");

	// The controls work at the top: Start plays, Stop stops.
	app.ui().click(std::nullopt, at("#transport-bar #start"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("playing") == true; }));
	app.ui().click(std::nullopt, at("#transport-bar #stop"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("playing") == false; }));

	// Float it in a window of its own, from the context menu.
	app.ui().click(std::nullopt, at("#transport-bar [section=click]"), ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#transport-setup"); }));
	app.ui().click(std::nullopt, at("#transport-setup menuitem[strip-place=floating]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("transportBar") != nullptr; }));
	const ui::WindowId stripWindow = docking.stripWindow("transportBar")->id();
	CHECK(!shown(app, "#transport-bar")); // the docked one hides
	CHECK(element(app, "#strip", stripWindow).at("visible") == true);
	CHECK(elements(app, "#strip [section]", stripWindow).size() > 0);
	// The controls work in the floating window too.
	app.ui().click(stripWindow, at("#strip #start"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("playing") == true; }));
	app.ui().click(stripWindow, at("#strip #stop"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("playing") == false; }));
	// The time display there shows the cursor: 48000 samples at 120 BPM and 48 kHz is bar 1, beat 3 in 4/4.
	app.call("transport.locate", {{"position", 48000}});
	REQUIRE(app.waitUntil(
		[&app, stripWindow]
		{
			const Json found = elements(app, "#strip #primary-time", stripWindow);
			return found.size() == 1 && found[0].at("text").get<std::string>() == "0001.03.01.000";
		}));

	// The floating bar keeps its own context menu: a right click on it opens its setup pane, with the dock items at
	// the top and a toggle button per section.
	CHECK(element(app, "#strip", stripWindow).at("attributes").at("contextmenu") == "transport-setup");
	app.ui().click(stripWindow, at("#strip [section=click]"), ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil(
		[&app, stripWindow]
		{
			const Json menu = elements(app, "#transport-setup", stripWindow);
			return menu.size() == 1 && menu[0].at("visible").get<bool>();
		}));
	CHECK(elements(app, "#transport-setup menuitem[strip-place]", stripWindow).size() == 3);
	CHECK(element(app, "#transport-setup menuitem[strip-place=floating]", stripWindow)
			.at("attributes")
			.contains("checked"));
	CHECK(elements(app, "#transport-setup [setup-section]", stripWindow).size() > 0);
	app.ui().key(stripWindow, "Escape");

	// A section change through ui.layout reaches the floating bar: the section hides there and its pane button
	// unchecks.
	layout = savedLayout(app);
	Json hidden = layout["windows"]["project"]["sections"]["transport"].value("hidden", Json::array());
	hidden.push_back("click");
	layout["windows"]["project"]["sections"]["transport"]["hidden"] = hidden;
	app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	REQUIRE(app.waitUntil(
		[&app, stripWindow]
		{
			const Json found = elements(app, "#strip [section=click]", stripWindow);
			return found.size() == 1 && !found[0].at("visible").get<bool>();
		}));
	CHECK(!element(app, "#transport-setup [setup-section=click]", stripWindow).at("attributes").contains("checked"));

	// Narrow the floating window: its centred sections that don't fit go (no-room), as in the docked bar, instead of
	// being cut off at both ends; widened again, they come back.
	app.shell().setBounds(stripWindow, {300, 200, 300, 40});
	REQUIRE(app.waitUntil(
		[&app, stripWindow]
		{
			const Json found = elements(app, "#strip [section]", stripWindow);
			return std::any_of(found.begin(), found.end(), [](const Json& section) { return has(section, "no-room"); });
		}));
	app.shell().setBounds(stripWindow, {300, 200, 900, 40});
	REQUIRE(app.waitUntil(
		[&app, stripWindow]
		{
			const Json found = elements(app, "#strip [section]", stripWindow);
			return std::all_of(
				found.begin(), found.end(), [](const Json& section) { return !has(section, "no-room"); });
		}));

	// Its window keeps where the user puts it.
	app.shell().setBounds(stripWindow, {300, 200, 900, 40});
	const auto moved = [&docking]
	{
		return docking.layout().at("windows").at("project").at("strips").at("transportBar").value("bounds", Json()) ==
			Json{{"x", 300}, {"y", 200}, {"width", 900}, {"height", 40}};
	};
	REQUIRE(app.waitUntil(moved));
	waitUntilSaved(app);
	CHECK(moved());

	// Dock it back at the bottom from the floating window's own context menu.
	app.ui().click(stripWindow, at("#strip"), ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil(
		[&app, stripWindow]
		{
			const Json menu = elements(app, "#transport-setup", stripWindow);
			return menu.size() == 1 && menu[0].at("visible").get<bool>();
		}));
	app.ui().click(stripWindow, at("#transport-setup menuitem[strip-place=bottom]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("transportBar") == nullptr; }));
	CHECK(shown(app, "#transport-bar"));
	CHECK(belowZones());
	app.ui().click(std::nullopt, at("#transport-bar #start"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("playing") == true; }));
	app.call("transport.stop");

	// After a restart, the floating transport bar's window comes back where it was, with the bar hidden.
	layout = savedLayout(app);
	layout["windows"]["project"]["strips"]["transportBar"] = {{"visible", true}, {"place", "floating"}};
	app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("transportBar") != nullptr; }));
	app.shell().setBounds(docking.stripWindow("transportBar")->id(), {400, 260, 800, 40});
	const auto movedAgain = [&app]
	{
		return app.appUi()
				   .docking()
				   .layout()
				   .at("windows")
				   .at("project")
				   .at("strips")
				   .at("transportBar")
				   .value("bounds", Json()) == Json{{"x", 400}, {"y", 260}, {"width", 800}, {"height", 40}};
	};
	REQUIRE(app.waitUntil(movedAgain));
	waitUntilSaved(app);
	app.restart();
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&app] { return app.appUi().docking().stripWindow("transportBar") != nullptr; }));
	CHECK(app.shell().bounds(app.appUi().docking().stripWindow("transportBar")->id()) == ui::Rect{400, 260, 800, 40});
	CHECK(!shown(app, "#transport-bar"));
	const ui::WindowId again = app.appUi().docking().stripWindow("transportBar")->id();
	CHECK(element(app, "#strip #start", again).at("visible") == true);
}

TEST_CASE("the project window's strips dock at its top or bottom by their grips and context menus", "[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	for (const char* strip : {"infoLine", "statusLine", "transportBar"})
		docking.setVisible("project", strip, true);
	app.shell().step(std::chrono::milliseconds(0));
	// Every strip but the menu bar has a grip at its start.
	for (const char* strip : {"#toolbar", "#info-line", "#status-line", "#transport-bar"})
		CHECK(shown(app, std::string(strip) + " > .strip-grip"));
	CHECK(elements(app, "#menu-bar .strip-grip").empty());

	// Drag the status line by its grip to the window's top: the drop indicator shows there while it is dragged, and
	// the status line docks above the zones.
	app.ui().press(std::nullopt, middle(app, "#status-line > .strip-grip"), ui::MouseButton::Left);
	app.ui().move(std::nullopt, point(500, 3));
	CHECK(shown(app, ".strip-drop.top"));
	app.ui().release(std::nullopt, point(500, 3), ui::MouseButton::Left);
	REQUIRE(app.waitUntil([&app] { return boxOf(app, "#status-line", "y") < boxOf(app, ".zones", "y"); }));
	CHECK(docking.stripPlace("project", "statusLine") == "top");
	CHECK(!shown(app, ".strip-drop"));

	// The toolbar's context menu, its setup pane, docks it at the bottom, and floats it in a window of its own
	// (#1322).
	app.ui().click(std::nullopt, middle(app, "#toolbar > .strip-grip"), ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#toolbar-setup"); }));
	CHECK(element(app, "#toolbar-setup menuitem[strip-place=top]").at("attributes").contains("checked"));
	CHECK(elements(app, "#toolbar-setup menuitem[strip-place=floating]").size() == 1);
	app.ui().click(std::nullopt, at("#toolbar-setup menuitem[strip-place=bottom]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return boxOf(app, "#toolbar", "y") > boxOf(app, ".zones", "y"); }));
	CHECK(docking.stripPlace("project", "toolbar") == "bottom");
	// Its buttons work at the bottom: Show/Hide Left Zone shows the left zone.
	app.ui().click(std::nullopt, at("#show-left-zone"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#left-zone"); }));

	// The info line's context menu docks it too, and floats it.
	CHECK(elements(app, "#info-line-setup menuitem[strip-place=bottom]").size() == 1);
	CHECK(elements(app, "#info-line-setup menuitem[strip-place=floating]").size() == 1);
}

TEST_CASE("the toolbar floats in a window of its own, where its controls work, and docks back", "[ui]")
{
	// CI's macOS runners cap windows at 1024x684, too narrow for every toolbar section, so only the sections the test
	// uses are shown.
	test::UiApp app({1000, 680});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	const std::vector<std::string> used = {"tools", "snap", "quantize", "color", "trackVisibility", "states", "zones"};
	for (const std::string& section : docking.sections("project", "toolbar"))
		docking.setSectionHidden(
			"project", "toolbar", section, std::find(used.begin(), used.end(), section) == used.end());
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(shown(app, "#toolbar"));

	// Float it from its context menu, its setup pane, which offers Float in Window as the other strips' do.
	app.ui().click(std::nullopt, middle(app, "#toolbar > .strip-grip"), ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#toolbar-setup"); }));
	CHECK(element(app, "#toolbar-setup menuitem[strip-place=top]").at("attributes").contains("checked"));
	app.ui().click(std::nullopt, at("#toolbar-setup menuitem[strip-place=floating]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("toolbar") != nullptr; }));
	const ui::WindowId stripWindow = docking.stripWindow("toolbar")->id();
	CHECK(docking.stripPlace("project", "toolbar") == "floating");
	CHECK(!shown(app, "#toolbar")); // the docked one hides
	CHECK(element(app, "#strip", stripWindow).at("visible") == true);
	CHECK(elements(app, "#strip #combine-selection-tools", stripWindow).size() == 1);
	// As wide as its controls need, as a user makes it, and as high as the strip: its menus get the room they need
	// (#2443).
	const ui::Rect row{40, 120, 1000, app.shell().bounds(stripWindow).height};
	app.shell().setBounds(stripWindow, row);
	REQUIRE(app.waitUntil([&app, stripWindow, &row] { return app.shell().bounds(stripWindow) == row; }));
	app.shell().step(std::chrono::milliseconds(0));

	// A tool button there chooses its tool, and both toolbars show it.
	app.ui().click(stripWindow, at("#strip button[tool=erase]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return element(app, "#event-display").at("attributes").at("tool") == "erase"; }));
	REQUIRE(app.waitUntil(
		[&app, stripWindow]
		{
			return element(app, "#strip button[tool=erase]", stripWindow).at("attributes").contains("checked") &&
				element(app, "#toolbar button[tool=erase]").at("attributes").contains("checked");
		}));

	// The snap type's menu opens in the floating window, and its choice shows in both toolbars.
	app.ui().click(stripWindow, at("#strip #snap-type"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&app, stripWindow]
		{
			const Json found = elements(app, "#snap-type-menu", stripWindow);
			return found.size() == 1 && found[0].at("visible").get<bool>();
		}));
	app.ui().click(stripWindow, at("#snap-type-menu menuitem[snap-type=events]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("snap.get").at("type") == "events"; }));
	REQUIRE(app.waitUntil(
		[&app, stripWindow]
		{
			return element(app, "#strip #snap-type", stripWindow).at("text").get<std::string>() == "Events" &&
				element(app, "#toolbar #snap-type").at("text").get<std::string>() == "Events";
		}));

	// The quantize panel, the color menu and the track visibility configurations are the floating window's own: their
	// buttons open their menus there, with the items they have.
	const auto opens = [&app, stripWindow](const std::string& button, const std::string& id)
	{
		const Json found = elements(app, button, stripWindow);
		INFO(button << " in the strip's window: " << found.dump());
		REQUIRE(found.size() == 1);
		CHECK(!has(found[0], "no-room"));
		app.ui().click(stripWindow, at(button), ui::MouseButton::Left, 1, {});
		const auto open = [&app, stripWindow, &id]
		{
			const Json found = elements(app, id, stripWindow);
			return std::any_of(
				found.begin(), found.end(), [](const Json& each) { return each.value("visible", false); });
		};
		REQUIRE(app.waitUntil(open));
		const Json menus = elements(app, id, stripWindow);
		INFO(id << " in the strip's window: " << menus.dump());
		CHECK(menus.size() == 1); // the window has the button's menu once
		const Json items = elements(app, id + " menuitem", stripWindow);
		INFO(id << "'s items: " << items.dump());
		CHECK(!items.empty());
		app.ui().key(stripWindow, "Escape");
	};
	opens("#strip #toolbar-quantize-presets", "#toolbar-quantize-presets-menu");
	opens("#strip #select-color", "#color-menu");
	opens("#strip #track-visibility-configurations", "#track-visibility-configurations-menu");

	// The zone toggles work there, and both toolbars show them checked.
	app.ui().click(stripWindow, at("#strip #show-left-zone"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#left-zone"); }));
	REQUIRE(app.waitUntil(
		[&app, stripWindow]
		{
			return element(app, "#strip #show-left-zone", stripWindow).at("attributes").contains("checked") &&
				element(app, "#toolbar #show-left-zone").at("attributes").contains("checked");
		}));

	// Its Deactivate All buttons light up while a channel has their state, and a click there turns it off.
	const Json channel = app.call("track.add", {{"type", "audio"}}).at("channel").at("id");
	app.call("channel.set", {{"channel", channel}, {"mute", true}});
	const std::string mute = "#strip button[deactivate=mute]";
	CHECK(!has(element(app, mute, stripWindow), "no-room"));
	REQUIRE(app.waitUntil([&app, stripWindow, &mute] { return has(element(app, mute, stripWindow), "checked"); }));
	app.ui().click(stripWindow, at(mute), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app, stripWindow, &mute] { return !has(element(app, mute, stripWindow), "checked"); }));
	const Json channels = app.call("project.get").at("channels");
	CHECK(std::none_of(channels.begin(), channels.end(), [](const Json& each) { return each.value("mute", false); }));

	// Dock it back at the top from the floating window's own context menu.
	app.ui().click(stripWindow, at("#strip"), ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil(
		[&app, stripWindow]
		{
			const Json found = elements(app, "#toolbar-setup", stripWindow);
			return found.size() == 1 && found[0].at("visible").get<bool>();
		}));
	app.ui().click(stripWindow, at("#toolbar-setup menuitem[strip-place=top]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("toolbar") == nullptr; }));
	CHECK(docking.stripPlace("project", "toolbar") == "top");
	REQUIRE(app.waitUntil(
		[&app]
		{
			return boxOf(app, "#toolbar", "y") + element(app, "#toolbar").at("box").at("height").get<int>() <=
				boxOf(app, ".zones", "y");
		}));
	// The docked toolbar's controls work as before, and show the tool the floating one chose.
	CHECK(element(app, "#toolbar button[tool=erase]").at("attributes").contains("checked"));
	app.ui().click(std::nullopt, at("#toolbar #show-left-zone"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#left-zone"); }));
}

TEST_CASE(
	"the menus of the toolbar and the transport bar floating in windows of one row show whole there (#2443)", "[ui]")
{
	// The strips' windows lie inside CI's macOS window size, 1024x684.
	test::UiApp app({1000, 680});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	// Opens the menu under the button in the strip's window, a row high, and checks that every item shows there,
	// without scrolling, and that a click on the item works; the window gets its row back once the menu closed.
	const auto showsWhole =
		[&app](ui::WindowId window, const std::string& button, const std::string& menu, const std::string& item)
	{
		const ui::Rect row = app.shell().bounds(window);
		app.ui().click(window, at("#strip " + button), ui::MouseButton::Left, 1, {});
		const auto whole = [&app, window, &menu]
		{
			const Json found = elements(app, menu, window);
			if (found.size() != 1 || !found[0].at("visible").get<bool>() || has(found[0], "scrolls"))
				return false;
			const int height = static_cast<int>(app.shell().find(window)->context().GetDimensions().y);
			const Json items = elements(app, menu + " > menuitem", window);
			return !items.empty() &&
				std::all_of(items.begin(), items.end(),
					[height](const Json& each)
					{
						const Json& box = each.at("box");
						return each.at("visible").get<bool>() && box.at("height").get<int>() > 0 &&
							box.at("y").get<int>() >= 0 &&
							box.at("y").get<int>() + box.at("height").get<int>() <= height;
					});
		};
		INFO(menu << " in the strip's window: " << elements(app, menu, window).dump());
		REQUIRE(app.waitUntil(whole));
		CHECK(app.shell().bounds(window).height > row.height);
		app.ui().click(window, at(menu + " > " + item), ui::MouseButton::Left, 1, {});
		REQUIRE(app.waitUntil([&app, window, &row] { return app.shell().bounds(window) == row; }));
	};

	SECTION("the toolbar's snap type menu")
	{
		for (const std::string& section : docking.sections("project", "toolbar"))
			docking.setSectionHidden("project", "toolbar", section, section != "snap");
		docking.setStripPlace("project", "toolbar", "floating");
		REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("toolbar") != nullptr; }));
		const ui::WindowId window = docking.stripWindow("toolbar")->id();
		const ui::Rect row{40, 120, 900, 40};
		app.shell().setBounds(window, row);
		REQUIRE(app.waitUntil([&app, window, &row] { return app.shell().bounds(window) == row; }));
		showsWhole(window, "#snap-type", "#snap-type-menu", "menuitem[snap-type=eventsGridCursor]");
		REQUIRE(app.waitUntil([&app] { return app.call("snap.get").at("type") == "eventsGridCursor"; }));
	}
	SECTION("the transport bar's primary time format menu")
	{
		docking.setVisible("project", "transportBar", true);
		for (const char* section : {"locators", "locatorRange", "punchPoints"})
			docking.setSectionHidden("project", "transport", section, true);
		docking.setStripPlace("project", "transportBar", "floating");
		REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("transportBar") != nullptr; }));
		const ui::WindowId window = docking.stripWindow("transportBar")->id();
		const ui::Rect row{40, 120, 900, 40};
		app.shell().setBounds(window, row);
		REQUIRE(app.waitUntil([&app, window, &row] { return app.shell().bounds(window) == row; }));
		showsWhole(window, "#primary-format", "#primary-format-menu", "menuitem[format=samples]");
		REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("timeFormat") == "samples"; }));
	}
}

TEST_CASE("the project window's info line and status line float in windows of their own and dock back", "[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	ui::EventDisplay& display = app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	for (const char* strip : {"infoLine", "statusLine"})
		docking.setVisible("project", strip, true);
	app.shell().step(std::chrono::milliseconds(0));
	const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 1920}, {"name", "Verse"}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	REQUIRE(app.waitUntil([&display] { return display.project().at("midiParts").size() == 1; }));
	display.select({part});

	// Float the info line from its context menu, its setup pane: the docked one hides, and its window shows the
	// selected part, whose Mute works there.
	app.ui().click(std::nullopt, at("#info-line"), ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#info-line-setup"); }));
	app.ui().click(std::nullopt, at("#info-line-setup menuitem[strip-place=floating]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("infoLine") != nullptr; }));
	const ui::WindowId infoWindow = docking.stripWindow("infoLine")->id();
	CHECK(!shown(app, "#info-line"));
	CHECK(docking.stripPlace("project", "infoLine") == "floating");
	REQUIRE(app.waitUntil(
		[&app, infoWindow]
		{
			const Json name = elements(app, "#strip textdisplay[field=name]", infoWindow);
			return name.size() == 1 && name[0].value("text", std::string()) == "Verse";
		}));
	app.ui().click(infoWindow, at("#strip button[field=mute]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&display] { return display.project().at("midiParts")[0].value("mute", false); }));
	// Its window has its setup pane, with a button per field and the dock items, Float in Window checked.
	CHECK(element(app, "#strip", infoWindow).at("attributes").at("contextmenu") == "info-line-setup");
	app.ui().click(infoWindow, at("#strip [info-field=name]"), ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil(
		[&app, infoWindow]
		{
			const Json menu = elements(app, "#info-line-setup", infoWindow);
			return menu.size() == 1 && menu[0].at("visible").get<bool>();
		}));
	CHECK(elements(app, "#info-line-setup [setup-section]", infoWindow).size() > 0);
	CHECK(element(app, "#info-line-setup menuitem[strip-place=floating]", infoWindow)
			.at("attributes")
			.contains("checked"));
	// Its Save Preset opens the dialog in the project window, as the strip's window is only as high as the strip.
	app.ui().click(infoWindow, at("#info-line-setup [setup-preset-save]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#setup-preset-dialog").empty(); }));
	CHECK(elements(app, "#setup-preset-dialog", infoWindow).empty());
	app.ui().click(std::nullopt, at("#setup-preset-dialog button[result=cancel]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return elements(app, "#setup-preset-dialog").empty(); }));
	app.ui().click(infoWindow, at("#strip [info-field=name]"), ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil(
		[&app, infoWindow]
		{
			const Json menu = elements(app, "#info-line-setup", infoWindow);
			return menu.size() == 1 && menu[0].at("visible").get<bool>();
		}));
	// Dock it back at the top from there.
	app.ui().click(infoWindow, at("#info-line-setup menuitem[strip-place=top]"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("infoLine") == nullptr; }));
	REQUIRE(app.waitUntil([&app] { return shown(app, "#info-line"); }));
	CHECK(docking.stripPlace("project", "infoLine") == "top");

	// The status line has no context menu: float it through ui.layout, as MCP and Lua do. Its window shows the record
	// format, and a click on it opens the project setup in the settings window (#1868), not in the strip's small
	// window.
	Json layout = savedLayout(app);
	layout["windows"]["project"]["strips"]["statusLine"] = {{"visible", true}, {"place", "floating"}};
	app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("statusLine") != nullptr; }));
	const ui::WindowId statusWindow = docking.stripWindow("statusLine")->id();
	CHECK(!shown(app, "#status-line"));
	CHECK(elements(app, "#strip .strip-grip", statusWindow).empty());
	REQUIRE(app.waitUntil(
		[&app, statusWindow]
		{
			const Json format = elements(app, "#strip #record-format", statusWindow);
			return format.size() == 1 && !format[0].value("text", std::string()).empty();
		}));
	app.ui().click(statusWindow, at("#strip #record-format"), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&app]
		{
			const ui::WindowId settings = app.appUi().settingsWindow();
			return app.shell().find(settings) != nullptr && !elements(app, "#project-setup", settings).empty();
		}));
	CHECK(elements(app, "#project-setup", statusWindow).empty());
	// Docked back through ui.layout, its window closes and the docked one shows again.
	layout = savedLayout(app);
	layout["windows"]["project"]["strips"]["statusLine"] = {{"visible", true}, {"place", "bottom"}};
	app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("statusLine") == nullptr; }));
	REQUIRE(app.waitUntil([&app] { return shown(app, "#status-line"); }));
}

TEST_CASE("a workspace keeps a floating info line's window, with its bounds", "[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	docking.setVisible("project", "infoLine", true);
	app.shell().step(std::chrono::milliseconds(0));
	app.call("workspace.add", {{"name", "Docked"}, {"type", "global"}});
	docking.setStripPlace("project", "infoLine", "floating");
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("infoLine") != nullptr; }));
	app.shell().setBounds(docking.stripWindow("infoLine")->id(), {300, 220, 700, 40});
	const ui::Rect placed = app.shell().bounds(docking.stripWindow("infoLine")->id());
	docking.saveWindows();
	REQUIRE(app.waitUntil(
		[&app, &placed]
		{
			const Json entry = app.call("settings.get", {{"key", "ui.layout"}})
								   .at("value")["windows"]["project"]["strips"]["infoLine"];
			return entry.is_object() &&
				entry.value("bounds", Json()) ==
				Json{{"x", placed.x}, {"y", placed.y}, {"width", placed.width}, {"height", placed.height}};
		}));
	app.call("workspace.add", {{"name", "Floating"}, {"type", "global"}});

	app.call("workspace.activate", {{"type", "global"}, {"name", "Docked"}});
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("infoLine") == nullptr; }));
	REQUIRE(app.waitUntil([&app] { return shown(app, "#info-line"); }));
	app.call("workspace.activate", {{"type", "global"}, {"name", "Floating"}});
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("infoLine") != nullptr; }));
	const ui::WindowId again = docking.stripWindow("infoLine")->id();
	CHECK(app.shell().bounds(again) == placed);
	CHECK(!shown(app, "#info-line"));
	CHECK(elements(app, "#strip [info-field=name]", again).size() == 1);

	// After a restart its window opens with the project window, before the event display is there: its info line
	// comes once the event display does, and shows the selected part.
	waitUntilSaved(app);
	app.restart();
	app.setDpRatio(1.0F);
	ui::EventDisplay& display = app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&app] { return app.appUi().docking().stripWindow("infoLine") != nullptr; }));
	const ui::WindowId restarted = app.appUi().docking().stripWindow("infoLine")->id();
	CHECK(app.shell().bounds(restarted) == placed);
	// Its setup pane shows the fields that the info line shows checked.
	CHECK(app.waitUntil(
		[&app, restarted]
		{
			const Json name = elements(app, "#info-line-setup [setup-section=name]", restarted);
			return name.size() == 1 && name[0].at("attributes").contains("checked");
		}));
	const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 1920}, {"name", "Chorus"}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	REQUIRE(app.waitUntil([&display] { return display.project().at("midiParts").size() == 1; }));
	display.select({part});
	CHECK(app.waitUntil(
		[&app, restarted]
		{
			const Json name = elements(app, "#strip textdisplay[field=name]", restarted);
			return name.size() == 1 && name[0].value("text", std::string()) == "Chorus";
		}));
}

// A panel inside a window's main zone (docs/features/docking.md): the mixer window's channel overview and meter
// bridge are such panels. They show and hide from a setup pane toggle and ui.layout as a strip does, and stay where
// they are in the window instead of moving above or below the zones.
TEST_CASE("a panel of a window shows and hides from its toggle and ui.layout as a strip does", "[ui]")
{
	test::UiApp app({1000, 700});
	ui::Docking& docking = app.appUi().docking();
	docking.attach("test", app.show("panel.rml"));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, "#main-zone > #main-panel").size() == 1);
	CHECK(!shown(app, "#main-panel"));
	CHECK(!element(app, "#overview-toggle").at("attributes").contains("checked"));

	// The toggle shows the panel and saves that in ui.layout with the window's strips.
	app.ui().click(std::nullopt, at("#overview-toggle"), ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&app] { return shown(app, "#main-panel"); }));
	CHECK(element(app, "#overview-toggle").at("attributes").contains("checked"));
	CHECK(elements(app, "#main-zone > #main-panel").size() == 1);
	waitUntilSaved(app);
	CHECK(savedLayout(app).at("windows").at("test").at("strips").at("channelOverview") == true);

	// Any client hides it again through ui.layout, and the toggle follows.
	Json layout = savedLayout(app);
	layout["windows"]["test"]["strips"]["channelOverview"] = false;
	app.call("settings.set", {{"key", "ui.layout"}, {"value", layout}});
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#main-panel"); }));
	CHECK(!element(app, "#overview-toggle").at("attributes").contains("checked"));
	CHECK(elements(app, "#main-zone > #main-panel").size() == 1);
}
