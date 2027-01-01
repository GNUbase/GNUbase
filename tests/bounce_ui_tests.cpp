// SPDX-License-Identifier: GPL-3.0-or-later
// Audio > Bounce Selection (#2871, docs/features/bounce-selection.md) in the app's UI: the question and what its
// answers do. event.bounce itself is in tests/bounce_tests.cpp.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	bool open(test::UiApp& app, const std::string& selector)
	{
		return !app.ui().dom(std::nullopt, selector, 0).at("elements").empty();
	}

	void click(test::UiApp& app, const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Chooses Bounce Selection in the Audio menu and answers its question.
	void bounce(test::UiApp& app, const std::string& answer)
	{
		click(app, "#menu-bar button[menu=audio-menu]");
		click(app, "menuitem[command='audio.bounceSelection']");
		REQUIRE(app.waitUntil([&app] { return open(app, "#bounce-selection-dialog"); }));
		app.shell().step(std::chrono::milliseconds(0));
		click(app, "#bounce-selection-dialog button[result=" + answer + "]");
		REQUIRE(app.waitUntil([&app] { return !open(app, "#bounce-selection-dialog"); }));
	}
}

TEST_CASE("Bounce Selection asks whether to replace the selected events", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1000, 760});
	ui::EventDisplay& display = app.appUi().showProject();
	const std::filesystem::path file = dir.path() / "take.wav";
	test::writeWav(file, {std::vector<float>(24000, 0.25F), 1, 48000});
	app.call("project.save", {{"path", (dir.path() / "song.dawproject").u8string()}});
	const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	std::vector<uint64_t> events;
	for (const int position : {0, 12000, 48000})
		events.push_back(app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", position}})
				.at("event")
				.at("id")
				.get<uint64_t>());
	const uint64_t part = app.call("event.toPart", {{"events", {events[2]}}}).at("events").at(0).get<uint64_t>();
	REQUIRE(app.waitUntil(
		[&display] { return display.project().is_object() && display.project().at("audioParts").size() == 1; }));
	const auto count = [&app](const char* list) { return app.call("project.get").at(list).size(); };

	display.select({});
	CHECK(!app.keys().canRun("audio.bounceSelection", app.main(), nullptr));
	const std::vector<uint64_t> selected{events[0], events[1], part};
	display.select(selected);
	REQUIRE(app.keys().canRun("audio.bounceSelection", app.main(), nullptr));
	const Json before = app.call("project.get");

	SECTION("Cancel does nothing")
	{
		bounce(app, "cancel");
		CHECK(app.call("job.list").at("jobs").empty());
		CHECK(app.call("project.get") == before);
	}
	SECTION("No adds the clips to the pool")
	{
		bounce(app, "no");
		REQUIRE(app.waitUntil([&] { return count("clips") == 3; }, std::chrono::seconds(30)));
		CHECK(app.call("project.get").at("audioEvents") == before.at("audioEvents"));
		CHECK(display.selection() == selected);
	}
	SECTION("Replace puts new events in their place and selects them")
	{
		bounce(app, "ok");
		REQUIRE(app.waitUntil([&] { return count("audioParts") == 0; }, std::chrono::seconds(30)));
		std::vector<uint64_t> added;
		const Json after = app.call("project.get");
		for (const Json& event : after.at("audioEvents"))
			added.push_back(event.at("id").get<uint64_t>());
		REQUIRE(added.size() == 2);
		CHECK(app.waitUntil([&] { return display.selection() == added; }));
		CHECK(app.waitUntil([&app] { return !open(app, "#render-progress-dialog"); }));
		app.call("history.undo");
		CHECK(app.call("project.get") == before);
	}
	SECTION("the progress dialog cancels the bounce")
	{
		test::HeldJob held(app.engine(), "event.bounce");
		bounce(app, "ok");
		REQUIRE(app.waitUntil(
			[&] { return held.held() && open(app, "#render-progress-dialog"); }, std::chrono::seconds(30)));
		click(app, "#render-progress-dialog button[result=cancel]");
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json commands = app.call("engine.commandLog").at("commands");
				return std::any_of(commands.begin(), commands.end(),
					[](const Json& command) { return command.at("command") == "job.cancel"; });
			}));
		held.release();
		engine::Client observer(app.engine());
		CHECK(test::waitForJob(observer, held.job()).at("state") == "cancelled");
		CHECK(app.call("project.get") == before);
	}
}
