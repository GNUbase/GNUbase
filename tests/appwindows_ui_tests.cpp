// SPDX-License-Identifier: GPL-3.0-or-later
// The app's top-level windows (ui::Shell, docs/architecture.md, "UI shell"): the size they open at without saved bounds.
// tests/shell_tests.cpp and tests/docking_tests.cpp check that on the fake window system with a scaled monitor.
#include "ui/displays.h"
#include "ui/shell.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>

using namespace gnubase;

namespace
{
	uint64_t addPart(test::UiApp& app)
	{
		const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
		return app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 1920}})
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
	CHECK(app.shell().bounds(app.appUi().mixerWindow(1)).size() == expected(1000, 560));

	const std::size_t before = app.shell().windows().size();
	app.appUi().toggleMarkers();
	REQUIRE(app.shell().windows().size() == before + 1);
	CHECK(app.shell().bounds(app.shell().windows().back()->id()).size() == expected(720, 360));

	app.call("editor.open", {{"editor", "window"}, {"parts", {part}}});
	REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow() != nullptr; }));
	CHECK(app.shell().bounds(app.appUi().editorWindowId()).size() == expected(1000, 600));

	app.appUi().toggleTransportPanel(); // as wide as its sections
	REQUIRE(app.appUi().transportPanel() != nullptr);
	CHECK(app.shell().bounds(app.appUi().transportPanel()->id()).height == coordinates(48));
}
