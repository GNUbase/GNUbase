// SPDX-License-Identifier: GPL-3.0-or-later
// UI tests of punch points apart from the locators (#2824, reference manual pp. 296, 319): the lock switch and the
// position fields in the transport bar and the transport panel, and the handles in the project window's ruler.
#include "uiapp.h"

#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/eventdisplay.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

using namespace gnubase;
using engine::Json;

namespace
{
	ui::Target at(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	Json element(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		const Json found = app.ui().dom(window, selector, 0).at("elements");
		REQUIRE(found.size() == 1);
		return found[0];
	}

	bool visible(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return element(app, selector, window).at("visible").get<bool>();
	}

	std::string shows(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return element(app, selector, window).value("attributes", Json::object()).value("value", std::string());
	}

	void click(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		app.ui().click(window, at(selector), ui::MouseButton::Left, 1, {});
	}

	void type(test::UiApp& app, const std::string& selector, const std::string& text,
		std::optional<ui::WindowId> window = std::nullopt)
	{
		app.ui().click(window, at(selector), ui::MouseButton::Left, 2, {});
		app.ui().key(window, "Mod+A");
		app.ui().text(window, text);
		app.ui().key(window, "Enter");
	}

	int64_t position(test::UiApp& app, const char* key)
	{
		return app.call("transport.get").at(key).get<int64_t>();
	}

	// The lock switch and the fields, in the transport bar or the transport panel. At 120 BPM and 48 kHz a bar is
	// 96000 samples.
	void checkFields(test::UiApp& app, std::optional<ui::WindowId> window)
	{
		app.call("transport.set", {{"lockPunchToLocators", true}, {"left", 48000}, {"right", 96000}});
		REQUIRE(app.waitUntil([&] { return shows(app, "#left-locator", window) == "0001.03.01.000"; }));
		CHECK(!visible(app, "#punch-in-position", window));
		CHECK(!visible(app, "#punch-out-position", window));

		click(app, "#lock-punch", window);
		REQUIRE(app.waitUntil([&] { return visible(app, "#punch-in-position", window); }));
		CHECK(app.call("transport.get").at("lockPunchToLocators") == false);
		CHECK(shows(app, "#punch-in-position", window) == "0001.03.01.000");
		CHECK(shows(app, "#punch-out-position", window) == "0002.01.01.000");

		type(app, "#punch-in-position", "3.1.1.0", window);
		REQUIRE(app.waitUntil([&] { return position(app, "punchInPosition") == 192000; }));
		type(app, "#punch-out-position", "4.1.1.0", window);
		REQUIRE(app.waitUntil([&] { return position(app, "punchOutPosition") == 288000; }));
		CHECK(position(app, "left") == 48000);
		CHECK(position(app, "right") == 96000);

		// The wheel moves a position by a beat, as the locators'. From a position the display follows, so that the
		// controls have it when the wheel turns.
		app.call("transport.set", {{"punchInPosition", 96000}});
		REQUIRE(app.waitUntil([&] { return shows(app, "#punch-in-position", window) == "0002.01.01.000"; }));
		app.ui().wheel(window, at("#punch-in-position"), 0.0F, -1.0F, {});
		REQUIRE(app.waitUntil([&] { return position(app, "punchInPosition") == 120000; }));

		click(app, "#lock-punch", window);
		REQUIRE(app.waitUntil([&] { return !visible(app, "#punch-in-position", window); }));
		CHECK(position(app, "punchInPosition") == 48000);
	}
}

TEST_CASE("the transport bar unlocks the punch points and takes their positions", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.6F); // all sections fit, also with the position fields
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	app.shell().step(std::chrono::milliseconds(0));
	checkFields(app, std::nullopt);
}

TEST_CASE("the lock switch leaves the transport bar's sections their room at 1280 dp", "[ui]")
{
	// The position fields take none while locked, so Tempo & Time Signature stays shown.
	test::UiApp app({1024, 700});
	app.setDpRatio(0.8F);
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(visible(app, "#lock-punch"));
	CHECK(visible(app, "#signature"));
}

TEST_CASE("the transport panel unlocks the punch points and takes their positions", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.5F);
	app.appUi().showProject();
	app.ui().key(std::nullopt, "F2");
	ui::Window* panel = app.appUi().transportPanel();
	REQUIRE(panel != nullptr);
	checkFields(app, panel->id());
}

TEST_CASE("the ruler's handles move the unlocked punch points", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(1.0F);
	ui::EventDisplay& display = app.appUi().showProject();
	app.call("snap.set", {{"on", false}});
	app.call("transport.set", {{"left", 96000}, {"right", 192000}});
	display.zoomTo(0.0, 8.0);
	CHECK(!visible(app, ".punch-handle.punch-in"));
	CHECK(!visible(app, ".punch-handle.punch-out"));

	app.call("transport.set", {{"lockPunchToLocators", false}});
	REQUIRE(app.waitUntil([&] { return visible(app, ".punch-handle.punch-in"); }));
	CHECK(visible(app, ".punch-handle.punch-out"));
	const double samplesPerPixel = display.view().scale * 48000.0; // at a dp ratio of 1
	const auto drag = [&](const std::string& handle, int pixels)
	{
		const Json box = element(app, handle).at("box");
		const ui::Point from{box.at("x").get<int>() + (box.at("width").get<int>() / 2),
			box.at("y").get<int>() + (box.at("height").get<int>() / 2)};
		app.ui().drag(std::nullopt, {"", 0, from}, {"", 0, ui::Point{from.x + pixels, from.y}});
	};
	const auto moved = [&](const char* key, int64_t to)
	{
		return app.waitUntil(
			[&] { return static_cast<double>(position(app, key)) == Catch::Approx(to).margin(2.0 * samplesPerPixel); });
	};
	drag(".punch-handle.punch-in", 40);
	CHECK(moved("punchInPosition", 96000 + static_cast<int64_t>(40 * samplesPerPixel)));
	drag(".punch-handle.punch-out", -30);
	CHECK(moved("punchOutPosition", 192000 - static_cast<int64_t>(30 * samplesPerPixel)));
	CHECK(position(app, "left") == 96000);
	CHECK(position(app, "right") == 192000);
	CHECK(app.call("transport.get").at("position") == 0); // the drag doesn't locate

	// With snap on a drag lands on the grid, the bar: from just before bar 3, 1.2 bars on, at bar 4 (288000).
	app.call("snap.set", {{"on", true}});
	app.shell().step(std::chrono::milliseconds(0));
	drag(".punch-handle.punch-out", static_cast<int>(1.2 * 96000.0 / samplesPerPixel));
	CHECK(app.waitUntil([&] { return position(app, "punchOutPosition") == 288000; }));

	// The handles follow the punch positions, however they were set, and go with the lock.
	const Json before = element(app, ".punch-handle.punch-in").at("box");
	app.call("transport.set", {{"punchInPosition", 0}});
	REQUIRE(app.waitUntil(
		[&] { return element(app, ".punch-handle.punch-in").at("box").at("x") < before.at("x").get<int>(); }));
	app.call("transport.set", {{"lockPunchToLocators", true}});
	REQUIRE(app.waitUntil([&] { return !visible(app, ".punch-handle.punch-in"); }));
}
