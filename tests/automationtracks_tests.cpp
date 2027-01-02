// SPDX-License-Identifier: GPL-3.0-or-later
// Automation tracks (#121, docs/features/automation-tracks.md) in the app's project window, driven with ui::Automation
// as MCP's UI tools drive it: showing and hiding them, the parameter selector, the drawing and line tools, selecting,
// moving and scaling points, and the static value line.
#include "uiapp.h"

#include "engine/audio/automation.h"
#include "engine/engine.h"
#include "engine/processors/builtin.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/markers.h"
#include "ui/rmlui.h"
#include "ui/signaturetrack.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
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

	// Whether the first element that the selector finds has the focus.
	bool focused(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		if (found.empty())
			return false;
		const Json pseudoClasses = found.at(0).value("pseudoClasses", Json::array());
		return std::find(pseudoClasses.begin(), pseudoClasses.end(), "focus") != pseudoClasses.end();
	}

	std::string row(uint64_t track)
	{
		return "#track-list listitem[value=\"" + std::to_string(track) + "\"]";
	}

	// The project window, at a dp ratio of 1, with an audio track on a linear time base, so that points are in
	// samples, and snapping off.
	struct Automation
	{
		Automation() : display(app.appUi().showProject())
		{
			app.setDpRatio(1.0F);
			app.shell().step(std::chrono::milliseconds(0));
			track = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
			app.call("track.set", {{"track", track}, {"timeBase", "linear"}});
			app.call("snap.set", {{"on", false}});
			REQUIRE(app.waitUntil([&] { return elements(app, row(track) + " .automation-toggle").size() == 1; }));
		}

		void click(const std::string& selector, const std::vector<std::string>& modifiers = {})
		{
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void clickAt(int x, int y, const std::vector<std::string>& modifiers = {})
		{
			app.ui().click(std::nullopt, {"", 0, ui::Point{x, y}}, ui::MouseButton::Left, 1, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void drag(int x0, int y0, int x1, int y1, const std::vector<std::string>& modifiers = {})
		{
			app.ui().drag(std::nullopt, {"", 0, ui::Point{x0, y0}}, {"", 0, ui::Point{x1, y1}}, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json lanes() { return app.call("automationLane.list", {{"track", track}}).at("lanes"); }

		Json lane(const Json& id)
		{
			const Json all = lanes();
			const auto found =
				std::find_if(all.begin(), all.end(), [&id](const Json& lane) { return lane.at("id") == id; });
			REQUIRE(found != all.end());
			return *found;
		}

		// Shows the track's automation and waits for its first automation track, volume; returns the lane it shows.
		Json showVolume()
		{
			click(row(track) + " .automation-toggle");
			REQUIRE(app.waitUntil([&] { return elements(app, ".automation-row .automation-parameter").size() == 1; }));
			REQUIRE(app.waitUntil(
				[&] { return elements(app, ".automation-parameter").at(0).value("text", "") == "Volume"; }));
			REQUIRE(display.laneAutomation().size() == 2);
			return display.laneAutomation()[1];
		}

		// The same with a volume lane without points that is already in the project and doesn't read (#1918).
		Json show()
		{
			const Json id =
				app.call("automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}, {"read", false}})
					.at("lane")
					.at("id");
			REQUIRE(app.waitUntil([&] { return display.project().at("automation").size() == 1; }));
			REQUIRE(showVolume() == id);
			return id;
		}

		// The automation lane's box in the event display, in the window's pixels.
		Json box(const Json& id)
		{
			const Json found = elements(app, ".automation-lane[lane=\"" + id.dump() + "\"]");
			REQUIRE(found.size() == 1);
			return found[0].at("box");
		}

		// The x of a time in seconds, and the y of a display value from 0 (bottom) to 1, in the lane.
		int x(double seconds)
		{
			const Json lanes = elements(app, "event-lanes.events").at(0).at("box");
			return lanes.at("x").get<int>() + static_cast<int>(std::lround(seconds / display.view().scale));
		}

		int y(const Json& id, double value)
		{
			const Json lane = box(id);
			return lane.at("y").get<int>() +
				static_cast<int>(std::lround((1.0 - value) * lane.at("height").get<double>()));
		}

		const ui::Curve& curveElement(const char* which, const Json& id) const
		{
			const std::string selector = ".automation-lane[lane=\"" + id.dump() + "\"] curve." + which;
			const auto* found = dynamic_cast<const ui::Curve*>(display.eventArea().QuerySelector(selector));
			REQUIRE(found != nullptr);
			return *found;
		}

		std::vector<ui::CurvePoint> curve(const char* which, const Json& id) const
		{
			return curveElement(which, id).points();
		}

		// The segment of the lane's curve whose Bézier handle shows.
		std::optional<size_t> handle(const Json& id) const { return curveElement("automation-curve", id).bendHandle(); }

		void hover(int x, int y)
		{
			app.ui().move(std::nullopt, {"", 0, ui::Point{x, y}});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Waits until the display has read the lane as the engine has it, so that the next gesture edits what is there
		// (its curve shows a gesture's result at once).
		void settle(const Json& id)
		{
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json& project = display.project();
					const Json expected = lane(id);
					return project.is_object() &&
						std::any_of(project.at("automation").begin(), project.at("automation").end(),
							[&expected](const Json& shown) { return shown == expected; });
				}));
		}

		test::UiApp app{{1000, 500}};
		ui::EventDisplay& display;
		uint64_t track = 0;
	};
}

TEST_CASE("automation tracks show and hide below their track, and the parameter selector picks their parameter", "[ui]")
{
	Automation f;
	// Show/Hide Automation opens an automation track for the first parameter (reference manual p. 880), without a
	// lane in the project until a tool draws on it, and so without an undo step (#1918).
	const Json history = f.app.call("history.get");
	const Json volume = f.showVolume();
	f.app.ui().screenshot(f.app.main().id(), {});
	CHECK(f.lanes().empty());
	REQUIRE(f.display.unaddedLane(volume.get<uint64_t>()) != nullptr);
	CHECK(f.display.unaddedLane(volume.get<uint64_t>())->at("target").at("type") == "volume");
	CHECK(hasClass(elements(f.app, row(f.track) + " .automation-toggle").at(0), "checked"));
	// The track's row reaches over its automation track's lane, which is level with the automation row.
	const Json trackRow = elements(f.app, row(f.track)).at(0).at("box");
	CHECK(trackRow.at("height").get<int>() == static_cast<int>(2 * ui::g_trackHeight));
	CHECK(elements(f.app, ".automation-row").at(0).at("box").at("y") == f.box(volume).at("y"));
	// The static value line shows the channel's volume while the lane has no points.
	REQUIRE(f.app.waitUntil([&] { return f.curve("static-value", volume).size() == 1; }));
	CHECK(f.curve("static-value", volume)[0].value == Approx(60.0 / 66.0)); // 0 dB from -60 to 6

	// Append Automation Track adds the next parameter's.
	f.click(".automation-row .automation-append");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-parameter").at(1).value("text", "") == "Pan"; }));

	// The parameter selector lists the track's parameters, which the search narrows; picking one shows it instead.
	f.app.ui().click(std::nullopt, {".automation-parameter", 1, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(hasClass(elements(f.app, "#automation-parameter-menu").at(0), "open"));
	// The fader's five, the 109 of the channel strip's sections, three controls per audio send, a level per cue send
	// and the eight direct routing switches.
	CHECK(elements(f.app, "#automation-parameter-menu menuitem.automation-target").size() ==
		5 + 109 + (3 * 16) + engine::g_maxCueMixes + 8);
	CHECK(elements(f.app, "#automation-parameter-menu menuitem.checked").at(0).value("text", "") == "Pan");
	// The selector is taller than the window and opens at its top, where it stays while the search narrows it and
	// when the search text goes again (#1665): it doesn't jump under its button.
	const auto top = [&f]
	{
		f.app.shell().step(std::chrono::milliseconds(0));
		f.app.shell().step(std::chrono::milliseconds(0)); // the update in which a resized menu moves
		return elements(f.app, "#automation-parameter-menu").at(0).at("box").at("y").get<int>();
	};
	const int opened = top();
	f.click("#automation-parameter-menu .automation-search");
	f.app.ui().text(std::nullopt, "LEFT");
	CHECK(top() == opened);
	CHECK(elements(f.app, "#automation-parameter-menu menuitem.automation-target:not(.hidden)").size() == 1);
	for (int i = 0; i < 4; ++i)
		f.app.ui().key(std::nullopt, "Backspace");
	CHECK(top() == opened);
	CHECK(elements(f.app, "#automation-parameter-menu menuitem.automation-target:not(.hidden)").size() ==
		5 + 109 + (3 * 16) + engine::g_maxCueMixes + 8);
	f.app.ui().text(std::nullopt, "LEFT");
	CHECK(top() == opened);
	CHECK(elements(f.app, "#automation-parameter-menu menuitem.automation-target:not(.hidden)").size() == 1);
	// The keys skip the parameters that the search hides: Shift+Tab from the search field and Up from the first item
	// go round to the last shown one, and Tab from there round to the search field (#524).
	const std::string search = "#automation-parameter-menu .automation-search";
	const std::string first = "#automation-parameter-menu menuitem[automation-function=remove]";
	const std::string shown = "#automation-parameter-menu menuitem.automation-target:not(.hidden)";
	REQUIRE(focused(f.app, search));
	f.app.ui().key(std::nullopt, "Shift+Tab");
	CHECK(focused(f.app, shown));
	f.app.ui().key(std::nullopt, "Tab");
	CHECK(focused(f.app, search));
	f.app.ui().key(std::nullopt, "Tab");
	CHECK(focused(f.app, first));
	f.app.ui().key(std::nullopt, "Up");
	CHECK(focused(f.app, shown));
	f.app.ui().key(std::nullopt, "Down");
	CHECK(focused(f.app, first));
	REQUIRE(hasClass(elements(f.app, "#automation-parameter-menu").at(0), "open"));
	f.click("#automation-parameter-menu menuitem.automation-target:not(.hidden)");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return elements(f.app, ".automation-parameter").size() == 2 &&
				elements(f.app, ".automation-parameter").at(1).value("text", "") == "Pan left";
		}));
	CHECK(f.lanes().empty());

	// Remove Parameter closes its automation track.
	f.app.ui().click(std::nullopt, {".automation-parameter", 1, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.click("#automation-parameter-menu menuitem[automation-function=\"remove\"]");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 1; }));

	// Hiding closes the automation tracks; Show All Used Automation opens those with points, on every track. None of
	// this changed the project.
	f.click(row(f.track) + " .automation-toggle");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").empty(); }));
	CHECK(f.display.laneAutomation() == std::vector<uint64_t>{0});
	CHECK(f.lanes().empty());
	CHECK(f.app.call("history.get") == history);
	const Json used =
		f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "volume"}}}}).at("lane").at("id");
	f.app.call("automationPoint.add", {{"lane", used}, {"points", {{{"position", 0}, {"value", -6.0}}}}});
	const uint64_t other = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	f.app.call("automationLane.add", {{"track", other}, {"target", {{"type", "pan"}}}}); // unused
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("automation").size() == 2; }));
	f.app.keys().run("track.showUsedAutomation", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 1; }));
	CHECK(f.display.automationShown(f.track));
	CHECK(!f.display.automationShown(other));
	f.app.keys().run("track.hideAllAutomation", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").empty(); }));
	// The context menu's command shows the selected tracks' automation.
	f.app.appUi().trackList()->select({other});
	f.app.keys().run("track.toggleAutomationSelected", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(other) + " .automation-row").size() == 1; }));
	// Remove Unused Parameters removes the track's lanes without points and closes their automation tracks.
	f.app.ui().click(
		std::nullopt, {row(other) + " .automation-parameter", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.click("#automation-parameter-menu menuitem[automation-function=\"removeUnused\"]");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("automationLane.list", {{"track", other}}).at("lanes").empty(); }));
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(other) + " .automation-row").empty(); }));

	// Remove Parameter on a lane in the project with points removes it, and its automation track closes and stays
	// closed after the project is read again.
	f.app.keys().run("track.showUsedAutomation", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(f.track) + " .automation-row").size() == 1; }));
	f.app.ui().click(
		std::nullopt, {row(f.track) + " .automation-parameter", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.click("#automation-parameter-menu menuitem[automation-function=\"remove\"]");
	REQUIRE(f.app.waitUntil([&] { return f.lanes().empty(); }));
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(f.track) + " .automation-row").empty(); }));
	f.app.call("track.add", {{"type", "audio"}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("tracks").size() == 3; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(f.app, ".automation-row").empty());
}

namespace
{
	void offersSendControl(const std::string& label, const std::string& type)
	{
		const int height = GENERATE(600, 684);
		CAPTURE(height);
		Automation f;
		f.app.shell().setBounds(f.app.main().id(), {0, 0, 1024, height});
		f.app.ui().screenshot(f.app.main().id(), {});
		f.showVolume();
		f.click(".automation-parameter");
		f.click("#automation-parameter-menu .automation-search");
		f.app.ui().text(std::nullopt, label);
		const std::string choice = "#automation-parameter-menu menuitem.automation-target:not(.hidden)";
		REQUIRE(f.app.waitUntil([&] { return elements(f.app, choice).size() == 1; }));
		f.click(choice);
		REQUIRE(
			f.app.waitUntil([&] { return elements(f.app, ".automation-parameter").at(0).value("text", "") == label; }));
		REQUIRE(f.display.laneAutomation().size() == 2);
		const Json* lane = f.display.unaddedLane(f.display.laneAutomation()[1]);
		REQUIRE(lane != nullptr);
		CHECK(lane->at("target") == Json{{"type", type}, {"number", 16}});
		CHECK(f.lanes().empty()); // selecting a parameter creates no project data until points are drawn
	}
}

// A test per send control, as each starts the app twice: together they took a sanitizer build over two minutes.
TEST_CASE("the automation parameter selector offers the audio send's level control", "[ui]")
{
	offersSendControl("Send 16 level", "sendLevel");
}

TEST_CASE("the automation parameter selector offers the audio send's on switch", "[ui]")
{
	offersSendControl("Send 16 on", "sendOn");
}

TEST_CASE("the automation parameter selector offers the audio send's pre/post switch", "[ui]")
{
	offersSendControl("Send 16 pre/post", "sendPreFader");
}

TEST_CASE("showing automation records no undo step, and the first points add their lane in their undo step", "[ui]")
{
	Automation f;
	const Json history = f.app.call("history.get");
	const Json shown = f.showVolume();
	CHECK(f.app.call("history.get") == history);

	// The draw tool's first click adds the lane, which reads, with its point: one undo step (#1918).
	f.display.setTool(ui::Tool::Draw);
	f.clickAt(f.x(1.0), f.y(shown, 0.5));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json all = f.lanes();
			return all.size() == 1 && all[0].at("points").size() == 1;
		}));
	const Json volume = f.lanes()[0].at("id");
	CHECK(f.lane(volume).at("target").at("type") == "volume");
	CHECK(f.lane(volume).at("read") == true);
	const Json steps = f.app.call("history.get").at("steps");
	REQUIRE(steps.size() == history.at("steps").size() + 1);
	CHECK(steps.back().at("action") == "Draw Automation");
	REQUIRE(f.app.waitUntil(
		[&] { return f.display.laneAutomation() == std::vector<uint64_t>{0, volume.get<uint64_t>()}; }));

	// Undo takes the lane with its point and leaves the automation track shown and empty; redo brings them back.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const std::vector<uint64_t>& lanes = f.display.laneAutomation();
			return f.lanes().empty() && lanes.size() == 2 && f.display.unaddedLane(lanes[1]) != nullptr;
		}));
	CHECK(f.display.automationShown(f.track));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json parameters = elements(f.app, ".automation-parameter");
			return parameters.size() == 1 && parameters.at(0).value("text", "") == "Volume";
		}));
	f.app.call("history.redo");
	REQUIRE(f.app.waitUntil(
		[&] { return f.display.laneAutomation() == std::vector<uint64_t>{0, volume.get<uint64_t>()}; }));
	CHECK(f.lane(volume).at("points").size() == 1);
}

TEST_CASE("a volume lane's static value line follows the channel without a project read", "[ui]")
{
	// A step that changed only channels, such as each step of a fader drag, reads no project (#1881): the display
	// asks again for the lanes' targets, whose values the line shows.
	Automation f;
	const Json volume = f.show();
	REQUIRE(f.app.waitUntil([&] { return f.curve("static-value", volume).size() == 1; }));
	CHECK(f.curve("static-value", volume)[0].value == Approx(60.0 / 66.0)); // 0 dB from -60 to 6
	Json channel;
	const Json project = f.app.call("project.get");
	for (const Json& each : project.at("tracks"))
		if (each.at("id") == f.track)
			channel = each.at("channel");
	ui::EngineBinding& binding = f.app.appUi().binding();
	REQUIRE(f.app.waitUntil([&binding] { return binding.waiting("project.get") == 0; }));
	size_t reads = 0;
	const ui::Subscription counted = binding.onResult("project.get", [&reads](const engine::Result&) { ++reads; });
	f.app.call("channel.set", {{"channel", channel}, {"volume", -6.0}});
	CHECK(f.app.waitUntil(
		[&]
		{
			const auto line = f.curve("static-value", volume);
			return line.size() == 1 && line[0].value == Approx(54.0 / 66.0);
		}));
	CHECK(reads == 0);
}

TEST_CASE("Show/Hide Automation lies in its track's lower left corner, inside the row, at every track height", "[ui]")
{
	// #1773: the button ended on the row's last pixel, over the selection frame and the separator to the next row, and
	// was 24 dp wide although its rule gives it 16. It stays left of the name, clear of the row's lower edge, and above
	// the 4 dp at that edge that size the track wherever the row has room for both.
	Automation f;
	const auto box = [&f](const std::string& selector)
	{
		const Json found = elements(f.app, selector);
		REQUIRE(found.size() == 1);
		return found[0].at("box");
	};
	const auto right = [](const Json& box) { return box.at("x").get<int>() + box.at("width").get<int>(); };
	const auto bottom = [](const Json& box) { return box.at("y").get<int>() + box.at("height").get<int>(); };
	const auto meet = [&](const Json& a, const Json& b)
	{
		return a.at("x").get<int>() < right(b) && b.at("x").get<int>() < right(a) && a.at("y").get<int>() < bottom(b) &&
			b.at("y").get<int>() < bottom(a);
	};
	const std::string toggle = row(f.track) + " .automation-toggle";
	const auto place = [&](double height)
	{
		f.display.setTrackHeight(f.track, height);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	for (const double height : {ui::g_minTrackHeight, 30.0, ui::g_trackHeight, 64.0, 120.0})
	{
		INFO("track height " << height);
		place(height);
		REQUIRE(f.app.waitUntil([&] { return box(row(f.track)).at("height").get<double>() == height; }));
		const Json own = box(row(f.track));
		const Json button = box(toggle);
		INFO("row " << own.dump() << ", button " << button.dump());
		CHECK(button.at("width").get<int>() == 16);
		CHECK(button.at("height").get<int>() == 16);
		CHECK(button.at("x").get<int>() >= own.at("x").get<int>() + 4); // the row's padding
		CHECK(button.at("y").get<int>() >= own.at("y").get<int>() + 2);
		CHECK(bottom(button) <= bottom(own) - 2); // the frame and the separator stay whole
		if (height >= 22.0)                       // room for the button above the 4 dp that size the track
			CHECK(bottom(button) <= bottom(own) - 4);
		CHECK(!meet(button, box(row(f.track) + " .track-name")));
		CHECK(!meet(button, box(row(f.track) + " .track-controls")));
	}
	// With the automation tracks shown, it stays in the track's own part, above the first automation row.
	f.show();
	for (const double height : {ui::g_minTrackHeight, ui::g_trackHeight, 64.0})
	{
		INFO("track height " << height);
		place(height);
		REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(f.track) + " .automation-row").size() == 1; }));
		REQUIRE(f.app.waitUntil(
			[&]
			{
				return box(row(f.track) + " .automation-row").at("y").get<int>() ==
					box(row(f.track)).at("y").get<int>() + static_cast<int>(height);
			}));
		CHECK(bottom(box(toggle)) <= box(row(f.track) + " .automation-row").at("y").get<int>() - 2);
	}
}

TEST_CASE("the draw, line and erase tools draw automation, and the static value line shows without it", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	const int top = f.y(volume, 0.9);
	const int bottom = f.y(volume, 0.1);

	// The draw tool: a click adds a point there and turns reading on (reference manual pp. 872-873).
	f.display.setTool(ui::Tool::Draw);
	f.clickAt(f.x(1.0), f.y(volume, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points").size() == 1; }));
	CHECK(f.lane(volume).at("read") == true);
	const Json first = f.lane(volume).at("points")[0];
	CHECK(first.at("position").get<double>() == Approx(48000.0).margin(480.0));
	CHECK(first.at("value").get<double>() == Approx(-27.0).margin(1.0)); // halfway from -60 to 6 dB
	REQUIRE(f.app.waitUntil([&] { return f.curve("static-value", volume).empty(); }));
	f.settle(volume);

	// A drag draws a curve; a straight one keeps only its ends.
	f.drag(f.x(2.0), top, f.x(3.0), bottom);
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points").size() == 3; }));
	f.settle(volume);
	Json points = f.lane(volume).at("points");
	CHECK(points[1].at("value").get<double>() > points[2].at("value").get<double>());
	CHECK(points[2].at("position").get<double>() == Approx(3.0 * 48000.0).margin(960.0));

	// The line tool in line mode: two points from the press to the release, which replace those between.
	f.display.setTool(ui::Tool::Line);
	f.display.setLineMode(ui::LineMode::Line);
	f.drag(f.x(1.5), bottom, f.x(3.5), top);
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points").size() == 3; }));
	f.settle(volume);
	points = f.lane(volume).at("points");
	CHECK(points[0].at("position").get<double>() == Approx(48000.0).margin(480.0)); // outside it, kept
	CHECK(points[1].at("position").get<double>() == Approx(1.5 * 48000.0).margin(960.0));
	CHECK(points[2].at("value").get<double>() > points[1].at("value").get<double>());

	// Square mode: steps between the press's value and the release's, a grid period apart.
	f.display.setLineMode(ui::LineMode::Square);
	f.drag(f.x(4.0), bottom, f.x(6.0), top);
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points").size() > 6; }));
	f.settle(volume);
	points = f.lane(volume).at("points");
	CHECK(points[3].at("shape") == "step");
	CHECK(points[3].at("value").get<double>() < points[4].at("value").get<double>());
	CHECK(points[5].at("value").get<double>() == Approx(points[3].at("value").get<double>()));

	// Sine and triangle draw their waves; parabola one bent segment.
	for (const ui::LineMode mode : {ui::LineMode::Sine, ui::LineMode::Triangle, ui::LineMode::Parabola})
	{
		const size_t before = f.lane(volume).at("points").size();
		f.display.setLineMode(mode);
		f.drag(f.x(6.2), bottom, f.x(6.9), top);
		REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points").size() != before; }));
		f.settle(volume);
	}
	points = f.lane(volume).at("points");
	const auto bent =
		std::find_if(points.begin(), points.end(), [](const Json& p) { return p.at("shape") == "curve"; });
	CHECK(bent != points.end());

	// The erase tool removes the point clicked.
	const size_t count = f.lane(volume).at("points").size();
	f.display.setTool(ui::Tool::Erase);
	f.clickAt(f.x(1.0), f.y(volume, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points").size() == count - 1; }));

	// Reading off grays the curve out and shows the static value line again (reference manual p. 870).
	f.click(".automation-row .automation-read");
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("read") == false; }));
	REQUIRE(f.app.waitUntil([&] { return hasClass(elements(f.app, ".automation-lane").at(0), "off"); }));
	CHECK(f.curve("static-value", volume).size() == 1);

	// The line tool does nothing on a step curve, such as mute's (reference manual p. 874).
	const Json mute =
		f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "mute"}}}}).at("lane").at("id");
	f.settle(mute);
	f.display.setAutomationTarget(volume.get<uint64_t>(), {{"type", "mute"}});
	REQUIRE(
		f.app.waitUntil([&] { return elements(f.app, ".automation-lane[lane=\"" + mute.dump() + "\"]").size() == 1; }));
	f.display.setTool(ui::Tool::Line);
	f.drag(f.x(1.0), bottom, f.x(2.0), top);
	f.app.shell().step(std::chrono::milliseconds(50));
	CHECK(f.lane(mute).at("points").empty());
}

TEST_CASE("automation points are selected, moved, scaled and deleted with the object selection tool", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	f.app.call("automationPoint.add",
		{{"lane", volume},
			{"points", {{{"position", 48000}, {"value", -27.0}}, {{"position", 96000}, {"value", -10.5}}}}});
	f.settle(volume);
	const Json ids = {f.lane(volume).at("points")[0].at("id"), f.lane(volume).at("points")[1].at("id")};
	const auto selection = [&] { return f.display.selectedPoints(); };

	// A click selects a point, Ctrl-click adds one (reference manual p. 875).
	f.clickAt(f.x(1.0), f.y(volume, 0.5));
	REQUIRE(selection().size() == 1);
	CHECK(selection().at(volume.get<uint64_t>()) == std::set<uint64_t>{ids[0].get<uint64_t>()});
	CHECK(elements(f.app, ".event-display").at(0).at("attributes").value("automation-selection", "") ==
		volume.dump() + ":" + ids[0].dump());
	f.clickAt(f.x(2.0), f.y(volume, 0.75), {"ctrl"});
	CHECK(selection().at(volume.get<uint64_t>()).size() == 2);

	// Two selected points of a ramp curve show the automation event editor; dragging the middle of its top scales
	// them vertically from its bottom (reference manual p. 876).
	REQUIRE(f.app.waitUntil([&] { return hasClass(elements(f.app, ".automation-editor").at(0), "shown"); }));
	const Json editor = elements(f.app, ".automation-editor").at(0).at("box");
	const int middle = editor.at("x").get<int>() + (editor.at("width").get<int>() / 2);
	const int editorTop = editor.at("y").get<int>();
	f.drag(middle, editorTop, middle, editorTop - 5);
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points")[1].at("value").get<double>() > -10.0; }));
	CHECK(f.lane(volume).at("points")[0].at("value").get<double>() == Approx(-27.0).margin(0.01));
	f.settle(volume);

	// Its top border elsewhere moves them up or down.
	const double low = f.lane(volume).at("points")[0].at("value").get<double>();
	const Json moved = elements(f.app, ".automation-editor").at(0).at("box");
	const int quarter = moved.at("x").get<int>() + (moved.at("width").get<int>() / 3);
	f.drag(quarter, moved.at("y").get<int>(), quarter, moved.at("y").get<int>() + 4);
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points")[0].at("value").get<double>() < low - 1.0; }));
	f.settle(volume);

	// Dragging a selected point moves the selection in time and value.
	const Json before = f.lane(volume).at("points");
	const double v0 = (before[0].at("value").get<double>() + 60.0) / 66.0;
	f.drag(f.x(1.0), f.y(volume, v0), f.x(1.5), f.y(volume, v0));
	REQUIRE(
		f.app.waitUntil([&] { return f.lane(volume).at("points")[0].at("position").get<double>() > 1.4 * 48000.0; }));
	CHECK(f.lane(volume).at("points")[1].at("position").get<double>() == Approx(2.5 * 48000.0).margin(960.0));
	CHECK(f.lane(volume).at("points")[0].at("value").get<double>() ==
		Approx(before[0].at("value").get<double>()).margin(0.5));
	f.settle(volume);

	// A rectangle from an empty spot selects the points in it.
	f.drag(f.x(1.2), f.y(volume, 0.98), f.x(1.8), f.y(volume, 0.02));
	REQUIRE(selection().size() == 1);
	CHECK(selection().at(volume.get<uint64_t>()) == std::set<uint64_t>{ids[0].get<uint64_t>()});

	// Delete removes the selected points; selecting an event deselects them.
	f.app.keys().run("edit.delete", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points").size() == 1; }));
	CHECK(selection().empty());
	f.settle(volume);
	f.clickAt(f.x(2.5), f.y(volume, (f.lane(volume).at("points")[0].at("value").get<double>() + 60.0) / 66.0));
	CHECK(selection().size() == 1);
	f.clickAt(f.x(0.5), elements(f.app, "event-lanes.events").at(0).at("box").at("y").get<int>() + 10);
	CHECK(selection().empty());
}

TEST_CASE(
	"with the selection tools combined, an automation track's pointer is the tool chosen, as a press uses it", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	f.display.setCombineSelectionTools(true);
	const auto pointer = [&f] { return elements(f.app, ".event-area").at(0).at("attributes").value("pointer", ""); };
	// In the upper half, where an event lane's pointer is the range selection tool's.
	f.app.ui().move(std::nullopt, {"", 0, ui::Point{f.x(1.0), f.y(volume, 0.9)}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.waitUntil([&] { return pointer() == "objectSelection"; }));
	f.app.ui().move(std::nullopt, {"", 0, ui::Point{f.x(1.0) + 1, f.y(volume, 0.9)}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(pointer() == "objectSelection");
}

TEST_CASE("an automation track's curve leaves gaps after terminators and in virgin territory", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	f.app.call("automationPoint.add",
		{{"lane", volume},
			{"points",
				{{{"position", 48000}, {"value", -6.0}, {"terminator", true}}, {{"position", 96000}, {"value", 0.0}},
					{{"position", 144000}, {"value", -12.0}}}}});
	f.settle(volume);
	const auto terminators = [&f, &volume]()
	{
		std::vector<bool> result;
		for (const ui::CurvePoint& point : f.curve("automation-curve", volume))
			result.push_back(point.terminator);
		return result;
	};
	CHECK(terminators() == std::vector<bool>{true, false, false});
	const auto virgin = [&f, &volume]()
	{
		const std::string selector = ".automation-lane[lane=\"" + volume.dump() + "\"] curve.automation-curve";
		const auto* curve = dynamic_cast<const ui::Curve*>(f.display.eventArea().QuerySelector(selector));
		return curve != nullptr && curve->virginTerritory();
	};
	CHECK(!virgin());

	// Virgin territory is no undo step, but the curve follows it.
	f.app.call("automation.set", {{"virginTerritory", true}});
	REQUIRE(f.app.waitUntil(virgin));
	f.app.call("automation.set", {{"virginTerritory", false}});
	REQUIRE(f.app.waitUntil([&] { return !virgin(); }));
	CHECK(terminators() == std::vector<bool>{true, false, false});
}

TEST_CASE("an automation move preview keeps a terminator before a point at the same position", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	Json points = Json::array();
	points.push_back({{"position", 48000}, {"value", -6.0}});
	for (int i = 2; i < 25; ++i)
		points.push_back({{"position", i * 48000}, {"value", -6.0}});
	points.push_back({{"position", 25 * 48000}, {"value", -12.0}, {"terminator", true}});
	points.push_back({{"position", 25 * 48000}, {"value", 0.0}});
	for (int i = 26; i < 50; ++i)
		points.push_back({{"position", i * 48000}, {"value", -6.0}});
	f.app.call("automationPoint.add", {{"lane", volume}, {"points", points}});
	f.settle(volume);
	const ui::Target from{"", 0, ui::Point{f.x(1.0), f.y(volume, 54.0 / 66.0)}};
	const ui::Target to{"", 0, ui::Point{f.x(1.25), f.y(volume, 54.0 / 66.0)}};
	f.app.ui().press(std::nullopt, from, ui::MouseButton::Left);
	f.app.ui().move(std::nullopt, to);
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto shown = f.curve("automation-curve", volume);
	REQUIRE(shown.size() == points.size());
	const auto gap = std::find_if(
		shown.begin(), shown.end(), [](const ui::CurvePoint& point) { return std::abs(point.position - 25.0) < 1e-6; });
	REQUIRE(gap != shown.end());
	REQUIRE(std::next(gap) != shown.end());
	CHECK(gap->terminator);
	CHECK_FALSE(std::next(gap)->terminator);
	f.app.ui().release(std::nullopt, to, ui::MouseButton::Left);
}

TEST_CASE("a Ctrl-drag moves the selected automation points in one direction, and the editor tilts and stretches them",
	"[ui]")
{
	Automation f;
	const Json volume = f.show();
	f.app.call("automationPoint.add",
		{{"lane", volume},
			{"points", {{{"position", 48000}, {"value", -27.0}}, {{"position", 96000}, {"value", -10.5}}}}});
	f.settle(volume);
	const Json ids = {f.lane(volume).at("points")[0].at("id"), f.lane(volume).at("points")[1].at("id")};
	const std::set<uint64_t> both = {ids[0].get<uint64_t>(), ids[1].get<uint64_t>()};
	const auto selected = [&]
	{
		const auto selection = f.display.selectedPoints();
		const auto found = selection.find(volume.get<uint64_t>());
		return found == selection.end() ? std::set<uint64_t>() : found->second;
	};
	const auto value = [&](size_t i) { return f.lane(volume).at("points")[i].at("value").get<double>(); };
	const auto position = [&](size_t i) { return f.lane(volume).at("points")[i].at("position").get<double>(); };
	f.clickAt(f.x(1.0), f.y(volume, 0.5));
	f.clickAt(f.x(2.0), f.y(volume, 0.75), {"ctrl"});
	REQUIRE(selected() == both);

	// Ctrl-dragging one of the selected points moves both, across only (reference manual p. 877), and keeps them
	// selected.
	f.drag(f.x(2.0), f.y(volume, 0.75), f.x(2.5), f.y(volume, 0.75) + 4, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return position(1) > 2.4 * 48000.0; }));
	CHECK(position(0) == Approx(1.5 * 48000.0).margin(960.0));
	CHECK(value(0) == Approx(-27.0).margin(0.01));
	CHECK(value(1) == Approx(-10.5).margin(0.01));
	CHECK(selected() == both);
	f.settle(volume);

	// A Ctrl-click on a selected point without moving takes it out of the selection.
	f.clickAt(f.x(2.5), f.y(volume, 0.75), {"ctrl"});
	CHECK(selected() == std::set<uint64_t>{ids[0].get<uint64_t>()});
	f.clickAt(f.x(2.5), f.y(volume, 0.75), {"ctrl"});
	REQUIRE(selected() == both);

	// The automation event editor's top left corner tilts the curve there and leaves the right point (reference manual
	// p. 876).
	const auto editor = [&]
	{
		REQUIRE(f.app.waitUntil([&] { return hasClass(elements(f.app, ".automation-editor").at(0), "shown"); }));
		return elements(f.app, ".automation-editor").at(0).at("box");
	};
	Json box = editor();
	double left = value(0);
	double right = value(1);
	f.drag(
		box.at("x").get<int>() + 2, box.at("y").get<int>() + 1, box.at("x").get<int>() + 2, box.at("y").get<int>() + 5);
	REQUIRE(f.app.waitUntil([&] { return value(0) < left - 1.0; }));
	CHECK(value(1) == Approx(right).margin(0.01));
	f.settle(volume);

	// Its top right corner tilts the right side and leaves the left point.
	box = editor();
	left = value(0);
	right = value(1);
	const int boxRight = box.at("x").get<int>() + box.at("width").get<int>() - 2;
	f.drag(boxRight, box.at("y").get<int>() + 1, boxRight, box.at("y").get<int>() + 5);
	REQUIRE(f.app.waitUntil([&] { return value(1) < right - 1.0; }));
	CHECK(value(0) == Approx(left).margin(0.01));
	f.settle(volume);

	// Its bottom border stretches the points' times from the box's left.
	box = editor();
	const int middle = box.at("x").get<int>() + (box.at("width").get<int>() / 2);
	const int bottom = box.at("y").get<int>() + box.at("height").get<int>() - 1;
	f.drag(middle, bottom, middle + (f.x(2.0) - f.x(1.5)), bottom);
	REQUIRE(f.app.waitUntil([&] { return position(1) > 2.9 * 48000.0; }));
	CHECK(position(0) == Approx(1.5 * 48000.0).margin(960.0));
	CHECK(position(1) == Approx(3.0 * 48000.0).margin(960.0));
	CHECK(selected() == both);
}

TEST_CASE("a move of automation points snaps, and Ctrl with another modifier turns snapping off", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	f.app.call("automationPoint.add", {{"lane", volume}, {"points", {{{"position", 96000}, {"value", -6.0}}}}});
	f.settle(volume);
	f.app.call("snap.set", {{"on", true}, {"type", "grid"}, {"grid", "bar"}});
	REQUIRE(f.app.waitUntil([&f] { return f.display.snap().on; }));
	const auto position = [&] { return f.lane(volume).at("points")[0].at("position").get<double>(); };
	const int y = f.y(volume, 54.0 / 66.0);

	// The pressed point lands on a bar, 2 s at 120 BPM (reference manual p. 877).
	f.drag(f.x(2.0), y, f.x(3.3), y);
	REQUIRE(f.app.waitUntil([&] { return position() > 96000.0; }));
	CHECK(position() == 192000.0);
	f.settle(volume);

	// Ctrl and Shift, or Ctrl and Alt, move it where the mouse goes.
	f.drag(f.x(4.0), y, f.x(4.7), y, {"ctrl", "shift"});
	REQUIRE(f.app.waitUntil([&] { return position() > 192000.0; }));
	CHECK(position() == Approx(4.7 * 48000.0).margin(960.0));
	f.settle(volume);
	f.drag(f.x(4.7), y, f.x(5.2), y, {"ctrl", "alt"});
	REQUIRE(f.app.waitUntil([&] { return position() > 4.8 * 48000.0; }));
	CHECK(position() == Approx(5.2 * 48000.0).margin(960.0));
}

TEST_CASE("moved automation points replace those where they land, and clicks select as they do with events", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	Json points = Json::array();
	for (int i = 1; i <= 4; ++i)
		points.push_back({{"position", i * 48000}, {"value", -6.0}});
	f.app.call("automationPoint.add", {{"lane", volume}, {"points", points}});
	f.settle(volume);
	const auto positions = [&]
	{
		std::vector<double> found;
		const Json lane = f.lane(volume);
		for (const Json& point : lane.at("points"))
			found.push_back(point.at("position").get<double>() / 48000.0);
		return found;
	};
	const auto selected = [&]
	{
		const auto selection = f.display.selectedPoints();
		const auto found = selection.find(volume.get<uint64_t>());
		return found == selection.end() ? size_t{0} : found->second.size();
	};
	const int y = f.y(volume, 54.0 / 66.0);
	f.clickAt(f.x(1.0), y);
	f.clickAt(f.x(2.0), y, {"ctrl"});
	REQUIRE(selected() == 2);

	// A click on one point of the selection selects only it (reference manual p. 875).
	f.clickAt(f.x(2.0), y);
	CHECK(f.display.selectedPoints().at(volume.get<uint64_t>()) ==
		std::set<uint64_t>{f.lane(volume).at("points")[1].at("id").get<uint64_t>()});
	f.clickAt(f.x(1.0), y, {"ctrl"});
	REQUIRE(selected() == 2);

	// The selection moved over the third point replaces it, in the preview and in one undo step (pp. 877-878).
	const ui::Target from{"", 0, ui::Point{f.x(2.0), y}};
	const ui::Target to{"", 0, ui::Point{f.x(3.5), y}};
	f.app.ui().press(std::nullopt, from, ui::MouseButton::Left);
	f.app.ui().move(std::nullopt, to);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.curve("automation-curve", volume).size() == 3);
	f.app.ui().release(std::nullopt, to, ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return positions().size() == 3; }));
	CHECK(positions()[0] == Approx(2.5).margin(0.02));
	CHECK(positions()[1] == Approx(3.5).margin(0.02));
	CHECK(positions()[2] == 4.0);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return positions() == std::vector<double>{1.0, 2.0, 3.0, 4.0}; }));
	f.settle(volume);

	// A click on an empty spot adds a point and ends the selection.
	REQUIRE(selected() == 2);
	f.clickAt(f.x(5.0), f.y(volume, 0.25));
	REQUIRE(f.app.waitUntil([&] { return positions().size() == 5; }));
	CHECK(selected() == 0);
	f.settle(volume);

	// A move restricted with Ctrl at the press stays so when Ctrl goes up before the button.
	f.clickAt(f.x(1.0), y);
	const ui::Target down{"", 0, ui::Point{f.x(1.5), y + 10}};
	f.app.ui().press(std::nullopt, {"", 0, ui::Point{f.x(1.0), y}}, ui::MouseButton::Left, {"ctrl"});
	f.app.ui().move(std::nullopt, down, {"ctrl"});
	f.app.ui().release(std::nullopt, down, ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return positions()[0] > 1.4; }));
	CHECK(f.lane(volume).at("points")[0].at("value").get<double>() == Approx(-6.0).margin(0.01));
	f.settle(volume);

	// Selecting a range deselects the points, so that Delete deletes the range.
	f.clickAt(f.x(2.0), y);
	REQUIRE(selected() == 1);
	f.display.setRange(ui::RangeSelection{0, 48000, {f.track}});
	CHECK(selected() == 0);
}

TEST_CASE("a move of one of two automation points at one position that keeps the times keeps the other", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	// A jump at 2 s, from -20 dB to 0 dB, as pastes leave at their edges.
	f.app.call("automationPoint.add",
		{{"lane", volume},
			{"points",
				{{{"position", 48000}, {"value", -20.0}}, {{"position", 96000}, {"value", -20.0}},
					{{"position", 96000}, {"value", 0.0}}}}});
	f.settle(volume);
	const auto values = [&]
	{
		std::vector<double> found;
		const Json lane = f.lane(volume);
		for (const Json& point : lane.at("points"))
			found.push_back(point.at("value").get<double>());
		return found;
	};
	REQUIRE(values().size() == 3);

	// Up and down only with Ctrl: the point at -20 dB goes up and the jump's other point stays, in the preview too.
	const int y = f.y(volume, 40.0 / 66.0);
	const ui::Target down{"", 0, ui::Point{f.x(2.0), y}};
	const ui::Target up{"", 0, ui::Point{f.x(2.0) + 1, y - 8}};
	f.app.ui().press(std::nullopt, down, ui::MouseButton::Left, {"ctrl"});
	f.app.ui().move(std::nullopt, up, {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.curve("automation-curve", volume).size() == 3);
	f.app.ui().release(std::nullopt, up, ui::MouseButton::Left, {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return values().size() == 3 && values()[1] > -19.0; }));
	CHECK(values()[0] == Approx(-20.0).margin(0.01));
	CHECK(values()[2] == Approx(0.0).margin(0.01));
}

TEST_CASE("the zoom and play tools work on automation tracks, Show All Used Automation keeps those that show, and "
		  "selecting a track reveals its automation tracks",
	"[ui]")
{
	Automation f;
	const Json volume = f.show(); // no points
	f.display.setTool(ui::Tool::Zoom);
	const double scale = f.display.view().scale;
	f.clickAt(f.x(1.0), f.y(volume, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.display.view().scale < scale; }));

	// The play tool auditions the automation track's audio track, and scrubs it (reference manual pp. 252-253).
	ui::EngineBinding binding(f.app.engine());
	std::vector<std::string> modes;
	std::vector<uint64_t> auditioned;
	const ui::Subscription subscription = binding.on("audition.changed",
		[&](const engine::Event& event)
		{
			modes.push_back(event.data.at("mode").get<std::string>());
			auditioned.push_back(event.data.at("track").get<uint64_t>());
		});
	const auto audition = [&](const std::vector<std::string>& expected)
	{
		return f.app.waitUntil(
			[&]
			{
				binding.update();
				return modes == expected;
			});
	};
	f.display.setTool(ui::Tool::Play);
	f.clickAt(f.x(1.0), f.y(volume, 0.5));
	REQUIRE(audition({"play", "off"}));
	CHECK(auditioned[0] == f.track);
	f.display.setPlayMode(ui::PlayMode::Scrub);
	f.drag(f.x(1.0), f.y(volume, 0.5), f.x(1.5), f.y(volume, 0.5));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return modes.size() >= 4 && modes.back() == "off";
		}));
	CHECK(modes[2] == "scrub");
	CHECK(auditioned[2] == f.track);
	f.display.setTool(ui::Tool::ObjectSelection);

	// Show All Used Automation leaves the unused automation track open.
	std::vector<uint64_t> tracks(10);
	for (uint64_t& track : tracks)
		track = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const Json used = f.app.call("automationLane.add", {{"track", tracks.back()}, {"target", {{"type", "volume"}}}})
						  .at("lane")
						  .at("id");
	f.app.call("automationPoint.add", {{"lane", used}, {"points", {{{"position", 0}, {"value", -6.0}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("automation").size() == 2; }));
	f.app.keys().run("track.showUsedAutomation", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 2; }));
	CHECK(f.display.automationShown(f.track));

	// Selecting the last track with the keys scrolls its automation track into view too.
	f.app.appUi().trackList()->select({f.track});
	for (size_t i = 0; i < tracks.size(); ++i)
		f.app.keys().run("track.selectNext", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.appUi().trackList()->selection() == std::vector<uint64_t>{tracks.back()});
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json lanes = elements(f.app, "event-lanes.events").at(0).at("box");
	const Json shown = f.box(used);
	CHECK(shown.at("y").get<int>() + shown.at("height").get<int>() <=
		lanes.at("y").get<int>() + lanes.at("height").get<int>());
}

TEST_CASE("a MIDI track's parameter selector offers the parameters of the instrument it plays, also a new one", "[ui]")
{
	Automation f;
	const Json synth = f.app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json midi = f.app.call("track.add", {{"type", "midi"}});
	const uint64_t track = midi.at("track").at("id").get<uint64_t>();
	f.app.call("channel.set", {{"channel", midi.at("channel").at("id")}, {"output", synth.at("channel").at("id")}});
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(track) + " .automation-toggle").size() == 1; }));
	f.click(row(track) + " .automation-toggle");
	const auto offers = [&f, track](const std::string& group)
	{
		const Json* targets = f.display.automationTargets(track);
		return targets != nullptr &&
			std::any_of(
				targets->begin(), targets->end(), [&group](const Json& target) { return target.at("group") == group; });
	};
	REQUIRE(f.app.waitUntil([&] { return offers(engine::processors::findBuiltin("testSynth")->name); }));
	// Another instrument on the instrument track changes only that track's channel.
	f.app.call("channel.set", {{"channel", synth.at("channel").at("id")}, {"instrument", "drumMachine"}});
	CHECK(f.app.waitUntil([&] { return offers(engine::processors::findBuiltin("drumMachine")->name); }));
}

TEST_CASE("Show Only Automation Tracks of a plugin shows its lanes and hides the track's others", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	const Json project = f.app.call("project.get");
	uint64_t channel = 0;
	for (const Json& track : project.at("tracks"))
		if (track.at("id").get<uint64_t>() == f.track)
			channel = track.at("channel").get<uint64_t>();
	REQUIRE(channel != 0);
	const Json slot =
		f.app.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	const auto addPluginLane = [&](uint32_t parameter)
	{
		return f.app
			.call("automationLane.add",
				{{"track", f.track}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}}}})
			.at("lane")
			.at("id");
	};
	const Json gain = addPluginLane(0);
	const Json pan = addPluginLane(1);
	for (const Json& lane : {volume, gain, pan})
		f.app.call("automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("automation").size() == 3; }));
	f.app.keys().run("track.showUsedAutomation", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 3; }));
	// The selector names the plugin once the track's targets include its parameters.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json* targets = f.display.automationTargets(f.track);
			return targets != nullptr &&
				std::any_of(targets->begin(), targets->end(),
					[](const Json& target) { return target.at("target").at("type") == "plugin"; });
		}));

	// The parameter selector of a plugin's automation track offers Show Only Automation Tracks of the plugin (reference
	// manual p. 880).
	const std::vector<uint64_t> shown = f.display.laneAutomation();
	const auto at = std::find(shown.begin(), shown.end(), gain.get<uint64_t>());
	REQUIRE(at != shown.end());
	const auto index = static_cast<int>(at - shown.begin()) - 1; // lane 0 is the track's own
	f.app.ui().click(std::nullopt, {".automation-parameter", index, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click("#automation-parameter-menu menuitem[automation-function=\"onlyPlugin\"]");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 2; }));
	std::vector<uint64_t> only = f.display.laneAutomation();
	std::sort(only.begin(), only.end());
	std::vector<uint64_t> expected = {0, gain.get<uint64_t>(), pan.get<uint64_t>()};
	std::sort(expected.begin(), expected.end());
	CHECK(only == expected);
}

TEST_CASE("Show Only Automation Tracks of a plugin works when the plugin's name is clicked", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	const Json project = f.app.call("project.get");
	uint64_t channel = 0;
	for (const Json& track : project.at("tracks"))
		if (track.at("id").get<uint64_t>() == f.track)
			channel = track.at("channel").get<uint64_t>();
	REQUIRE(channel != 0);
	const Json slot =
		f.app.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	const Json gain = f.app
						  .call("automationLane.add",
							  {{"track", f.track}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}}})
						  .at("lane")
						  .at("id");
	for (const Json& lane : {volume, gain})
		f.app.call("automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("automation").size() == 2; }));
	f.app.keys().run("track.showUsedAutomation", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 2; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json* targets = f.display.automationTargets(f.track);
			return targets != nullptr &&
				std::any_of(targets->begin(), targets->end(),
					[](const Json& target) { return target.at("target").at("type") == "plugin"; });
		}));
	const std::vector<uint64_t> shown = f.display.laneAutomation();
	const auto at = std::find(shown.begin(), shown.end(), gain.get<uint64_t>());
	REQUIRE(at != shown.end());
	const auto index = static_cast<int>(at - shown.begin()) - 1;
	f.app.ui().click(std::nullopt, {".automation-parameter", index, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	// The plugin's name is in its own span, as localizedRml writes it, so the click lands on the span.
	const std::string name = "#automation-parameter-menu menuitem[automation-function=\"onlyPlugin\"] span";
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, name).size() == 1; }));
	f.click(name);
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 1; }));
	const std::vector<uint64_t> only = f.display.laneAutomation();
	CHECK(only.size() == 2);
	CHECK(std::find(only.begin(), only.end(), gain.get<uint64_t>()) != only.end());
	CHECK(std::find(only.begin(), only.end(), uint64_t{0}) != only.end());
}

TEST_CASE("automation tracks are selected, and the track list copies their automation to other tracks", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	f.app.call("automationPoint.add",
		{{"lane", volume}, {"points", {{{"position", 0}, {"value", -6.0}}, {{"position", 48000}, {"value", 0.0}}}}});
	const uint64_t other = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	f.app.call("track.set", {{"track", other}, {"timeBase", "linear"}});
	const Json otherVolume =
		f.app.call("automationLane.add", {{"track", other}, {"target", {{"type", "volume"}}}}).at("lane").at("id");
	f.app.call("automationPoint.add",
		{{"lane", otherVolume}, {"points", {{{"position", 0}, {"value", -20.0}, {"shape", "step"}}}}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json& lanes = f.display.project().at("automation");
			return lanes.size() == 2 && !lanes[1].at("points").empty();
		}));
	f.app.keys().run("track.showUsedAutomation", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 2; }));
	f.app.call("transport.set", {{"left", 0}, {"right", 48000}});

	// A click beside an automation track's buttons selects it, Ctrl adds another, a click on a track deselects them.
	const auto clickRow = [&](const std::string& selector, const std::vector<std::string>& modifiers = {})
	{
		const Json box = elements(f.app, selector).at(0).at("box");
		f.clickAt(box.at("x").get<int>() + 10, box.at("y").get<int>() + (box.at("height").get<int>() / 2), modifiers);
	};
	const std::string first = row(f.track) + " .automation-row";
	const std::string second = row(other) + " .automation-row";
	// The commands for selected parameters wait for selected automation tracks, the paste commands for copied
	// automation.
	const auto canRun = [&f](const char* command) { return f.app.keys().canRun(command, f.app.main(), nullptr); };
	f.app.appUi().trackList()->select({f.track});
	CHECK(!canRun("track.copyAutomationSelectedParameters"));
	CHECK(canRun("track.copyAutomationSelected"));
	CHECK(!canRun("track.pasteAutomationAll"));
	CHECK(!canRun("track.pasteAutomationSelected"));
	clickRow(first);
	CHECK(hasClass(elements(f.app, first).at(0), "selected"));
	CHECK(canRun("track.copyAutomationSelectedParameters"));
	CHECK(!canRun("track.pasteAutomationSelectedParameters"));
	CHECK(f.app.appUi().trackList()->selectedLanes() == std::vector<uint64_t>{volume.get<uint64_t>()});
	clickRow(second, {"ctrl"});
	CHECK(f.app.appUi().trackList()->selectedLanes().size() == 2);
	clickRow(row(f.track) + " .track-name");
	CHECK(f.app.appUi().trackList()->selectedLanes().empty());
	CHECK(!hasClass(elements(f.app, first).at(0), "selected"));

	// Copy Automation of Selected Parameters, then Paste onto the other track's selected automation track, between
	// the locators (reference manual pp. 878-879).
	clickRow(first);
	f.app.keys().run("track.copyAutomationSelectedParameters", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return canRun("track.pasteAutomationSelectedParameters"); }));
	CHECK(canRun("track.pasteAutomationAll"));
	clickRow(second);
	f.app.call("transport.set", {{"left", 96000}, {"right", 144000}});
	f.app.keys().run("track.pasteAutomationSelectedParameters", Json::object(), f.app.main(), nullptr);
	const auto positions = [&]()
	{
		std::vector<int64_t> found;
		const Json lanes = f.app.call("automationLane.list", {{"track", other}}).at("lanes");
		for (const Json& point : lanes.at(0).at("points"))
			found.push_back(point.at("position").get<int64_t>());
		return found;
	};
	REQUIRE(f.app.waitUntil([&] { return positions().size() == 5; }));
	CHECK(positions() == std::vector<int64_t>{0, 96000, 96000, 144000, 144000});

	// Copy and Paste Automation of Selected Tracks.
	f.app.appUi().trackList()->select({f.track});
	f.app.call("transport.set", {{"left", 0}, {"right", 48000}});
	f.app.keys().run("track.copyAutomationSelected", Json::object(), f.app.main(), nullptr);
	f.app.appUi().trackList()->select({other});
	f.app.call("transport.set", {{"left", 192000}, {"right", 240000}});
	f.app.keys().run("track.pasteAutomationSelected", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return positions().size() == 9; }));
	CHECK(positions().at(5) == 192000);

	// A new project has nothing copied, no selected automation tracks or points and no open automation tracks, whose
	// ids its tracks, lanes and points get again.
	clickRow(second);
	const Json point = f.lane(volume).at("points").at(0).at("id");
	f.display.selectPoints({{volume.get<uint64_t>(), {point.get<uint64_t>()}}});
	REQUIRE(!f.display.selectedPoints().empty());
	REQUIRE(f.display.automationShown(f.track));
	f.app.call("project.new");
	REQUIRE(f.app.waitUntil([&] { return !canRun("track.pasteAutomationAll"); }));
	CHECK(f.app.appUi().trackList()->selectedLanes().empty());
	CHECK(f.display.selectedPoints().empty());
	CHECK(!f.display.automationShown(f.track));
	CHECK(!f.display.automationShown(other));
	CHECK(f.display.automationTargets(f.track) == nullptr);
}

TEST_CASE("pasting onto an unadded automation track adds its lane in the paste's undo step", "[ui]")
{
	// The workflow of the reference manual, pp. 878-879: open the target track's automation, select it, paste (#1918).
	Automation f;
	const Json volume = f.show();
	f.app.call("automationPoint.add",
		{{"lane", volume}, {"points", {{{"position", 0}, {"value", -6.0}}, {{"position", 48000}, {"value", 0.0}}}}});
	f.app.call("transport.set", {{"left", 0}, {"right", 48000}});
	REQUIRE(f.app.call("automation.copy", {{"lanes", {volume}}}).at("lanes") == 1);
	const uint64_t other = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	f.app.call("track.set", {{"track", other}, {"timeBase", "linear"}});
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(other) + " .automation-toggle").size() == 1; }));
	f.click(row(other) + " .automation-toggle");
	const std::string automationRow = row(other) + " .automation-row";
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, automationRow).size() == 1; }));
	const auto unadded = [&]
	{
		const std::vector<uint64_t>& lanes = f.display.laneAutomation();
		return lanes.size() == 4 && f.display.unaddedLane(lanes[3]) != nullptr &&
			f.app.call("automationLane.list", {{"track", other}}).at("lanes").empty();
	};
	REQUIRE(f.app.waitUntil(unadded));

	// Selecting the unadded automation track enables the paste, not the copy: it has no automation.
	const Json box = elements(f.app, automationRow).at(0).at("box");
	f.clickAt(box.at("x").get<int>() + 10, box.at("y").get<int>() + (box.at("height").get<int>() / 2));
	const auto canRun = [&f](const char* command) { return f.app.keys().canRun(command, f.app.main(), nullptr); };
	REQUIRE(f.app.waitUntil([&] { return canRun("track.pasteAutomationSelectedParameters"); }));
	CHECK(!canRun("track.copyAutomationSelectedParameters"));

	const Json history = f.app.call("history.get");
	f.app.call("transport.set", {{"left", 96000}, {"right", 144000}});
	f.app.keys().run("track.pasteAutomationSelectedParameters", Json::object(), f.app.main(), nullptr);
	const auto pasted = [&]
	{
		const Json lanes = f.app.call("automationLane.list", {{"track", other}}).at("lanes");
		return lanes.size() == 1 && lanes[0].at("target").at("type") == "volume" && !lanes[0].at("points").empty();
	};
	REQUIRE(f.app.waitUntil(pasted));
	// The copy's points land between the locators, as onto a lane that was there (the curve before keeps its value).
	std::set<int64_t> positions;
	const Json added = f.app.call("automationLane.list", {{"track", other}}).at("lanes").at(0);
	for (const Json& point : added.at("points"))
		positions.insert(point.at("position").get<int64_t>());
	CHECK(positions.count(96000) == 1);
	CHECK(positions.count(144000) == 1);
	CHECK(*positions.rbegin() == 144000);
	// One undo step, after which the lane shows in the automation track.
	const Json steps = f.app.call("history.get").at("steps");
	REQUIRE(steps.size() == history.at("steps").size() + 1);
	CHECK(steps.back().at("action") == "Paste Automation");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const std::vector<uint64_t>& lanes = f.display.laneAutomation();
			return lanes.size() == 4 && f.display.unaddedLane(lanes[3]) == nullptr;
		}));

	// Undo leaves the automation track shown and unadded.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil(unadded));
	CHECK(f.display.automationShown(other));
	CHECK(f.app.call("history.get").at("position") == history.at("position"));
}

TEST_CASE(
	"a paste that pastes nothing onto an unadded automation track leaves it unadded, without an undo step", "[ui]")
{
	// automation.paste adds the lane of an unadded automation track only where it pastes (#2018).
	Automation f;
	const Json volume = f.show();
	const Json pan =
		f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "pan"}}}}).at("lane").at("id");
	for (const Json& lane : {volume, pan})
		f.app.call("automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}}}}});
	f.app.call("transport.set", {{"left", 0}, {"right", 48000}});
	const uint64_t other = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	f.app.call("track.set", {{"track", other}, {"timeBase", "linear"}});
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(other) + " .automation-toggle").size() == 1; }));
	f.click(row(other) + " .automation-toggle"); // its volume, unadded
	const std::string automationRow = row(other) + " .automation-row";
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, automationRow).size() == 1; }));
	const auto unadded = [&]
	{
		const std::vector<uint64_t>& lanes = f.display.laneAutomation();
		return !lanes.empty() && f.display.unaddedLane(lanes.back()) != nullptr &&
			f.app.call("automationLane.list", {{"track", other}}).at("lanes").empty();
	};
	REQUIRE(f.app.waitUntil(unadded));
	const Json box = elements(f.app, automationRow).at(0).at("box");
	f.clickAt(box.at("x").get<int>() + 10, box.at("y").get<int>() + (box.at("height").get<int>() / 2));
	const auto canRun = [&f](const char* command) { return f.app.keys().canRun(command, f.app.main(), nullptr); };
	const ui::EngineBinding& binding = f.app.appUi().binding();
	const auto paste = [&]
	{
		REQUIRE(f.app.waitUntil([&] { return canRun("track.pasteAutomationSelectedParameters"); }));
		const Json history = f.app.call("history.get");
		const Json project = f.app.call("project.get");
		f.app.keys().run("track.pasteAutomationSelectedParameters", Json::object(), f.app.main(), nullptr);
		REQUIRE(f.app.waitUntil([&] { return binding.waiting("automation.paste") == 0; }));
		f.app.shell().step(std::chrono::milliseconds(0));
		CHECK(f.app.call("history.get") == history);
		CHECK(f.app.call("project.get") == project);
		CHECK(unadded());
		CHECK(f.display.automationShown(other));
	};

	// The copy has no lane of the parameter: a pan lane onto the volume automation track.
	REQUIRE(f.app.call("automation.copy", {{"lanes", {pan}}}).at("lanes") == 1);
	paste();
	// The paste fails, here for an empty locator range.
	REQUIRE(f.app.call("automation.copy", {{"lanes", {volume}}}).at("lanes") == 1);
	f.app.call("transport.set", {{"left", 96000}, {"right", 96000}});
	paste();
}

TEST_CASE("two pastes that add lanes with the same automation track selected are two undo steps", "[ui]")
{
	// Each paste is one automation.paste, so one undo step of its own, also with a project lane selected that repeats
	// (#1918, #2018).
	Automation f;
	const Json volume = f.show();
	f.app.call("automationPoint.add",
		{{"lane", volume}, {"points", {{{"position", 0}, {"value", -6.0}}, {{"position", 48000}, {"value", 0.0}}}}});
	f.app.call("transport.set", {{"left", 0}, {"right", 48000}});
	REQUIRE(f.app.call("automation.copy", {{"lanes", {volume}}}).at("lanes") == 1);
	const auto openUnadded = [&]
	{
		const uint64_t track = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
		f.app.call("track.set", {{"track", track}, {"timeBase", "linear"}});
		REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(track) + " .automation-toggle").size() == 1; }));
		f.click(row(track) + " .automation-toggle");
		REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(track) + " .automation-row").size() == 1; }));
		return track;
	};
	const uint64_t second = openUnadded();
	const uint64_t third = openUnadded();
	const auto clickLane = [&](uint64_t track, const std::vector<std::string>& modifiers)
	{
		const Json box = elements(f.app, row(track) + " .automation-row").at(0).at("box");
		f.clickAt(box.at("x").get<int>() + 10, box.at("y").get<int>() + (box.at("height").get<int>() / 2), modifiers);
	};
	const auto lanes = [&](uint64_t track)
	{ return f.app.call("automationLane.list", {{"track", track}}).at("lanes").size(); };
	const auto paste = [&](uint64_t track)
	{
		f.app.keys().run("track.pasteAutomationSelectedParameters", Json::object(), f.app.main(), nullptr);
		REQUIRE(f.app.waitUntil([&] { return lanes(track) == 1; }));
		// The automation track shows the added lane.
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const std::vector<uint64_t> selected = f.app.appUi().trackList()->selectedLanes(true);
				return std::none_of(selected.begin(), selected.end(),
					[&](uint64_t lane)
					{
						const Json* unadded = f.display.unaddedLane(lane);
						return unadded != nullptr && unadded->at("track") == track;
					});
			}));
	};
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.app.call("transport.set", {{"left", 96000}, {"right", 144000}});
	clickLane(f.track, {});
	clickLane(second, {"ctrl"});
	paste(second);
	// The volume automation track stays selected, the next paste adds the third track's lane.
	clickLane(third, {"ctrl"});
	paste(third);
	CHECK(f.app.call("history.get").at("steps").size() == steps + 2);
	// One Undo takes back the second paste alone.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return lanes(third) == 0; }));
	CHECK(lanes(second) == 1);
}

TEST_CASE("a track's lanes come between its own lane and its automation tracks, under its row", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	const Json media =
		f.app.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const Json clip = f.app.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const Json event =
		f.app.call("audioEvent.add", {{"track", f.track}, {"clip", clip.at("id")}, {"position", 0}}).at("event");
	f.app.call("event.set", {{"events", {event.at("id")}}, {"lane", 1}});
	// Show Lanes from the track list's context menu command: lanes 0 and 1, then the automation track.
	f.app.appUi().trackList()->select({f.track});
	f.app.keys().run("track.toggleLanesSelected", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.display.laneTakes() == std::vector<int>{-1, 0, 1, -1}; }));
	CHECK(f.display.laneAutomation()[3] == volume.get<uint64_t>());
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json trackRow = elements(f.app, row(f.track)).at(0).at("box");
	CHECK(trackRow.at("height").get<int>() == static_cast<int>(4 * ui::g_trackHeight));
	// The lanes' headers are rows without an automation lane.
	CHECK(elements(f.app, ".automation-row[lane]").size() == 1);
	CHECK(elements(f.app, ".automation-row[lane]").at(0).at("box").at("y") == f.box(volume).at("y"));
	// The command again hides them.
	f.app.keys().run("track.toggleLanesSelected", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.display.laneTakes() == std::vector<int>{-1, -1}; }));
}

TEST_CASE(
	"automation points and markers or time signature events deselect each other, and Delete deletes the last", "[ui]")
{
	// The project window selects events, automation points, markers or time signature events (#2011).
	Automation f;
	const Json volume = f.show();
	f.app.call("track.add", {{"type", "signature"}});
	for (const int bar : {2, 3})
		f.app.call("signature.add", {{"bar", bar}, {"numerator", 3}, {"denominator", 4}});
	const uint64_t marker = f.app.call("marker.add", {{"position", "cursor"}}).at("marker").at("id").get<uint64_t>();
	ui::MarkerLines& markers = *f.app.appUi().markerLines();
	ui::SignatureRow& signatures = f.app.appUi().signatureLane()->row();
	REQUIRE(f.app.waitUntil([&] { return !markers.loading() && elements(f.app, ".signature-event").size() == 3; }));
	// Clicks on a time signature event, on another one each time, as two soon after each other open it.
	const auto selectSignature = [&](int event)
	{
		f.app.ui().click(std::nullopt, {".signature-event", event, std::nullopt}, ui::MouseButton::Left, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(signatures.selection().size() == 1);
	};
	const auto selectPoint = [&]
	{
		f.app.call("automationPoint.add", {{"lane", volume}, {"points", {{{"position", 48000}, {"value", -27.0}}}}});
		f.settle(volume);
		f.clickAt(f.x(1.0), f.y(volume, 0.5));
		REQUIRE(f.display.selectedPoints().size() == 1);
	};
	const auto points = [&] { return f.lane(volume).at("points").size(); };

	// A marker, then points: Delete removes the points, which were selected last.
	markers.pick({marker});
	selectPoint();
	CHECK(f.app.waitUntil([&] { return markers.selection().empty(); }));
	f.app.keys().run("edit.delete", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return points() == 0; }));
	CHECK(f.app.call("project.get").at("markers").size() == 1);
	// A time signature event, then points: the same.
	selectSignature(1);
	selectPoint();
	CHECK(f.app.waitUntil([&] { return signatures.selection().empty(); }));
	f.app.keys().run("edit.delete", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return points() == 0; }));
	CHECK(f.app.call("project.get").at("signatures").size() == 3);

	// Points, then a marker or a time signature event: the points go.
	selectPoint();
	markers.pick({marker});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.display.selectedPoints().empty());
	CHECK(markers.selection() == std::vector<uint64_t>{marker});
	f.settle(volume);
	f.clickAt(f.x(1.0), f.y(volume, 0.5));
	REQUIRE(f.display.selectedPoints().size() == 1);
	selectSignature(2);
	CHECK(f.display.selectedPoints().empty());
	f.app.keys().run("edit.delete", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("signatures").size() == 2; }));
	CHECK(points() == 1);

	// Points, then a marker in the markers window, whose Sync Selection selects it in the project window: it stays
	// selected there and the points go.
	f.clickAt(f.x(1.0), f.y(volume, 0.5));
	REQUIRE(f.display.selectedPoints().size() == 1);
	f.app.ui().key(std::nullopt, "Mod+M");
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.appUi().markers() != nullptr && f.app.appUi().markers()->markers().size() == 1; }));
	f.app.ui().click(
		f.app.appUi().markersWindow(), {"#marker-rows .type", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return markers.selection() == std::vector<uint64_t>{marker}; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.display.selectedPoints().empty());
	CHECK(markers.selection() == std::vector<uint64_t>{marker});
}

// #122: Freeze Trim in the parameter selector freezes that parameter's trim curve (reference manual p. 889).
TEST_CASE("Freeze Trim in the parameter selector freezes the parameter's trim curve in one undo step", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	f.app.call(
		"automationPoint.add", {{"lane", volume}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
	f.app.call(
		"automationLane.set", {{"lane", volume}, {"trim", {{{"position", 0}, {"value", -3.0}, {"shape", "step"}}}}});
	f.settle(volume);
	const uint64_t other = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const uint64_t otherLane = f.app.call("automationLane.add", {{"track", other}, {"target", {{"type", "volume"}}}})
								   .at("lane")
								   .at("id")
								   .get<uint64_t>();
	f.app.call("automationPoint.add",
		{{"lane", otherLane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
	f.app.call(
		"automationLane.set", {{"lane", otherLane}, {"trim", {{{"position", 0}, {"value", -3.0}, {"shape", "step"}}}}});

	// The parameter's menu has Freeze Trim while its lane keeps a trim curve.
	const std::string item = "#automation-parameter-menu menuitem[automation-function=\"freezeTrim\"]";
	const auto openMenu = [&f]
	{
		f.click(".automation-row .automation-parameter");
		REQUIRE(f.app.waitUntil([&] { return hasClass(elements(f.app, "#automation-parameter-menu").at(0), "open"); }));
	};
	openMenu();
	REQUIRE(elements(f.app, item).size() == 1);
	CHECK(elements(f.app, item).at(0).value("text", "") == "Freeze Trim");
	CHECK(!elements(f.app, item).at(0).at("attributes").contains("disabled"));

	// Freezing renders the trim into the lane's curve, in one undo step, and leaves another lane's trim alone.
	f.click(item);
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("trim").empty(); }));
	// Freezing makes a jump at the trim curve's first point, so the trimmed value is its last point there.
	CHECK(f.lane(volume).at("points").back().at("value") == -9.0);
	const Json otherLanes = f.app.call("automationLane.list", {{"track", other}}).at("lanes");
	REQUIRE(otherLanes.size() == 1);
	CHECK(otherLanes.at(0).at("trim").size() == 1);
	f.app.call("history.undo");
	REQUIRE(!f.lane(volume).at("trim").empty());
	CHECK(f.lane(volume).at("points").back().at("value") == -6.0);

	// Without a trim curve the item is disabled and a click changes nothing.
	f.app.call("automation.freezeTrim", {{"lane", volume}});
	f.settle(volume);
	openMenu();
	CHECK(elements(f.app, item).at(0).at("attributes").contains("disabled"));
	const Json history = f.app.call("history.get");
	f.click(item);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.call("history.get") == history);
}

TEST_CASE("Freeze Trim in the parameter selector is disabled on an unadded lane", "[ui]")
{
	Automation f;
	const Json fresh = f.showVolume();
	f.click(".automation-row .automation-parameter");
	REQUIRE(f.app.waitUntil([&] { return hasClass(elements(f.app, "#automation-parameter-menu").at(0), "open"); }));
	const std::string item = "#automation-parameter-menu menuitem[automation-function=\"freezeTrim\"]";
	REQUIRE(elements(f.app, item).size() == 1);
	CHECK(elements(f.app, item).at(0).at("attributes").contains("disabled"));
	const Json history = f.app.call("history.get");
	f.click(item);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.call("history.get") == history);
	CHECK(f.lanes().empty());
	CHECK(f.display.unaddedLane(fresh.get<uint64_t>()) != nullptr);
}

// #122: a volume lane with a trim curve kept apart shows its curve lighter and the curve it plays, with the trim added,
// darker over it (reference manual p. 888).
TEST_CASE("an automation track shows the trimmed curve over its curve while the lane keeps a trim curve", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	f.app.call("automationPoint.add",
		{{"lane", volume},
			{"points",
				{{{"position", 0}, {"value", -6.0}, {"shape", "step"}},
					{{"position", 96000}, {"value", -18.0}, {"shape", "step"}}}}});
	f.settle(volume);
	const std::string lane = ".automation-lane[lane=\"" + volume.dump() + "\"]";
	CHECK(f.curve("trimmed-curve", volume).empty());
	CHECK(!hasClass(elements(f.app, lane).at(0), "trimmed"));

	f.app.call("automationLane.set",
		{{"lane", volume}, {"trim", Json::array({{{"position", 48000}, {"value", 3.0}, {"shape", "step"}}})}});
	f.settle(volume);
	CHECK(hasClass(elements(f.app, lane).at(0), "trimmed"));
	const std::vector<ui::CurvePoint> original = f.curve("automation-curve", volume);
	const std::vector<ui::CurvePoint> trimmed = f.curve("trimmed-curve", volume);
	REQUIRE(original.size() == 2);
	REQUIRE(trimmed.size() == 3);
	CHECK(trimmed[0].position == Approx(0.0));
	CHECK(trimmed[0].value == Approx(original[0].value)); // no trim before its first point
	CHECK(trimmed[1].position == Approx(1.0));
	CHECK(trimmed[1].value > original[0].value); // 3 dB up
	CHECK(trimmed[2].position == Approx(2.0));
	CHECK(trimmed[2].value > original[1].value);
	CHECK(trimmed[2].value < trimmed[1].value);
	CHECK(original[0].shape == engine::AutomationShape::Step);
	CHECK(trimmed[1].shape == engine::AutomationShape::Step);

	// Frozen, the lane has its curve alone again.
	f.app.call("automation.freezeTrim", {{"lane", volume}});
	f.settle(volume);
	CHECK(f.curve("trimmed-curve", volume).empty());
	CHECK(!hasClass(elements(f.app, lane).at(0), "trimmed"));
	CHECK(f.curve("automation-curve", volume).size() == 3);
}

// With Trim on, a volume automation track has the trim curve in its middle, 0 dB, on the scale of the curve below it,
// and its tools edit that (reference manual p. 888, #2485).
TEST_CASE("with Trim on, an automation track shows the trim curve in its middle and its tools edit it", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	f.app.call("automationPoint.add",
		{{"lane", volume},
			{"points",
				{{{"position", 0}, {"value", -12.0}, {"shape", "step"}},
					{{"position", 192000}, {"value", -18.0}, {"shape", "step"}}}}});
	f.settle(volume);
	const std::string element = ".automation-lane[lane=\"" + volume.dump() + "\"]";
	const auto trimming = [&] { return hasClass(elements(f.app, element).at(0), "trimming"); };
	const auto trim = [&] { return f.lane(volume).at("trim"); };
	CHECK_FALSE(trimming());
	CHECK_FALSE(f.curveElement("trim-curve", volume).levelBefore());

	f.app.call("automation.set", {{"trim", true}});
	REQUIRE(f.app.waitUntil(trimming));
	// No trim yet: a level line in the middle, over the curve as it plays.
	CHECK(f.curveElement("trim-curve", volume).levelBefore() == std::optional<double>(0.5));
	CHECK(f.curve("trim-curve", volume).empty());
	CHECK(f.curve("automation-curve", volume).size() == 2);
	CHECK(f.curve("trimmed-curve", volume).size() == 2);
	const Json own = f.lane(volume).at("points");
	const auto clear = [&]
	{
		f.app.call("automationLane.set", {{"lane", volume}, {"trim", Json::array()}});
		f.settle(volume);
	};

	// A click adds a point, a drag moves it, Delete removes it.
	{
		f.clickAt(f.x(1.0), f.y(volume, 0.7)); // 0.2 of 66 dB
		REQUIRE(f.app.waitUntil([&] { return trim().size() == 1; }));
		CHECK(trim()[0].at("position").get<double>() == Approx(48000.0).margin(960.0));
		CHECK(trim()[0].at("value").get<double>() == Approx(13.2).margin(1.7));
		CHECK(f.lane(volume).at("read") == true); // a tool turns reading on (p. 873)
		f.settle(volume);
		const std::vector<ui::CurvePoint> shown = f.curve("trim-curve", volume);
		REQUIRE(shown.size() == 1);
		CHECK(shown[0].value == Approx(0.7).margin(0.03));

		// The curve it plays follows a drag of the point, 0.3 of 66 dB down.
		const auto from = trim()[0].at("value").get<double>();
		const ui::Target press{"", 0, ui::Point{f.x(1.0), f.y(volume, 0.7)}};
		const ui::Target to{"", 0, ui::Point{f.x(1.0), f.y(volume, 0.4)}};
		f.app.ui().press(std::nullopt, press, ui::MouseButton::Left);
		f.app.ui().move(std::nullopt, to);
		f.app.shell().step(std::chrono::milliseconds(0));
		const std::vector<ui::CurvePoint> dragged = f.curve("trimmed-curve", volume);
		REQUIRE(dragged.size() == 3);
		CHECK(dragged[1].value < dragged[0].value);
		CHECK(trim()[0].at("value") == from); // set on the release
		f.app.ui().release(std::nullopt, to, ui::MouseButton::Left);
		REQUIRE(f.app.waitUntil([&] { return trim()[0].at("value").get<double>() < 0.0; }));
		CHECK(trim()[0].at("value").get<double>() == Approx(from - 19.8).margin(1.7));
		f.settle(volume);

		CHECK(f.display.selectedPoints().at(volume.get<uint64_t>()).size() == 1);
		f.app.keys().run("edit.delete", Json::object(), f.app.main(), nullptr);
		REQUIRE(f.app.waitUntil([&] { return trim().empty(); }));
	}

	clear();
	// A point past the track's edge keeps its value when it moves in time only.
	{
		f.app.call("automationPoint.add",
			{{"lane", volume}, {"points", {{{"position", 48000}, {"value", -100.0}}}}, {"trim", true}});
		f.settle(volume);
		const int bottom = f.y(volume, 0.0) - 2;
		f.drag(f.x(1.0), bottom, f.x(2.0), bottom);
		REQUIRE(f.app.waitUntil([&] { return trim()[0].at("position").get<int64_t>() > 90000; }));
		CHECK(trim()[0].at("value").get<double>() == Approx(-100.0));
	}

	clear();
	// The line, erase and draw tools.
	{
		f.display.setTool(ui::Tool::Line);
		f.display.setLineMode(ui::LineMode::Line);
		f.drag(f.x(1.0), f.y(volume, 0.5), f.x(3.0), f.y(volume, 0.7));
		REQUIRE(f.app.waitUntil([&] { return trim().size() == 2; }));
		CHECK(trim()[0].at("value").get<double>() == Approx(0.0).margin(1.7));
		CHECK(trim()[1].at("value").get<double>() == Approx(13.2).margin(1.7));
		f.settle(volume);

		// The Bézier handle bends the trim curve's segment ("Trim also works with bézier automation curves").
		f.display.setTool(ui::Tool::ObjectSelection);
		const auto handle = [&] { return f.curveElement("trim-curve", volume).bendHandle(); };
		f.hover(f.x(2.0), f.y(volume, 0.6));
		REQUIRE(f.app.waitUntil([&] { return handle() == std::optional<size_t>(0); }));
		f.drag(f.x(2.0), f.y(volume, 0.6), f.x(2.0), f.y(volume, 0.7));
		REQUIRE(f.app.waitUntil([&] { return trim()[0].at("shape") == "curve"; }));
		f.settle(volume);

		f.display.setTool(ui::Tool::Erase);
		f.clickAt(f.x(3.0), f.y(volume, 0.7));
		REQUIRE(f.app.waitUntil([&] { return trim().size() == 1; }));
		f.settle(volume);
		f.display.setTool(ui::Tool::Draw);
		f.clickAt(f.x(2.0), f.y(volume, 0.3));
		REQUIRE(f.app.waitUntil([&] { return trim().size() == 2; }));
		CHECK(trim()[1].at("value").get<double>() == Approx(-13.2).margin(1.7));
		f.display.setTool(ui::Tool::ObjectSelection);
	}

	clear();
	// A drag of the curve itself moves all of it up or down, from the project start.
	{
		const auto position = [&] { return f.app.call("history.get").at("position").get<int64_t>(); };
		int64_t before = position();
		// Sideways along the line it changes nothing, and the point previewed at the start goes again.
		f.drag(f.x(1.0), f.y(volume, 0.5), f.x(2.0), f.y(volume, 0.5));
		CHECK(f.curve("trim-curve", volume).empty());
		CHECK(position() == before);
		CHECK(trim().empty());

		f.drag(f.x(2.0), f.y(volume, 0.5), f.x(2.5), f.y(volume, 0.6));
		REQUIRE(f.app.waitUntil([&] { return trim().size() == 1; }));
		CHECK(position() == before + 1);
		CHECK(trim()[0].at("position") == 0);
		CHECK(trim()[0].at("value").get<double>() == Approx(6.6).margin(1.7));
		f.settle(volume);

		// A second one moves the points there are, and adds none.
		const auto first = trim()[0].at("value").get<double>();
		f.clickAt(f.x(3.0), f.y(volume, 0.8));
		REQUIRE(f.app.waitUntil([&] { return trim().size() == 2; }));
		f.settle(volume);
		const auto second = trim()[1].at("value").get<double>();
		before = position();
		f.drag(f.x(1.0), f.y(volume, 0.5 + (first / 66.0)), f.x(1.0), f.y(volume, 0.3 + (first / 66.0)));
		REQUIRE(f.app.waitUntil([&] { return trim()[0].at("value").get<double>() < 0.0; }));
		CHECK(position() == before + 1);
		REQUIRE(trim().size() == 2);
		CHECK(trim()[0].at("value").get<double>() == Approx(first - 13.2).margin(1.7));
		CHECK(second - trim()[1].at("value").get<double>() ==
			Approx(first - trim()[0].at("value").get<double>()).margin(1e-6));
	}

	// A pan lane's tools edit its points.
	{
		const Json pan =
			f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "pan"}}}}).at("lane").at("id");
		REQUIRE(f.app.waitUntil([&] { return f.display.project().at("automation").size() == 2; }));
		f.display.showAutomationTargets(f.track, {{{"type", "pan"}}});
		REQUIRE(f.app.waitUntil([&] { return f.display.laneAutomation().size() == 3; }));
		f.app.shell().step(std::chrono::milliseconds(0));
		f.clickAt(f.x(1.0), f.y(pan, 0.7));
		REQUIRE(f.app.waitUntil([&] { return f.lane(pan).at("points").size() == 1; }));
	}

	CHECK(f.lane(volume).at("points") == own); // the original data stays (p. 888)

	// A track's own Trim says it too. With Trim off the tools edit the points again; the trim curve stays in what the
	// lane plays.
	f.app.call("automation.set", {{"trim", false}});
	REQUIRE(f.app.waitUntil([&] { return !trimming(); }));
	CHECK(f.curve("trim-curve", volume).empty());
	CHECK_FALSE(f.curveElement("trim-curve", volume).levelBefore());
	f.app.call("track.set", {{"track", f.track}, {"trimAutomation", true}});
	REQUIRE(f.app.waitUntil(trimming));
	CHECK(f.curve("trim-curve", volume).size() == trim().size());
	f.app.call("track.set", {{"track", f.track}, {"trimAutomation", false}});
	REQUIRE(f.app.waitUntil([&] { return !trimming(); }));
	const size_t trims = trim().size();
	f.display.setTool(ui::Tool::Draw);
	f.clickAt(f.x(3.0), f.y(volume, 0.2));
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points").size() == 3; }));
	CHECK(trim().size() == trims);
}

TEST_CASE("a channel's volume automation track shows the curve it plays through its VCA fader (p. 519)", "[ui]")
{
	Automation f;
	const Json volume = f.showVolume();
	CHECK(f.curve("combined-curve", volume).empty());
	uint64_t channel = 0;
	const Json project = f.app.call("project.get");
	for (const Json& each : project.at("channels"))
		if (each.at("track") == f.track)
			channel = each.at("id").get<uint64_t>();
	const Json vca = f.app.call("track.add", {{"type", "vca"}});
	const auto vcaTrack = vca.at("track").at("id").get<uint64_t>();
	f.app.call("track.set", {{"track", vcaTrack}, {"timeBase", "linear"}});
	f.app.call("linkGroup.add", {{"channels", Json::array({channel})}, {"vca", vca.at("channel").at("id")}});
	const Json lane =
		f.app.call("automationLane.add", {{"track", vcaTrack}, {"target", {{"type", "volume"}}}}).at("lane");
	// The VCA fader's curve from -6 to 0 dB over a second, bent, with the channel's fader at 0 dB: the lane without
	// points shows it beside its static value line, bent as it plays.
	f.app.call("automationPoint.add",
		{{"lane", lane.at("id")},
			{"points",
				{{{"position", 0}, {"value", -6.0}, {"shape", "curve"}, {"curve", 0.5}},
					{{"position", 48000}, {"value", 0.0}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.curve("combined-curve", volume).size() == 2; }));
	CHECK(f.curve("combined-curve", volume)[0].position == Approx(0.0));
	CHECK(f.curve("combined-curve", volume)[0].value == Approx(54.0 / 66.0)); // -6 dB from -60 to 6
	CHECK(f.curve("combined-curve", volume)[0].shape == engine::AutomationShape::Curve);
	CHECK(f.curve("combined-curve", volume)[0].curve == 0.5);
	CHECK(f.curve("combined-curve", volume)[1].position == Approx(48000.0 / project.at("sampleRate").get<double>()));
	CHECK(f.curve("combined-curve", volume)[1].value == Approx(60.0 / 66.0));
	// The channel's fader moves it, without a change of the lanes.
	f.app.call("channel.set", {{"channel", channel}, {"volume", -6.0}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto points = f.curve("combined-curve", volume);
			return points.size() == 2 && points[1].value == Approx(54.0 / 66.0);
		}));
	// Unlinked, it goes.
	f.app.call("linkGroup.remove", {{"group", f.app.call("project.get").at("linkGroups").at(0).at("id")}});
	REQUIRE(f.app.waitUntil([&] { return f.curve("combined-curve", volume).empty(); }));
}

TEST_CASE("a linear automation segment's Bezier handle bends it, previews and resets it", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	// -36 dB and 0 dB, from -60 to 6 dB: 4/11 and 10/11 of the lane's height.
	f.app.call("automationPoint.add",
		{{"lane", volume},
			{"points", {{{"position", 48000}, {"value", -36.0}}, {{"position", 240000}, {"value", 0.0}}}}});
	f.settle(volume);
	const double middle = 7.0 / 11.0;
	const int x = f.x(3.0);

	// Hovering the segment shows the handle (reference manual p. 874); off the segment there is none.
	CHECK_FALSE(f.handle(volume));
	f.hover(x, f.y(volume, middle));
	REQUIRE(f.app.waitUntil([&] { return f.handle(volume) == std::optional<size_t>(0); }));
	f.hover(x, f.y(volume, 0.1));
	REQUIRE(f.app.waitUntil([&] { return !f.handle(volume); }));

	// Only the object selection tool has it.
	f.display.setTool(ui::Tool::Draw);
	f.hover(x, f.y(volume, middle));
	CHECK_FALSE(f.handle(volume));
	f.display.setTool(ui::Tool::ObjectSelection);
	f.hover(x + 1, f.y(volume, middle));
	REQUIRE(f.app.waitUntil([&] { return f.handle(volume).has_value(); }));

	// Dragging it bends the segment so that the handle follows the mouse, previewed until the release.
	const ui::Target from{"", 0, ui::Point{x, f.y(volume, middle)}};
	const ui::Target to{"", 0, ui::Point{x, f.y(volume, 0.8)}};
	f.app.ui().press(std::nullopt, from, ui::MouseButton::Left);
	f.app.ui().move(std::nullopt, to);
	f.app.shell().step(std::chrono::milliseconds(0));
	const ui::CurvePoint previewed = f.curve("automation-curve", volume).at(0);
	CHECK(previewed.shape == engine::AutomationShape::Curve);
	CHECK(middle + ((engine::automationBend(0.5, previewed.curve) - 0.5) * 6.0 / 11.0) == Approx(0.8).margin(0.03));
	CHECK(f.handle(volume) == std::optional<size_t>(0));
	CHECK(f.lane(volume).at("points")[0].at("shape") == "linear");
	f.app.ui().release(std::nullopt, to, ui::MouseButton::Left);
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points")[0].at("shape") == "curve"; }));
	const Json bent = f.lane(volume).at("points");
	REQUIRE(bent.size() == 2);
	CHECK(bent[0].at("curve").get<double>() == Approx(previewed.curve));
	CHECK(bent[0].at("value").get<double>() == Approx(-36.0));
	CHECK(bent[0].at("position").get<int64_t>() == 48000);
	CHECK(f.display.selectedPoints().empty());
	CHECK(f.lane(volume).at("read").get<bool>()); // a tool turns reading on (p. 873)
	f.settle(volume);

	// One undo step.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points")[0].at("shape") == "linear"; }));
	CHECK(f.lane(volume).at("points").size() == 2);
	f.app.call("history.redo");
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points")[0].at("shape") == "curve"; }));
	f.settle(volume);

	// A drag of a bent segment that ends at the height it was pressed at leaves it as it is: no undo step. A curve
	// of 0.5 doesn't come back from its middle to the last bit.
	f.app.call("automationPoint.set",
		{{"lane", volume}, {"points", {{{"id", bent[0].at("id")}, {"shape", "curve"}, {"curve", 0.5}}}}});
	f.settle(volume);
	const auto step = [&] { return f.app.call("history.get").at("position").get<int64_t>(); };
	const int64_t before = step();
	const int handleY = f.y(volume, (4.0 / 11.0) + (engine::automationBend(0.5, 0.5) * 6.0 / 11.0));
	f.drag(x, handleY, x + 40, handleY);

	// A double click on the handle makes the segment linear again.
	f.app.ui().click(std::nullopt, {"", 0, ui::Point{x, handleY}}, ui::MouseButton::Left, 2, {});
	REQUIRE(f.app.waitUntil([&] { return f.lane(volume).at("points")[0].at("shape") == "linear"; }));
	CHECK(f.lane(volume).at("points")[0].value("curve", 0.0) == 0.0);
	CHECK(f.lane(volume).at("points").size() == 2);
	CHECK(step() == before + 1); // the reset's, none of the sideways drag's
	f.settle(volume);

	// Not on the lane's own curve while Trim is on, for the track or for all: the tools edit the trim curve then.
	f.app.call("track.set", {{"track", f.track}, {"trimAutomation", true}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			f.hover(x + 1, f.y(volume, middle));
			f.hover(x, f.y(volume, middle));
			return !f.handle(volume);
		}));
	f.app.call("track.set", {{"track", f.track}, {"trimAutomation", false}});
	REQUIRE(f.app.waitUntil([&] { return f.handle(volume).has_value(); }));
	f.app.call("automation.set", {{"trim", true}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			f.hover(x + 1, f.y(volume, middle));
			f.hover(x, f.y(volume, middle));
			return !f.handle(volume);
		}));
	f.app.call("automation.set", {{"trim", false}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			f.hover(x + 1, f.y(volume, middle));
			f.hover(x, f.y(volume, middle));
			return f.handle(volume).has_value();
		}));
}

TEST_CASE("a falling automation segment's Bezier handle follows the mouse", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	f.app.call("automationPoint.add",
		{{"lane", volume},
			{"points", {{{"position", 48000}, {"value", 0.0}}, {{"position", 240000}, {"value", -36.0}}}}});
	f.settle(volume);
	const int x = f.x(3.0);
	f.hover(x, f.y(volume, 7.0 / 11.0));
	REQUIRE(f.app.waitUntil([&] { return f.handle(volume) == std::optional<size_t>(0); }));
	const ui::Target to{"", 0, ui::Point{x, f.y(volume, 0.8)}};
	f.app.ui().press(std::nullopt, {"", 0, ui::Point{x, f.y(volume, 7.0 / 11.0)}}, ui::MouseButton::Left);
	f.app.ui().move(std::nullopt, to);
	f.app.shell().step(std::chrono::milliseconds(0));
	const double curve = f.curve("automation-curve", volume).at(0).curve;
	CHECK((10.0 / 11.0) - (engine::automationBend(0.5, curve) * 6.0 / 11.0) == Approx(0.8).margin(0.03));
	f.app.ui().release(std::nullopt, to, ui::MouseButton::Left);
}

TEST_CASE("a Bezier handle goes and comes with the zoom, without a mouse move", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	// Late on the timeline, so that each zoom can keep the segment's middle, at 1002 s, under the same pixel.
	f.app.call("automationPoint.add",
		{{"lane", volume},
			{"points", {{{"position", 48000000}, {"value", -36.0}}, {{"position", 48192000}, {"value", 0.0}}}}});
	f.settle(volume);
	const Json area = elements(f.app, "event-lanes.events").at(0).at("box");
	// The segment's 4 s as this many dp, its middle 300 dp from the left.
	const auto zoom = [&](double dp)
	{
		const double scale = 4.0 / dp;
		const double from = 1002.0 - (300.0 * scale);
		f.display.zoomTo(from, from + (area.at("width").get<double>() * scale));
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	zoom(30.0);
	f.hover(area.at("x").get<int>() + 300, f.y(volume, 7.0 / 11.0));
	REQUIRE(f.app.waitUntil([&] { return f.handle(volume) == std::optional<size_t>(0); }));
	zoom(15.0); // under 20 dp
	CHECK_FALSE(f.handle(volume));
	zoom(30.0);
	CHECK(f.handle(volume) == std::optional<size_t>(0));
}

TEST_CASE("the Bezier handle goes when the mouse moves from an automation track into an in-place editor", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	f.app.call("automationPoint.add",
		{{"lane", volume},
			{"points", {{{"position", 48000}, {"value", -36.0}}, {{"position", 240000}, {"value", 0.0}}}}});
	f.settle(volume);
	const Json midi = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id");
	f.app.call("editor.inPlace", {{"tracks", {midi}}, {"open", true}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json editor = elements(f.app, ".in-place-editor");
			return editor.size() == 1 && editor[0].at("box").at("height").get<int>() > 100;
		}));
	const Json editor = elements(f.app, ".in-place-editor").at(0).at("box");
	const int x = f.x(3.0);
	f.hover(x, f.y(volume, 7.0 / 11.0));
	REQUIRE(f.app.waitUntil([&] { return f.handle(volume) == std::optional<size_t>(0); }));
	f.hover(x, editor.at("y").get<int>() + 20);
	CHECK_FALSE(f.handle(volume));
}

TEST_CASE("step, level and short automation segments have no Bezier handle", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	// A step, a level line, two points close together and, last, a segment with a handle.
	f.app.call("automationPoint.add",
		{{"lane", volume},
			{"points",
				{{{"position", 48000}, {"value", -36.0}, {"shape", "step"}}, {{"position", 144000}, {"value", 0.0}},
					{{"position", 240000}, {"value", 0.0}}, {{"position", 244800}, {"value", -36.0}},
					{{"position", 336000}, {"value", 0.0}}}}});
	f.settle(volume);
	const auto hovered = [&](double seconds, double value)
	{
		f.hover(f.x(seconds), f.y(volume, value));
		return f.handle(volume);
	};
	CHECK(hovered(6.0, 7.0 / 11.0) == std::optional<size_t>(3));
	CHECK_FALSE(hovered(2.0, 4.0 / 11.0));  // the step's line
	CHECK_FALSE(hovered(2.0, 7.0 / 11.0));  // the straight line between its points
	CHECK_FALSE(hovered(4.0, 10.0 / 11.0)); // level
	CHECK_FALSE(hovered(5.05, 7.0 / 11.0)); // too short
}

namespace
{
	// The project window with an input or output bus that writes automation, whose row shows below the track's.
	struct BusAutomation : Automation
	{
		BusAutomation()
		{
			const Json busses = app.call("project.get").at("busses");
			const auto output = std::find_if(
				busses.begin(), busses.end(), [](const Json& each) { return each.at("direction") == "output"; });
			REQUIRE(output != busses.end());
			bus = output->at("id").get<uint64_t>();
			name = output->at("name").get<std::string>();
			REQUIRE(elements(app, "#track-list listitem[type=\"bus\"]").empty());
			app.call("bus.set", {{"bus", bus}, {"writeAutomation", true}});
			REQUIRE(app.waitUntil([&] { return elements(app, row(bus) + " .automation-toggle").size() == 1; }));
		}

		Json busLanes() { return app.call("automationLane.list", {{"bus", bus}}).at("lanes"); }

		Json busState()
		{
			const Json busses = app.call("project.get").at("busses");
			return *std::find_if(
				busses.begin(), busses.end(), [this](const Json& each) { return each.at("id") == bus; });
		}

		// A lane of the bus's pre gain with a point at 0 and one at 1 s, once the display has read it.
		uint64_t addGain()
		{
			const auto lane =
				app.call("automationLane.add", {{"bus", bus}, {"target", {{"type", "strip"}, {"parameter", 0}}}})
					.at("lane")
					.at("id")
					.get<uint64_t>();
			app.call("automationPoint.add",
				{{"lane", lane},
					{"points",
						{{{"position", 0}, {"value", 0.0}, {"shape", "step"}},
							{{"position", 2 * gnubase::time::g_ticksPerQuarter}, {"value", -12.0},
								{"shape", "step"}}}}});
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json& automation = display.project().at("automation");
					return automation.size() == 1 && automation.at(0).at("points").size() == 2;
				}));
			return lane;
		}

		ui::TrackList& list() { return *app.appUi().trackList(); }

		uint64_t bus = 0;
		std::string name;
	};
}

TEST_CASE("a bus that writes automation has a row whose automation tracks show and edit its lanes", "[ui]")
{
	BusAutomation f;
	const std::string busRow = row(f.bus);
	CHECK(f.display.laneTracks() == std::vector<uint64_t>{f.track, f.bus});
	CHECK(elements(f.app, busRow + " .track-name").at(0).value("text", "") == f.name);
	CHECK(elements(f.app, busRow + " .track-controls [control]").size() == 2);
	CHECK(hasClass(elements(f.app, busRow + " button[control=\"write\"]").at(0), "checked"));
	CHECK(!hasClass(elements(f.app, busRow + " button[control=\"read\"]").at(0), "checked"));

	// Its automation track shows its first parameter unadded, and the first point drawn adds the lane to the bus.
	f.click(busRow + " .automation-toggle");
	const auto first =
		f.app.call("automationLane.targets", {{"bus", f.bus}}).at("targets").at(0).at("name").get<std::string>();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json shown = elements(f.app, busRow + " .automation-parameter");
			return shown.size() == 1 && shown.at(0).value("text", "") == first;
		}));
	const Json unadded = f.display.laneAutomation().back();
	CHECK(f.busLanes().empty());
	f.display.setTool(ui::Tool::Draw);
	f.clickAt(f.x(1.0), f.y(unadded, 0.75));
	REQUIRE(f.app.waitUntil([&] { return f.busLanes().size() == 1 && !f.busLanes().at(0).at("points").empty(); }));
	Json lane = f.busLanes().at(0);
	CHECK(lane.at("target") == Json{{"type", "strip"}, {"parameter", 0}});
	CHECK(lane.at("read") == true);
	CHECK(lane.at("points").at(0).at("value").get<double>() == Approx(12.0).margin(1.5)); // of -24 to 24 dB
	const std::string shownLane = ".automation-lane[lane=\"" + lane.at("id").dump() + "\"]";
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, shownLane).size() == 1; }));
	// The lane and its point are two steps, so the display can show the lane first.
	REQUIRE(f.app.waitUntil([&] { return f.curve("automation-curve", lane.at("id")).size() == 1; }));

	// R and W in the row are the bus's. Without W the row stays, as the bus has a lane.
	REQUIRE(f.app.waitUntil(
		[&] { return hasClass(elements(f.app, busRow + " button[control=\"read\"]").at(0), "checked"); }));
	f.click(busRow + " button[control=\"read\"]");
	REQUIRE(f.app.waitUntil([&] { return f.busLanes().at(0).at("read") == false; }));
	f.click(busRow + " button[control=\"write\"]");
	REQUIRE(f.app.waitUntil([&] { return f.busState().at("writeAutomation") == false; }));
	REQUIRE(f.app.waitUntil(
		[&] { return !hasClass(elements(f.app, busRow + " button[control=\"write\"]").at(0), "checked"); }));
	CHECK(elements(f.app, busRow).size() == 1);

	// The static value line follows the bus's value while the lane doesn't read; the second change comes when no read
	// of the project is out that would bring it.
	for (const auto& [gain, shown] : {std::pair{6.0, 0.625}, std::pair{12.0, 0.75}})
	{
		f.app.call("bus.set", {{"bus", f.bus}, {"pre", {{"gain", gain}}}});
		REQUIRE(f.app.waitUntil(
			[&, shown = shown]
			{
				const std::vector<ui::CurvePoint> line = f.curve("static-value", lane.at("id"));
				return line.size() == 1 && line[0].value == Approx(shown);
			}));
	}

	// Remove Parameter takes the lane away, and the row with the bus's last one.
	f.app.ui().click(std::nullopt, {busRow + " .automation-parameter", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.click("#automation-parameter-menu menuitem[automation-function=\"remove\"]");
	REQUIRE(f.app.waitUntil([&] { return f.busLanes().empty(); }));
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, busRow).empty(); }));
}

TEST_CASE("a bus's row automation parameter selector offers its inserts' parameters", "[ui]")
{
	BusAutomation f;
	const uint64_t slot = f.app.call("plugin.insert", {{"channel", f.bus}, {"plugin", "builtin:gainPan"}})
							  .at("slot")
							  .at("id")
							  .get<uint64_t>();
	const std::string busRow = row(f.bus);
	f.click(busRow + " .automation-toggle");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, busRow + " .automation-row").size() == 1; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json* targets = f.display.automationTargets(f.bus);
			if (targets == nullptr)
				return false;
			return std::any_of(targets->begin(), targets->end(),
				[slot](const Json& each)
				{
					return each.at("target").value("type", std::string()) == "plugin" &&
						each.at("target").value("slot", uint64_t{0}) == slot;
				});
		}));
	const std::string label = "Gain";
	f.app.ui().click(std::nullopt, {busRow + " .automation-parameter", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return hasClass(elements(f.app, "#automation-parameter-menu").at(0), "open"); }));
	f.click("#automation-parameter-menu .automation-search");
	f.app.ui().text(std::nullopt, "Gain and pan: Gain");
	const std::string choice = "#automation-parameter-menu menuitem.automation-target:not(.hidden)";
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, choice).size() == 1; }));
	f.click(choice);
	REQUIRE(f.app.waitUntil(
		[&] { return elements(f.app, busRow + " .automation-parameter").at(0).value("text", "") == label; }));
	const Json* lane = f.display.unaddedLane(f.display.laneAutomation().back());
	REQUIRE(lane != nullptr);
	CHECK(lane->at("target") == Json{{"type", "plugin"}, {"slot", slot}, {"parameter", 0}});
	CHECK(f.busLanes().empty());
}

TEST_CASE("a bus's row that comes back without the automation tracks it showed comes back closed", "[ui]")
{
	BusAutomation f;
	const std::string toggle = row(f.bus) + " .automation-toggle";
	const auto shown = [&f] { return elements(f.app, row(f.bus) + " .automation-row").size(); };
	const auto write = [&](bool on)
	{
		f.app.call("bus.set", {{"bus", f.bus}, {"writeAutomation", on}});
		REQUIRE(f.app.waitUntil([&] { return elements(f.app, toggle).size() == (on ? 1 : 0); }));
	};

	// W off and on again with its unadded automation track open.
	f.click(toggle);
	REQUIRE(f.app.waitUntil([&] { return shown() == 1; }));
	CHECK(hasClass(elements(f.app, toggle).at(0), "checked"));
	write(false);
	write(true);
	CHECK(!hasClass(elements(f.app, toggle).at(0), "checked"));
	CHECK(shown() == 0);
	f.click(toggle);
	REQUIRE(f.app.waitUntil([&] { return shown() == 1; }));
	f.click(toggle);
	REQUIRE(f.app.waitUntil([&] { return shown() == 0; }));

	// The same when the lane it showed was deleted with W off, which took the row.
	f.addGain();
	f.click(toggle);
	REQUIRE(f.app.waitUntil([&] { return shown() == 1; }));
	f.app.call("bus.set", {{"bus", f.bus}, {"writeAutomation", false}});
	f.app.call("automation.delete", {{"tracks", {f.bus}}});
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, toggle).empty(); }));
	write(true);
	CHECK(!hasClass(elements(f.app, toggle).at(0), "checked"));
	f.click(toggle);
	REQUIRE(f.app.waitUntil([&] { return shown() == 1; }));
}

TEST_CASE("the automation functions for selected tracks take a selected bus's row, and no track command does", "[ui]")
{
	BusAutomation f;
	const uint64_t gain = f.addGain();
	f.click(row(f.bus) + " .track-name");
	CHECK(f.list().selectedRows() == std::vector<uint64_t>{f.bus});
	CHECK(f.list().selection().empty());

	// Removing the selected tracks finds none.
	f.app.keys().run("track.removeSelected", Json::object(), f.app.main(), nullptr);
	CHECK(f.app.call("project.get").at("tracks").size() == 1);

	// Up goes to the track above it, Down back to the bus.
	f.app.keys().run("track.selectPrevious", Json::object(), f.app.main(), nullptr);
	CHECK(f.list().selectedRows() == std::vector<uint64_t>{f.track});
	f.app.keys().run("track.selectNext", Json::object(), f.app.main(), nullptr);
	CHECK(f.list().selectedRows() == std::vector<uint64_t>{f.bus});

	// Copied between the locators, and pasted onto the bus's automation track without a lane.
	f.app.call("transport.set", {{"left", 0}, {"right", 96000}});
	f.app.keys().run("track.copyAutomationSelected", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.list().automationCopied(); }));
	f.app.keys().run("automation.deleteSelectedTracks", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.busLanes().empty(); }));
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("automation").empty(); }));
	f.app.keys().run("track.toggleAutomationSelected", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(f.bus) + " .automation-row").size() == 1; }));
	const Json automationRow = elements(f.app, row(f.bus) + " .automation-row").at(0).at("box");
	f.clickAt(automationRow.at("x").get<int>() + 10,
		automationRow.at("y").get<int>() + (automationRow.at("height").get<int>() / 2));
	REQUIRE(f.list().selectedLanes(true).size() == 1);
	f.app.keys().run("track.pasteAutomationSelectedParameters", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.busLanes().size() == 1; }));
	CHECK(f.busLanes().at(0).at("id") != gain);
	const Json points = f.busLanes().at(0).at("points");
	CHECK(std::any_of(points.begin(), points.end(), [](const Json& point) { return point.at("value") == -12.0; }));

	// Renamed as a track is.
	f.app.keys().run("track.rename", Json::object(), f.app.main(), nullptr);
	f.app.ui().text(std::nullopt, "Main");
	f.app.ui().key(std::nullopt, "Return");
	REQUIRE(f.app.waitUntil([&] { return f.busState().at("name") == "Main"; }));
}

TEST_CASE("busses stay below the tracks, keep their row's height, and a selection range takes their automation", "[ui]")
{
	BusAutomation f;
	f.addGain();
	const uint64_t second = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.laneTracks() == std::vector<uint64_t>{f.track, second, f.bus}; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto box = [&f](uint64_t track) { return elements(f.app, row(track)).at(0).at("box"); };
	const int x = box(f.track).at("x").get<int>() + 60;
	const auto middle = [&box](uint64_t track)
	{ return box(track).at("y").get<int>() + (box(track).at("height").get<int>() / 2); };

	// A drag of a bus's row moves nothing, one of a track onto it goes below the last track.
	f.drag(x, middle(f.bus), x, middle(f.track) - 10);
	f.drag(x, middle(f.track), x, middle(f.bus));
	REQUIRE(f.app.waitUntil([&] { return f.display.laneTracks() == std::vector<uint64_t>{second, f.track, f.bus}; }));
	f.app.shell().step(std::chrono::milliseconds(0));

	const int lower = box(f.bus).at("y").get<int>() + box(f.bus).at("height").get<int>() - 2;
	f.drag(x, lower, x, lower + 20);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json heights = f.app.call("trackLayout.get").at("heights");
			return heights.size() == 1 && heights.at(0).at("track") == f.bus;
		}));
	CHECK(f.display.trackHeight(f.bus) == Approx(ui::g_trackHeight + 20.0));

	// A range over the track and the bus: copied and pasted at the range's start, and deleted.
	const auto at = [&f](int64_t position)
	{
		const Json points = f.busLanes().at(0).at("points");
		return std::count_if(points.begin(), points.end(),
			[position](const Json& point) { return point.at("position") == position && point.at("value") == -12.0; });
	};
	constexpr int64_t quarter = gnubase::time::g_ticksPerQuarter;
	f.display.setRange(ui::RangeSelection{24000, 72000, {f.bus}});
	f.display.actions().at("edit.copy")();
	f.display.setRange(ui::RangeSelection{120000, 120000, {f.bus}});
	f.display.actions().at("edit.paste")();
	REQUIRE(f.app.waitUntil([&] { return at(6 * quarter) == 1; }));
	f.display.setRange(ui::RangeSelection{120000, 168000, {f.track, f.bus}});
	f.display.actions().at("edit.delete")();
	REQUIRE(f.app.waitUntil([&] { return at(6 * quarter) == 0; }));
	CHECK(at(2 * quarter) == 1);

	// Dragged one track up or down, it keeps its tracks and moves in time only, with the bus's points.
	f.display.setTool(ui::Tool::RangeSelection);
	const std::vector<uint64_t> tracks{f.track, f.bus};
	f.display.setRange(ui::RangeSelection{24000, 72000, tracks});
	int64_t point = 48000;
	const auto dragRange = [&](double from, double to, uint64_t onto)
	{
		const int64_t start = f.display.range().value_or(ui::RangeSelection{}).start;
		f.drag(f.x(from), middle(f.track), f.x(to), middle(onto));
		const ui::RangeSelection moved = f.display.range().value_or(ui::RangeSelection{});
		CHECK(moved.tracks == tracks);
		CHECK(static_cast<double>(moved.start - start) == Approx((to - from) * 48000).margin(1000));
		const int64_t before = point;
		point += moved.start - start;
		REQUIRE(f.app.waitUntil([&] { return at(point * quarter / 24000) == 1; }));
		CHECK(at(before * quarter / 24000) == 0);
	};
	dragRange(1.0, 3.0, second);
	dragRange(3.0, 2.0, f.bus);
}

namespace
{
	// A volume lane with points at -6 dB from 1 s on, one a second, for Cut, Copy and Paste of points (#2876).
	struct PointClipboard : Automation
	{
		explicit PointClipboard(int count = 4)
		{
			Json points = Json::array();
			for (int i = 1; i <= count; ++i)
				points.push_back({{"position", i * 48000}, {"value", -6.0}});
			app.call("automationPoint.add", {{"lane", volume}, {"points", points}});
			settle(volume);
		}

		void run(const char* command)
		{
			app.keys().run(command, Json::object(), app.main(), nullptr);
			app.shell().step(std::chrono::milliseconds(0));
		}

		bool canRun(const char* command) { return app.keys().canRun(command, app.main(), nullptr); }

		// The seconds of a lane's points, on any track.
		std::vector<double> seconds(uint64_t id)
		{
			std::vector<double> found;
			const Json project = app.call("project.get");
			for (const Json& each : project.at("automation"))
				if (each.at("id") == id)
					for (const Json& point : each.at("points"))
						found.push_back(point.at("position").get<double>() / 48000.0);
			return found;
		}

		std::vector<double> seconds() { return seconds(volume.get<uint64_t>()); }

		// Selects the volume lane's points in these places of its curve.
		void select(const std::vector<size_t>& places)
		{
			const Json points = lane(volume).at("points");
			std::set<uint64_t> ids;
			for (const size_t i : places)
				ids.insert(points.at(i).at("id").get<uint64_t>());
			display.selectPoints({{volume.get<uint64_t>(), ids}});
		}

		size_t selected() const
		{
			size_t count = 0;
			for (const auto& [id, points] : display.selectedPoints())
				count += points.size();
			return count;
		}

		void cursor(double at)
		{
			app.call("transport.locate", {{"position", std::llround(at * 48000.0)}});
			REQUIRE(app.waitUntil([&] { return std::abs(display.cursor() - at) < 1e-6; }));
		}

		Json volume = show();
	};
}

TEST_CASE(
	"Cut, Copy and Paste act on the selected automation points, and on ranges when a range was copied last", "[ui]")
{
	PointClipboard f;
	const uint64_t midi = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	f.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 480}});
	const auto parts = [&] { return f.app.call("project.get").at("midiParts").size(); };
	REQUIRE(f.app.waitUntil([&] { return f.display.laneTracks().size() == 3; }));
	CHECK(!f.canRun("edit.copy"));
	CHECK(!f.canRun("edit.paste"));

	f.select({0, 1});
	CHECK(f.canRun("edit.copy"));
	f.run("edit.copy");
	REQUIRE(f.app.waitUntil([&] { return f.canRun("edit.paste"); }));
	f.cursor(6.0);
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.run("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return f.seconds() == std::vector<double>{1, 2, 3, 4, 6, 7}; }));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
	// The pasted points are selected, and what was copied last pastes on without a selection too.
	f.settle(f.volume);
	REQUIRE(f.app.waitUntil([&] { return f.selected() == 2; }));
	const Json points = f.lane(f.volume).at("points");
	CHECK(f.display.selectedPoints().at(f.volume.get<uint64_t>()) ==
		std::set<uint64_t>{points.at(4).at("id").get<uint64_t>(), points.at(5).at("id").get<uint64_t>()});
	f.display.selectPoints({});
	f.cursor(8.0);
	f.run("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return f.seconds() == std::vector<double>{1, 2, 3, 4, 6, 7, 8, 9}; }));
	CHECK(parts() == 1);

	// Cut takes the points out in one undo step.
	f.settle(f.volume);
	f.select({6, 7});
	f.run("edit.cut");
	REQUIRE(f.app.waitUntil([&] { return f.seconds() == std::vector<double>{1, 2, 3, 4, 6, 7}; }));
	REQUIRE(f.app.waitUntil([&] { return f.selected() == 0; }));

	// A range copied since is what Paste pastes, with no points selected and also with some.
	f.display.setRange(ui::RangeSelection{0, 48000, {midi}});
	CHECK(!f.canRun("edit.pasteTime"));
	f.run("edit.copy");
	REQUIRE(f.app.waitUntil([&] { return f.canRun("edit.pasteTime"); })); // the display knows what was copied
	// Points selected end the range, so that only one of them shows as what Cut and Copy take.
	f.select({0});
	CHECK(!f.display.range());
	f.display.selectPoints({});
	const std::vector<double> before = f.seconds();
	f.run("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return parts() == 2; }));
	f.select({0});
	f.cursor(12.0);
	f.run("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return parts() == 3; }));
	CHECK(f.seconds() == before);

	// A new project has nothing to paste.
	f.select({0});
	f.run("edit.copy");
	REQUIRE(f.app.waitUntil([&] { return f.canRun("edit.paste"); }));
	f.app.call("project.new");
	REQUIRE(f.app.waitUntil([&] { return !f.canRun("edit.paste"); }));
}

TEST_CASE("Paste puts automation points onto the selected automation track if its parameter takes them", "[ui]")
{
	PointClipboard f(2);
	const uint64_t other = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	f.app.call("track.set", {{"track", other}, {"timeBase", "linear"}});
	const auto mute = f.app.call("automationLane.add", {{"track", other}, {"target", {{"type", "mute"}}}})
						  .at("lane")
						  .at("id")
						  .get<uint64_t>();
	f.app.call("automationPoint.add", {{"lane", mute}, {"points", {{{"position", 0}, {"value", 0.0}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("automation").size() == 2; }));
	f.display.showAutomationTargets(other, {{{"type", "mute"}}, {{"type", "pan"}}}); // pan has no lane
	const std::string rows = row(other) + " .automation-row";
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, rows).size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.display.automationTargets(other) != nullptr; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto choose = [&](size_t i)
	{
		const Json box = elements(f.app, rows).at(i).at("box");
		f.clickAt(box.at("x").get<int>() + 10, box.at("y").get<int>() + (box.at("height").get<int>() / 2));
		REQUIRE(f.app.appUi().trackList()->selectedLanes(true).size() == 1);
	};

	// Onto the parameter without a lane, which the paste adds in its one undo step.
	f.select({0, 1});
	f.run("edit.copy");
	REQUIRE(f.app.waitUntil([&] { return f.canRun("edit.paste"); }));
	f.cursor(3.0);
	choose(1);
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.run("edit.paste");
	const auto lanes = [&] { return f.app.call("automationLane.list", {{"track", other}}).at("lanes"); };
	REQUIRE(f.app.waitUntil([&] { return lanes().size() == 2; }));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
	const Json pan = lanes().at(1);
	CHECK(pan.at("target").at("type") == "pan");
	REQUIRE(pan.at("points").size() == 2);
	CHECK(pan.at("points").at(1).at("position") == 4 * 48000);
	CHECK(f.seconds() == std::vector<double>{1, 2});

	// The automation track stays selected when its lane comes, for the next paste, and when undo takes it again.
	const auto chosen = [&](bool unadded) { return f.app.appUi().trackList()->selectedLanes(unadded); };
	REQUIRE(f.app.waitUntil([&] { return chosen(false) == std::vector<uint64_t>{pan.at("id").get<uint64_t>()}; }));
	f.cursor(5.0);
	f.run("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return f.seconds(chosen(false).front()) == std::vector<double>{3, 4, 5, 6}; }));
	CHECK(f.seconds() == std::vector<double>{1, 2});
	f.app.call("history.undo");
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("automation").size() == 2; }));
	REQUIRE(chosen(true).size() == 1);
	CHECK(f.display.unaddedLane(chosen(true).front()) != nullptr);
	f.cursor(3.0);
	f.run("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return lanes().size() == 2; }));
	CHECK(f.seconds() == std::vector<double>{1, 2});

	// The mute's step curve doesn't take a ramp's points: they go back onto their own lane.
	choose(0);
	f.run("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return f.seconds() == std::vector<double>{1, 2, 3, 4}; }));
	CHECK(f.seconds(mute) == std::vector<double>{0});
}

TEST_CASE("Paste puts automation points onto the automation track pressed last, not one right-clicked before", "[ui]")
{
	PointClipboard f(2);
	const auto pan = f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "pan"}}}})
						 .at("lane")
						 .at("id")
						 .get<uint64_t>();
	f.app.call("automationPoint.add",
		{{"lane", pan}, {"points", {{{"position", 48000}, {"value", 0.0}}, {{"position", 96000}, {"value", 0.0}}}}});
	f.settle(pan);
	f.display.showAutomationTargets(f.track, {{{"type", "volume"}}, {{"type", "pan"}}});
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.curve("automation-curve", pan).size() == 2; }));

	f.app.ui().click(std::nullopt, {"", 0, ui::Point{f.x(2.5), f.y(f.volume, 0.3)}}, ui::MouseButton::Right, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto chosen = [&] { return f.app.appUi().trackList()->selectedLanes(); };
	CHECK(chosen() == std::vector<uint64_t>{f.volume.get<uint64_t>()});
	f.app.ui().key(std::nullopt, "Escape"); // the context menu
	f.app.shell().step(std::chrono::milliseconds(0));
	f.drag(f.x(0.5), f.y(pan, 0.9), f.x(2.5), f.y(pan, 0.1));
	CHECK(f.display.selectedPoints().count(pan) == 1);
	CHECK(f.selected() == 2);
	CHECK(chosen() == std::vector<uint64_t>{pan});
	f.app.ui().key(std::nullopt, "Mod+C");
	REQUIRE(f.app.waitUntil([&] { return f.canRun("edit.paste"); }));
	f.cursor(6.0);
	f.app.ui().key(std::nullopt, "Mod+V");
	REQUIRE(f.app.waitUntil([&] { return f.seconds(pan).size() + f.seconds().size() == 6; }));
	CHECK(f.seconds(pan) == std::vector<double>{1, 2, 6, 7});
	CHECK(f.seconds() == std::vector<double>{1, 2});

	// With both selected in the track list, a right click on one keeps both and a left press on one selects only it.
	const auto clickRow = [&](size_t i, const std::vector<std::string>& modifiers)
	{
		const Json box = elements(f.app, ".automation-row").at(i).at("box");
		f.clickAt(box.at("x").get<int>() + 10, box.at("y").get<int>() + (box.at("height").get<int>() / 2), modifiers);
	};
	clickRow(0, {});
	clickRow(1, {"ctrl"});
	f.app.ui().click(std::nullopt, {"", 0, ui::Point{f.x(2.5), f.y(pan, 0.9)}}, ui::MouseButton::Right, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(chosen().size() == 2);
	f.app.ui().key(std::nullopt, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));
	f.select({0, 1});
	f.run("edit.copy");
	f.drag(f.x(0.5), f.y(pan, 0.9), f.x(2.5), f.y(pan, 0.1));
	CHECK(chosen() == std::vector<uint64_t>{pan});
	f.cursor(10.0);
	f.run("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return f.seconds(pan).size() + f.seconds().size() == 8; }));
	CHECK(f.seconds(pan) == std::vector<double>{1, 2, 6, 7, 10, 11});
	CHECK(f.seconds() == std::vector<double>{1, 2});
}

TEST_CASE("a mixer channel or an added track selected deselects automation tracks and keeps points, as a click on a "
		  "track does",
	"[ui]")
{
	const std::string way = GENERATE("row", "mixer", "added");
	CAPTURE(way);
	PointClipboard f(4);
	const auto pan = f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "pan"}}}})
						 .at("lane")
						 .at("id")
						 .get<uint64_t>();
	f.settle(pan);
	const Json added = f.app.call("track.add", {{"type", "midi"}});
	f.app.appUi().docking().setVisible("project", "transportBar", false); // both automation tracks above the mixer
	const auto other = added.at("track").at("id").get<uint64_t>();
	f.app.call("midiPart.add", {{"track", other}, {"position", 0}, {"length", 480}});
	const auto parts = [&] { return f.app.call("project.get").at("midiParts").size(); };
	f.display.showAutomationTargets(f.track, {{{"type", "volume"}}, {{"type", "pan"}}});
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 2; }));
	if (way == "mixer") // it covers the other track's row
		f.app.appUi().docking().open("mixer");
	const std::string strip =
		"#lower-zone .mixer-channel[channel=" + added.at("channel").at("id").dump() + "] .mixer-channel-name";
	REQUIRE(f.app.waitUntil([&] { return way != "mixer" || elements(f.app, strip).size() == 1; }));
	ui::TrackList& list = *f.app.appUi().trackList();
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	const auto selectOther = [&]
	{
		clock->advance(1.0); // no double click with the one before, which would rename the track
		if (way == "row")
			f.click(row(other) + " .track-name");
		else if (way == "mixer")
			f.click(strip);
		else
			list.selectAdded({other});
		f.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(list.selection() == std::vector<uint64_t>{other});
	};

	f.select({0, 1});
	f.run("edit.copy");
	REQUIRE(f.app.waitUntil([&] { return f.canRun("edit.paste"); }));
	const Json box = elements(f.app, ".automation-row").at(1).at("box");
	f.clickAt(box.at("x").get<int>() + 10, box.at("y").get<int>() + (box.at("height").get<int>() / 2));
	REQUIRE(list.selectedLanes() == std::vector<uint64_t>{pan});
	list.select({f.track});
	REQUIRE(f.selected() == 2);
	selectOther();
	CHECK(f.selected() == 2);
	CHECK(list.selectedLanes().empty());
	CHECK(elements(f.app, ".automation-row.selected").empty());

	// Paste goes to the points' own lane, not onto the automation track selected before.
	f.cursor(6.0);
	f.run("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return f.seconds().size() + f.seconds(pan).size() == 6; }));
	CHECK(f.seconds() == std::vector<double>{1, 2, 3, 4, 6, 7});
	f.settle(f.volume);
	REQUIRE(f.app.waitUntil([&] { return f.selected() == 2; }));

	// Delete takes the points, and without any the selected event on the track.
	selectOther();
	f.run("edit.delete");
	REQUIRE(f.app.waitUntil([&] { return f.seconds() == std::vector<double>{1, 2, 3, 4}; }));
	CHECK(parts() == 1);
	f.settle(f.volume);
	f.display.selectFirstOn(other);
	selectOther();
	f.run("edit.delete");
	REQUIRE(f.app.waitUntil([&] { return parts() == 0; }));
	CHECK(f.seconds() == std::vector<double>{1, 2, 3, 4});

	// A range on an automation track stays too.
	f.display.setAutomationRange(ui::AutomationRange{f.volume.get<uint64_t>(), 24000, 120000});
	selectOther();
	CHECK(f.display.automationRange().has_value());
}

TEST_CASE("points on automation tracks that don't show are not selected", "[ui]")
{
	PointClipboard f(2);
	f.select({0, 1});
	f.run("edit.copy");
	REQUIRE(f.app.waitUntil([&] { return f.canRun("edit.paste"); }));
	f.click(row(f.track) + " .automation-toggle");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").empty(); }));
	CHECK(f.selected() == 0);
	f.cursor(3.0);
	f.run("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return f.seconds() == std::vector<double>{1, 2, 3, 4}; }));
	f.settle(f.volume);
	// A command sent after the paste has its result after the paste's, which would have selected the points.
	const auto answered = [&f]
	{
		bool done = false;
		f.app.appUi().binding().send("history.get", Json::object(), [&done](const engine::Result&) { done = true; });
		REQUIRE(f.app.waitUntil([&done] { return done; }));
	};
	answered();
	CHECK(f.selected() == 0);

	// Also on a lane that is gone, which the paste adds again.
	f.app.call("automationLane.remove", {{"lane", f.volume}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("automation").empty(); }));
	f.run("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return !f.lanes().empty(); }));
	f.settle(f.lanes().at(0).at("id"));
	answered();
	CHECK(f.selected() == 0);
}

TEST_CASE("an Alt-drag from between points copies a step curve's points", "[ui]")
{
	PointClipboard f(2);
	const auto mute = f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "mute"}}}})
						  .at("lane")
						  .at("id")
						  .get<uint64_t>();
	const Json points = f.app.call("automationPoint.add",
		{{"lane", mute}, {"points", {{{"position", 48000}, {"value", 1.0}}, {{"position", 96000}, {"value", 0.0}}}}});
	f.settle(mute);
	f.display.showAutomationTargets(f.track, {{{"type", "volume"}}, {{"type", "mute"}}});
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.curve("automation-curve", mute).size() == 2; }));
	f.display.selectPoints({{mute,
		{points.at("points").at(0).at("id").get<uint64_t>(), points.at("points").at(1).at("id").get<uint64_t>()}}});
	f.drag(f.x(1.4), f.y(mute, 0.5), f.x(5.4), f.y(mute, 0.5), {"alt"});
	REQUIRE(f.app.waitUntil([&] { return f.seconds(mute).size() == 4; }));
	CHECK(f.seconds(mute)[2] == Approx(5.0).margin(0.05));
	CHECK(f.seconds(mute)[3] == Approx(6.0).margin(0.05));
}

TEST_CASE("a refused copy of automation points is reported and leaves no preview", "[ui]")
{
	// Past the longest project's end.
	PointClipboard f(2);
	f.app.call("automationPoint.add",
		{{"lane", f.volume}, {"points", {{{"position", (int64_t{1} << 48) - 1000}, {"value", -6.0}}}}});
	f.settle(f.volume);
	f.select({0, 2});
	const int y = f.y(f.volume, 54.0 / 66.0);
	f.app.ui().press(std::nullopt, {"", 0, ui::Point{f.x(1.0), y}}, ui::MouseButton::Left, {"alt"});
	f.app.ui().move(std::nullopt, {"", 0, ui::Point{f.x(3.0), y}}, {"alt"});
	CHECK(f.curve("automation-curve", f.volume).size() > 3);
	f.app.ui().release(std::nullopt, {"", 0, ui::Point{f.x(3.0), y}}, ui::MouseButton::Left);
	REQUIRE(f.app.waitUntil([&] { return f.curve("automation-curve", f.volume).size() == 3; }));
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, "#edit-refused").at(0).at("visible") == true; }));
	CHECK(f.seconds().size() == 3);
}

TEST_CASE("a refused Delete of automation points is reported in the event display", "[ui]")
{
	// The track is being rendered in place, which refuses edits to it (docs/features/automation-tracks.md): the
	// delete goes through edit, so that the refusal shows in #edit-refused.
	PointClipboard f(2);
	const test::TempDir folder;
	const uint64_t synth =
		f.app.call("track.add", {{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}})
			.at("track")
			.at("id")
			.get<uint64_t>();
	const uint64_t part = f.app.call("midiPart.add", {{"track", synth}, {"position", 0}, {"length", 48000}})
							  .at("part")
							  .at("id")
							  .get<uint64_t>();
	f.app.call("note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", 480}, {"pitch", 60}, {"velocity", 0.8}}}}});
	const uint64_t lane = f.app.call("automationLane.add", {{"track", synth}, {"target", {{"type", "volume"}}}})
							  .at("lane")
							  .at("id")
							  .get<uint64_t>();
	const Json added = f.app.call("automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 48000}, {"value", -6.0}}, {{"position", 96000}, {"value", -5.0}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("automation").size() == 2; }));
	f.app.call("project.save", {{"path", (folder.path() / "project.dawproject").u8string()}});
	f.display.showAutomationTargets(synth, {{{"type", "volume"}}});
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, row(synth) + " .automation-row").size() == 1; }));
	std::set<uint64_t> ids;
	for (const Json& point : added.at("points"))
		ids.insert(point.at("id").get<uint64_t>());
	f.display.selectPoints({{lane, ids}});
	REQUIRE(f.app.waitUntil([&] { return f.selected() == 2; }));
	const size_t steps = f.app.call("history.get").at("position").get<size_t>();

	engine::Client observer(f.app.engine());
	const Json finished = test::whileHeld(f.app.engine(), observer, "track.renderInPlace",
		{{"tracks", {synth}}, {"processing", "completeSignalPath"}, {"tail", 0}},
		[&](uint64_t)
		{
			f.display.actions().at("edit.delete")();
			REQUIRE(f.app.waitUntil([&] { return elements(f.app, "#edit-refused").at(0).at("visible") == true; }));
			CHECK_THAT(elements(f.app, "#edit-refused").at(0).value("text", std::string()),
				ContainsSubstring("being rendered"));
			// The points stay, the delete takes their selection as it goes, and no undo step was added.
			CHECK(f.seconds(lane) == std::vector<double>{1, 2});
			CHECK(f.selected() == 0);
			CHECK(f.app.call("history.get").at("position") == steps);
		});
	REQUIRE(finished.at("state") == "done");
	// The rendered track's lane keeps its points; only the render changed the project.
	CHECK(f.seconds(lane) == std::vector<double>{1, 2});
}

TEST_CASE("an Alt-drag copies the selected automation points, and Escape cancels a drag on an automation track", "[ui]")
{
	PointClipboard f;
	const int y = f.y(f.volume, 54.0 / 66.0);
	const auto at = [](int x, int y) { return ui::Target{"", 0, ui::Point{x, y}}; };
	const auto dragTo = [&](int x, int to, const std::vector<std::string>& modifiers)
	{
		f.app.ui().press(std::nullopt, at(x, y), ui::MouseButton::Left, modifiers);
		f.app.ui().move(std::nullopt, at(to, y), modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto release = [&](int x)
	{
		f.app.ui().release(std::nullopt, at(x, y), ui::MouseButton::Left);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const size_t steps = f.app.call("history.get").at("steps").size();

	// Escape puts everything back: the preview goes, the points and the selection stay, and nothing is edited.
	f.select({0, 1});
	for (const std::vector<std::string>& modifiers : {std::vector<std::string>{"alt"}, std::vector<std::string>{}})
	{
		dragTo(f.x(1.0), f.x(5.0), modifiers);
		CHECK(f.curve("automation-curve", f.volume).size() == (modifiers.empty() ? 4 : 6));
		CHECK(f.curve("automation-curve", f.volume).back().position == Approx(6.0).margin(0.05));
		f.app.ui().key(std::nullopt, "Escape");
		f.app.shell().step(std::chrono::milliseconds(0));
		CHECK(f.curve("automation-curve", f.volume).size() == 4);
		CHECK(f.curve("automation-curve", f.volume).back().position == Approx(4.0));
		release(f.x(5.0));
		CHECK(f.seconds() == std::vector<double>{1, 2, 3, 4});
		CHECK(f.selected() == 2);
	}
	CHECK(f.app.call("history.get").at("steps").size() == steps);

	// The copies replace the points where they land, in the preview and in one undo step, and are selected then.
	dragTo(f.x(2.0), f.x(3.5), {"alt"});
	CHECK(f.curve("automation-curve", f.volume).size() == 5);
	release(f.x(3.5));
	REQUIRE(f.app.waitUntil([&] { return f.seconds().size() == 5; }));
	const std::vector<double> copied = f.seconds();
	CHECK(copied[0] == 1.0);
	CHECK(copied[1] == 2.0);
	CHECK(copied[2] == Approx(2.5).margin(0.05));
	CHECK(copied[3] == Approx(3.5).margin(0.05));
	CHECK(copied[4] == 4.0);
	CHECK(f.app.call("history.get").at("steps").size() == f.app.call("history.get").at("position").get<size_t>());
	const Json step = f.app.call("history.get").at("steps").back();
	CHECK(step.at("action") == "Copy Automation Points");
	f.settle(f.volume);
	const Json points = f.lane(f.volume).at("points");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.display.selectedPoints() ==
				std::map<uint64_t, std::set<uint64_t>>{{f.volume.get<uint64_t>(),
					{points.at(2).at("id").get<uint64_t>(), points.at(3).at("id").get<uint64_t>()}}};
		}));
	CHECK(points.at(3).at("value") == -6.0);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.seconds() == std::vector<double>{1, 2, 3, 4}; }));
	f.settle(f.volume);

	// From between the points, inside the box around them.
	f.select({0, 1});
	dragTo(f.x(1.4), f.x(5.4), {"alt"});
	release(f.x(5.4));
	REQUIRE(f.app.waitUntil([&] { return f.seconds().size() == 6; }));
	CHECK(f.seconds()[4] == Approx(5.0).margin(0.05));
	f.settle(f.volume);

	// A drag back to where it began copies nothing; the clipboard was left out of all this.
	const size_t after = f.app.call("history.get").at("steps").size();
	f.select({0, 1});
	dragTo(f.x(1.0), f.x(2.5), {"alt"});
	f.app.ui().move(std::nullopt, at(f.x(1.0), y), {"alt"});
	release(f.x(1.0));
	CHECK(f.app.call("history.get").at("steps").size() == after);
	CHECK(!f.canRun("edit.paste"));

	// Escape while a rectangle selects points takes it and them away: what was selected before the press is again.
	f.select({3});
	const std::map<uint64_t, std::set<uint64_t>> selection = f.display.selectedPoints();
	f.app.ui().press(std::nullopt, at(f.x(0.5), y - 5), ui::MouseButton::Left);
	f.app.ui().move(std::nullopt, at(f.x(2.5), y + 8));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.selected() == 2);
	f.app.ui().key(std::nullopt, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.display.selectedPoints() == selection);
	release(f.x(2.5));
	CHECK(f.display.selectedPoints() == selection);
	CHECK(f.app.call("history.get").at("steps").size() == after);

	// Not a point that went since the press.
	f.app.ui().press(std::nullopt, at(f.x(0.5), y - 5), ui::MouseButton::Left);
	f.app.ui().move(std::nullopt, at(f.x(2.5), y + 8));
	f.app.call("automationPoint.remove", {{"lane", f.volume}, {"points", selection.begin()->second}});
	f.settle(f.volume);
	f.app.ui().key(std::nullopt, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.selected() == 0);
	release(f.x(2.5));
}

TEST_CASE("Select All Events in an automation track's context menus selects its points", "[ui]")
{
	PointClipboard f;
	const auto rightClick = [&](int x, int y)
	{
		f.app.ui().click(std::nullopt, {"", 0, ui::Point{x, y}}, ui::MouseButton::Right, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	CHECK(!f.canRun("automation.selectAllEvents"));

	// In the event display, on the lane.
	rightClick(f.x(2.5), f.y(f.volume, 0.3));
	REQUIRE(hasClass(elements(f.app, "#event-display-menu").at(0), "open"));
	CHECK(f.app.appUi().trackList()->selectedLanes() == std::vector<uint64_t>{f.volume.get<uint64_t>()});
	CHECK(f.canRun("automation.selectAllEvents"));
	f.click("#event-display-menu menuitem[command=\"automation.selectAllEvents\"]");
	CHECK(f.selected() == 4);
	CHECK(f.seconds() == std::vector<double>{1, 2, 3, 4}); // the right click added no point

	// Not after a right click elsewhere, such as on the track's own lane.
	f.display.selectPoints({});
	rightClick(f.x(2.5), elements(f.app, row(f.track)).at(0).at("box").at("y").get<int>() + 10);
	REQUIRE(hasClass(elements(f.app, "#event-display-menu").at(0), "open"));
	CHECK(f.app.appUi().trackList()->selectedLanes().empty());
	CHECK(!f.canRun("automation.selectAllEvents"));
	f.app.ui().key(std::nullopt, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));

	// In the track list, on the automation track's row.
	const Json box = elements(f.app, ".automation-row").at(0).at("box");
	rightClick(box.at("x").get<int>() + 10, box.at("y").get<int>() + (box.at("height").get<int>() / 2));
	REQUIRE(hasClass(elements(f.app, "#track-list-menu").at(0), "open"));
	f.click("#track-list-menu menuitem[command=\"automation.selectAllEvents\"]");
	CHECK(f.selected() == 4);

	// Not on an automation track that no longer shows.
	f.display.selectPoints({});
	f.click(row(f.track) + " .automation-toggle");
	REQUIRE(f.app.waitUntil([&] { return elements(f.app, ".automation-row").empty(); }));
	f.run("automation.selectAllEvents");
	CHECK(f.selected() == 0);
}

namespace
{
	// A volume lane with these points (seconds and dB), on an automation track 200 dp high, so that a dp is 0.33 dB.
	struct TallVolume : Automation
	{
		explicit TallVolume(const std::vector<std::pair<double, double>>& points)
			: volume(show()), lane(volume.get<uint64_t>())
		{
			display.setAutomationHeight(lane, 200.0);
			Json added = Json::array();
			for (const auto& [seconds, value] : points)
				added.push_back({{"position", std::llround(seconds * 48000.0)}, {"value", value}});
			app.call("automationPoint.add", {{"lane", volume}, {"points", added}});
			settle(volume);
			app.shell().step(std::chrono::milliseconds(0));
		}

		int yOf(double decibels) { return y(volume, (decibels + 60.0) / 66.0); }

		// Shows another parameter's lane, with these points as automationPoint.add takes them, on the automation track.
		void showLane(const Json& target, const Json& added)
		{
			const Json shown = app.call("automationLane.add", {{"track", track}, {"target", target}}).at("lane");
			app.call("automationPoint.add", {{"lane", shown.at("id")}, {"points", added}});
			settle(shown.at("id"));
			display.setAutomationTarget(lane, shown.at("target"));
			app.shell().step(std::chrono::milliseconds(0));
			volume = shown.at("id");
			lane = volume.get<uint64_t>();
			REQUIRE(display.laneAutomation().at(1) == lane);
		}

		// Selects the range of these seconds.
		void selectRange(double from, double to)
		{
			display.setTool(ui::Tool::RangeSelection);
			display.setAutomationRange(ui::AutomationRange{lane, std::llround(from * 48000), std::llround(to * 48000)});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Drags the editor's upper left or right corner up by 60 dp, 19.8 dB.
		void tilt(bool left)
		{
			const std::array<int, 4> box = editor();
			const int corner = left ? box[0] + 3 : box[2] - 3;
			drag(corner, box[1] + 1, corner, box[1] - 59);
		}

		// The dB that a volume or send level lane plays, whose ramps are straight in gain.
		double played(double seconds)
		{
			std::vector<engine::RenderAutomationPoint> gains;
			const Json shown = Automation::lane(volume);
			for (const Json& point : shown.at("points"))
			{
				engine::RenderAutomationPoint gain{
					point.at("position").get<int64_t>(), engine::volumeGain(point.at("value").get<double>())};
				if (point.at("shape") == "step")
					gain.shape = engine::AutomationShape::Step;
				else if (point.at("shape") == "curve")
					gain.shape = engine::AutomationShape::Curve;
				gain.curve = point.value("curve", 0.0);
				gains.push_back(gain);
			}
			return 20.0 * std::log10(engine::automationValue(gains, std::llround(seconds * 48000.0)));
		}

		// The lane's points as seconds and dB, or its trim curve's, once there are count of them.
		std::vector<std::pair<double, double>> points(size_t count, const char* curve = "points")
		{
			REQUIRE(app.waitUntil([&] { return Automation::lane(volume).at(curve).size() == count; }));
			settle(volume);
			app.shell().step(std::chrono::milliseconds(0));
			std::vector<std::pair<double, double>> found;
			const Json shown = Automation::lane(volume);
			for (const Json& point : shown.at(curve))
				found.emplace_back(point.at("position").get<double>() / 48000.0, point.at("value").get<double>());
			return found;
		}

		// Waits for the engine to have taken a gesture that keeps the number of points.
		void edited(const Json& before)
		{
			REQUIRE(app.waitUntil([&] { return Automation::lane(volume).at("points") != before; }));
			settle(volume);
			app.shell().step(std::chrono::milliseconds(0));
		}

		size_t steps() { return app.call("history.get").at("steps").size(); }

		// The automation event editor's box: left, top, right, bottom.
		std::array<int, 4> editor()
		{
			REQUIRE(app.waitUntil([&] { return hasClass(elements(app, ".automation-editor").at(0), "shown"); }));
			const Json found = elements(app, ".automation-editor").at(0).at("box");
			const int left = found.at("x").get<int>();
			const int top = found.at("y").get<int>();
			return {left, top, left + found.at("width").get<int>(), top + found.at("height").get<int>()};
		}

		Json volume;
		uint64_t lane;
	};

	void checkPoints(const std::vector<std::pair<double, double>>& points,
		const std::vector<std::pair<double, double>>& expected, double decibels = 0.4)
	{
		REQUIRE(points.size() == expected.size());
		for (size_t i = 0; i < points.size(); ++i)
		{
			INFO("point " << i);
			CHECK(points[i].first == Approx(expected[i].first).margin(0.03));
			CHECK(points[i].second == Approx(expected[i].second).margin(decibels));
		}
	}
}

TEST_CASE("a range selected on an automation track is deleted, and with virgin territory becomes a gap", "[ui]")
{
	TallVolume f({{1.0, -27.0}, {3.0, -27.0}});
	f.display.setTool(ui::Tool::RangeSelection);
	f.drag(f.x(1.5), f.yOf(-10.0), f.x(2.5), f.yOf(-40.0));
	REQUIRE(f.display.automationRange());
	const auto range = f.display.automationRange().value_or(ui::AutomationRange{});
	CHECK(range.lane == f.lane);
	CHECK(static_cast<double>(range.start) / 48000.0 == Approx(1.5).margin(0.03));
	CHECK(static_cast<double>(range.end) / 48000.0 == Approx(2.5).margin(0.03));
	CHECK(elements(f.app, ".event-display").at(0).at("attributes").value("automation-range", "") ==
		f.volume.dump() + " " + std::to_string(range.start) + " " + std::to_string(range.end));
	// It shows over its automation track only, and is no range of the track.
	CHECK_FALSE(f.display.range());
	const Json shown = elements(f.app, ".range-selection").at(0);
	CHECK(hasClass(shown, "shown"));
	CHECK(shown.at("box").at("y") == f.box(f.volume).at("y"));
	CHECK(shown.at("box").at("height") == f.box(f.volume).at("height"));

	// Delete takes the curve out: with initial values the value holds over the range.
	const size_t steps = f.steps();
	f.app.keys().run("edit.delete", Json::object(), f.app.main(), nullptr);
	checkPoints(f.points(4), {{1.0, -27.0}, {1.5, -27.0}, {2.5, -27.0}, {3.0, -27.0}});
	CHECK(f.steps() == steps + 1);
	f.app.call("history.undo");
	f.points(2);

	// With virgin territory it leaves a gap (reference manual p. 881).
	f.app.call("automation.set", {{"virginTerritory", true}});
	f.app.keys().run("edit.delete", Json::object(), f.app.main(), nullptr);
	f.points(4);
	const Json points = f.Automation::lane(f.volume).at("points");
	CHECK(points[1].value("terminator", false));
	CHECK_FALSE(points[2].value("terminator", false));
	CHECK(f.display.automationRange()); // it stays, as a range after an edit

	// Another selection ends it: a click with the tool, events, a range on tracks, and another tool, which selects its
	// points instead.
	f.clickAt(f.x(4.0), f.yOf(-10.0));
	CHECK_FALSE(f.display.automationRange());
	const auto select = [&]
	{
		f.display.setTool(ui::Tool::RangeSelection);
		f.drag(f.x(2.8), f.yOf(-10.0), f.x(3.2), f.yOf(-10.0));
		REQUIRE(f.display.automationRange());
	};
	select();
	f.display.setRange(ui::RangeSelection{0, 48000, {f.track}});
	CHECK_FALSE(f.display.automationRange());
	select();
	CHECK_FALSE(f.display.range());
	f.display.setTool(ui::Tool::ObjectSelection);
	CHECK_FALSE(f.display.automationRange());
	CHECK(f.display.selectedPoints().at(f.lane) == std::set<uint64_t>{points[3].at("id").get<uint64_t>()});
	select();
	f.display.showAutomation(f.track, false);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(f.display.automationRange());
}

TEST_CASE("the automation event editor edits a selected range with points added at its edges", "[ui]")
{
	TallVolume f({{1.0, -27.0}, {2.0, -20.0}, {3.0, -27.0}, {4.0, -27.0}, {5.0, -27.0}});
	f.display.setTool(ui::Tool::RangeSelection);
	f.drag(f.x(3.5), f.yOf(-50.0), f.x(4.5), f.yOf(-50.0));
	const size_t steps = f.steps();

	// Its top border off the controls moves the curve in the range up by 60 dp, about 20 dB, in one undo step, and the
	// curve outside stays (reference manual pp. 876-877).
	std::array<int, 4> box = f.editor();
	CHECK(box[0] == Approx(f.x(3.5)).margin(1));
	CHECK(box[2] == Approx(f.x(4.5)).margin(1));
	const int third = box[0] + ((box[2] - box[0]) / 3);
	f.drag(third, box[1] + 1, third, box[1] - 59);
	checkPoints(f.points(9),
		{{1.0, -27.0}, {2.0, -20.0}, {3.0, -27.0}, {3.5, -27.0}, {3.5, -7.2}, {4.0, -7.2}, {4.5, -7.2}, {4.5, -27.0},
			{5.0, -27.0}});
	CHECK(f.steps() == steps + 1);
	f.app.call("history.undo");
	f.points(5);

	// Tilt Right leaves the left edge, which needs no second point.
	box = f.editor();
	f.drag(box[2] - 3, box[1] + 1, box[2] - 3, box[1] - 59);
	checkPoints(f.points(8),
		{{1.0, -27.0}, {2.0, -20.0}, {3.0, -27.0}, {3.5, -27.0}, {4.0, -17.1}, {4.5, -7.2}, {4.5, -27.0},
			{5.0, -27.0}});
	f.app.call("history.undo");
	f.points(5);

	// The bottom border has no Stretch with a range: a drag there selects another one.
	box = f.editor();
	const size_t undone = f.steps(); // with the steps to redo
	f.drag(third, box[3] - 1, third + 20, box[3] - 1);
	const auto another = f.display.automationRange().value_or(ui::AutomationRange{});
	CHECK(static_cast<double>(another.end - another.start) / 48000.0 ==
		Approx(20.0 * f.display.view().scale).margin(0.02));
	CHECK(f.steps() == undone);

	// From point to point, the points there stand at the edges.
	f.drag(f.x(1.0) - 40, f.yOf(-50.0), f.x(1.0) - 20, f.yOf(-50.0));
	f.display.setAutomationRange(ui::AutomationRange{f.lane, 96000, 144000});
	box = f.editor();
	f.drag(box[0] + 3, box[1] + 1, box[0] + 3, box[1] + 31); // Tilt Left
	checkPoints(f.points(6), {{1.0, -27.0}, {2.0, -20.0}, {2.0, -29.9}, {3.0, -27.0}, {4.0, -27.0}, {5.0, -27.0}});
}

TEST_CASE("a range of an automation track that ends in a gap edits what of the curve is in it", "[ui]")
{
	TallVolume f({{1.0, -27.0}, {4.0, -27.0}});
	const Json first = f.Automation::lane(f.volume).at("points")[0];
	f.app.call("automationPoint.add",
		{{"lane", f.volume}, {"points", {{{"position", 96000}, {"value", -27.0}, {"terminator", true}}}}});
	f.points(3);
	f.display.setTool(ui::Tool::RangeSelection);
	f.drag(f.x(1.5), f.yOf(-50.0), f.x(3.0), f.yOf(-50.0));
	const std::array<int, 4> box = f.editor();
	const int third = box[0] + ((box[2] - box[0]) / 3);
	f.drag(third, box[1] + 1, third, box[1] - 29);
	checkPoints(f.points(5), {{1.0, -27.0}, {1.5, -27.0}, {1.5, -17.1}, {2.0, -17.1}, {4.0, -27.0}});
	CHECK(f.Automation::lane(f.volume).at("points")[3].value("terminator", false));
}

TEST_CASE("the automation event editor compresses with Alt and scales around its and the lane's centre", "[ui]")
{
	TallVolume f({{1.0, -40.0}, {2.0, -20.0}, {3.0, -40.0}});
	f.clickAt(f.x(1.0), f.yOf(-40.0));
	f.clickAt(f.x(2.0), f.yOf(-20.0), {"ctrl"});
	f.clickAt(f.x(3.0), f.yOf(-40.0), {"ctrl"});
	const auto undo = [&]
	{
		const Json now = f.Automation::lane(f.volume).at("points");
		f.app.call("history.undo");
		f.edited(now);
	};
	const Json before = f.Automation::lane(f.volume).at("points");

	// Alt on the upper left corner compresses the left half in time, on the upper right corner the right one
	// (reference manual p. 876).
	std::array<int, 4> box = f.editor();
	const int half = f.x(1.5) - f.x(1.0);
	f.drag(box[0] + 3, box[1] + 1, box[0] + 3 + half, box[1] + 1, {"alt"});
	f.edited(before);
	checkPoints(f.points(3), {{1.5, -40.0}, {2.0, -20.0}, {3.0, -40.0}});
	undo();
	box = f.editor();
	f.drag(box[2] - 3, box[1] + 1, box[2] - 3 - half, box[1] + 1, {"alt"});
	f.edited(before);
	checkPoints(f.points(3), {{1.0, -40.0}, {2.0, -20.0}, {2.5, -40.0}});
	undo();

	// The right border's middle scales around the lane's centre, -27 dB: up by 21 dp, 7 dB, the top point to -13 dB.
	// With Alt around the points' own centre, -30 dB, where both ends move alike.
	box = f.editor();
	const int middle = (box[1] + box[3]) / 2;
	f.drag(box[2] - 1, middle, box[2] - 1, middle - 21);
	f.edited(before);
	const double scale = 27.0 / 20.0;
	checkPoints(
		f.points(3), {{1.0, -27.0 - (13.0 * scale)}, {2.0, -27.0 + (7.0 * scale)}, {3.0, -27.0 - (13.0 * scale)}}, 0.6);
	undo();
	box = f.editor();
	f.drag(box[2] - 1, middle, box[2] - 1, middle - 21, {"alt"});
	f.edited(before);
	checkPoints(f.points(3), {{1.0, -43.5}, {2.0, -16.5}, {3.0, -43.5}}, 0.6);
}

TEST_CASE("the handle at the top of an automation track scales a segment vertically without selecting it", "[ui]")
{
	TallVolume f({{1.0, -40.0}, {3.0, -20.0}, {5.0, -30.0}});
	const int top = f.box(f.volume).at("y").get<int>() + 2;
	const auto handle = [&] { return hasClass(elements(f.app, ".automation-scale").at(0), "shown"); };

	// The handle shows with the mouse at the lane's top border over the segment (reference manual p. 877).
	f.hover(f.x(1.5), f.yOf(-10.0));
	CHECK_FALSE(handle());
	f.hover(f.x(1.5), top);
	CHECK(handle());
	f.hover(f.x(0.5), top); // before the first point
	CHECK_FALSE(handle());
	f.hover(f.x(2.0), top);
	REQUIRE(handle());
	const Json box = elements(f.app, ".automation-scale").at(0).at("box");
	CHECK(box.at("x").get<int>() + (box.at("width").get<int>() / 2) == Approx(f.x(2.0)).margin(1));

	// A drag up by 30 dp, 9.9 dB, scales the segment from its lower point, in one undo step.
	const Json before = f.Automation::lane(f.volume).at("points");
	const size_t steps = f.steps();
	f.drag(f.x(2.0), top, f.x(2.0), top - 30);
	f.edited(before);
	checkPoints(f.points(3), {{1.0, -40.0}, {3.0, -10.1}, {5.0, -30.0}});
	CHECK(f.steps() == steps + 1);
	CHECK(f.display.selectedPoints().empty());

	// A click there still adds a point.
	f.clickAt(f.x(4.0), top);
	CHECK(f.points(4)[2].second > 4.0);

	// None on a step, and with another tool.
	f.app.call(
		"automationPoint.set", {{"lane", f.volume}, {"points", {{{"id", before[0].at("id")}, {"shape", "step"}}}}});
	f.settle(f.volume);
	f.hover(f.x(2.0), top);
	CHECK_FALSE(handle());
	f.hover(f.x(3.5), top);
	CHECK(handle());
	f.display.setTool(ui::Tool::Draw);
	f.hover(f.x(3.5) + 1, top);
	CHECK_FALSE(handle());
}

TEST_CASE("Alt and a drag with the object selection tool draws automation", "[ui]")
{
	TallVolume f({{5.0, -40.0}});
	f.drag(f.x(1.0), f.yOf(-10.0), f.x(2.0), f.yOf(-40.0), {"alt"});
	checkPoints(f.points(3), {{1.0, -10.0}, {2.0, -40.0}, {5.0, -40.0}}, 0.7);
	CHECK(f.display.selectedPoints().empty());
}

TEST_CASE("Shift sets the line tool's period in multiples of the grid", "[ui]")
{
	TallVolume f({});
	f.display.setTool(ui::Tool::Line);
	f.display.setLineMode(ui::LineMode::Square);
	const double from = 1.0;
	const double to = 3.0;
	f.drag(f.x(from), f.yOf(-40.0), f.x(to), f.yOf(-10.0));
	REQUIRE(f.app.waitUntil([&] { return !f.lanes().at(0).at("points").empty(); }));
	f.settle(f.volume);
	const Json grid = f.lanes().at(0).at("points");
	REQUIRE(grid.size() > 5); // half a period of the grid each
	const double period = (grid[2].at("position").get<double>() - grid[0].at("position").get<double>()) / 48000.0;
	REQUIRE(period < 1.1);

	// With Shift the whole drag is one period: up half way along it.
	f.drag(f.x(from), f.yOf(-40.0), f.x(to), f.yOf(-10.0), {"shift"});
	checkPoints(f.points(3), {{1.0, -40.0}, {2.0, -10.0}, {3.0, -10.0}});
}

TEST_CASE("a selection with unselected automation points in it stops at the other points", "[ui]")
{
	TallVolume f({{1.0, -40.0}, {2.0, -40.0}, {3.0, -40.0}, {5.0, -40.0}});
	f.clickAt(f.x(1.0), f.yOf(-40.0));
	f.clickAt(f.x(3.0), f.yOf(-40.0), {"ctrl"});
	const Json before = f.Automation::lane(f.volume).at("points");
	// Rightwards the first point comes to the second (reference manual p. 878), and leftwards the third does.
	f.drag(f.x(3.0), f.yOf(-40.0), f.x(4.5), f.yOf(-40.0), {"ctrl"});
	f.edited(before);
	checkPoints(f.points(4), {{2.0, -40.0}, {2.0, -40.0}, {4.0, -40.0}, {5.0, -40.0}});
	f.app.call("history.undo");
	checkPoints(f.points(4), {{1.0, -40.0}, {2.0, -40.0}, {3.0, -40.0}, {5.0, -40.0}});
	f.drag(f.x(3.0), f.yOf(-40.0), f.x(1.5), f.yOf(-40.0), {"ctrl"});
	f.edited(before);
	checkPoints(f.points(4), {{0.0, -40.0}, {2.0, -40.0}, {2.0, -40.0}, {5.0, -40.0}});
	f.app.call("history.undo");
	checkPoints(f.points(4), {{1.0, -40.0}, {2.0, -40.0}, {3.0, -40.0}, {5.0, -40.0}});

	// With the one between selected too it goes past, replacing the last point.
	f.clickAt(f.x(2.0), f.yOf(-40.0), {"ctrl"});
	f.drag(f.x(3.0), f.yOf(-40.0), f.x(5.5), f.yOf(-40.0), {"ctrl"});
	checkPoints(f.points(3), {{3.5, -40.0}, {4.5, -40.0}, {5.5, -40.0}});
}

TEST_CASE("an automation track has a height of its own, dragged at its row's lower edge in the track list", "[ui]")
{
	Automation f;
	const Json unadded = f.showVolume();
	const Json row = elements(f.app, ".automation-row").at(0).at("box");
	const int x = row.at("x").get<int>() + 5;
	const int bottom = row.at("y").get<int>() + row.at("height").get<int>() - 2;
	const double trackHeight = f.display.trackHeight(f.track);
	f.drag(x, bottom, x, bottom + 60);
	CHECK(f.display.automationHeight(unadded.get<uint64_t>()) == ui::g_trackHeight + 60.0);
	CHECK(f.box(unadded).at("height").get<int>() == 100);
	CHECK(elements(f.app, ".automation-row").at(0).at("box").at("height").get<int>() == 100);
	CHECK(f.display.trackHeight(f.track) == trackHeight);
	CHECK(f.app.call("history.get").at("steps").size() == 2); // the fixture's; the height is no undo step

	// It stays when the first point adds the lane, and when the automation track shows another parameter.
	f.display.setTool(ui::Tool::Draw);
	f.clickAt(f.x(1.0), f.y(unadded, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == 1 && !f.lanes().at(0).at("points").empty(); }));
	const Json added = f.lanes().at(0).at("id");
	f.settle(added);
	REQUIRE(f.app.waitUntil([&] { return f.display.laneAutomation()[1] == added.get<uint64_t>(); }));
	CHECK(f.box(added).at("height").get<int>() == 100);
	f.display.setAutomationTarget(added.get<uint64_t>(), {{"type", "pan"}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.box(f.display.laneAutomation()[1]).at("height").get<int>() == 100);

	// Not lower than the lowest track.
	const Json now = elements(f.app, ".automation-row").at(0).at("box");
	const int lower = now.at("y").get<int>() + now.at("height").get<int>() - 2;
	f.drag(x, lower, x, lower - 95);
	CHECK(f.display.automationHeight(f.display.laneAutomation()[1]) == ui::g_minTrackHeight);

	// A new project starts anew, also a track and lane with the old ones' ids.
	f.app.call("project.new");
	REQUIRE(f.app.waitUntil([&] { return f.display.laneAutomation().empty(); }));
	CHECK(f.display.automationHeight(added.get<uint64_t>()) == ui::g_trackHeight);
}

TEST_CASE("an automation track without a height of its own keeps the default with a lane that had one", "[ui]")
{
	Automation f;
	const Json volume = f.show();
	const Json pan = f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "pan"}}}}).at("lane");
	f.settle(pan.at("id"));
	const auto lane = pan.at("id").get<uint64_t>();
	f.display.setAutomationHeight(lane, 100.0);
	f.display.setAutomationTarget(volume.get<uint64_t>(), pan.at("target"));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.display.laneAutomation().at(1) == lane);
	CHECK(f.display.automationHeight(lane) == ui::g_trackHeight);
	CHECK(f.box(pan.at("id")).at("height").get<int>() == static_cast<int>(ui::g_trackHeight));
}

TEST_CASE("a press on the automation track above a range's is that one's, not the event editor's", "[ui]")
{
	TallVolume f({{1.0, -27.0}, {3.0, -10.0}});
	const Json pan = f.app.call("automationLane.add", {{"track", f.track}, {"target", {{"type", "pan"}}}}).at("lane");
	f.app.call("automationPoint.add",
		{{"lane", pan.at("id")},
			{"points", {{{"position", 48000}, {"value", 0.95}}, {{"position", 144000}, {"value", 0.95}}}}});
	f.settle(pan.at("id"));
	f.click(".automation-row .automation-append");
	REQUIRE(f.app.waitUntil([&] { return f.display.laneAutomation().size() == 3; }));
	const auto lane = pan.at("id").get<uint64_t>();
	REQUIRE(f.display.laneAutomation()[2] == lane);
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setAutomationRange(ui::AutomationRange{lane, 72000, 120000});
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::array<int, 4> box = f.editor();
	const int top = f.box(pan.at("id")).at("y").get<int>();
	REQUIRE(box[1] == Approx(top).margin(1)); // cut off there
	const Json volume = f.Automation::lane(f.volume);
	const size_t steps = f.steps();

	// Below the top the border is the editor's, above it a new range starts on the lane there.
	const int third = box[0] + ((box[2] - box[0]) / 3);
	f.drag(third, top - 3, third + 20, top - 33);
	CHECK(f.steps() == steps);
	CHECK(f.Automation::lane(f.volume) == volume);
	CHECK(f.display.automationRange().value_or(ui::AutomationRange{}).lane == f.lane);
	f.display.setAutomationRange(ui::AutomationRange{lane, 72000, 120000});
	f.app.shell().step(std::chrono::milliseconds(0));
	f.drag(third, top + 3, third, top + 13);
	REQUIRE(f.app.waitUntil([&] { return f.Automation::lane(pan.at("id")).at("points").size() == 6; }));
	CHECK(f.Automation::lane(f.volume) == volume);
}

TEST_CASE("the curve outside an edited automation range keeps its values on ramps and bent segments", "[ui]")
{
	const auto [target, curve] = GENERATE(std::pair<std::string, double>{"volume", 0.0},
		std::pair<std::string, double>{"volume", 0.5}, std::pair<std::string, double>{"sendLevel", -0.8});
	CAPTURE(target, curve);
	const char* shape = curve == 0.0 ? "linear" : "curve";
	Json points = Json::array({{{"position", 48000}, {"value", -50.0}, {"shape", shape}},
		{{"position", 5 * 48000}, {"value", 0.0}, {"shape", shape}},
		{{"position", 7 * 48000}, {"value", -30.0}, {"shape", shape}}});
	if (curve != 0.0)
		for (Json& point : points)
			point["curve"] = curve;
	TallVolume f({});
	if (target == "volume")
	{
		f.app.call("automationPoint.add", {{"lane", f.volume}, {"points", points}});
		f.settle(f.volume);
		f.app.shell().step(std::chrono::milliseconds(0));
	}
	else
	{
		f.showLane({{"type", "sendLevel"}, {"number", 1}}, points);
	}
	const size_t steps = f.steps();
	for (const double rangeEnd : {3.0, 6.0}) // in the first segment and in the next one
	{
		CAPTURE(rangeEnd);
		std::vector<double> times;
		for (int i = 0; i <= 48; ++i)
			if (const double at = 1.0 + (i / 8.0); at < 2.0 || at > rangeEnd)
				times.push_back(at);
		std::vector<double> before;
		before.reserve(times.size());
		for (const double at : times)
			before.push_back(f.played(at));
		const Json was = f.Automation::lane(f.volume).at("points");
		const double inside = f.played(2.5);

		// The top border moves the range down by 30 dp; the preview has the bend of the part before the range too.
		f.selectRange(2.0, rangeEnd);
		const std::array<int, 4> box = f.editor();
		const int third = box[0] + ((box[2] - box[0]) / 3);
		const ui::Target press{"", 0, ui::Point{third, box[1] + 1}};
		const ui::Target to{"", 0, ui::Point{third, box[1] + 31}};
		f.app.ui().press(std::nullopt, press, ui::MouseButton::Left);
		f.app.ui().move(std::nullopt, to);
		f.app.shell().step(std::chrono::milliseconds(0));
		CHECK(f.curve("automation-curve", f.volume).at(0).curve == Approx(curve / 4.0));
		f.app.ui().release(std::nullopt, to, ui::MouseButton::Left);
		f.edited(was);
		CHECK(f.steps() == steps + 1);
		CHECK(f.played(2.5) < inside - 3.0);
		for (size_t i = 0; i < times.size(); ++i)
		{
			INFO("at " << times[i]);
			CHECK(f.played(times[i]) == Approx(before[i]).margin(0.01));
		}
		f.app.call("history.undo");
		REQUIRE(f.app.waitUntil([&] { return f.Automation::lane(f.volume).at("points") == was; }));
		f.settle(f.volume);
		f.app.shell().step(std::chrono::milliseconds(0));
	}
}

TEST_CASE("a range before an automation lane's first point tilts", "[ui]")
{
	TallVolume f({{4.0, -27.0}});
	const auto undo = [&]
	{
		f.app.call("history.undo");
		f.points(1);
	};
	f.selectRange(1.0, 2.0);
	f.tilt(false);
	checkPoints(f.points(4), {{1.0, -27.0}, {2.0, -7.2}, {2.0, -27.0}, {4.0, -27.0}});
	CHECK(f.Automation::lane(f.volume).at("points")[0].at("shape") == "linear");
	undo();
	f.tilt(true);
	checkPoints(f.points(4), {{1.0, -27.0}, {1.0, -7.2}, {2.0, -27.0}, {4.0, -27.0}});
	CHECK(f.Automation::lane(f.volume).at("points")[1].at("shape") == "linear");
	undo();

	// With the first point in the range.
	f.selectRange(3.0, 5.0);
	f.tilt(true);
	checkPoints(f.points(4), {{3.0, -27.0}, {3.0, -7.2}, {4.0, -17.1}, {5.0, -27.0}});
	CHECK(f.Automation::lane(f.volume).at("points")[1].at("shape") == "linear");
}

TEST_CASE("an automation range tilts where step points hold the curve level", "[ui]")
{
	TallVolume f({});
	const auto set = [&](const Json& points)
	{
		Json old = Json::array();
		const Json lane = f.Automation::lane(f.volume);
		for (const Json& point : lane.at("points"))
			old.push_back(point.at("id"));
		if (!old.empty())
			f.app.call("automationPoint.remove", {{"lane", f.volume}, {"points", old}});
		f.app.call("automationPoint.add", {{"lane", f.volume}, {"points", points}});
		f.points(points.size());
	};
	const auto shape = [&](size_t point) { return f.Automation::lane(f.volume).at("points")[point].at("shape"); };
	const auto step = [](double seconds, double value) -> Json
	{ return {{"position", std::llround(seconds * 48000.0)}, {"value", value}, {"shape", "step"}}; };

	SECTION("from a step point at the project's start")
	{
		const Json points = Json::array({step(0.0, -27.0), step(4.0, -27.0)});
		set(points);
		f.selectRange(0.0, 2.0);
		f.tilt(false);
		checkPoints(f.points(4), {{0.0, -27.0}, {2.0, -7.2}, {2.0, -27.0}, {4.0, -27.0}});
		CHECK(shape(0) == "linear");
		CHECK(shape(2) == "step");
		set(points);
		f.tilt(true);
		checkPoints(f.points(3), {{0.0, -7.2}, {2.0, -27.0}, {4.0, -27.0}});
		CHECK(shape(0) == "linear");
	}
	SECTION("right after a range that was tilted before the first point")
	{
		set(Json::array({step(4.0, -27.0)}));
		f.selectRange(1.0, 2.0);
		f.tilt(false);
		f.points(4);
		f.selectRange(2.0, 3.0);
		f.tilt(false);
		checkPoints(f.points(6), {{1.0, -27.0}, {2.0, -7.2}, {2.0, -27.0}, {3.0, -7.2}, {3.0, -27.0}, {4.0, -27.0}});
		CHECK(shape(2) == "linear");
		CHECK(shape(4) == "step");
		f.app.call("history.undo");
		f.points(4);
		f.tilt(true);
		checkPoints(f.points(5), {{1.0, -27.0}, {2.0, -7.2}, {2.0, -7.2}, {3.0, -27.0}, {4.0, -27.0}});
		CHECK(shape(2) == "linear");
	}
	SECTION("over a last point that is a step")
	{
		const Json points = Json::array({step(1.0, -27.0), step(3.0, -27.0)});
		set(points);
		f.selectRange(2.0, 5.0);
		f.tilt(false);
		checkPoints(f.points(5), {{1.0, -27.0}, {2.0, -27.0}, {3.0, -20.4}, {5.0, -7.2}, {5.0, -27.0}});
		CHECK(shape(0) == "step"); // outside the range
		CHECK(shape(1) == "linear");
		CHECK(shape(2) == "linear");
		set(points);
		f.tilt(true);
		checkPoints(f.points(5), {{1.0, -27.0}, {2.0, -27.0}, {2.0, -7.2}, {3.0, -13.8}, {5.0, -27.0}});
		CHECK(shape(2) == "linear");
		CHECK(shape(3) == "linear");
	}
	SECTION("a step between different values stays one")
	{
		set(Json::array({step(1.0, -40.0), step(3.0, -27.0)}));
		f.selectRange(1.0, 3.0);
		f.tilt(false);
		checkPoints(f.points(3), {{1.0, -40.0}, {3.0, -7.2}, {3.0, -27.0}});
		CHECK(shape(0) == "step");
	}
}

TEST_CASE("a range of a trim curve tilts from the 0 dB before its first point", "[ui]")
{
	TallVolume f({{1.0, -27.0}});
	f.app.call("automation.set", {{"trim", true}});
	REQUIRE(f.app.waitUntil([&] { return f.display.editsTrim(f.lane); }));
	const auto trim = [&](const std::vector<std::pair<double, double>>& points)
	{
		Json list = Json::array();
		for (const auto& [seconds, value] : points)
			list.push_back({{"position", std::llround(seconds * 48000.0)}, {"value", value}});
		f.app.call("automationLane.set", {{"lane", f.volume}, {"trim", list}});
		f.settle(f.volume);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto shape = [&](size_t point) { return f.Automation::lane(f.volume).at("trim")[point].at("shape"); };

	// Without points.
	f.selectRange(1.0, 2.0);
	f.tilt(false);
	checkPoints(f.points(3, "trim"), {{1.0, 0.0}, {2.0, 19.8}, {2.0, 0.0}});
	CHECK(shape(0) == "linear");
	trim({});
	f.tilt(true);
	checkPoints(f.points(3, "trim"), {{1.0, 0.0}, {1.0, 19.8}, {2.0, 0.0}});
	CHECK(shape(1) == "linear");

	// Before the first point, to which the trim curve stays at 0.
	trim({{4.0, 10.0}});
	f.tilt(false);
	checkPoints(f.points(4, "trim"), {{1.0, 0.0}, {2.0, 19.8}, {2.0, 0.0}, {4.0, 10.0}});
	CHECK(shape(0) == "linear");
	CHECK(shape(2) == "step");

	// With the first point in the range, and at its end: the jump from 0 stays.
	trim({{2.0, 10.0}});
	f.selectRange(1.0, 3.0);
	f.tilt(true);
	checkPoints(f.points(5, "trim"), {{1.0, 0.0}, {1.0, 19.8}, {2.0, 9.9}, {2.0, 19.9}, {3.0, 10.0}});
	CHECK(shape(1) == "linear");
	trim({{2.0, 10.0}});
	f.selectRange(1.0, 2.0);
	f.tilt(true);
	checkPoints(f.points(4, "trim"), {{1.0, 0.0}, {1.0, 19.8}, {2.0, 0.0}, {2.0, 10.0}});

	// From the step point at the project's start that dragging the whole trim curve adds.
	f.app.call("automationLane.set",
		{{"lane", f.volume},
			{"trim",
				{{{"position", 0}, {"value", 5.0}, {"shape", "step"}}, {{"position", 4 * 48000}, {"value", 5.0}}}}});
	f.points(2, "trim");
	f.selectRange(0.0, 2.0);
	f.tilt(false);
	checkPoints(f.points(4, "trim"), {{0.0, 5.0}, {2.0, 24.8}, {2.0, 5.0}, {4.0, 5.0}});
	CHECK(shape(0) == "linear");
}

TEST_CASE(
	"a selection with unselected automation points in it stops before one that would play on its other side", "[ui]")
{
	const bool musical = GENERATE(false, true);
	const bool leftwards = GENERATE(true, false);
	CAPTURE(musical, leftwards);
	TallVolume f({});
	int64_t second = 48000;
	if (musical)
	{
		f.app.call("track.set", {{"track", f.track}, {"timeBase", "musical"}});
		second = 2 * time::g_ticksPerQuarter; // at 120 bpm
	}
	// The outer points come first, or the one between them, so that the ids are the other way round than the points
	// where the moved one gets to it.
	const auto add = [&](double seconds)
	{
		f.app.call("automationPoint.add",
			{{"lane", f.volume},
				{"points", {{{"position", std::llround(seconds * static_cast<double>(second))}, {"value", -40.0}}}}});
	};
	for (const double at : leftwards ? std::vector<double>{1.5, 3.0, 2.0} : std::vector<double>{2.5, 1.5, 3.0})
		add(at);
	f.settle(f.volume);
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json before = f.Automation::lane(f.volume).at("points");
	f.clickAt(f.x(1.5), f.yOf(-40.0));
	f.clickAt(f.x(3.0), f.yOf(-40.0), {"ctrl"});
	f.drag(f.x(3.0), f.yOf(-40.0), f.x(leftwards ? 1.6 : 4.9), f.yOf(-40.0), {"ctrl"});
	f.edited(before);
	const Json after = f.Automation::lane(f.volume).at("points");
	REQUIRE(after.size() == 3);
	for (size_t i = 0; i < 3; ++i)
		CHECK(after[i].at("id") == before[i].at("id"));
	CHECK(after[1].at("position") == before[1].at("position"));
	const auto between = before[1].at("position").get<int64_t>();
	if (leftwards)
		CHECK(after[2].at("position") == between + 1);
	else
		CHECK(after[0].at("position") == between - 1);
}

TEST_CASE("Cut and Copy take the points in a range of an automation track, and Cut its curve as Delete does", "[ui]")
{
	TallVolume f({{1.0, -27.0}, {2.0, -20.0}, {3.0, -27.0}, {6.0, -27.0}});
	const auto run = [&](const char* command)
	{
		f.app.keys().run(command, Json::object(), f.app.main(), nullptr);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto canRun = [&](const char* command) { return f.app.keys().canRun(command, f.app.main(), nullptr); };

	// Without points in it there is nothing to take.
	f.selectRange(4.0, 5.0);
	CHECK_FALSE(canRun("edit.cut"));
	CHECK_FALSE(canRun("edit.copy"));

	// Points selected end the range, and the range ends them, so that only one of them is what the commands take.
	f.display.selectPoints({{f.lane, {f.Automation::lane(f.volume).at("points")[0].at("id").get<uint64_t>()}}});
	CHECK_FALSE(f.display.automationRange());
	f.selectRange(1.5, 2.5);
	CHECK(f.display.selectedPoints().empty());

	const size_t steps = f.steps();
	run("edit.copy");
	REQUIRE(f.app.waitUntil([&] { return canRun("edit.paste"); }));
	CHECK(f.steps() == steps);
	CHECK(f.points(4).size() == 4);
	run("edit.cut");
	const auto cut = f.points(5);
	const std::vector<double> times = {1.0, 1.5, 2.5, 3.0, 6.0};
	for (size_t i = 0; i < times.size(); ++i)
		CHECK(cut[i].first == Approx(times[i]));
	CHECK(f.steps() == steps + 1);
	CHECK(f.display.automationRange()); // it stays, as with Delete

	// Paste puts the point at the project cursor, not into the range, and selects it instead of the range.
	f.app.call("transport.locate", {{"position", 4 * 48000}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.display.cursor() - 4.0) < 1e-6; }));
	run("edit.paste");
	const auto pasted = f.points(6);
	CHECK(pasted[4].first == Approx(4.0));
	CHECK(pasted[4].second == Approx(-20.0));
	REQUIRE(f.app.waitUntil([&] { return !f.display.selectedPoints().empty(); }));
	CHECK_FALSE(f.display.automationRange());
	CHECK(f.steps() == steps + 2);
}

TEST_CASE("Alt copies from inside the automation event editor's box, but at its Alt controls and draws outside", "[ui]")
{
	TallVolume f({{1.0, -40.0}, {2.0, -20.0}, {3.0, -40.0}});
	const auto select = [&]
	{
		std::set<uint64_t> ids;
		const Json shown = f.Automation::lane(f.volume);
		for (size_t i = 0; i < 3; ++i)
			ids.insert(shown.at("points")[i].at("id").get<uint64_t>());
		f.display.selectPoints({{f.lane, ids}});
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto undo = [&]
	{
		f.app.call("history.undo");
		f.points(3);
		select();
	};
	select();
	// Down by 30 of the automation track's own 200 dp, 9.9 dB.
	f.drag(f.x(1.7), f.yOf(-38.0), f.x(5.7), f.yOf(-38.0) + 30, {"alt"});
	checkPoints(f.points(6), {{1.0, -40.0}, {2.0, -20.0}, {3.0, -40.0}, {5.0, -49.9}, {6.0, -29.9}, {7.0, -49.9}});
	undo();
	// The top border's controls without a meaning for Alt copy too, inside the box.
	std::array<int, 4> box = f.editor();
	const int middle = (box[0] + box[2]) / 2;
	f.drag(middle, box[1] + 2, middle + f.x(5.0) - f.x(1.0), box[1] + 2, {"alt"});
	checkPoints(f.points(6), {{1.0, -40.0}, {2.0, -20.0}, {3.0, -40.0}, {5.0, -40.0}, {6.0, -20.0}, {7.0, -40.0}});
	undo();
	// The corner compresses, and outside the box Alt draws.
	const Json before = f.Automation::lane(f.volume).at("points");
	box = f.editor();
	f.drag(box[0] + 3, box[1] + 1, box[0] + 3 + f.x(1.5) - f.x(1.0), box[1] + 1, {"alt"});
	f.edited(before);
	checkPoints(f.points(3), {{1.5, -40.0}, {2.0, -20.0}, {3.0, -40.0}});
	undo();
	f.drag(f.x(4.0), f.yOf(-10.0), f.x(5.0), f.yOf(-40.0), {"alt"});
	checkPoints(f.points(5), {{1.0, -40.0}, {2.0, -20.0}, {3.0, -40.0}, {4.0, -10.0}, {5.0, -40.0}}, 0.7);
}

TEST_CASE("Escape cancels drawing with Alt and a new range on an automation track", "[ui]")
{
	TallVolume f({{1.0, -40.0}, {2.0, -20.0}, {3.0, -40.0}});
	const std::map<uint64_t, std::set<uint64_t>> selection = {
		{f.lane, {f.Automation::lane(f.volume).at("points")[0].at("id").get<uint64_t>()}}};
	f.display.selectPoints(selection);
	const size_t steps = f.steps();
	const auto escape = [&](const std::vector<std::string>& modifiers, const std::function<void()>& during)
	{
		const auto at = [&](double seconds) { return ui::Target{"", 0, ui::Point{f.x(seconds), f.yOf(-10.0)}}; };
		f.app.ui().press(std::nullopt, at(4.0), ui::MouseButton::Left, modifiers);
		f.app.ui().move(std::nullopt, at(5.0), modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
		during();
		f.app.ui().key(std::nullopt, "Escape");
		f.app.ui().release(std::nullopt, at(5.0), ui::MouseButton::Left);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	escape({"alt"},
		[&]
		{
			CHECK(f.display.selectedPoints().empty());
			CHECK(f.curve("automation-curve", f.volume).size() > 3);
		});
	CHECK(f.curve("automation-curve", f.volume).size() == 3);
	CHECK(f.display.selectedPoints() == selection);

	// A new range takes the place of the points or the range before it until then.
	f.display.setTool(ui::Tool::RangeSelection);
	REQUIRE(f.display.selectedPoints() == selection);
	escape({}, [&] { CHECK(f.display.automationRange()); });
	CHECK_FALSE(f.display.automationRange());
	CHECK(f.display.selectedPoints() == selection);
	f.selectRange(1.5, 2.5);
	escape({}, [&] { CHECK(f.display.automationRange().value_or(ui::AutomationRange{}).start > 3 * 48000); });
	const auto range = f.display.automationRange().value_or(ui::AutomationRange{});
	CHECK(range.start == 72000);
	CHECK(range.end == 120000);
	CHECK(f.steps() == steps);
}

TEST_CASE("the automation points of a locked track are cut, pasted and copied with Alt", "[ui]")
{
	// As the other tools edit them: Lock protects the track's events (docs/features/track-lock.md).
	PointClipboard f;
	f.app.call("track.set", {{"track", f.track}, {"lock", true}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json& tracks = f.display.project().at("tracks");
			return std::any_of(tracks.begin(), tracks.end(),
				[&](const Json& each) { return each.at("id") == f.track && each.value("lock", false); });
		}));
	f.select({3});
	f.run("edit.cut");
	REQUIRE(f.app.waitUntil([&] { return f.seconds() == std::vector<double>{1, 2, 3}; }));
	f.cursor(6.0);
	f.run("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return f.seconds() == std::vector<double>{1, 2, 3, 6}; }));
	f.settle(f.volume);
	const int y = f.y(f.volume, 54.0 / 66.0);
	f.drag(f.x(2.0), y, f.x(4.5), y, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return f.seconds().size() == 5; }));
	CHECK(f.seconds()[3] == Approx(4.5).margin(0.05));
}
