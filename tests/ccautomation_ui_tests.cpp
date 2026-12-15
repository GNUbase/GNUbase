// SPDX-License-Identifier: GPL-3.0-or-later
// The CC Automation Setup dialog (#2542, docs/features/automation.md, reference manual pp. 1183-1185), driven with
// ui::Automation as MCP's UI tools drive it: MIDI > CC Automation Setup, its global and individual controller
// settings, Save As Default and Load Default, all through the engine API.
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <cstdlib>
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

	// Opens a drop-down list, moves the selection that many options down (up if negative) with the arrow keys, and
	// closes it.
	void choose(test::UiApp& app, const std::string& select, int down)
	{
		click(app, select);
		for (int i = 0; i < std::abs(down); ++i)
			app.ui().key(std::nullopt, down > 0 ? "Down" : "Up");
		app.ui().click(std::nullopt, {"#cc-automation-setup-dialog .dialog-titlebar", 0, std::nullopt},
			ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	std::string value(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		REQUIRE(found.size() == 1);
		return found[0].value("value", std::string());
	}

	const Json& controller(const Json& settings, int number)
	{
		for (const Json& each : settings.at("controllers"))
			if (each.at("controller") == number)
				return each;
		static const Json missing = nullptr;
		return missing;
	}

	std::string cell(int controller, const std::string& field)
	{
		return "#cc-automation-controllers select." + field + "[controller=\"" + std::to_string(controller) + "\"]";
	}

	std::string attribute(test::UiApp& app, const std::string& selector, const std::string& name)
	{
		const Json found = elements(app, selector);
		REQUIRE(found.size() == 1);
		return found[0].value("attributes", Json::object()).value(name, std::string());
	}

	std::string message(test::UiApp& app)
	{
		const Json found = elements(app, "#cc-automation-message");
		return found.empty() ? std::string() : found[0].value("text", std::string());
	}
}

TEST_CASE("MIDI > CC Automation Setup edits the CC automation settings", "[ui]")
{
	test::UiApp app{{1024, 720}};
	app.appUi().showProject();
	app.setDpRatio(1.0F);

	click(app, "#menu-bar button[menu=midi-menu]");
	click(app, "menuitem[command=\"midi.ccAutomationSetup\"]");
	REQUIRE(app.waitUntil([&] { return shown(app, "#cc-automation-setup-dialog"); }));
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return value(app, "#cc-automation-destination") == "midiPart"; }));
	CHECK(value(app, "#cc-automation-merge-mode") == "replace1PartRange");
	CHECK(elements(app, "#cc-automation-controllers tr.controller-row").empty());

	// Global settings apply at once.
	choose(app, "#cc-automation-destination", 1);
	REQUIRE(app.waitUntil(
		[&] { return app.call("ccAutomation.get").at("recordDestinationOnConflict") == "automationTrack"; }));
	choose(app, "#cc-automation-merge-mode", 3);
	REQUIRE(app.waitUntil([&] { return app.call("ccAutomation.get").at("globalMergeMode") == "modulation"; }));

	// Add Individual Setting adds the first unused controller with its defaults.
	click(app, "#cc-automation-add");
	REQUIRE(app.waitUntil([&] { return app.call("ccAutomation.get").at("controllers").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return shown(app, cell(0, "controller")); }));
	const Json added = controller(app.call("ccAutomation.get"), 0);
	REQUIRE(!added.is_null());
	CHECK(added.at("recordDestination") == "midiPart");
	CHECK(added.at("mergeMode") == "useGlobalSettings");

	// The individual setting changes controller, destination and merge mode.
	choose(app, cell(0, "controller"), 1);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json current = app.call("ccAutomation.get").at("controllers");
			return current.size() == 1 && current[0].at("controller") == 1;
		}));
	REQUIRE(app.waitUntil([&] { return shown(app, cell(1, "controller")); }));
	choose(app, cell(1, "destination"), 1);
	REQUIRE(app.waitUntil(
		[&] { return controller(app.call("ccAutomation.get"), 1).at("recordDestination") == "automationTrack"; }));
	choose(app, cell(1, "merge-mode"), 3);
	REQUIRE(app.waitUntil([&] { return controller(app.call("ccAutomation.get"), 1).at("mergeMode") == "average"; }));

	// A second individual setting is removed by Remove Individual Setting; the first stays.
	click(app, "#cc-automation-add");
	REQUIRE(app.waitUntil([&] { return app.call("ccAutomation.get").at("controllers").size() == 2; }));
	// Choosing a controller that already has an individual setting is refused with a message, and the rows stay.
	REQUIRE(app.waitUntil([&] { return shown(app, cell(0, "controller")); }));
	choose(app, cell(0, "controller"), 1);
	REQUIRE(app.waitUntil([&] { return !message(app).empty(); }));
	CHECK(message(app).find("already has an individual setting") != std::string::npos);
	CHECK(value(app, cell(0, "controller")) == "0");
	const Json both = app.call("ccAutomation.get").at("controllers");
	REQUIRE(both.size() == 2);
	CHECK(both[0].at("controller") == 0);
	CHECK(both[1].at("controller") == 1);
	click(app, "#cc-automation-remove");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json current = app.call("ccAutomation.get").at("controllers");
			return current.size() == 1 && current[0].at("controller") == 1;
		}));

	// Save As Default keeps the current settings; Load Default puts them back after a change.
	const Json custom = app.call("ccAutomation.get");
	click(app, "#cc-automation-save-default");
	REQUIRE(app.waitUntil(
		[&] { return app.call("settings.get", {{"key", "editing.defaultCcAutomation"}}).at("value") == custom; }));
	choose(app, "#cc-automation-destination", -1);
	REQUIRE(
		app.waitUntil([&] { return app.call("ccAutomation.get").at("recordDestinationOnConflict") == "midiPart"; }));
	click(app, "#cc-automation-load-default");
	REQUIRE(app.waitUntil([&] { return app.call("ccAutomation.get") == custom; }));
	REQUIRE(app.waitUntil([&] { return value(app, "#cc-automation-destination") == "automationTrack"; }));
	CHECK(value(app, "#cc-automation-merge-mode") == "modulation");
	REQUIRE(app.waitUntil([&] { return shown(app, cell(1, "merge-mode")); }));
	CHECK(value(app, cell(1, "destination")) == "automationTrack");
	CHECK(value(app, cell(1, "merge-mode")) == "average");

	click(app, "#cc-automation-close");
	REQUIRE(app.waitUntil([&] { return !shown(app, "#cc-automation-setup-dialog"); }));

	// A new project gets the saved defaults.
	app.call("project.new");
	CHECK(app.call("ccAutomation.get") == custom);
}

TEST_CASE("the CC Automation Setup dialog follows changes made elsewhere", "[ui]")
{
	test::UiApp app{{1024, 720}};
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	click(app, "#menu-bar button[menu=midi-menu]");
	click(app, "menuitem[command=\"midi.ccAutomationSetup\"]");
	REQUIRE(app.waitUntil([&] { return shown(app, "#cc-automation-setup-dialog"); }));
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return value(app, "#cc-automation-destination") == "midiPart"; }));

	// Settings changed through the engine API while the dialog is open show in it.
	app.call("ccAutomation.set",
		{{"recordDestinationOnConflict", "automationTrack"}, {"globalMergeMode", "modulation"},
			{"controllers",
				{{{"controller", 7}, {"recordDestination", "automationTrack"}, {"mergeMode", "average"}}}}});
	REQUIRE(app.waitUntil([&] { return value(app, "#cc-automation-destination") == "automationTrack"; }));
	CHECK(value(app, "#cc-automation-merge-mode") == "modulation");
	REQUIRE(app.waitUntil([&] { return shown(app, cell(7, "merge-mode")); }));
	CHECK(value(app, cell(7, "destination")) == "automationTrack");
	CHECK(value(app, cell(7, "merge-mode")) == "average");

	// Add Individual Setting selects the row it adds; a change elsewhere that keeps the row keeps its selection.
	click(app, "#cc-automation-add");
	REQUIRE(app.waitUntil([&] { return shown(app, cell(0, "controller")); }));
	CHECK(attribute(app, "#cc-automation-controllers", "value") == "0");
	app.call("ccAutomation.set", {{"globalMergeMode", "replace2LastValueContinues"}});
	REQUIRE(app.waitUntil([&] { return value(app, "#cc-automation-merge-mode") == "replace2LastValueContinues"; }));
	CHECK(attribute(app, "#cc-automation-controllers", "value") == "0");

	// A change in the dialog keeps what changed elsewhere.
	choose(app, "#cc-automation-destination", -1);
	REQUIRE(
		app.waitUntil([&] { return app.call("ccAutomation.get").at("recordDestinationOnConflict") == "midiPart"; }));
	const Json current = app.call("ccAutomation.get");
	CHECK(current.at("globalMergeMode") == "replace2LastValueContinues");
	REQUIRE(current.at("controllers").size() == 2);
	CHECK(controller(current, 0).at("mergeMode") == "useGlobalSettings");
	CHECK(controller(current, 7).at("recordDestination") == "automationTrack");
	CHECK(controller(current, 7).at("mergeMode") == "average");

	click(app, "#cc-automation-close");
	REQUIRE(app.waitUntil([&] { return !shown(app, "#cc-automation-setup-dialog"); }));
}

TEST_CASE("the CC Automation Setup dialog follows a project that opens", "[ui]")
{
	test::UiApp app{{1024, 720}};
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	const test::TempDir dir;

	// A saved project with its own settings.
	const Json saved = {{"recordDestinationOnConflict", "automationTrack"}, {"globalMergeMode", "modulation"},
		{"controllers", {{{"controller", 11}, {"recordDestination", "midiPart"}, {"mergeMode", "average"}}}}};
	app.call("ccAutomation.set", saved);
	const std::string path = (dir.path() / "cc.dawproject").u8string();
	app.call("project.save", {{"path", path}});

	// The open project has other settings; the dialog shows them.
	app.call("project.new");
	app.call("ccAutomation.set",
		{{"recordDestinationOnConflict", "midiPart"}, {"globalMergeMode", "replace1PartRange"},
			{"controllers",
				{{{"controller", 7}, {"recordDestination", "automationTrack"}, {"mergeMode", "average"}}}}});
	click(app, "#menu-bar button[menu=midi-menu]");
	click(app, "menuitem[command=\"midi.ccAutomationSetup\"]");
	REQUIRE(app.waitUntil([&] { return shown(app, "#cc-automation-setup-dialog"); }));
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return shown(app, cell(7, "controller")); }));

	// Opening the saved project replaces the project; the dialog shows its settings, not the old ones.
	app.call("project.load", {{"path", path}});
	REQUIRE(app.waitUntil([&] { return value(app, "#cc-automation-merge-mode") == "modulation"; }));
	CHECK(value(app, "#cc-automation-destination") == "automationTrack");
	REQUIRE(app.waitUntil([&] { return shown(app, cell(11, "controller")); }));
	CHECK(value(app, cell(11, "destination")) == "midiPart");
	CHECK(value(app, cell(11, "merge-mode")) == "average");
	CHECK(elements(app, cell(7, "controller")).empty());

	// A change in the dialog after the project opened keeps the opened project's settings.
	choose(app, "#cc-automation-destination", -1);
	REQUIRE(
		app.waitUntil([&] { return app.call("ccAutomation.get").at("recordDestinationOnConflict") == "midiPart"; }));
	const Json current = app.call("ccAutomation.get");
	CHECK(current.at("globalMergeMode") == "modulation");
	REQUIRE(current.at("controllers").size() == 1);
	CHECK(controller(current, 11).at("recordDestination") == "midiPart");
	CHECK(controller(current, 11).at("mergeMode") == "average");

	click(app, "#cc-automation-close");
	REQUIRE(app.waitUntil([&] { return !shown(app, "#cc-automation-setup-dialog"); }));
}
