// SPDX-License-Identifier: GPL-3.0-or-later
// Custom names for MIDI controllers in the app (#1870, docs/features/controller-names.md), driven with ui::Automation
// as MCP's UI tools drive it: a renamed controller in a controller lane, its menus and the list editor, a MIDI device's
// names overriding the global ones, the inspector's Note Expression, and the MIDI Controller Setup's Name field.
// tests/controllernames_tests.cpp checks the engine's side.
#include "engine/midi/midivalues.h"
#include "engine/time/tempomap.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/pseudolocale.h"
#include "ui/shell.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <optional>
#include <string>
#include <utility>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;

	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	// A MIDI track with a one-bar part and a CC 74 event in it.
	struct Fixture
	{
		explicit Fixture(bool pseudo = false) : app({1200, 800}, pseudo)
		{
			const Json added = app.call("track.add", {{"type", "midi"}});
			track = added.at("track").at("id").get<uint64_t>();
			channel = added.at("channel").at("id").get<uint64_t>();
			part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}, {"name", "Keys"}})
					   .at("part")
					   .at("id")
					   .get<uint64_t>();
			app.call("controller.add",
				{{"part", part}, {"controllers", {{{"position", 0}, {"number", 74}, {"value", 0.5}}}}});
			app.call("midiDevice.install", {{"name", "Synth"}});
		}

		Json elements(const std::string& selector, const std::optional<ui::WindowId>& in = std::nullopt)
		{
			return app.ui().dom(in, selector, 0).at("elements");
		}

		std::string text(const std::string& selector, const std::optional<ui::WindowId>& in = std::nullopt)
		{
			const Json found = elements(selector, in);
			return found.empty() ? "" : found.at(0).value("text", std::string());
		}

		void click(const std::string& selector, const std::optional<ui::WindowId>& in = std::nullopt)
		{
			app.ui().click(in, of(selector), ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void name(int number, const std::string& name, const std::string& device = "")
		{
			Json parameters = {{"kind", "controller"}, {"number", number}, {"name", name}};
			if (!device.empty())
				parameters["device"] = device;
			app.call("midiController.setName", parameters);
		}

		test::UiApp app;
		uint64_t track = 0;
		uint64_t channel = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("a renamed controller shows its name in a controller lane and its menus, and a device's name wins", "[ui]")
{
	Fixture f;
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId window = f.app.appUi().editorWindowId();
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 74}}}}});
	const std::string header = ".controller-lane-type";
	const std::string menu =
		R"(#controller-create-menu menuitem[lane-type="controller"][lane-number="74"])"; // top level and in its group
	REQUIRE(f.app.waitUntil([&] { return f.text(header, window) == "CC 74"; }));
	CHECK(f.elements(menu, window).size() == 1);

	// A global name shows in the lane's header and moves the controller up into the menu's named ones.
	f.name(74, "Filter Cutoff");
	REQUIRE(f.app.waitUntil([&] { return f.text(header, window) == "Filter Cutoff (CC 74)"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(menu, window).size() == 2; }));
	CHECK(f.text(menu, window) == "Filter Cutoff (CC 74)");
	f.name(1, "Vibrato");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.text(R"(#controller-create-menu menuitem[lane-type="controller"][lane-number="1"])", window) ==
				"Vibrato (CC 1)";
		}));

	// The device's name wins for tracks that name the device, others keep the global one.
	f.name(74, "Brightness", "Synth");
	CHECK(f.text(header, window) == "Filter Cutoff (CC 74)");
	f.app.call("channel.set", {{"channel", f.channel}, {"device", "Synth"}});
	REQUIRE(f.app.waitUntil([&] { return f.text(header, window) == "Brightness (CC 74)"; }));
	f.app.call("channel.set", {{"channel", f.channel}, {"device", ""}});
	REQUIRE(f.app.waitUntil([&] { return f.text(header, window) == "Filter Cutoff (CC 74)"; }));

	// Reset brings the number back, and a standard name stays for those that have one.
	f.app.call("midiController.resetName", {{"kind", "controller"}, {"number", 74}});
	REQUIRE(f.app.waitUntil([&] { return f.text(header, window) == "CC 74"; }));
	f.app.call("midiController.resetName", {{"kind", "controller"}, {"number", 1}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.text(R"(#controller-create-menu menuitem[lane-type="controller"][lane-number="1"])", window) ==
				"Modulation (CC 1)";
		}));

	// A project from another machine names a MIDI device that isn't installed here: the global name shows, and
	// without one the standard name or the number.
	f.name(74, "Filter Cutoff");
	f.app.call("channel.set", {{"channel", f.channel}, {"device", "Elsewhere"}});
	REQUIRE(f.app.waitUntil([&] { return f.text(header, window) == "Filter Cutoff (CC 74)"; }));
	f.app.call("midiController.resetName", {{"kind", "controller"}, {"number", 74}});
	REQUIRE(f.app.waitUntil([&] { return f.text(header, window) == "CC 74"; }));
}

TEST_CASE("the list editor shows the name of a renamed controller, and a project without names shows the standard ones",
	"[ui]")
{
	Fixture f;
	f.app.call(
		"controller.add", {{"part", f.part}, {"controllers", {{{"position", 0}, {"number", 1}, {"value", 0.5}}}}});
	ui::EventDisplay& display = f.app.appUi().showProject();
	REQUIRE(f.app.waitUntil([&] { return display.project().at("midiParts").size() == 1; }));
	display.select({f.part});
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.keys().run("editor.openList", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId window = f.app.appUi().editorWindowId();
	const auto rows = [&] { return f.elements(".list-editor-rows .list-row", window); };
	REQUIRE(f.app.waitUntil([&] { return rows().size() == 2; }));
	// The Type column's text and the row's tooltip, for the controller event of the number.
	const auto typeOf = [&](int number)
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts").at(0).at("controllers"))
			if (each.at("number") == number)
			{
				const std::string type = ".list-editor-rows .list-row[controller=\"" +
					std::to_string(each.at("id").get<uint64_t>()) + "\"] .list-type";
				const Json found = f.elements(type, window);
				return found.empty() ? std::make_pair(std::string(), std::string())
									 : std::make_pair(found.at(0).value("text", std::string()),
										   found.at(0).at("attributes").value("title", std::string()));
			}
		return std::make_pair(std::string(), std::string());
	};
	CHECK(typeOf(74) == std::make_pair(std::string("Controller"), std::string("CC 74")));
	CHECK(typeOf(1) == std::make_pair(std::string("Controller"), std::string("Modulation (CC 1)")));

	f.name(74, "Filter Cutoff");
	REQUIRE(f.app.waitUntil([&] { return typeOf(74).first == "Filter Cutoff"; }));
	CHECK(typeOf(74).second == "Filter Cutoff (CC 74)");
	CHECK(typeOf(1).first == "Controller");

	// The device of the track: its name for the controller shows instead.
	f.name(74, "Brightness", "Synth");
	f.app.call("channel.set", {{"channel", f.channel}, {"device", "Synth"}});
	REQUIRE(f.app.waitUntil([&] { return typeOf(74).first == "Brightness"; }));
	f.app.call("midiController.resetName", {{"kind", "controller"}, {"number", 74}});
	f.app.call("midiController.resetName", {{"kind", "controller"}, {"number", 74}, {"device", "Synth"}});
	REQUIRE(f.app.waitUntil([&] { return typeOf(74).first == "Controller"; }));

	// A project from another machine names a MIDI device that isn't installed here: the global name shows, and
	// without one the standard name or the number.
	f.name(74, "Filter Cutoff");
	f.app.call("channel.set", {{"channel", f.channel}, {"device", "Elsewhere"}});
	REQUIRE(f.app.waitUntil([&] { return typeOf(74).first == "Filter Cutoff"; }));
	CHECK(typeOf(1) == std::make_pair(std::string("Controller"), std::string("Modulation (CC 1)")));
	f.app.call("midiController.resetName", {{"kind", "controller"}, {"number", 74}});
	REQUIRE(
		f.app.waitUntil([&] { return typeOf(74) == std::make_pair(std::string("Controller"), std::string("CC 74")); }));
}

TEST_CASE("the inspector's Note Expression, with its Input list, shows a name the user gave a controller", "[ui]")
{
	Fixture f;
	f.app.appUi().showProject();
	f.app.appUi().docking().open("inspector");
	f.app.appUi().trackList()->select({f.track});
	const std::string section = ".inspector [section=noteExpression] ";
	const std::string row = section + "[expression=\"84\"] .expression-name"; // CC 74 comes after the ten others
	REQUIRE(f.app.waitUntil([&] { return f.text(row) == "CC 74"; }));
	f.name(74, "Filter Cutoff");
	REQUIRE(f.app.waitUntil([&] { return f.text(row) == "Filter Cutoff (CC 74)"; }));
	// A standard name is not one the user gave: the rows keep their numbers.
	CHECK(f.text(section + "[expression=\"11\"] .expression-name") == "CC 1");
	f.name(74, "Brightness", "Synth");
	f.app.call("channel.set", {{"channel", f.channel}, {"device", "Synth"}});
	REQUIRE(f.app.waitUntil([&] { return f.text(row) == "Brightness (CC 74)"; }));
	f.app.call("channel.set", {{"channel", f.channel}, {"device", ""}});
	f.app.call("midiController.resetName", {{"kind", "controller"}, {"number", 74}});
	REQUIRE(f.app.waitUntil([&] { return f.text(row) == "CC 74"; }));
}

TEST_CASE(
	"the MIDI Controller Setup names the selected controller, globally or for a MIDI device, and resets it", "[ui]")
{
	Fixture f;
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId window = f.app.appUi().editorWindowId();
	const auto names = [&] { return f.app.call("settings.get", {{"key", "midi.controllerNames"}}).at("value"); };
	const auto devices = [&] { return f.app.call("settings.get", {{"key", "midi.devices"}}).at("value"); };
	const auto open = [&] { return !f.elements("#controller-setup-dialog", window).empty(); };
	const auto openDialog = [&]
	{
		// Controller Lane Setup's Set up Available Controllers.
		f.click("#controller-lane-setup", window);
		const std::string item = "#controller-setup-menu #controller-available";
		REQUIRE(f.app.waitUntil([&] { return f.elements(item, window).at(0).at("visible") == true; }));
		f.click(item, window);
		REQUIRE(f.app.waitUntil(open));
	};
	const auto field = [&] { return f.elements("#controller-name", window).at(0).at("attributes").value("value", ""); };

	// Without a selected controller the Name field is off; selecting CC 74 turns it on, a name typed shows in the
	// lists at once and OK saves it; Cancel saves nothing.
	f.app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", Json::array()}});
	openDialog();
	CHECK(f.elements("#controller-name", window).at(0).at("attributes").contains("disabled"));
	f.click("#visible-controllers > [value=\"74\"]", window);
	CHECK(!f.elements("#controller-name", window).at(0).at("attributes").contains("disabled"));
	f.click("#controller-name", window);
	f.app.ui().text(window, "Filter Cutoff");
	REQUIRE(f.app.waitUntil(
		[&] { return f.text("#visible-controllers > [value=\"74\"]", window) == "Filter Cutoff (CC 74)"; }));
	f.click("#controllers-cancel", window);
	REQUIRE(f.app.waitUntil([&] { return !open(); }));
	CHECK(names().empty());

	openDialog();
	f.click("#visible-controllers > [value=\"74\"]", window);
	f.click("#controller-name", window);
	f.app.ui().text(window, "Filter Cutoff");
	// Names for a MIDI device: the global name shows there until the device has one of its own, which is the device's.
	f.click("#controller-device", window);
	f.app.ui().key(window, "Down");
	f.click("#controller-device", window);
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements("#controller-device", window).at(0).at("attributes").value("value", "") == "Synth"; }));
	CHECK(f.text("#visible-controllers > [value=\"74\"]", window) == "Filter Cutoff (CC 74)");
	f.click("#visible-controllers > [value=\"74\"]", window);
	CHECK(field().empty());
	f.click("#controller-name", window);
	f.app.ui().text(window, "Brightness");
	REQUIRE(f.app.waitUntil(
		[&] { return f.text("#visible-controllers > [value=\"74\"]", window) == "Brightness (CC 74)"; }));
	f.click("#controllers-ok", window);
	REQUIRE(f.app.waitUntil([&] { return !open(); }));
	CHECK(names() == Json{{"controller", {{"74", "Filter Cutoff"}}}});
	CHECK(devices().at("Synth").at("controllerNames") == Json{{"controller", {{"74", "Brightness"}}}});

	// Reset takes it away again.
	openDialog();
	CHECK(f.text("#visible-controllers > [value=\"74\"]", window) == "Filter Cutoff (CC 74)");
	f.click("#visible-controllers > [value=\"74\"]", window);
	CHECK(field() == "Filter Cutoff");
	f.click("#controller-name-reset", window);
	REQUIRE(f.app.waitUntil([&] { return f.text("#visible-controllers > [value=\"74\"]", window) == "CC 74"; }));
	f.click("#controllers-ok", window);
	REQUIRE(f.app.waitUntil([&] { return !open(); }));
	CHECK(names().empty());
	CHECK(devices().at("Synth").at("controllerNames") == Json{{"controller", {{"74", "Brightness"}}}});
}

TEST_CASE("the MIDI Controller Setup keeps naming a controller after Add or Remove moves it to the other list", "[ui]")
{
	Fixture f;
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId window = f.app.appUi().editorWindowId();
	f.app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", Json::array()}});
	f.click("#controller-lane-setup", window);
	const std::string item = "#controller-setup-menu #controller-available";
	REQUIRE(f.app.waitUntil([&] { return f.elements(item, window).at(0).at("visible") == true; }));
	f.click(item, window);
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#controller-setup-dialog", window).empty(); }));

	f.click("#visible-controllers > [value=\"74\"]", window);
	f.click("#controllers-remove", window);
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#hidden-controllers > [value=\"74\"]", window).empty(); }));
	// The moved row is still the one the Name field edits, in the list it moved to.
	f.click("#controller-name", window);
	f.app.ui().text(window, "Filter Cutoff");
	REQUIRE(f.app.waitUntil(
		[&] { return f.text("#hidden-controllers > [value=\"74\"]", window) == "Filter Cutoff (CC 74)"; }));
	CHECK(f.elements("#hidden-controllers", window).at(0).at("attributes").value("value", "") == "74");
	CHECK(f.elements("#visible-controllers > [value=\"74\"]", window).empty());
}

TEST_CASE("a name with markup characters shows as typed in the MIDI Controller Setup and the inspector", "[ui]")
{
	Fixture f;
	const std::string typed = "Filter <Cutoff> & Mix";
	f.name(74, typed);

	f.app.appUi().showProject();
	f.app.appUi().docking().open("inspector");
	f.app.appUi().trackList()->select({f.track});
	const std::string row = ".inspector [section=noteExpression] [expression=\"84\"] .expression-name";
	REQUIRE(f.app.waitUntil([&] { return f.text(row) == typed + " (CC 74)"; }));

	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId window = f.app.appUi().editorWindowId();
	f.app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", Json::array()}});
	f.click("#controller-lane-setup", window);
	const std::string item = "#controller-setup-menu #controller-available";
	REQUIRE(f.app.waitUntil([&] { return f.elements(item, window).at(0).at("visible") == true; }));
	f.click(item, window);
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#controller-setup-dialog", window).empty(); }));
	CHECK(f.text("#visible-controllers > [value=\"74\"]", window) == typed + " (CC 74)");
	// The search matches the text as typed.
	f.click("#controller-search", window);
	f.app.ui().text(window, "<cutoff>");
	REQUIRE(
		f.app.waitUntil([&] { return f.text("#visible-controllers > [value=\"74\"]", window) == typed + " (CC 74)"; }));
	CHECK(f.elements("#visible-controllers > [value=\"1\"]", window).empty());
}

TEST_CASE("the MIDI Controller Setup has no untranslated text in pseudo mode", "[ui]")
{
	Fixture f(true);
	f.app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", Json::array({1})}});
	f.app.call("settings.set",
		{{"key", "ui.parameterControllers"},
			{"value", {{"registered", Json::array({0})}, {"assignable", Json::array()}}}});
	f.name(74, "Filter <Cutoff>");
	f.app.call("midiController.setName", {{"kind", "registered"}, {"number", 0}, {"name", "Expression"}});
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part})}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId window = f.app.appUi().editorWindowId();
	f.click("#controller-lane-setup", window);
	const std::string item = "#controller-setup-menu #controller-available";
	REQUIRE(f.app.waitUntil([&] { return f.elements(item, window).at(0).at("visible") == true; }));
	f.click(item, window);
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#controller-setup-dialog", window).empty(); }));

	const auto audit = [&]
	{
		const Json elements = f.app.ui().dom(window, "#controller-setup-dialog", 64).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements[0].dump());
		CHECK(test::translatedTree(elements[0]));
	};
	audit();
	// The tree's folders that Lua builds are translated, while the controller labels stay user data.
	CHECK(f.text(R"(#hidden-controllers > [value="kind:cc"])", window) == ui::pseudoLocalize("Control Changes (CC)"));
	CHECK(f.text(R"(#visible-controllers > [value="kind:registered"])", window) ==
		ui::pseudoLocalize("Registered Controllers (RPN)"));
	CHECK(f.text(R"(#hidden-controllers > [value="kind:assignable"])", window) ==
		ui::pseudoLocalize("Assignable Controllers (NRPN)"));
	CHECK(test::translated(f.text(R"(#visible-controllers > [value="bank:registered:0"])", window)));
	CHECK(!test::translated(f.text(R"(#hidden-controllers > [value="1"])", window)));
	// Opening a bank adds its controllers as user data too, and Expand All and Collapse All keep it so.
	f.click("#controllers-collapse", window);
	f.click(R"(#hidden-controllers > [value="kind:registered"] .tree-toggle)", window);
	f.click(R"(#hidden-controllers > [value="bank:registered:0"] .tree-toggle)", window);
	REQUIRE(f.app.waitUntil(
		[&] { return !f.elements(R"(#hidden-controllers > [value="registered:1"])", window).empty(); }));
	audit();
	f.click("#controllers-collapse", window);
	audit();
	f.click("#controllers-expand", window);
	audit();
}
