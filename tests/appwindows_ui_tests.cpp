// SPDX-License-Identifier: GPL-3.0-or-later
// The app's top-level windows (ui::Shell, docs/architecture.md, "UI shell"): the size they open at without saved
// bounds, and that opening an editor or a dialog again brings its window to the front. tests/shell_tests.cpp and
// tests/docking_tests.cpp check the sizes on the fake window system with a scaled monitor, and that Shell::raise puts a
// window in front with the focus, restored if it was minimized, which hidden windows can't show.
#include "engine/time/tempomap.h"
#include "ui/automation.h"
#include "ui/displays.h"
#include "ui/eventdisplay.h"
#include "ui/shell.h"
#include "uiapp.h"

#include <RmlUi/Core/Element.h>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	uint64_t addPart(test::UiApp& app)
	{
		// A part of a bar, 2 seconds, on a track of its own.
		const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
		return app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * time::g_ticksPerQuarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	}
}

TEST_CASE("the app's windows without saved bounds open at their size in dp at the UI scale (#2959)", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const uint64_t part = addPart(app);
	app.shell().setUiScale(0.5F); // so that they fit the smallest monitor, the offscreen video driver's
	app.shell().step(std::chrono::milliseconds(0));
	const ui::Display primary = app.shell().displays().front();
	const auto coordinates = [&primary](int dp)
	{ return static_cast<int>(std::lround(static_cast<float>(dp) * primary.scale * 0.5F)); };
	const auto expected = [&](int width, int height)
	{ return ui::centred({coordinates(width), coordinates(height)}, primary).size(); };

	app.appUi().toggleMixer(1);
	const ui::WindowId mixer = app.appUi().mixerWindow(1);
	CHECK(app.shell().bounds(mixer).size() == expected(1400, 560));

	// A mixer window opens wide enough for its toolbar's transport section and every word of its buttons (1400 dp).
	// The controls took 994 dp at their smallest, with words cut off, the right zone's button among them, and at
	// 1000 dp the number field beside the zoom buttons kept 8 dp of room, too narrow to show a value (#191). The
	// boxes ui::Automation shows are in the window's pixels.
	app.shell().step(std::chrono::milliseconds(0));
	const auto elementBox = [&app, mixer](const std::string& selector)
	{ return app.ui().dom(mixer, selector, 0).at("elements").at(0).at("box"); };
	const float ratio = app.shell().find(mixer)->dpRatio();
	const auto dp = [ratio](const Json& bounds, const char* side)
	{ return static_cast<int>(std::lround(static_cast<float>(bounds.at(side).get<int>()) / ratio)); };
	const Json toolbar = elementBox(".mixer-toolbar");
	const Json controls = app.ui().dom(mixer, ".mixer-toolbar > *", 0).at("elements");
	REQUIRE(controls.size() > 10);
	// The toolbar's padding, which the first control starts after.
	const int padding = dp(controls.at(0).at("box"), "x") - dp(toolbar, "x");
	const int left = dp(toolbar, "x") + padding;
	const int right = dp(toolbar, "x") + dp(toolbar, "width") - padding;
	for (const Json& control : controls)
	{
		INFO(control.value("id", control.value("tag", std::string())));
		const Json& each = control.at("box");
		CHECK(dp(each, "x") >= left);
		CHECK(dp(each, "x") + dp(each, "width") <= right);
	}
	// The number field keeps the room its value needs, next to the zoom buttons.
	CHECK(dp(elementBox("#mixer-channel-count"), "width") >= 40);

	const std::size_t before = app.shell().windows().size();
	app.appUi().toggleMarkers();
	REQUIRE(app.shell().windows().size() == before + 1);
	CHECK(app.shell().bounds(app.shell().windows().back()->id()).size() == expected(800, 360));

	app.call("editor.open", {{"editor", "window"}, {"parts", {part}}});
	REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow() != nullptr; }));
	CHECK(app.shell().bounds(app.appUi().editorWindowId()).size() == expected(1000, 600));

	app.appUi().toggleTransportPanel(); // as wide as its sections
	REQUIRE(app.appUi().transportPanel() != nullptr);
	CHECK(app.shell().bounds(app.appUi().transportPanel()->id()).height == coordinates(48));
}

TEST_CASE(
	"opening parts in the editor window again brings it to the front, following the selection doesn't (#2962)", "[ui]")
{
	test::UiApp app({1000, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t first = addPart(app);
	const uint64_t second = addPart(app);
	REQUIRE(app.waitUntil([&] { return display.project().at("midiParts").size() == 2; }));
	app.call("settings.set", {{"key", "editing.doubleClickOpensEditorIn"}, {"value", "window"}});
	app.shell().step(std::chrono::milliseconds(0));
	const auto shows = [&app](uint64_t part)
	{
		return app.waitUntil(
			[&app, part] { return app.call("editor.get", {{"editor", "window"}}).at("parts") == Json::array({part}); });
	};
	display.select({first});
	app.keys().run("editor.openKey", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId editor = app.appUi().editorWindowId();
	std::vector<ui::WindowId> raised;
	app.shell().onRaise([&raised](ui::WindowId id) { raised.push_back(id); });

	// Editor Content Follows Event Selection (reference manual p. 1153) changes what it shows where it is.
	app.shell().step(std::chrono::milliseconds(0));
	display.select({second});
	REQUIRE(shows(second));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(raised.empty());

	// The MIDI menu's commands, and Open/Close Editor (p. 1189).
	for (const char* command :
		{"editor.openKey", "editor.openDrum", "editor.openList", "editor.openPattern", "editor.openClose"})
	{
		INFO(command);
		raised.clear();
		app.keys().run(command, Json::object(), app.main(), nullptr);
		CHECK(raised == std::vector<ui::WindowId>{editor});
	}

	// A double click on a part (p. 87).
	raised.clear();
	const std::vector<uint64_t>& lanes = display.laneTracks();
	const Json& project = display.project();
	const auto part = std::find_if(project.at("midiParts").begin(), project.at("midiParts").end(),
		[first](const Json& each) { return each.at("id") == first; });
	REQUIRE(part != project.at("midiParts").end());
	const auto lane = static_cast<std::size_t>(
		std::find(lanes.begin(), lanes.end(), part->at("track").get<uint64_t>()) - lanes.begin());
	REQUIRE(lane < lanes.size());
	const float ratio = app.main().dpRatio();
	Rml::Element& area = display.eventArea();
	const double x = (0.5 - display.view().start) / display.view().scale; // in the part's first second
	const double y = ((display.laneTops()[lane] + display.laneTops()[lane + 1]) / 2.0) - display.view().top;
	app.ui().click(std::nullopt,
		{"", 0,
			ui::Point{static_cast<int>(area.GetAbsoluteLeft() + (x * ratio)),
				static_cast<int>(area.GetAbsoluteTop() + (y * ratio))}},
		ui::MouseButton::Left, 2, {});
	REQUIRE(shows(first));
	CHECK(raised == std::vector<ui::WindowId>{editor});
	CHECK(app.appUi().editorWindowId() == editor);

	// Open in Separate Window (p. 1196) from the lower zone while the editor window is open.
	app.keys().run("window.lowerZoneEditor", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(
		[&app] { return !app.ui().dom(std::nullopt, "#lower-zone .editor-part", 0).at("elements").empty(); }));
	raised.clear();
	app.ui().click(std::nullopt, {"#lower-zone #editor-move", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	CHECK(raised == std::vector<ui::WindowId>{editor});
}

TEST_CASE("asking again for a dialog that is open brings the window it is in to the front (#2962)", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	app.appUi().toggleMixer(1);
	const ui::WindowId mixer = app.appUi().mixerWindow(1);
	REQUIRE(app.shell().find(mixer) != nullptr);
	std::vector<ui::WindowId> raised;
	app.shell().onRaise([&raised](ui::WindowId id) { raised.push_back(id); });
	const auto run = [&app](const char* command, ui::WindowId window)
	{ app.keys().run(command, Json::object(), *app.shell().find(window), nullptr); };

	run("dialog.preferences", app.main().id());
	CHECK(raised.empty()); // it opened where the user is
	run("dialog.preferences", mixer);
	CHECK(raised == std::vector<ui::WindowId>{app.main().id()});

	raised.clear();
	run("dialog.projectSetup", mixer);
	CHECK(raised.empty());
	run("dialog.projectSetup", app.main().id());
	CHECK(raised == std::vector<ui::WindowId>{mixer});
}
