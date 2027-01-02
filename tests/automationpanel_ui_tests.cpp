// SPDX-License-Identifier: GPL-3.0-or-later
// The automation panel (#123, docs/features/automation-panel.md, reference manual pp. 882-894) in the app's project
// window, driven with ui::Automation as MCP's UI tools drive it: opening it with F6, Project > Automation and the
// toolbar's Open Automation Panel button in the right zone, the horizontal and vertical views and the Operations and
// Settings pages, the Operations page's Read, Write, Suspend, write mode, Trim and Fill buttons, the Settings page's
// options with Show Data on Tracks and Reveal Parameter on Write, the Show options, the Automation Functions menu, and
// the last touched parameters in the parameter selector.
#include "uiapp.h"

#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/docking.h"
#include "ui/eventdisplay.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/Element.h>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <map>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	bool hasClass(const Json& element, const std::string& name)
	{
		const Json classes = element.value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), name) != classes.end();
	}

	bool visible(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		return !found.empty() && found.at(0).value("visible", false);
	}

	bool checked(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		if (found.empty())
			return false;
		const Json pseudoClasses = found.at(0).value("pseudoClasses", Json::array());
		return std::find(pseudoClasses.begin(), pseudoClasses.end(), "checked") != pseudoClasses.end();
	}

	void click(test::UiApp& app, const std::string& selector, int index = 0)
	{
		app.ui().click(std::nullopt, {selector, index, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	std::string row(uint64_t track)
	{
		return "#track-list listitem[value=\"" + std::to_string(track) + "\"]";
	}

	// The project window at a dp ratio of 1, with an audio track on a linear time base, and the panel open in the
	// right zone.
	struct Panel
	{
		explicit Panel(bool pseudoLocalized = false) : app({1200, 700}, pseudoLocalized)
		{
			app.appUi().showProject();
			app.setDpRatio(1.0F);
			app.shell().step(std::chrono::milliseconds(0));
			track = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
			app.call("track.set", {{"track", track}, {"timeBase", "linear"}});
			app.call("snap.set", {{"on", false}});
			REQUIRE(app.waitUntil([&] { return elements(app, row(track) + " .automation-toggle").size() == 1; }));
			app.ui().key(std::nullopt, "F6"); // Project > Automation (reference manual p. 882)
			REQUIRE(app.waitUntil([&] { return !elements(app, "#right-zone .automation-panel").empty(); }));
		}

		uint64_t channel()
		{
			const Json project = app.call("project.get");
			for (const Json& t : project.at("tracks"))
				if (t.at("id").get<uint64_t>() == track)
					return t.at("channel").get<uint64_t>();
			throw std::runtime_error("no track " + std::to_string(track));
		}

		test::UiApp app;
		uint64_t track = 0;
	};
}

TEST_CASE("the automation panel opens in the right zone and switches between its views and pages", "[ui]")
{
	Panel f;

	// F6 opened it in the right zone (reference manual p. 882): the Operations page shows, the Settings page
	// doesn't, in the horizontal view.
	CHECK(elements(f.app, "#right-zone").at(0).at("visible") == true);
	CHECK(!hasClass(elements(f.app, ".automation-panel").at(0), "vertical"));
	CHECK(visible(f.app, ".automation-page.operations"));
	CHECK(!visible(f.app, ".automation-page.settings"));
	CHECK(hasClass(elements(f.app, ".automation-tab[page=\"operations\"]").at(0), "checked"));

	// Project > Automation runs the same command.
	CHECK(!elements(f.app, "menuitem[command=\"window.automation\"]").empty());

	// The view switch goes to the compact vertical view, and the setting ui.automationPanel keeps it.
	click(f.app, ".automation-panel .automation-view");
	REQUIRE(f.app.waitUntil([&] { return hasClass(elements(f.app, ".automation-panel").at(0), "vertical"); }));
	CHECK(f.app.call("settings.get", {{"key", "ui.automationPanel"}}).at("value").at("view") == "vertical");
	click(f.app, ".automation-panel .automation-view");
	REQUIRE(f.app.waitUntil([&] { return !hasClass(elements(f.app, ".automation-panel").at(0), "vertical"); }));
	CHECK(f.app.call("settings.get", {{"key", "ui.automationPanel"}}).at("value").at("view") == "horizontal");

	// The Settings tab switches the page, kept as well.
	click(f.app, ".automation-tab[page=\"settings\"]");
	REQUIRE(f.app.waitUntil([&] { return visible(f.app, ".automation-page.settings"); }));
	CHECK(!visible(f.app, ".automation-page.operations"));
	CHECK(f.app.call("settings.get", {{"key", "ui.automationPanel"}}).at("value").at("page") == "settings");
	click(f.app, ".automation-tab[page=\"operations\"]");
	REQUIRE(f.app.waitUntil([&] { return visible(f.app, ".automation-page.operations"); }));
}

TEST_CASE("the toolbar's Open Automation Panel button opens the automation panel", "[ui]")
{
	// Reference manual pp. 59, 882: the toolbar's Automation Mode section, hidden by default as the setup pane shows.
	test::UiApp app{ui::Size{1200, 700}};
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(!elements(app, "#toolbar [section=automationMode]").empty());
	CHECK(hasClass(elements(app, "#toolbar [section=automationMode]").at(0), "hidden"));
	app.appUi().docking().setSectionHidden("project", "toolbar", "automationMode", false);
	REQUIRE(app.waitUntil([&] { return visible(app, "#open-automation-panel"); }));
	CHECK(!visible(app, ".automation-panel"));

	click(app, "#open-automation-panel");
	REQUIRE(app.waitUntil([&] { return visible(app, "#right-zone .automation-panel"); }));
}

TEST_CASE(
	"the toolbar's Automation Mode section shows and changes Automation Follows Events and the write mode", "[ui]")
{
	// Reference manual pp. 59, 885: Automation Follows Events and the Global Automation Mode pop-up menu.
	test::UiApp app{ui::Size{1200, 700}};
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.shell().step(std::chrono::milliseconds(0));
	app.appUi().docking().setSectionHidden("project", "toolbar", "automationMode", false);
	const auto mode = [&] { return elements(app, "#global-automation-mode").at(0).value("text", ""); };
	const auto on = [&](const std::string& selector) { return hasClass(elements(app, selector).at(0), "checked"); };
	REQUIRE(app.waitUntil([&] { return visible(app, "#automation-follows-events") && mode() == "Auto-Latch"; }));
	CHECK(!on("#automation-follows-events"));

	// The toggle sets followsEvents.
	click(app, "#automation-follows-events");
	REQUIRE(app.waitUntil([&] { return app.call("automation.get").at("followsEvents") == true; }));
	REQUIRE(app.waitUntil([&] { return on("#automation-follows-events"); }));

	// The pop-up menu sets the write mode, which the button shows and the menu checks.
	click(app, "#global-automation-mode");
	REQUIRE(app.waitUntil([&] { return hasClass(elements(app, "#automation-mode-menu").at(0), "open"); }));
	CHECK(elements(app, "#automation-mode-menu menuitem").size() == 3);
	click(app, "#automation-mode-menu menuitem[write-mode=\"touch\"]");
	REQUIRE(app.waitUntil([&] { return app.call("automation.get").at("writeMode") == "touch"; }));
	REQUIRE(app.waitUntil([&] { return mode() == "Touch"; }));
	CHECK(on("#automation-mode-menu menuitem[write-mode=\"touch\"]"));
	CHECK(!on("#automation-mode-menu menuitem[write-mode=\"latch\"]"));

	// A change from another client (MCP, Lua) shows too.
	app.call("automation.set", {{"followsEvents", false}, {"writeMode", "crossover"}});
	REQUIRE(app.waitUntil([&] { return !on("#automation-follows-events") && mode() == "Cross-Over"; }));
	app.call("automation.set", {{"writeMode", "latch"}});
}

TEST_CASE("the automation panel's Settings page shows and changes the automation settings", "[ui]")
{
	Panel f;
	click(f.app, ".automation-tab[page=\"settings\"]");
	REQUIRE(f.app.waitUntil([&] { return visible(f.app, ".automation-page.settings"); }));

	// The checkboxes show automation.get's values: Use Virgin Territory off to start.
	REQUIRE(f.app.waitUntil([&] { return !checked(f.app, "input[setting=\"virginTerritory\"]"); }));
	// A click on it sets the setting (reference manual p. 893).
	click(f.app, "input[setting=\"virginTerritory\"]");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("automation.get").at("virginTerritory") == true; }));
	REQUIRE(f.app.waitUntil([&] { return checked(f.app, "input[setting=\"virginTerritory\"]"); }));

	// A number field: Reduction Level 50 to start, 80 after typing it, refused at 101.
	REQUIRE(f.app.waitUntil(
		[&] { return elements(f.app, "input[setting=\"reductionLevel\"]").at(0).at("value") == "50"; }));
	click(f.app, "input[setting=\"reductionLevel\"]");
	f.app.ui().key(std::nullopt, "Mod+A");
	f.app.ui().text(std::nullopt, "80");
	f.app.ui().key(std::nullopt, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("automation.get").at("reductionLevel") == 80.0; }));
	click(f.app, "input[setting=\"reductionLevel\"]");
	f.app.ui().key(std::nullopt, "Mod+A");
	f.app.ui().text(std::nullopt, "101");
	f.app.ui().key(std::nullopt, "Enter");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.call("automation.get").at("reductionLevel") == 80.0); // refused, above 100
	REQUIRE(f.app.waitUntil(
		[&] { return elements(f.app, "input[setting=\"reductionLevel\"]").at(0).at("value") == "80"; }));

	// A change through the engine (MCP, Lua) shows in the panel: the Freeze Trim list and the Last Touched one.
	f.app.call("automation.set", {{"freezeTrim", "onPassEnd"}, {"lastTouchedParameter", "atTop"}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return elements(f.app, "select[setting=\"freezeTrim\"]").at(0).at("value") == "onPassEnd" &&
				elements(f.app, "select[setting=\"lastTouchedParameter\"]").at(0).at("value") == "atTop";
		}));

	// They are the project's (reference manual p. 893): a new project shows its own.
	f.app.call("project.new");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return elements(f.app, "select[setting=\"freezeTrim\"]").at(0).at("value") == "manually" &&
				elements(f.app, "input[setting=\"reductionLevel\"]").at(0).at("value") == "50" &&
				!checked(f.app, "input[setting=\"virginTerritory\"]");
		}));
}

TEST_CASE("the automation panel's number fields take decimals, and Enter and Escape leave them (#2963)", "[ui]")
{
	Panel f;
	click(f.app, ".automation-tab[page=\"settings\"]");
	REQUIRE(f.app.waitUntil([&] { return visible(f.app, ".automation-page.settings"); }));
	const auto field = [](const std::string& name) { return "input[setting=\"" + name + "\"]"; };
	const auto shown = [&](const std::string& name) { return elements(f.app, field(name)).at(0).at("value"); };
	const auto setting = [&](const std::string& name) { return f.app.call("automation.get").at(name).get<double>(); };
	// One key at a time, with the engine's events of each in between.
	const auto type = [&](const std::string& name, const std::string& text)
	{
		click(f.app, field(name));
		f.app.ui().key(std::nullopt, "Mod+A");
		f.app.ui().key(std::nullopt, "Backspace");
		f.app.call("automation.get");
		f.app.shell().step(std::chrono::milliseconds(0));
		CHECK(shown(name).get<std::string>().empty()); // an emptied field stays empty
		for (const char key : text)
		{
			f.app.ui().text(std::nullopt, std::string(1, key));
			f.app.call("automation.get");
			f.app.shell().step(std::chrono::milliseconds(0));
		}
		CHECK(shown(name) == text);
	};
	// The keys are the project window's again: Space starts and stops playback.
	const auto spacePlays = [&]
	{
		for (const bool playing : {true, false})
		{
			f.app.ui().key(std::nullopt, "Space");
			REQUIRE(f.app.waitUntil([&] { return f.app.call("transport.get").at("playing") == playing; }));
		}
	};

	for (const auto& [name, text, value] : {std::tuple{"returnTime", "0.5", 0.5},
			 std::tuple{"reductionLevel", "12.5", 12.5}, std::tuple{"spikeDetectionRange", "7.25", 7.25}})
	{
		INFO(name);
		REQUIRE(f.app.waitUntil([&, name = name] { return !shown(name).get<std::string>().empty(); }));
		const double before = setting(name);
		type(name, text);
		CHECK(setting(name) == before); // nothing goes out while typing
		// Another client's change doesn't take the text away.
		f.app.call(
			"automation.set", {{"revealOnWrite", !f.app.call("automation.get").at("revealOnWrite").get<bool>()}});
		f.app.shell().step(std::chrono::milliseconds(0));
		CHECK(shown(name) == text);
		f.app.ui().key(std::nullopt, "Enter");
		REQUIRE(f.app.waitUntil([&, name = name, value = value] { return setting(name) == value; }));
		REQUIRE(f.app.waitUntil([&, name = name, text = text] { return shown(name) == text; }));
		spacePlays();

		// Escape leaves the field without a change.
		type(name, "3");
		f.app.ui().key(std::nullopt, "Escape");
		CHECK(shown(name) == text);
		spacePlays();
		CHECK(setting(name) == value);

		// Text that isn't a number restores the setting.
		type(name, "1x");
		f.app.ui().key(std::nullopt, "Enter");
		CHECK(shown(name) == text);
		CHECK(setting(name) == value);
	}

	// Leaving the field sends its value too.
	type("returnTime", "1.5");
	click(f.app, field("reductionLevel"));
	REQUIRE(f.app.waitUntil([&] { return setting("returnTime") == 1.5; }));
}

TEST_CASE("the automation panel's Automation Functions menu deletes automation in one undo step", "[ui]")
{
	Panel f;
	const auto lane = f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "volume"}}}})
						  .at("lane")
						  .at("id")
						  .get<uint64_t>();
	f.app.call("automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}}, {{"position", 1000}, {"value", 0.0}}}}});
	CHECK(f.app.call("automationLane.list").at("lanes").size() == 1);

	// The menu opens from the Operations page and Delete All Automation in Project (reference manual p. 889) runs.
	click(f.app, ".automation-panel .automation-functions");
	REQUIRE(f.app.waitUntil([&] { return hasClass(elements(f.app, "#automation-functions-menu").at(0), "open"); }));
	CHECK(elements(f.app, "#automation-functions-menu menuitem").size() == 13);
	click(f.app, "#automation-functions-menu menuitem[function=\"deleteAll\"]");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("automationLane.list").at("lanes").empty(); }));
	// One undo step, and undo brings the lane back with its points.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json lanes = f.app.call("automationLane.list").at("lanes");
			return lanes.size() == 1 && lanes.at(0).at("points").size() == 2;
		}));
	f.app.call("history.redo");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("automationLane.list").at("lanes").empty(); }));
}

TEST_CASE("the Automation Functions menu fills the gaps of the selected tracks' automation", "[ui]")
{
	Panel f;
	const uint64_t channel = f.channel();
	const auto lane = f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "volume"}}}})
						  .at("lane")
						  .at("id")
						  .get<uint64_t>();
	// A terminator point ends the curve's first section: a gap up to the next point.
	f.app.call("automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", -6.0}, {"terminator", true}}, {{"position", 48000}, {"value", 0.0}}}}});
	f.app.call("parameter.set", {{"channel", channel}, {"target", {{"type", "volume"}}}, {"value", -12.0}});
	const auto values = [&]()
	{
		std::vector<double> found;
		const Json lanes = f.app.call("automationLane.list").at("lanes");
		for (const Json& point : lanes.at(0).at("points"))
			found.push_back(point.at("value").get<double>());
		return found;
	};
	const auto run = [&](const std::string& function)
	{
		click(f.app, ".automation-panel .automation-functions");
		REQUIRE(f.app.waitUntil([&] { return hasClass(elements(f.app, "#automation-functions-menu").at(0), "open"); }));
		click(f.app, "#automation-functions-menu menuitem[function=\"" + function + "\"]");
	};

	// Without a selected track there is nothing to fill.
	f.app.appUi().trackList()->select({});
	run("fillGapsSelectedTracks");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(values().size() == 2);

	// Fill Gaps on Selected Tracks (reference manual p. 889): the terminator's value up to the next section.
	f.app.appUi().trackList()->select({f.track});
	run("fillGapsSelectedTracks");
	REQUIRE(f.app.waitUntil([&] { return values().size() == 3; }));
	CHECK(values() == std::vector<double>{-6.0, -6.0, 0.0});
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return values().size() == 2; }));

	// Fill Gaps with Current Value (Selected Tracks): the control's value, which the curve jumps to.
	run("fillGapsCurrentValue");
	REQUIRE(f.app.waitUntil([&] { return values().size() == 4; }));
	CHECK(values() == std::vector<double>{-6.0, -12.0, -12.0, 0.0});
}

TEST_CASE("the Automation Functions menu freezes the trim automation of every track in one undo step", "[ui]")
{
	Panel f;
	const auto other = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	// A volume lane on each track with a trim curve kept apart from its points (manually, the default Freeze Trim).
	for (const uint64_t track : {f.track, other})
	{
		const auto lane = f.app.call("automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}})
							  .at("lane")
							  .at("id")
							  .get<uint64_t>();
		f.app.call(
			"automationPoint.add", {{"lane", lane}, {"points", Json::array({{{"position", 0}, {"value", -6.0}}})}});
		f.app.call("automationLane.set",
			{{"lane", lane}, {"trim", Json::array({{{"position", 0}, {"value", -3.0}, {"shape", "step"}}})}});
	}
	// Each lane's trim curve and its value from 0 on: its last point there, as freezing makes a jump at 0.
	const auto lanes = [&]()
	{
		std::vector<std::pair<size_t, double>> found;
		const Json list = f.app.call("automationLane.list");
		for (const Json& lane : list.at("lanes"))
			found.emplace_back(lane.at("trim").size(), lane.at("points").back().at("value").get<double>());
		return found;
	};
	using Lanes = std::vector<std::pair<size_t, double>>;
	REQUIRE(lanes() == Lanes{{1, -6.0}, {1, -6.0}});

	// Freeze All Trim Automation in Project (reference manual p. 889): every lane's trim goes into its curve, also on
	// tracks that aren't selected.
	f.app.appUi().trackList()->select({});
	click(f.app, ".automation-panel .automation-functions");
	REQUIRE(f.app.waitUntil([&] { return hasClass(elements(f.app, "#automation-functions-menu").at(0), "open"); }));
	click(f.app, "#automation-functions-menu menuitem[function=\"freezeTrimAll\"]");
	REQUIRE(f.app.waitUntil([&] { return lanes() == Lanes{{0, -9.0}, {0, -9.0}}; }));
	// One undo step brings both trim curves back.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return lanes() == Lanes{{1, -6.0}, {1, -6.0}}; }));
}

TEST_CASE("the Automation Functions menu freezes the trim automation of the selected tracks only", "[ui]")
{
	Panel f;
	const auto other = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	// A volume lane on each track with a trim curve kept apart from its points (manually, the default Freeze Trim).
	for (const uint64_t track : {f.track, other})
	{
		const auto lane = f.app.call("automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}})
							  .at("lane")
							  .at("id")
							  .get<uint64_t>();
		f.app.call(
			"automationPoint.add", {{"lane", lane}, {"points", Json::array({{{"position", 0}, {"value", -6.0}}})}});
		f.app.call("automationLane.set",
			{{"lane", lane}, {"trim", Json::array({{{"position", 0}, {"value", -3.0}, {"shape", "step"}}})}});
	}
	// Each lane's trim curve and its value from 0 on: its last point there, as freezing makes a jump at 0.
	const auto lanes = [&]()
	{
		std::map<uint64_t, std::pair<size_t, double>> found;
		const Json list = f.app.call("automationLane.list");
		for (const Json& lane : list.at("lanes"))
			found[lane.at("track").get<uint64_t>()] = {
				lane.at("trim").size(), lane.at("points").back().at("value").get<double>()};
		return found;
	};
	using Lanes = std::map<uint64_t, std::pair<size_t, double>>;
	REQUIRE(lanes() == Lanes{{f.track, {1, -6.0}}, {other, {1, -6.0}}});
	const auto run = [&](const std::string& function)
	{
		click(f.app, ".automation-panel .automation-functions");
		REQUIRE(f.app.waitUntil([&] { return hasClass(elements(f.app, "#automation-functions-menu").at(0), "open"); }));
		click(f.app, "#automation-functions-menu menuitem[function=\"" + function + "\"]");
	};

	// Without a selected track there is nothing to freeze.
	f.app.appUi().trackList()->select({});
	run("freezeTrimSelectedTracks");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(lanes() == Lanes{{f.track, {1, -6.0}}, {other, {1, -6.0}}});

	// Freeze Trim Automation of Selected Tracks (reference manual p. 889): the selected track's trim goes into its
	// curve, the other track's stays, in one undo step that brings it back.
	f.app.appUi().trackList()->select({f.track});
	run("freezeTrimSelectedTracks");
	REQUIRE(f.app.waitUntil([&] { return lanes() == Lanes{{f.track, {0, -9.0}}, {other, {1, -6.0}}}; }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return lanes() == Lanes{{f.track, {1, -6.0}}, {other, {1, -6.0}}}; }));
}

TEST_CASE(
	"the last touched parameters come first in the parameter selector, and append shows the last touched one", "[ui]")
{
	Panel f;
	const uint64_t channel = f.channel();

	// Touch pan, then volume: the last touched is volume.
	f.app.call("parameter.set", {{"channel", channel}, {"target", {{"type", "pan"}}}, {"value", 0.5}});
	f.app.call("parameter.set", {{"channel", channel}, {"target", {{"type", "volume"}}}, {"value", -6.0}});

	// Show the track's automation and append another track: volume, then pan.
	click(f.app, row(f.track) + " .automation-toggle");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row .automation-parameter").size() == 1; }));
	click(f.app, ".automation-row .automation-append");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-parameter").at(1).value("text", "") == "Pan"; }));

	// The parameter selector lists the recently touched parameters at the top (reference manual p. 880): volume,
	// which the first track shows, then pan, then the rest.
	click(f.app, ".automation-parameter", 0);
	REQUIRE(f.app.waitUntil([&] { return hasClass(elements(f.app, "#automation-parameter-menu").at(0), "open"); }));
	const Json items = elements(f.app, "#automation-parameter-menu menuitem.automation-target");
	REQUIRE(items.size() > 2);
	CHECK(items.at(0).value("text", "") == "Volume");
	CHECK(items.at(1).value("text", "") == "Pan");
	CHECK(hasClass(items.at(0), "checked"));

	// Show on Next Automation Track (reference manual p. 894): with the setting on, appending shows the last
	// touched parameter that no automation track shows: mute, touched now.
	f.app.ui().key(std::nullopt, "Escape"); // close the selector
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.call("automation.set", {{"lastTouchedParameter", "nextAutomationTrack"}});
	f.app.call("parameter.set", {{"channel", channel}, {"target", {{"type", "mute"}}}, {"value", 1.0}});
	// The app hands the setting and the touch over when the shell steps: the Settings page's select shows the
	// setting once it has, and the touch went out before it.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return elements(f.app, "select[setting=\"lastTouchedParameter\"]").at(0).at("value") ==
				"nextAutomationTrack";
		}));
	click(f.app, ".automation-row .automation-append", 1);
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 3; }));
	CHECK(elements(f.app, ".automation-parameter").at(2).value("text", "") == "Mute");
	f.app.call("automation.set", {{"lastTouchedParameter", "off"}});
}

TEST_CASE("Show at Top moves the last touched parameter's automation track to the top of its track's", "[ui]")
{
	Panel f;
	const uint64_t channel = f.channel();
	f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "volume"}}}});
	f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "pan"}}}});

	// Show the automation: volume's track, then append pan's.
	click(f.app, row(f.track) + " .automation-toggle");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row .automation-parameter").size() == 1; }));
	click(f.app, ".automation-row .automation-append");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-parameter").at(1).value("text", "") == "Pan"; }));

	// With Show at Top (reference manual p. 894), touching pan moves its automation track to the top.
	f.app.call("automation.set", {{"lastTouchedParameter", "atTop"}});
	f.app.call("parameter.set", {{"channel", channel}, {"target", {{"type", "pan"}}}, {"value", -0.5}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json shown = elements(f.app, ".automation-parameter");
			return shown.size() == 2 && shown.at(0).value("text", "") == "Pan" &&
				shown.at(1).value("text", "") == "Volume";
		}));

	// The setting is the project's (reference manual p. 893): a new project starts with Off, and touching pan there
	// leaves its automation track where it is.
	f.app.call("project.new");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").empty(); })); // the old project's
	f.track = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "volume"}}}});
	f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "pan"}}}});
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(f.track) + " .automation-toggle").size() == 1; }));
	click(f.app, row(f.track) + " .automation-toggle");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row .automation-parameter").size() == 1; }));
	click(f.app, ".automation-row .automation-append");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-parameter").at(1).value("text", "") == "Pan"; }));
	f.app.call("parameter.set", {{"channel", f.channel()}, {"target", {{"type", "pan"}}}, {"value", 0.5}});
	// The app hands events over in order when the shell steps: once the panel shows this setting, the display has
	// had the touch too.
	f.app.call("automation.set", {{"showDataOnTracks", false}});
	REQUIRE(f.app.waitUntil([&] { return !checked(f.app, "input[setting=\"showDataOnTracks\"]"); }));
	const Json shown = elements(f.app, ".automation-parameter");
	REQUIRE(shown.size() == 2);
	CHECK(shown.at(0).value("text", "") == "Volume");
	CHECK(shown.at(1).value("text", "") == "Pan");
}

TEST_CASE("the automation panel's Operations page shows and changes the write mode, Trim and Fill options", "[ui]")
{
	Panel f;
	const auto isChecked = [&](const std::string& selector) -> bool
	{
		const Json found = elements(f.app, selector);
		return !found.empty() && hasClass(found.at(0), "checked");
	};
	const auto fill = [](const char* name) { return std::string("button[setting=\"") + name + "\"]"; };

	// The Operations page shows the write modes and the Trim and Fill toggles (reference manual pp. 884-891).
	// Auto-Latch is the default write mode, Trim and all Fill options are off.
	REQUIRE(f.app.waitUntil([&] { return !elements(f.app, "button[mode=\"latch\"]").empty(); }));
	REQUIRE(f.app.waitUntil([&] { return isChecked("button[mode=\"latch\"]"); }));
	CHECK(!isChecked("button[mode=\"touch\"]"));
	CHECK(!isChecked("button[mode=\"crossover\"]"));
	CHECK(!isChecked("button[setting=\"trim\"]"));
	for (const char* name : {"fillToPunch", "fillToStart", "fillToEnd", "fillLoop", "fillGaps"})
		CHECK(!isChecked(fill(name)));

	// The Fill buttons sit in a column of their own headed Fill (pp. 883-884), Loop and Gaps titled Fill Loop and
	// Fill Gaps (p. 891).
	const Json headings = elements(f.app, ".automation-column.fill .automation-heading");
	REQUIRE(headings.size() == 1);
	CHECK(headings.at(0).value("text", "") == "Fill");
	for (const char* name : {"fillToPunch", "fillToStart", "fillToEnd", "fillLoop", "fillGaps"})
		CHECK(elements(f.app, ".automation-column.fill " + fill(name)).size() == 1);
	CHECK(elements(f.app, fill("fillLoop")).at(0).at("attributes").value("title", "") == "Fill Loop");
	CHECK(elements(f.app, fill("fillGaps")).at(0).at("attributes").value("title", "") == "Fill Gaps");

	// The mode buttons choose the global write mode (pp. 885-887).
	const auto chooseMode = [&](const char* mode)
	{
		click(f.app, std::string("button[mode=\"") + mode + "\"]");
		REQUIRE(f.app.waitUntil([&, mode] { return f.app.call("automation.get").at("writeMode") == mode; }));
		REQUIRE(f.app.waitUntil([&, mode] { return isChecked(std::string("button[mode=\"") + mode + "\"]"); }));
		for (const char* other : {"touch", "latch", "crossover"})
			if (std::string(other) != mode)
				CHECK(!isChecked(std::string("button[mode=\"") + other + "\"]"));
	};
	chooseMode("touch");
	chooseMode("crossover");
	chooseMode("latch");

	// Trim is a toggle of its own (p. 888).
	click(f.app, "button[setting=\"trim\"]");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("automation.get").at("trim") == true; }));
	REQUIRE(f.app.waitUntil([&] { return isChecked("button[setting=\"trim\"]"); }));
	click(f.app, "button[setting=\"trim\"]");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("automation.get").at("trim") == false; }));
	REQUIRE(f.app.waitUntil([&] { return !isChecked("button[setting=\"trim\"]"); }));

	// Each Fill option goes on for one pass, then stays on with a lock, then off (pp. 890-892).
	const auto isLocked = [&](const std::string& selector)
	{
		const Json found = elements(f.app, selector);
		return !found.empty() && hasClass(found.at(0), "locked");
	};
	for (const char* name : {"fillToPunch", "fillToStart", "fillToEnd", "fillLoop", "fillGaps"})
	{
		const std::string once = std::string(name) + "Once";
		click(f.app, fill(name));
		REQUIRE(f.app.waitUntil([&] { return f.app.call("automation.get").at(once) == true; }));
		REQUIRE(f.app.waitUntil([&] { return isChecked(fill(name)); }));
		CHECK(f.app.call("automation.get").at(name) == true);
		CHECK(!isLocked(fill(name)));
		click(f.app, fill(name));
		REQUIRE(f.app.waitUntil([&] { return isLocked(fill(name)); }));
		CHECK(f.app.call("automation.get").at(name) == true);
		CHECK(f.app.call("automation.get").at(once) == false);
		click(f.app, fill(name));
		REQUIRE(f.app.waitUntil([&] { return f.app.call("automation.get").at(name) == false; }));
		REQUIRE(f.app.waitUntil([&] { return !isChecked(fill(name)); }));
	}

	// A change from another client shows in the panel: write mode, Trim and one Fill option.
	f.app.call("automation.set", {{"writeMode", "touch"}, {"trim", true}, {"fillToEnd", true}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return isChecked("button[mode=\"touch\"]") && !isChecked("button[mode=\"latch\"]") &&
				isChecked("button[setting=\"trim\"]") && isChecked(fill("fillToEnd")) &&
				!isChecked(fill("fillToPunch"));
		}));
}

TEST_CASE("the automation panel's R, W and Suspend buttons act on all tracks (pp. 885, 892-893)", "[ui]")
{
	Panel f;
	const auto isChecked = [&](const std::string& selector)
	{
		const Json found = elements(f.app, selector);
		return !found.empty() && hasClass(found.at(0), "checked");
	};
	const auto suspend = [](const char* column, const char* group)
	{ return std::string("button[suspend=\"") + column + "\"][group=\"" + group + "\"]"; };
	const auto groups = [&](const char* column) { return f.app.call("automation.get").at(column); };
	const uint64_t first = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const uint64_t second = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	f.app.call("automationLane.add", {{"track", first}, {"target", {{"type", "volume"}}}, {"read", false}});
	f.app.call("automationLane.add", {{"track", second}, {"target", {{"type", "pan"}}}});
	const auto allLanes = [&](const char* flag, bool on)
	{
		const Json lanes = f.app.call("automationLane.list").at("lanes");
		return std::all_of(lanes.begin(), lanes.end(), [&](const Json& lane) { return lane.at(flag) == on; });
	};
	const auto allWrite = [&](bool on)
	{
		const Json project = f.app.call("project.get");
		for (const char* kind : {"tracks", "busses"})
			for (const Json& each : project.at(kind))
				if (each.contains("writeAutomation") && each.value("channel", 1) != 0 &&
					each.at("writeAutomation") != on)
					return false;
		return true;
	};

	// R: one lane doesn't read, so it is off; a click turns every lane's reading on, the next one off.
	REQUIRE(f.app.waitUntil([&] { return !elements(f.app, "button[all=\"read\"]").empty(); }));
	CHECK(!isChecked("button[all=\"read\"]"));
	click(f.app, "button[all=\"read\"]");
	REQUIRE(f.app.waitUntil([&] { return allLanes("read", true); }));
	REQUIRE(f.app.waitUntil([&] { return isChecked("button[all=\"read\"]"); }));
	click(f.app, "button[all=\"read\"]");
	REQUIRE(f.app.waitUntil([&] { return allLanes("read", false); }));
	REQUIRE(f.app.waitUntil([&] { return !isChecked("button[all=\"read\"]"); }));

	// W: the Write Automation of every track and bus.
	click(f.app, "button[all=\"write\"]");
	REQUIRE(f.app.waitUntil([&] { return allWrite(true); }));
	REQUIRE(f.app.waitUntil([&] { return isChecked("button[all=\"write\"]"); }));
	click(f.app, "button[all=\"write\"]");
	REQUIRE(f.app.waitUntil([&] { return allWrite(false); }));
	REQUIRE(f.app.waitUntil([&] { return !isChecked("button[all=\"write\"]"); }));

	// A group's buttons add and take it; Set All takes every group, or with any on, none.
	click(f.app, suspend("suspendRead", "volume"));
	click(f.app, suspend("suspendRead", "mute"));
	REQUIRE(f.app.waitUntil([&] { return groups("suspendRead") == Json{"mute", "volume"}; }));
	CHECK(isChecked(suspend("suspendRead", "volume")));
	CHECK(!isChecked(suspend("suspendWrite", "volume")));
	click(f.app, suspend("suspendRead", "volume"));
	REQUIRE(f.app.waitUntil([&] { return groups("suspendRead") == Json{"mute"}; }));
	click(f.app, suspend("suspendRead", "all"));
	REQUIRE(f.app.waitUntil([&] { return groups("suspendRead") == Json::array(); }));
	click(f.app, suspend("suspendWrite", "all"));
	REQUIRE(f.app.waitUntil([&] { return groups("suspendWrite").size() == 8; }));
	REQUIRE(f.app.waitUntil([&] { return isChecked(suspend("suspendWrite", "all")); }));
	CHECK(!isChecked("button[all=\"suspend\"]"));

	// A suspends everything, reading and writing, and takes it all back.
	click(f.app, "button[all=\"suspend\"]");
	REQUIRE(f.app.waitUntil([&] { return groups("suspendRead").size() == 8 && groups("suspendWrite").size() == 8; }));
	REQUIRE(f.app.waitUntil([&] { return isChecked("button[all=\"suspend\"]"); }));
	click(f.app, "button[all=\"suspend\"]");
	REQUIRE(f.app.waitUntil([&] { return groups("suspendRead").empty() && groups("suspendWrite").empty(); }));

	// Another client's change shows.
	f.app.call("automation.set", {{"suspendWrite", {"eq"}}});
	REQUIRE(f.app.waitUntil([&] { return isChecked(suspend("suspendWrite", "eq")); }));
}

TEST_CASE("Read All and Write All on the project window's and the mixer's toolbar (pp. 58, 447, 871)", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	// CI's monitors can be too narrow for every toolbar section, so only the state buttons are shown.
	ui::Docking& docking = app.appUi().docking();
	for (const std::string& section : docking.sections("project", "toolbar"))
		docking.setSectionHidden("project", "toolbar", section, section != "states");
	const auto addTrack = [&app] { return app.call("track.add", {{"type", "audio"}}).at("track"); };
	const uint64_t first = addTrack().at("id").get<uint64_t>();
	const uint64_t second = addTrack().at("id").get<uint64_t>();
	for (const uint64_t track : {first, second})
		app.call("automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}, {"read", false}});
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const std::optional<ui::WindowId> mixer = app.appUi().mixerWindow(1);
	const auto button = [](const char* command) { return " button[command=\"" + std::string(command) + "\"]"; };
	// Whether the button is lit in both toolbars, or in neither.
	const auto lit = [&](const char* command, bool on)
	{
		const Json project = app.ui().dom(std::nullopt, "#toolbar" + button(command), 0).at("elements");
		const Json strip = app.ui().dom(mixer, ".mixer-toolbar" + button(command), 0).at("elements");
		return project.size() == 1 && strip.size() == 1 && hasClass(project.at(0), "checked") == on &&
			hasClass(strip.at(0), "checked") == on;
	};
	const auto press = [&](std::optional<ui::WindowId> window, const std::string& selector)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto reading = [&]
	{
		const Json lanes = app.call("automationLane.list").at("lanes");
		return std::count_if(lanes.begin(), lanes.end(), [](const Json& lane) { return lane.at("read") == true; });
	};
	const auto writing = [&]
	{
		int count = 0;
		const Json project = app.call("project.get");
		for (const char* kind : {"tracks", "busses"})
			for (const Json& each : project.at(kind))
				count += each.value("writeAutomation", false) ? 1 : 0;
		return count;
	};
	REQUIRE(app.waitUntil([&] { return lit("automation.readAll", false) && lit("automation.writeAll", false); }));

	// Lit as soon as one lane reads; then a click turns all off, the next one all on.
	const Json lanes = app.call("automationLane.list").at("lanes");
	app.call("automationLane.set", {{"lane", lanes.at(0).at("id")}, {"read", true}});
	REQUIRE(app.waitUntil([&] { return lit("automation.readAll", true); }));
	press(std::nullopt, "#toolbar" + button("automation.readAll"));
	REQUIRE(app.waitUntil([&] { return reading() == 0 && lit("automation.readAll", false); }));
	press(mixer, ".mixer-toolbar" + button("automation.readAll"));
	REQUIRE(app.waitUntil([&] { return reading() == 2 && lit("automation.readAll", true); }));

	// Two quick presses, the second before the first one's answer, turn all off and on again.
	const auto switches = [&]
	{
		const Json log = app.call("engine.commandLog").at("commands");
		return std::count_if(
			log.begin(), log.end(), [](const Json& entry) { return entry.at("command") == "automation.switchAll"; });
	};
	const auto switched = switches();
	for (int i = 0; i < 2; ++i)
		app.keys().run("automation.readAll", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return switches() == switched + 2; }));
	CHECK(reading() == 2);
	REQUIRE(app.waitUntil([&] { return lit("automation.readAll", true); }));

	// The same for one track's Write Automation, a lane's own and a bus's.
	app.call("track.set", {{"track", second}, {"writeAutomation", true}});
	REQUIRE(app.waitUntil([&] { return lit("automation.writeAll", true); }));
	press(mixer, ".mixer-toolbar" + button("automation.writeAll"));
	REQUIRE(app.waitUntil([&] { return writing() == 0 && lit("automation.writeAll", false); }));
	const Json bus = app.call("project.get").at("busses").at(0);
	app.call("bus.set", {{"bus", bus.at("id")}, {"writeAutomation", true}});
	REQUIRE(app.waitUntil([&] { return lit("automation.writeAll", true); }));
	app.call("bus.set", {{"bus", bus.at("id")}, {"writeAutomation", false}});
	REQUIRE(app.waitUntil([&] { return lit("automation.writeAll", false); }));
	app.call("automationLane.set", {{"lane", lanes.at(0).at("id")}, {"write", true}});
	REQUIRE(app.waitUntil([&] { return lit("automation.writeAll", true); }));
	app.call("automationLane.set", {{"lane", lanes.at(0).at("id")}, {"write", false}});
	REQUIRE(app.waitUntil([&] { return lit("automation.writeAll", false); }));
	press(std::nullopt, "#toolbar" + button("automation.writeAll"));
	REQUIRE(app.waitUntil([&] { return writing() > 2 && lit("automation.writeAll", true); }));

	// While automation is written, Write All punches out and the tracks stay write-enabled (p. 872).
	app.call("audio.setDevice", {{"blockSize", 64}});
	app.call("transport.play");
	app.call("audio.render", {{"frames", 4800}});
	const Json project = app.call("project.get");
	for (const Json& track : project.at("tracks"))
		if (track.at("id") == first)
			app.call("channel.set", {{"channel", track.at("channel")}, {"volume", 0.5}});
	REQUIRE(app.call("automation.get").at("writingLanes").size() == 1);
	app.keys().run("automation.writeAll", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.call("automation.get").at("writingLanes").empty(); }));
	CHECK(writing() > 2);
	app.call("transport.stop");
}

TEST_CASE("a narrow project window's toolbar gives up R and W before M, S and L", "[ui]")
{
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	const auto visible = [&app](const std::string& attribute)
	{
		const Json found = elements(app, "#toolbar [section=states] button[" + attribute + "]");
		return found.size() == 1 && found.at(0).at("visible").get<bool>();
	};
	// Windows of 1024 pixels, which CI's monitors have room for, as wide in dp as the ratio makes them.
	REQUIRE(app.main().pixelSize().width == 1024);
	for (const auto& [dp, states, automation] :
		{std::tuple{1700.0F, true, true}, std::tuple{1330.0F, true, false}, std::tuple{1024.0F, false, false}})
	{
		INFO(dp << " dp");
		app.setDpRatio(1024.0F / dp);
		app.shell().step(std::chrono::milliseconds(0));
		for (const char* state : {"mute", "solo", "listen"})
			CHECK(visible(std::string("deactivate=") + state) == states); // the section goes as a whole
		CHECK(visible("automation-all=read") == automation);
		CHECK(visible("automation-all=write") == automation);
	}
}

TEST_CASE("key commands for all tracks' Read and Write, the write modes and Punch Out (pp. 885-886)", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Json commands = app.keys().commands();
	const auto listed = [&](const std::string& command, const Json& parameters)
	{
		return std::any_of(commands.begin(), commands.end(),
			[&](const Json& each)
			{
				return each.at("command") == command && each.at("parameters") == parameters && each.at("keys").empty();
			});
	};
	CHECK(listed("automation.readAll", Json::object()));
	CHECK(listed("automation.writeAll", Json::object()));
	CHECK(listed("automation.punchOut", Json::object()));
	CHECK(!listed("automation.switchAll", Json::object())); // it needs a parameter
	Json assigned = Json::array();
	for (const auto& [mode, keys] :
		{std::pair{"touch", "F13"}, std::pair{"latch", "F14"}, std::pair{"crossover", "F15"}})
	{
		CHECK(listed("automation.set", {{"writeMode", mode}}));
		assigned.push_back({{"command", "automation.set"}, {"parameters", {{"writeMode", mode}}}, {"keys", {keys}}});
	}
	assigned.push_back({{"command", "automation.writeAll"}, {"keys", {"F16"}}});
	app.call("settings.set", {{"key", "ui.keyCommands"}, {"value", assigned}});
	REQUIRE(app.waitUntil([&] { return !app.keys().keysFor("automation.writeAll").empty(); }));
	for (const auto& [mode, keys] :
		{std::pair{"touch", "F13"}, std::pair{"crossover", "F15"}, std::pair{"latch", "F14"}})
	{
		app.ui().key(std::nullopt, keys);
		REQUIRE(app.waitUntil([&, mode = mode] { return app.call("automation.get").at("writeMode") == mode; }));
	}
	const uint64_t track = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	app.ui().key(std::nullopt, "F16");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json project = app.call("project.get");
			return std::any_of(project.at("tracks").begin(), project.at("tracks").end(),
				[track](const Json& each) { return each.at("id") == track && each.at("writeAutomation") == true; });
		}));
}

TEST_CASE("Edit > Automation Follows Events is checked while it is on, also after a restart (p. 874)", "[ui]")
{
	test::UiApp app({1200, 700});
	const std::string item = "#edit-menu menuitem[command=\"automation.followsEvents\"]";
	const auto shown = [&](bool on)
	{
		const Json found = elements(app, item);
		return found.size() == 1 && found.at(0).at("attributes").contains("checked") == on;
	};
	const auto toggle = [&]
	{
		click(app, "#menu-bar button[menu=\"edit-menu\"]");
		REQUIRE(app.waitUntil([&] { return visible(app, item); }));
		click(app, item);
	};
	app.appUi().showProject();
	REQUIRE(app.waitUntil([&] { return shown(false); }));
	toggle();
	REQUIRE(app.waitUntil([&] { return app.call("automation.get").at("followsEvents") == true && shown(true); }));

	app.restart();
	app.appUi().showProject();
	CHECK(app.call("automation.get").at("followsEvents") == true);
	REQUIRE(app.waitUntil([&] { return shown(true); }));
	toggle();
	REQUIRE(app.waitUntil([&] { return app.call("automation.get").at("followsEvents") == false && shown(false); }));
}

TEST_CASE("the automation panel's Show options open a parameter group's automation tracks on all tracks", "[ui]")
{
	// Reference manual p. 893.
	Panel f;
	const uint64_t other = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(other) + " .automation-toggle").size() == 1; }));
	const auto shows = [&](uint64_t track, const std::vector<std::string>& names)
	{
		std::vector<std::string> shown;
		for (const Json& parameter : elements(f.app, row(track) + " .automation-parameter"))
			shown.push_back(parameter.value("text", ""));
		return shown == names;
	};
	const auto bothShow = [&](const std::vector<std::string>& names)
	{ return f.app.waitUntil([&] { return shows(f.track, names) && shows(other, names); }); };
	const auto show = [&](const std::string& command)
	{ click(f.app, ".automation-column.show button[run=\"" + command + "\"]"); };
	const Json history = f.app.call("history.get");

	// Volume on both tracks, without automation and without changing the project.
	show("automation.showVolume");
	REQUIRE(bothShow({"Volume"}));
	CHECK(f.app.call("automationLane.list").at("lanes").empty());
	CHECK(f.app.call("history.get") == history);

	// Another group instead of it; repeated clicks step through its parameter sets and start again.
	show("automation.showPan");
	REQUIRE(bothShow({"Pan"}));
	show("automation.showPan");
	REQUIRE(bothShow({"Pan left", "Pan right"}));
	show("automation.showPan");
	REQUIRE(bothShow({"Pan"}));
	show("automation.showSends");
	REQUIRE(bothShow({"Send 1 level", "Send 1 on", "Send 1 pre/post"}));
	show("automation.showSends");
	REQUIRE(bothShow({"Send 2 level", "Send 2 on", "Send 2 pre/post"}));

	// No inserts: nothing to show.
	show("automation.showInserts");
	REQUIRE(bothShow({}));

	// Used Only, kept in ui.automationPanel, leaves out the tracks without automation and the sets without any.
	const Json lane =
		f.app.call("automationLane.add", {{"track", other}, {"target", {{"type", "sendLevel"}, {"number", 5}}}})
			.at("lane")
			.at("id");
	f.app.call("automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}}}}});
	click(f.app, "button[option=\"usedOnly\"]");
	REQUIRE(f.app.waitUntil([&]
		{ return f.app.call("settings.get", {{"key", "ui.automationPanel"}}).at("value").value("usedOnly", false); }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = elements(f.app, "button[option=\"usedOnly\"]");
			return hasClass(found.at(0), "checked");
		}));
	show("automation.showSends");
	REQUIRE(f.app.waitUntil([&] { return shows(other, {"Send 5 level"}); }));
	CHECK(shows(f.track, {}));

	// Hide All closes them, and Show Used opens every automation track with automation.
	show("track.hideAllAutomation");
	REQUIRE(bothShow({}));
	show("track.showUsedAutomation");
	REQUIRE(f.app.waitUntil([&] { return shows(other, {"Send 5 level"}); }));
	CHECK(shows(f.track, {}));

	// A group with nothing to show starts over: it doesn't go on after the set of the group before.
	const auto usedOnly = [&](bool on)
	{
		click(f.app, "button[option=\"usedOnly\"]");
		REQUIRE(f.app.waitUntil(
			[&] { return hasClass(elements(f.app, "button[option=\"usedOnly\"]").at(0), "checked") == on; }));
	};
	f.app.call("automationLane.remove", {{"lane", lane}});
	usedOnly(false);
	show("automation.showEq");
	REQUIRE(f.app.waitUntil([&] { return !shows(f.track, {}); }));
	usedOnly(true);
	show("automation.showSends");
	REQUIRE(bothShow({}));
	usedOnly(false);
	show("automation.showSends");
	REQUIRE(bothShow({"Send 1 level", "Send 1 on", "Send 1 pre/post"}));

	// A new project starts with a group's first set, also when the old one showed that.
	show("automation.showPan");
	REQUIRE(bothShow({"Pan"}));
	f.app.call("project.new");
	const uint64_t fresh = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	// The new track has an id of the old project's, whose row may still show: the other track's row goes with it.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return elements(f.app, row(other)).empty() &&
				elements(f.app, row(fresh) + " .automation-toggle").size() == 1;
		}));
	show("automation.showPan");
	REQUIRE(f.app.waitUntil([&] { return !shows(fresh, {}); }));
	CHECK(shows(fresh, {"Pan"}));
}

TEST_CASE("Show Data on Tracks shows a track's events on its automation tracks", "[ui]")
{
	// Reference manual pp. 893-894.
	Panel f;
	ui::EventDisplay& display = f.app.appUi().showProject();
	const uint64_t midi = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const Json part =
		f.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 8 * time::g_ticksPerQuarter}})
			.at("part")
			.at("id");
	Json notes = Json::array();
	for (int i = 0; i < 8; ++i)
		notes.push_back({{"position", i * time::g_ticksPerQuarter}, {"length", time::g_ticksPerQuarter / 2},
			{"pitch", 60 + i}, {"velocity", 0.8}});
	f.app.call("note.add", {{"part", part}, {"notes", notes}});
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(midi) + " .automation-toggle").size() == 1; }));
	click(f.app, row(midi) + " .automation-toggle");
	REQUIRE(f.app.waitUntil([&] { return display.laneAutomation().size() == 3; }));
	const auto parts = [&](size_t lane) -> size_t
	{
		const auto* contents =
			dynamic_cast<const ui::PartContents*>(display.eventArea().QuerySelector("part-contents"));
		return contents != nullptr && lane < contents->lanes().size() ? contents->lanes()[lane].parts.size() : 0;
	};

	// On by default: the automation track's lane has the part's notes, as the track's own has.
	REQUIRE(f.app.waitUntil([&] { return parts(1) == 1; }));
	CHECK(parts(2) == 1);
	CHECK(parts(0) == 0);
	f.app.call("automation.set", {{"showDataOnTracks", false}});
	REQUIRE(f.app.waitUntil([&] { return parts(2) == 0; }));
	CHECK(parts(1) == 1);
	f.app.call("automation.set", {{"showDataOnTracks", true}});
	REQUIRE(f.app.waitUntil([&] { return parts(2) == 1; }));

	// An audio event's waveform shows on its track's automation tracks too.
	const Json media =
		f.app.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = f.app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	f.app.call(
		"audioEvent.add", {{"track", f.track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 480000}});
	const auto waveforms = [&] { return elements(f.app, ".waveforms waveform").size(); };
	REQUIRE(f.app.waitUntil([&] { return waveforms() == 1; }));
	click(f.app, row(f.track) + " .automation-toggle");
	REQUIRE(f.app.waitUntil([&] { return waveforms() == 2; }));
	f.app.call("automation.set", {{"showDataOnTracks", false}});
	REQUIRE(f.app.waitUntil([&] { return waveforms() == 1; }));
}

TEST_CASE("Reveal Parameter on Write opens the automation track of a parameter that is written", "[ui]")
{
	// Reference manual p. 894.
	Panel f;
	const uint64_t channel = f.channel();
	f.app.call("track.set", {{"track", f.track}, {"writeAutomation", true}});
	const auto writing = [&] { return !f.app.call("automation.get").at("writingLanes").empty(); };
	const auto rows = [&] { return elements(f.app, row(f.track) + " .automation-parameter"); };

	// Off by default: the volume's writing shows nothing.
	f.app.call("transport.play");
	f.app.call("channel.set", {{"channel", channel}, {"volume", -6.0}});
	REQUIRE(f.app.waitUntil(writing));
	f.app.call("transport.stop");
	REQUIRE(f.app.waitUntil([&] { return !writing(); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(rows().empty());

	// On, the pan's shows, and only it.
	f.app.call("automation.set", {{"revealOnWrite", true}});
	f.app.call("transport.play");
	f.app.call("channel.set", {{"channel", channel}, {"pan", 0.5}});
	REQUIRE(f.app.waitUntil([&] { return rows().size() == 1 && rows().at(0).value("text", "") == "Pan"; }));

	// Hidden while it is written, it stays hidden.
	REQUIRE(writing());
	f.app.keys().run("track.hideAllAutomation", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return rows().empty(); }));
	f.app.call("channel.set", {{"channel", channel}, {"pan", 0.25}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(rows().empty());
	f.app.call("transport.stop");
}

TEST_CASE("the automation panel's pages are translated in pseudo mode", "[ui]")
{
	Panel f(true);
	const auto audit = [&](const std::string& selector)
	{
		const Json found = f.app.ui().dom(std::nullopt, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(found.at(0).at("visible") == true);
		CHECK(test::translatedTree(found.at(0)));
	};
	audit(".automation-tabs");
	audit(".automation-page.operations");
	click(f.app, ".automation-tab[page=\"settings\"]");
	REQUIRE(f.app.waitUntil([&] { return visible(f.app, ".automation-page.settings"); }));
	audit(".automation-page.settings");
	for (const char* setting : {"lastTouchedParameter", "freezeTrim"})
		CHECK(test::selectOptions(f.app, std::string(".automation-panel select[setting=") + setting + "]").size() == 3);
}
