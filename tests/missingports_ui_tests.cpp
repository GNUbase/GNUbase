// SPDX-License-Identifier: GPL-3.0-or-later
// The Missing Ports dialog (#2918, docs/features/routing.md, reference manual pp. 41, 132) in the app's UI, driven
// with ui::Automation as MCP's UI tools drive it.
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	void click(test::UiApp& app, const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	bool shown(test::UiApp& app)
	{
		return !elements(app, "#missing-ports-dialog").empty();
	}

	// Lets the UI hear of what the engine did, and its own questions about it get their answers.
	void settle(test::UiApp& app)
	{
		for (int i = 0; i < 3; ++i)
		{
			app.shell().step(std::chrono::milliseconds(0));
			REQUIRE(app.waitUntil([&app] { return app.appUi().binding().waiting() == 0; }));
		}
	}

	// The dummy device with a quiet sine on its inputs and this many ports each way.
	void openDevice(test::UiApp& app, int channels)
	{
		app.call("audio.setDevice",
			{{"blockSize", 64}, {"inputChannels", channels}, {"outputChannels", channels}, {"captureSeconds", 10},
				{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.1}}}}}});
		settle(app);
	}

	uint64_t bus(test::UiApp& app, const char* direction)
	{
		const Json busses = app.call("project.get").at("busses");
		const auto found = std::find_if(busses.begin(), busses.end(),
			[direction](const Json& candidate) { return candidate.at("direction") == direction; });
		REQUIRE(found != busses.end());
		return found->at("id").get<uint64_t>();
	}

	Json portsOf(test::UiApp& app, const char* direction)
	{
		const uint64_t id = bus(app, direction);
		const Json busses = app.call("project.get").at("busses");
		return std::find_if(busses.begin(), busses.end(), [id](const Json& each) { return each.at("id") == id; })
			->at("ports");
	}

	void setPorts(test::UiApp& app, const char* direction, const Json& ports)
	{
		app.call("bus.set", {{"bus", bus(app, direction)}, {"ports", ports}});
	}

	// A saved project with a monitoring track whose busses use a studio's ports, which the open project doesn't.
	std::string studioProject(test::UiApp& app, const test::TempDir& dir)
	{
		const Json track = app.call("track.add", {{"type", "audio"}});
		app.call("channel.set", {{"channel", track.at("channel").at("id")}, {"monitor", true}});
		setPorts(app, "input", {"Mic 1", "Mic 2"});
		setPorts(app, "output", {"Studio 1", "Studio 2"});
		std::string file = (dir.path() / "studio.dawproject").u8string();
		app.call("project.save", {{"path", file}});
		setPorts(app, "input", Json::array());
		setPorts(app, "output", Json::array());
		return file;
	}

	// Chooses the option that many further down in a missing port's list.
	void choose(test::UiApp& app, int row, int down)
	{
		const std::string select = "#port-target-" + std::to_string(row);
		click(app, select);
		for (int i = 0; i < down; ++i)
			app.ui().key(std::nullopt, "Down");
		click(app, select);
	}

	// Whether a device output plays the input's sine in the next frames.
	bool plays(test::UiApp& app, int channel)
	{
		const auto start = app.call("audio.get").at("capturedFrames").get<int64_t>();
		app.call("audio.render", {{"frames", 640}});
		const auto samples =
			app.call("audio.capture", {{"channel", channel}, {"start", start}, {"frames", 640}}).at("samples");
		return std::any_of(
			samples.begin(), samples.end(), [](const Json& sample) { return std::abs(sample.get<float>()) > 0.05F; });
	}
}

TEST_CASE("a project whose ports the device doesn't have opens Missing Ports, which re-routes them", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	openDevice(app, 4);
	const std::string file = studioProject(app, dir);
	app.call("project.new");
	settle(app);
	CHECK(!shown(app)); // no names, nothing missing

	app.call("project.load", {{"path", file}});
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
	const Json names = elements(app, "#missing-ports-dialog .port-name");
	REQUIRE(names.size() == 4);
	CHECK(names[0].value("text", "") == "Mic 1");
	CHECK(names[3].value("text", "") == "Studio 2");
	CHECK(elements(app, "#missing-ports-dialog .port-users").at(0).value("text", "") == "Stereo In");
	CHECK(elements(app, "#missing-ports-dialog .port-users").at(3).value("text", "") == "Stereo Out");
	CHECK(test::selectOptions(app, "#port-target-1").size() == 5); // keep it, or one of the four inputs
	for (int output = 0; output < 4; ++output)
		CHECK(!plays(app, output));

	choose(app, 1, 1); // Mic 1 to the first input, Studio 1 to the third output; the others stay
	choose(app, 3, 3);
	const auto position = [&app] { return app.call("history.get").at("position").get<int64_t>(); };
	const int64_t before = position();
	click(app, "#missing-ports-ok");
	REQUIRE(app.waitUntil([&app] { return !shown(app); }));
	CHECK(portsOf(app, "input") == Json{"Input 1", "Mic 2"});
	CHECK(portsOf(app, "output") == Json{"Output 3", "Studio 2"});
	CHECK(plays(app, 2));
	CHECK(!plays(app, 0));
	CHECK(position() == before + 2); // one undo step per direction
	settle(app);
	CHECK(!shown(app)); // not again for the ones that stay

	app.call("history.undo");
	app.call("history.undo");
	CHECK(portsOf(app, "input") == Json{"Mic 1", "Mic 2"});
	CHECK(portsOf(app, "output") == Json{"Studio 1", "Studio 2"});
}

TEST_CASE("Cancel in Missing Ports keeps the names, and only another project or device asks again", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	openDevice(app, 4);
	const std::string file = studioProject(app, dir);
	app.call("project.load", {{"path", file}});
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
	choose(app, 1, 1);
	click(app, "#missing-ports-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app); }));
	CHECK(portsOf(app, "input") == Json{"Mic 1", "Mic 2"});

	// Neither a bus edit nor the same device at another block size or stopped and started asks again.
	setPorts(app, "output", {"Studio 1", "Studio 3"});
	app.call("audio.start");
	app.call("audio.stop");
	settle(app);
	CHECK(!shown(app));

	// A device with other ports does, and a new project, which takes the last used busses.
	openDevice(app, 6);
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
	CHECK(test::selectOptions(app, "#port-target-1").size() == 7);
	app.call("project.new");
	settle(app); // the reset closed that one
	REQUIRE(app.waitUntil([&app] { return elements(app, ".missing-port").size() == 4; }));
	click(app, "#missing-ports-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app); }));

	// Ports the device has aren't missing.
	setPorts(app, "input", {"Input 1", "Input 2"});
	setPorts(app, "output", {"Output 5", "Output 6"});
	app.call("project.new");
	settle(app);
	CHECK(!shown(app));
	openDevice(app, 4);
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
	CHECK(elements(app, ".missing-port").size() == 2);
}

TEST_CASE("Missing Ports waits while the start screen shows or the device is lost", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	openDevice(app, 4);
	const std::string file = studioProject(app, dir);
	setPorts(app, "output", {"Studio 1", "Studio 2"});
	app.appUi().openStartup();
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#start-screen").empty(); }));
	settle(app);
	CHECK(!shown(app));
	click(app, "#start-screen button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
	click(app, "#missing-ports-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app); }));

	// The lost device's ports may come back: the dialog comes with it.
	app.call("audio.simulateDeviceLoss", {{"connected", false}});
	REQUIRE(app.waitUntil([&app] { return app.call("audio.get").at("lost").is_object(); }));
	app.call("project.load", {{"path", file}});
	settle(app);
	CHECK(!shown(app));
	app.call("audio.simulateDeviceLoss", {{"connected", true}});
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
}

TEST_CASE("Missing Ports opens when the start screen's choice is cancelled or fails", "[ui]")
{
	const std::string choice = GENERATE("cancelled file dialog", "cancelled question", "failed load", "cancelled drop");
	CAPTURE(choice);
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	openDevice(app, 4);
	const std::string file = studioProject(app, dir);
	setPorts(app, "output", {"Studio 1", "Studio 2"}); // an unsaved change
	app.appUi().openStartup();
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#start-recent listitem").empty(); }));
	if (choice == "cancelled file dialog")
	{
		click(app, "#open-other");
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		settle(app);
		CHECK(!shown(app));
		app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {});
	}
	else if (choice == "cancelled drop")
	{
		app.ui().drop(std::nullopt, {"#start-screen", 0, std::nullopt}, {std::filesystem::u8path(file)});
		REQUIRE(app.waitUntil([&app] { return !elements(app, "#discard-changes-dialog").empty(); }));
		settle(app);
		CHECK(!shown(app));
		click(app, "#discard-changes-dialog button[result=cancel]");
	}
	else
	{
		if (choice == "failed load")
			std::ofstream(std::filesystem::u8path(file), std::ios::binary) << "no project";
		app.ui().click(std::nullopt, {"#start-recent listitem", 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		REQUIRE(app.waitUntil([&app] { return !elements(app, "#discard-changes-dialog").empty(); }));
		settle(app);
		CHECK(!shown(app));
		if (choice == "cancelled question")
		{
			click(app, "#discard-changes-dialog button[result=cancel]");
		}
		else
		{
			click(app, "#discard-changes");
			REQUIRE(app.waitUntil([&app] { return !elements(app, "#project-error-message").empty(); }));
			settle(app);
			CHECK(!shown(app));
			click(app, "#project-error-dialog button[result=ok]");
		}
	}
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
	CHECK(elements(app, ".missing-port").size() == 2);
}

TEST_CASE("Missing Ports opens when the question about a discarded project's new files is cancelled", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	openDevice(app, 4);
	studioProject(app, dir);
	test::writeWav(dir.path() / "take.wav", {std::vector<float>(480, 0.5F), 1, 48000});
	app.call("project.new", {{"folder", (dir.path() / "Song").u8string()}});
	app.call("media.add", {{"path", (dir.path() / "take.wav").u8string()}, {"copy", true}});
	REQUIRE(app.waitUntil([&app] { return app.call("project.newFiles").at("files").size() == 1; }));
	setPorts(app, "output", {"Studio 1", "Studio 2"});
	app.appUi().openStartup();
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#start-recent listitem").empty(); }));
	app.ui().click(std::nullopt, {"#start-recent listitem", 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#discard-changes-dialog").empty(); }));
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#revert-files-dialog").empty(); }));
	settle(app);
	CHECK(!shown(app));
	click(app, "#revert-files-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
	CHECK(elements(app, ".missing-port").size() == 2);
}

TEST_CASE("Missing Ports waits for the start screen that Close Project opens and for the dialogs it opens", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	openDevice(app, 4);
	app.call("project.load", {{"path", studioProject(app, dir)}});
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
	click(app, "#missing-ports-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app); }));

	// The empty project keeps the closed one's busses.
	app.keys().run("file.close", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#start-recent listitem").empty(); }));
	settle(app);
	CHECK(!shown(app));

	// Another device while Rename shows in its place, and Rename's error, which the start screen waits for.
	app.ui().click(std::nullopt, {"#start-recent listitem", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	click(app, "#rename-recent");
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#save-template-dialog").empty(); }));
	openDevice(app, 6);
	CHECK(!shown(app));
	app.ui().text(std::nullopt, "a/b");
	click(app, "#save-template-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#project-error-message").empty(); }));
	settle(app);
	CHECK(!shown(app));
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#start-screen").empty(); }));
	settle(app);
	CHECK(!shown(app));

	click(app, "#hub-settings");
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#hub-settings-dialog").empty(); }));
	openDevice(app, 4);
	CHECK(!shown(app));
	click(app, "#hub-settings-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#start-screen").empty(); }));
	settle(app);
	CHECK(!shown(app));

	click(app, "#start-screen button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
	CHECK(elements(app, ".missing-port").size() == 4);
}

TEST_CASE("Missing Ports doesn't wait for a start screen whose dialog went with its window", "[ui]")
{
	const std::string dialog = GENERATE("hub-settings-dialog", "save-template-dialog", "delete-template-dialog");
	const bool heldBack = GENERATE(false, true);
	CAPTURE(dialog, heldBack);
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	openDevice(app, 4);
	const std::string file = studioProject(app, dir);
	if (heldBack)
		setPorts(app, "output", {"Studio 1", "Studio 2"});

	// The start screen in a panel's own window, and a dialog that leads back to it.
	app.appUi().docking().setFloating("history", true);
	const ui::Window* floating = app.appUi().docking().windowOf("history");
	REQUIRE(floating != nullptr);
	const ui::WindowId panel = floating->id();
	ui::Window* window = app.shell().find(panel);
	REQUIRE(window != nullptr);
	app.keys().run("file.new", Json::object(), *window, nullptr);
	const auto inPanel = [&app, panel](const std::string& selector)
	{ return !app.ui().dom(panel, selector, 0).at("elements").empty(); };
	REQUIRE(app.waitUntil([&inPanel] { return inPanel("#start-recent listitem"); }));
	const auto clickInPanel = [&app, panel](const std::string& selector, ui::MouseButton button)
	{
		app.ui().click(panel, {selector, 0, std::nullopt}, button, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	if (dialog == "hub-settings-dialog")
	{
		clickInPanel("#hub-settings", ui::MouseButton::Left);
	}
	else
	{
		clickInPanel("#start-recent listitem", ui::MouseButton::Right);
		clickInPanel(dialog == "save-template-dialog" ? "#rename-recent" : "#delete-recent", ui::MouseButton::Left);
	}
	REQUIRE(app.waitUntil([&inPanel, &dialog] { return inPanel("#" + dialog); }));
	if (heldBack)
	{
		openDevice(app, 6);
		CHECK(!shown(app));
	}
	app.ui().close(panel, false);
	REQUIRE(app.waitUntil([&app, panel] { return app.shell().find(panel) == nullptr; }));
	if (!heldBack)
		app.call("project.load", {{"path", file}});
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
}

TEST_CASE("Missing Ports waits while a fallback plays, until the user keeps that device", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	openDevice(app, 4);
	const std::string file = studioProject(app, dir);
	app.call("project.load", {{"path", file}});
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
	click(app, "#missing-ports-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app); }));

	// As the app starts: it asks before the UI heard that the saved device failed.
	app.call("audio.setDevice", {{"backend", "from-another-pc"}, {"fallBackToDummy", true}});
	app.appUi().showMissingPorts();
	settle(app);
	CHECK(!shown(app));
	app.call("project.load", {{"path", file}});
	settle(app);
	CHECK(!shown(app));

	// The device that plays already, now as the chosen one.
	const Json playing = app.call("audio.get").at("device");
	app.call("audio.setDevice",
		{{"backend", playing.at("backend")}, {"inputChannels", playing.at("inputChannels")},
			{"outputChannels", playing.at("outputChannels")}});
	CHECK(app.call("audio.get").at("failed").is_null());
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
}

TEST_CASE("the Missing Ports dialog takes its text from the string table", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700}, true);
	app.appUi().showProject();
	openDevice(app, 4);
	app.call("project.load", {{"path", studioProject(app, dir)}});
	REQUIRE(app.waitUntil([&app] { return shown(app); }));
	const Json dialog = app.ui().dom(std::nullopt, "#missing-ports-dialog", 32).at("elements");
	INFO(dialog.dump());
	CHECK(test::translatedTree(dialog.at(0)));
}
