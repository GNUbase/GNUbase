// SPDX-License-Identifier: GPL-3.0-or-later
// The main menu bar (#392, ui/mainmenu.h): the project window's menus run engine and UI commands as keys do, show
// their keys and are disabled while their command can't run. The tests click through them with ui::Automation, as
// MCP's ui_click does. Items with a command that doesn't exist or parameters it doesn't take are refused (#446), and
// the transport windows whose controls are refused close again (#669). The mixer and editor windows have reduced menus,
// and Show Menu Bar is in a window's title bar context menu on Windows (#444).
#include "engine/engine.h"
#include "testutils/fakeui.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"
#include "ui/mainmenu.h"
#include "ui/rmlui.h"
#include "ui/sdlwindowsystem.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/SystemInterface.h>
#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <array>
#endif

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
using engine::Json;

TEST_CASE("MIDI Reset in the menu reaches every instrument through the engine", "[ui]")
{
	test::UiApp app({1200, 800});
	app.appUi().showProject();
	app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json channel = app.call("track.add", {{"type", "instrument"}}).at("channel").at("id");
	app.call("channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
	app.call("midi.inject", {{"channel", channel}, {"messages", {{{"position", 0}, {"bytes", {0x90, 60, 100}}}}}});
	app.call("audio.render", {{"frames", 64}});
	app.call("midi.capture", {{"start", true}});
	app.ui().click(std::nullopt, {"#menu-bar button[menu=midi-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.ui().click(
		std::nullopt, {"#midi-menu menuitem[command='midi.reset']", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json log = app.call("engine.commandLog").at("commands");
			return std::any_of(
				log.begin(), log.end(), [](const Json& command) { return command.at("command") == "midi.reset"; });
		}));
	app.call("audio.render", {{"frames", 64}});
	const Json captured = app.call("midi.capture").at("captured");
	CHECK(std::any_of(captured.begin(), captured.end(),
		[](const Json& event) { return event.at("bytes") == Json::array({0xB0, 121, 0}); }));
}

TEST_CASE("Audio Hitpoints divides the selected folder with Group Editing enabled", "[ui]")
{
	const bool hitpoints = GENERATE(false, true);
	test::UiApp app({1200, 800});
	auto& display = app.appUi().showProject();
	const auto folder = app.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	const auto track = app.call("track.add", {{"type", "audio"}, {"parent", folder}}).at("track").at("id");
	const auto media =
		app.call("media.add", {{"path", "missing-loop.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media")
			.at("id");
	const auto clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}});
	if (hitpoints)
		app.call("clip.setHitpoints",
			{{"clip", clip}, {"hitpoints", Json::array({{{"position", 12000}, {"peak", -3}, {"intensity", 1}}})}});
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 2; }));
	app.appUi().trackList()->select({folder});
	CHECK(!app.keys().canRun("audio.divideAtHitpoints", app.main(), nullptr));
	app.call("track.set", {{"track", folder}, {"groupEditing", true}});
	REQUIRE(app.waitUntil([&] { return app.keys().canRun("audio.divideAtHitpoints", app.main(), nullptr); }));
	const Json before = app.call("project.get").at("audioEvents");
	app.ui().click(std::nullopt, {"#menu-bar button[menu=audio-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.ui().move(std::nullopt, {"#audio-hitpoints-submenu", 0, std::nullopt});
	app.ui().click(
		std::nullopt, {"menuitem[command='audio.divideAtHitpoints']", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	if (!hitpoints)
	{
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json found = app.ui().dom(std::nullopt, "#edit-refused", 0).at("elements");
				return !found.empty() && found[0].value("text", "").find("detect them first") != std::string::npos;
			}));
		CHECK(app.call("project.get").at("audioEvents") == before);
		return;
	}
	REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 2; }));
	app.call("history.undo");
	CHECK(app.call("project.get").at("audioEvents").size() == 1);
}

namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	Json element(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		INFO(selector);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	bool shown(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		return found.size() == 1 && found[0].at("visible").get<bool>();
	}

	bool disabled(test::UiApp& app, const std::string& selector)
	{
		return element(app, selector).value("attributes", Json::object()).contains("disabled");
	}

	bool checked(test::UiApp& app, const std::string& selector)
	{
		app.shell().step(std::chrono::milliseconds(0));
		return element(app, selector).value("attributes", Json::object()).contains("checked");
	}

	void click(test::UiApp& app, const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// The keys a menu item shows.
	std::string keysOf(test::UiApp& app, const std::string& item)
	{
		const Json found = elements(app, item + " .menu-keys");
		return found.empty() ? std::string() : found[0].value("text", std::string());
	}

	std::string keyName(const char* keys)
	{
		return ui::keyName(ui::parseKeys(keys));
	}
}

TEST_CASE("Studio > Studio Setup in the main menu opens the settings window on the studio setup", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	CHECK(shown(app, "#menu-bar"));
	CHECK(!shown(app, "#studio-menu"));

	click(app, "#menu-bar button[menu=studio-menu]");
	REQUIRE(shown(app, "#studio-menu"));
	click(app, "menuitem[command=\"window.studioSetup\"]");
	REQUIRE(app.waitUntil(
		[&app]
		{
			const ui::WindowId settings = app.appUi().settingsWindow();
			return app.shell().find(settings) != nullptr &&
				!app.ui().dom(settings, "#studio-setup", 0).at("elements").empty();
		}));
	CHECK(!shown(app, "#studio-menu")); // the click closed the menu
}

TEST_CASE("main menu items show their keys and run engine commands with their parameters", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("transport.set", {{"left", 48000}, {"right", 96000}});
	app.shell().step(std::chrono::milliseconds(0));

	CHECK(keysOf(app, "menuitem[command=\"history.undo\"]") == keyName("Mod+Z"));
	CHECK(keysOf(app, "#transport-menu > menuitem[command=\"transport.toggle\"]") == "Space"); // Start/Stop
	CHECK(keysOf(app, "menuitem[command=\"edit.delete\"]") == keyName("Delete") + ", " + keyName("Backspace"));
	CHECK(keysOf(app, "menuitem[command=\"window.studioSetup\"]").empty());

	// Transport > Locators > Go to Right Locator Position: transport.locate with the item's parameters.
	CHECK(keysOf(app, "#locate-right-locator") == "Num2");
	click(app, "#menu-bar button[menu=transport-menu]");
	app.ui().move(std::nullopt, {"#locators-submenu", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#locate-right-locator");
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("position") == 96000; }));
	Json located;
	const Json log = app.call("engine.commandLog");
	for (const Json& entry : log.at("commands"))
		if (entry.at("command") == "transport.locate")
			located = entry;
	REQUIRE(!located.is_null());
	CHECK(located.at("client") == "ui");

	// UI commands run in the window the menu is in: Edit > Select > All selects through the event display, in a
	// submenu that shows while the mouse is over its item.
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	app.call("midiPart.add", {{"track", track.at("id")}, {"position", 0}, {"length", 1920}});
	REQUIRE(app.waitUntil(
		[&app]
		{
			auto* lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && !lanes->lanes().empty() && !lanes->lanes()[0].events.empty();
		}));
	click(app, "#menu-bar button[menu=edit-menu]");
	app.ui().move(std::nullopt, {"#select-submenu", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "menuitem[command=\"edit.selectAll\"]");
	click(app, "#menu-bar button[menu=edit-menu]");
	click(app, "menuitem[command=\"edit.delete\"]");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("midiParts").empty(); }));
}

TEST_CASE("the main menu keeps its keys and its updates when the Inspector tab is hidden and shown again", "[ui]")
{
	test::UiApp app({1200, 800});
	app.appUi().showProject();
	app.appUi().docking().open("inspector");
	app.shell().step(std::chrono::milliseconds(0));
	const size_t before = app.call("project.get").at("tracks").size();
	app.call("track.add", {{"type", "audio"}});
	REQUIRE(app.waitUntil([&app, before] { return app.call("project.get").at("tracks").size() == before + 1; }));

	// Before: the item has its keys, and Undo is enabled after the edit.
	click(app, "#menu-bar button[menu=edit-menu]");
	REQUIRE(shown(app, "#edit-menu"));
	CHECK(keysOf(app, "menuitem[command=\"history.undo\"]") == keyName("Mod+Z"));
	CHECK(app.ui().dom(std::nullopt, "menuitem[command=\"history.undo\"][disabled]", 0).at("elements").empty());
	app.ui().key(std::nullopt, "Escape");
	app.shell().step(std::chrono::milliseconds(0));

	// The panel is made again when its tab is hidden and shown; that must not rewrite the menus' items (#1869).
	app.appUi().docking().setTabHidden("inspector", true);
	app.shell().step(std::chrono::milliseconds(0));
	app.appUi().docking().setTabHidden("inspector", false);
	REQUIRE(app.waitUntil([&app] { return shown(app, "tab[panel=inspector]"); }));
	app.shell().step(std::chrono::milliseconds(0));

	click(app, "#menu-bar button[menu=edit-menu]");
	REQUIRE(shown(app, "#edit-menu"));
	CHECK(keysOf(app, "menuitem[command=\"history.undo\"]") == keyName("Mod+Z"));
	CHECK(app.ui().dom(std::nullopt, "menuitem[command=\"history.undo\"][disabled]", 0).at("elements").empty());
	click(app, "menuitem[command=\"history.undo\"]");
	REQUIRE(app.waitUntil([&app, before] { return app.call("project.get").at("tracks").size() == before; }));
}

TEST_CASE("Transport > Audio Record Mode sets the transport's audio record mode", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#menu-bar button[menu=transport-menu]");
	app.ui().move(std::nullopt, {"#audio-record-mode-submenu", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!checked(app, "#audio-record-mode-replace"));
	CHECK(checked(app, "#audio-record-mode-keep-history"));
	click(app, "#audio-record-mode-replace");
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("audioRecordMode") == "replace"; }));

	// The item of the mode that is set is checked (#531), also when another client set it.
	REQUIRE(app.waitUntil([&app] { return checked(app, "#audio-record-mode-replace"); }));
	CHECK(!checked(app, "#audio-record-mode-keep-history"));
	app.call("transport.set", {{"audioRecordMode", "keepHistory"}});
	REQUIRE(app.waitUntil([&app] { return !checked(app, "#audio-record-mode-replace"); }));
	CHECK(checked(app, "#audio-record-mode-keep-history"));
	CHECK(!checked(app, "#lock-record")); // Lock and Unlock Record are commands, not a state
	CHECK(!checked(app, "#unlock-record"));
}

TEST_CASE("Transport > Common Record Modes sets what Record does and where recording starts (#2893)", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	const auto open = [&]
	{
		click(app, "#menu-bar button[menu=transport-menu]");
		app.ui().move(std::nullopt, {"#common-record-modes-submenu", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
	};
	open();
	CHECK(checked(app, "#record-mode-punch-in-out"));
	CHECK(checked(app, "#record-start-cursor"));
	click(app, "#record-mode-re-record");
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("recordMode") == "reRecord"; }));
	REQUIRE(app.waitUntil([&app] { return checked(app, "#record-mode-re-record"); }));
	CHECK(!checked(app, "#record-mode-punch-in-out"));
	CHECK(checked(app, "#record-start-cursor"));
	open();
	click(app, "#record-start-left-locator");
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("recordStart") == "leftLocator"; }));
	REQUIRE(app.waitUntil([&app] { return checked(app, "#record-start-left-locator"); }));
	CHECK(checked(app, "#record-mode-re-record"));
}

TEST_CASE("Transport > MIDI Record Mode sets the transport's MIDI record mode", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#menu-bar button[menu=transport-menu]");
	app.ui().move(std::nullopt, {"#midi-record-mode-submenu", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#midi-record-mode-merge");
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("midiRecordMode") == "merge"; }));
	REQUIRE(app.waitUntil([&app] { return checked(app, "#midi-record-mode-merge"); }));
}

TEST_CASE("Transport > MIDI Retrospective Recording > Empty All Buffers empties every track's buffer", "[ui]")
{
	// Reference manual p. 356.
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json added = app.call("track.add", {{"type", "instrument"}});
	const Json channel = added.at("channel").at("id");
	app.call("channel.set", {{"channel", channel}, {"recordEnable", false}});
	app.call("midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", 100}, {"bytes", {0x90, 60, 100}}}, {{"position", 200}, {"bytes", {0x80, 60, 0}}}}}});
	app.call("audio.render", {{"frames", 640}});
	app.call("midi.insertRetrospective", {{"track", added.at("track").at("id")}}); // the buffer holds the note
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#menu-bar button[menu=transport-menu]");
	app.ui().move(std::nullopt, {"#midi-retrospective-submenu", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#midi-retrospective-empty");
	REQUIRE(app.waitUntil(
		[&]
		{
			const engine::Result inserted =
				engine::Client(app.engine()).call("midi.insertRetrospective", {{"track", added.at("track").at("id")}});
			return !inserted.ok() && inserted.error.find("nothing") != std::string::npos;
		}));
}

TEST_CASE(
	"Transport > MIDI Retrospective Recording > Insert from All MIDI Inputs inserts into the selected track", "[ui]")
{
	// Reference manual p. 354 (#641).
	test::UiApp app({900, 640});
	const auto& display = app.appUi().showProject();
	app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json added = app.call("track.add", {{"type", "instrument"}});
	const auto track = added.at("track").at("id").get<uint64_t>();
	app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"recordEnable", false}});
	for (const int status : {0x90, 0x80})
	{
		app.call("midi.keyboard", {{"messages", Json::array({{{"bytes", {status, 60, 100}}}})}});
		app.call("audio.render", {{"frames", 640}});
	}
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	app.appUi().trackList()->select({track});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#menu-bar button[menu=transport-menu]");
	app.ui().move(std::nullopt, {"#midi-retrospective-submenu", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#midi-retrospective-all-inputs");
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("midiParts").size() == 1; }));
	CHECK(app.call("project.get").at("midiParts")[0].at("track") == track);
}

TEST_CASE("Transport > MIDI Record Mode sets the transport's MIDI cycle record mode", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#menu-bar button[menu=transport-menu]");
	app.ui().move(std::nullopt, {"#midi-record-mode-submenu", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#midi-cycle-record-mode-stacked");
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("midiCycleRecordMode") == "stacked"; }));
	REQUIRE(app.waitUntil([&app] { return checked(app, "#midi-cycle-record-mode-stacked"); }));
	CHECK(checked(app, "#midi-record-mode-new-parts"));
}

TEST_CASE(
	"Transport > Rewind, Forward, Fast Rewind, Fast Forward and Nudge Cursor step the project cursor once", "[ui]")
{
	// Reference manual p. 300. Nothing ends winding that a menu item starts, so it steps once (#566).
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("transport.locate", {{"position", 480000}});
	app.shell().step(std::chrono::milliseconds(0));
	const auto run = [&app](const std::string& command, int64_t position)
	{
		INFO(command);
		click(app, "#menu-bar button[menu=transport-menu]");
		click(app, "#transport-menu > menuitem[command=\"" + command + "\"]");
		REQUIRE(app.waitUntil([&app, position] { return app.call("transport.get").at("position") == position; }));
	};
	run("wind.forward", 528000);     // a second
	run("wind.fastForward", 720000); // four
	run("wind.rewind", 672000);
	run("wind.fastRewind", 480000);
	run("locate.nudgeCursorRight", 576000); // a bar, the grid, at 120 BPM
	run("locate.nudgeCursorLeft", 480000);
	app.shell().step(std::chrono::milliseconds(50));
	CHECK(app.call("transport.get").at("position") == 480000); // no winding goes on
}

TEST_CASE("main menu items are disabled while their command can't run", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));

	// Nothing to undo or redo in a new project.
	CHECK(disabled(app, "menuitem[command=\"history.undo\"]"));
	CHECK(disabled(app, "menuitem[command=\"history.redo\"]"));
	CHECK(!disabled(app, "#transport-menu > menuitem[command=\"transport.toggle\"]:not([parameters])"));

	app.call("track.add", {{"type", "audio"}});
	REQUIRE(app.waitUntil([&app] { return !disabled(app, "menuitem[command=\"history.undo\"]"); }));
	CHECK(disabled(app, "menuitem[command=\"history.redo\"]"));

	click(app, "#menu-bar button[menu=edit-menu]");
	click(app, "menuitem[command=\"history.undo\"]");
	REQUIRE(app.waitUntil([&app] { return !disabled(app, "menuitem[command=\"history.redo\"]"); }));
	CHECK(disabled(app, "menuitem[command=\"history.undo\"]"));
	CHECK(app.call("project.get").at("tracks").empty());

	// A click on a disabled item does nothing, and the menu stays open.
	click(app, "#menu-bar button[menu=edit-menu]");
	click(app, "menuitem[command=\"history.undo\"]");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.call("project.get").at("tracks").empty());
	CHECK(!disabled(app, "menuitem[command=\"history.redo\"]"));
}

// What a release and an item's own command change shows in the DOM that MCP's UI tools read right after the input,
// without a step of the shell (#1173): the event display selects when the mouse button is released, and Edit >
// Select changes what the items for selected events can do.
TEST_CASE("File > Recent Projects lists recent projects and opens the chosen one after unsaved changes", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const std::filesystem::path one = dir.path() / "One.dawproject";
	const std::filesystem::path two = dir.path() / "Two.dawproject";
	const auto recentItems = [&app]
	{
		std::vector<std::string> names;
		for (const Json& item : elements(app, "#recent-projects-menu menuitem"))
			names.push_back(item.value("text", std::string()));
		return names;
	};
	const auto openRecent = [&app](int row)
	{
		click(app, "#menu-bar button[menu=file-menu]");
		app.ui().move(std::nullopt, {"#recent-projects-submenu", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil([&app] { return shown(app, "#recent-projects-menu"); }));
		click(app, "#recent-projects-menu menuitem:nth-child(" + std::to_string(row) + ")");
	};

	// With no recent projects the submenu is disabled and has no entries.
	REQUIRE(app.waitUntil([&app] { return elements(app, "#recent-projects-menu").size() == 1; }));
	CHECK(recentItems().empty());
	CHECK(disabled(app, "#recent-projects-submenu"));

	// Saving adds each project at the top, newest first, and enables the submenu.
	app.call("track.add", {{"type", "audio"}});
	app.call("project.save", {{"path", one.u8string()}});
	REQUIRE(app.waitUntil([&] { return recentItems() == std::vector<std::string>{"One"}; }));
	CHECK(!disabled(app, "#recent-projects-submenu"));
	app.call("track.add", {{"type", "audio"}});
	app.call("project.save", {{"path", two.u8string()}});
	REQUIRE(app.waitUntil([&] { return recentItems() == std::vector<std::string>{"Two", "One"}; }));

	// Choosing a project asks about unsaved changes; Cancel keeps the project, Discard opens the chosen one.
	app.call("track.add", {{"type", "audio"}});
	REQUIRE(app.waitUntil([&app] { return app.call("project.revision").at("modified").get<bool>(); }));
	openRecent(2);
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#discard-changes-dialog").empty(); }));
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#discard-changes-dialog").empty(); }));
	CHECK(app.call("project.get").at("tracks").size() == 3);
	openRecent(2);
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#discard-changes-dialog").empty(); }));
	click(app, "#discard-changes");
	const std::string onePath = std::filesystem::absolute(one).u8string();
	REQUIRE(app.waitUntil([&app, &onePath] { return app.call("project.location").at("file") == onePath; }));
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return recentItems() == std::vector<std::string>{"One", "Two"}; }));

	// A new project keeps the list.
	app.call("project.new");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").empty(); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(recentItems() == std::vector<std::string>{"One", "Two"});

	// Forgetting projects elsewhere updates the submenu, which is empty and disabled once none is left.
	app.call("project.forgetRecent", {{"file", std::filesystem::absolute(two).u8string()}});
	REQUIRE(app.waitUntil([&] { return recentItems() == std::vector<std::string>{"One"}; }));
	app.call("project.forgetRecent");
	REQUIRE(app.waitUntil([&] { return recentItems().empty(); }));
	REQUIRE(app.waitUntil([&app] { return disabled(app, "#recent-projects-submenu"); }));

	// A recent project whose file is gone isn't listed; one whose file is the only one left disables the submenu.
	const std::filesystem::path three = dir.path() / "Three.dawproject";
	const std::filesystem::path four = dir.path() / "Four.dawproject";
	app.call("project.save", {{"path", three.u8string()}});
	REQUIRE(app.waitUntil([&] { return recentItems() == std::vector<std::string>{"Three"}; }));
	std::error_code error;
	std::filesystem::remove(three, error);
	CHECK(!error);
	app.call("project.save", {{"path", four.u8string()}});
	REQUIRE(app.waitUntil([&] { return recentItems() == std::vector<std::string>{"Four"}; }));
	app.call("project.forgetRecent", {{"file", std::filesystem::absolute(four).u8string()}});
	REQUIRE(app.waitUntil([&] { return recentItems().empty(); }));
	REQUIRE(app.waitUntil([&app] { return disabled(app, "#recent-projects-submenu"); }));
}

TEST_CASE(
	"the main menu's items follow a release's selection and an item's own command without a step of the shell", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	app.call("midiPart.add", {{"track", track.at("id")}, {"position", 0}, {"length", 1920}});
	ui::EventLanes* lanes = nullptr;
	REQUIRE(app.waitUntil(
		[&app, &lanes]
		{
			lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && !lanes->lanes().empty() && !lanes->lanes()[0].events.empty();
		}));
	const std::string quantize = "menuitem[command=\"edit.quantize\"]";
	REQUIRE(disabled(app, quantize));
	const auto select = [&app](const char* command)
	{
		click(app, "#menu-bar button[menu=edit-menu]");
		app.ui().move(std::nullopt, {"#select-submenu", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
		app.ui().click(std::nullopt, {std::string("menuitem[command=\"") + command + "\"]", 0, std::nullopt},
			ui::MouseButton::Left, 1, {});
	};

	// Edit > Select > All and None: Quantize follows right after the click on the item.
	select("edit.selectAll");
	CHECK(!disabled(app, quantize));
	select("edit.selectNone");
	CHECK(disabled(app, quantize));

	// A Ctrl-click on the part selects it, and another one takes it out of the selection when the button is released.
	const ui::TimeSpan& part = lanes->lanes()[0].events[0];
	const ui::Target middle{"", 0,
		ui::Point{static_cast<int>(lanes->GetAbsoluteLeft() + ((part.start + part.end()) / 2.0)),
			static_cast<int>(lanes->GetAbsoluteTop() + (lanes->lanes()[0].height / 2.0F))}};
	app.ui().click(std::nullopt, middle, ui::MouseButton::Left, 1, {"ctrl"});
	CHECK(!disabled(app, quantize));
	if (auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface()))
		clock->advance(1.0); // no double click
	app.ui().click(std::nullopt, middle, ui::MouseButton::Left, 1, {"ctrl"});
	CHECK(disabled(app, quantize));
}

// A click's own listeners may change what the clicked item can do: the menu follows them before it looks for the
// item (#1120, #1176), as far as they ran before the menu's listener on the document (#1233).
TEST_CASE("the main menu follows what a click's listeners changed before it runs the clicked item", "[unit]")
{
	// Lets the command run; it outlives the documents it listens to.
	bool enabled = false;
	class Enabler final : public Rml::EventListener
	{
	public:
		explicit Enabler(bool& enabled) : m_enabled(enabled) {}
		void ProcessEvent(Rml::Event& /*event*/) override { m_enabled = true; }

	private:
		bool& m_enabled;
	} enabler(enabled);
	engine::Engine engine;
	test::FakeUi fake({{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 1.0F}});
	ui::Window& window = fake.shell.open(ui::WindowSpec{});
	ui::EngineBinding binding(engine);
	ui::KeyCommands keys(engine, binding);
	int runs = 0;
	keys.add({"test.command", "A test command.", [&runs](ui::Window& /*window*/, Rml::Element* /*zone*/) { ++runs; }});
	keys.enableWhen("test.command", [&enabled](ui::Window& /*window*/, Rml::Element* /*zone*/) { return enabled; });
	Rml::ElementDocument* document = window.context().LoadDocumentFromMemory(
		R"(<rml><head><style>body { width: 100%; height: 100%; } menuitem { display: block; height: 20dp; }</style>)"
		R"(</head><body><menuitem id="item" command="test.command"/></body></rml>)");
	REQUIRE(document != nullptr);
	document->Show();
	Rml::Element* item = document->GetElementById("item");
	REQUIRE(item != nullptr);
	const auto click = [&fake]
	{ ui::Automation(fake.shell).click(std::nullopt, {"#item", 0, std::nullopt}, ui::MouseButton::Left, 1, {}); };

	// The item's own listener lets its command run, before the menu's listener on the document.
	item->AddEventListener(Rml::EventId::Click, &enabler);
	{
		const ui::MainMenu menu(keys, window, *document);
		REQUIRE(item->HasAttribute("disabled"));
		click();
		CHECK(runs == 1);
		CHECK(!item->HasAttribute("disabled"));
	}
	item->RemoveEventListener(Rml::EventId::Click, &enabler);

	// So does a listener on the document added before the menu.
	enabled = false;
	document->AddEventListener(Rml::EventId::Click, &enabler);
	{
		const ui::MainMenu menu(keys, window, *document);
		REQUIRE(item->HasAttribute("disabled"));
		click();
		CHECK(runs == 2);
	}
	document->RemoveEventListener(Rml::EventId::Click, &enabler);

	// One added to the document after the menu runs once the menu has looked for the item: that click doesn't run the
	// command. The update after the input, as the app does it, enables the item, and the next click runs it.
	enabled = false;
	{
		ui::MainMenu menu(keys, window, *document);
		fake.shell.onInputHandled([&menu] { menu.update(); });
		document->AddEventListener(Rml::EventId::Click, &enabler);
		REQUIRE(item->HasAttribute("disabled"));
		click();
		CHECK(runs == 2);
		CHECK(!item->HasAttribute("disabled"));
		click();
		CHECK(runs == 3);
		document->RemoveEventListener(Rml::EventId::Click, &enabler);
		fake.shell.onInputHandled({});
	}

	// A capture phase listener of the document added after the menu runs before the menu's listener, which looks for
	// the item in the target phase or later: that click runs the command.
	enabled = false;
	{
		const ui::MainMenu menu(keys, window, *document);
		document->AddEventListener(Rml::EventId::Click, &enabler, true);
		REQUIRE(item->HasAttribute("disabled"));
		click();
		CHECK(runs == 4);
		CHECK(!item->HasAttribute("disabled"));
		document->RemoveEventListener(Rml::EventId::Click, &enabler, true);
	}
	document->Close();
}

// The menu's update runs in every frame (#1901): it asks each command once per zone whether it can run, a click asks
// only the clicked item's, and the keys are worked out and written again only when the bindings change.
TEST_CASE("the main menu asks each command once per update and writes keys only when the bindings change", "[unit]")
{
	engine::Engine engine;
	test::FakeUi fake({{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 1.0F}});
	ui::Window& window = fake.shell.open(ui::WindowSpec{});
	ui::EngineBinding binding(engine);
	ui::KeyCommands keys(engine, binding);
	int asked = 0;
	int runs = 0;
	for (const char* id : {"test.first", "test.second"})
	{
		keys.add({id, "A test command.", [&runs](ui::Window& /*window*/, Rml::Element* /*zone*/) { ++runs; }});
		keys.enableWhen(id,
			[&asked](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				++asked;
				return true;
			});
	}
	keys.bind({"Mod+1", "test.first"});
	keys.bind({"Mod+2", "test.second"});
	Rml::ElementDocument* document = window.context().LoadDocumentFromMemory(
		R"(<rml><head><style>body { width: 100%; height: 100%; } menuitem { display: block; height: 20dp; }</style>)"
		R"(</head><body><menuitem id="first" command="test.first"/><menuitem id="second" command="test.second"/>)"
		R"(<menuitem id="again" command="test.first"/></body></rml>)");
	REQUIRE(document != nullptr);
	document->Show();
	{
		ui::MainMenu menu(keys, window, *document);
		Rml::Element* first = document->QuerySelector("#first .menu-keys");
		Rml::Element* second = document->QuerySelector("#second .menu-keys");
		REQUIRE(first != nullptr);
		REQUIRE(second != nullptr);
		CHECK(first->GetInnerRML() == keyName("Mod+1"));
		CHECK(second->GetInnerRML() == keyName("Mod+2"));

		// The third item, apart from the first, has the first's command in the same zone: it adds no ask.
		asked = 0;
		menu.update();
		CHECK(asked == 2);
		asked = 0;
		ui::Automation(fake.shell).click(std::nullopt, {"#first", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		CHECK(asked == 1);
		CHECK(runs == 1);

		// The menu compares the keys with what it wrote, not with the DOM: while the bindings stay, it writes nothing.
		first->SetInnerRML("first");
		second->SetInnerRML("second");
		menu.update();
		CHECK(first->GetInnerRML() == "first");
		CHECK(second->GetInnerRML() == "second");
		// Mod+2 runs test.first now: the first item gains it and the second loses it.
		keys.bind({"Mod+2", "test.first"});
		menu.update();
		CHECK(first->GetInnerRML() == keyName("Mod+1") + ", " + keyName("Mod+2"));
		CHECK(second->GetInnerRML().empty());
	}
	document->Close();
}

// For the OS's menu bar, which every window shares (#443).
TEST_CASE("with a bar window, the menu bar's items run there in its focus zone and the other items in the menu's own",
	"[unit]")
{
	engine::Engine engine;
	test::FakeUi fake({{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 1.0F}});
	ui::Window& own = fake.shell.open(ui::WindowSpec{});
	ui::Window& other = fake.shell.open(ui::WindowSpec{});
	ui::EngineBinding binding(engine);
	ui::KeyCommands keys(engine, binding);
	std::vector<std::string> ran;
	const auto place = [&own](const ui::Window& window, const Rml::Element* zone)
	{
		return std::string(&window == &own ? "own " : "other ") +
			(zone != nullptr ? zone->GetAttribute<Rml::String>("focuszone", "") : "none");
	};
	keys.add({"test.command", "A test command.",
		[&](ui::Window& window, Rml::Element* zone) { ran.push_back(place(window, zone)); }});
	bool enabledInOther = true;
	keys.enableWhen(
		"test.command", [&](ui::Window& window, Rml::Element* /*zone*/) { return &window == &own || enabledInOther; });
	keys.bind({"Mod+1", "test.command"});
	Rml::ElementDocument* document = own.context().LoadDocumentFromMemory(
		R"(<rml><head/><body focuszone="project"><menubar><button menu="bar-menu">Bar</button></menubar>)"
		R"(<menu id="bar-menu"><menuseparator/><menuitem id="in-bar" command="test.command"> In  <span>Bar</span>)"
		R"(</menuitem><menuseparator/><menuseparator/><menuitem class="hidden">Hidden</menuitem>)"
		R"(<menuitem checked="">More<menu><menuitem disabled="">Inner</menuitem></menu></menuitem><menuseparator/>)"
		R"(</menu><menu id="list-menu"><menuitem>List<menu id="list"/></menuitem></menu>)"
		R"(<menuitem id="outside" command="test.command"/></body></rml>)");
	REQUIRE(document != nullptr);
	document->Show();
	Rml::ElementDocument* editor = other.context().LoadDocumentFromMemory(
		R"(<rml><head/><body><div focuszone="editor"><button id="note"/></div></body></rml>)");
	REQUIRE(editor != nullptr);
	editor->Show();
	REQUIRE(editor->GetElementById("note")->Focus());
	{
		ui::Window* focused = &other;
		ui::MainMenu menu(keys, own, *document, [&focused]() -> ui::Window& { return *focused; });
		const auto disabled = [document](const char* id)
		{ return document->GetElementById(id)->HasAttribute("disabled"); };
		CHECK(!disabled("in-bar"));
		enabledInOther = false;
		menu.update();
		CHECK(disabled("in-bar"));
		CHECK(!disabled("outside"));
		enabledInOther = true;

		std::vector<std::function<void()>> posted;
		const auto later = [&posted](std::function<void()> task) { posted.push_back(std::move(task)); };
		const std::vector<ui::SystemMenuBar::Menu> menus = menu.systemMenus();
		REQUIRE(menus.size() == 2);
		CHECK(menus[1].id == "bar-menu");
		CHECK(menus[1].title == "Bar");
		const std::vector<ui::SystemMenuItem> items = menu.systemItems("bar-menu", later);
		REQUIRE(items.size() == 3);
		CHECK(items[0].text == "In Bar"); // without its keys, and the separator before it
		CHECK(items[0].enabled);
		CHECK(items[0].key == std::optional(ui::parseKeys("Mod+1")));
		CHECK(items[1].text.empty()); // one separator, not two and one for the hidden item
		CHECK(items[2].text == "More");
		CHECK(items[2].checked);
		CHECK(!items[2].choose);
		REQUIRE(items[2].items.size() == 1); // and none at the end
		CHECK(items[2].items[0].text == "Inner");
		CHECK(!items[2].items[0].enabled);
		CHECK(menu.systemItems("no-menu", later).empty());

		items[0].choose();
		CHECK(ran.empty()); // it only posts
		REQUIRE(posted.size() == 1);
		posted[0]();
		CHECK(ran == std::vector<std::string>{"other editor"});
		document->GetElementById("outside")->Click();
		CHECK(ran.back() == "own project");
		focused = &own;
		posted[0]();
		CHECK(ran.back() == "own project");
		CHECK(ran.size() == 3);

		// The shell works on while the OS's menu is open, and may build its items again: a chosen item clicks the one
		// that took its place, or nothing if there is none (#3099).
		Rml::Element* list = document->GetElementById("list");
		const std::string files = R"(<menuitem file="a">Same</menuitem><menuitem file="b">Same</menuitem>)";
		list->SetInnerRML(files);
		std::vector<std::string> opened;
		struct Opened final : Rml::EventListener
		{
			explicit Opened(std::vector<std::string>& files) : files(files) {}
			void ProcessEvent(Rml::Event& event) override
			{
				files.push_back(event.GetTargetElement()->GetAttribute<Rml::String>("file", ""));
			}
			std::vector<std::string>& files;
		} listener{opened};
		list->AddEventListener(Rml::EventId::Click, &listener);
		const std::vector<ui::SystemMenuItem> listed = menu.systemItems("list-menu", later).at(0).items;
		REQUIRE(listed.size() == 2);
		const auto choose = [&](size_t index)
		{
			posted.clear();
			listed.at(index).choose();
			posted.at(0)();
		};
		list->SetInnerRML(R"(<menuitem file="new">Same</menuitem>)" + files);
		choose(1);
		CHECK(opened == std::vector<std::string>{"b"});
		list->SetInnerRML(R"(<menuitem file="a" disabled>Same</menuitem>)");
		choose(0); // can't run now
		choose(1); // gone
		CHECK(opened == std::vector<std::string>{"b"});

		// An item is known again whatever its check mark shows, which may be a class, as the track versions have it.
		list->SetInnerRML(
			R"(<menuitem class="v checked" file="1">One</menuitem><menuitem class="v" file="2">Two</menuitem>)");
		const std::vector<ui::SystemMenuItem> versions = menu.systemItems("list-menu", later).at(0).items;
		REQUIRE(versions.size() == 2);
		CHECK(versions[0].checked);
		CHECK(!versions[1].checked);
		list->SetInnerRML(
			R"(<menuitem class="v" file="1">One</menuitem><menuitem class="v checked" file="2">Two</menuitem>)");
		opened.clear();
		for (const ui::SystemMenuItem& version : versions)
		{
			posted.clear();
			version.choose();
			posted.at(0)();
		}
		CHECK(opened == std::vector<std::string>{"1", "2"});
		list->RemoveEventListener(Rml::EventId::Click, &listener);

		// Key commands don't run while a modal document has the focus, so neither do the items, nor those of a menu
		// that opened before the document did.
		focused = &other;
		const std::vector<ui::SystemMenuItem> before = menu.systemItems("bar-menu", later);
		REQUIRE(before.at(0).enabled);
		editor->Show(Rml::ModalFlag::Modal, Rml::FocusFlag::Auto);
		posted.clear();
		before[0].choose();
		posted.at(0)();
		CHECK(ran.size() == 3);
		CHECK(!menu.systemItems("bar-menu", later).at(0).enabled);
	}
	editor->Close();
	document->Close();
}

// What macOS shows in its menu bar (macmenubar_tests.mm has the menu bar itself).
TEST_CASE("the OS's menu bar takes over the project window's menus and hides the windows' menu bars (#443)", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	CHECK_THROWS(app.ui().menuBar({}));
	app.appUi().useSystemMenuBar();
	app.shell().step(std::chrono::milliseconds(0));

	CHECK(!shown(app, "#menu-bar"));
	CHECK(!app.keys().canRun("window.menuBar", app.main(), nullptr));
	click(app, "#window-layout");
	REQUIRE(shown(app, "#window-layout-menu"));
	CHECK(!shown(app, "menuitem[toggle=menuBar]"));
	CHECK(!shown(app, "#window-layout-menu > menuseparator:nth-child(2)"));
	CHECK(shown(app, "menuitem[toggle=channel]"));
	app.ui().key(std::nullopt, "Escape");

	const Json menus = app.ui().menuBar({}).at("menus");
	std::vector<std::string> titles;
	for (const Json& menu : menus)
		titles.push_back(menu.at("text").get<std::string>());
	CHECK(titles ==
		std::vector<std::string>{"Kuhbeat", "File", "Edit", "Media", "Project", "Audio", "MIDI", "Transport", "Studio",
			"Workspaces", "Window", "Help"});
	const auto item = [&app](size_t menu, const std::string& text)
	{
		const Json shown = app.ui().menuBar({}).at("menus").at(menu).at("items");
		const auto found = std::find_if(shown.begin(), shown.end(),
			[&text](const Json& entry) { return entry.value("text", std::string()) == text; });
		return found == shown.end() ? Json() : *found;
	};
	// Preferences and Quit are in the application menu only.
	CHECK(menus.at(0).at("items").size() == 2);
	CHECK(item(0, "Preferences...").at("enabled") == true);
	CHECK(item(0, "Quit").at("key") == keyName("Mod+Q"));
	CHECK(item(1, "Quit").is_null());
	CHECK(item(2, "Preferences...").is_null());
	CHECK(item(1, "Import").at("items").at(0).at("text") == "Audio File...");
	CHECK(item(8, "Studio Setup...").at("enabled") == true);

	// Items follow what their command can do, and what the user has.
	CHECK(item(2, "Undo").at("enabled") == false);
	CHECK(item(2, "Undo").at("key") == keyName("Mod+Z"));
	app.call("track.add", {{"type", "audio"}});
	REQUIRE(app.waitUntil([&] { return item(2, "Undo").at("enabled") == true; }));
	app.ui().menuBar({"Edit", "Undo"});
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").empty(); }));
	CHECK_THROWS_WITH(app.ui().menuBar({"Edit", "Undone"}), ContainsSubstring("Undone"));
	CHECK_THROWS_WITH(app.ui().menuBar({"File", "Import"}), ContainsSubstring("Import"));

	app.ui().menuBar({"Studio", "Studio Setup..."});
	REQUIRE(app.waitUntil(
		[&app]
		{
			const ui::WindowId settings = app.appUi().settingsWindow();
			return app.shell().find(settings) != nullptr &&
				!app.ui().dom(settings, "#studio-setup", 0).at("elements").empty();
		}));
	app.ui().close(app.appUi().settingsWindow(), false);
	REQUIRE(app.waitUntil([&app] { return app.shell().windows().size() == 1; }));

	// Nor does an item run on the project behind a file dialog, until it is answered.
	app.call("track.add", {{"type", "audio"}});
	REQUIRE(app.waitUntil([&] { return item(2, "Undo").at("enabled") == true; }));
	CHECK(item(1, "Save").at("enabled") == true);
	const std::vector<ui::SystemMenuItem> edit = app.shell().systemMenuBar()->items("edit-menu");
	const auto undo =
		std::find_if(edit.begin(), edit.end(), [](const ui::SystemMenuItem& entry) { return entry.text == "Undo"; });
	REQUIRE(undo != edit.end());
	REQUIRE(undo->enabled);
	app.shell().showOsFileDialogs(false);
	app.ui().menuBar({"File", "Open..."});
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(item(1, "Save").at("enabled") == false);
	CHECK(item(1, "Import").at("items").at(0).at("enabled") == false);
	CHECK(item(2, "Undo").at("enabled") == false);
	CHECK(item(0, "Quit").at("enabled") == false);
	// Not even one of a menu that opened before the dialog did (#3099).
	undo->choose();
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.call("project.get").at("tracks").size() == 1);
	REQUIRE(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {}));
	CHECK(item(1, "Save").at("enabled") == true);
	CHECK(item(2, "Undo").at("enabled") == true);

	// A mixer window has no menu bar either, nor the button that shows one.
	app.ui().menuBar({"Studio", "Mixer"});
	REQUIRE(app.waitUntil([&app] { return app.shell().windows().size() == 2; }));
	const ui::WindowId mixer = app.shell().windows().back()->id();
	const auto hidden = [&app, mixer](const std::string& selector)
	{
		const Json found = app.ui().dom(mixer, selector, 0).at("elements");
		return found.size() == 1 && found[0].at("visible") == false;
	};
	REQUIRE(app.waitUntil([&] { return hidden("#menu-bar"); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = app.ui().dom(mixer, "button[toggle=menuBar].hidden", 0).at("elements");
			return found.size() == 1;
		}));

	// Quit asks about the changed project, and no item runs until the question is answered.
	app.ui().menuBar({"Kuhbeat", "Quit"});
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#discard-changes-dialog").empty(); }));
	CHECK(item(1, "Save").at("enabled") == false);
	CHECK(item(0, "Quit").at("enabled") == false);
}

TEST_CASE("the main menu's update reports its time per frame", "[ui][slow][benchmark]")
{
	// A benchmark (#1901): the time of the main menu's update in an idle frame of the project window, with the default
	// key commands and with a key command of the user's for every command, so that a regression shows in the output.
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	ui::MainMenu* menu = app.appUi().mainMenu();
	REQUIRE(menu != nullptr);
	const auto time = [menu]
	{
		constexpr int frames = 200;
		const auto start = std::chrono::steady_clock::now();
		for (int frame = 0; frame < frames; ++frame)
			menu->update();
		const std::chrono::duration<double, std::milli> taken = std::chrono::steady_clock::now() - start;
		return taken.count() / frames;
	};
	const double defaults = time();

	std::vector<std::string> free;
	for (const char* modifiers : {"Mod+Alt+", "Mod+Alt+Shift+", "Ctrl+Alt+Shift+Meta+"})
	{
		for (char letter = 'A'; letter <= 'Z'; ++letter)
			free.push_back(modifiers + std::string(1, letter));
		for (int number = 1; number <= 24; ++number)
			free.push_back(modifiers + std::string("F") + std::to_string(number));
	}
	Json custom = Json::array();
	for (const Json& command : app.keys().commands())
	{
		if (free.empty())
			break;
		custom.push_back({{"command", command.at("command")}, {"parameters", command.at("parameters")},
			{"keys", Json::array({free.back()})}});
		free.pop_back();
	}
	app.keys().customize(custom, Json::array());
	menu->update();
	const double customized = time();
	WARN("The main menu's update in an idle frame: " << defaults << " ms with the default key commands, " << customized
													 << " ms with " << custom.size() << " key commands of the user's");
}

// ui::Automation runs the shell's input handler once after each input, once the input's listeners have run, so that
// the main menu's items show what any input changed before a script reads the DOM (#1173, #1233).
TEST_CASE("each input of the UI automation runs the shell's input handler once, after the input's listeners", "[unit]")
{
	std::vector<std::string> happened; // outlives the shell and the documents that write to it
	class Recorder final : public Rml::EventListener
	{
	public:
		explicit Recorder(std::vector<std::string>& happened) : m_happened(happened) {}
		void ProcessEvent(Rml::Event& event) override { m_happened.push_back(event.GetType()); }

	private:
		std::vector<std::string>& m_happened;
	} recorder(happened);
	test::FakeUi fake({{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 1.0F}});
	const ui::Window& window = fake.shell.open(ui::WindowSpec{});
	Rml::ElementDocument* document = window.context().LoadDocumentFromMemory(
		R"(<rml><head><style>body { width: 100%; height: 100%; }</style></head><body><input type="text" id="field"/></body></rml>)");
	REQUIRE(document != nullptr);
	document->Show();
	document->Focus();
	for (const char* type : {"mousemove", "mousedown", "mouseup", "click", "mousescroll", "keydown", "keyup",
			 "textinput", ui::g_fileDropEvent})
		document->AddEventListener(type, &recorder, true); // text fields stop text input from bubbling
	fake.shell.onUnusedKey(
		[&happened](ui::Window& /*window*/, const ui::KeyPress& /*keys*/) { happened.emplace_back("unused key"); });
	fake.shell.onKeyReleased(
		[&happened](ui::Window& /*window*/, const ui::KeyPress& /*keys*/) { happened.emplace_back("key released"); });
	fake.shell.onInputHandled([&happened] { happened.emplace_back("input handled"); });
	ui::Automation automation(fake.shell);

	// The last input ran the expected listeners and shell handlers in this order, and the input handler once, after
	// everything else.
	const auto handledAfter = [&happened](const std::vector<std::string>& expected)
	{
		INFO("happened: " << engine::Json(happened).dump());
		CHECK(std::count(happened.begin(), happened.end(), "input handled") == 1);
		CHECK((!happened.empty() && happened.back() == "input handled"));
		auto at = happened.begin();
		for (const std::string& one : expected)
		{
			INFO(one);
			at = std::find(at, happened.end(), one);
			REQUIRE(at != happened.end());
			++at;
		}
		happened.clear();
	};
	const auto point = [](int x, int y) { return ui::Target{"", 0, ui::Point{x, y}}; };

	automation.move(std::nullopt, point(100, 100));
	handledAfter({"mousemove"});
	automation.click(std::nullopt, point(110, 100), ui::MouseButton::Left, 1, {});
	handledAfter({"mousedown", "mouseup", "click"});
	automation.click(std::nullopt, point(110, 100), ui::MouseButton::Left, 2, {}); // a double click is one input
	handledAfter({"mousedown", "mouseup", "click", "mousedown", "mouseup", "click"});
	automation.drag(std::nullopt, point(120, 100), point(200, 150), {});
	handledAfter({"mousedown", "mousemove", "mouseup"});
	automation.press(std::nullopt, point(130, 100), ui::MouseButton::Left, {});
	handledAfter({"mousedown"});
	automation.release(std::nullopt, point(130, 100), ui::MouseButton::Left, {});
	handledAfter({"mouseup"});
	automation.wheel(std::nullopt, point(140, 100), 0.0F, 1.0F, {});
	handledAfter({"mousescroll"});
	automation.key(std::nullopt, "F2", ui::KeyAction::Press);
	handledAfter({"keydown", "unused key", "keyup", "key released"});
	automation.key(std::nullopt, "F2", ui::KeyAction::Down);
	handledAfter({"keydown", "unused key"});
	automation.key(std::nullopt, "F2", ui::KeyAction::Up);
	handledAfter({"keyup", "key released"});
	REQUIRE(document->GetElementById("field")->Focus()); // text goes only into a text field
	automation.text(std::nullopt, "a");
	handledAfter({"textinput"});
	automation.drop(std::nullopt, point(150, 100), {"/music/kick.wav"});
	handledAfter({ui::g_fileDropEvent});

	fake.shell.onInputHandled({});
	fake.shell.onKeyReleased({});
	fake.shell.onUnusedKey({});
	document->Close();
}

TEST_CASE("key commands say whether a command can run, for menu items", "[ui]")
{
	test::UiApp app;
	ui::KeyCommands& keys = app.keys();
	bool enabled = false;
	keys.add({"test.command", "A test command.", {}});
	CHECK(keys.canRun("test.command", app.main(), nullptr));
	CHECK(keys.canRun("transport.play", app.main(), nullptr));
	CHECK(!keys.canRun("test.missing", app.main(), nullptr));

	keys.enableWhen("test.command", [&enabled](ui::Window& /*window*/, Rml::Element* /*zone*/) { return enabled; });
	CHECK(!keys.canRun("test.command", app.main(), nullptr));
	enabled = true;
	CHECK(keys.canRun("test.command", app.main(), nullptr));
	CHECK_THROWS(keys.enableWhen("test.missing", {}));
}

TEST_CASE("the menu bar's menus follow the mouse and Left and Right, Alt opens them, and submenus have arrows", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();

	click(app, "#menu-bar button[menu=file-menu]");
	REQUIRE(shown(app, "#file-menu"));
	CHECK(shown(app, "#import-submenu > .menu-arrow"));
	CHECK(elements(app, "menuitem[command=\"file.save\"] .menu-arrow").empty());
	app.ui().move(std::nullopt, {"#menu-bar button[menu=edit-menu]", 0, std::nullopt});
	CHECK(!shown(app, "#file-menu"));
	REQUIRE(shown(app, "#edit-menu"));
	app.ui().move(std::nullopt, {"#menu-bar", 0, ui::Point{0, 0}});
	app.ui().key(std::nullopt, "Right");
	CHECK(!shown(app, "#edit-menu"));
	CHECK(shown(app, "#media-menu"));
	app.ui().key(std::nullopt, "Left");
	CHECK(shown(app, "#edit-menu"));
	app.ui().key(std::nullopt, "Escape");
	CHECK(!shown(app, "#edit-menu"));

#ifndef __APPLE__
	app.ui().key(std::nullopt, "Alt");
	CHECK(shown(app, "#file-menu"));
	app.ui().key(std::nullopt, "Alt");
	CHECK(!shown(app, "#file-menu"));
#endif
}

TEST_CASE("the menu bar shows and hides like the project window's strips, and File > Quit quits", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0)); // fit the toolbar before clicking Window Layout

	// Show Menu Bar, in the Set up Window Layout menu.
	click(app, "#window-layout");
	click(app, "menuitem[toggle=menuBar]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#menu-bar"); }));
	app.keys().run("window.menuBar", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#menu-bar"); }));

	CHECK(keysOf(app, "menuitem[command=\"file.quit\"]") == keyName("Mod+Q"));
	click(app, "#menu-bar button[menu=file-menu]");
	click(app, "menuitem[command=\"file.quit\"]");
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
}

#ifdef _WIN32
namespace
{
	HWND hwndOf(ui::WindowId window)
	{
		return static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(ui::SdlWindowSystem::sdlWindow(window)),
			SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
	}

	// The id of Show Menu Bar in the window's system menu, the context menu of its title bar; 0 without it.
	UINT showMenuBar(ui::WindowId window)
	{
		HMENU menu = GetSystemMenu(hwndOf(window), FALSE);
		for (int i = 0; i < GetMenuItemCount(menu); ++i)
		{
			std::array<wchar_t, 64> text{};
			GetMenuStringW(menu, static_cast<UINT>(i), text.data(), static_cast<int>(text.size()), MF_BYPOSITION);
			if (std::wstring(text.data()) == L"Show Menu Bar")
				return GetMenuItemID(menu, i);
		}
		return 0;
	}

	bool menuBarChecked(ui::WindowId window)
	{
		return (GetMenuState(GetSystemMenu(hwndOf(window), FALSE), showMenuBar(window), MF_BYCOMMAND) & MF_CHECKED) !=
			0;
	}
}
#endif

TEST_CASE("the mixer and editor windows have reduced menus whose menu bars show and hide (#444)", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 192000}})
							  .at("part")
							  .at("id")
							  .get<uint64_t>();
	const auto shownIn = [&app](ui::WindowId window, const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 0).at("elements");
		return found.size() == 1 && found[0].at("visible").get<bool>();
	};
	const auto clickIn = [&app](ui::WindowId window, const std::string& selector)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	// Show Menu Bar in the window's title bar context menu, picked as the user would; elsewhere window.menuBar, which
	// it runs.
	const auto toggle = [&app](ui::WindowId window)
	{
#ifdef _WIN32
		REQUIRE(showMenuBar(window) != 0);
		SendMessageW(hwndOf(window), WM_SYSCOMMAND, showMenuBar(window), 0);
		app.shell().step(std::chrono::milliseconds(0));
#else
		app.keys().run("window.menuBar", Json::object(), *app.shell().find(window), nullptr);
#endif
	};
	// The menu bar, hidden at first (the editor window's only where the title bar's context menu can show it, #2092),
	// shows from the title bar's context menu, hides and shows again; Edit > Undo takes back the track added last.
	const auto check = [&](ui::WindowId window, bool shownAtFirst)
	{
		REQUIRE(app.waitUntil([&] { return !app.ui().dom(window, "#menu-bar", 0).at("elements").empty(); }));
		CHECK(shownIn(window, "#menu-bar") == shownAtFirst);
		if (shownAtFirst)
		{
			toggle(window);
			REQUIRE(app.waitUntil([&] { return !shownIn(window, "#menu-bar"); }));
		}
		toggle(window);
		REQUIRE(app.waitUntil([&] { return shownIn(window, "#menu-bar"); }));
#ifdef _WIN32
		CHECK(menuBarChecked(window));
#endif
		toggle(window);
		REQUIRE(app.waitUntil([&] { return !shownIn(window, "#menu-bar"); }));
#ifdef _WIN32
		CHECK(!menuBarChecked(window));
#endif
		toggle(window);
		REQUIRE(app.waitUntil([&] { return shownIn(window, "#menu-bar"); }));
		app.call("track.add", {{"type", "audio"}});
		REQUIRE(app.waitUntil([&] { return app.call("project.get").at("tracks").size() == 2; }));
		clickIn(window, "#menu-bar button[menu=edit-menu]");
		REQUIRE(shownIn(window, "#edit-menu"));
		REQUIRE(app.waitUntil(
			[&]
			{
				return app.ui().dom(window, "menuitem[command=\"history.undo\"][disabled]", 0).at("elements").empty();
			}));
		clickIn(window, "menuitem[command=\"history.undo\"]");
		REQUIRE(app.waitUntil([&] { return app.call("project.get").at("tracks").size() == 1; }));
	};

	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.appUi().mixer(1) != nullptr; }));
	const ui::WindowId mixer = app.appUi().mixerWindow(1);
	check(mixer, false);
	// The mixer window's Set up Window Layout pane has Menu Bar too: GNUbase's own addition for platforms whose
	// title bar has no Show Menu Bar item (reference manual p. 55).
	clickIn(mixer, "#mixer-layout");
	clickIn(mixer, "button[toggle=menuBar]");
	REQUIRE(app.waitUntil([&] { return !shownIn(mixer, "#menu-bar"); }));
	CHECK(shownIn(app.main().id(), "#menu-bar")); // each window has its own

	app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
	REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow() != nullptr; }));
#ifdef _WIN32
	check(app.appUi().editorWindowId(), false);
#else
	check(app.appUi().editorWindowId(), true); // the editor window has no Set up Window Layout pane with Menu Bar
#endif
}

TEST_CASE("the main menu refuses items with a command it doesn't know or parameters the command doesn't take (#446)",
	"[unit]")
{
	engine::Engine engine;
	test::FakeUi fake({{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 1.0F}});
	ui::Window& window = fake.shell.open(ui::WindowSpec{});
	ui::EngineBinding binding(engine);
	ui::KeyCommands keys(engine, binding);
	keys.add({"view.zoomIn", "Zooms in.", {}});
	const auto load = [&window](const std::string& items)
	{ return window.context().LoadDocumentFromMemory("<rml><body><menu>" + items + "</menu></body></rml>"); };
	const std::string good =
		R"(<menuitem command="transport.play">Start</menuitem>)"
		R"(<menuitem command="transport.locate" parameters='{"target": "leftLocator"}'>L</menuitem>)"
		R"(<menuitem command="view.zoomIn">Zoom In</menuitem>)";

	Rml::ElementDocument* document = load(good);
	REQUIRE(document != nullptr);
	CHECK_NOTHROW(std::make_unique<ui::MainMenu>(keys, window, *document));
	document->Close();

	struct Bad
	{
		const char* item;
		const char* named; // in the message
	};
	const Bad bad[] = {
		{R"(<menuitem command="transport.ply">Start</menuitem>)", "transport.ply"},
		{R"(<menuitem command="">Nothing</menuitem>)", "no command"},
		{R"(<menuitem command="transport.locate" parameters='{"target": 5}'>L</menuitem>)", "target"},
		{R"(<menuitem command="transport.locate" parameters='{"traget": "leftLocator"}'>L</menuitem>)", "traget"},
		{R"(<menuitem command="view.zoomIn" parameters='{"factor": 2}'>Zoom In</menuitem>)", "view.zoomIn"},
		{R"(<menuitem command="transport.play" parameters='{"target"'>Start</menuitem>)", "JSON object"},
		{R"(<menuitem command="transport.play" parameters='[]'>Start</menuitem>)", "JSON object"},
	};
	for (const Bad& item : bad)
	{
		INFO(item.item);
		document = load(good + item.item);
		REQUIRE(document != nullptr);
		CHECK_THROWS_AS(std::make_unique<ui::MainMenu>(keys, window, *document), std::invalid_argument);
		CHECK_THROWS_WITH(std::make_unique<ui::MainMenu>(keys, window, *document), ContainsSubstring(item.named));
		// The document is as it was: no item got its keys.
		CHECK(document->QuerySelector(".menu-keys") == nullptr);
		document->Close();
	}
}

TEST_CASE(
	"the command items of every shipped document name commands that exist, with parameters they take (#446)", "[ui]")
{
	test::UiApp app({900, 640});
	// The documents whose menus and buttons run commands attach without throwing: the project window's menu bar and
	// transport bar, the transport panel and the time display window.
	app.appUi().showProject();
	app.appUi().toggleTransportPanel();
	CHECK(app.appUi().transportPanel() != nullptr);
	app.appUi().toggleTimeDisplay();
	CHECK(app.appUi().timeDisplay() != nullptr);

	// And so does every item in the documents and fragments in resources/ui, whatever attaches them.
	const ui::KeyCommands& keys = app.keys();
	int items = 0;
	int calls = 0;
	const std::regex uiCommand(R"(ui\.command\s*\{\s*command\s*=\s*['"]([^'"]*)['"]\s*\})");
	for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "ui"))
	{
		if (entry.path().extension() != ".rml")
			continue;
		INFO(entry.path().filename().u8string());
		const std::string text = test::readText(entry.path());
		const bool fragment = text.find("<rml") == std::string::npos; // such as transport.rml
		Rml::ElementDocument* document = app.main().context().LoadDocumentFromMemory(
			fragment ? std::string("<rml><body/></rml>") : text, entry.path().generic_u8string());
		REQUIRE(document != nullptr);
		if (fragment)
			document->SetInnerRML(text);
		Rml::ElementList found;
		document->QuerySelectorAll(found, "[command]");
		for (const Rml::Element* element : found)
		{
			const auto command = element->GetAttribute<Rml::String>("command", "");
			const auto parameters = element->GetAttribute<Rml::String>("parameters", "{}");
			INFO(command << " " << parameters);
			CHECK_NOTHROW(keys.check(command, Json::parse(parameters, nullptr, false)));
			++items;
		}
		document->Close();

		// Buttons that run a key command from Lua: gnubase.ui.command{command = 'project.addTrack'}.
		for (auto call = std::sregex_iterator(text.begin(), text.end(), uiCommand); call != std::sregex_iterator();
			++call)
		{
			const std::string command = (*call)[1].str();
			INFO(command);
			CHECK_NOTHROW(keys.check(command, Json::object()));
			++calls;
		}
	}
	CHECK(items > 100);
	CHECK(calls >= 3);
}

TEST_CASE("a transport window whose controls are refused closes again (#669)", "[ui]")
{
	struct Broken
	{
		const char* file; // in resources/ui
		const char* from;
		const char* to;
		bool panel; // the transport panel, otherwise the time display window
	};
	const Broken broken[] = {
		// A button with a command that doesn't exist, in the transport controls that fill the transport panel.
		{"transport.rml", R"(command="locate.nextMarker")", R"(command="locate.nextMarkr")", true},
		// A menu item that gives a UI command parameters, in the time display window's context menu.
		{"time-display.rml", R"(command="timeDisplay.increaseSize")",
			R"(command="timeDisplay.increaseSize" parameters='{"steps": 2}')", false},
	};
	for (const Broken& each : broken)
	{
		INFO(each.file);
		const test::TempDir folder;
		const std::filesystem::path resources = test::patchedResources(folder.path(), each.file, each.from, each.to);

		// The project window isn't shown: the broken transport.rml would refuse its transport bar too.
		test::UiApp app({900, 640}, resources);
		app::AppUi& appUi = app.appUi();
		const auto toggleBroken = [&appUi, &each]
		{
			if (each.panel)
				appUi.toggleTransportPanel();
			else
				appUi.toggleTimeDisplay();
		};
		const auto brokenShown = [&appUi, &each]
		{ return each.panel ? appUi.transportPanel() != nullptr : appUi.timeDisplay() != nullptr; };

		// Twice, as F2 pressed again would: the window opens, its controls are refused and it closes again.
		for (int attempt = 0; attempt < 2; ++attempt)
		{
			toggleBroken();
			app.shell().step(std::chrono::milliseconds(0));
			CHECK(!brokenShown());
			CHECK(app.shell().windows().size() == 1);
		}

		// The other window, whose controls are fine, opens from the same copy.
		if (each.panel)
			appUi.toggleTimeDisplay();
		else
			appUi.toggleTransportPanel();
		app.shell().step(std::chrono::milliseconds(0));
		CHECK((each.panel ? appUi.timeDisplay() != nullptr : appUi.transportPanel() != nullptr));
		CHECK(app.shell().windows().size() == 2);
	}
}

TEST_CASE("Audio Advanced slice menu entries follow the audio selection and edit with undo", "[ui]")
{
	struct Case
	{
		const char* command;
		int64_t length;
		int64_t expected;
	};
	for (const Case& each : {Case{"audio.closeGapsCrossfade", 48000, 96480},
			 Case{"audio.closeGapsTimeStretch", 48000, 96000}, Case{"audio.deleteOverlaps", 120000, 96000}})
	{
		CAPTURE(each.command);
		const test::TempDir dir;
		test::Audio audio;
		audio.samples.assign(144000, 0.25F);
		const auto path = dir.path() / "slices.wav";
		test::writeWav(path, audio);
		test::UiApp app({1000, 760});
		auto& display = app.appUi().showProject();
		app.call("project.save", {{"path", (dir.path() / "song.dawproject").u8string()}});
		const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
		const Json media = app.call("media.add", {{"path", path.u8string()}}).at("media").at("id");
		const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
		const auto add = [&](int64_t position, int64_t offset, int64_t length)
		{
			return app
				.call("audioEvent.add",
					{{"track", track}, {"clip", clip}, {"position", position}, {"offset", offset}, {"length", length}})
				.at("event")
				.at("id")
				.get<uint64_t>();
		};
		const uint64_t first = add(0, 0, each.length);
		const uint64_t second = add(96000, 48000, 24000);
		add(240000, 0, 24000); // An unselected event of the same clip must stay unchanged.
		const Json midiTrack = app.call("track.add", {{"type", "midi"}}).at("track").at("id");
		const uint64_t midi = app.call("midiPart.add", {{"track", midiTrack}, {"position", 0}, {"length", 960}})
								  .at("part")
								  .at("id")
								  .get<uint64_t>();
		REQUIRE(app.waitUntil(
			[&]
			{
				return display.project().at("audioEvents").size() == 3 && display.project().at("midiParts").size() == 1;
			}));
		const std::string item = "menuitem[command=\"" + std::string(each.command) + "\"]";
		const auto openMenu = [&]
		{
			click(app, "#menu-bar button[menu=audio-menu]");
			app.ui().move(std::nullopt, {"#audio-advanced-submenu", 0, std::nullopt});
			REQUIRE(app.waitUntil([&] { return shown(app, item); }));
		};
		display.select({});
		openMenu();
		CHECK(disabled(app, item));
		click(app, "#menu-bar button[menu=audio-menu]");
		display.select({midi});
		openMenu();
		CHECK(disabled(app, item));
		click(app, "#menu-bar button[menu=audio-menu]");
		display.select({first, second, midi});
		openMenu();
		CHECK(!disabled(app, item));
		const Json before = app.call("project.get");
		const size_t steps = app.call("history.get").at("steps").size();
		click(app, item);
		REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents")[0].at("length") == each.expected; }));
		const Json after = app.call("project.get");
		CHECK(after.at("audioEvents")[0].at("position") == 0);
		CHECK(after.at("audioEvents")[1].at("position") == 96000);
		CHECK(after.at("audioEvents")[1].at("offset") == 48000);
		CHECK(after.at("audioEvents")[1].at("length") == 24000);
		if (std::string(each.command) == "audio.closeGapsCrossfade")
		{
			CHECK(after.at("audioEvents")[1].at("crossfade").at("from") == first);
		}
		else
		{
			CHECK(after.at("audioEvents")[1] == before.at("audioEvents")[1]);
		}
		CHECK(after.at("audioEvents")[2] == before.at("audioEvents")[2]);
		CHECK(after.at("midiParts") == before.at("midiParts"));
		CHECK(app.call("history.get").at("steps").size() == steps + 1);
		app.call("history.undo");
		CHECK(app.call("project.get") == before);
		app.call("history.redo");
		CHECK(app.call("project.get") == after);
	}
}

TEST_CASE("Audio > Invert Phase On/Off toggles the phase of the selected audio events", "[ui]")
{
	// Reference manual pp. 276-277 (#2178): one item, which the manual names On/Off.
	const test::TempDir dir;
	test::Audio audio;
	audio.samples.assign(48000, 0.25F);
	const auto file = dir.path() / "tone.wav";
	test::writeWav(file, audio);
	test::UiApp app({1000, 760});
	auto& display = app.appUi().showProject();
	const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	const auto event =
		app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", 12000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 1; }));

	// The item is in the Audio menu under the manual's name, and one click inverts the selected audio events, in one
	// undo step.
	const std::string item = "menuitem[command=\"audio.invertPhase\"]";
	display.select({event});
	click(app, "#menu-bar button[menu=audio-menu]");
	REQUIRE(app.waitUntil([&] { return shown(app, item); }));
	CHECK(element(app, item).value("text", std::string()) == "Invert Phase On/Off");
	const Json before = app.call("project.get");
	const size_t steps = app.call("history.get").at("steps").size();
	click(app, item);
	REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents")[0].at("invertPhase") == true; }));
	CHECK(app.call("history.get").at("steps").size() == steps + 1);

	// The same item takes the phase back, since its value comes from the first selected audio event.
	click(app, "#menu-bar button[menu=audio-menu]");
	click(app, item);
	REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents")[0].at("invertPhase") == false; }));
	CHECK(app.call("project.get") == before);
	app.call("history.undo");
	CHECK(app.call("project.get").at("audioEvents")[0].at("invertPhase") == true);
	app.call("history.undo");
	CHECK(app.call("project.get") == before);
}

TEST_CASE("Audio Advanced edits hitpoint slices in the selected audio part", "[ui]")
{
	struct Case
	{
		const char* command;
		int64_t length;
		int64_t expected;
	};
	for (const Case& each : {Case{"audio.closeGapsCrossfade", 12000, 24480},
			 Case{"audio.closeGapsTimeStretch", 12000, 24000}, Case{"audio.deleteOverlaps", 30000, 24000}})
	{
		CAPTURE(each.command);
		const test::TempDir dir;
		test::Audio audio;
		audio.samples.assign(96000, 0.25F);
		const auto file = dir.path() / "slices.wav";
		test::writeWav(file, audio);
		test::UiApp app({1000, 760});
		auto& display = app.appUi().showProject();
		app.call("project.save", {{"path", (dir.path() / "song.dawproject").u8string()}});
		const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
		const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
		const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
		const Json event =
			app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}}).at("event").at("id");
		Json points = Json::array();
		for (const int64_t frame : {24000, 48000, 72000})
			points.push_back({{"position", frame}, {"peak", 0.0}, {"intensity", 1.0}});
		app.call("clip.setHitpoints", {{"clip", clip}, {"hitpoints", points}});
		const uint64_t part =
			app.call("event.fromHitpoints", {{"event", event}, {"create", "slices"}}).at("events")[0].get<uint64_t>();
		const Json slices = app.call("project.get").at("audioEvents");
		REQUIRE(slices.size() == 4);
		for (size_t i = 0; i < 3; ++i)
			app.call("audioEvent.set", {{"event", slices[i].at("id")}, {"length", each.length}});
		app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 200000}, {"length", 12000}});
		REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 5; }));
		display.select({part});
		app.ui().click(
			std::nullopt, {"#menu-bar button[menu=audio-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.ui().move(std::nullopt, {"#audio-advanced-submenu", 0, std::nullopt});
		const std::string item = "menuitem[command=\"" + std::string(each.command) + "\"]";
		REQUIRE(app.waitUntil(
			[&] { return app.ui().dom(std::nullopt, item, 0).at("elements")[0].at("visible").get<bool>(); }));
		const Json shown = app.ui().dom(std::nullopt, item, 0).at("elements")[0];
		REQUIRE(!shown.at("attributes").contains("disabled"));
		const Json before = app.call("project.get");
		const size_t steps = app.call("history.get").at("steps").size();
		const Json clicked = app.ui().click(std::nullopt, {item, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		const bool edited =
			app.waitUntil([&] { return display.project().at("audioEvents")[0].at("length") == each.expected; });
		INFO(clicked.dump());
		INFO(app.call("engine.commandLog").dump());
		REQUIRE(edited);
		const Json after = app.call("project.get");
		for (size_t i = 0; i < 3; ++i)
		{
			CHECK(after.at("audioEvents")[i].at("part") == part);
			CHECK(after.at("audioEvents")[i].at("length") == each.expected);
		}
		CHECK(after.at("audioEvents")[3].at("length") == 24000);
		CHECK(after.at("audioEvents")[4] == before.at("audioEvents")[4]);
		CHECK(after.at("audioParts") == before.at("audioParts"));
		CHECK(app.call("history.get").at("steps").size() == steps + 1);
		app.call("history.undo");
		CHECK(app.call("project.get") == before);
		app.call("history.redo");
		CHECK(app.call("project.get") == after);
	}
}

namespace
{
	// Holds the job after its first rendered slice, so progress and cleanup are checked with a file already written.
	class RenderedSliceHold
	{
	public:
		explicit RenderedSliceHold(engine::Engine& engine) : m_engine(engine)
		{
			m_engine.setJobProgressHook(
				[state = m_state](uint64_t job, const std::string& kind)
				{
					if (kind == "event.closeGaps" && ++state->calls == 2)
					{
						std::unique_lock lock(state->mutex);
						state->job = job;
						state->changed.wait(lock, [&] { return state->released; });
					}
				});
		}
		~RenderedSliceHold()
		{
			release();
			m_engine.setJobProgressHook({});
		}
		RenderedSliceHold(const RenderedSliceHold&) = delete;
		RenderedSliceHold& operator=(const RenderedSliceHold&) = delete;
		RenderedSliceHold(RenderedSliceHold&&) = delete;
		RenderedSliceHold& operator=(RenderedSliceHold&&) = delete;
		uint64_t job() const { return m_state->job.load(); }
		void release()
		{
			{
				const std::scoped_lock lock(m_state->mutex);
				m_state->released = true;
			}
			m_state->changed.notify_all();
		}

	private:
		struct State
		{
			int calls = 0; // job thread only
			std::atomic<uint64_t> job{0};
			std::mutex mutex;
			std::condition_variable changed;
			bool released = false; // guarded by mutex
		};
		engine::Engine& m_engine;
		std::shared_ptr<State> m_state = std::make_shared<State>();
	};
}

TEST_CASE("Audio Advanced shows Close Gaps progress and Cancel until the job ends", "[ui]")
{
	const bool cancel = GENERATE(false, true);
	const test::TempDir dir;
	test::Audio audio;
	audio.samples.assign(48000, 0.25F);
	const auto file = dir.path() / "slices.wav";
	test::writeWav(file, audio);
	test::UiApp app({1000, 760});
	auto& display = app.appUi().showProject();
	app.call("project.save", {{"path", (dir.path() / "song.dawproject").u8string()}});
	const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	std::vector<uint64_t> events;
	for (const int64_t position : {0, 24000, 48000})
		events.push_back(
			app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", position}, {"length", 12000}})
				.at("event")
				.at("id")
				.get<uint64_t>());
	REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 3; }));
	display.select(events);
	const Json before = app.call("project.get");
	const Json history = app.call("history.get");
	RenderedSliceHold held(app.engine());
	click(app, "#menu-bar button[menu=audio-menu]");
	app.ui().move(std::nullopt, {"#audio-advanced-submenu", 0, std::nullopt});
	click(app, "menuitem[command=audio.closeGapsTimeStretch]");
	REQUIRE(app.waitUntil([&] { return held.job() != 0; }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return shown(app, "#render-progress-dialog"); }));
	// Job events can still be waiting after every command result was handled.
	REQUIRE(app.waitUntil([&]
		{ return std::stod(element(app, "#render-progress").at("attributes").at("value").get<std::string>()) > 0.0; }));
	CHECK(std::stod(element(app, "#render-progress").at("attributes").at("value").get<std::string>()) > 0.0);
	CHECK_THAT(element(app, "#render-progress-file").at("text").get<std::string>(), ContainsSubstring("Closing gaps"));
	CHECK_THAT(element(app, "#render-progress-message").at("text").get<std::string>(), ContainsSubstring("wait"));
	const auto waveFiles = [&]
	{
		size_t files = 0;
		for (const auto& entry : std::filesystem::recursive_directory_iterator(dir.path()))
			if (entry.is_regular_file() && entry.path().extension() == ".wav")
				++files;
		return files;
	};
	CHECK(waveFiles() == 2); // The source and the first rendered slice.
	if (cancel)
	{
		click(app, "#render-progress-dialog button[result=cancel]");
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json commands = app.call("engine.commandLog").at("commands");
				return std::any_of(commands.begin(), commands.end(),
					[&](const Json& command)
					{
						return command.at("command") == "job.cancel" &&
							command.at("parameters").at("job") == held.job();
					});
			}));
	}
	held.release();
	engine::Client observer(app.engine());
	const Json finished = test::waitForJob(observer, held.job());
	CHECK(finished.at("state") == (cancel ? "cancelled" : "done"));
	REQUIRE(app.waitUntil([&] { return !shown(app, "#render-progress-dialog"); }));
	if (cancel)
	{
		CHECK(app.call("project.get") == before);
		CHECK(app.call("history.get") == history);
		CHECK(waveFiles() == 1);
	}
	else
	{
		CHECK(app.call("project.get") != before);
		app.call("history.undo");
		CHECK(app.call("project.get") == before);
	}
}

namespace
{
	// Holds the Close Gaps job at each job.progress it sends, and lets it go on to the next one whenever a job.get has
	// read it, before that job.get's answer goes out: so the answer tells an older progress than the job.progress
	// event that came before it, as a busy machine can schedule the threads (#2172).
	class SteppedSlices
	{
	public:
		explicit SteppedSlices(engine::Engine& engine) : m_engine(engine)
		{
			m_engine.setJobProgressHook(
				[state = m_state](uint64_t, const std::string& kind)
				{
					if (kind != "event.closeGaps")
						return;
					std::unique_lock lock(state->mutex);
					++state->held;
					state->changed.notify_all();
					state->changed.wait(lock, [&] { return state->released || state->steps >= state->held; });
				});
			m_engine.setCommandRanHook(
				[state = m_state](const std::string& command)
				{
					if (command != "job.get")
						return;
					std::unique_lock lock(state->mutex);
					// Its last job.progress is held until the release, as going on from there needs this thread.
					if (!state->changed.wait_for(
							lock, std::chrono::minutes(1), [&] { return state->released || state->held != 0; }) ||
						state->released || state->held >= g_lastProgress)
						return;
					state->steps = state->held;
					state->changed.notify_all();
					const int next = state->held + 1;
					state->changed.wait_for(
						lock, std::chrono::minutes(1), [&] { return state->released || state->held >= next; });
				});
		}
		~SteppedSlices()
		{
			release();
			m_engine.setCommandRanHook({});
			m_engine.setJobProgressHook({});
		}
		SteppedSlices(const SteppedSlices&) = delete;
		SteppedSlices& operator=(const SteppedSlices&) = delete;
		SteppedSlices(SteppedSlices&&) = delete;
		SteppedSlices& operator=(SteppedSlices&&) = delete;
		// The job.progress the job is held at, 1 for its first; 0 before it got there.
		int held() const
		{
			const std::scoped_lock lock(m_state->mutex);
			return m_state->held;
		}
		void release()
		{
			{
				const std::scoped_lock lock(m_state->mutex);
				m_state->released = true;
			}
			m_state->changed.notify_all();
		}

		// Of three events: progress 0, 1/3 and 2/3.
		static constexpr int g_lastProgress = 3;

	private:
		struct State
		{
			std::mutex mutex;
			std::condition_variable changed;
			int held = 0;          // guarded by mutex
			int steps = 0;         // guarded by mutex
			bool released = false; // guarded by mutex
		};
		engine::Engine& m_engine;
		std::shared_ptr<State> m_state = std::make_shared<State>();
	};
}

TEST_CASE("Close Gaps progress doesn't go back to what an older job.get answer tells", "[ui]")
{
	const test::TempDir dir;
	test::Audio audio;
	audio.samples.assign(48000, 0.25F);
	const auto file = dir.path() / "slices.wav";
	test::writeWav(file, audio);
	test::UiApp app({1000, 760});
	auto& display = app.appUi().showProject();
	app.call("project.save", {{"path", (dir.path() / "song.dawproject").u8string()}});
	const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	std::vector<uint64_t> events;
	for (const int64_t position : {0, 24000, 48000})
		events.push_back(
			app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", position}, {"length", 12000}})
				.at("event")
				.at("id")
				.get<uint64_t>());
	REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 3; }));
	display.select(events);
	SteppedSlices stepped(app.engine());
	click(app, "#menu-bar button[menu=audio-menu]");
	app.ui().move(std::nullopt, {"#audio-advanced-submenu", 0, std::nullopt});
	click(app, "menuitem[command=audio.closeGapsTimeStretch]");
	// Once the command's result came, the event display asks job.get, then the progress dialog: the job goes on to 1/3
	// before the first answer and to 2/3 before the dialog's, which tells 1/3.
	const ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil(
		[&]
		{
			return shown(app, "#render-progress-dialog") && stepped.held() == SteppedSlices::g_lastProgress &&
				binding.waiting("job.get") == 0;
		},
		std::chrono::seconds(30)));
	CHECK_THAT(std::stod(element(app, "#render-progress").at("attributes").at("value").get<std::string>()),
		WithinAbs(2.0 / 3.0, 0.01));
	stepped.release();
	REQUIRE(app.waitUntil([&] { return !shown(app, "#render-progress-dialog"); }, std::chrono::seconds(30)));
}

TEST_CASE("Audio Advanced reports a failed Close Gaps time stretch job", "[ui]")
{
	for (const bool finishBeforeResult : {false, true})
	{
		CAPTURE(finishBeforeResult);
		const test::TempDir dir;
		test::Audio audio;
		audio.samples.assign(48000, 0.25F);
		const auto file = dir.path() / "slices.wav";
		test::writeWav(file, audio);
		test::UiApp app({1000, 760});
		auto& display = app.appUi().showProject();
		app.call("project.save", {{"path", (dir.path() / "song.dawproject").u8string()}});
		const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
		const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
		const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
		std::vector<uint64_t> events;
		for (const int64_t position : {0, 48000})
			events.push_back(
				app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", position}, {"length", 1000}})
					.at("event")
					.at("id")
					.get<uint64_t>());
		REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 2; }));
		display.select(events);
		click(app, "#menu-bar button[menu=audio-menu]");
		app.ui().move(std::nullopt, {"#audio-advanced-submenu", 0, std::nullopt});
		const std::string item = "menuitem[command=audio.closeGapsTimeStretch]";
		REQUIRE(app.waitUntil([&] { return shown(app, item); }));
		const Json before = app.call("project.get");
		const Json history = app.call("history.get");
		test::HeldJob held(app.engine(), "event.closeGaps");
		app.ui().click(std::nullopt, {item, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		REQUIRE(held.waitUntilHeld());
		if (finishBeforeResult)
		{
			// No UI update until the job has failed: its command result is still waiting.
			CHECK(app.appUi().binding().waiting("event.closeGaps") == 1);
		}
		else
		{
			REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
			CHECK(!shown(app, "#edit-refused"));
		}
		CHECK(held.release());
		engine::Client observer(app.engine());
		const Json finished = test::waitForJob(observer, held.job());
		REQUIRE(finished.at("state") == "failed");
		CHECK_THAT(finished.at("error").get<std::string>(), ContainsSubstring("ratio"));
		REQUIRE(app.waitUntil(
			[&]
			{
				return shown(app, "#edit-refused") &&
					element(app, "#edit-refused").value("text", std::string()).find("ratio") != std::string::npos;
			}));
		CHECK_THAT(element(app, "#edit-refused").value("text", std::string()), ContainsSubstring("ratio"));
		REQUIRE(app.waitUntil([&] { return !shown(app, "#render-progress-dialog"); }));
		CHECK(!shown(app, "#project-error-dialog"));
		CHECK(app.call("project.get") == before);
		CHECK(app.call("history.get") == history);
	}
}
