// SPDX-License-Identifier: GPL-3.0-or-later
// MIDI devices and patch banks (#136, docs/features/midi-devices.md) in the app's UI, driven with ui::Automation as
// MCP's UI tools drive it: the inspector chooses a MIDI track's patch, and the MIDI device manager installs, shows,
// edits and removes devices, all through engine commands.
#include "uiapp.h"

#include "engine/engine.h"
#include "platform/midi/dummyport.h"
#include "testutils/heldjob.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/Context.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;

namespace
{
	Json elements(
		test::UiApp& app, const std::string& selector, const std::optional<ui::WindowId>& window = std::nullopt)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	std::string attribute(test::UiApp& app, const std::string& selector, const std::string& name,
		const std::optional<ui::WindowId>& window = std::nullopt)
	{
		const Json found = elements(app, selector, window);
		INFO(selector);
		REQUIRE(found.size() == 1);
		const Json attributes = found[0].value("attributes", Json::object());
		return attributes.contains(name) ? attributes.at(name).get<std::string>() : std::string();
	}

	void click(test::UiApp& app, const std::string& selector, int count = 1,
		const std::optional<ui::WindowId>& window = std::nullopt)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Opens a drop-down list, moves the selection down that many options with the arrow key, and closes it.
	void choose(
		test::UiApp& app, const std::string& select, int down, const std::optional<ui::WindowId>& window = std::nullopt)
	{
		click(app, select, 1, window);
		for (int i = 0; i < down; ++i)
			app.ui().key(window, "Down");
		click(app, select, 1, window);
	}

	// The text of a drop-down list's selected option.
	std::string selected(test::UiApp& app, const std::string& selector)
	{
		return test::selectedOption(app, selector);
	}

	Json channel(test::UiApp& app)
	{
		return app.call("project.get").at("channels")[0];
	}

	Json devices(test::UiApp& app)
	{
		return app.call("settings.get", {{"key", "midi.devices"}}).at("value");
	}
}

TEST_CASE("the inspector chooses a MIDI track's patch by bank and program, or from its device's patches", "[ui]")
{
	test::UiApp app{{1200, 600}};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.shell().step(std::chrono::milliseconds(0));
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	app.appUi().trackList()->select({track});
	const auto shows = [&](const std::string& selector, const std::string& value)
	{ return app.waitUntil([&] { return attribute(app, ".inspector " + selector, "value") == value; }); };
	REQUIRE(shows("select[control=program]", "off"));
	CHECK(attribute(app, ".inspector textdisplay[control=bank]", "value") == "Off");
	CHECK(attribute(app, ".inspector select[control=device]", "value").empty());

	// Without a device: programs 1 to 128 and a bank typed, from 1.
	choose(app, ".inspector select[control=program]", 5);
	REQUIRE(app.waitUntil([&] { return channel(app).at("program") == 4; }));
	CHECK(channel(app).at("bank").is_null());
	click(app, ".inspector textdisplay[control=bank]", 2);
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "301");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&] { return channel(app).at("bank") == 300; }));
	REQUIRE(shows("textdisplay[control=bank]", "301"));
	CHECK(shows("select[control=program]", "4:300"));
	CHECK(channel(app).at("program") == 4); // the program keeps its bank

	// With an installed device: its patches by name instead, the bank row gone, and the track's own patch listed.
	app.call("midiDevice.install", {{"name", "Sound Module"}, {"template", "gm"}});
	choose(app, ".inspector select[control=device]", 1);
	REQUIRE(app.waitUntil([&] { return channel(app).at("device") == "Sound Module"; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json classes = elements(app, ".inspector [row=bank]")[0].value("classes", Json::array());
			return std::find(classes.begin(), classes.end(), "unavailable") != classes.end();
		}));
	CHECK(selected(app, ".inspector select[control=program]") == "Program 5");
	app.call("channel.set", {{"channel", channel(app).at("id")}, {"program", 0}, {"bank", nullptr}});
	REQUIRE(shows("select[control=program]", "0:"));
	CHECK(selected(app, ".inspector select[control=program]") == "Piano / Acoustic Grand Piano");
	choose(app, ".inspector select[control=program]", 4);
	REQUIRE(app.waitUntil([&] { return channel(app).at("program") == 4; }));
	// The inspector shows the engine's program a step or more after the engine has it, and an answer from before
	// can show the program before the choice until then (#951).
	CHECK(app.waitUntil(
		[&] { return selected(app, ".inspector select[control=program]") == "Piano / Electric Piano 1"; }));

	// A device that is removed shows as not installed.
	app.call("midiDevice.remove", {{"name", "Sound Module"}});
	REQUIRE(app.waitUntil([&] { return selected(app, ".inspector select[control=device]") != "Sound Module"; }));
	CHECK(selected(app, ".inspector select[control=device]") == "Sound Module (not installed)");
}

TEST_CASE("the MIDI device manager chooses and follows output ports", "[ui]")
{
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Synth");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	test::UiApp app{{900, 640}, std::move(backends)};
	app.call("midi.setPort", {{"id", "Synth"}, {"input", false}, {"showAs", "Stage <Synth>"}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#device-output").empty(); }));
	CHECK(attribute(app, "#device-output", "disabled").empty());
	CHECK(elements(app, "#device-output")[0].at("attributes").contains("disabled"));
	app.call("midiDevice.install", {{"name", "Rack"}});
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 1; }));
	choose(app, "#device-output", 1);
	REQUIRE(app.waitUntil([&] { return devices(app).at("Rack").value("output", "") == "dummy/out/Synth"; }));
	CHECK(selected(app, "#device-output") == "Stage <Synth>");
	app.call("midiDevice.install", {{"name", "Second"}});
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 2; }));
	click(app, "#installed-devices listitem[value=2]");
	CHECK(selected(app, "#device-output") == "Not Connected");
	choose(app, "#device-output", 1);
	REQUIRE(app.waitUntil([&] { return devices(app).at("Second").value("output", "") == "dummy/out/Synth"; }));
	click(app, "#installed-devices listitem[value=1]");
	CHECK(selected(app, "#device-output") == "Stage <Synth>");
	dummy.removeLoopback("Synth");
	app.call("midi.refresh");
	REQUIRE(app.waitUntil([&] { return selected(app, "#device-output").find("unavailable") != std::string::npos; }));
	dummy.addLoopback("Synth");
	app.call("midi.refresh");
	REQUIRE(app.waitUntil([&] { return selected(app, "#device-output") == "Stage <Synth>"; }));
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"output", ""}});
	REQUIRE(app.waitUntil([&] { return selected(app, "#device-output") == "Not Connected"; }));
	app.call("midiDevice.remove", {{"name", "Rack"}});
	app.call("midiDevice.remove", {{"name", "Second"}});
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-output")[0].at("attributes").contains("disabled"); }));
}

TEST_CASE("the MIDI device manager installs, shows and removes MIDI devices", "[ui]")
{
	test::UiApp app{{900, 640}};
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#midi-devices").empty(); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, "#installed-devices listitem").empty());

	// A GM device: its bank, folders and patches.
	const auto install = [&](const std::string& name)
	{
		click(app, "#device-name");
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, name);
		click(app, "#install-device");
	};
	install("Sound Module");
	REQUIRE(app.waitUntil([&] { return devices(app).contains("Sound Module"); }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 1; }));
	CHECK(elements(app, "#patch-banks listitem").size() == 1 + 16 + 128);
	CHECK_THAT(elements(app, "#patch-banks listitem")[2].at("text").get<std::string>(),
		ContainsSubstring("Acoustic Grand Piano") && ContainsSubstring("Program 1"));

	// Define New: a device without banks, selected once installed; a name that is taken is refused.
	choose(app, "#device-template", 1);
	install("My Synth");
	REQUIRE(app.waitUntil([&] { return devices(app).contains("My Synth"); }));
	CHECK(devices(app).at("My Synth").at("banks").empty());
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 2; }));
	CHECK(elements(app, "#patch-banks listitem").empty());
	install("My Synth");
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, "#midi-devices-message")[0].value("text", std::string()).find("already") !=
				std::string::npos;
		}));

	// Remove Device: the selected one.
	click(app, "#remove-device");
	REQUIRE(app.waitUntil([&] { return !devices(app).contains("My Synth"); }));
	CHECK(devices(app).contains("Sound Module"));
	click(app, "#close");
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-devices").empty(); }));
}

TEST_CASE("the MIDI device manager exports its devices into a setup file and imports those chosen from it", "[ui]")
{
	// Export Setup and Import Setup, reference manual pp. 1110, 1115.
	test::UiApp app{{900, 640}};
	app.call("midiDevice.install", {{"name", "Sound Module"}, {"template", "gm"}});
	app.call("midiDevice.install", {{"name", "My Synth"}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 2; }));
	const auto answer = [&](const std::filesystem::path& file)
	{
		REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
		app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file});
	};
	const auto message = [&](const std::string& selector)
	{
		const Json found = elements(app, selector);
		return found.empty() ? std::string() : found[0].value("text", std::string());
	};

	// Export Setup: every installed device, into the file chosen, with the extension the user left out.
	const test::TempDir dir;
	click(app, "#export-setup");
	answer(dir.path() / "Studio");
	const std::filesystem::path file = dir.path() / "Studio.xml";
	REQUIRE(app.waitUntil([&] { return std::filesystem::exists(file); }));
	CHECK(app.call("midiDevice.readSetup", {{"path", file.u8string()}}).at("devices").size() == 2);

	// Import Setup: the file's devices, checked unless installed; OK installs the checked ones and closes.
	app.call("midiDevice.remove", {{"name", "My Synth"}});
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 1; }));
	const auto import = [&]
	{
		click(app, "#import-setup");
		answer(file);
		REQUIRE(app.waitUntil([&] { return elements(app, "#import-devices input").size() == 2; }));
	};
	import();
	CHECK(elements(app, "#import-devices label")[0].at("text") == "My Synth");
	CHECK(elements(app, "#import-devices input[checked]").size() == 1);
	click(app, "#import-devices-ok");
	REQUIRE(app.waitUntil([&] { return devices(app).contains("My Synth"); }));
	CHECK(devices(app).size() == 2);
	REQUIRE(app.waitUntil([&] { return elements(app, "#import-midi-devices").empty(); }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 2; }));

	// A checked name that is taken installs none, and the dialog says why.
	app.call("midiDevice.remove", {{"name", "My Synth"}});
	import();
	click(app, "#import-devices input[device=\"2\"]");
	REQUIRE(app.waitUntil([&] { return elements(app, "#import-devices input[checked]").size() == 2; }));
	click(app, "#import-devices-ok");
	REQUIRE(app.waitUntil([&] { return message("#import-devices-message").find("already") != std::string::npos; }));
	CHECK(!devices(app).contains("My Synth"));
	click(app, "#import-midi-devices button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, "#import-midi-devices").empty(); }));

	// A file that isn't a setup lists no devices, and the dialog says why.
	const std::filesystem::path notSetup = dir.path() / "Notes.txt";
	std::ofstream(notSetup, std::ios::binary) << "not a setup";
	click(app, "#import-setup");
	answer(notSetup);
	REQUIRE(app.waitUntil(
		[&] { return message("#import-devices-message").find("isn't a MIDI device setup") != std::string::npos; }));
	CHECK(elements(app, "#import-devices input").empty());
	click(app, "#import-midi-devices button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, "#import-midi-devices").empty(); }));

	// Export Setup into a folder that doesn't exist writes nothing, and the manager says why.
	click(app, "#export-setup");
	answer(dir.path() / "Missing" / "Studio.xml");
	REQUIRE(app.waitUntil([&] { return message("#midi-devices-message").find("can't write") != std::string::npos; }));
	CHECK(!std::filesystem::exists(dir.path() / "Missing"));
	click(app, "#close");
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-devices").empty(); }));
}

TEST_CASE("the MIDI device manager follows external settings and groups interleaved folders", "[ui]")
{
	test::UiApp app{{900, 640}};
	Json value = {{"Synth",
		{{"banks",
			{{{"name", "Bank"},
				{"patches",
					{{{"name", "First"}, {"program", 0}, {"folder", "Keys"}}, {{"name", "Root"}, {"program", 1}},
						{{"name", "Other"}, {"program", 2}, {"folder", "Strings"}},
						{{"name", "Last"}, {"program", 3}, {"folder", "Keys"}}}}}}}}}};
	app.call("settings.set", {{"key", "midi.devices"}, {"value", value}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#midi-devices").empty(); }));
	SECTION("each folder appears once, with its patches together")
	{
		const Json rows = elements(app, "#patch-banks listitem");
		REQUIRE(rows.size() == 7);
		CHECK_THAT(rows[1].at("text").get<std::string>(), ContainsSubstring("Keys"));
		CHECK_THAT(rows[2].at("text").get<std::string>(), ContainsSubstring("First"));
		CHECK_THAT(rows[3].at("text").get<std::string>(), ContainsSubstring("Last"));
		CHECK_THAT(rows[4].at("text").get<std::string>(), ContainsSubstring("Root"));
		CHECK_THAT(rows[5].at("text").get<std::string>(), ContainsSubstring("Strings"));
	}
	SECTION("external edits preserve the selected device and follow removal and reopening")
	{
		app.call("midiDevice.install", {{"name", "Another"}});
		REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 2; }));
		CHECK(attribute(app, "#installed-devices", "value") == "2"); // Synth is still selected
		value = devices(app);
		value.at("Synth").at("banks")[0]["name"] = "Changed";
		app.call("settings.set", {{"key", "midi.devices"}, {"value", value}});
		REQUIRE(app.waitUntil([&] { return elements(app, "#patch-banks listitem")[0].at("text") == "Changed"; }));
		app.call("midiDevice.remove", {{"name", "Synth"}});
		REQUIRE(app.waitUntil([&] { return elements(app, "#patch-banks listitem").empty(); }));
		click(app, "#close");
		REQUIRE(app.waitUntil([&] { return elements(app, "#midi-devices").empty(); }));
		app.call("midiDevice.install", {{"name", "Closed"}});
		app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 2; }));
		app.call("midiDevice.remove", {{"name", "Another"}});
		CHECK(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 1; }));
	}
}

TEST_CASE("the MIDI device manager edits banks and presets only with Enable Edit", "[ui]")
{
	test::UiApp app{{900, 640}};
	app.call("midiDevice.install", {{"name", "Synth"}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#midi-devices").empty(); }));
	const auto type = [&](const std::string& id, const std::string& text)
	{
		click(app, id);
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
	};
	const auto banks = [&] { return devices(app).at("Synth").at("banks"); };
	REQUIRE(elements(app, "#enable-edit").size() == 1);
	click(app, "#enable-edit");
	click(app, "#create-bank");
	REQUIRE(app.waitUntil([&] { return banks().size() == 1; }));
	type("#patch-name", "Custom Bank");
	click(app, "#apply-patch");
	REQUIRE(app.waitUntil([&] { return banks()[0].at("name") == "Custom Bank"; }));
	click(app, "#new-preset");
	REQUIRE(app.waitUntil([&] { return banks()[0].at("patches").size() == 1; }));
	type("#patch-name", "My <Piano>");
	type("#patch-folder", "Keys & Pads");
	type("#patch-program", "128");
	type("#patch-bank", "16384");
	click(app, "#apply-patch");
	const Json expected = {{"name", "My <Piano>"}, {"folder", "Keys & Pads"}, {"program", 127}, {"bank", 16383}};
	REQUIRE(app.waitUntil([&] { return banks()[0].at("patches")[0] == expected; }));
	CHECK_THAT(
		elements(app, "#patch-banks .patch-name")[0].at("text").get<std::string>(), ContainsSubstring("My <Piano>"));
	// Invalid numbers report an error without changing settings.
	type("#patch-program", "129");
	click(app, "#apply-patch");
	CHECK(banks()[0].at("patches")[0] == expected);
	CHECK(!elements(app, "#midi-devices-message")[0].value("text", std::string()).empty());
	type("#patch-program", "1");
	type("#patch-bank", "");
	click(app, "#apply-patch");
	REQUIRE(app.waitUntil([&] { return banks()[0].at("patches")[0].at("program") == 0; }));
	CHECK(!banks()[0].at("patches")[0].contains("bank"));
	click(app, "#enable-edit");
	CHECK(elements(app, "#create-bank")[0].at("attributes").contains("disabled"));
	click(app, "#enable-edit");
	click(app, "#remove-patch");
	REQUIRE(app.waitUntil([&] { return banks()[0].at("patches").empty(); }));
	// A folder groups presets: rename and remove the group as a whole.
	click(app, "#new-preset");
	type("#patch-folder", "Keys");
	click(app, "#apply-patch");
	click(app, "#new-preset");
	REQUIRE(app.waitUntil([&] { return banks()[0].at("patches").size() == 2; }));
	click(app, "#patch-banks listitem[value=folder1-1]");
	type("#patch-name", "Renamed Keys");
	click(app, "#apply-patch");
	REQUIRE(app.waitUntil([&] { return banks()[0].at("patches")[0].at("folder") == "Renamed Keys"; }));
	CHECK(banks()[0].at("patches")[1].at("folder") == "Renamed Keys");
	click(app, "#remove-patch");
	REQUIRE(app.waitUntil([&] { return banks()[0].at("patches").empty(); }));
	click(app, "#patch-banks listitem[value=bank1]");
	app.ui().key(std::nullopt, "Backspace");
	CHECK(app.waitUntil([&] { return banks().empty(); }));
}

TEST_CASE("the MIDI device manager makes empty and nested folders and moves presets by drag and drop", "[ui]")
{
	// Reference manual p. 1111: New Folder in the selected bank or folder, presets dragged among banks and folders.
	test::UiApp app{{900, 640}};
	const Json value = {{"Synth",
		{{"banks",
			{{{"name", "Bank"},
				 {"patches",
					 {{{"name", "Piano"}, {"program", 0}, {"folder", "Keys"}}, {{"name", "Lead"}, {"program", 1}}}}},
				{{"name", "Drums"}, {"patches", {{{"name", "Kit"}, {"program", 8}}}}}}}}}};
	app.call("settings.set", {{"key", "midi.devices"}, {"value", value}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#midi-devices").empty(); }));
	const auto banks = [&] { return devices(app).at("Synth").at("banks"); };
	// The value of the first row of a bank or folder with that name, or of a preset with it before its program.
	const auto key = [&](const std::string& name)
	{
		std::string found;
		for (const Json& item : elements(app, "#patch-banks listitem"))
		{
			const auto text = item.value("text", std::string());
			if (found.empty() &&
				(text == name || (text.rfind(name, 0) == 0 && text.find("Program", name.size()) <= name.size() + 1)))
				found = item.at("attributes").at("value").get<std::string>();
		}
		INFO("the row " << name);
		REQUIRE(!found.empty());
		return found;
	};
	const auto row = [&](const std::string& name) { return "#patch-banks listitem[value=" + key(name) + "]"; };
	const auto rename = [&](const std::string& name)
	{
		click(app, "#patch-name");
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, name);
		click(app, "#apply-patch");
	};
	click(app, "#enable-edit");

	// An empty folder in the bank, and one in it, which keep their names unique and stay while empty.
	click(app, row("Bank"));
	click(app, "#new-folder");
	REQUIRE(app.waitUntil([&] { return banks()[0].value("folders", Json::array()) == Json{"New Folder"}; }));
	CHECK(attribute(app, "#patch-banks", "value") == key("New Folder"));
	click(app, "#new-folder");
	REQUIRE(app.waitUntil([&] { return banks()[0].at("folders") == Json{"New Folder", "New Folder/New Folder"}; }));
	click(app, row("Bank"));
	click(app, "#new-folder");
	REQUIRE(app.waitUntil([&] { return banks()[0].at("folders").size() == 3; }));
	CHECK(banks()[0].at("folders")[2] == "New Folder 2");

	// Renaming a folder takes the folders and presets inside it along; a name with / is refused.
	click(app, row("New Folder"));
	rename("Pianos");
	REQUIRE(
		app.waitUntil([&] { return banks()[0].at("folders") == Json{"Pianos", "Pianos/New Folder", "New Folder 2"}; }));
	click(app, row("New Folder"));
	rename("A/B");
	CHECK_THAT(elements(app, "#midi-devices-message")[0].value("text", std::string()), ContainsSubstring("/"));
	rename("Grand");
	REQUIRE(app.waitUntil([&] { return banks()[0].at("folders")[1] == "Pianos/Grand"; }));
	click(app, "#new-preset");
	REQUIRE(app.waitUntil([&] { return banks()[0].at("patches").size() == 3; }));
	CHECK(banks()[0].at("patches")[2].at("folder") == "Pianos/Grand");
	const Json rows = elements(app, "#patch-banks listitem");
	REQUIRE(rows.size() == 10);
	CHECK(rows[5].at("attributes").at("level") == "2"); // Grand, in Pianos
	CHECK(rows[6].at("attributes").at("level") == "3"); // its preset

	// Drag and drop: a preset onto another bank goes to its end, out of its folder; onto a preset, before it there.
	app.ui().drag(std::nullopt, {row("Lead"), 0, std::nullopt}, {row("Drums"), 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return banks()[1].at("patches").size() == 2; }));
	CHECK(banks()[1].at("patches")[1] == Json{{"name", "Lead"}, {"program", 1}});
	app.ui().drag(std::nullopt, {row("Piano"), 0, std::nullopt}, {row("Kit"), 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return banks()[1].at("patches").size() == 3; }));
	CHECK(banks()[1].at("patches")[0] == Json{{"name", "Piano"}, {"program", 0}});
	// Keys only existed through Piano, and stays as an empty folder until it is removed.
	CHECK(banks()[0].at("folders") == Json{"Pianos", "Pianos/Grand", "New Folder 2", "Keys"});
	// Onto a later preset of the same bank: before it, counted without the dragged preset.
	app.ui().drag(std::nullopt, {row("Piano"), 0, std::nullopt}, {row("Lead"), 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return banks()[1].at("patches")[0].at("name") == "Kit"; }));
	CHECK(banks()[1].at("patches")[1].at("name") == "Piano");
	CHECK(banks()[1].at("patches")[2].at("name") == "Lead");
	app.ui().drag(std::nullopt, {row("Kit"), 0, std::nullopt}, {row("Grand"), 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return banks()[0].at("patches").size() == 2; }));
	CHECK(banks()[0].at("patches")[1] == Json{{"name", "Kit"}, {"program", 8}, {"folder", "Pianos/Grand"}});

	// Removing a folder removes the folders and presets inside it.
	click(app, row("Pianos"));
	click(app, "#remove-patch");
	REQUIRE(app.waitUntil([&] { return banks()[0].at("folders") == Json{"New Folder 2", "Keys"}; }));
	CHECK(banks()[0].at("patches").empty());

	// Without Enable Edit, a drag moves nothing.
	click(app, "#enable-edit");
	app.ui().drag(std::nullopt, {row("Lead"), 0, std::nullopt}, {row("Bank"), 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(banks()[1].at("patches").size() == 2);
}

TEST_CASE("the MIDI device manager adds a checked range of presets from a selected template", "[ui]")
{
	test::UiApp app{{900, 640}};
	const Json patch = {{"name", "Brass"}, {"program", 125}, {"bank", 300}, {"folder", "Winds"}};
	app.call("settings.set",
		{{"key", "midi.devices"}, {"value", {{"Synth", {{"banks", {{{"name", "Bank"}, {"patches", {patch}}}}}}}}}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#midi-devices").empty(); }));
	click(app, "#enable-edit");
	click(app, "#patch-banks listitem[value=patch1-1]");
	const auto count = [&](const std::string& text)
	{
		click(app, "#preset-count");
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
		click(app, "#multiple-presets");
	};
	const auto patches = [&] { return devices(app).at("Synth").at("banks")[0].at("patches"); };
	REQUIRE(elements(app, "#multiple-presets").size() == 1);
	for (const char* invalid : {"words", "0", "1.5", "4"}) // the last range would exceed program 128
	{
		count(invalid);
		CHECK(patches().size() == 1);
		CHECK(!elements(app, "#midi-devices-message")[0].value("text", std::string()).empty());
	}
	count("3");
	REQUIRE(app.waitUntil([&] { return patches().size() == 4; }));
	for (int i = 1; i <= 3; ++i)
	{
		const Json added = patches()[i];
		CHECK(added.at("program") == 124 + i);
		CHECK(added.at("name") == "Brass " + std::to_string(i));
		CHECK(added.at("bank") == 300);
		CHECK(added.at("folder") == "Winds");
	}

	// With a folder selected, the presets go into it; New Folder with a preset selected goes into its folder.
	click(app, "#patch-banks listitem[value=folder1-1]");
	count("2");
	REQUIRE(app.waitUntil([&] { return patches().size() == 6; }));
	for (int i = 1; i <= 2; ++i)
	{
		const Json added = patches()[3 + i];
		CHECK(added == Json{{"name", "Preset " + std::to_string(i)}, {"program", i - 1}, {"folder", "Winds"}});
	}
	click(app, "#patch-banks listitem[value=patch1-1]");
	click(app, "#new-folder");
	REQUIRE(app.waitUntil(
		[&]
		{
			return devices(app).at("Synth").at("banks")[0].value("folders", Json::array()) == Json{"Winds/New Folder"};
		}));
}

TEST_CASE("the inspector chooses the MIDI channel a MIDI track's patch goes out on", "[ui]")
{
	test::UiApp app{{1200, 600}};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.shell().step(std::chrono::milliseconds(0));
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	app.appUi().trackList()->select({track});
	const auto shows = [&](const std::string& value)
	{
		return app.waitUntil(
			[&] { return attribute(app, ".inspector select[control=midiChannel]", "value") == value; });
	};
	REQUIRE(shows("any"));
	CHECK(selected(app, ".inspector select[control=midiChannel]") == "Any");

	// Any, then channels 1 to 16.
	choose(app, ".inspector select[control=midiChannel]", 10);
	REQUIRE(app.waitUntil([&] { return channel(app).at("midiChannel") == 9; }));
	REQUIRE(shows("9"));
	CHECK(selected(app, ".inspector select[control=midiChannel]") == "10");
	app.call("channel.set", {{"channel", channel(app).at("id")}, {"midiChannel", nullptr}});
	CHECK(shows("any"));
}

TEST_CASE("the track list's MIDI channel control chooses the MIDI channel of a MIDI track", "[ui]")
{
	test::UiApp app{{1200, 600}};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.call("settings.set",
		{{"key", "ui.trackControls"},
			{"value", {{"midi", {"mute", "solo", "midiChannel"}}, {"audio", {"mute", "midiChannel"}}}}});
	app.call("track.add", {{"type", "midi"}});
	app.call("track.add", {{"type", "audio"}});
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 2; }));
	const std::string list = ".track-list select[control=midiChannel]";
	// MIDI tracks only: the audio track's row doesn't show it, although its controls name it.
	REQUIRE(app.waitUntil([&] { return elements(app, ".track-list [control=mute]").size() == 2; }));
	REQUIRE(app.waitUntil([&] { return elements(app, list).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return attribute(app, list, "value") == "any"; }));
	CHECK(selected(app, list) == "Any");

	choose(app, list, 3);
	REQUIRE(app.waitUntil([&] { return channel(app).at("midiChannel") == 2; }));
	CHECK(app.waitUntil([&] { return attribute(app, list, "value") == "2"; }));
	CHECK(selected(app, list) == "3");
	app.call("channel.set", {{"channel", channel(app).at("id")}, {"midiChannel", nullptr}});
	CHECK(app.waitUntil([&] { return attribute(app, list, "value") == "any"; }));
}

TEST_CASE("the track list's program selector chooses a MIDI track's program or its device's patches by name", "[ui]")
{
	// The track controls' Programs (reference manual p. 195), the inspector's program selector (pp. 1108, 1113).
	test::UiApp app{{1200, 600}};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", {{"midi", {"mute", "solo", "program"}}}}});
	app.call("track.add", {{"type", "midi"}});
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	const std::string list = ".track-list select[control=program]";
	REQUIRE(app.waitUntil([&] { return elements(app, list).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return attribute(app, list, "value") == "off"; }));
	CHECK(selected(app, list) == "Off");

	// Without a device: Off and programs 1 to 128, keeping the bank.
	const Json id = channel(app).at("id");
	app.call("channel.set", {{"channel", id}, {"bank", 300}});
	choose(app, list, 3);
	REQUIRE(app.waitUntil([&] { return channel(app).at("program") == 2; }));
	CHECK(channel(app).at("bank") == 300);
	CHECK(app.waitUntil([&] { return attribute(app, list, "value") == "2:300"; }));
	CHECK(selected(app, list) == "3");

	// With an installed device: its patches by name, the track's own patch listed, and the list following the setting.
	app.call("channel.set", {{"channel", id}, {"device", "Sound Module"}});
	app.call("midiDevice.install", {{"name", "Sound Module"}, {"template", "gm"}});
	REQUIRE(app.waitUntil([&] { return selected(app, list) == "Program 3"; }));
	app.call("channel.set", {{"channel", id}, {"program", 0}, {"bank", nullptr}});
	REQUIRE(app.waitUntil([&] { return selected(app, list) == "Piano / Acoustic Grand Piano"; }));
	choose(app, list, 4);
	REQUIRE(app.waitUntil([&] { return channel(app).at("program") == 4; }));
	CHECK(channel(app).at("bank").is_null());
	CHECK(app.waitUntil([&] { return selected(app, list) == "Piano / Electric Piano 1"; }));
	click(app, list); // back to Off
	for (int i = 0; i < 5; ++i)
		app.ui().key(std::nullopt, "Up");
	click(app, list);
	CHECK(app.waitUntil([&] { return channel(app).at("program").is_null(); }));
}

TEST_CASE("the track list's Programs on an instrument track chooses one of its instrument's programs", "[ui]")
{
	// The instrument track's Programs (reference manual pp. 194, 989): its instrument's programs, not the MIDI track's
	// program changes. It shows the program whose values the instrument's parameters have.
	test::UiApp app{{1200, 600}};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", {{"instrument", {"mute", "solo", "program"}}}}});
	const Json added = app.call("track.add", {{"type", "instrument"}});
	const Json id = added.at("channel").at("id");
	app.call("channel.set", {{"channel", id}, {"instrument", "testSynth"}});
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	const std::string list = ".track-list select[control=program]";
	const auto programs = [&]
	{
		std::vector<std::string> names;
		for (const Json& option : test::selectOptions(app, list))
			names.push_back(option.at("text").get<std::string>());
		return names;
	};
	REQUIRE(app.waitUntil([&] { return programs() == std::vector<std::string>{"No Program", "Pluck", "Pad"}; }));
	CHECK(selected(app, list) == "No Program");

	const Json release = {{"type", "instrument"}, {"parameter", 2}}; // the test synth's Release
	const auto value = [&]
	{ return app.call("parameter.get", {{"channel", id}, {"target", release}}).at("parameter").at("value"); };
	choose(app, list, 2);
	REQUIRE(app.waitUntil([&] { return value() == 3.0; }));
	CHECK(app.waitUntil([&] { return selected(app, list) == "Pad"; }));
	app.call("parameter.set", {{"channel", id}, {"target", release}, {"value", 1.0}});
	CHECK(app.waitUntil([&] { return selected(app, list) == "No Program"; }));
	app.call("instrument.loadProgram", {{"channel", id}, {"program", "Pluck"}});
	CHECK(app.waitUntil([&] { return selected(app, list) == "Pluck"; }));
	// No Program loads nothing: the list shows Pluck again, which the instrument's parameters still have.
	click(app, list);
	app.ui().key(std::nullopt, "Up");
	click(app, list);
	CHECK(selected(app, list) == "Pluck");

	// An instrument without programs has none to choose.
	app.call("channel.set", {{"channel", id}, {"instrument", "sampler"}});
	CHECK(app.waitUntil([&] { return programs() == std::vector<std::string>{"No Program"}; }));
}

TEST_CASE("an external instrument's track chooses the patches of its MIDI device", "[ui]")
{
	// External instruments (#1867, docs/features/external-hardware.md): the programs of the inspector and the track
	// list are those of the MIDI device associated with the instrument, as on a MIDI track that plays to the device.
	test::UiApp app{{1200, 600}};
	app.call("midiDevice.install", {{"name", "Sound Module"}, {"template", "gm"}});
	app.call("externalInstrument.add", {{"name", "Module"}});
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", {{"instrument", {"mute", "solo", "program"}}}}});
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.shell().step(std::chrono::milliseconds(0));
	const Json added = app.call("track.add", {{"type", "instrument"}});
	const Json id = added.at("channel").at("id");
	app.call("channel.set", {{"channel", id}, {"instrument", "externalInstrument:Module"}});
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	app.appUi().trackList()->select({added.at("track").at("id").get<uint64_t>()});
	const std::string inspector = ".inspector select[control=program]";
	const std::string list = ".track-list select[control=program]";
	const auto both = [&](const std::string& text)
	{
		return app.waitUntil(
			[&]
			{
				return elements(app, inspector).size() == 1 && elements(app, list).size() == 1 &&
					selected(app, inspector) == text && selected(app, list) == text;
			});
	};
	const auto disabled = [&](const std::string& select)
	{ return elements(app, select)[0].at("attributes").contains("disabled"); };

	// Without a MIDI device there is nothing to choose.
	REQUIRE(both("Off"));
	CHECK(app.waitUntil([&] { return disabled(inspector) && disabled(list); }));
	CHECK(test::selectOptions(app, inspector).size() == 1);

	// The device's patches, once the instrument has it, in both.
	app.call("externalInstrument.set", {{"name", "Module"}, {"midiDevice", "Sound Module"}});
	REQUIRE(app.waitUntil([&] { return !disabled(inspector) && !disabled(list); }));
	CHECK(test::selectOptions(app, inspector).size() == 129);
	choose(app, inspector, 1);
	REQUIRE(app.waitUntil([&] { return channel(app).at("program") == 0; }));
	CHECK(channel(app).at("bank").is_null());
	REQUIRE(both("Piano / Acoustic Grand Piano"));
	choose(app, list, 4);
	REQUIRE(app.waitUntil([&] { return channel(app).at("program") == 4; }));
	REQUIRE(both("Piano / Electric Piano 1"));

	// A device that goes leaves the track's patch, by its number.
	app.call("midiDevice.remove", {{"name", "Sound Module"}});
	REQUIRE(both("Program 5"));
	CHECK(app.waitUntil([&] { return disabled(inspector) && disabled(list); }));

	// Another instrument has programs of its own again.
	app.call("channel.set", {{"channel", id}, {"instrument", "testSynth"}});
	REQUIRE(both("No Program"));
	CHECK(app.waitUntil([&] { return !disabled(inspector) && !disabled(list); }));
	choose(app, inspector, 2);
	CHECK(both("Pad"));
}

TEST_CASE("the track list's program selector lists the patches of a device installed before the project opens", "[ui]")
{
	// midi.devices is a user setting that stays from one session to the next, so the devices are usually there before
	// the track list is: it reads them with settings.get (reference manual p. 1113).
	test::UiApp app{{1200, 600}};
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", {{"midi", {"mute", "solo", "program"}}}}});
	app.call("midiDevice.install", {{"name", "Sound Module"}, {"template", "gm"}});
	app.call("track.add", {{"type", "midi"}});
	app.call("channel.set", {{"channel", channel(app).at("id")}, {"device", "Sound Module"}, {"program", 0}});
	app.shell().step(std::chrono::milliseconds(0)); // the commands' events, which no project window gets
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	const std::string list = ".track-list select[control=program]";
	REQUIRE(app.waitUntil([&] { return elements(app, list).size() == 1; }));
	CHECK(app.waitUntil([&] { return selected(app, list) == "Piano / Acoustic Grand Piano"; }));
}

TEST_CASE("the MIDI device manager's Bank Assignment gives a MIDI channel one bank in the program selector", "[ui]")
{
	// Reference manual p. 1109: a device with several banks shows the bank assigned to the track's MIDI channel.
	test::UiApp app{{1200, 640}};
	app.appUi().showProject();
	app.appUi().docking().open("inspector");
	app.call("midiDevice.install", {{"name", "Synth"}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#midi-devices").empty(); }));
	const auto shown = [&]
	{
		const Json classes = elements(app, "#bank-assignment")[0].value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "unavailable") == classes.end();
	};
	CHECK(!shown()); // a single bank needs none
	app.call("midiDevice.set",
		{{"name", "Synth"},
			{"banks",
				{{{"name", "Patches"}, {"patches", {{{"name", "Piano"}, {"program", 0}}}}},
					{{"name", "Drums"}, {"patches", {{{"name", "Kit"}, {"program", 0}, {"bank", 1}}}}}}}});
	REQUIRE(app.waitUntil(shown));
	CHECK(selected(app, "#assign-bank") == "All Banks");
	choose(app, "#assign-channel", 9);
	choose(app, "#assign-bank", 2);
	REQUIRE(app.waitUntil([&] { return devices(app).at("Synth").value("bankAssignment", Json()) == Json{{"10", 1}}; }));
	choose(app, "#assign-channel", 1); // channel 11 has none
	CHECK(app.waitUntil([&] { return selected(app, "#assign-bank") == "All Banks"; }));
	click(app, "#close");

	const Json added = app.call("track.add", {{"type", "midi"}});
	app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"device", "Synth"}, {"midiChannel", 9}});
	app.appUi().trackList()->select({added.at("track").at("id").get<uint64_t>()});
	const auto programs = [&]
	{
		std::vector<std::string> names;
		for (const Json& option : test::selectOptions(app, ".inspector select[control=program]"))
			names.push_back(option.at("text").get<std::string>());
		return names;
	};
	CHECK(app.waitUntil([&] { return programs() == std::vector<std::string>{"Off", "Kit"}; }));
	app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"midiChannel", 0}});
	CHECK(
		app.waitUntil([&] { return programs() == std::vector<std::string>{"Off", "Patches / Piano", "Drums / Kit"}; }));
	// A track on Any uses channel 1's bank (GNUbase's choice).
	app.call("midiDevice.set",
		{{"name", "Synth"}, {"banks", devices(app).at("Synth").at("banks")},
			{"bankAssignment", {{"1", 1}, {"10", 1}}}});
	app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"midiChannel", nullptr}});
	CHECK(app.waitUntil([&] { return programs() == std::vector<std::string>{"Off", "Kit"}; }));
	// Removing a bank in the manager keeps the channels on the banks they had.
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#patch-banks listitem[value=bank1]").empty(); }));
	click(app, "#enable-edit");
	click(app, "#patch-banks listitem[value=bank1]");
	click(app, "#remove-patch");
	REQUIRE(app.waitUntil([&] { return devices(app).at("Synth").at("banks").size() == 1; }));
	CHECK(devices(app).at("Synth").value("bankAssignment", Json()) == Json{{"1", 0}, {"10", 0}});
}

TEST_CASE("Open Device shows a MIDI device's panels, whose controls send to the device's output", "[ui]")
{
	// Device panels, reference manual pp. 1115-1117: the device's output is a dummy loopback, whose input the test
	// listens to.
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Synth");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	test::UiApp app{{900, 640}, std::move(backends)};
	std::mutex mutex;
	std::vector<std::vector<int>> controls;
	const std::unique_ptr<midi::Input> input = dummy.openInput("Synth",
		[&](const audio::MidiMessage& message, HostTime /*time*/)
		{
			const std::scoped_lock lock(mutex);
			controls.push_back({message.bytes[0], message.bytes[1], message.bytes[2]});
		});
	const auto received = [&]
	{
		const std::scoped_lock lock(mutex);
		return controls;
	};
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json filter = {{"name", "Filter"}, {"channel", 2},
		{"controls",
			{{{"name", "Cutoff"}, {"controller", 74}, {"default", 64}},
				{{"name", "Level"}, {"kind", "fader"}, {"controller", 7}, {"default", 100}},
				{{"name", "Hold"}, {"kind", "switch"}, {"controller", 64}}, {{"name", "Envelope"}, {"kind", "label"}},
				{{"name", "Attack"}, {"kind", "dataEntry"}, {"controller", 73}}}}};
	const Json mod = {{"name", "Mod"}, {"controls", {{{"name", "Depth"}, {"controller", 1}}}}};
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()}, {"output", "dummy/out/Synth"}, {"panels", {filter, mod}}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 1; }));
	click(app, "#open-device");
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().devicePanelWindow()) != nullptr; }));
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control", panel).size() == 5; }));
	// The panel's controls have no place (it was made before places were a thing), so they flow into rows
	// instead of standing below each other or lying on top of each other.
	{
		std::set<std::pair<int, int>> places;
		for (const Json& each : elements(app, "#device-controls .device-control", panel))
		{
			const Json found = each.at("box");
			places.insert({found.at("x").get<int>(), found.at("y").get<int>()});
		}
		CHECK(places.size() == 5);
	}
	CHECK(elements(app, "#device-panel-title", panel)[0].at("text") == "Rack");
	CHECK(elements(app, "#device-controls knob", panel).size() == 1);
	CHECK(elements(app, "#device-controls fader", panel).size() == 1);
	CHECK(elements(app, "#device-controls input.checkbox", panel).size() == 1);
	CHECK(elements(app, "#device-controls .device-label", panel).size() == 1); // takes a row
	CHECK(attribute(app, "knob[control=\"1\"]", "value", panel) == "64");
	CHECK(!elements(app, "#edit-panel", panel)[0].at("attributes").contains("disabled"));
	CHECK(!elements(app, "#remove-panel", panel)[0].at("attributes").contains("disabled"));

	// The knob's Up key sends one step more and the switch its max, as controllers on the panel's MIDI channel.
	click(app, "knob[control=\"1\"]", 1, panel);
	app.ui().key(panel, "Up");
	click(app, "input[control=\"3\"]", 1, panel);
	REQUIRE(app.waitUntil([&] { return received().size() == 2; }));
	CHECK(received() == std::vector<std::vector<int>>{{0xB1, 74, 65}, {0xB1, 64, 127}});
	CHECK(elements(app, ".device-value[control=\"1\"]", panel)[0].at("text") == "65");

	// Another client's move shows too, and a value typed into a data entry field goes out.
	app.call("midiDevice.sendControl", {{"device", "Rack"}, {"panel", "Filter"}, {"control", "Level"}, {"value", 20}});
	REQUIRE(app.waitUntil([&] { return attribute(app, "fader[control=\"2\"]", "value", panel) == "20"; }));
	click(app, "valuefield[control=\"5\"]", 2, panel);
	app.ui().key(panel, "Mod+A");
	app.ui().text(panel, "9");
	app.ui().key(panel, "Enter");
	REQUIRE(app.waitUntil([&] { return received().size() == 4; }));
	CHECK(received()[3] == std::vector<int>{0xB1, 73, 9});

	// Without an output the panel, which keeps its values, says so and sends nothing.
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"output", ""}});
	REQUIRE(app.waitUntil([&] { return !devices(app).at("Rack").contains("output"); }));
	CHECK(elements(app, ".device-value[control=\"1\"]", panel)[0].at("text") == "65");
	click(app, "input[control=\"3\"]", 1, panel);
	REQUIRE(app.waitUntil(
		[&] { return elements(app, "#device-panel-message", panel)[0].at("text") == "The device has no output"; }));
	CHECK(received().size() == 4);

	// Edit Panel on the panel whose controls have no place gives them places, one after the other in rows:
	// in the edit area they don't lie on top of each other in the corner.
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object", panel).size() == 5; }));
	{
		const Json stage = elements(app, "#panel-stage", panel)[0].at("box");
		std::set<std::pair<int, int>> places;
		for (const Json& object : elements(app, "#panel-stage .panel-object", panel))
		{
			const Json found = object.at("box");
			places.insert({found.at("x").get<int>() - stage.at("x").get<int>(),
				found.at("y").get<int>() - stage.at("y").get<int>()});
		}
		CHECK(places.size() == 5);
	}
	click(app, "#panel-editor-close", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-panel-editor", panel).empty(); }));

	// The other panel, and none once the device has no panels.
	choose(app, "#device-panels", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control", panel).size() == 1; }));
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", Json::array()}});
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control", panel).empty(); }));
	CHECK(elements(app, "#device-panel-choice", panel)[0].at("text") == "No panels");
	CHECK(elements(app, "#edit-panel", panel)[0].at("attributes").contains("disabled"));
	CHECK(elements(app, "#remove-panel", panel)[0].at("attributes").contains("disabled"));
	CHECK(received().size() == 4);
}

TEST_CASE(
	"the Edit Panel window builds a device's panels from New Panel, with controls added, edited and removed", "[ui]")
{
	// Building device panels, the separate document MIDI Devices pp. 10-12.
	test::UiApp app{{900, 640}};
	app.call("midiDevice.install", {{"name", "Rack"}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 1; }));
	click(app, "#open-device");
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().devicePanelWindow()) != nullptr; }));
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	REQUIRE(app.waitUntil([&] { return elements(app, "#new-panel", panel).size() == 1; }));
	const auto type = [&](const std::string& selector, const std::string& text)
	{
		click(app, selector, 1, panel);
		app.ui().key(panel, "Mod+A");
		app.ui().text(panel, text);
	};
	const auto field = [](int row, const std::string& name)
	{ return "[control=\"" + std::to_string(row) + "\"][field=\"" + name + "\"]"; };
	const auto panels = [&] { return devices(app).at("Rack").at("panels"); };
	const auto message = [&] { return elements(app, "#panel-editor-message", panel)[0].value("text", std::string()); };

	// New Panel adds an empty panel, named so, and opens the Edit Panel window on it.
	click(app, "#new-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#midi-panel-editor", panel).empty() && panels().size() == 1; }));
	CHECK(panels()[0].at("name") == "Panel");
	CHECK(panels()[0].at("controls").empty());
	CHECK(attribute(app, "#panel-name", "value", panel) == "Panel");

	click(app, "#add-control", 1, panel);
	click(app, "#add-control", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row", panel).size() == 2; }));
	CHECK(attribute(app, "input" + field(1, "name"), "value", panel) == "Control 1");
	CHECK(attribute(app, "input" + field(2, "controller"), "value", panel) == "2");
	// The fields line up with their column headers.
	const auto box = [&](const std::string& selector) { return elements(app, selector, panel)[0].at("box"); };
	CHECK(box(".control-head .control-name").at("width") == box("input" + field(1, "name")).at("width"));
	CHECK(box(".control-head .control-kind").at("width") == box("select" + field(1, "kind")).at("width"));
	CHECK(box(".control-head .control-kind").at("x") == box("select" + field(1, "kind")).at("x"));

	type("#panel-name", "Filter");
	type("#panel-channel", "2");
	type("input" + field(1, "name"), "Cutoff");
	type("input" + field(1, "controller"), "74");
	type("input" + field(1, "default"), "64");
	type("input" + field(2, "name"), "Level");
	choose(app, "select" + field(2, "kind"), 1, panel);
	type("input" + field(2, "controller"), "7");
	type("input" + field(2, "max"), "100");
	click(app, "#panel-editor-apply", 1, panel);
	REQUIRE(app.waitUntil([&] { return panels()[0].at("name") == "Filter"; }));
	const Json written = panels()[0];
	CHECK(written.at("channel") == 2);
	REQUIRE(written.at("controls").size() == 2);
	CHECK(written.at("controls")[0].at("name") == "Cutoff");
	CHECK(written.at("controls")[0].at("kind") == "knob");
	CHECK(written.at("controls")[0].at("controller") == 74);
	CHECK(written.at("controls")[0].at("default") == 64);
	CHECK(written.at("controls")[1].at("kind") == "fader");
	CHECK(written.at("controls")[1].at("controller") == 7);
	CHECK(written.at("controls")[1].at("max") == 100);
	CHECK(message().empty());
	// The panel dialog behind shows the edited panel's controls.
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control", panel).size() == 2; }));

	// What isn't valid is reported and changes nothing: a number that isn't whole, and two controls with one name.
	type("input" + field(2, "controller"), "7.5");
	click(app, "#panel-editor-apply", 1, panel);
	CHECK(!message().empty());
	type("input" + field(2, "controller"), "7");
	type("input" + field(2, "name"), "Cutoff");
	click(app, "#panel-editor-apply", 1, panel);
	CHECK(!message().empty());
	CHECK(panels()[0] == written);

	// Remove takes a control out of the window; Apply writes the rest, and the window can be opened again with Edit
	// Panel.
	click(app, "button.remove-control[control=\"2\"]", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row.removed", panel).size() == 1; }));
	click(app, "#panel-editor-apply", 1, panel);
	REQUIRE(app.waitUntil([&] { return panels()[0].at("controls").size() == 1; }));
	click(app, "#panel-editor-close", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-panel-editor", panel).empty(); }));
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row", panel).size() == 1; }));
	CHECK(attribute(app, "input" + field(1, "name"), "value", panel) == "Cutoff");
	click(app, "#panel-editor-close", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-panel-editor", panel).empty(); }));

	// A second New Panel takes a name that isn't taken ("Panel" is, after the first), and Remove Panel removes the
	// panel shown.
	click(app, "#new-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return panels().size() == 2; }));
	CHECK(panels()[1].at("name") == "Panel");
	click(app, "#panel-editor-close", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-panel-editor", panel).empty(); }));
	click(app, "#new-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return panels().size() == 3 && !elements(app, "#midi-panel-editor", panel).empty(); }));
	CHECK(panels()[2].at("name") == "Panel 2");

	// Renaming the shown panel in the Edit Panel window keeps the device panel on it, not on the first panel.
	type("#panel-name", "Other");
	click(app, "#panel-editor-apply", 1, panel);
	REQUIRE(app.waitUntil([&] { return panels()[2].at("name") == "Other"; }));
	CHECK(app.waitUntil([&] { return attribute(app, "#device-panels", "value", panel) == "3"; }));

	// A panel renamed elsewhere while the window is open: Apply says so and leaves the panels as they are.
	Json device = devices(app).at("Rack");
	device["name"] = "Rack";
	device["panels"][2]["name"] = "Moved";
	app.call("midiDevice.set", device);
	REQUIRE(app.waitUntil([&] { return panels()[2].at("name") == "Moved"; }));
	type("#panel-name", "Typed");
	click(app, "#panel-editor-apply", 1, panel);
	CHECK(app.waitUntil([&] { return !message().empty(); }));
	CHECK(panels()[2].at("name") == "Moved");
	click(app, "#panel-editor-close", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-panel-editor", panel).empty(); }));
	click(app, "#remove-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return panels().size() == 2; }));
	CHECK(panels()[0].at("name") == "Filter");
	CHECK(panels()[1].at("name") == "Panel");
}

TEST_CASE("the Edit Panel window places, sizes and aligns a panel's objects", "[ui]")
{
	// Building device panels, the separate document MIDI Devices pp. 9-12: the edit area shows the panel at its
	// size with its objects at their places; objects are added, moved by drag and the arrow keys, resized with their
	// handles, aligned and spaced evenly, sent to front or background, and cut, copied, pasted and deleted; Apply
	// writes the panel with all of it.
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json filter = {{"name", "Filter"}, {"channel", 2}, {"width", 352}, {"height", 200},
		{"controls",
			{{{"name", "Back"}, {"kind", "background"}, {"x", 0}, {"y", 0}, {"width", 352}, {"height", 100},
				 {"color", "#204060"}},
				{{"name", "Cutoff"}, {"controller", 74}, {"default", 64}, {"x", 8}, {"y", 12}, {"width", 48},
					{"height", 64}},
				{{"name", "Notes"}, {"kind", "label"}, {"x", 8}, {"y", 180}, {"width", 96}, {"height", 20}}}}};
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", {filter}}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 1; }));
	click(app, "#open-device");
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().devicePanelWindow()) != nullptr; }));
	const ui::WindowId panel = app.appUi().devicePanelWindow();

	// The device panel's window shows the objects at their places, the background behind them, at the panel's size.
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control.placed", panel).size() == 3; }));
	const auto box = [&](const std::string& selector) { return elements(app, selector, panel)[0].at("box"); };
	CHECK(box(".device-panel-area").at("width") == 352);
	CHECK(box(".device-panel-area").at("height") == 200);
	CHECK(box(".device-background").at("width") == 352);
	CHECK(box(".device-control[control=\"2\"]").at("width") == 48); // Cutoff is the second control
	CHECK(box(".device-control[control=\"2\"]").at("height") == 64);

	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#midi-panel-editor", panel).empty(); }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object", panel).size() == 3; }));
	REQUIRE(elements(app, ".control-row", panel).size() == 3);
	CHECK(attribute(app, "#panel-width", "value", panel) == "352");
	CHECK(attribute(app, "#panel-height", "value", panel) == "200");
	// The background's row has its color, not a controller.
	CHECK(attribute(app, "input[control=\"1\"][field=\"color\"]", "value", panel) == "#204060");
	CHECK(elements(app, "[control=\"1\"][field=\"controller\"]", panel).empty());
	const auto stageBox = [&] { return box("#panel-stage"); };
	// The objects' object attribute is their row's, one-based.
	const auto objectBox = [&](int i) { return box(".panel-object[object=\"" + std::to_string(i) + "\"]"); };
	CHECK(stageBox().at("width") == 352);
	CHECK(stageBox().at("height") == 200);
	CHECK(objectBox(2).at("x").get<int>() - stageBox().at("x").get<int>() == 8); // Cutoff
	CHECK(objectBox(2).at("y").get<int>() - stageBox().at("y").get<int>() == 12);
	CHECK(objectBox(2).at("width") == 48);

	const auto controls = [&] { return devices(app).at("Rack").at("panels")[0].at("controls"); };
	const auto control = [&](const std::string& name)
	{
		for (const Json& each : controls())
			if (each.at("name") == name)
				return each;
		return Json();
	};
	const auto objectOf = [&](const std::string& name)
	{
		const Json list = controls();
		for (size_t i = 0; i < list.size(); ++i)
			if (list[i].at("name") == name)
				return ".panel-object[object=\"" + std::to_string(i + 1) + "\"]";
		return std::string();
	};
	// The control Add Control added, the one that isn't one of the panel's own three.
	const auto extra = [&]
	{
		for (const Json& each : controls())
			if (each.at("name") != "Back" && each.at("name") != "Cutoff" && each.at("name") != "Notes")
				return each;
		return Json();
	};
	const auto apply = [&]
	{
		click(app, "#panel-editor-apply", 1, panel);
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto message = [&] { return elements(app, "#panel-editor-message", panel)[0].value("text", std::string()); };
	const auto type = [&](const std::string& selector, const std::string& text)
	{
		click(app, selector, 1, panel);
		app.ui().key(panel, "Mod+A");
		app.ui().text(panel, text);
	};

	// Add Control adds an object of the chosen kind at a free place, with a row for its assignment.
	click(app, "#add-control", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object", panel).size() == 4; }));
	REQUIRE(elements(app, ".control-row", panel).size() == 4);
	apply();
	REQUIRE(app.waitUntil([&] { return controls().size() == 4; }));
	const Json added = extra();
	REQUIRE(added.is_object());
	const std::string addedName = added.at("name").get<std::string>();
	CHECK(added.at("kind") == "knob");
	CHECK(added.at("controller") == 1); // the lowest the panel's controls don't use
	CHECK(added.at("x").get<int>() >= 8);
	CHECK(added.at("y").get<int>() >= 8);
	CHECK(added.at("width") == 56);
	CHECK(added.at("height") == 88);

	// Dragging an object moves it by where the mouse goes.
	{
		const Json before = extra();
		const Json object = objectBox(4);
		const int targetX = stageBox().at("x").get<int>() + 200;
		const int targetY = stageBox().at("y").get<int>() + 120;
		const int dx = targetX - (object.at("x").get<int>() + (object.at("width").get<int>() / 2));
		const int dy = targetY - (object.at("y").get<int>() + (object.at("height").get<int>() / 2));
		app.ui().drag(panel, {objectOf(addedName), 0, std::nullopt}, {"", 0, ui::Point{targetX, targetY}}, {});
		apply();
		REQUIRE(app.waitUntil([&] { return extra().at("x") == before.at("x").get<int>() + dx; }));
		CHECK(extra().at("y") == before.at("y").get<int>() + dy);
	}

	// The arrow keys move the selected object one dp, ten with Shift; a click selects it and focuses the edit area.
	click(app, objectOf(addedName), 1, panel);
	{
		const int x = extra().at("x").get<int>();
		app.ui().key(panel, "Right");
		apply();
		REQUIRE(app.waitUntil([&] { return extra().at("x") == x + 1; }));
		app.ui().key(panel, "Shift+Right");
		apply();
		REQUIRE(app.waitUntil([&] { return extra().at("x") == x + 11; }));
	}

	// With Use Raster on, the moves snap to the raster.
	click(app, "#use-raster", 1, panel);
	type("#raster-value", "20");
	click(app, objectOf(addedName), 1, panel); // typing in the raster's field left the focus there
	{
		const int x = extra().at("x").get<int>();
		app.ui().key(panel, "Right");
		apply();
		const int snapped = static_cast<int>(std::floor(((x + 1) / 20.0) + 0.5) * 20);
		CHECK(app.waitUntil([&] { return extra().at("x") == snapped; }));
	}
	click(app, "#use-raster", 1, panel);

	// A handle resizes the object, by where the mouse goes from the handle's centre.
	{
		const Json handle = box(objectOf(addedName) + " .panel-handle.se");
		const int targetX = handle.at("x").get<int>() + (handle.at("width").get<int>() / 2) + 16;
		const int targetY = handle.at("y").get<int>() + (handle.at("height").get<int>() / 2) + 16;
		app.ui().drag(panel, {objectOf(addedName) + " .panel-handle.se", 0, std::nullopt},
			{"", 0, ui::Point{targetX, targetY}}, {});
		apply();
		REQUIRE(app.waitUntil([&] { return extra().at("width") == 72; }));
		CHECK(extra().at("height") == 104);
	}

	// Move Notes aside, so that the three controls have distinct places, then select them all: Shift-click adds to
	// the selection, and the context menu's Space Evenly Horizontally gives them identical gaps, the first and the
	// last staying where they are.
	click(app, objectOf("Notes"), 1, panel);
	{
		const Json object = objectBox(3);
		const int targetX = stageBox().at("x").get<int>() + 120;
		const int targetY = stageBox().at("y").get<int>() + 150;
		app.ui().drag(panel, {objectOf("Notes"), 0, std::nullopt}, {"", 0, ui::Point{targetX, targetY}}, {});
		apply();
		REQUIRE(app.waitUntil([&] { return control("Notes").at("x") == 72; }));
	}
	click(app, objectOf("Cutoff"), 1, panel);
	app.ui().click(panel, {objectOf("Notes"), 0, std::nullopt}, ui::MouseButton::Left, 1, {"shift"});
	app.ui().click(panel, {objectOf(addedName), 0, std::nullopt}, ui::MouseButton::Left, 1, {"shift"});
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object.selected", panel).size() == 3; }));
	app.ui().click(panel, {objectOf(addedName), 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	click(app, "#menu-space-h", 1, panel);
	apply();
	// The gaps become identical, 14 dp: Cutoff 8..56, Notes 70..166, Control 4 180..252, the last staying put.
	REQUIRE(app.waitUntil([&] { return control("Notes").at("x") == 70; }));
	CHECK(control("Cutoff").at("x") == 8);
	CHECK(extra().at("x") == 180);
	// Align Left puts them all at the leftmost of them.
	app.ui().click(panel, {objectOf(addedName), 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	click(app, "#menu-align-left", 1, panel);
	apply();
	REQUIRE(app.waitUntil([&] { return control("Cutoff").at("x") == 8 && control("Notes").at("x") == 8; }));
	CHECK(extra().at("x") == 8);

	// A drag over an empty part of the edit area drags a selection rectangle around the objects it covers: here
	// Notes and the added control, not the background or Cutoff. Shift-click adds one to the selection, and
	// takes it out again when it is in it.
	app.ui().drag(panel, {"", 0, ui::Point{stageBox().at("x").get<int>() + 5, stageBox().at("y").get<int>() + 150}},
		{"", 0, ui::Point{stageBox().at("x").get<int>() + 340, stageBox().at("y").get<int>() + 190}}, {});
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object.selected", panel).size() == 2; }));
	// A selection rectangle with Shift doesn't add an object that is selected already.
	app.ui().drag(panel, {"", 0, ui::Point{stageBox().at("x").get<int>() + 5, stageBox().at("y").get<int>() + 150}},
		{"", 0, ui::Point{stageBox().at("x").get<int>() + 340, stageBox().at("y").get<int>() + 190}}, {"shift"});
	CHECK(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object.selected", panel).size() == 2; }));
	app.ui().click(panel, {objectOf("Cutoff"), 0, std::nullopt}, ui::MouseButton::Left, 1, {"shift"});
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object.selected", panel).size() == 3; }));
	app.ui().click(panel, {objectOf("Cutoff"), 0, std::nullopt}, ui::MouseButton::Left, 1, {"shift"});
	CHECK(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object.selected", panel).size() == 2; }));

	// A click on an empty part of the edit area selects nothing: the objects lose their class and their handles
	// without the edit area's elements being made again, and Delete takes nothing out.
	{
		REQUIRE(!elements(app, "#panel-stage .panel-handle", panel).empty());
		app.ui().click(panel,
			{"", 0, ui::Point{stageBox().at("x").get<int>() + 340, stageBox().at("y").get<int>() + 190}},
			ui::MouseButton::Left, 1, {});
		REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object.selected", panel).empty(); }));
		CHECK(elements(app, "#panel-stage .panel-handle", panel).empty());
		const size_t rows = controls().size();
		app.ui().key(panel, "Delete");
		apply();
		CHECK(controls().size() == rows);
	}

	// To Front and To Background reorder the objects, the panel's z-order.
	click(app, objectOf("Back"), 1, panel);
	click(app, "#to-front", 1, panel);
	apply();
	REQUIRE(app.waitUntil([&] { return controls().back().at("name") == "Back"; }));
	click(app, objectOf("Back"), 1, panel);
	click(app, "#to-background", 1, panel);
	apply();
	REQUIRE(app.waitUntil([&] { return controls().front().at("name") == "Back"; }));

	// Cut takes the selected object out, paste brings it back with a name of its own, beside where it was.
	click(app, objectOf(addedName), 1, panel);
	const Json cut = extra();
	app.ui().key(panel, "Mod+X");
	apply();
	REQUIRE(app.waitUntil([&] { return controls().size() == 3 && extra().is_null(); }));
	app.ui().key(panel, "Mod+V");
	apply();
	REQUIRE(app.waitUntil([&] { return controls().size() == 4; }));
	const Json pasted = extra();
	REQUIRE(pasted.is_object());
	CHECK(pasted.at("name") == addedName); // the name is free again after the cut
	CHECK(pasted.at("x") == cut.at("x").get<int>() + 8);
	CHECK(pasted.at("controller") == 1);

	// Delete takes the selected object out for good. The pasted control overlaps Notes, so the click lands on
	// the part of Notes it doesn't cover.
	{
		const Json notes = box(objectOf("Notes"));
		app.ui().click(panel,
			{"", 0,
				ui::Point{notes.at("x").get<int>() + notes.at("width").get<int>() - 8,
					notes.at("y").get<int>() + (notes.at("height").get<int>() / 2)}},
			ui::MouseButton::Left, 1, {});
	}
	app.ui().key(panel, "Delete");
	apply();
	REQUIRE(app.waitUntil([&] { return controls().size() == 3 && control("Notes").is_null(); }));

	// Clicking an object while the size field has the focus must not lose the click: the field's blur takes
	// the new size over without replacing the edit area's elements, so the object under the mouse still gets
	// the press, is selected, and takes the keys.
	click(app, objectOf("Cutoff"), 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object.selected", panel).size() == 1; }));
	type("#panel-width", "500");                                           // a new width, the focus still in the field
	click(app, objectOf(addedName), 1, panel);                             // an object other than the selected one
	REQUIRE(app.waitUntil([&] { return stageBox().at("width") == 500; })); // the blur took the width over
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object.selected", panel).size() == 1; }));
	CHECK(elements(app, objectOf(addedName) + ".selected", panel).size() == 1);
	{
		const int x = extra().at("x").get<int>();
		app.ui().key(panel, "Right"); // the clicked object takes the keys and moves
		apply();
		REQUIRE(app.waitUntil([&] { return extra().at("x") == x + 1; }));
	}
	// The width goes back to the panel's own, for the rest of the test.
	type("#panel-width", "352");
	click(app, "#panel-height", 1, panel); // the width field's blur takes the size over again
	REQUIRE(app.waitUntil([&] { return stageBox().at("width") == 352; }));

	// A background object added from the kind chooser covers the panel, and its row's color goes with it.
	choose(app, "#new-control-kind", 5, panel); // background
	click(app, "#add-control", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object", panel).size() == 4; }));
	{
		const size_t rows = elements(app, ".control-row", panel).size();
		type(R"sel(input[control=")sel" + std::to_string(rows) + R"sel("][field="color"])sel", "#ff0000");
		apply();
		const auto addedBackground = [&]
		{
			for (const Json& each : controls())
				if (each.at("kind") == "background" && each.at("name") != "Back")
					return each;
			return Json();
		};
		REQUIRE(app.waitUntil([&] { return addedBackground().at("color") == "#ff0000"; }));
		CHECK(addedBackground().at("width") == 352);
		CHECK(!addedBackground().contains("controller"));
	}

	// The panel's size is taken over with Enter or when the field loses the focus, not with every character:
	// typing the width one character at a time leaves the edit area and its objects where they were.
	click(app, "#panel-width", 1, panel);
	app.ui().key(panel, "Mod+A");
	app.ui().text(panel, "4");
	CHECK(attribute(app, "#panel-width", "value", panel) == "4");
	CHECK(stageBox().at("width") == 352);
	app.ui().text(panel, "00");
	CHECK(stageBox().at("width") == 352);
	CHECK(objectBox(2).at("x").get<int>() - stageBox().at("x").get<int>() == 8); // Cutoff still at its place
	// The field loses the focus when the edit area is clicked: the size is taken over.
	app.ui().click(panel, {"", 0, ui::Point{stageBox().at("x").get<int>() + 300, stageBox().at("y").get<int>() + 190}},
		ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return stageBox().at("width") == 400; }));
	apply();
	REQUIRE(app.waitUntil([&] { return devices(app).at("Rack").at("panels")[0].at("width") == 400; }));
	CHECK(control("Cutoff").at("x") == 8); // taking the size over kept the places

	// What isn't a whole number is refused and changes nothing.
	type("#panel-width", "40.5");
	apply();
	CHECK(app.waitUntil([&] { return !message().empty(); }));
	CHECK(devices(app).at("Rack").at("panels")[0].at("width") == 400);

	// The device panel's window follows: the objects at their places, the backgrounds behind them.
	REQUIRE(app.waitUntil(
		[&] { return elements(app, "#device-controls .device-control.placed", panel).size() == controls().size(); }));
	CHECK(elements(app, "#device-controls .device-background", panel).size() == 2);

	// A left or top handle dragged past the opposite edge stops the edge that moves at the minimum size,
	// instead of pushing the object away.
	type("#panel-width", "400");                         // the field still has the refused 40.5 in it
	click(app, ".panel-object[object=\"4\"]", 1, panel); // the background added last, which is in front
	app.ui().key(panel, "Delete");
	apply();
	REQUIRE(app.waitUntil([&] { return controls().size() == 3; }));
	{
		const Json before = extra();
		click(app, objectOf(addedName), 1, panel); // its handles show on a selected object
		const Json handle = box(objectOf(addedName) + " .panel-handle.nw");
		const int targetX = handle.at("x").get<int>() + (handle.at("width").get<int>() / 2) + 200;
		const int targetY = handle.at("y").get<int>() + (handle.at("height").get<int>() / 2) + 150;
		app.ui().drag(panel, {objectOf(addedName) + " .panel-handle.nw", 0, std::nullopt},
			{"", 0, ui::Point{targetX, targetY}}, {});
		apply();
		REQUIRE(app.waitUntil([&] { return extra().at("width") == 8 && extra().at("height") == 8; }));
		CHECK(extra().at("x") == before.at("x").get<int>() + before.at("width").get<int>() - 8);
		CHECK(extra().at("y") == before.at("y").get<int>() + before.at("height").get<int>() - 8);
	}

	// Changing a control's kind in its row changes the row and the edit area at once: a background gets a
	// color field instead of a controller, and its object the kind.
	const std::string kindSelect = R"(select[control="2"][field="kind"])";
	click(app, kindSelect, 1, panel); // opens the list
	for (int i = 0; i < 5; ++i)
		app.ui().key(panel, "Down"); // to background; the row's fields are drawn again after each step
	REQUIRE(app.waitUntil([&] { return elements(app, "input[control=\"2\"][field=\"color\"]", panel).size() == 1; }));
	CHECK(elements(app, "input[control=\"2\"][field=\"controller\"]", panel).empty());
	CHECK(elements(app, ".panel-object[object=\"2\"].kind-background", panel).size() == 1);
}

TEST_CASE(
	"the Edit Panel window drags a selected group and counts the mouse's pixels as dp at the display's scale", "[ui]")
{
	// Building device panels, the separate document MIDI Devices pp. 11-12: a drag moves all the selected
	// objects together, and the mouse's distances are pixels, so at a display scale of 150 % a drag of 30
	// pixels moves an object 20 dp.
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json filter = {{"name", "Filter"}, {"width", 352}, {"height", 200},
		{"controls",
			{{{"name", "A"}, {"controller", 1}, {"x", 8}, {"y", 8}, {"width", 48}, {"height", 48}},
				{{"name", "B"}, {"controller", 2}, {"x", 120}, {"y", 8}, {"width", 48}, {"height", 48}},
				{{"name", "C"}, {"controller", 3}, {"x", 8}, {"y", 120}, {"width", 48}, {"height", 48}}}}};
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", {filter}}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 1; }));
	click(app, "#open-device");
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().devicePanelWindow()) != nullptr; }));
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	app.shell().setBounds(panel, {0, 0, 1000, 800}); // room for the edit area at a scale of 150 % too
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object", panel).size() == 3; }));

	const auto controls = [&] { return devices(app).at("Rack").at("panels")[0].at("controls"); };
	const auto control = [&](const std::string& name)
	{
		for (const Json& each : controls())
			if (each.at("name") == name)
				return each;
		return Json();
	};
	const auto objectOf = [&](const std::string& name)
	{
		const Json list = controls();
		for (size_t i = 0; i < list.size(); ++i)
			if (list[i].at("name") == name)
				return ".panel-object[object=\"" + std::to_string(i + 1) + "\"]";
		return std::string();
	};
	const auto box = [&](const std::string& selector) { return elements(app, selector, panel)[0].at("box"); };
	const auto apply = [&]
	{
		click(app, "#panel-editor-apply", 1, panel);
		app.shell().step(std::chrono::milliseconds(0));
	};

	// A drag of one of two selected objects moves both by where the mouse goes; the one left out stays.
	click(app, objectOf("A"), 1, panel);
	app.ui().click(panel, {objectOf("B"), 0, std::nullopt}, ui::MouseButton::Left, 1, {"shift"});
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object.selected", panel).size() == 2; }));
	{
		const Json a = box(objectOf("A"));
		const int centerX = a.at("x").get<int>() + (a.at("width").get<int>() / 2);
		const int centerY = a.at("y").get<int>() + (a.at("height").get<int>() / 2);
		app.ui().drag(panel, {objectOf("A"), 0, std::nullopt}, {"", 0, ui::Point{centerX + 30, centerY + 20}}, {});
		apply();
		REQUIRE(app.waitUntil([&] { return control("A").at("x") == 38 && control("A").at("y") == 28; }));
		CHECK(control("B").at("x") == 150);
		CHECK(control("B").at("y") == 28);
		CHECK(control("C").at("x") == 8);
		CHECK(control("C").at("y") == 120);
	}

	// At a display scale of 150 %, the mouse's pixels count as dp: a drag of 30 by 15 pixels moves the objects
	// 20 by 10 dp.
	app.setDpRatio(1.5F);
	REQUIRE(app.waitUntil([&] { return box("#panel-stage").at("width") == 528; })); // 352 dp at 150 %
	{
		const Json a = box(objectOf("A"));
		const int centerX = a.at("x").get<int>() + (a.at("width").get<int>() / 2);
		const int centerY = a.at("y").get<int>() + (a.at("height").get<int>() / 2);
		app.ui().drag(panel, {objectOf("A"), 0, std::nullopt}, {"", 0, ui::Point{centerX + 30, centerY + 15}}, {});
		apply();
		REQUIRE(app.waitUntil([&] { return control("A").at("x") == 58; })); // 38 + 30 / 1.5
		CHECK(control("A").at("y") == 38);                                  // 28 + 15 / 1.5
		CHECK(control("B").at("x") == 170);
		CHECK(control("B").at("y") == 38);
	}
}

TEST_CASE("the inspector's and the mixer's Device Panel sections show a panel of the track's MIDI device", "[ui]")
{
	// Reference manual pp. 1115-1117: a panel chosen in either shows in both, with the values the device's window has.
	test::UiApp app{{1200, 680}};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json filter = {{"name", "Filter"},
		{"controls",
			{{{"name", "Cutoff"}, {"controller", 74}, {"default", 64}},
				{{"name", "Hold"}, {"kind", "switch"}, {"controller", 64}}, {{"name", "Notes"}, {"kind", "label"}}}}};
	const Json mod = {{"name", "Mod"}, {"controls", {{{"name", "Depth"}, {"controller", 1}}}}};
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", {filter, mod}}});
	const Json added = app.call("track.add", {{"type", "midi"}});
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	app.appUi().trackList()->select({added.at("track").at("id").get<uint64_t>()});
	const std::string section = ".inspector [section=devicePanel]";
	const auto unavailable = [&]
	{
		const Json classes = elements(app, section)[0].value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "unavailable") != classes.end();
	};
	REQUIRE(app.waitUntil([&] { return !elements(app, section).empty() && unavailable(); })); // no device
	app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"device", "Rack"}});
	REQUIRE(app.waitUntil([&] { return !unavailable(); }));
	CHECK(selected(app, section + " select") == "No Panel");
	CHECK(elements(app, section + " .device-control").empty());

	// The panel chosen is the user's for the device, and its controls send and show the values.
	choose(app, section + " select", 1);
	REQUIRE(app.waitUntil([&] { return elements(app, section + " .device-control").size() == 3; }));
	CHECK(app.call("settings.get", {{"key", "ui.devicePanels"}}).at("value") == Json{{"Rack", "Filter"}});
	CHECK(attribute(app, section + " knob", "value") == "64");
	const auto value = [&](const char* control)
	{
		return app.call("midiDevice.panelValues", {{"device", "Rack"}})
			.at("panels")
			.at("Filter")
			.at(control)
			.get<int>();
	};
	click(app, section + " knob");
	app.ui().key(std::nullopt, "Up");
	REQUIRE(app.waitUntil([&] { return value("Cutoff") == 65; }));
	click(app, section + " input");
	REQUIRE(app.waitUntil([&] { return value("Hold") == 127; }));
	CHECK(app.waitUntil([&] { return elements(app, section + " .device-value")[1].at("text") == "127"; }));

	// The mixer's section, which Set up Window Layout shows, has the same panel and follows it.
	app.appUi().toggleMixer(1);
	const ui::WindowId mixer = app.appUi().mixerWindow(1);
	const std::string strip = ".mixer-channel[type=midi] [section=devicePanel]";
	REQUIRE(app.waitUntil([&] { return elements(app, strip + " .device-control", mixer).size() == 3; }));
	// The values come after the controls, which show their defaults until then.
	CHECK(app.waitUntil([&] { return attribute(app, strip + " knob", "value", mixer) == "65"; }));
	app.call("midiDevice.sendControl", {{"device", "Rack"}, {"panel", "Filter"}, {"control", "Cutoff"}, {"value", 9}});
	CHECK(app.waitUntil([&] { return attribute(app, strip + " knob", "value", mixer) == "9"; }));
	CHECK(app.waitUntil([&] { return attribute(app, section + " knob", "value") == "9"; }));
	app.call("settings.set", {{"key", "ui.devicePanels"}, {"value", {{"Rack", "Mod"}}}});
	CHECK(app.waitUntil([&] { return elements(app, strip + " .device-control", mixer).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return elements(app, section + " .device-control").size() == 1; }));

	// Open Device Panels opens the device's window on the panel the section shows; a panel that goes leaves none
	// chosen.
	click(app, section + " button[device-panel=open]");
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().devicePanelWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().devicePanelWindow();
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control", window).size() == 1; }));
	CHECK(elements(app, ".device-control-name", window)[0].at("text") == "Depth");
	CHECK(attribute(app, "#device-controls knob", "value", window) == "0");
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", {filter}}});
	CHECK(app.waitUntil([&] { return selected(app, section + " select") == "No Panel"; }));
	CHECK(elements(app, section + " .device-control").empty());
}

TEST_CASE("a panel wider than the inspector's Device Panel section scrolls the section's controls", "[ui]")
{
	// The area a panel's objects are placed on keeps the panel's width instead of shrinking to the section's
	// (resources/styles/base.rcss, .device-panel-area), so the section's .device-controls has something to
	// scroll and the objects at the right can be reached.
	test::UiApp app{{1000, 700}};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json wide = {{"name", "Wide"}, {"width", 800}, {"height", 120},
		{"controls",
			{{{"name", "Left"}, {"controller", 74}, {"x", 8}, {"y", 8}, {"width", 48}, {"height", 64}},
				{{"name", "Right"}, {"controller", 75}, {"x", 744}, {"y", 8}, {"width", 48}, {"height", 64}}}}};
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", {wide}}});
	const Json added = app.call("track.add", {{"type", "midi"}});
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	app.appUi().trackList()->select({added.at("track").at("id").get<uint64_t>()});
	const std::string section = ".inspector [section=devicePanel]";
	REQUIRE(app.waitUntil([&] { return !elements(app, section).empty(); }));
	app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"device", "Rack"}});
	REQUIRE(app.waitUntil([&] { return elements(app, section + " select").size() == 1; }));
	choose(app, section + " select", 1);
	REQUIRE(app.waitUntil([&] { return elements(app, section + " .device-control.placed").size() == 2; }));

	// The area is as wide as the panel, wider than the section, and the controls scroll to reach the right object.
	const Json area = elements(app, section + " .device-panel-area")[0].at("box");
	CHECK(area.at("width") == 800);
	Rml::Context& context = app.main().context();
	Rml::Element* controls = nullptr;
	for (int i = 0; i < context.GetNumDocuments() && controls == nullptr; ++i)
		controls = context.GetDocument(i)->QuerySelector(section + " .device-controls");
	REQUIRE(controls != nullptr);
	REQUIRE(controls->GetClientWidth() < 800); // the section is narrower than the panel
	CHECK(controls->GetScrollWidth() > controls->GetClientWidth());
	CHECK(controls->GetScrollWidth() >= static_cast<float>(area.at("width").get<int>()));
}

TEST_CASE("a panel without a width and height shows its placed control in the section and the panel window", "[ui]")
{
	// A panel may leave out its size, which is then 352 by 352 (docs/features/midi-devices.md): neither view gives
	// the area its objects are placed on a size then, and its objects are absolute, so the area is 0 dp high. Only an
	// area that has the panel's size clips the objects at it (resources/styles/base.rcss, .device-panel-area.sized),
	// so the placed control shows and takes a click and its key here and in the panel window, and sends.
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Synth");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	test::UiApp app{{1000, 760}, std::move(backends)};
	std::mutex mutex;
	std::vector<std::vector<int>> received;
	const std::unique_ptr<midi::Input> input = dummy.openInput("Synth",
		[&](const audio::MidiMessage& message, HostTime /*time*/)
		{
			const std::scoped_lock lock(mutex);
			received.push_back({message.bytes[0], message.bytes[1], message.bytes[2]});
		});
	const auto sent = [&]
	{
		const std::scoped_lock lock(mutex);
		return received;
	};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json plain = {{"name", "Plain"}, {"channel", 2},
		{"controls", {{{"name", "Cutoff"}, {"controller", 74}, {"x", 8}, {"y", 12}}}}};
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()}, {"output", "dummy/out/Synth"}, {"panels", {plain}}});
	const Json added = app.call("track.add", {{"type", "midi"}});
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	app.appUi().trackList()->select({added.at("track").at("id").get<uint64_t>()});
	const std::string section = ".inspector [section=devicePanel]";
	REQUIRE(app.waitUntil([&] { return elements(app, section + " select").size() == 1; }));
	app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"device", "Rack"}});
	REQUIRE(app.waitUntil([&] { return selected(app, section + " select") == "No Panel"; }));
	const auto sized = [&](const Json& element)
	{
		const Json classes = element.value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "sized") != classes.end();
	};

	// The section's area has no size of its own, and the control stands at its place on it, showing its value. The
	// panel is the user's for the device, as the section's list sets it.
	app.call("settings.set", {{"key", "ui.devicePanels"}, {"value", {{"Rack", "Plain"}}}});
	REQUIRE(app.waitUntil([&] { return elements(app, section + " .device-control.placed").size() == 1; }));
	const Json area = elements(app, section + " .device-panel-area")[0];
	CHECK(!sized(area));
	const Json placed = elements(app, section + " .device-control.placed")[0];
	CHECK(placed.at("box").at("x").get<int>() - area.at("box").at("x").get<int>() == 8);
	CHECK(placed.at("box").at("y").get<int>() - area.at("box").at("y").get<int>() == 12);
	CHECK(placed.at("box").at("height").get<int>() > 0);
	REQUIRE(app.waitUntil([&] { return elements(app, section + " .device-value")[0].at("text") == "0"; }));

	// It takes the click and the key that follows, and sends on the panel's channel.
	click(app, section + " .device-control.placed knob");
	app.ui().key(std::nullopt, "Up");
	REQUIRE(app.waitUntil([&] { return sent().size() == 1; }));
	CHECK(sent()[0] == std::vector<int>{0xB1, 74, 1});
	CHECK(app.waitUntil([&] { return elements(app, section + " .device-value")[0].at("text") == "1"; }));

	// The panel window shows the same panel without a size: its area has no size either, and the control sends there.
	click(app, section + " button[device-panel=open]");
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().devicePanelWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().devicePanelWindow();
	REQUIRE(
		app.waitUntil([&] { return elements(app, "#device-controls .device-control.placed", window).size() == 1; }));
	CHECK(!sized(elements(app, ".device-panel-area", window)[0]));
	REQUIRE(app.waitUntil([&] { return attribute(app, "#device-controls knob", "value", window) == "1"; }));
	click(app, "#device-controls .device-control.placed knob", 1, window);
	app.ui().key(window, "Up");
	REQUIRE(app.waitUntil([&] { return sent().size() == 2; }));
	CHECK(sent()[1] == std::vector<int>{0xB1, 74, 2});
	CHECK(app.waitUntil([&] { return elements(app, ".device-value", window)[0].at("text") == "2"; }));
}

TEST_CASE(
	"the Device Structure window builds a device's nodes and SysEx parameters, which a panel's control takes", "[ui]")
{
	// The separate document MIDI Devices, pp. 7-11 and 28-32: subnodes made at once share their parameters and have a
	// variable each, a SysEx message's values get formulas, and a control is assigned to a parameter.
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 1; }));
	click(app, "#open-device");
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().devicePanelWindow()) != nullptr; }));
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	REQUIRE(app.waitUntil([&] { return elements(app, "#edit-device", panel).size() == 1; }));
	click(app, "#edit-device", 1, panel);
	const auto items = [&] { return elements(app, "#device-tree listitem", panel).size(); };
	REQUIRE(app.waitUntil([&] { return items() == 1; })); // the device itself

	const auto type = [&](const std::string& selector, const std::string& text)
	{
		click(app, selector, 1, panel);
		app.ui().key(panel, "Mod+A");
		app.ui().text(panel, text);
	};
	const auto press = [&](const std::string& selector) { click(app, selector, 1, panel); };
	const auto text = [&](const std::string& selector)
	{ return elements(app, selector, panel)[0].value("text", std::string()); };
	const auto message = [&] { return text("#device-structure-message"); };
	const auto item = [](int row) { return "#device-tree listitem[value=\"" + std::to_string(row) + "\"]"; };
	const auto rack = [&] { return devices(app).at("Rack"); };
	const auto apply = [&] { press("#device-structure-apply"); };

	// The device's own variable, and a node that Create Multiple makes two of, each with its value of Part.
	press("#add-variable");
	type(".variable [field=name]", "DevID");
	type(".variable [field=value]", "3");
	press("#add-node");
	REQUIRE(app.waitUntil([&] { return items() == 2; }));
	type("#node-name", "Scale");
	type("#multiple-variable", "Part");
	type("#multiple-from", "1");
	type("#multiple-to", "2");
	press("#add-multiple");
	REQUIRE(app.waitUntil([&] { return items() == 3; }));
	CHECK(attribute(app, "#node-name", "value", panel) == "Scale 1");

	// A parameter of the first is in both. Its message's address comes from Part, its data is x.
	press("#add-parameter");
	REQUIRE(app.waitUntil([&] { return items() == 5; }));
	type("#parameter-name", "Tune");
	press("#create-sysex");
	type("#message-name", "Set");
	type("#message-bytes", "f0 41 10 0 0 F7");
	type(".message-value [field=byte]", "4");
	press("#add-value");
	REQUIRE(app.waitUntil([&] { return elements(app, ".message-value", panel).size() == 2; }));
	// The fields line up with their column headers.
	const auto left = [&](const std::string& selector, size_t i)
	{ return elements(app, selector, panel).at(i).at("box").at("x").get<int>(); };
	for (size_t column = 0; column < 5; ++column)
		CHECK(left(".message-head span", column) == left(".message-value[row=\"2\"] input.text", column));
	type(".message-value[row=\"2\"] [field=name]", "Address");
	type(".message-value[row=\"2\"] [field=byte]", "3");
	type(".formula[row=\"2\"] [field=formula]", "Part+");
	apply();
	REQUIRE(app.waitUntil([&] { return message().find("can't be read") != std::string::npos; }));
	CHECK(!rack().contains("nodes"));
	type(".formula[row=\"2\"] [field=formula]", "Part+15");
	apply();
	REQUIRE(app.waitUntil([&] { return rack().contains("nodes"); }));
	CHECK(message().empty());
	const Json parameter = {{"name", "Tune"}, {"min", 0}, {"max", 127}, {"default", 0}, {"sysex", "Set"},
		{"values", {{"Data", "x"}, {"Address", "Part+15"}}}};
	CHECK(rack().at("nodes") ==
		Json{{{"path", ""}, {"variables", {{"DevID", 3}}}},
			{{"path", "Scale 1"}, {"variables", {{"Part", 1}}}, {"parameters", {parameter}}},
			{{"path", "Scale 2"}, {"variables", {{"Part", 2}}}, {"sameAs", "Scale 1"}}});
	CHECK(rack().at("sysexMessages")[0].at("bytes") == Json({0xF0, 0x41, 0x10, 0, 0, 0xF7}));
	// The message that the parameter sends, also as the second node's.
	CHECK(text("#parameter-message") == "F0 41 10 10 00 F7");
	press(item(5));
	CHECK(app.waitUntil([&] { return text("#parameter-message") == "F0 41 10 11 00 F7"; }));

	// A copy of the parameter for each value of index, which replaces the variable in the formulas.
	type(".formula[row=\"1\"] [field=formula]", "x*index");
	type("#multiple-variable", "index");
	type("#multiple-from", "0");
	type("#multiple-to", "1");
	press("#add-multiple");
	REQUIRE(app.waitUntil([&] { return items() == 7; }));
	apply();
	REQUIRE(app.waitUntil([&] { return rack().at("nodes")[1].at("parameters").size() == 2; }));
	CHECK(rack().at("nodes")[1].at("parameters")[0].at("name") == "Tune 0");
	CHECK(rack().at("nodes")[1].at("parameters")[1].at("values").at("Data") == "x*1");
	press("#device-structure-close");
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-device-structure", panel).empty(); }));

	// The Edit Panel window assigns a control to a parameter, in place of its controller and range.
	click(app, "#new-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#midi-panel-editor", panel).empty(); }));
	click(app, "#add-control", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row", panel).size() == 1; }));
	choose(app, "select.control-parameter", 4, panel); // Scale 2's Tune 1
	REQUIRE(app.waitUntil([&] { return elements(app, "select.control-parameter.assigned", panel).size() == 1; }));
	click(app, "#panel-editor-apply", 1, panel);
	const auto control = [&]
	{
		const Json controls = rack().at("panels")[0].at("controls");
		return controls.empty() ? Json() : controls[0];
	};
	REQUIRE(app.waitUntil([&] { return control().is_object(); }));
	CHECK(control().at("node") == "Scale 2");
	CHECK(control().at("parameter") == "Tune 1");
	CHECK(!control().contains("controller"));
	click(app, "#panel-editor-close", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-panel-editor", panel).empty(); }));

	// Its knob moves the parameter, whose snapshots the window stores, recalls and removes.
	const auto value = [&]
	{ return app.call("midiDevice.parameterValues", {{"device", "Rack"}}).at("nodes").at("Scale 2").at("Tune 1"); };
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls knob", panel).size() == 1; }));
	click(app, "#device-controls knob", 1, panel);
	app.ui().key(panel, "Up");
	REQUIRE(app.waitUntil([&] { return value() == 1; }));
	type("#snapshot-name", "One");
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return rack().contains("snapshots"); }));
	CHECK(rack().at("snapshots")[0].at("name") == "One");
	app.call(
		"midiDevice.setParameter", {{"device", "Rack"}, {"node", "Scale 2"}, {"parameter", "Tune 1"}, {"value", 90}});
	REQUIRE(app.waitUntil([&] { return text("#device-controls .device-value") == "90"; }));
	click(app, "#device-controls knob", 1, panel);
	app.ui().key(panel, "Up");
	REQUIRE(app.waitUntil([&] { return value() == 91; }));
	choose(app, "#device-snapshots", 1, panel);
	REQUIRE(app.waitUntil([&] { return value() == 1; }));
	CHECK(app.waitUntil([&] { return text("#device-controls .device-value") == "1"; }));

	// Renamed, the parameter keeps its control and its snapshot; one that a control has can't go.
	click(app, "#edit-device", 1, panel);
	REQUIRE(app.waitUntil([&] { return items() == 7; }));
	press(item(5)); // Scale 2
	type("#node-name", "Part 2");
	press(item(7)); // its Tune 1
	type("#parameter-name", "Detune");
	apply();
	REQUIRE(app.waitUntil([&] { return control().at("parameter") == "Detune"; }));
	CHECK(control().at("node") == "Part 2");
	CHECK(rack().at("snapshots")[0].at("parameters").at("Part 2").at("Detune") == 1);
	press("#remove-item");
	REQUIRE(app.waitUntil([&] { return items() == 5; }));
	apply();
	REQUIRE(app.waitUntil([&] { return message().find("is assigned to") != std::string::npos; }));
	CHECK(rack().at("nodes")[1].at("parameters").size() == 2);
	press("#device-structure-close");
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-device-structure", panel).empty(); }));
	click(app, "#remove-snapshot", 1, panel);
	CHECK(app.waitUntil([&] { return !rack().contains("snapshots"); }));
}

TEST_CASE("a device panel's list of snapshots shows the one whose values the device has", "[ui]")
{
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	// Double refuses more than 63, as its message has seven bits for twice the value.
	const auto snapshot = [](const std::string& name, const Json& values)
	{ return Json{{"name", name}, {"parameters", {{"", values}}}}; };
	const auto install = [&](const std::string& name, const Json& snapshots)
	{
		app.call("midiDevice.install", {{"name", name}});
		app.call("midiDevice.set",
			{{"name", name}, {"banks", Json::array()},
				{"sysexMessages",
					Json::array({{{"name", "M"}, {"bytes", {0xF0, 1, 0, 0xF7}},
						{"values", Json::array({{{"name", "Data"}, {"byte", 2}}})}}})},
				{"nodes",
					Json::array({{{"path", ""},
						{"parameters",
							{{{"name", "Level"}, {"controller", 7}},
								{{"name", "Double"}, {"sysex", "M"}, {"values", {{"Data", "x*2"}}}},
								{{"name", "Hidden"}, {"controller", 8}}}}}})},
				{"panels",
					Json::array({{{"name", "Main"},
						{"controls",
							{{{"name", "Level"}, {"node", ""}, {"parameter", "Level"}},
								{{"name", "Double"}, {"node", ""}, {"parameter", "Double"}}}}}})},
				{"snapshots", snapshots}});
	};
	install("Rack",
		{snapshot("One", {{"Level", 10}}), snapshot("Two", {{"Level", 20}}), snapshot("Broken", {{"Double", 64}})});
	install("Second", Json::array({snapshot("Two", {{"Level", 30}})}));
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	const auto options = [&] { return test::selectOptions(app, "#device-snapshots", panel); };
	const auto shows = [&](const std::string& name, size_t count)
	{
		return app.waitUntil(
			[&]
			{
				const Json list = options();
				return list.size() == count &&
					std::all_of(list.begin(), list.end(), [&](const Json& option)
						{ return option.at("selected").get<bool>() == (option.at("text") == name); });
			});
	};
	const auto canRemove = [&]
	{ return !elements(app, "#remove-snapshot", panel).at(0).at("attributes").contains("disabled"); };
	const auto value = [&](const std::string& device, const std::string& parameter)
	{ return app.call("midiDevice.parameterValues", {{"device", device}}).at("nodes").at("").at(parameter); };
	const auto set = [&](const std::string& parameter, int to)
	{ app.call("midiDevice.setParameter", {{"device", "Rack"}, {"parameter", parameter}, {"value", to}}); };
	const auto text = [&](const std::string& selector)
	{ return elements(app, selector, panel).at(0).value("text", std::string()); };
	REQUIRE(shows("No Snapshot", 4));
	CHECK(!canRemove());

	// Moves here and elsewhere leave it, and it can be recalled again. The list keeps its four options.
	choose(app, "#device-snapshots", 1, panel);
	REQUIRE(app.waitUntil([&] { return value("Rack", "Level") == 10; }));
	CHECK(shows("One", 4));
	CHECK(canRemove());
	click(app, "#device-controls knob[control=\"1\"]", 1, panel);
	app.ui().key(panel, "Up");
	app.ui().key(panel, "Up");
	REQUIRE(app.waitUntil([&] { return value("Rack", "Level") == 12; }));
	CHECK(shows("No Snapshot", 4));
	CHECK(!canRemove());
	choose(app, "#device-snapshots", 1, panel);
	REQUIRE(app.waitUntil([&] { return value("Rack", "Level") == 10; }));
	CHECK(shows("One", 4));
	set("Level", 50);
	CHECK(shows("No Snapshot", 4));
	choose(app, "#device-snapshots", 1, panel);
	REQUIRE(app.waitUntil([&] { return value("Rack", "Level") == 10; }));
	CHECK(shows("One", 4));

	// A move that the formula refuses shows the engine's value again.
	set("Double", 63);
	REQUIRE(app.waitUntil([&] { return text(".device-value[control=\"2\"]") == "63"; }));
	click(app, "#device-controls knob[control=\"2\"]", 1, panel);
	app.ui().key(panel, "Up");
	REQUIRE(app.waitUntil([&] { return text("#device-panel-message").find("outside") != std::string::npos; }));
	CHECK(text(".device-value[control=\"2\"]") == "63");
	CHECK(attribute(app, "#device-controls knob[control=\"2\"]", "value", panel) == "63");
	CHECK(value("Rack", "Double") == 63);

	// So does the list when recalling fails. One that was recalled goes, without anything in between.
	choose(app, "#device-snapshots", 3, panel);
	CHECK(value("Rack", "Level") == 20); // the arrow key came by Two
	REQUIRE(app.waitUntil([&] { return text("#device-panel-message").find("outside") != std::string::npos; }));
	CHECK(shows("No Snapshot", 4));
	CHECK(!canRemove());
	CHECK(value("Rack", "Double") == 63);
	choose(app, "#device-snapshots", 1, panel);
	CHECK(shows("One", 4));
	click(app, "#remove-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return devices(app).at("Rack").at("snapshots").size() == 2; }));
	CHECK(devices(app).at("Rack").at("snapshots")[0].at("name") == "Two");
	CHECK(shows("No Snapshot", 3));
	choose(app, "#device-snapshots", 1, panel);
	REQUIRE(app.waitUntil([&] { return value("Rack", "Level") == 20; }));
	CHECK(shows("Two", 3));

	// Listed again, as one was stored or the devices changed, the snapshot shown isn't recalled again: a parameter
	// without a control keeps its value.
	set("Hidden", 5);
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(shows("Snapshot 1", 4));
	set("Hidden", 6);
	app.call("midiDevice.storeSnapshot", {{"device", "Rack"}, {"name", "Elsewhere"}});
	REQUIRE(shows("Snapshot 1", 5));
	for (int i = 0; i < 10; ++i)
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(value("Rack", "Hidden") == 6);
	CHECK(shows("Snapshot 1", 5));

	// Another device's snapshot of the name isn't recalled yet.
	app.appUi().openDevicePanel("Second");
	CHECK(shows("No Snapshot", 2));
	CHECK(!canRemove());
	choose(app, "#device-snapshots", 1, panel);
	CHECK(app.waitUntil([&] { return value("Second", "Level") == 30; }));
	CHECK(shows("Two", 2));
}

TEST_CASE("a device panel stores a snapshot in a folder and lists it there", "[ui]")
{
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()},
			{"nodes", Json::array({{{"path", ""}, {"parameters", {{{"name", "Level"}, {"controller", 7}}}}}})},
			{"panels",
				Json::array({{{"name", "Main"},
					{"controls", Json::array({{{"name", "Level"}, {"node", ""}, {"parameter", "Level"}}})}}})},
			{"snapshots",
				Json::array({{{"name", "Kit"}, {"folder", "Live/Drums"}, {"parameters", {{"", {{"Level", 40}}}}}}})}});
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	const auto options = [&] { return test::selectOptions(app, "#device-snapshots", panel); };
	const auto selectedText = [&]
	{
		for (const Json& option : options())
			if (option.at("selected").get<bool>())
				return option.at("text").get<std::string>();
		return std::string();
	};
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json list = options();
			return list.size() == 2 && list[1].at("text") == "Live/Drums / Kit";
		}));
	const auto type = [&](const std::string& selector, const std::string& text)
	{
		click(app, selector, 1, panel);
		app.ui().key(panel, "Mod+A");
		app.ui().text(panel, text);
	};
	const auto snapshotValue = [&]
	{ return app.call("midiDevice.parameterValues", {{"device", "Rack"}}).at("nodes").at("").at("Level"); };

	// It recalls a snapshot chosen from its folder.
	choose(app, "#device-snapshots", 1, panel);
	REQUIRE(app.waitUntil([&] { return snapshotValue() == 40; }));
	CHECK(selectedText() == "Live/Drums / Kit");

	// A path typed for its name puts the snapshot in a folder, and the minus button removes it when chosen.
	type("#snapshot-name", "Stage/Lead");
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return devices(app).at("Rack").at("snapshots").size() == 2; }));
	CHECK(devices(app).at("Rack").at("snapshots")[1].at("name") == "Lead");
	CHECK(devices(app).at("Rack").at("snapshots")[1].at("folder") == "Stage");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json list = options();
			return list.size() == 3 && list[2].at("text") == "Stage / Lead";
		}));
	CHECK(selectedText() == "Stage / Lead");
	click(app, "#remove-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return devices(app).at("Rack").at("snapshots").size() == 1; }));
	CHECK(devices(app).at("Rack").at("snapshots")[0].at("name") == "Kit");

	// Empty parts between the slashes go, and a name left empty is numbered.
	type("#snapshot-name", "//Stage//");
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return devices(app).at("Rack").at("snapshots").size() == 2; }));
	CHECK(devices(app).at("Rack").at("snapshots")[1].at("folder") == "Stage");
	CHECK(devices(app).at("Rack").at("snapshots")[1].at("name") == "Snapshot 1");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json list = options();
			return list.size() == 3 && list[2].at("text") == "Stage / Snapshot 1";
		}));
	click(app, "#remove-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return devices(app).at("Rack").at("snapshots").size() == 1; }));
}

TEST_CASE("a device panel keeps snapshots of one name in different folders apart", "[ui]")
{
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()},
			{"nodes", Json::array({{{"path", ""}, {"parameters", {{{"name", "Level"}, {"controller", 7}}}}}})},
			{"panels",
				Json::array({{{"name", "Main"},
					{"controls", Json::array({{{"name", "Level"}, {"node", ""}, {"parameter", "Level"}}})}}})}});
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	const auto options = [&] { return test::selectOptions(app, "#device-snapshots", panel); };
	const auto texts = [&]
	{
		std::vector<std::string> list;
		for (const Json& option : options())
			list.push_back(option.at("text").get<std::string>());
		return list;
	};
	const auto selectedText = [&]
	{
		for (const Json& option : options())
			if (option.at("selected").get<bool>())
				return option.at("text").get<std::string>();
		return std::string();
	};
	const auto type = [&](const std::string& text)
	{
		click(app, "#snapshot-name", 1, panel);
		app.ui().key(panel, "Mod+A");
		app.ui().text(panel, text);
	};
	const auto snapshots = [&] { return devices(app).at("Rack").value("snapshots", Json::array()); };
	const auto find = [&](const std::string& folder, const std::string& name)
	{
		for (const Json& each : snapshots())
			if (each.at("name") == name && each.value("folder", "") == folder)
				return each;
		return Json();
	};
	const auto level = [&]
	{ return app.call("midiDevice.parameterValues", {{"device", "Rack"}}).at("nodes").at("").at("Level"); };
	const auto setLevel = [&](int value)
	{ app.call("midiDevice.setParameter", {{"device", "Rack"}, {"parameter", "Level"}, {"value", value}}); };
	const auto chooseSnapshot = [&](int down)
	{
		click(app, "#device-snapshots", 1, panel);
		for (int i = 0; i < 20; ++i)
			app.ui().key(panel, "Up");
		for (int i = 0; i < down; ++i)
			app.ui().key(panel, "Down");
		click(app, "#device-snapshots", 1, panel);
	};
	REQUIRE(app.waitUntil([&] { return options().size() == 1; }));

	// Two snapshots of one name in different folders, typed with spaces around the slash.
	setLevel(10);
	type("Verse / Drums");
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return snapshots().size() == 1; }));
	CHECK(snapshots()[0].at("name") == "Drums");
	CHECK(snapshots()[0].at("folder") == "Verse");
	CHECK(snapshots()[0].at("parameters").at("").at("Level") == 10);
	REQUIRE(app.waitUntil([&] { return options().size() == 2; }));
	using Options = std::vector<std::string>;
	CHECK(texts() == Options{"No Snapshot", "Verse / Drums"});
	CHECK(selectedText() == "Verse / Drums");

	setLevel(20);
	type("Chorus / Drums");
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return snapshots().size() == 2; }));
	CHECK(find("Chorus", "Drums").at("parameters").at("").at("Level") == 20);
	CHECK(find("Verse", "Drums").at("parameters").at("").at("Level") == 10);
	REQUIRE(app.waitUntil(
		[&]
		{
			return options().size() == 3 && selectedText() == "Chorus / Drums" &&
				texts() == Options{"No Snapshot", "Chorus / Drums", "Verse / Drums"};
		}));

	// Each recalls its own values, and the chosen one is the one of that folder.
	setLevel(0);
	chooseSnapshot(2); // Verse / Drums
	REQUIRE(app.waitUntil([&] { return level() == 10; }));
	CHECK(app.waitUntil([&] { return selectedText() == "Verse / Drums"; }));
	chooseSnapshot(1); // Chorus / Drums
	REQUIRE(app.waitUntil([&] { return level() == 20; }));
	CHECK(app.waitUntil([&] { return selectedText() == "Chorus / Drums"; }));

	// Storing Verse / Drums again replaces only that one, leaving Chorus / Drums as it is.
	chooseSnapshot(2); // Verse / Drums
	REQUIRE(app.waitUntil([&] { return level() == 10; }));
	setLevel(11);
	type("Verse / Drums");
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json verse = find("Verse", "Drums");
			return verse.is_object() && verse.at("parameters").at("").at("Level") == 11;
		}));
	CHECK(snapshots().size() == 2);
	CHECK(find("Chorus", "Drums").at("parameters").at("").at("Level") == 20);
	REQUIRE(app.waitUntil([&] { return selectedText() == "Verse / Drums"; }));

	// Removing one leaves the other.
	chooseSnapshot(1); // Chorus / Drums
	click(app, "#remove-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return snapshots().size() == 1; }));
	CHECK(find("Chorus", "Drums").is_null());
	CHECK(find("Verse", "Drums").at("parameters").at("").at("Level") == 11);
	REQUIRE(app.waitUntil([&] { return options().size() == 2 && texts() == Options{"No Snapshot", "Verse / Drums"}; }));

	// Unnamed snapshots are numbered within their folder: a name in another folder doesn't count.
	type("Snapshot 1");
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return snapshots().size() == 2; }));
	CHECK(find("", "Snapshot 1").is_object());
	type("Verse/");
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return snapshots().size() == 3; }));
	CHECK(find("Verse", "Snapshot 1").is_object());
	type("Verse/");
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return snapshots().size() == 4; }));
	CHECK(find("Verse", "Snapshot 2").is_object());
	REQUIRE(app.waitUntil(
		[&]
		{
			return options().size() == 5 &&
				texts() ==
				Options{"No Snapshot", "Snapshot 1", "Verse / Drums", "Verse / Snapshot 1", "Verse / Snapshot 2"};
		}));
}

namespace
{
	// The device "Rack" in the Device Structure window. Its tree: Rack, Vol, Pan, A, C, D, B, C, D, E, F, as B shares
	// A's parameters. Knobs have B's C and A's D, and the snapshot One has a value of each parameter.
	struct StructureWindow
	{
		StructureWindow()
		{
			app.setDpRatio(1.0F);
			app.call("midiDevice.install", {{"name", "Rack"}});
			const auto controller = [](const std::string& name, int number)
			{ return Json{{"name", name}, {"controller", number}}; };
			app.call("midiDevice.set",
				{{"name", "Rack"}, {"banks", Json::array()},
					{"sysexMessages",
						Json::array({{{"name", "M"}, {"bytes", {0xF0, 1, 0, 0, 0, 0xF7}},
							{"values",
								{{{"name", "Data"}, {"byte", 2}}, {{"name", "Address"}, {"byte", 3}},
									{{"name", "Extra"}, {"byte", 4}}}}}})},
					{"nodes",
						{{{"path", ""}, {"parameters", {controller("Vol", 7), controller("Pan", 10)}}},
							{{"path", "A"}, {"variables", {{"P", 1}, {"Q", 2}}},
								{"parameters",
									{{{"name", "C"}, {"sysex", "M"},
										 {"values", {{"Data", "x"}, {"Address", "1"}, {"Extra", "2"}}}},
										controller("D", 5)}}},
							{{"path", "B"}, {"sameAs", "A"}}, {{"path", "E"}}, {{"path", "F"}}}},
					{"panels",
						Json::array({{{"name", "Main"},
							{"controls",
								{{{"name", "K1"}, {"node", "B"}, {"parameter", "C"}},
									{{"name", "K2"}, {"node", "A"}, {"parameter", "D"}}}}}})},
					{"snapshots",
						Json::array({{{"name", "One"},
							{"parameters",
								{{"", {{"Vol", 7}, {"Pan", 8}}}, {"A", {{"C", 1}, {"D", 2}}},
									{"B", {{"C", 3}, {"D", 4}}}}}}})}});
			app.appUi().openDevicePanel("Rack");
			panel = app.appUi().devicePanelWindow();
			REQUIRE(app.waitUntil([&] { return elements(app, "#edit-device", panel).size() == 1; }));
			press("#edit-device");
			REQUIRE(shows(11));
		}

		void press(const std::string& selector) { click(app, selector, 1, panel); }
		void select(int row) { press("#device-tree listitem[value=\"" + std::to_string(row) + "\"]"); }
		void type(const std::string& selector, const std::string& text)
		{
			press(selector);
			app.ui().key(panel, "Mod+A");
			app.ui().text(panel, text);
		}
		// Whether the tree gets to so many rows.
		bool shows(size_t count)
		{
			return app.waitUntil([&] { return elements(app, "#device-tree listitem", panel).size() == count; });
		}
		std::string message()
		{
			return elements(app, "#device-structure-message", panel).at(0).value("text", std::string());
		}
		// The texts of a list's options, the selected one in brackets.
		std::vector<std::string> options(const std::string& selector)
		{
			std::vector<std::string> texts;
			for (const Json& option : test::selectOptions(app, selector, panel))
			{
				const auto text = option.at("text").get<std::string>();
				texts.push_back(option.at("selected").get<bool>() ? "[" + text + "]" : text);
			}
			return texts;
		}
		Json rack() { return devices(app).at("Rack"); }
		Json control(size_t index) { return rack().at("panels")[0].at("controls")[index]; }
		Json snapshot() { return rack().at("snapshots")[0].at("parameters"); }

		test::UiApp app{{1000, 780}};
		ui::WindowId panel{};
	};
}

TEST_CASE("the Device Structure window's lists and rows follow what is selected and removed", "[ui]")
{
	StructureWindow window;
	using Options = std::vector<std::string>;
	// The lists have each option once, however many parameters were selected.
	for (int round = 0; round < 2; ++round)
	{
		window.select(5); // C
		CHECK(window.options("#transmission") == Options{"Controller", "[M]"});
		CHECK(window.options("#parameter-node") == Options{"Rack", "[A]", "E", "F"});
		window.select(6); // D
		CHECK(window.options("#transmission") == Options{"[Controller]", "M"});
		CHECK(window.options("#parameter-node") == Options{"Rack", "[A]", "E", "F"});
	}

	// An Apply that is refused after a row was removed: the rows left keep their own fields.
	window.select(5);
	window.press(".message-value[row=\"1\"] button"); // Data
	window.type(".formula[row=\"2\"] [field=formula]", "1+");
	window.press("#device-structure-apply");
	REQUIRE(window.app.waitUntil([&] { return window.message().find("can't be read") != std::string::npos; }));
	CHECK(elements(window.app, ".message-value", window.panel).size() == 2);
	window.type(".formula[row=\"1\"] [field=formula]", "5");
	window.press("#device-structure-apply");
	REQUIRE(window.app.waitUntil([&] { return window.message().empty(); }));
	const Json values = window.rack().at("sysexMessages")[0].at("values");
	REQUIRE(values.size() == 2);
	CHECK(values[0].at("name") == "Address");
	CHECK(values[0].at("byte") == 3);
	CHECK(values[1].at("name") == "Extra");
	CHECK(values[1].at("byte") == 4);
	CHECK(window.rack().at("nodes")[1].at("parameters")[0].at("values") == Json{{"Address", "5"}, {"Extra", "2"}});

	// So do a node's variables.
	window.select(4);                            // A
	window.press(".variable[row=\"1\"] button"); // P
	window.type(".variable[row=\"2\"] [field=name]", "2nd");
	window.press("#device-structure-apply");
	REQUIRE(window.app.waitUntil([&] { return !window.message().empty(); }));
	window.type(".variable [field=name]", "R");
	window.press("#device-structure-apply");
	REQUIRE(window.app.waitUntil([&] { return window.message().empty(); }));
	CHECK(window.rack().at("nodes")[1].at("variables") == Json{{"R", 2}});
}

TEST_CASE("the Device Structure window stores snapshots of the selected node", "[ui]")
{
	StructureWindow window;
	const auto snapshots = [&] { return window.rack().value("snapshots", Json::array()); };

	// The device itself: a snapshot of all of its parameters.
	window.select(1); // Rack
	window.type("#device-structure-snapshot-name", "All/Live");
	window.press("#device-structure-store-snapshot");
	REQUIRE(window.app.waitUntil([&] { return snapshots().size() == 2; }));
	CHECK(snapshots()[1].at("name") == "Live");
	CHECK(snapshots()[1].at("folder") == "All");
	CHECK(!snapshots()[1].contains("node"));
	CHECK(snapshots()[1].at("parameters").contains(""));

	// A node: only the parameters in and below it.
	window.select(4); // A
	window.type("#device-structure-snapshot-name", "Kit/Part");
	window.press("#device-structure-store-snapshot");
	REQUIRE(window.app.waitUntil([&] { return snapshots().size() == 3; }));
	const Json part = snapshots()[2];
	CHECK(part.at("name") == "Part");
	CHECK(part.at("folder") == "Kit");
	CHECK(part.at("node") == "A");
	CHECK(part.at("parameters").size() == 1);
	CHECK(part.at("parameters").contains("A"));
	CHECK(!part.at("parameters").contains("B")); // shares A's parameters, but isn't below A

	// A node added here has to be applied first.
	window.press("#add-node");
	REQUIRE(window.shows(12));
	window.type("#device-structure-snapshot-name", "New");
	window.press("#device-structure-store-snapshot");
	REQUIRE(window.app.waitUntil([&] { return !window.message().empty(); }));
	CHECK(window.message().find("Apply") != std::string::npos);
	CHECK(snapshots().size() == 3);

	// The panel window lists them by folder.
	window.press("#device-structure-close");
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, "#midi-device-structure", window.panel).empty(); }));
	REQUIRE(window.app.waitUntil([&] { return window.options("#device-snapshots").size() == 4; }));
	using Options = std::vector<std::string>;
	CHECK(window.options("#device-snapshots") == Options{"[No Snapshot]", "One", "All / Live", "Kit / Part"});
}

TEST_CASE("controls and snapshots follow what the Device Structure window moves and removes", "[ui]")
{
	StructureWindow window;
	const auto apply = [&](const auto& done)
	{
		window.press("#device-structure-apply");
		REQUIRE(window.app.waitUntil(done));
		CHECK(window.message().empty());
	};

	// Delete and Backspace in the tree remove the selection. A parameter that gets a removed one's name keeps its own
	// values.
	window.select(2); // Vol
	window.app.ui().key(window.panel, "Delete");
	REQUIRE(window.shows(10));
	window.select(10); // F
	window.app.ui().key(window.panel, "Backspace");
	REQUIRE(window.shows(9));
	window.select(2); // Pan
	window.type("#parameter-name", "Vol");
	// In a text field the keys edit the text.
	window.app.ui().text(window.panel, "x");
	window.app.ui().key(window.panel, "Backspace");
	apply([&] { return window.rack().at("nodes")[0].at("parameters").size() == 1; });
	CHECK(window.rack().at("nodes")[0].at("parameters")[0].at("controller") == 10);
	CHECK(window.rack().at("nodes").size() == 4);
	CHECK(window.snapshot().at("") == Json{{"Vol", 8}});

	// Moved from A to E, D is no longer in B, which shares A's.
	window.select(5); // A's D
	choose(window.app, "#parameter-node", 1, window.panel);
	window.press("#move-parameter");
	REQUIRE(window.shows(8));
	apply([&] { return window.control(1).at("node") == "E"; });
	CHECK(window.control(1).at("parameter") == "D");
	CHECK(window.rack().at("nodes")[1].at("parameters").size() == 1);
	CHECK(window.rack().at("nodes")[3].at("parameters")[0].at("name") == "D");
	CHECK(window.snapshot() == Json{{"", {{"Vol", 8}}}, {"A", {{"C", 1}}}, {"B", {{"C", 3}}}, {"E", {{"D", 2}}}});

	// B takes over the parameters that it shared with A.
	window.select(3); // A
	window.press("#remove-item");
	REQUIRE(window.shows(6));
	apply([&] { return window.rack().at("nodes").size() == 3; });
	const Json node = window.rack().at("nodes")[1];
	CHECK(node.at("path") == "B");
	CHECK(!node.contains("sameAs"));
	REQUIRE(node.at("parameters").size() == 1);
	CHECK(node.at("parameters")[0].at("name") == "C");
	CHECK(window.control(0).at("node") == "B");
	CHECK(window.control(0).at("parameter") == "C");
	CHECK(window.snapshot() == Json{{"", {{"Vol", 8}}}, {"B", {{"C", 3}}}, {"E", {{"D", 2}}}});
}

TEST_CASE("device panels belong to nodes, with templates and node renames following them", "[ui]")
{
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json nodes = Json::array({{{"path", ""}}, {{"path", "Part 1"}}, {{"path", "Part 2"}}});
	// A panel of the device embeds the panel of a node, which names that node.
	const Json filter = {{"name", "Filter"},
		{"controls",
			{{{"name", "Cutoff"}, {"controller", 74}},
				{{"name", "Channel"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"node", "Part 1"}}}}};
	const Json channelPanel = {
		{"name", "Channel"}, {"node", "Part 1"}, {"controls", {{{"name", "Depth"}, {"controller", 1}}}}};
	const Json amp = {{"name", "Amp"}, {"node", "Part 2"}, {"controls", Json::array()}};
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()}, {"nodes", nodes}, {"panels", {filter, channelPanel, amp}}});
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	const auto panels = [&] { return devices(app).at("Rack").at("panels"); };
	const auto options = [&](const std::string& selector)
	{
		std::vector<std::string> texts;
		for (const Json& option : test::selectOptions(app, selector, panel))
			texts.push_back(option.at("text").get<std::string>());
		return texts;
	};
	const auto selectedText = [&](const std::string& selector)
	{
		for (const Json& option : test::selectOptions(app, selector, panel))
			if (option.at("selected").get<bool>())
				return option.at("text").get<std::string>();
		return std::string();
	};
	const auto chooseTo = [&](const std::string& selector, int from, int to)
	{
		click(app, selector, 1, panel);
		for (int i = from; i != to; i += to > from ? 1 : -1)
			app.ui().key(panel, to > from ? "Down" : "Up");
		click(app, selector, 1, panel);
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto controlName = [&] { return elements(app, ".device-control-name", panel)[0].at("text"); };

	// The panel window lists the device's nodes and shows the panels of the chosen one.
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-node-select", panel).size() == 1; }));
	CHECK(options("#device-node-select") == (std::vector<std::string>{"Rack", "Part 1", "Part 2"}));
	CHECK(selectedText("#device-node-select") == "Rack");
	CHECK(options("#device-panels") == (std::vector<std::string>{"Filter"}));
	CHECK(app.waitUntil([&] { return controlName() == "Cutoff"; }));
	choose(app, "#device-node-select", 1, panel);
	REQUIRE(app.waitUntil(
		[&]
		{
			return selectedText("#device-node-select") == "Part 1" &&
				elements(app, "#device-controls knob", panel).size() == 1;
		}));
	CHECK(options("#device-panels") == (std::vector<std::string>{"Channel"}));
	CHECK(app.waitUntil([&] { return controlName() == "Depth"; }));

	// New Panel adds its panel to the chosen node.
	click(app, "#new-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#midi-panel-editor", panel).empty() && panels().size() == 4; }));
	CHECK(panels()[3].at("name") == "Panel");
	CHECK(panels()[3].at("node") == "Part 1");
	CHECK(selectedText("#panel-node") == "Part 1");
	// Changing its node in the Edit Panel window and applying writes it, the root without a node.
	chooseTo("#panel-node", 1, 0);
	click(app, "#panel-editor-apply", 1, panel);
	REQUIRE(app.waitUntil([&] { return panels()[3].contains("node") == false; }));
	CHECK(panels()[3].at("name") == "Panel");
	click(app, "#panel-editor-close", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-panel-editor", panel).empty(); }));

	// The Edit Panel window's All Templates list names each panel by its node and opens another one.
	chooseTo("#device-node-select", 1, 0);
	REQUIRE(app.waitUntil([&] { return selectedText("#device-node-select") == "Rack"; }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-panels", panel).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return selectedText("#device-panels") == "Filter"; }));
	choose(app, "#device-panels", 1, panel); // Panel, the second root panel
	REQUIRE(app.waitUntil([&] { return selectedText("#device-panels") == "Panel"; }));
	CHECK(elements(app, "#device-controls .device-control", panel).empty());
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#midi-panel-editor", panel).empty(); }));
	CHECK(options("#panel-template") ==
		(std::vector<std::string>{"Filter", "Part 1 / Channel", "Part 2 / Amp", "Panel"}));
	CHECK(selectedText("#panel-template") == "Panel");
	chooseTo("#panel-template", 3, 1);
	REQUIRE(app.waitUntil([&] { return attribute(app, "#panel-name", "value", panel) == "Channel"; }));
	CHECK(selectedText("#panel-node") == "Part 1");
	CHECK(elements(app, ".control-row", panel).size() == 1);
	click(app, "#panel-editor-close", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-panel-editor", panel).empty(); }));

	// A node renamed in the Device Structure window takes the panels of its node and of those below along, and the
	// node that a subpanel names.
	click(app, "#edit-device", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-tree listitem", panel).size() == 3; }));
	click(app, "#device-tree listitem[value=\"2\"]", 1, panel); // Part 1
	click(app, "#node-name", 1, panel);
	app.ui().key(panel, "Mod+A");
	app.ui().text(panel, "Parts");
	click(app, "#device-structure-apply", 1, panel);
	REQUIRE(app.waitUntil([&] { return panels()[1].at("node") == "Parts"; }));
	CHECK(panels()[0].at("controls")[1].at("node") == "Parts");
}

TEST_CASE("Ctrl/Cmd-clicking Open Device Panels opens the panel browser", "[ui]")
{
	test::UiApp app{{1200, 680}};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json filter = {{"name", "Filter"}, {"controls", {{{"name", "Cutoff"}, {"controller", 74}}}}};
	const Json channelPanel = {
		{"name", "Channel"}, {"node", "Part 1"}, {"controls", {{{"name", "Depth"}, {"controller", 1}}}}};
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()}, {"nodes", Json::array({{{"path", ""}}, {{"path", "Part 1"}}})},
			{"panels", {filter, channelPanel}}});
	const Json added = app.call("track.add", {{"type", "midi"}});
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	app.appUi().trackList()->select({added.at("track").at("id").get<uint64_t>()});
	app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"device", "Rack"}});
	const std::string section = ".inspector [section=devicePanel]";
	REQUIRE(app.waitUntil([&] { return elements(app, section + " select").size() == 1; }));

	// Ctrl/Cmd-click opens the panel browser menu, which lists every panel with its node when it has one.
	app.ui().click(
		std::nullopt, {section + " button[device-panel=open]", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return elements(app, "menu.open menuitem").size() == 2; }));
	std::vector<std::string> items;
	for (const Json& item : elements(app, "menu.open menuitem"))
		items.push_back(item.value("text", std::string()));
	CHECK(items == (std::vector<std::string>{"Filter", "Part 1 / Channel"}));

	// Picking a node's panel opens the device's window on it.
	app.ui().click(std::nullopt, {"menu.open menuitem[device-panel-pick=\"Channel\"]", 0, std::nullopt},
		ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().devicePanelWindow()) != nullptr; }));
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls knob", panel).size() == 1; }));
	CHECK(elements(app, ".device-control-name", panel)[0].at("text") == "Depth");
	CHECK(test::selectOptions(app, "#device-node-select", panel).size() == 2);
}

TEST_CASE("All Templates keeps the working copy of each panel until Apply writes them all", "[ui]")
{
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json filter = {{"name", "Filter"}, {"channel", 2}, {"controls", {{{"name", "Cutoff"}, {"controller", 74}}}}};
	const Json channelPanel = {
		{"name", "Channel"}, {"node", "Part 1"}, {"controls", {{{"name", "Depth"}, {"controller", 1}}}}};
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()}, {"nodes", Json::array({{{"path", ""}}, {{"path", "Part 1"}}})},
			{"panels", {filter, channelPanel}}});
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, "#edit-panel", panel).size() == 1 &&
				!elements(app, "#edit-panel", panel)[0].at("attributes").contains("disabled");
		}));
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil(
		[&]
		{
			return !elements(app, "#midi-panel-editor", panel).empty() &&
				elements(app, ".control-row", panel).size() == 1;
		}));
	const auto panels = [&] { return devices(app).at("Rack").at("panels"); };
	const auto type = [&](const std::string& selector, const std::string& text)
	{
		click(app, selector, 1, panel);
		app.ui().key(panel, "Mod+A");
		app.ui().text(panel, text);
	};
	const auto selectedText = [&](const std::string& selector)
	{
		for (const Json& option : test::selectOptions(app, selector, panel))
			if (option.at("selected").get<bool>())
				return option.at("text").get<std::string>();
		return std::string();
	};
	const auto chooseTo = [&](const std::string& selector, int from, int to)
	{
		click(app, selector, 1, panel);
		for (int i = from; i != to; i += to > from ? 1 : -1)
			app.ui().key(panel, to > from ? "Down" : "Up");
		click(app, selector, 1, panel);
		app.shell().step(std::chrono::milliseconds(0));
	};

	// Change the first panel: its name and its control.
	type("#panel-name", "Filtered");
	type(R"sel(input.control-name[control="1"])sel", "Cut");
	// Switch to the other panel, change it and copy its control.
	chooseTo("#panel-template", 1, 2);
	REQUIRE(app.waitUntil([&] { return attribute(app, "#panel-name", "value", panel) == "Channel"; }));
	CHECK(selectedText("#panel-node") == "Part 1");
	type("#panel-name", "Ch");
	click(app, R"sel(.panel-object[object="1"])sel", 1, panel);
	app.ui().key(panel, "Mod+C");
	// Back on the first panel, its changes are still there, and the copied control pastes into it.
	chooseTo("#panel-template", 2, 1);
	REQUIRE(app.waitUntil([&] { return attribute(app, "#panel-name", "value", panel) == "Filtered"; }));
	CHECK(attribute(app, R"sel(input.control-name[control="1"])sel", "value", panel) == "Cut");
	CHECK(selectedText("#panel-node") == "Rack");
	click(app, R"sel(.panel-object[object="1"])sel", 1, panel);
	app.ui().key(panel, "Mod+V");
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row", panel).size() == 2; }));
	// Apply writes both edited panels in one midiDevice.set.
	click(app, "#panel-editor-apply", 1, panel);
	REQUIRE(app.waitUntil([&] { return panels()[0].at("name") == "Filtered"; }));
	CHECK(panels()[0].at("controls").size() == 2);
	CHECK(panels()[0].at("controls")[0].at("name") == "Cut");
	CHECK(panels()[1].at("name") == "Ch");
	CHECK(panels()[1].at("node") == "Part 1");
}

TEST_CASE("Open Device Panels opens the panel that the section shows", "[ui]")
{
	test::UiApp app{{1200, 680}};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json filter = {{"name", "Filter"}, {"controls", {{{"name", "Cutoff"}, {"controller", 74}}}}};
	const Json channelPanel = {
		{"name", "Channel"}, {"node", "Part 1"}, {"controls", {{{"name", "Depth"}, {"controller", 1}}}}};
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()}, {"nodes", Json::array({{{"path", ""}}, {{"path", "Part 1"}}})},
			{"panels", {filter, channelPanel}}});
	const Json added = app.call("track.add", {{"type", "midi"}});
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	app.appUi().trackList()->select({added.at("track").at("id").get<uint64_t>()});
	app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"device", "Rack"}});
	const std::string section = ".inspector [section=devicePanel]";
	REQUIRE(app.waitUntil([&] { return elements(app, section + " select").size() == 1; }));

	// Choose the node's panel in the section's list, then click Open Device Panels: the window shows that one, also
	// when the engine doesn't have the choice yet.
	test::whileCommandsHeld(app.engine(),
		[&]
		{
			choose(app, section + " select[device-panel=choose]", 2);
			CHECK(selected(app, section + " select[device-panel=choose]") == "Part 1 / Channel");
			// Without a step: the window opens in the next one, after the hold, as its script calls commands.
			app.ui().click(
				std::nullopt, {section + " button[device-panel=open]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		});
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().devicePanelWindow()) != nullptr; }));
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls knob", panel).size() == 1; }));
	CHECK(elements(app, ".device-control-name", panel)[0].at("text") == "Depth");
	CHECK(test::selectOptions(app, "#device-node-select", panel).size() == 2);
	for (const Json& option : test::selectOptions(app, "#device-node-select", panel))
		CHECK(option.at("selected").get<bool>() == (option.at("text") == "Part 1"));
}

TEST_CASE("the Edit Panel window embeds a panel of a node below the panel's node as a subpanel", "[ui]")
{
	// Building device panels, the separate document MIDI Devices pp. 18-20: a control of the kind subpanel lists the
	// panels that it can embed, those of the nodes below the panel's own, and has a place and nothing else. Apply
	// writes it, a panel that it already embedded comes back on loading, a panel renamed here takes the panels that
	// embed it along, and Add Control says so when no panel lies below the panel's node.
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json nodes = Json::array({{{"path", ""}}, {{"path", "Drums"}}, {{"path", "Drums/Kick"}}});
	const Json kick = {{"name", "Kick"}, {"node", "Drums/Kick"}, {"channel", 3}, {"width", 80}, {"height", 40},
		{"controls", Json::array({{{"name", "Level"}, {"controller", 7}, {"x", 8}, {"y", 8}}})}};
	const Json mixer = {{"name", "Mixer"}, {"node", "Drums"}, {"width", 352}, {"height", 200},
		{"controls",
			Json::array(
				{{{"name", "Volume"}, {"controller", 9}, {"x", 120}, {"y", 8}, {"width", 48}, {"height", 64}}})}};
	app.call(
		"midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"nodes", nodes}, {"panels", {kick, mixer}}});
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	app.shell().setBounds(panel, {0, 0, 1000, 800}); // room for the Edit Panel window's rows and its buttons
	const auto panels = [&] { return devices(app).at("Rack").at("panels"); };
	const auto controls = [&](const std::string& name)
	{
		for (const Json& each : panels())
			if (each.at("name") == name)
				return each.at("controls");
		return Json::array();
	};
	const auto options = [&](const std::string& selector)
	{
		std::vector<std::string> texts;
		for (const Json& option : test::selectOptions(app, selector, panel))
			texts.push_back(option.at("text").get<std::string>());
		return texts;
	};
	const auto selectedText = [&](const std::string& selector)
	{
		for (const Json& option : test::selectOptions(app, selector, panel))
			if (option.at("selected").get<bool>())
				return option.at("text").get<std::string>();
		return std::string();
	};
	const auto apply = [&]
	{
		click(app, "#panel-editor-apply", 1, panel);
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto message = [&] { return elements(app, "#panel-editor-message", panel)[0].value("text", std::string()); };
	const auto box = [&](const std::string& selector) { return elements(app, selector, panel)[0].at("box"); };
	const auto type = [&](const std::string& selector, const std::string& text)
	{
		click(app, selector, 1, panel);
		app.ui().key(panel, "Mod+A");
		app.ui().text(panel, text);
	};
	const auto chooseBy = [&](const std::string& selector, int steps) // down, or up when negative
	{
		click(app, selector, 1, panel);
		for (int i = 0; i < std::abs(steps); ++i)
			app.ui().key(panel, steps > 0 ? "Down" : "Up");
		click(app, selector, 1, panel);
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto editPanel = [&]
	{
		click(app, "#edit-panel", 1, panel);
		app.shell().step(std::chrono::milliseconds(0));
	};

	// The panel window shows the panels of the node chosen, and Edit Panel opens the node's panel.
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-node-select", panel).size() == 1; }));
	choose(app, "#device-node-select", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls knob", panel).size() == 1; }));
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row", panel).size() == 1; }));
	CHECK(attribute(app, "#panel-name", "value", panel) == "Mixer");

	// Add Control of the kind subpanel: its row lists the panels of the nodes below the panel's node, which is only
	// Kick's here, and Apply writes the subpanel with the place that it got and nothing else.
	choose(app, "#new-control-kind", 6, panel);
	click(app, "#panel-stage", 1, panel); // a click away from the list, which closes it
	click(app, "#add-control", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row", panel).size() == 2; }));
	CHECK(options(R"sel(.control-subpanel[control="2"])sel") == (std::vector<std::string>{"Drums/Kick / Kick"}));
	CHECK(selectedText(R"sel(.control-subpanel[control="2"])sel") == "Drums/Kick / Kick");
	click(app, R"sel(input.control-name[control="2"])sel", 1, panel);
	apply();
	REQUIRE(app.waitUntil([&] { return controls("Mixer").size() == 2; }));
	{
		const Json embedded = controls("Mixer")[1];
		INFO(embedded.dump());
		CHECK(embedded.at("kind") == "subpanel");
		CHECK(embedded.at("panel") == "Kick");
		CHECK(embedded.at("x").get<int>() >= 8);
		CHECK(embedded.at("y").get<int>() >= 8);
		CHECK(!embedded.contains("width"));
		CHECK(!embedded.contains("height"));
		CHECK(!embedded.contains("controller"));
		CHECK(!embedded.contains("min"));
		CHECK(!embedded.contains("max"));
	}
	// The panel window shows the embedded panel's object too, at the subpanel's place.
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control", panel).size() == 2; }));

	// A panel that has a subpanel comes back with it: the window opened again keeps the panel that it embeds.
	click(app, "#panel-editor-close", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-panel-editor", panel).empty(); }));
	editPanel();
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row", panel).size() == 2; }));
	// Moving another object writes that one only: the subpanel stays as it is.
	const Json before = controls("Mixer")[1];
	click(app, R"sel(.panel-object[object="1"])sel", 1, panel);
	app.ui().key(panel, "Right");
	app.ui().key(panel, "Down");
	apply();
	REQUIRE(app.waitUntil([&] { return controls("Mixer")[0].at("x") == 121; }));
	CHECK(controls("Mixer")[0].at("y") == 9);
	CHECK(controls("Mixer")[1] == before);

	// The panel of the node below, opened from All Templates, has no panel below it: Add Control says so and adds
	// nothing.
	chooseBy("#panel-template", -1); // Kick, the first of the two panels
	REQUIRE(app.waitUntil([&] { return attribute(app, "#panel-name", "value", panel) == "Kick"; }));
	click(app, "#new-control-kind", 1, panel);
	app.ui().key(panel, "Home"); // from the first kind, to the subpanel's
	for (int i = 0; i < 6; ++i)
		app.ui().key(panel, "Down");
	click(app, "#new-control-kind", 1, panel);
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#add-control", 1, panel);
	REQUIRE(app.waitUntil([&] { return !message().empty(); }));
	CHECK_THAT(message(), ContainsSubstring("a node below this panel's"));
	CHECK(elements(app, ".control-row", panel).size() == 1);

	// A panel renamed here takes the panels that embed it along.
	type("#panel-name", "Kick Drum");
	apply();
	REQUIRE(app.waitUntil([&] { return panels()[0].at("name") == "Kick Drum"; }));
	CHECK(controls("Kick Drum")[0].at("name") == "Level");
	CHECK(controls("Mixer")[1].at("panel") == "Kick Drum");

	// A knob changed to a subpanel gets its row of the kind subpanel at once, which lists the panels of the nodes
	// below the panel's node, and its object takes the size of the panel that it embeds.
	chooseBy("#panel-template", 1); // back to the Mixer panel, the second of the two
	REQUIRE(app.waitUntil([&] { return attribute(app, "#panel-name", "value", panel) == "Mixer"; }));
	click(app, R"sel(.control-kind[control="1"])sel", 1, panel);
	for (int i = 0; i < 6; ++i)
		app.ui().key(panel, "Down");
	// Its object takes the size of the panel that it embeds, 80 by 40, before the list closes: not the general
	// size of a new object, which would lie over the rows and the buttons below the edit area.
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, R"sel(.panel-object[object="1"])sel", panel);
			return !found.empty() && found[0].at("box").at("width") == 80;
		}));
	CHECK(box(R"sel(.panel-object[object="1"])sel").at("height") == 40);
	click(app, R"sel(.control-kind[control="1"])sel", 1, panel); // the list closes
	REQUIRE(app.waitUntil([&] { return elements(app, R"sel(.control-subpanel[control="1"])sel", panel).size() == 1; }));
	CHECK(selectedText(R"sel(.control-subpanel[control="1"])sel") == "Drums/Kick / Kick Drum");

	// Apply saves the changed kind: the subpanel embeds the panel of the node below and has no size of its own.
	apply();
	REQUIRE(app.waitUntil([&] { return controls("Mixer")[0].at("kind") == "subpanel"; }));
	{
		const Json converted = controls("Mixer")[0];
		INFO(converted.dump());
		CHECK(converted.at("panel") == "Kick Drum");
		CHECK(!converted.contains("width"));
		CHECK(!converted.contains("height"));
		CHECK(!converted.contains("controller"));
		CHECK(!converted.contains("min"));
		CHECK(!converted.contains("max"));
	}
}

TEST_CASE("a subpanel larger than the panel that embeds it is clipped there and Apply saves it", "[ui]")
{
	// Building device panels, MIDI Devices pp. 18-20: a panel embeds the panel of a node below it, which can be
	// larger than the panel that embeds it. The edit area clips it at the panel's size, so that it doesn't lie
	// over the rows and the buttons below it and take their presses, and Apply writes the subpanel.
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json nodes = Json::array({{{"path", ""}}, {{"path", "Drums"}}});
	const Json kick = {{"name", "Kick"}, {"node", "Drums"}, {"width", 1200}, {"height", 600},
		{"controls", Json::array({{{"name", "Level"}, {"controller", 7}, {"x", 8}, {"y", 8}}})}};
	const Json mixer = {{"name", "Mixer"}, {"width", 352}, {"height", 200}, {"controls", Json::array()}};
	app.call(
		"midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"nodes", nodes}, {"panels", {kick, mixer}}});
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	app.shell().setBounds(panel, {0, 0, 1000, 800}); // room for the edit area's rows and its buttons
	const auto controls = [&]
	{
		const Json device = devices(app).at("Rack");
		for (const Json& each : device.at("panels"))
			if (each.at("name") == "Mixer")
				return each.at("controls");
		return Json::array();
	};
	const auto apply = [&]
	{
		click(app, "#panel-editor-apply", 1, panel);
		app.shell().step(std::chrono::milliseconds(0));
	};

	// The panel window opens on the Mixer panel, the one of the device itself, which has no control yet.
	REQUIRE(app.waitUntil([&] { return test::selectOptions(app, "#device-panels", panel).size() == 1; }));
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#panel-stage", panel).empty(); }));
	choose(app, "#new-control-kind", 6, panel); // subpanel, the seventh kind
	click(app, "#panel-stage", 1, panel);       // a click away from the list, which closes it
	click(app, "#add-control", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row", panel).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return elements(app, R"sel(.panel-object[object="1"])sel", panel).size() == 1; }));
	CHECK(elements(app, R"sel(.panel-object[object="1"])sel", panel)[0].at("box").at("width") == 1200);

	apply();
	REQUIRE(app.waitUntil([&] { return controls().size() == 1; }));
	const Json embedded = controls()[0];
	INFO(embedded.dump());
	CHECK(embedded.at("kind") == "subpanel");
	CHECK(embedded.at("panel") == "Kick");
	CHECK(embedded.at("x") == 8);
	CHECK(embedded.at("y") == 8);
	CHECK(!embedded.contains("width"));
	CHECK(!embedded.contains("height"));
	CHECK(!embedded.contains("controller"));
}

TEST_CASE("two panels that take each other's names in one Apply rename what a subpanel embeds once", "[ui]")
{
	// Building device panels, MIDI Devices pp. 18-20: a panel renamed in the Edit Panel window takes the panels
	// that embed it along. A subpanel names the panel that it embeds as that one was saved, so that one Apply
	// that renames two panels, one to the other's old name, moves the subpanel to the panel renamed here and not
	// on to the name that one takes.
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json nodes = Json::array({{{"path", ""}}, {{"path", "Drums"}}});
	const Json kick = {{"name", "Kick"}, {"node", "Drums"}, {"width", 80}, {"height", 40},
		{"controls", Json::array({{{"name", "KickLevel"}, {"controller", 7}, {"x", 8}, {"y", 8}}})}};
	const Json snare = {{"name", "Snare"}, {"node", "Drums"}, {"width", 80}, {"height", 40},
		{"controls", Json::array({{{"name", "SnareLevel"}, {"controller", 8}, {"x", 8}, {"y", 8}}})}};
	const Json mixer = {{"name", "Mixer"}, {"width", 352}, {"height", 200},
		{"controls",
			Json::array({{{"name", "Volume"}, {"controller", 9}, {"x", 120}, {"y", 8}, {"width", 48}, {"height", 64}},
				{{"name", "Embed"}, {"kind", "subpanel"}, {"panel", "Kick"}, {"x", 8}, {"y", 120}}})}};
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()}, {"nodes", nodes}, {"panels", {kick, snare, mixer}}});
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	app.shell().setBounds(panel, {0, 0, 1000, 800});
	const auto panelNamed = [&](const std::string& name)
	{
		const Json device = devices(app).at("Rack");
		for (const Json& each : device.at("panels"))
			if (each.at("name") == name)
				return each;
		return Json();
	};
	const auto apply = [&]
	{
		click(app, "#panel-editor-apply", 1, panel);
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto type = [&](const std::string& selector, const std::string& text)
	{
		click(app, selector, 1, panel);
		app.ui().key(panel, "Mod+A");
		app.ui().text(panel, text);
	};
	const auto chooseBy = [&](int steps) // down, or up when negative
	{
		click(app, "#panel-template", 1, panel);
		for (int i = 0; i < std::abs(steps); ++i)
			app.ui().key(panel, steps > 0 ? "Down" : "Up");
		click(app, "#panel-template", 1, panel);
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto selectedText = [&](const std::string& selector)
	{
		for (const Json& option : test::selectOptions(app, selector, panel))
			if (option.at("selected").get<bool>())
				return option.at("text").get<std::string>();
		return std::string();
	};

	// The Mixer panel embeds the Kick panel; Snare is renamed to Tom, and Kick to Snare, before Apply.
	REQUIRE(app.waitUntil([&] { return test::selectOptions(app, "#device-panels", panel).size() == 1; }));
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row", panel).size() == 2; }));
	chooseBy(-1); // Snare, the second of the three panels
	REQUIRE(app.waitUntil([&] { return attribute(app, "#panel-name", "value", panel) == "Snare"; }));
	type("#panel-name", "Tom");
	chooseBy(-1); // Kick
	REQUIRE(app.waitUntil([&] { return attribute(app, "#panel-name", "value", panel) == "Kick"; }));
	type("#panel-name", "Snare");
	chooseBy(1); // the panel saved as Snare, which is to become Tom
	chooseBy(1); // Mixer
	REQUIRE(app.waitUntil([&] { return attribute(app, "#panel-name", "value", panel) == "Mixer"; }));
	// The subpanel's list follows the names that the panels have in the window.
	REQUIRE(app.waitUntil([&] { return selectedText(R"sel(.control-subpanel[control="2"])sel") == "Drums / Snare"; }));

	// Mixer changed too, so that Apply writes it with the panel that its subpanel embeds.
	click(app, R"sel(.panel-object[object="1"])sel", 1, panel);
	app.ui().key(panel, "Right");
	apply();
	REQUIRE(app.waitUntil([&] { return panelNamed("Snare").is_object() && panelNamed("Tom").is_object(); }));
	CHECK(panelNamed("Snare").at("controls")[0].at("name") == "KickLevel"); // Kick, renamed to Snare
	CHECK(panelNamed("Tom").at("controls")[0].at("name") == "SnareLevel");  // Snare, renamed to Tom
	CHECK(panelNamed("Snare").at("controls")[0].at("controller") == 7);
	CHECK(panelNamed("Tom").at("controls")[0].at("controller") == 8);
	CHECK(panelNamed("Mixer").at("controls")[1].at("panel") == "Snare"); // not Tom, which it takes next
	CHECK(panelNamed("Mixer").at("controls")[0].at("x") == 121);
}

TEST_CASE("a device panel shows the objects after a subpanel, each under its own panel", "[ui]")
{
	// The separate document MIDI Devices pp. 18-20: a panel that embeds another one shows its objects at the
	// subpanel's place, and each object sends and shows its value under the panel that it belongs to, also the ones
	// that follow the subpanel, and follows the embedded panel when that one changes.
	test::UiApp app{{1200, 680}};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json nodes = Json::array({{{"path", ""}}, {{"path", "Drums"}}, {{"path", "Drums/Kick"}}});
	const Json kick = {{"name", "Kick"}, {"node", "Drums/Kick"}, {"width", 120}, {"height", 80},
		{"controls", Json::array({{{"name", "Level"}, {"controller", 7}, {"x", 8}, {"y", 8}}})}};
	const Json mixer = {{"name", "Mixer"}, {"node", "Drums"}, {"width", 352}, {"height", 200},
		{"controls",
			{{{"name", "Kick"}, {"kind", "subpanel"}, {"panel", "Kick"}, {"x", 16}, {"y", 24}},
				{{"name", "Volume"}, {"controller", 9}, {"x", 120}, {"y", 8}}}}};
	app.call(
		"midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"nodes", nodes}, {"panels", {kick, mixer}}});
	const Json added = app.call("track.add", {{"type", "midi"}});
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	app.appUi().trackList()->select({added.at("track").at("id").get<uint64_t>()});
	app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"device", "Rack"}});
	const std::string section = ".inspector [section=devicePanel]";
	REQUIRE(app.waitUntil([&] { return elements(app, section + " select").size() == 1; }));
	const auto value = [&](const std::string& panel, const std::string& control)
	{ return app.call("midiDevice.panelValues", {{"device", "Rack"}}).at("panels").at(panel).at(control).get<int>(); };

	// The panel shows the embedded panel's control and its own, also the one that follows the subpanel.
	choose(app, section + " select[device-panel=choose]", 2);
	REQUIRE(app.waitUntil([&] { return selected(app, section + " select[device-panel=choose]") == "Drums / Mixer"; }));
	REQUIRE(app.waitUntil([&] { return elements(app, section + " .device-control").size() == 2; }));
	CHECK(elements(app, section + " .device-control-name")[0].at("text") == "Level");
	CHECK(elements(app, section + " .device-control-name")[1].at("text") == "Volume");

	// Each sends and shows its value under its own panel: the embedded panel's control first, then the one that
	// follows the subpanel.
	click(app, section + " knob[device-control=\"0\"]");
	app.ui().key(std::nullopt, "Up");
	REQUIRE(app.waitUntil([&] { return value("Kick", "Level") == 1; }));
	CHECK(value("Mixer", "Volume") == 0);
	click(app, section + " knob[device-control=\"1\"]");
	app.ui().key(std::nullopt, "Up");
	REQUIRE(app.waitUntil([&] { return value("Mixer", "Volume") == 1; }));
	CHECK(value("Kick", "Level") == 1);
	CHECK(app.waitUntil([&] { return elements(app, section + " .device-value")[1].at("text") == "1"; }));

	// The embedded panel changes: the section shows its new control, the subpanel where it is.
	const Json changed = {{"name", "Kick"}, {"node", "Drums/Kick"}, {"width", 120}, {"height", 80},
		{"controls", Json::array({{{"name", "Trim"}, {"controller", 7}, {"x", 8}, {"y", 8}}})}};
	app.call(
		"midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"nodes", nodes}, {"panels", {changed, mixer}}});
	REQUIRE(app.waitUntil([&] { return elements(app, section + " .device-control-name")[0].at("text") == "Trim"; }));
	CHECK(elements(app, section + " .device-control").size() == 2);
	CHECK(elements(app, section + " .device-control-name")[1].at("text") == "Volume");
}

TEST_CASE("a device panel shows an embedded panel's object at the subpanel's place and sends on its panel", "[ui]")
{
	// The separate document MIDI Devices pp. 18-20: the panel window shows the objects of a panel that a subpanel
	// embeds at the subpanel's place plus their own, and each of them sends on the panel that it belongs to.
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json nodes = Json::array({{{"path", ""}}, {{"path", "Drums"}}, {{"path", "Drums/Kick"}}});
	const Json kick = {{"name", "Kick"}, {"node", "Drums/Kick"}, {"width", 200}, {"height", 100},
		{"controls",
			Json::array({{{"name", "Level"}, {"controller", 7}, {"x", 8}, {"y", 12}, {"width", 48}, {"height", 64}}})}};
	const Json mixer = {{"name", "Mixer"}, {"node", "Drums"}, {"width", 352}, {"height", 200},
		{"controls", {{{"name", "Kick"}, {"kind", "subpanel"}, {"panel", "Kick"}, {"x", 40}, {"y", 60}}}}};
	app.call(
		"midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"nodes", nodes}, {"panels", {kick, mixer}}});
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-node-select", panel).size() == 1; }));

	// The window shows Mixer, the panel of the node chosen, with Kick's own object on its stage.
	choose(app, "#device-node-select", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control", panel).size() == 1; }));
	CHECK(elements(app, ".device-control-name", panel)[0].at("text") == "Level");
	const Json area = elements(app, ".device-panel-area", panel)[0].at("box");
	const Json object = elements(app, R"sel(.device-control[control="1"])sel", panel)[0].at("box");
	CHECK(object.at("x").get<int>() - area.at("x").get<int>() == 48); // 40 + 8
	CHECK(object.at("y").get<int>() - area.at("y").get<int>() == 72); // 60 + 12
	CHECK(object.at("width") == 48);
	CHECK(object.at("height") == 64);

	// It sends and shows its value under the panel that it belongs to, not under the one that embeds it.
	click(app, "#device-controls knob[control=\"1\"]", 1, panel);
	app.ui().key(panel, "Up");
	const auto values = [&] { return app.call("midiDevice.panelValues", {{"device", "Rack"}}).at("panels"); };
	REQUIRE(app.waitUntil([&] { return values().at("Kick").at("Level") == 1; }));
	CHECK(!values().at("Mixer").contains("Level"));
	CHECK(app.waitUntil([&] { return elements(app, ".device-value[control=\"1\"]", panel)[0].at("text") == "1"; }));
}
TEST_CASE("a panel of one identical channel is every channel's, and a parent panel embeds it once per channel", "[ui]")
{
	// The separate document MIDI Devices pp. 19-20: a panel made for one of identical channels exists for every one
	// of them, each with its own values and its own channel, and a panel of the device embeds it once per channel.
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json nodes = Json::array({{{"path", ""}, {"parameters", {{{"name", "Master"}, {"controller", 11}}}}},
		// The shared channel is the one after the device in the window's node list.
		{{"path", "Ch 2"}, {"channel", 2}, {"sameAs", "Ch 1"}},
		{{"path", "Ch 1"}, {"channel", 1}, {"parameters", {{{"name", "Volume"}, {"controller", 7}, {"max", 127}}}}}});
	// The Edit Panel window writes the node of the parameter that a control is assigned to: that of the panel for one
	// of a channel's, and none for one of the device's own.
	const Json channel = {{"name", "Channel"}, {"node", "Ch 1"}, {"width", 160}, {"height", 120},
		{"controls",
			Json::array({{{"name", "Volume"}, {"parameter", "Volume"}, {"node", "Ch 1"}, {"x", 8}, {"y", 8},
				{"width", 48}, {"height", 64}}})}};
	const Json mixer = {{"name", "Mixer"}, {"width", 352}, {"height", 200},
		{"controls",
			Json::array({{{"name", "Ch 1"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"x", 8}, {"y", 8}},
				{{"name", "Ch 2"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"node", "Ch 2"}, {"x", 60}, {"y", 8}},
				{{"name", "Master"}, {"parameter", "Master"}, {"x", 8}, {"y", 140}, {"width", 48}, {"height", 64}}})}};
	app.call(
		"midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"nodes", nodes}, {"panels", {channel, mixer}}});
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	app.shell().setBounds(panel, {0, 0, 1000, 800});
	const auto shown = [&](const std::string& node)
	{
		Json parameters = {{"device", "Rack"}};
		if (!node.empty())
			parameters["node"] = node;
		return app.call("midiDevice.panelValues", parameters).at("panels");
	};
	const auto options = [&](const std::string& selector)
	{
		std::vector<std::string> texts;
		for (const Json& option : test::selectOptions(app, selector, panel))
			texts.push_back(option.at("text").get<std::string>());
		return texts;
	};
	const auto chosen = [&](const std::string& selector)
	{
		for (const Json& option : test::selectOptions(app, selector, panel))
			if (option.at("selected").get<bool>())
				return option.at("text").get<std::string>();
		return std::string();
	};
	const auto type = [&](const std::string& selector, const std::string& text)
	{
		click(app, selector, 1, panel);
		app.ui().key(panel, "Mod+A");
		app.ui().text(panel, text);
	};

	// The panel of the device embeds Channel, the panel of Ch 1, once for each channel that shares its node's
	// parameters: each of those objects sends in its own node's view and keeps that view's value.
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control", panel).size() == 3; }));
	CHECK(elements(app, "#device-controls .device-control-name", panel).size() == 3);
	click(app, "#device-controls knob[control=\"2\"]", 1, panel);
	app.ui().key(panel, "Up");
	REQUIRE(app.waitUntil([&] { return shown("Ch 2").at("Channel").at("Volume") == 1; }));
	CHECK(shown("").at("Channel").at("Volume") == 0); // Ch 1, the panel's own node, keeps its own
	CHECK(app.waitUntil([&] { return elements(app, ".device-value[control=\"2\"]", panel)[0].at("text") == "1"; }));

	// A control of the panel of the device itself has no node of its own, so it is one of the device's own parameters
	// and every view of the panel shows it.
	click(app, "#device-controls knob[control=\"3\"]", 1, panel);
	app.ui().key(panel, "Up");
	REQUIRE(app.waitUntil([&] { return shown("").at("Mixer").at("Master") == 1; }));

	// The Edit Panel window lists the panel of one channel's node once for each channel that shares it, and writes
	// the node whose view a subpanel shows.
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row", panel).size() == 3; }));
	CHECK(options(R"sel(.control-subpanel[control="1"])sel") ==
		(std::vector<std::string>{"Ch 1 / Channel", "Ch 2 / Channel"}));
	CHECK(chosen(R"sel(.control-subpanel[control="2"])sel") == "Ch 2 / Channel");

	// Apply writes the node of each subpanel, which the row of the channel that shares the panel names.
	type("#panel-width", "353");
	click(app, "#panel-editor-apply", 1, panel);
	REQUIRE(app.waitUntil([&] { return devices(app).at("Rack").at("panels")[1].at("width") == 353; }));
	const Json mixed = devices(app).at("Rack").at("panels")[1];
	CHECK(!mixed.at("controls")[0].contains("node")); // the panel's own node, which a subpanel needn't name
	CHECK(mixed.at("controls")[1].at("node") == "Ch 2");

	// Apply writes a channel's panel with the parameter of its control and that node, which the window reads as the
	// node of the panel that it shows it for.
	click(app, "#panel-template", 1, panel);
	app.ui().key(panel, "Up");
	click(app, "#panel-template", 1, panel);
	REQUIRE(app.waitUntil([&] { return attribute(app, "#panel-name", "value", panel) == "Channel"; }));
	type("#panel-width", "171");
	click(app, "#panel-editor-apply", 1, panel);
	REQUIRE(app.waitUntil([&] { return devices(app).at("Rack").at("panels")[0].at("width") == 171; }));
	const Json written = devices(app).at("Rack").at("panels")[0];
	CHECK(written.at("node") == "Ch 1");
	CHECK(written.at("controls")[0] ==
		Json{{"name", "Volume"}, {"kind", "knob"}, {"parameter", "Volume"}, {"node", "Ch 1"}, {"x", 8}, {"y", 8},
			{"width", 48}, {"height", 64}});

	click(app, "#panel-editor-close", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-panel-editor", panel).empty(); }));

	// The node list shows the panel of Ch 1 for Ch 2 as well, in Ch 2's view: its control shows that view's value
	// and sends on its channel.
	choose(app, "#device-node-select", 1, panel); // Rack, then Ch 2, the one that shares the channel
	REQUIRE(app.waitUntil([&] { return chosen("#device-node-select") == "Ch 2"; }));
	REQUIRE(app.waitUntil([&] { return options("#device-panels") == (std::vector<std::string>{"Channel"}); }));
	REQUIRE(app.waitUntil([&] { return attribute(app, "#device-controls knob", "value", panel) == "1"; }));
	click(app, "#device-controls knob", 1, panel);
	app.ui().key(panel, "Up");
	REQUIRE(app.waitUntil([&] { return shown("Ch 2").at("Channel").at("Volume") == 2; }));
	CHECK(shown("").at("Channel").at("Volume") == 0);
}

TEST_CASE("the Device Panel section shows each embedded panel of a shared node in its own view", "[ui]")
{
	// A section shows a panel of the device whose subpanel embeds one channel's panel once per channel (MIDI Devices
	// pp. 19-20): the range, the value, the send and the event of each object are those of the node whose view it is.
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Synth");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	test::UiApp app{{1200, 680}, std::move(backends)};
	std::mutex mutex;
	std::vector<std::vector<int>> received;
	const std::unique_ptr<midi::Input> input = dummy.openInput("Synth",
		[&](const audio::MidiMessage& message, HostTime /*time*/)
		{
			const std::scoped_lock lock(mutex);
			received.push_back({message.bytes[0], message.bytes[1], message.bytes[2]});
		});
	const auto sent = [&]
	{
		const std::scoped_lock lock(mutex);
		return received;
	};
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json nodes = Json::array({{{"path", ""}},
		{{"path", "Ch 1"}, {"channel", 1}, {"parameters", {{{"name", "Volume"}, {"controller", 7}, {"max", 127}}}}},
		{{"path", "Ch 2"}, {"channel", 2}, {"sameAs", "Ch 1"}}});
	const Json channel = {{"name", "Channel"}, {"node", "Ch 1"}, {"width", 160}, {"height", 120},
		{"controls",
			Json::array({{{"name", "Volume"}, {"parameter", "Volume"}, {"node", "Ch 1"}, {"x", 8}, {"y", 8},
				{"width", 48}, {"height", 64}}})}};
	const Json mixer = {{"name", "Mixer"}, {"width", 352}, {"height", 200},
		{"controls",
			Json::array({{{"name", "Ch 1"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"x", 8}, {"y", 8}},
				{{"name", "Ch 2"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"node", "Ch 2"}, {"x", 60},
					{"y", 8}}})}};
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()}, {"output", "dummy/out/Synth"}, {"nodes", nodes},
			{"panels", {channel, mixer}}});
	const Json added = app.call("track.add", {{"type", "midi"}});
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	app.appUi().trackList()->select({added.at("track").at("id").get<uint64_t>()});
	const std::string section = ".inspector [section=devicePanel]";
	REQUIRE(app.waitUntil([&] { return elements(app, section + " select").size() == 1; }));
	app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"device", "Rack"}});
	const auto unavailable = [&]
	{
		const Json classes = elements(app, section)[0].value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "unavailable") != classes.end();
	};
	REQUIRE(app.waitUntil([&] { return !unavailable(); }));
	REQUIRE(app.waitUntil([&] { return selected(app, section + " select") == "No Panel"; }));
	const auto text = [&](int index)
	{ return elements(app, section + " .device-value[device-value=\"" + std::to_string(index) + "\"]")[0].at("text"); };

	// The section shows the device's panel with both channels' faders at their own values, and the second one, the
	// one of Ch 2, sends on channel 2.
	choose(app, section + " select", 2); // Ch 1 / Channel, then Mixer
	REQUIRE(app.waitUntil([&] { return elements(app, section + " .device-value").size() == 2; }));
	REQUIRE(app.waitUntil([&] { return text(0) == "0" && text(1) == "0"; }));
	click(app, section + R"sel( .device-control[control="1"] knob)sel");
	app.ui().key(std::nullopt, "Up");
	REQUIRE(app.waitUntil([&] { return sent().size() == 1; }));
	CHECK(sent()[0] == std::vector<int>{0xB1, 7, 1});
	CHECK(app.waitUntil([&] { return text(1) == "1"; }));
	CHECK(text(0) == "0");

	// A move of that view elsewhere comes with its node, which the section follows, and leaves the other one.
	app.call("midiDevice.sendControl",
		{{"device", "Rack"}, {"panel", "Channel"}, {"node", "Ch 2"}, {"control", "Volume"}, {"value", 5}});
	CHECK(app.waitUntil([&] { return text(1) == "5"; }));
	CHECK(text(0) == "0");
}

TEST_CASE("a device panel keeps a snapshot chosen when the recall gives identical channels their own values", "[ui]")
{
	// A shared panel has a view per node and a snapshot gives each of them its own values, so the list shows the
	// snapshot after the recall although the channels differ (MIDI Devices pp. 19-22).
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json nodes = Json::array({{{"path", ""}},
		{{"path", "Ch 1"}, {"channel", 1}, {"parameters", {{{"name", "Volume"}, {"controller", 7}, {"max", 127}}}}},
		{{"path", "Ch 2"}, {"channel", 2}, {"sameAs", "Ch 1"}}});
	const Json channel = {{"name", "Channel"}, {"node", "Ch 1"}, {"width", 160}, {"height", 120},
		{"controls",
			Json::array({{{"name", "Volume"}, {"parameter", "Volume"}, {"node", "Ch 1"}, {"x", 8}, {"y", 8},
				{"width", 48}, {"height", 64}}})}};
	const Json mixer = {{"name", "Mixer"}, {"width", 352}, {"height", 200},
		{"controls",
			Json::array({{{"name", "Ch 1"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"x", 8}, {"y", 8}},
				{{"name", "Ch 2"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"node", "Ch 2"}, {"x", 60},
					{"y", 8}}})}};
	app.call(
		"midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"nodes", nodes}, {"panels", {channel, mixer}}});
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	app.shell().setBounds(panel, {0, 0, 1000, 800});
	const auto volume = [&](const std::string& node)
	{
		Json parameters = {{"device", "Rack"}};
		if (!node.empty())
			parameters["node"] = node;
		return app.call("midiDevice.panelValues", parameters).at("panels").at("Channel").at("Volume").get<int>();
	};
	const auto move = [&](int value, const std::string& node)
	{
		Json parameters = {{"device", "Rack"}, {"panel", "Channel"}, {"control", "Volume"}, {"value", value}};
		if (!node.empty())
			parameters["node"] = node;
		app.call("midiDevice.sendControl", parameters);
	};
	const auto chosen = [&]
	{
		for (const Json& option : test::selectOptions(app, "#device-snapshots", panel))
			if (option.at("selected").get<bool>())
				return option.at("text").get<std::string>();
		return std::string();
	};
	const auto text = [&](int control)
	{ return elements(app, ".device-value[control=\"" + std::to_string(control) + "\"]", panel)[0].at("text"); };
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control", panel).size() == 2; }));

	// The channels at different volumes, which a snapshot stores.
	move(100, "Ch 2");
	move(20, "");
	REQUIRE(app.waitUntil([&] { return volume("") == 20 && volume("Ch 2") == 100; }));
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return chosen() == "Snapshot 1"; }));
	CHECK(text(1) == "20");
	CHECK(text(2) == "100");

	// Both move, which leaves the snapshot, and the recall brings both values back and the snapshot with them.
	move(3, "Ch 2");
	move(4, "");
	REQUIRE(app.waitUntil([&] { return chosen() == "No Snapshot"; }));
	choose(app, "#device-snapshots", 1, panel);
	REQUIRE(app.waitUntil([&] { return volume("") == 20 && volume("Ch 2") == 100; }));
	CHECK(app.waitUntil([&] { return chosen() == "Snapshot 1"; }));
	CHECK(app.waitUntil([&] { return text(2) == "100"; }));
	CHECK(text(1) == "20");
	// The events that the recall sent, each in the view of its node, keep it chosen.
	for (int i = 0; i < 10; ++i)
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(chosen() == "Snapshot 1");
	CHECK(text(1) == "20");
	CHECK(text(2) == "100");
}

TEST_CASE("a device panel keeps a snapshot chosen when the recall moves a panel that the window doesn't show", "[ui]")
{
	// The panels of two nodes that share nothing have a view each, which their events name without a node: recalling
	// a snapshot moves both, and the list keeps it although the window shows only the first panel (MIDI Devices
	// pp. 19-22).
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const auto node = [](const std::string& path, int channel)
	{
		return Json{{"path", path}, {"channel", channel},
			{"parameters", {{{"name", "Level"}, {"controller", 7}, {"max", 127}}}}};
	};
	const Json nodes = Json::array({{{"path", ""}}, node("Kick", 1), node("Snare", 2)});
	const auto levelPanel = [](const std::string& name, const std::string& own)
	{
		return Json{{"name", name}, {"node", own}, {"width", 160}, {"height", 120},
			{"controls",
				Json::array({{{"name", "Level"}, {"parameter", "Level"}, {"node", own}, {"x", 8}, {"y", 8},
					{"width", 48}, {"height", 64}}})}};
	};
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()}, {"nodes", nodes},
			{"panels", Json::array({levelPanel("Kick Panel", "Kick"), levelPanel("Snare Panel", "Snare")})}});
	app.appUi().openDevicePanel("Rack", "Kick Panel");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	app.shell().setBounds(panel, {0, 0, 1000, 800});
	const auto value = [&](const std::string& panelName, const std::string& nodeName)
	{
		Json parameters = {{"device", "Rack"}};
		if (!nodeName.empty())
			parameters["node"] = nodeName;
		return app.call("midiDevice.panelValues", parameters).at("panels").at(panelName).at("Level").get<int>();
	};
	const auto move = [&](const std::string& panelName, int to)
	{
		app.call(
			"midiDevice.sendControl", {{"device", "Rack"}, {"panel", panelName}, {"control", "Level"}, {"value", to}});
	};
	const auto chosen = [&]
	{
		for (const Json& option : test::selectOptions(app, "#device-snapshots", panel))
			if (option.at("selected").get<bool>())
				return option.at("text").get<std::string>();
		return std::string();
	};
	const auto text = [&](int control)
	{ return elements(app, ".device-value[control=\"" + std::to_string(control) + "\"]", panel)[0].at("text"); };
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control", panel).size() == 1; }));

	// Both panels' controls move, which a snapshot stores.
	move("Kick Panel", 20);
	move("Snare Panel", 100);
	REQUIRE(app.waitUntil([&] { return value("Kick Panel", "") == 20 && value("Snare Panel", "") == 100; }));
	REQUIRE(app.waitUntil([&] { return text(1) == "20"; }));
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return chosen() == "Snapshot 1"; }));

	// Both move, which leaves the snapshot, and the recall brings both values back and the snapshot with them.
	move("Kick Panel", 4);
	move("Snare Panel", 3);
	REQUIRE(app.waitUntil([&] { return chosen() == "No Snapshot"; }));
	choose(app, "#device-snapshots", 1, panel);
	REQUIRE(app.waitUntil([&] { return value("Kick Panel", "") == 20 && value("Snare Panel", "") == 100; }));
	CHECK(app.waitUntil([&] { return chosen() == "Snapshot 1"; }));
	for (int i = 0; i < 10; ++i)
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(chosen() == "Snapshot 1");
	CHECK(text(1) == "20");

	// The panel of Snare, which the window doesn't show, sends the value that the snapshot has again, as a move of a
	// control that had it does: its event finds that value, so the list keeps the snapshot.
	move("Snare Panel", 100);
	for (int i = 0; i < 10; ++i)
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(chosen() == "Snapshot 1");
	CHECK(text(1) == "20");
}

TEST_CASE("a device panel keeps a snapshot chosen when the recall moves a channel that shares its panel", "[ui]")
{
	// A panel of identical channels has a view per channel, which its events name: the window shows one, and the
	// recall moves the other, whose event keeps the snapshot chosen as well (MIDI Devices pp. 19-22).
	test::UiApp app{{1000, 780}};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json nodes = Json::array({{{"path", ""}},
		{{"path", "Ch 1"}, {"channel", 1}, {"parameters", {{{"name", "Volume"}, {"controller", 7}, {"max", 127}}}}},
		{{"path", "Ch 2"}, {"channel", 2}, {"sameAs", "Ch 1"}}});
	const Json channel = {{"name", "Channel"}, {"node", "Ch 1"}, {"width", 160}, {"height", 120},
		{"controls",
			Json::array({{{"name", "Volume"}, {"parameter", "Volume"}, {"node", "Ch 1"}, {"x", 8}, {"y", 8},
				{"width", 48}, {"height", 64}}})}};
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()}, {"nodes", nodes}, {"panels", Json::array({channel})}});
	app.appUi().openDevicePanel("Rack", "Channel");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	app.shell().setBounds(panel, {0, 0, 1000, 800});
	const auto volume = [&](const std::string& nodeName)
	{
		Json parameters = {{"device", "Rack"}};
		if (!nodeName.empty())
			parameters["node"] = nodeName;
		return app.call("midiDevice.panelValues", parameters).at("panels").at("Channel").at("Volume").get<int>();
	};
	const auto move = [&](int to, const std::string& nodeName)
	{
		Json parameters = {{"device", "Rack"}, {"panel", "Channel"}, {"control", "Volume"}, {"value", to}};
		if (!nodeName.empty())
			parameters["node"] = nodeName;
		app.call("midiDevice.sendControl", parameters);
	};
	const auto chosen = [&]
	{
		for (const Json& option : test::selectOptions(app, "#device-snapshots", panel))
			if (option.at("selected").get<bool>())
				return option.at("text").get<std::string>();
		return std::string();
	};
	const auto text = [&](int control)
	{ return elements(app, ".device-value[control=\"" + std::to_string(control) + "\"]", panel)[0].at("text"); };
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control", panel).size() == 1; }));

	// Each channel at its own volume, which a snapshot stores.
	move(100, "Ch 2");
	move(20, "");
	REQUIRE(app.waitUntil([&] { return volume("Ch 1") == 20 && volume("Ch 2") == 100; }));
	REQUIRE(app.waitUntil([&] { return text(1) == "20"; }));
	click(app, "#store-snapshot", 1, panel);
	REQUIRE(app.waitUntil([&] { return chosen() == "Snapshot 1"; }));

	// Both move, which leaves the snapshot, and the recall brings both values back and the snapshot with them.
	move(3, "Ch 2");
	move(4, "");
	REQUIRE(app.waitUntil([&] { return chosen() == "No Snapshot"; }));
	choose(app, "#device-snapshots", 1, panel);
	REQUIRE(app.waitUntil([&] { return volume("Ch 1") == 20 && volume("Ch 2") == 100; }));
	CHECK(app.waitUntil([&] { return chosen() == "Snapshot 1"; }));
	for (int i = 0; i < 10; ++i)
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(chosen() == "Snapshot 1");
	CHECK(text(1) == "20");

	// The view of Ch 2, which the window doesn't show, sends the value that the snapshot has again, as a move of a
	// control that had it does: its event names that view, whose values the window keeps, so the snapshot stays.
	move(100, "Ch 2");
	for (int i = 0; i < 10; ++i)
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(chosen() == "Snapshot 1");
	CHECK(text(1) == "20");
}

TEST_CASE("the Edit Panel window's Test Template makes a panel live and stops its editing", "[ui]")
{
	// Testing the template, the separate document MIDI Devices pp. 12 and 18: the edit area's panel goes live and
	// sends MIDI data over the device's output when a control moves, and its objects can't be edited meanwhile.
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Synth");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	test::UiApp app{{1000, 780}, std::move(backends)};
	std::mutex mutex;
	std::vector<std::vector<int>> controls;
	const std::unique_ptr<midi::Input> input = dummy.openInput("Synth",
		[&](const audio::MidiMessage& message, HostTime /*time*/)
		{
			const std::scoped_lock lock(mutex);
			controls.push_back({message.bytes[0], message.bytes[1], message.bytes[2]});
		});
	const auto received = [&]
	{
		const std::scoped_lock lock(mutex);
		return controls;
	};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json filter = {{"name", "Filter"}, {"channel", 2}, {"width", 352}, {"height", 352},
		{"controls",
			{{{"name", "Cutoff"}, {"controller", 74}, {"default", 64}, {"x", 8}, {"y", 8}, {"width", 56},
				 {"height", 88}},
				{{"name", "Level"}, {"kind", "fader"}, {"controller", 7}, {"max", 100}, {"x", 72}, {"y", 8},
					{"width", 32}, {"height", 152}},
				{{"name", "Hold"}, {"kind", "switch"}, {"controller", 64}, {"x", 112}, {"y", 8}, {"width", 32},
					{"height", 56}},
				{{"name", "Envelope"}, {"kind", "label"}, {"x", 8}, {"y", 200}, {"width", 96}, {"height", 20}}}}};
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()}, {"output", "dummy/out/Synth"}, {"panels", {filter}}});
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, "#edit-panel", panel).size() == 1 &&
				!elements(app, "#edit-panel", panel)[0].at("attributes").contains("disabled");
		}));
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row", panel).size() == 4; }));
	const auto values = [&] { return app.call("midiDevice.panelValues", {{"device", "Rack"}}).at("panels"); };
	const auto message = [&] { return elements(app, "#panel-editor-message", panel)[0].value("text", std::string()); };
	const auto disabled = [&](const std::string& selector)
	{ return elements(app, selector, panel)[0].at("attributes").contains("disabled"); };

	// The panel is not live yet: its objects are the edit area's, and the toolbar adds, removes and reorders them.
	CHECK(!elements(app, "#test-template", panel)[0].at("attributes").contains("checked"));
	CHECK(elements(app, "#panel-stage .panel-object", panel).size() == 4);
	CHECK(elements(app, "#panel-stage knob", panel).empty());
	CHECK(!disabled("#add-control"));

	// Test Template makes the panel live: its controls are widgets at the values the device has.
	click(app, "#test-template", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage knob", panel).size() == 1; }));
	CHECK(elements(app, "#panel-stage .panel-object", panel).empty());
	CHECK(elements(app, "#panel-stage fader", panel).size() == 1);
	CHECK(elements(app, "#panel-stage input.checkbox", panel).size() == 1);
	CHECK(elements(app, "#panel-stage .device-label", panel).size() == 1);
	CHECK(attribute(app, "#panel-stage knob", "value", panel) == "64");
	CHECK(elements(app, "#panel-stage .device-value", panel)[0].at("text") == "64");
	// Each object is at its place on the panel, as the panel places it.
	const Json stage = elements(app, "#panel-stage", panel)[0].at("box");
	const Json knob = elements(app, "#panel-stage .device-control[object='1']", panel)[0].at("box");
	CHECK(knob.at("x").get<int>() - stage.at("x").get<int>() == 8);
	CHECK(knob.at("y").get<int>() - stage.at("y").get<int>() == 8);
	// Objects can't be edited while it is live.
	CHECK(disabled("#add-control"));
	CHECK(disabled("#remove-selected"));
	CHECK(disabled("#to-front"));
	CHECK(disabled("#to-background"));

	// A control that moves sends its value on the panel's channel to the device's output, which keeps it.
	click(app, "#panel-stage knob", 1, panel);
	app.ui().key(panel, "Up");
	REQUIRE(app.waitUntil([&] { return received().size() == 1; }));
	CHECK(received() == std::vector<std::vector<int>>{{0xB1, 74, 65}});
	CHECK(elements(app, "#panel-stage .device-value", panel)[0].at("text") == "65");
	CHECK(app.waitUntil([&] { return values().at("Filter").at("Cutoff") == 65; }));
	click(app, "#panel-stage input.checkbox", 1, panel);
	REQUIRE(app.waitUntil([&] { return received().size() == 2; }));
	CHECK(received()[1] == std::vector<int>{0xB1, 64, 127});

	// Dragging a control moves its value, not the object.
	const int knobValue = values().at("Filter").at("Cutoff").get<int>();
	const Json before = elements(app, "#panel-stage .device-control[object='1']", panel)[0].at("box");
	app.ui().drag(panel, ui::Target{"#panel-stage knob", 0, std::nullopt},
		ui::Target{"", 0, ui::Point{knob.at("x").get<int>() + 30, knob.at("y").get<int>() + 30}});
	const Json after = elements(app, "#panel-stage .device-control[object='1']", panel)[0].at("box");
	CHECK(after.at("x") == before.at("x"));
	CHECK(after.at("y") == before.at("y"));
	// The knob moved with the drag, and the device kept the value.
	CHECK(values().at("Filter").at("Cutoff").get<int>() != knobValue);

	// Test Template off: the edit area's objects are back, with their places, and the toolbar edits them again.
	click(app, "#test-template", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage .panel-object", panel).size() == 4; }));
	CHECK(elements(app, "#panel-stage knob", panel).empty());
	CHECK(!disabled("#add-control"));
	const Json object = elements(app, "#panel-stage .panel-object", panel)[0].at("box");
	CHECK(object.at("x").get<int>() - stage.at("x").get<int>() == 8);

	// Without an output the panel says so and sends nothing, keeping its values.
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"output", ""}, {"panels", {filter}}});
	REQUIRE(app.waitUntil([&] { return !devices(app).at("Rack").contains("output"); }));
	const size_t sent = received().size();
	click(app, "#test-template", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage knob", panel).size() == 1; }));
	CHECK(elements(app, "#panel-stage .device-value", panel)[0].at("text") ==
		std::to_string(values().at("Filter").at("Cutoff").get<int>()));
	click(app, "#panel-stage knob", 1, panel);
	app.ui().key(panel, "Up");
	REQUIRE(app.waitUntil([&] { return message() == "The device has no output"; }));
	CHECK(received().size() == sent);
}

TEST_CASE("the Edit Panel window's Test Template shows each view of an embedded panel and sends in it", "[ui]")
{
	// Testing the template with a panel that embeds the panel of identical channels (the separate document MIDI
	// Devices pp. 19-20): the edit area shows each node's view of the embedded panel at that view's values, and a move
	// on it sends on that node's channel.
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Synth");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	test::UiApp app{{1000, 780}, std::move(backends)};
	std::mutex mutex;
	std::vector<std::vector<int>> controls;
	const std::unique_ptr<midi::Input> input = dummy.openInput("Synth",
		[&](const audio::MidiMessage& message, HostTime /*time*/)
		{
			const std::scoped_lock lock(mutex);
			controls.push_back({message.bytes[0], message.bytes[1], message.bytes[2]});
		});
	const auto received = [&]
	{
		const std::scoped_lock lock(mutex);
		return controls;
	};
	app.setDpRatio(1.0F);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json nodes = Json::array(
		{{{"path", ""}}, {{"path", "Ch 1"}, {"channel", 1}}, {{"path", "Ch 2"}, {"channel", 2}, {"sameAs", "Ch 1"}}});
	const Json channelPanel = {{"name", "Channel"}, {"node", "Ch 1"}, {"width", 160}, {"height", 120},
		{"controls",
			Json::array({{{"name", "Volume"}, {"controller", 7}, {"x", 8}, {"y", 8}, {"width", 56}, {"height", 88}}})}};
	const Json mixerPanel = {{"name", "Mixer"}, {"width", 352}, {"height", 200},
		{"controls",
			Json::array({{{"name", "Ch 1"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"x", 8}, {"y", 8}},
				{{"name", "Ch 2"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"node", "Ch 2"}, {"x", 60},
					{"y", 8}}})}};
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", Json::array()}, {"output", "dummy/out/Synth"}, {"nodes", nodes},
			{"panels", {mixerPanel, channelPanel}}});
	// Ch 2's view of the shared panel has a value of its own, which its own objects keep.
	app.call("midiDevice.sendControl",
		{{"device", "Rack"}, {"panel", "Channel"}, {"control", "Volume"}, {"value", 40}, {"node", "Ch 2"}});
	REQUIRE(app.waitUntil([&] { return received().size() == 1; }));

	// The device panel's window opens on the panel of the device itself, which embeds the panel of a channel's node.
	app.appUi().openDevicePanel("Rack");
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, "#edit-panel", panel).size() == 1 &&
				!elements(app, "#edit-panel", panel)[0].at("attributes").contains("disabled");
		}));
	const auto values = [&](const std::string& node)
	{
		Json parameters = {{"device", "Rack"}};
		if (!node.empty())
			parameters["node"] = node;
		return app.call("midiDevice.panelValues", parameters).at("panels").at("Channel");
	};
	const auto object = [&](const std::string& selector) { return elements(app, selector, panel)[0]; };
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-control-name", panel).size() == 2; }));
	CHECK(object("#device-controls .device-control-name").at("text") == "Volume");

	// Test Template on: each view of the embedded panel is live in the edit area, at that view's value.
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, ".control-row", panel).size() == 2; }));
	click(app, "#test-template", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage knob", panel).size() == 2; }));
	CHECK(object(R"sel(#panel-stage knob[object="1"])sel").at("attributes").at("value") == "0");
	CHECK(object(R"sel(#panel-stage knob[object="2"])sel").at("attributes").at("value") == "40");
	const Json stage = object("#panel-stage").at("box");
	const Json second = object(R"sel(#panel-stage .device-control[object="2"])sel").at("box");
	CHECK(second.at("x").get<int>() - stage.at("x").get<int>() == 68); // 60 + 8

	// A move on the second view's knob sends on Ch 2's channel, and the value that view keeps follows.
	const size_t sent = received().size();
	click(app, R"sel(#panel-stage knob[object="2"])sel", 1, panel);
	app.ui().key(panel, "Up");
	REQUIRE(app.waitUntil([&] { return received().size() == sent + 1; }));
	CHECK(received()[sent] == std::vector<int>{0xB1, 7, 41});
	CHECK(app.waitUntil([&] { return values("Ch 2").at("Volume") == 41; }));
	CHECK(values("Ch 1").at("Volume") == 0);

	// The first view's knob sends on Ch 1's channel, the panel's own.
	click(app, R"sel(#panel-stage knob[object="1"])sel", 1, panel);
	app.ui().key(panel, "Up");
	REQUIRE(app.waitUntil([&] { return received().size() == sent + 2; }));
	CHECK(received()[sent + 1] == std::vector<int>{0xB0, 7, 1});
	CHECK(app.waitUntil([&] { return values("Ch 1").at("Volume") == 1; }));
	CHECK(values("Ch 2").at("Volume") == 41);
}

namespace
{
	// A PNG of one pixel, as a writer of PNGs makes it, and the file of a picture that a test imports.
	constexpr unsigned char g_png[] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49,
		0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15,
		0xC4, 0x89, 0x00, 0x00, 0x00, 0x0A, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0x00, 0x01, 0x00, 0x00, 0x05,
		0x00, 0x01, 0x0D, 0x0A, 0x2D, 0xB4, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};

	std::string writePicture(const std::filesystem::path& file)
	{
		std::ofstream out(file, std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char*>(g_png), static_cast<std::streamsize>(sizeof(g_png)));
		out.close();
		return file.u8string();
	}

	// A double click on an element, as the user changes a panel's picture with.
	void doubleClick(test::UiApp& app, const std::string& selector, const std::optional<ui::WindowId>& window)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		app.shell().step(std::chrono::milliseconds(0));
	}
}

TEST_CASE("a panel's picture is its background in the panel window and in the edit area", "[ui]")
{
	// The pictures of device panels (MIDI Devices p. 12, docs/features/midi-devices.md).
	test::UiApp app;
	app.call("midiDevice.install", {{"name", "Rack"}});
	const gnubase::test::TempDir dir;
	const Json picture = app.call("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "Panel.png")}});
	const auto file = picture.at("file").get<std::string>();
	REQUIRE(picture.at("name") == "Panel.png");
	const std::filesystem::path folder = app.engine().settingsDirectory() / "MIDI Device Bitmaps";
	const std::string path = (folder / file).generic_u8string();
	const Json main = {{"name", "Main"}, {"bitmap", file}, {"bitmapName", "Panel.png"},
		{"controls", {{{"name", "Depth"}, {"controller", 1}}}}};
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", Json::array()}, {"panels", {main}}});
	app.keys().run("window.midiDeviceManager", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, "#installed-devices listitem").size() == 1; }));
	click(app, "#open-device");
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().devicePanelWindow()) != nullptr; }));
	const ui::WindowId panel = app.appUi().devicePanelWindow();

	// The panel window shows the picture, from the folder beside the settings, behind the panel's objects.
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-panel-bitmap", panel).size() == 1; }));
	CHECK(attribute(app, "#device-controls .device-panel-bitmap", "src", panel) == path);
	CHECK(elements(app, "#device-controls .device-control", panel).size() == 1);

	// The Edit Panel window shows it as well, at the panel's size.
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage img.panel-bitmap", panel).size() == 1; }));
	CHECK(attribute(app, "#panel-stage img.panel-bitmap", "src", panel) == path);

	// A double click on the panel's background opens the pictures: the ones that were imported, by the name that
	// the panel shows, and Import Bitmap and None beside them.
	doubleClick(app, "#panel-stage img.panel-bitmap", panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#select-resource.shown", panel).size() == 1; }));
	REQUIRE(elements(app, "#resource-list .resource", panel).size() == 1);
	CHECK(elements(app, "#resource-list .resource", panel)[0].at("text") == "Panel.png");
	CHECK(elements(app, "#panel-editor-page.hidden", panel).size() == 1);

	// None takes the picture away, and Apply writes that the panel has none: the panel window follows.
	click(app, "#resource-none", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage img.panel-bitmap", panel).empty(); }));
	CHECK(elements(app, "#select-resource.shown", panel).empty());
	click(app, "#panel-editor-apply", 1, panel);
	REQUIRE(app.waitUntil([&] { return !devices(app).at("Rack").at("panels")[0].contains("bitmap"); }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-panel-bitmap", panel).empty(); }));

	// Import Bitmap in the edit area's context menu opens the OS's file dialog for a picture, whose title comes from
	// the string table; the file that the user chose comes into the window's document, which imports it and shows it
	// as the panel's background. Apply writes the picture and the file's name to show.
	const std::string chosen = writePicture(dir.path() / "Background.png");
	app.ui().click(panel, {"#panel-stage", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#menu-import-bitmap", 1, panel);
	REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().fileDialogs().begin()->second.title == app.appUi().strings().text("panelEditor.importBitmap"));
	REQUIRE(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {std::filesystem::u8path(chosen)}));
	REQUIRE(app.waitUntil([&] { return elements(app, "#panel-stage img.panel-bitmap", panel).size() == 1; }));
	click(app, "#panel-editor-apply", 1, panel);
	REQUIRE(app.waitUntil([&]
		{ return devices(app).at("Rack").at("panels")[0].value("bitmapName", std::string()) == "Background.png"; }));
	const auto imported = devices(app).at("Rack").at("panels")[0].at("bitmap").get<std::string>();
	CHECK(std::filesystem::exists(folder / imported));
	CHECK(attribute(app, "#panel-stage img.panel-bitmap", "src", panel) == (folder / imported).generic_u8string());
	// The panel window, which stayed open, shows the picture too: it reads the pictures again when the panel takes one.
	REQUIRE(app.waitUntil([&] { return elements(app, "#device-controls .device-panel-bitmap", panel).size() == 1; }));
	CHECK(attribute(app, "#device-controls .device-panel-bitmap", "src", panel) ==
		(folder / imported).generic_u8string());

	// A picture that the folder no longer has is an empty background, and nothing says why.
	click(app, "#panel-editor-close", 1, panel);
	REQUIRE(app.waitUntil([&] { return elements(app, "#midi-panel-editor", panel).empty(); }));
	std::filesystem::remove(folder / imported);
	click(app, "#edit-panel", 1, panel);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#midi-panel-editor", panel).empty(); }));
	REQUIRE(app.waitUntil([&] { return !elements(app, "#panel-stage .panel-object", panel).empty(); }));
	CHECK(elements(app, "#panel-stage img.panel-bitmap", panel).empty());
}
