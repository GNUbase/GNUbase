// SPDX-License-Identifier: GPL-3.0-or-later
// The mixer's side of the snapshots (#542, docs/features/mixer-snapshots.md, reference manual pp. 444, 451-454),
// driven with ui::Automation as MCP's UI tools drive it. tests/mixersnapshots_tests.cpp checks the engine's side.
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/mixer.h"
#include "ui/shell.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

using namespace gnubase;
using engine::Json;

namespace
{
	using Window = std::optional<ui::WindowId>;

	Json elements(test::UiApp& app, Window window, const std::string& selector)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	Json element(test::UiApp& app, Window window, const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		REQUIRE(found.size() == 1);
		return found.at(0);
	}

	void click(test::UiApp& app, Window window, const std::string& selector, int count = 1)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Opens the Snapshot Functions menu and clicks the item once it is there: the menu's items come with the mixer's
	// snapshot read, a step after the window opens.
	void clickSnapshotMenu(test::UiApp& app, Window window, const std::string& item)
	{
		click(app, window, "#mixer-snapshot-functions");
		REQUIRE(app.waitUntil([&] { return !elements(app, window, item).empty(); }));
		click(app, window, item);
	}

	bool disabled(test::UiApp& app, Window window, const std::string& selector)
	{
		return element(app, window, selector).value("attributes", Json::object()).contains("disabled");
	}

	Json channelJson(test::UiApp& app, uint64_t channel)
	{
		const Json project = app.call("project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == channel)
				return each;
		FAIL("no channel " << channel);
	}

	double volume(test::UiApp& app, uint64_t channel)
	{
		return channelJson(app, channel).at("volume").get<double>();
	}

	Json snapshots(test::UiApp& app)
	{
		return app.call("mixer.snapshots").at("snapshots");
	}

	struct Mixer
	{
		Window window;
		uint64_t guitar = 0; // the channels of two audio tracks
		uint64_t bass = 0;
	};

	Mixer openMixer(test::UiApp& app)
	{
		app.appUi().showProject();
		Mixer mixer;
		mixer.guitar =
			app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}}).at("channel").at("id").get<uint64_t>();
		mixer.bass =
			app.call("track.add", {{"type", "audio"}, {"name", "Bass"}}).at("channel").at("id").get<uint64_t>();
		app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
		mixer.window = app.appUi().mixerWindow(1);
		REQUIRE(app.waitUntil([&] { return elements(app, mixer.window, ".mixer-channel").size() == 4; }));
		return mixer;
	}
}

TEST_CASE("the mixer's toolbar saves snapshots, and its Snapshot Functions menu updates and recalls them", "[ui]")
{
	test::UiApp app({1200, 700});
	const Mixer mixer = openMixer(app);
	const std::string menu = "#mixer-snapshot-menu";

	// Save Mixer Snapshot (p. 451); the new snapshot is the selected one.
	click(app, mixer.window, "#mixer-save-snapshot");
	REQUIRE(app.waitUntil([&] { return snapshots(app).size() == 1; }));
	CHECK(snapshots(app).at(0).at("name") == "Snapshot 1");
	REQUIRE(
		app.waitUntil([&] { return elements(app, mixer.window, menu + " menuitem[snapshot-recall]").size() == 1; }));
	CHECK(element(app, mixer.window, menu + " menuitem[snapshot-recall=\"1\"]").at("text") == "Snapshot 1");
	CHECK(element(app, mixer.window, menu + " menuitem[snapshot-function=update]").at("text") ==
		"Update Selected Snapshot: Snapshot 1");

	// Update Selected Snapshot (p. 451) saves the settings again.
	app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -3.0}});
	clickSnapshotMenu(app, mixer.window, menu + " menuitem[snapshot-function=update]");
	// Once the update has reached the engine, a recall gives the -3 dB back.
	REQUIRE(app.waitUntil(
		[&]
		{
			app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -12.0}});
			app.call("mixer.recallSnapshot", {{"snapshot", 1}});
			return volume(app, mixer.guitar) == -3.0;
		}));
	CHECK(snapshots(app).size() == 1);

	// A snapshot picked in the menu is recalled (p. 452), as one undo step.
	app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -12.0}});
	clickSnapshotMenu(app, mixer.window, menu + " menuitem[snapshot-recall=\"1\"]");
	REQUIRE(app.waitUntil([&] { return volume(app, mixer.guitar) == -3.0; }));
	app.call("history.undo");
	CHECK(volume(app, mixer.guitar) == -12.0);

	// Up to ten snapshots; then Save Mixer Snapshot is disabled (p. 451).
	CHECK(!disabled(app, mixer.window, "#mixer-save-snapshot"));
	for (int i = 2; i <= 10; ++i)
		app.call("mixer.saveSnapshot");
	REQUIRE(app.waitUntil([&] { return disabled(app, mixer.window, "#mixer-save-snapshot"); }));
}

TEST_CASE("the Snapshots tab lists the snapshots, renames them, keeps their notes and recalls them", "[ui]")
{
	test::UiApp app({1200, 700});
	const Mixer mixer = openMixer(app);
	app.call("mixer.saveSnapshot", {{"name", "Verse"}});
	app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -6.0}});
	app.call("mixer.saveSnapshot", {{"name", "Chorus"}, {"notes", "louder"}});
	app.appUi().docking().open("mixer1Snapshots");
	app.shell().step(std::chrono::milliseconds(0));
	const std::string list = ".mixer-snapshots";
	REQUIRE(app.waitUntil([&] { return elements(app, mixer.window, list + " listitem").size() == 2; }));
	CHECK(element(app, mixer.window, list + " listitem[value=\"1\"] .mixer-snapshot-name").at("text") == "Verse");
	CHECK(element(app, mixer.window, list + " listitem[value=\"2\"] .mixer-snapshot-name").at("text") == "Chorus");
	// Nothing is selected yet: no recall, no notes.
	CHECK(disabled(app, mixer.window, "#mixer-snapshot-recall"));
	CHECK(disabled(app, mixer.window, ".mixer-snapshot-notes"));

	// A selected snapshot shows its notes; what is typed reaches the engine as the field loses the focus (p. 453).
	click(app, mixer.window, list + " listitem[value=\"2\"]");
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, mixer.window, ".mixer-snapshot-notes").at("attributes").value("value", "") == "louder";
		}));
	CHECK(element(app, mixer.window, "#mixer-snapshot-recall").at("text") == "Recall Snapshot 2");
	click(app, mixer.window, ".mixer-snapshot-notes");
	app.ui().key(mixer.window, "End");
	app.ui().text(mixer.window, " still");
	click(app, mixer.window, list + " listitem[value=\"1\"]");
	REQUIRE(app.waitUntil([&] { return snapshots(app).at(1).at("notes") == "louder still"; }));

	// A double click on a name renames the snapshot (p. 451); Escape keeps the old name.
	click(app, mixer.window, list + " listitem[value=\"1\"] .mixer-snapshot-name", 2);
	REQUIRE(app.waitUntil([&] { return !elements(app, mixer.window, list + " listitem.renaming").empty(); }));
	app.ui().text(mixer.window, "Intro");
	app.ui().key(mixer.window, "Escape");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, mixer.window, list + " listitem.renaming").empty());
	CHECK(snapshots(app).at(0).at("name") == "Verse");
	click(app, mixer.window, list + " listitem[value=\"1\"] .mixer-snapshot-name", 2);
	app.ui().text(mixer.window, "Intro");
	app.ui().key(mixer.window, "Enter");
	REQUIRE(app.waitUntil([&] { return snapshots(app).at(0).at("name") == "Intro"; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, mixer.window, list + " listitem[value=\"1\"] .mixer-snapshot-name").at("text") ==
				"Intro";
		}));
	// A typed name is also kept when the field loses the focus to a click elsewhere.
	click(app, mixer.window, list + " listitem[value=\"2\"] .mixer-snapshot-name", 2);
	REQUIRE(app.waitUntil([&] { return !elements(app, mixer.window, list + " listitem.renaming").empty(); }));
	app.ui().text(mixer.window, "Bridge");
	click(app, mixer.window, list + " listitem[value=\"1\"]");
	REQUIRE(app.waitUntil([&] { return snapshots(app).at(1).at("name") == "Bridge"; }));
	CHECK(elements(app, mixer.window, list + " listitem.renaming").empty());

	// A right click selects the snapshot under it, and the context menu's Update Selected Snapshot updates that one
	// (p. 451), not the one selected before.
	const std::string update = "#mixer-snapshot-menu menuitem[snapshot-function=update]";
	app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -9.0}});
	app.ui().click(mixer.window, {list + " listitem[value=\"2\"]", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return !elements(app, mixer.window, "#mixer-snapshot-menu.open").empty(); }));
	CHECK(element(app, mixer.window, update).at("text") == "Update Selected Snapshot: Bridge");
	CHECK(element(app, mixer.window, "#mixer-snapshot-recall").at("text") == "Recall Snapshot 2");
	click(app, mixer.window, update);
	REQUIRE(app.waitUntil(
		[&]
		{
			app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -12.0}});
			app.call("mixer.recallSnapshot", {{"snapshot", 2}});
			return volume(app, mixer.guitar) == -9.0;
		}));
	app.call("mixer.recallSnapshot", {{"snapshot", 1}});
	CHECK(volume(app, mixer.guitar) == 0.0);
	app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -6.0}});

	// Recall Snapshot x (p. 452).
	click(app, mixer.window, list + " listitem[value=\"1\"]");
	REQUIRE(app.waitUntil([&] { return !disabled(app, mixer.window, "#mixer-snapshot-recall"); }));
	click(app, mixer.window, "#mixer-snapshot-recall");
	REQUIRE(app.waitUntil([&] { return volume(app, mixer.guitar) == 0.0; }));

	// In a window of its own, the tab's list has the context menu too.
	app.appUi().docking().setFloating("mixer1Snapshots", true);
	REQUIRE(app.waitUntil([&] { return app.appUi().docking().windowOf("mixer1Snapshots") != nullptr; }));
	const Window tab = app.appUi().docking().windowOf("mixer1Snapshots")->id();
	REQUIRE(app.waitUntil([&] { return elements(app, tab, list + " listitem").size() == 2; }));
	app.ui().click(tab, {list + " listitem[value=\"2\"]", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return !elements(app, tab, "#mixer-snapshot-menu.open").empty(); }));
	CHECK(element(app, tab, update).at("text") == "Update Selected Snapshot: Bridge");
}

TEST_CASE("the snapshot recall settings choose what a recall gives back, and to which channels", "[ui]")
{
	test::UiApp app({1200, 700});
	const Mixer mixer = openMixer(app);
	app.call("mixer.saveSnapshot");
	app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -6.0}, {"pan", 0.5}});
	app.call("channel.set", {{"channel", mixer.bass}, {"volume", -6.0}});

	// The recall settings dialog (pp. 453-454), from the Snapshot Functions menu: Volume off, Selected Channels only
	// on.
	const std::string dialog = "#mixer-snapshot-recall-dialog";
	clickSnapshotMenu(app, mixer.window, "#mixer-snapshot-menu menuitem[snapshot-function=settings]");
	REQUIRE(app.waitUntil([&] { return elements(app, mixer.window, dialog).size() == 1; }));
	CHECK(element(app, mixer.window, dialog + " [recall=volume]").at("attributes").contains("checked"));
	CHECK(!element(app, mixer.window, dialog + " [recall=selectedOnly]").at("attributes").contains("checked"));
	click(app, mixer.window, dialog + " [recall=volume]");
	click(app, mixer.window, dialog + " [recall=selectedOnly]");
	click(app, mixer.window, dialog + " button[result=ok]");
	REQUIRE(app.waitUntil([&] { return elements(app, mixer.window, dialog).empty(); }));

	// Only the selected channel gets its pan back, and no channel its fader.
	click(app, mixer.window, ".mixer-channel[channel=" + std::to_string(mixer.guitar) + "] .mixer-channel-name");
	clickSnapshotMenu(app, mixer.window, "#mixer-snapshot-menu menuitem[snapshot-recall=\"1\"]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, mixer.guitar).at("pan") == 0.0; }));
	CHECK(volume(app, mixer.guitar) == -6.0);
	CHECK(volume(app, mixer.bass) == -6.0);

	// The settings are the app's: mixer window 2's dialog shows them too.
	app.keys().run("window.mixer2", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(2) != nullptr; }));
	const Window second = app.appUi().mixerWindow(2);
	REQUIRE(app.waitUntil([&] { return elements(app, second, "#mixer-snapshot-functions").size() == 1; }));
	clickSnapshotMenu(app, second, "#mixer-snapshot-menu menuitem[snapshot-function=settings]");
	REQUIRE(app.waitUntil([&] { return elements(app, second, dialog).size() == 1; }));
	CHECK(!element(app, second, dialog + " [recall=volume]").at("attributes").contains("checked"));
	CHECK(element(app, second, dialog + " [recall=selectedOnly]").at("attributes").contains("checked"));
	click(app, second, dialog + " button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, second, dialog).empty(); }));
}

TEST_CASE(
	"a recall asks before it might delete plug-in automation, and says the snapshot was recalled (pp. 452-454)", "[ui]")
{
	test::UiApp app({1000, 680}); // fits CI's macOS windows
	const Mixer mixer = openMixer(app);
	app.call("mixer.saveSnapshot", {{"name", "Verse"}});
	// Automation data on the guitar channel's track.
	const uint64_t track = channelJson(app, mixer.guitar).at("track").get<uint64_t>();
	const uint64_t lane = app.call("automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}})
							  .at("lane")
							  .at("id")
							  .get<uint64_t>();
	app.call("automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", -3.0}}}}});
	app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -12.0}});

	// Recall Snapshot 1 to 10 are key commands of the app's own (pp. 451-453), which ask before recalling like the
	// mixer's menu does.
	bool listed = false;
	for (const Json& command : app.keys().commands())
		if (command.at("command") == "mixer.recallSnapshot1")
			listed = true;
	CHECK(listed);

	// A menu recall with Warn Before Deleting Plug-in Automation on (p. 454) opens the warning while the plug-in
	// automation the recall might delete is still there: the guitar is still at -12 dB.
	clickSnapshotMenu(app, mixer.window, "#mixer-snapshot-menu menuitem[snapshot-recall=\"1\"]");
	REQUIRE(app.waitUntil([&] { return elements(app, mixer.window, "#mixer-snapshot-warning-dialog").size() == 1; }));
	CHECK(volume(app, mixer.guitar) == -12.0);

	// Cancel: no recall, and no message.
	click(app, mixer.window, "#mixer-snapshot-warning-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, mixer.window, "#mixer-snapshot-warning-dialog").empty(); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(volume(app, mixer.guitar) == -12.0);
	CHECK(elements(app, mixer.window, "notification.mixer-message").empty());

	// Recall: the snapshot is recalled, and the message says so (pp. 452-453).
	clickSnapshotMenu(app, mixer.window, "#mixer-snapshot-menu menuitem[snapshot-recall=\"1\"]");
	REQUIRE(app.waitUntil([&] { return elements(app, mixer.window, "#mixer-snapshot-warning-dialog").size() == 1; }));
	click(app, mixer.window, "#mixer-snapshot-warning-dialog button[result=recall]");
	REQUIRE(app.waitUntil([&] { return volume(app, mixer.guitar) == 0.0; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, mixer.window, "notification.mixer-message");
			return found.size() == 1 && found.at(0).at("attributes").value("text", "") == "Recalled Verse";
		}));

	// Recall Snapshot 1 as a key command asks first too.
	app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -12.0}});
	ui::Window* window = app.shell().find(app.appUi().mixerWindow(1));
	REQUIRE(window != nullptr);
	app.keys().run("mixer.recallSnapshot1", Json::object(), *window, nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, mixer.window, "#mixer-snapshot-warning-dialog").size() == 1; }));
	CHECK(volume(app, mixer.guitar) == -12.0);
	click(app, mixer.window, "#mixer-snapshot-warning-dialog button[result=recall]");
	REQUIRE(app.waitUntil([&] { return volume(app, mixer.guitar) == 0.0; }));

	// A recall through MCP or Lua runs at once and opens no dialog; the mixer still says so. The snapshot is renamed
	// first, so that waiting for its new name's message proves the recall's event arrived.
	app.call("mixer.setSnapshot", {{"snapshot", 1}, {"name", "Chorus"}});
	app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -12.0}});
	app.call("mixer.recallSnapshot", {{"snapshot", 1}});
	CHECK(volume(app, mixer.guitar) == 0.0);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, mixer.window, "notification.mixer-message");
			return found.size() == 1 && found.at(0).at("attributes").value("text", "") == "Recalled Chorus";
		}));
	CHECK(elements(app, mixer.window, "#mixer-snapshot-warning-dialog").empty());

	// Warn Before Deleting Plug-in Automation off (p. 454), in the recall settings dialog: the user setting
	// mixer.snapshotRecall keeps it, for every mixer and across projects and restarts.
	const std::string dialog = "#mixer-snapshot-recall-dialog";
	clickSnapshotMenu(app, mixer.window, "#mixer-snapshot-menu menuitem[snapshot-function=settings]");
	REQUIRE(app.waitUntil([&] { return elements(app, mixer.window, dialog).size() == 1; }));
	CHECK(element(app, mixer.window, dialog + " [recall=warnBeforeDeletingPluginAutomation]")
			.at("attributes")
			.contains("checked"));
	click(app, mixer.window, dialog + " [recall=warnBeforeDeletingPluginAutomation]");
	click(app, mixer.window, dialog + " button[result=ok]");
	REQUIRE(app.waitUntil([&] { return elements(app, mixer.window, dialog).empty(); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.call("settings.get", {{"key", "mixer.snapshotRecall"}})
					   .at("value")
					   .at("warnBeforeDeletingPluginAutomation") == false;
		}));

	// The next recall warns no more. The snapshot is renamed first, so that the message of this recall is new: waiting
	// for it proves the recall's event arrived, and only then is the warning checked for.
	app.call("mixer.setSnapshot", {{"snapshot", 1}, {"name", "Bridge"}});
	app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -12.0}});
	clickSnapshotMenu(app, mixer.window, "#mixer-snapshot-menu menuitem[snapshot-recall=\"1\"]");
	REQUIRE(app.waitUntil([&] { return volume(app, mixer.guitar) == 0.0; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, mixer.window, "notification.mixer-message");
			return found.size() == 1 && found.at(0).at("attributes").value("text", "") == "Recalled Bridge";
		}));
	CHECK(elements(app, mixer.window, "#mixer-snapshot-warning-dialog").empty());
}
