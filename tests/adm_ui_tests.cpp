// SPDX-License-Identifier: GPL-3.0-or-later
// The ADM authoring window in the app (#189, docs/features/object-audio.md, reference manual pp. 848-853), driven
// through the automation API as MCP's UI tools drive it.
#include "uiapp.h"

#include "engine/audiofile/audiofile.h"
#include "engine/engine.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, std::optional<ui::WindowId> window, const std::string& selector)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	void click(test::UiApp& app, std::optional<ui::WindowId> window, const std::string& selector,
		const std::vector<std::string>& modifiers = {})
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	}
}

TEST_CASE("the ADM authoring window creates objects from the selected tracks and applies source track names", "[ui]")
{
	test::UiApp app({800, 500});
	app.appUi().showProject();
	const auto track = [&app](const std::string& name)
	{ return app.call("track.add", {{"type", "audio"}, {"name", name}}).at("track").at("id").get<uint64_t>(); };
	const uint64_t drums = track("Drums");
	const uint64_t bass = track("Bass");
	REQUIRE(app.waitUntil([&app] { return elements(app, std::nullopt, "#track-list listitem").size() == 2; }));
	click(app, std::nullopt, "#track-list listitem[value=\"" + std::to_string(drums) + "\"] .track-name");
	click(app, std::nullopt, "#track-list listitem[value=\"" + std::to_string(bass) + "\"] .track-name", {"ctrl"});

	CHECK(elements(app, std::nullopt, "#project-menu menuitem[command=\"window.admAuthoring\"]").size() == 1);
	app.keys().run("window.admAuthoring", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(
		[&app]
		{
			return app.appUi().admAuthoringWindow() != 0 &&
				app.shell().find(app.appUi().admAuthoringWindow()) != nullptr;
		}));
	const ui::WindowId window = app.appUi().admAuthoringWindow();
	REQUIRE(app.waitUntil([&app, window] { return elements(app, window, "#adm-rows").size() == 1; }));

	click(app, window, "#adm-functions");
	click(app, window, "#adm-create-from-tracks");
	REQUIRE(app.waitUntil([&app] { return app.call("adm.get").at("objects").size() == 2; }));
	Json objects = app.call("adm.get").at("objects");
	CHECK(objects.at(0).at("name") == "Drums");
	CHECK(objects.at(0).at("track") == drums);
	CHECK(objects.at(1).at("name") == "Bass");
	CHECK(objects.at(1).at("track") == bass);
	const uint64_t first = objects.at(0).at("id").get<uint64_t>();
	REQUIRE(app.waitUntil(
		[&app, window, first] { return elements(app, window, "#adm-obj-" + std::to_string(first)).size() == 1; }));

	app.call("track.set", {{"track", drums}, {"name", "Live Drums"}});
	REQUIRE(app.waitUntil(
		[&app, window, first]
		{
			return elements(app, window, "#adm-obj-" + std::to_string(first) + " .adm-track")
					   .at(0)
					   .at("options")
					   .at(1)
					   .at("text") == "Live Drums";
		}));
	CHECK(elements(app, window, "#adm-obj-" + std::to_string(first) + " .adm-track")
			.at(0)
			.at("options")
			.at(1)
			.value("userData", false));
	click(app, window, "#adm-obj-" + std::to_string(first) + " .adm-kind");
	click(app, window, "#adm-functions");
	click(app, window, "#adm-apply-source-name");
	REQUIRE(app.waitUntil([&app] { return app.call("adm.get").at("objects").at(0).at("name") == "Live Drums"; }));

	app.keys().run("window.admAuthoring", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app, window] { return app.shell().find(window) == nullptr; }));
}

TEST_CASE("the ADM authoring window sets source tracks, object groups and object IDs and shows a refusal", "[ui]")
{
	test::UiApp app({800, 500});
	app.appUi().showProject();
	const auto track = [&app](const std::string& name)
	{
		return app.call("track.add", {{"type", "audio"}, {"name", name}, {"channels", 1}})
			.at("track")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t dialogue = track("Dialogue");
	const uint64_t music = track("Music");
	const uint64_t other = track("Other");
	app.call("adm.addObjects", {{"count", 2}});
	const Json objects = app.call("adm.get").at("objects");
	const uint64_t first = objects.at(0).at("id").get<uint64_t>();
	const uint64_t second = objects.at(1).at("id").get<uint64_t>();
	const auto object = [&app](uint64_t id)
	{
		const Json structure = app.call("adm.get");
		for (const Json& each : structure.at("objects"))
			if (each.at("id") == id)
				return each;
		return Json();
	};
	app.keys().run("window.admAuthoring", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(
		[&app]
		{
			return app.appUi().admAuthoringWindow() != 0 &&
				app.shell().find(app.appUi().admAuthoringWindow()) != nullptr;
		}));
	const ui::WindowId window = app.appUi().admAuthoringWindow();
	const std::string row1 = "#adm-obj-" + std::to_string(first);
	const std::string row2 = "#adm-obj-" + std::to_string(second);
	REQUIRE(app.waitUntil([&app, window, row1] { return elements(app, window, row1).size() == 1; }));

	const auto optionsOf = [&app, window](const std::string& selector)
	{ return elements(app, window, selector).at(0).at("options"); };
	const auto choose = [&app, window](const std::string& selector, const std::string& key)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.ui().key(window, key);
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto type = [&app, window](const std::string& selector, const std::string& text)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.ui().key(window, "Mod+A");
		app.ui().text(window, text);
		app.ui().key(window, "Enter");
		app.shell().step(std::chrono::milliseconds(0));
	};

	// Each row's Source Track list has None and the project's tracks; source and group names are user data.
	REQUIRE(app.waitUntil([&] { return optionsOf(row1 + " .adm-track").size() == 4; }));
	const Json tracks = optionsOf(row1 + " .adm-track");
	CHECK(tracks.at(0).at("value") == "0");
	CHECK(tracks.at(0).at("text") == "None");
	CHECK(!tracks.at(0).value("userData", false));
	CHECK(tracks.at(1).at("value") == std::to_string(dialogue));
	CHECK(tracks.at(1).at("text") == "Dialogue");
	CHECK(tracks.at(1).value("userData", false));

	// Choosing a Source Track in one row takes it out of the other row's list.
	choose(row1 + " .adm-track", "Down");
	REQUIRE(app.waitUntil([&, first, dialogue] { return object(first).at("track") == dialogue; }));
	REQUIRE(app.waitUntil([&] { return optionsOf(row2 + " .adm-track").size() == 3; }));
	const Json otherTracks = optionsOf(row2 + " .adm-track");
	CHECK(std::none_of(otherTracks.begin(), otherTracks.end(),
		[dialogue](const Json& option) { return option.at("value") == std::to_string(dialogue); }));
	CHECK(std::any_of(otherTracks.begin(), otherTracks.end(),
		[music](const Json& option) { return option.at("value") == std::to_string(music); }));
	CHECK(std::any_of(otherTracks.begin(), otherTracks.end(),
		[other](const Json& option) { return option.at("value") == std::to_string(other); }));
	CHECK(!otherTracks.at(0).value("userData", false));
	CHECK(otherTracks.at(1).value("userData", false));

	// Choosing an Object Group.
	choose(row1 + " .adm-group", "Down");
	REQUIRE(app.waitUntil([&, first] { return object(first).at("group") == "Dialog"; }));
	const Json groups = optionsOf(row1 + " .adm-group");
	CHECK(groups.at(0).at("text") == "None");
	CHECK(!groups.at(0).value("userData", false));
	CHECK(groups.at(1).at("text") == "Dialog");
	CHECK(groups.at(1).value("userData", false));

	// Typing an Object ID of two digits whose first digit is used waits for Enter, then sets it in one step.
	type(row2 + " .adm-object-id", "12");
	REQUIRE(app.waitUntil([&, second] { return object(second).at("objectId") == 12; }));
	CHECK(elements(app, window, row2 + " .adm-object-id").at(0).at("value") == "12");

	// A used Object ID is refused: its message shows and the field goes back to the ID the object has.
	type(row2 + " .adm-object-id", "1");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json message = elements(app, window, "#adm-message");
			return !message.empty() &&
				message.at(0).value("text", std::string()).find("object ID 1") != std::string::npos;
		}));
	CHECK(object(second).at("objectId") == 12);
	CHECK(elements(app, window, row2 + " .adm-object-id").at(0).at("value") == "12");

	// The refusal is cleared by the next command that succeeds.
	type(row2 + " .adm-object-id", "13");
	REQUIRE(app.waitUntil([&, second] { return object(second).at("objectId") == 13; }));
	CHECK(elements(app, window, "#adm-message").at(0).value("text", std::string()).empty());

	app.keys().run("window.admAuthoring", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app, window] { return app.shell().find(window) == nullptr; }));
}

TEST_CASE("the ADM authoring window exports the saved object structure to an ADM file", "[ui]")
{
	test::UiApp app({800, 500});
	app.appUi().showProject();
	app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"outputChannels", 12}});
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "7.1.2"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	const Json bedTrack = app.call("track.add", {{"type", "group"}, {"name", "Bed"}, {"format", "5.1"}});
	const Json voiceTrack = app.call("track.add", {{"type", "audio"}, {"name", "Voice"}, {"channels", 1}});
	app.call("channel.set", {{"channel", bedTrack.at("channel").at("id")}, {"output", room}});
	app.call("channel.set", {{"channel", voiceTrack.at("channel").at("id")}, {"output", room}});
	app.call("adm.addBed", {{"name", "Bed"}, {"track", bedTrack.at("track").at("id")}, {"objectId", 1}});
	app.call("adm.createFromTracks", {{"tracks", Json::array({voiceTrack.at("track").at("id")})}});
	const uint64_t voice = app.call("adm.get").at("objects").at(1).at("id").get<uint64_t>();
	app.call("adm.set", {{"object", voice}, {"objectId", 10}});
	app.call("transport.set", {{"left", 0}, {"right", 480}});
	app.keys().run("window.admAuthoring", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(
		[&app]
		{
			return app.appUi().admAuthoringWindow() != 0 &&
				app.shell().find(app.appUi().admAuthoringWindow()) != nullptr;
		}));
	const ui::WindowId window = app.appUi().admAuthoringWindow();
	REQUIRE(app.waitUntil([&app, window] { return elements(app, window, "#adm-rows").size() == 1; }));

	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "adm.wav";
	click(app, window, "#adm-export");
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Save);
	CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file}));
	REQUIRE(app.waitUntil([&file] { return std::filesystem::exists(file); }));
	const std::unique_ptr<engine::AudioFileReader> reader = engine::AudioFileReader::open(file.u8string());
	CHECK(reader->info().channels == 7); // the 5.1 bed and the object
	CHECK(reader->info().frames == 480);

	// An item without a source track is refused, and the window shows why.
	app.call("adm.addObjects");
	const std::filesystem::path bad = dir.path() / "bad.wav";
	click(app, window, "#adm-export");
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {bad}));
	REQUIRE(app.waitUntil(
		[&app, window]
		{
			const Json message = elements(app, window, "#adm-message");
			return !message.empty() &&
				message.at(0).value("text", std::string()).find("has no source track") != std::string::npos;
		}));
	CHECK(!std::filesystem::exists(bad));
}

TEST_CASE("the ADM authoring window has no untranslated text in pseudo mode", "[ui]")
{
	// The window's toolbar, its object list, its message line and its menu take their text from the table (#52): in
	// pseudo mode no plain English word shows and no id is unknown. The window is 1024 pixels wide, as CI's monitor
	// has room for, where pseudo-localized text is longer than English.
	test::UiApp app({1024, 700}, true);
	app.appUi().showProject();
	app.keys().run("window.admAuthoring", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(
		[&app]
		{
			return app.appUi().admAuthoringWindow() != 0 &&
				app.shell().find(app.appUi().admAuthoringWindow()) != nullptr;
		}));
	const ui::WindowId window = app.appUi().admAuthoringWindow();
	REQUIRE(app.waitUntil([&app, window] { return elements(app, window, "#adm-rows").size() == 1; }));
	const auto audit = [&](const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 64).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector);
		INFO(found[0].dump());
		CHECK(test::translatedTree(found[0]));
	};

	// The empty window, with its toolbar and the object list's headings.
	audit("#adm-authoring");

	// Objects and a bed, with their kinds, names and source tracks, which the list shows.
	click(app, window, "#adm-add-objects");
	REQUIRE(app.waitUntil([&app] { return app.call("adm.get").at("objects").size() == 1; }));
	click(app, window, "#adm-add-bed");
	REQUIRE(app.waitUntil([&app] { return app.call("adm.get").at("objects").size() == 2; }));
	REQUIRE(app.waitUntil(
		[&app, window] { return !app.ui().dom(window, "#adm-rows .adm-track", 8).at("elements").empty(); }));
	app.shell().step(std::chrono::milliseconds(0));
	audit("#adm-authoring");
}
