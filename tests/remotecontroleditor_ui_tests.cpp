// SPDX-License-Identifier: GPL-3.0-or-later
// The Remote Control Editor window (#194, docs/features/remote-control-editor.md, reference manual pp. 1083-1087),
// which a plug-in panel's context menu opens: the layout section with its cells, page by page, the inspector that
// edits the selected cell, the toolbar and the status bar, driven with ui::Automation as MCP's UI tools drive it.
// tests/remotecontroleditor_tests.cpp checks the engine's side.
#include "testutils/heldjob.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/keycommands.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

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

	std::string text(test::UiApp& app, Window window, const std::string& selector)
	{
		return element(app, window, selector).value("text", std::string());
	}

	bool has(const Json& element, const std::string& name)
	{
		const Json names = element.value("classes", Json::array());
		return std::find(names.begin(), names.end(), name) != names.end();
	}

	bool disabled(test::UiApp& app, Window window, const std::string& selector)
	{
		return element(app, window, selector).value("attributes", Json::object()).contains("disabled");
	}

	bool checked(test::UiApp& app, Window window, const std::string& selector)
	{
		return element(app, window, selector).value("attributes", Json::object()).contains("checked");
	}

	void click(
		test::UiApp& app, Window window, const std::string& selector, ui::MouseButton button = ui::MouseButton::Left)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, button, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Types text into a field and leaves it, which is what a change of the field is.
	void type(test::UiApp& app, Window window, const std::string& selector, const std::string& typed)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		app.ui().key(window, "Mod+A");
		app.ui().text(window, typed);
		app.ui().key(window, "Enter");
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Chooses one of a drop-down list's options, as a user does with the keyboard.
	void choose(test::UiApp& app, Window window, const std::string& selector, const std::string& value)
	{
		const Json choices = test::selectOptions(app, selector, window);
		size_t wanted = choices.size();
		size_t current = 0;
		for (size_t i = 0; i < choices.size(); ++i)
		{
			if (choices.at(i).at("value") == value)
				wanted = i;
			if (choices.at(i).at("selected").get<bool>())
				current = i;
		}
		REQUIRE(wanted < choices.size());
		click(app, window, selector);
		while (current < wanted)
		{
			app.ui().key(window, "Down");
			++current;
		}
		while (current > wanted)
		{
			app.ui().key(window, "Up");
			--current;
		}
		app.ui().key(window, "Enter");
		app.shell().step(std::chrono::milliseconds(0));
	}

	struct Editor
	{
		Window window;        // the editor's window
		Window settings;      // the channel settings window the editor was opened from
		uint64_t track = 0;   // the track whose plug-in the editor shows
		uint64_t channel = 0; // its channel
		uint64_t slot = 0;    // the plug-in's insert slot
	};

	// Adds an audio track with plugin in its first insert and opens the track's channel settings window.
	Editor addTrack(test::UiApp& app, const std::string& plugin)
	{
		Editor editor;
		app.setDpRatio(1.0F);
		app.appUi().showProject();
		const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Vox"}});
		editor.track = added.at("track").at("id").get<uint64_t>();
		editor.channel = added.at("channel").at("id").get<uint64_t>();
		editor.slot = app.call("plugin.insert", {{"channel", editor.channel}, {"plugin", plugin}})
						  .at("slot")
						  .at("id")
						  .get<uint64_t>();
		REQUIRE(app.appUi().openChannelSettings(editor.track) != nullptr);
		editor.settings = app.appUi().channelSettingsWindow();
		return editor;
	}

	// The channel settings window's insert rack row of a slot.
	std::string insertRow(uint64_t channel, int slot)
	{
		return ".mixer-channel[channel=" + std::to_string(channel) +
			"] [section=inserts] .insert[slot=" + std::to_string(slot) + "]";
	}

	// The control of one of the plug-in's parameters in that row's panel.
	std::string panelControl(uint64_t channel, int slot, uint32_t parameter)
	{
		return insertRow(channel, slot) + " valuefield[control=inserts-" + std::to_string(slot) + "-parameter-" +
			std::to_string(parameter) + "]";
	}

	// Moves a parameter's control in the plug-in panel by one step, as a user does in the channel settings window
	// that the editor was opened from, which touches the parameter.
	void movePanelControl(test::UiApp& app, const Editor& editor, uint32_t parameter)
	{
		const std::string row = insertRow(editor.channel, 0);
		if (!has(element(app, editor.settings, row), "open"))
			click(app, editor.settings, row + " .insert-name");
		REQUIRE(app.waitUntil([&] { return has(element(app, editor.settings, row), "open"); }));
		const std::string control = panelControl(editor.channel, 0, parameter);
		REQUIRE(app.waitUntil([&] { return elements(app, editor.settings, control).size() == 1; }));
		app.ui().wheel(editor.settings, {control, 0, std::nullopt}, 0.0F, -1.0F);
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Chooses Remote Control Editor in a slot's context menu, as a user does, and waits until the editor shows the
	// plug-in called name, which the slot stored.
	Window openEditor(test::UiApp& app, Editor& editor, int slotIndex, const std::string& name)
	{
		const std::string row = insertRow(editor.channel, slotIndex);
		REQUIRE(app.waitUntil([&] { return elements(app, editor.settings, row).size() == 1; }));
		click(app, editor.settings, row + " .insert-name", ui::MouseButton::Right);
		REQUIRE(app.waitUntil([&] { return elements(app, editor.settings, "#mixer-insert-menu.open").size() == 1; }));
		click(app, editor.settings, "#mixer-insert-menu .insert-menu-remote-editor");
		REQUIRE(app.waitUntil([&] { return app.appUi().remoteControlEditorWindow() != 0; }));
		editor.window = app.appUi().remoteControlEditorWindow();
		REQUIRE(app.waitUntil([&] { return text(app, editor.window, "#remote-plugin") == name; }));
		REQUIRE(app.waitUntil([&] { return !elements(app, editor.window, "#remote-cells .remote-cell").empty(); }));
		return editor.window;
	}

	Editor open(
		test::UiApp& app, const std::string& plugin = "builtin:gainPan", const std::string& name = "Gain and pan")
	{
		Editor editor = addTrack(app, plugin);
		openEditor(app, editor, 0, name);
		return editor;
	}

	// The layouts the engine has saved for the editor's plug-in.
	Json saved(test::UiApp& app, const Editor& editor)
	{
		return app.call("remoteControlEditor.get", {{"slot", editor.slot}}).at("layouts");
	}

	// The selector of a cell of the page that the editor shows.
	std::string cellAt(int cell)
	{
		return "#remote-cells .remote-cell[cell=" + std::to_string(cell) + "]";
	}

	// The cell that the layout section shows as the inspector's, or -1.
	int selectedCell(test::UiApp& app, Window window)
	{
		const Json cells = elements(app, window, "#remote-cells .remote-cell");
		for (size_t index = 0; index < cells.size(); ++index)
			if (has(cells.at(index), "selected"))
				return static_cast<int>(index);
		return -1;
	}

	// How many cells the layout section shows in one row, which are the cells that the cursor keys' Up and Down move
	// by.
	int rowLength(test::UiApp& app, Window window)
	{
		const Json cells = elements(app, window, "#remote-cells .remote-cell");
		int row = 0;
		for (const Json& cell : cells)
		{
			if (row != 0 && cell.at("box").at("y") != cells.at(0).at("box").at("y"))
				break;
			++row;
		}
		return std::max(row, 1);
	}

	// Drags the cell from onto the cell to, holding the modifiers.
	void dragCell(test::UiApp& app, Window window, int from, int to, const std::vector<std::string>& modifiers = {})
	{
		app.ui().drag(window, {cellAt(from), 0, std::nullopt}, {cellAt(to), 0, std::nullopt}, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Moves the mouse twice inside the element, at points of it away from its centre, which are no entry into it.
	void moveInside(test::UiApp& app, Window window, const std::string& selector)
	{
		app.shell().step(std::chrono::milliseconds(0)); // the layout of the page that a turn showed
		const Json box = element(app, window, selector).at("box");
		const int left = box.at("x").get<int>() + 2;
		const int middle = box.at("y").get<int>() + (box.at("height").get<int>() / 2);
		const int right = box.at("x").get<int>() + box.at("width").get<int>() - 3;
		app.ui().move(window, {"", 0, ui::Point{left, middle}});
		app.ui().move(window, {"", 0, ui::Point{right, middle}});
		app.shell().step(std::chrono::milliseconds(0));
	}

	std::string optionText(test::UiApp& app, Window window, const std::string& selector, const std::string& value)
	{
		for (const Json& option : test::selectOptions(app, selector, window))
			if (option.at("value") == value)
				return option.at("text").get<std::string>();
		return {};
	}

	std::string selected(test::UiApp& app, Window window, const std::string& selector)
	{
		for (const Json& option : test::selectOptions(app, selector, window))
			if (option.at("selected").get<bool>())
				return option.at("text").get<std::string>();
		return {};
	}

	// A switch of a cell in the Cell Layout Configuration, which turns it on and off.
	std::string configSwitch(int cell, int index)
	{
		return "#remote-cell-switches .remote-config-cell[cell=" + std::to_string(cell) +
			"] .remote-config-switch[switch=" + std::to_string(index) + "]";
	}

	// Whether the Cell Layout Configuration shows.
	bool configuring(test::UiApp& app, Window window)
	{
		return !has(element(app, window, "#remote-cell-configuration"), "hidden");
	}

	Json control(const Json& parameter, const char* type)
	{
		return {{"parameter", parameter}, {"type", type}, {"invert", false}, {"hideWhenInactive", false}};
	}

	// A parameter that a plug-in reports, as plugin.parameters takes it: the editor lists the ones that aren't hidden,
	// and a hidden one keeps its assignment.
	Json reported(uint32_t id, const std::string& name, bool hidden = false)
	{
		return {{"id", id}, {"name", name}, {"module", ""}, {"unit", ""}, {"minimum", 0.0}, {"maximum", 1.0},
			{"default", 0.0}, {"stepCount", 0}, {"stepped", false}, {"automatable", true}, {"hidden", hidden},
			{"readOnly", false}, {"value", 0.5}};
	}

	// Makes the plug-in of the editor's slot report these parameters and no other of its own.
	void report(test::UiApp& app, const Editor& editor, const Json& parameters)
	{
		app.call("plugin.parameters", {{"slots", Json::array({{{"slot", editor.slot}, {"parameters", parameters}}})}});
	}

	Json cell(const std::string& label, const Json& knob, const Json& switches = Json::array())
	{
		return {{"label", {{"long", label}, {"short", ""}, {"tiny", ""}}}, {"knob", knob}, {"switches", switches}};
	}

	// A one-page Mackie Control layout with two cells, the first of which has two switches.
	Json layout(const Json& first, const Json& second)
	{
		return Json::array(
			{{{"hardware", "mackieControl"}, {"pages", Json::array({{{"cells", Json::array({first, second})}}})}}});
	}
}

TEST_CASE("the Remote Control Editor opens from a plug-in's context menu with its factory layout", "[ui]")
{
	test::UiApp app;
	const Editor editor = open(app, "builtin:eq", "Parametric EQ");
	const Window window = editor.window;

	// The plug-in and the layout that the editor shows.
	CHECK(text(app, window, "#remote-plugin") == "Parametric EQ");
	CHECK(selected(app, window, "#remote-layouts") == "Mackie Control");
	CHECK(optionText(app, window, "#remote-layouts", "mackieControl") == "Mackie Control");

	// The factory layout's first page: 8 cells, the plug-in's first 8 parameters in order.
	CHECK(elements(app, window, "#remote-cells .remote-cell").size() == 8);
	CHECK(text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-label") == "Output");
	CHECK(text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-parameter") == "Output");
	CHECK(text(app, window, "#remote-cells .remote-cell[cell=7] .remote-cell-parameter") == "Band 2 on");

	// The plug-in's parameters are 5 pages of 8.
	CHECK(text(app, window, "#remote-page") == "Page 1 of 5");
	click(app, window, "#remote-page-next");
	CHECK(text(app, window, "#remote-page") == "Page 2 of 5");
	REQUIRE(app.waitUntil([&]
		{ return text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-parameter") == "Band 2 type"; }));
	click(app, window, "#remote-page-previous");
	REQUIRE(app.waitUntil(
		[&] { return text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-parameter") == "Output"; }));
	CHECK(text(app, window, "#remote-page") == "Page 1 of 5");

	// The first cell is the one the inspector shows, with its label and its knob's assignment.
	CHECK(has(element(app, window, "#remote-cells .remote-cell[cell=0]"), "selected"));
	CHECK(element(app, window, "#remote-label-long").at("value") == "Output");
	CHECK(element(app, window, "#remote-label-short").at("value") == "");
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "0");
	CHECK(element(app, window, "#remote-knob-type").at("value") == "standard");
	CHECK_FALSE(checked(app, window, "#remote-knob-invert"));
	CHECK_FALSE(checked(app, window, "#remote-knob-hide"));
	CHECK(elements(app, window, "#remote-switches .remote-switch").empty());

	// Nothing changed yet, so Apply Current Layout has nothing to save.
	CHECK(disabled(app, window, "#remote-apply"));
}

TEST_CASE("the Remote Control Editor's inspector assigns a parameter and its control and saves them on Apply", "[ui]")
{
	test::UiApp app;
	Editor editor = open(app);
	const Window window = editor.window;

	// The empty third cell of a one-page layout takes the plug-in's Pan.
	click(app, window, "#remote-cells .remote-cell[cell=2]");
	CHECK(has(element(app, window, "#remote-cells .remote-cell[cell=2]"), "selected"));
	CHECK_FALSE(has(element(app, window, "#remote-cells .remote-cell[cell=0]"), "selected"));
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "");
	choose(app, window, "#remote-knob-parameter", "1");
	REQUIRE(app.waitUntil(
		[&] { return text(app, window, "#remote-cells .remote-cell[cell=2] .remote-cell-parameter") == "Pan"; }));
	choose(app, window, "#remote-knob-type", "ledRing");
	type(app, window, "#remote-label-long", "Balance");
	type(app, window, "#remote-label-short", "Bal");
	type(app, window, "#remote-label-tiny", "Bal");
	click(app, window, "#remote-knob-invert");
	click(app, window, "#remote-knob-hide");
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));
	REQUIRE(app.waitUntil(
		[&] { return text(app, window, "#remote-cells .remote-cell[cell=2] .remote-cell-label") == "Balance"; }));

	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil([&] { return saved(app, editor).size() == 1; }));
	const Json edited = saved(app, editor).at(0).at("pages").at(0).at("cells").at(2);
	CHECK(edited.at("label") == Json{{"long", "Balance"}, {"short", "Bal"}, {"tiny", "Bal"}});
	CHECK(
		edited.at("knob") == Json{{"parameter", 1}, {"type", "ledRing"}, {"invert", true}, {"hideWhenInactive", true}});
	REQUIRE(app.waitUntil([&] { return disabled(app, window, "#remote-apply"); }));
}

TEST_CASE("the Remote Control Editor's toolbar removes all assignments and goes back to the factory layout", "[ui]")
{
	test::UiApp app;
	Editor editor = open(app);
	const Window window = editor.window;

	// Remove All Assignments keeps the labels and clears every parameter, also of a cell's switches.
	click(app, window, "#remote-remove");
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));
	CHECK(text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-label") == "Gain");
	REQUIRE(app.waitUntil(
		[&] { return text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-parameter").empty(); }));
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil([&] { return saved(app, editor).size() == 1; }));
	const Json layouts = saved(app, editor);
	for (const Json& each : layouts.at(0).at("pages").at(0).at("cells"))
	{
		CHECK(each.at("knob").at("parameter").is_null());
		for (const Json& one : each.at("switches"))
			CHECK(one.at("parameter").is_null());
	}

	// Get Default Factory Layout brings the plug-in's parameters back, and Apply saves them.
	click(app, window, "#remote-factory");
	REQUIRE(app.waitUntil(
		[&] { return text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-parameter") == "Gain"; }));
	CHECK(text(app, window, "#remote-cells .remote-cell[cell=1] .remote-cell-parameter") == "Pan");
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json layouts = saved(app, editor);
			return !layouts.empty() &&
				layouts.at(0).at("pages").at(0).at("cells").at(1).at("knob").at("parameter") == 1;
		}));
}

TEST_CASE("the Remote Control Editor keeps the factory layout that is chosen while an Apply is on its way", "[ui]")
{
	test::UiApp app;
	Editor editor = open(app);
	const Window window = editor.window;
	click(app, window, "#remote-remove");
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));

	// The engine saves the layout without assignments, and tells every client so, only after the user went back to the
	// factory layout, which is what the editor showed before.
	test::whileCommandsHeld(app.engine(),
		[&]
		{
			click(app, window, "#remote-apply");
			click(app, window, "#remote-factory");
		});
	REQUIRE(app.waitUntil([&] { return saved(app, editor).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));
	saved(app, editor); // comes after a query that the editor may have made meanwhile
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-parameter") == "Gain");
	CHECK_FALSE(disabled(app, window, "#remote-apply"));
}

TEST_CASE("the Remote Control Editor shows the last of two layouts that another client saves in a row", "[ui]")
{
	test::UiApp app;
	Editor editor = open(app);
	const Window window = editor.window;
	const auto save = [&](const std::string& label)
	{
		app.call("remoteControlEditor.set",
			{{"slot", editor.slot},
				{"layouts", layout(cell(label, control(0, "standard")), cell("Pan", control(1, "standard")))}});
	};

	// One step brings the first layout, whose new drop-down lists send events of their own, and the news of the second,
	// which the editor then reads.
	save("First");
	app.shell().step(std::chrono::milliseconds(0));
	save("Second");
	test::whileCommandsHeld(app.engine(), [&] { app.shell().step(std::chrono::milliseconds(0)); });
	CHECK(app.waitUntil(
		[&] { return text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-label") == "Second"; }));
}

TEST_CASE("the Remote Control Editor edits the switches of a saved layout's cell", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// A layout whose first cell has two switches, which the Cell Layout Configuration makes.
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot},
			{"layouts",
				layout(cell("Gain", control(0, "standard"),
						   Json::array({control(1, "momentary"), control(Json(nullptr), "smartSwitch")})),
					cell("Pan", control(1, "standard")))}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;

	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-switches .remote-switch").size() == 2; }));
	CHECK(element(app, window, ".remote-switch[switch=0] .remote-switch-parameter").at("value") == "1");
	CHECK(element(app, window, ".remote-switch[switch=0] .remote-switch-type").at("value") == "momentary");
	CHECK(element(app, window, ".remote-switch[switch=1] .remote-switch-parameter").at("value") == "");

	// The second switch takes a parameter and a style of its own.
	choose(app, window, ".remote-switch[switch=1] .remote-switch-parameter", "0");
	choose(app, window, ".remote-switch[switch=1] .remote-switch-type", "increasingStepwiseCycle");
	click(app, window, ".remote-switch[switch=1] .remote-switch-invert");
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil([&] { return saved(app, editor).size() == 1; }));
	CHECK(saved(app, editor).at(0).at("pages").at(0).at("cells").at(0).at("switches").at(1) ==
		Json{{"parameter", 0}, {"type", "increasingStepwiseCycle"}, {"invert", true}, {"hideWhenInactive", false}});
}

TEST_CASE("the Remote Control Editor shows another plug-in in the window it has", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	app.call("plugin.insert", {{"channel", editor.channel}, {"plugin", "builtin:impulse"}});
	const Window window = openEditor(app, editor, 0, "Gain and pan");
	CHECK(text(app, window, "#remote-plugin") == "Gain and pan");

	// The context menu of the second slot shows that plug-in in the same window.
	editor.slot = app.call("plugin.list", {{"channel", editor.channel}}).at("slots").at(1).at("id").get<uint64_t>();
	openEditor(app, editor, 1, "Impulse generator");
	CHECK(editor.window == window);
	CHECK(text(app, window, "#remote-plugin") == "Impulse generator");
	REQUIRE(app.waitUntil(
		[&] { return text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-label") == "Interval"; }));
	// The layouts are the new plug-in's, so nothing of the other one is left to save.
	CHECK(disabled(app, window, "#remote-apply"));
}

TEST_CASE("the Remote Control Editor keeps the assignment of a parameter that the plug-in doesn't have now", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// A layout of the plug-in's own parameters, which one of its knobs and one of its switches assign.
	report(app, editor, Json::array({reported(100, "Extra"), reported(101, "Extra switch")}));
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot},
			{"layouts",
				layout(cell("Extra", control(100, "standard"), Json::array({control(101, "momentary")})),
					cell("Pan", control(1, "standard")))}});
	// The plug-in hides both, as one that doesn't have them at the moment does, and the saved layout keeps them.
	report(app, editor, Json::array({reported(100, "Extra", true), reported(101, "Extra switch", true)}));
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;

	// The cell shows Not Available instead of losing the assignment that it can't list.
	CHECK(text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-parameter") == "Not Available");
	CHECK(selected(app, window, "#remote-knob-parameter") == "Not Available");
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "100");
	CHECK(selected(app, window, ".remote-switch[switch=0] .remote-switch-parameter") == "Not Available");
	CHECK(element(app, window, ".remote-switch[switch=0] .remote-switch-parameter").at("value") == "101");

	// Nothing changed yet, so the assignment is where the plug-in saved it.
	CHECK(disabled(app, window, "#remote-apply"));
	REQUIRE(saved(app, editor).at(0).at("pages").at(0).at("cells").at(0).at("knob").at("parameter") == 100);

	// A new label, and Apply saves the assignment again.
	type(app, window, "#remote-label-long", "Hidden");
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil([&] { return disabled(app, window, "#remote-apply"); }));
	const Json kept = saved(app, editor).at(0).at("pages").at(0).at("cells").at(0);
	CHECK(kept.at("label").at("long") == "Hidden");
	CHECK(kept.at("knob").at("parameter") == 100);
	CHECK(kept.at("switches").at(0).at("parameter") == 101);
	CHECK(text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-parameter") == "Not Available");
}

TEST_CASE("the Remote Control Editor keeps the changes of an Apply that the engine refuses", "[ui]")
{
	test::UiApp app;
	Editor editor = open(app);
	const Window window = editor.window;

	type(app, window, "#remote-label-long", "Balance");
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));
	// The slot goes while the window is open: Apply cannot save to it.
	app.call("plugin.remove", {{"slot", editor.slot}});
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-status").find("no slot") != std::string::npos; }));

	// The copy stays with the label in it, and Apply stays on to save it once the slot is back.
	CHECK(text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-label") == "Balance");
	CHECK(element(app, window, "#remote-label-long").at("value") == "Balance");
	CHECK_FALSE(disabled(app, window, "#remote-apply"));

	// The help of the element under the mouse doesn't replace the message: the next action does.
	app.ui().move(window, {"#remote-remove", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text(app, window, "#remote-status").find("no slot") != std::string::npos);
	click(app, window, "#remote-cells .remote-cell[cell=1]");
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-status").find("no slot") == std::string::npos; }));
	CHECK_FALSE(disabled(app, window, "#remote-apply"));
}

TEST_CASE("the Remote Control Editor drops a refusal's message when it shows another plug-in", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	app.call("plugin.insert", {{"channel", editor.channel}, {"plugin", "builtin:impulse"}});
	const Window window = openEditor(app, editor, 0, "Gain and pan");

	type(app, window, "#remote-label-long", "Balance");
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));
	// The slot goes while the window is open, so Apply cannot save to it and its message shows.
	app.call("plugin.remove", {{"slot", editor.slot}});
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-status").find("no slot") != std::string::npos; }));

	// The entry of the plug-in that is left shows it in that window: the message was about the other plug-in, so the
	// help of the elements under the mouse shows again without a click in the window.
	editor.slot = app.call("plugin.list", {{"channel", editor.channel}}).at("slots").at(0).at("id").get<uint64_t>();
	openEditor(app, editor, 0, "Impulse generator");
	CHECK(editor.window == window);
	CHECK(text(app, window, "#remote-plugin") == "Impulse generator");
	CHECK(text(app, window, "#remote-status").find("no slot") == std::string::npos);
	app.ui().move(window, {"#remote-remove", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&]
		{
			return text(app, window, "#remote-status") ==
				"Removes every parameter assignment of the layout and keeps the labels. Apply Current Layout saves it.";
		}));
}

TEST_CASE("the Remote Control Editor's window of a slot that is chosen again keeps the changes in it", "[ui]")
{
	test::UiApp app;
	Editor editor = open(app);
	const Window window = editor.window;

	type(app, window, "#remote-label-long", "Balance");
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));

	// Remote Control Editor again for the same slot brings the window to the front: it reads no layouts again, which
	// would drop the label that isn't saved yet.
	openEditor(app, editor, 0, "Gain and pan");
	CHECK(editor.window == window);
	CHECK(element(app, window, "#remote-label-long").at("value") == "Balance");
	CHECK(text(app, window, "#remote-cells .remote-cell[cell=0] .remote-cell-label") == "Balance");
	CHECK_FALSE(disabled(app, window, "#remote-apply"));
}

TEST_CASE("the Remote Control Editor's window goes with the project that it was opened in", "[ui]")
{
	test::UiApp app;
	const ui::WindowId window = open(app).window.value_or(0);
	REQUIRE(window != 0);
	REQUIRE(app.shell().find(window) != nullptr);

	// Ids start again in every project, so the window's slot may hold another plug-in now.
	app.call("project.new");
	REQUIRE(app.waitUntil([&] { return app.shell().find(window) == nullptr; }));
	CHECK(app.appUi().remoteControlEditor() == nullptr);
}

TEST_CASE("the Remote Control Editor's status bar shows what the control under the mouse does", "[ui]")
{
	test::UiApp app;
	const Editor editor = open(app);
	const Window window = editor.window;

	app.ui().move(window, {"#remote-remove", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&]
		{
			return text(app, window, "#remote-status") ==
				"Removes every parameter assignment of the layout and keeps the labels. Apply Current Layout saves it.";
		}));
}

TEST_CASE("the Remote Control Editor has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	Editor editor = addTrack(app, "builtin:gainPan");
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot},
			{"layouts",
				layout(cell("Gain", control(0, "standard"), Json::array({control(1, "momentary")})),
					cell("Pan", control(1, "standard")))}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;
	app.shell().step(std::chrono::milliseconds(0));

	const auto audited = [&app, window]
	{
		for (const char* part : {"#remote-editor .remote-header", "#remote-cells", "#remote-inspector",
				 "#remote-editor .remote-pages", "#remote-status", "#remote-inspection", "#remote-cell-configuration"})
		{
			const Json found = app.ui().dom(window, part, 32).at("elements");
			REQUIRE(found.size() <= 1);
			for (const Json& each : found)
			{
				INFO(part);
				INFO(each.dump());
				CHECK(test::translatedTree(each));
			}
		}
	};
	audited();

	// The Cell Layout Configuration's controls come from the string table too.
	click(app, window, "#remote-cell-layout");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, "#remote-cell-configuration"), "hidden"); }));
	audited();
	click(app, window, "#remote-cell-layout");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#remote-cell-configuration"), "hidden"); }));

	// The Assignment Inspection View's pages come from the string table too.
	click(app, window, "#remote-inspect");
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "#remote-inspection .remote-inspected-page").empty(); }));
	audited();
}

TEST_CASE("the Remote Control Editor adds and removes the pages of a layout", "[ui]")
{
	test::UiApp app;
	Editor editor = open(app);
	const Window window = editor.window;

	// The plug-in's factory layout has one page, so Remove Current Page has nothing to remove.
	CHECK(text(app, window, "#remote-page") == "Page 1 of 1");
	CHECK(disabled(app, window, "#remote-page-remove"));
	CHECK_FALSE(disabled(app, window, "#remote-page-add"));

	// Add New Page appends a page of empty cells, which the editor then shows.
	click(app, window, "#remote-page-add");
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 2 of 2"; }));
	CHECK(elements(app, window, "#remote-cells .remote-cell").size() == 8);
	CHECK(text(app, window, cellAt(0) + " .remote-cell-label").empty());
	CHECK(text(app, window, cellAt(0) + " .remote-cell-parameter").empty());
	CHECK(has(element(app, window, cellAt(0)), "selected"));
	CHECK_FALSE(disabled(app, window, "#remote-page-remove"));
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));

	// Apply Current Layout saves both pages, the new one without parameters.
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil([&] { return saved(app, editor).size() == 1; }));
	const Json pages = saved(app, editor).at(0).at("pages");
	REQUIRE(pages.size() == 2);
	REQUIRE(pages.at(1).at("cells").size() == 8);
	for (const Json& each : pages.at(1).at("cells"))
		CHECK(each.at("knob").at("parameter").is_null());

	// Remove Current Page takes the page that the editor shows away, and it shows the last page that is left.
	click(app, window, "#remote-page-remove");
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 1 of 1"; }));
	CHECK(disabled(app, window, "#remote-page-remove"));
	CHECK(text(app, window, cellAt(0) + " .remote-cell-parameter") == "Gain");
}

TEST_CASE("the Remote Control Editor adds no page beyond the 32 that a layout has", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// A layout of 32 pages, the schema's limit, with two cells each.
	const Json two = Json::array({cell("Gain", control(0, "standard")), cell("Pan", control(1, "standard"))});
	Json pages = Json::array();
	for (int page = 0; page < 32; ++page)
		pages.push_back(Json{{"cells", two}});
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot}, {"layouts", Json::array({{{"hardware", "mackieControl"}, {"pages", pages}}})}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;

	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 1 of 32"; }));
	CHECK(disabled(app, window, "#remote-page-add"));
	CHECK_FALSE(disabled(app, window, "#remote-page-remove"));

	// A page that the editor adds has as many cells as the pages of the layout have.
	click(app, window, "#remote-page-remove");
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 1 of 31"; }));
	CHECK_FALSE(disabled(app, window, "#remote-page-add"));
	click(app, window, "#remote-page-add");
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 32 of 32"; }));
	CHECK(elements(app, window, "#remote-cells .remote-cell").size() == 2);
	CHECK(text(app, window, cellAt(0) + " .remote-cell-parameter").empty());
	CHECK(disabled(app, window, "#remote-page-add"));
}

TEST_CASE("the Remote Control Editor's cursor keys move the selected cell", "[ui]")
{
	test::UiApp app;
	const Editor editor = open(app);
	const Window window = editor.window;
	click(app, window, cellAt(0));
	REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == 0; }));

	// Right and Left step from cell to cell, and the inspector follows the cell that they select.
	app.ui().key(window, "Right");
	REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == 1; }));
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "1");
	app.ui().key(window, "Left");
	REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == 0; }));
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "0");

	// The page's first and last cell are where Left and Right stop, and Home and End go to them.
	app.ui().key(window, "Left");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(selectedCell(app, window) == 0);
	app.ui().key(window, "End");
	REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == 7; }));
	app.ui().key(window, "Right");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(selectedCell(app, window) == 7);
	app.ui().key(window, "Home");
	REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == 0; }));

	// Down and Up move the selection a row of the cells that the layout shows.
	const int row = rowLength(app, window);
	app.ui().key(window, "Down");
	REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == (row < 8 ? row : 0); }));
	if (row < 8)
	{
		app.ui().key(window, "Up");
		REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == 0; }));
	}

	// A check box of the inspector has the focus after a click on it, and it types nothing: the cursor keys move the
	// selection as they do anywhere else in the window.
	click(app, window, "#remote-knob-invert");
	REQUIRE(app.waitUntil([&] { return checked(app, window, "#remote-knob-invert"); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#remote-knob-invert");
			return found.size() == 1 && found.at(0).at("pseudoClasses").dump().find("focus") != std::string::npos;
		}));
	app.ui().key(window, "Right");
	REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == 1; }));
	CHECK_FALSE(checked(app, window, "#remote-knob-invert")); // the next cell's knob is not inverted
}

TEST_CASE("the Remote Control Editor moves, copies and swaps cells with a drag", "[ui]")
{
	test::UiApp app;
	Editor editor = open(app);
	const Window window = editor.window;

	// A drag onto an empty cell moves the cell there, and shows where it would go while the mouse is over it.
	app.ui().press(window, {cellAt(0), 0, std::nullopt}, ui::MouseButton::Left);
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().move(window, {cellAt(2), 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return has(element(app, window, cellAt(2)), "drop-target"); }));
	CHECK(has(element(app, window, cellAt(0)), "dragging"));
	app.ui().release(window, {cellAt(2), 0, std::nullopt}, ui::MouseButton::Left);
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(2) + " .remote-cell-parameter") == "Gain"; }));
	CHECK(text(app, window, cellAt(2) + " .remote-cell-label") == "Gain");
	CHECK(text(app, window, cellAt(0) + " .remote-cell-parameter").empty());
	CHECK(text(app, window, cellAt(0) + " .remote-cell-label").empty());
	CHECK_FALSE(has(element(app, window, cellAt(2)), "drop-target"));
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));

	// The selection follows the cell that the drag moved, so that the inspector shows what the user just moved.
	REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == 2; }));
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "0");

	// Alt copies a cell to another, which keeps its own assignment.
	dragCell(app, window, 1, 3, {"alt"});
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(3) + " .remote-cell-parameter") == "Pan"; }));
	CHECK(text(app, window, cellAt(1) + " .remote-cell-parameter") == "Pan");

	// Ctrl swaps the contents of two cells.
	dragCell(app, window, 2, 3, {"ctrl"});
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(2) + " .remote-cell-parameter") == "Pan"; }));
	CHECK(text(app, window, cellAt(3) + " .remote-cell-parameter") == "Gain");
	CHECK(text(app, window, cellAt(2) + " .remote-cell-label") == "Pan");

	// A drag without a modifier onto a cell that assigns a parameter leaves both as they are.
	dragCell(app, window, 3, 2);
	CHECK(text(app, window, cellAt(2) + " .remote-cell-parameter") == "Pan");
	CHECK(text(app, window, cellAt(3) + " .remote-cell-parameter") == "Gain");

	// Apply Current Layout saves the cells as the drags left them.
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil([&] { return saved(app, editor).size() == 1; }));
	const Json cells = saved(app, editor).at(0).at("pages").at(0).at("cells");
	CHECK(cells.at(0).at("knob").at("parameter").is_null());
	CHECK(cells.at(2).at("knob").at("parameter") == 1);
	CHECK(cells.at(3).at("knob").at("parameter") == 0);
	CHECK(cells.at(2).at("label").at("long") == "Pan");
}

TEST_CASE("the Remote Control Editor drags a cell to another page", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// Two pages: the first one assigns a parameter to its first two cells, the second one is empty.
	const Json empty = cell("", control(Json(nullptr), "standard"));
	const Json first = Json::array({cell("Gain", control(0, "standard")), cell("Pan", control(1, "standard"))});
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot},
			{"layouts",
				Json::array({{{"hardware", "mackieControl"},
					{"pages", Json::array({{{"cells", first}}, {{"cells", Json::array({empty, empty})}}})}}})}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 1 of 2"; }));

	// The page buttons turn the page while a cell is dragged, and letting go on a cell of the other page moves it.
	app.ui().press(window, {cellAt(0), 0, std::nullopt}, ui::MouseButton::Left);
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().move(window, {"#remote-page-next", 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 2 of 2"; }));
	app.ui().release(window, {cellAt(0), 0, std::nullopt}, ui::MouseButton::Left);
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(0) + " .remote-cell-parameter") == "Gain"; }));
	click(app, window, "#remote-page-previous");
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(0) + " .remote-cell-parameter").empty(); }));

	// Apply Current Layout saves the cell on the other page.
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json layouts = saved(app, editor);
			return !layouts.empty() &&
				layouts.at(0).at("pages").at(1).at("cells").at(0).at("knob").at("parameter") == 0;
		}));
	CHECK(saved(app, editor).at(0).at("pages").at(0).at("cells").at(0).at("knob").at("parameter").is_null());
}

TEST_CASE("the Remote Control Editor's page buttons turn one page for each entry of a drag", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// Four pages of two cells: the first page's first cell assigns a parameter, every other cell is empty.
	const Json empty = cell("", control(Json(nullptr), "standard"));
	Json pages = Json::array();
	for (int page = 0; page < 4; ++page)
		pages.push_back(
			Json{{"cells", Json::array({page == 0 ? cell("Gain", control(0, "standard")) : empty, empty})}});
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot}, {"layouts", Json::array({{{"hardware", "mackieControl"}, {"pages", pages}}})}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 1 of 4"; }));

	// A press on a cell and a move into Next Page turn one page, and the moves inside the button after that none, so
	// that the pages between the first and the last stay reachable.
	app.ui().press(window, {cellAt(0), 0, std::nullopt}, ui::MouseButton::Left);
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().move(window, {"#remote-page-next", 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 2 of 4"; }));
	moveInside(app, window, "#remote-page-next");
	CHECK(text(app, window, "#remote-page") == "Page 2 of 4");

	// Leaving the button and entering it again turns one page more.
	app.ui().move(window, {cellAt(0), 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().move(window, {"#remote-page-next", 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 3 of 4"; }));
	moveInside(app, window, "#remote-page-next");
	CHECK(text(app, window, "#remote-page") == "Page 3 of 4");

	// Letting go on the button turns nothing more, and the drag is over.
	app.ui().release(window, {"#remote-page-next", 0, std::nullopt}, ui::MouseButton::Left);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text(app, window, "#remote-page") == "Page 3 of 4");
	app.ui().move(window, {"#remote-page-next", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text(app, window, "#remote-page") == "Page 3 of 4");

	// Previous Page turns one page for each entry as well.
	app.ui().press(window, {cellAt(0), 0, std::nullopt}, ui::MouseButton::Left);
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().move(window, {"#remote-page-previous", 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 2 of 4"; }));
	moveInside(app, window, "#remote-page-previous");
	CHECK(text(app, window, "#remote-page") == "Page 2 of 4");
	app.ui().release(window, {cellAt(0), 0, std::nullopt}, ui::MouseButton::Left);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text(app, window, "#remote-page") == "Page 2 of 4");
}

TEST_CASE("the Remote Control Editor ends a drag that lets go outside its window", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// Two pages of two cells: the first page's first cell assigns a parameter, the other cells are empty.
	const Json empty = cell("", control(Json(nullptr), "standard"));
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot},
			{"layouts",
				Json::array({{{"hardware", "mackieControl"},
					{"pages",
						Json::array({{{"cells", Json::array({cell("Gain", control(0, "standard")), empty})}},
							{{"cells", Json::array({empty, empty})}}})}}})}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 1 of 2"; }));

	// A drag that lets go outside the window is over, though RmlUi sends the window no Mouseup there.
	app.ui().press(window, {cellAt(0), 0, std::nullopt}, ui::MouseButton::Left);
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().move(window, {cellAt(1), 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return has(element(app, window, cellAt(1)), "drop-target"); }));
	app.ui().move(window, {"", 0, ui::Point{-10, -10}});
	app.ui().release(window, {"", 0, ui::Point{-10, -10}}, ui::MouseButton::Left);
	app.shell().step(std::chrono::milliseconds(0));

	// The cells show neither a drag nor where it would go, the cell stayed where it was, and the page buttons turn
	// no page for the mouse that comes back without a button held.
	app.ui().move(window, {cellAt(1), 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(has(element(app, window, cellAt(0)), "dragging"));
	CHECK_FALSE(has(element(app, window, cellAt(1)), "drop-target"));
	CHECK(text(app, window, cellAt(0) + " .remote-cell-parameter") == "Gain");
	CHECK(text(app, window, cellAt(1) + " .remote-cell-parameter").empty());
	app.ui().move(window, {"#remote-page-next", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text(app, window, "#remote-page") == "Page 1 of 2");
}

TEST_CASE("the Remote Control Editor keeps the switches of a cell that it empties", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// A layout whose first cell has two switches, which the Cell Layout Configuration makes, a second cell with a
	// parameter and a third one that is empty.
	const Json switches = Json::array({control(1, "momentary"), control(Json(nullptr), "smartSwitch")});
	const Json cells = Json::array({cell("Gain", control(0, "standard"), switches), cell("Pan", control(1, "standard")),
		cell("", control(Json(nullptr), "standard"))});
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot},
			{"layouts", Json::array({{{"hardware", "mackieControl"}, {"pages", Json::array({{{"cells", cells}}})}}})}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-switches .remote-switch").size() == 2; }));

	// A move takes the cell away, and the cell that it leaves keeps its two switches, without parameters.
	dragCell(app, window, 0, 2);
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(2) + " .remote-cell-parameter") == "Gain"; }));
	click(app, window, cellAt(0));
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-switches .remote-switch").size() == 2; }));
	CHECK(element(app, window, ".remote-switch[switch=0] .remote-switch-parameter").at("value") == "");
	CHECK(element(app, window, ".remote-switch[switch=1] .remote-switch-parameter").at("value") == "");
	CHECK(text(app, window, cellAt(0) + " .remote-cell-parameter").empty());

	// Apply Current Layout saves the switches of the cell that it emptied.
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json layouts = saved(app, editor);
			return !layouts.empty() && layouts.at(0).at("pages").at(0).at("cells").at(0).at("switches").size() == 2;
		}));
	const Json kept = saved(app, editor).at(0).at("pages").at(0).at("cells").at(0).at("switches");
	CHECK(kept.at(0).at("parameter").is_null());
	CHECK(kept.at(1).at("parameter").is_null());

	// A page that the editor adds has the switches of the cells of the page that it showed.
	click(app, window, "#remote-page-add");
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 2 of 2"; }));
	CHECK(elements(app, window, "#remote-switches .remote-switch").size() == 2);
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json layouts = saved(app, editor);
			return !layouts.empty() && layouts.at(0).at("pages").size() == 2 &&
				layouts.at(0).at("pages").at(1).at("cells").at(0).at("switches").size() == 2;
		}));
	const Json added = saved(app, editor).at(0).at("pages").at(1).at("cells");
	CHECK(added.at(0).at("knob").at("parameter").is_null());
	CHECK(added.at(0).at("switches").at(0).at("parameter").is_null());
	CHECK(added.at(1).at("switches").empty());
}

TEST_CASE("the Remote Control Editor picks the parameter of a cell's knob from its list with a double-click", "[ui]")
{
	test::UiApp app;
	const Editor editor = open(app);
	const Window window = editor.window;

	// A double-click on a cell selects it and gives the keys to the list of the plug-in's parameters of its knob
	// (p. 1086).
	app.ui().click(window, {cellAt(2), 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == 2; }));
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "");
	// The list picks the parameter that the keys choose.
	const Json keys = app.ui().key(window, "Down");
	CHECK(keys.at("focus").value("id", std::string()) == "remote-knob-parameter");
	app.ui().key(window, "Enter");
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(2) + " .remote-cell-parameter") == "Gain"; }));
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "0");

	// Apply Current Layout saves what the list picked.
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json layouts = saved(app, editor);
			return !layouts.empty() &&
				layouts.at(0).at("pages").at(0).at("cells").at(2).at("knob").at("parameter") == 0;
		}));
}

TEST_CASE("the Remote Control Editor's Cell Layout Configuration sets the cells of a page", "[ui]")
{
	test::UiApp app;
	const Editor editor = open(app, "builtin:eq", "Parametric EQ");
	const Window window = editor.window;
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 1 of 5"; }));

	// Set up Cell Layout opens the Cell Layout Configuration, which shows the cells of the page that the editor shows
	// and one row of switches for each of them.
	CHECK_FALSE(configuring(app, window));
	click(app, window, "#remote-cell-layout");
	REQUIRE(app.waitUntil([&] { return configuring(app, window); }));
	CHECK(has(element(app, window, "#remote-cell-layout"), "checked"));
	CHECK(element(app, window, "#remote-cells-per-page").at("value") == "8");
	CHECK(elements(app, window, "#remote-cell-switches .remote-config-cell").size() == 8);

	// Four cells per page take the four last cells of the page away, and the four that are left keep their
	// parameters.
	choose(app, window, "#remote-cells-per-page", "4");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-cells .remote-cell").size() == 4; }));
	CHECK(text(app, window, cellAt(0) + " .remote-cell-parameter") == "Output");
	CHECK(elements(app, window, "#remote-cell-switches .remote-config-cell").size() == 4);
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));

	// Every page of the layout takes the number that the configuration sets.
	click(app, window, "#remote-page-next");
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(0) + " .remote-cell-parameter") == "Band 2 type"; }));
	CHECK(elements(app, window, "#remote-cells .remote-cell").size() == 4);
	CHECK(element(app, window, "#remote-cells-per-page").at("value") == "4");
	click(app, window, "#remote-page-previous");
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(0) + " .remote-cell-parameter") == "Output"; }));

	// Apply Current Layout saves the four cells of every page.
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json layouts = saved(app, editor);
			return !layouts.empty() && layouts.at(0).at("pages").at(0).at("cells").size() == 4;
		}));
	const Json kept = saved(app, editor);
	for (const Json& each : kept.at(0).at("pages"))
		CHECK(each.at("cells").size() == 4);
	CHECK(saved(app, editor).at(0).at("pages").at(0).at("cells").at(3).at("knob").at("parameter") == 3);
	REQUIRE(app.waitUntil([&] { return disabled(app, window, "#remote-apply"); }));

	// The Assignment Inspection View sends the configuration away, and its button is off while the view shows.
	click(app, window, "#remote-inspect");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#remote-inspect"), "checked"); }));
	CHECK_FALSE(configuring(app, window));
	CHECK_FALSE(has(element(app, window, "#remote-cell-layout"), "checked"));
	CHECK(disabled(app, window, "#remote-cell-layout"));
	click(app, window, "#remote-inspect");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, "#remote-inspect"), "checked"); }));
	CHECK_FALSE(disabled(app, window, "#remote-cell-layout"));

	// Esc and the button close the configuration again.
	click(app, window, "#remote-cell-layout");
	REQUIRE(app.waitUntil([&] { return configuring(app, window); }));
	app.ui().key(window, "Esc");
	REQUIRE(app.waitUntil([&] { return !configuring(app, window); }));
	CHECK_FALSE(has(element(app, window, "#remote-cell-layout"), "checked"));
	click(app, window, "#remote-cell-layout");
	REQUIRE(app.waitUntil([&] { return configuring(app, window); }));
	click(app, window, "#remote-cell-layout");
	REQUIRE(app.waitUntil([&] { return !configuring(app, window); }));
}

TEST_CASE("the Remote Control Editor's Cell Layout Configuration leaves the number of cells of each page", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// A saved layout of two pages, one of eight cells and one of two, as moving and copying cells makes them.
	Json eight = Json::array();
	for (int index = 0; index < 8; ++index)
		eight.push_back(cell(std::to_string(index + 1), control(index % 2, "standard")));
	const Json pages = Json::array({{{"cells", eight}},
		{{"cells", Json::array({cell("Pan", control(1, "standard")), cell("", control(Json(nullptr), "standard"))})}}});
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot}, {"layouts", Json::array({{{"hardware", "mackieControl"}, {"pages", pages}}})}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-cells .remote-cell").size() == 8; }));

	// Showing the configuration is no change: it shows the number of cells of the page that the editor shows, and the
	// other page keeps its own.
	click(app, window, "#remote-cell-layout");
	REQUIRE(app.waitUntil([&] { return configuring(app, window); }));
	CHECK(element(app, window, "#remote-cells-per-page").at("value") == "8");
	CHECK(elements(app, window, "#remote-cell-switches .remote-config-cell").size() == 8);
	CHECK(disabled(app, window, "#remote-apply"));

	// Turning to the page of two cells shows its number, and coming back finds the eight cells as they were.
	click(app, window, "#remote-page-next");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-cells .remote-cell").size() == 2; }));
	CHECK(element(app, window, "#remote-cells-per-page").at("value") == "2");
	CHECK(elements(app, window, "#remote-cell-switches .remote-config-cell").size() == 2);
	CHECK(disabled(app, window, "#remote-apply"));
	click(app, window, "#remote-page-previous");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-cells .remote-cell").size() == 8; }));
	CHECK(element(app, window, "#remote-cells-per-page").at("value") == "8");
	CHECK(disabled(app, window, "#remote-apply"));

	// Opening the configuration on the page of two cells leaves the other one as it is too.
	click(app, window, "#remote-cell-layout");
	REQUIRE(app.waitUntil([&] { return !configuring(app, window); }));
	click(app, window, "#remote-page-next");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-cells .remote-cell").size() == 2; }));
	click(app, window, "#remote-cell-layout");
	REQUIRE(app.waitUntil([&] { return configuring(app, window); }));
	CHECK(element(app, window, "#remote-cells-per-page").at("value") == "2");
	CHECK(disabled(app, window, "#remote-apply"));
	click(app, window, "#remote-page-previous");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-cells .remote-cell").size() == 8; }));
	CHECK(disabled(app, window, "#remote-apply"));
}

TEST_CASE("the Remote Control Editor's Cell Layout Configuration switches a cell's switches on and off", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// Two pages, whose first cell assigns the knob and two switches.
	const Json switches = Json::array({control(0, "momentary"), control(Json(nullptr), "smartSwitch")});
	const Json onePage = Json{{"cells", Json::array({cell("Gain", control(0, "standard"), switches)})}};
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot},
			{"layouts", Json::array({{{"hardware", "mackieControl"}, {"pages", Json::array({onePage, onePage})}}})}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 1 of 2"; }));

	// The configuration shows the switches that the cell has: the first two, and the ones after them are off.
	click(app, window, "#remote-cell-layout");
	REQUIRE(app.waitUntil([&] { return configuring(app, window); }));
	CHECK(elements(app, window, "#remote-switches .remote-switch").size() == 2);
	CHECK(has(element(app, window, configSwitch(0, 0)), "checked"));
	CHECK(has(element(app, window, configSwitch(0, 1)), "checked"));
	CHECK_FALSE(has(element(app, window, configSwitch(0, 2)), "checked"));

	// A switch that is on takes it and the switches after it away.
	click(app, window, configSwitch(0, 1));
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-switches .remote-switch").size() == 1; }));
	CHECK(has(element(app, window, configSwitch(0, 0)), "checked"));
	CHECK_FALSE(has(element(app, window, configSwitch(0, 1)), "checked"));
	// A switch that is off gives the cell the switches up to it, which assign no parameter, and the cell's first
	// switch keeps what it assigned.
	click(app, window, configSwitch(0, 2));
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-switches .remote-switch").size() == 3; }));
	CHECK(has(element(app, window, configSwitch(0, 2)), "checked"));
	CHECK_FALSE(has(element(app, window, configSwitch(0, 3)), "checked"));
	CHECK(element(app, window, ".remote-switch[switch=0] .remote-switch-parameter").at("value") == "0");
	CHECK(element(app, window, ".remote-switch[switch=1] .remote-switch-parameter").at("value") == "");
	CHECK(element(app, window, ".remote-switch[switch=2] .remote-switch-parameter").at("value") == "");
	CHECK(element(app, window, ".remote-switch[switch=2] .remote-switch-type").at("value") == "momentary");

	// Apply Current Layout saves the three switches of the first cell of every page.
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json layouts = saved(app, editor);
			return !layouts.empty() && layouts.at(0).at("pages").at(0).at("cells").at(0).at("switches").size() == 3;
		}));
	const Json kept = saved(app, editor);
	for (const Json& each : kept.at(0).at("pages"))
	{
		const Json& first = each.at("cells").at(0);
		REQUIRE(first.at("switches").size() == 3);
		CHECK(first.at("switches").at(0).at("parameter") == 0);
		CHECK(first.at("switches").at(1).at("parameter").is_null());
		CHECK(first.at("switches").at(2).at("parameter").is_null());
		CHECK(first.at("knob").at("parameter") == 0);
	}
	REQUIRE(app.waitUntil([&] { return disabled(app, window, "#remote-apply"); }));
}

TEST_CASE("the Remote Control Editor's Cell Layout Configuration keeps the switches of another page's cell", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// Two pages: the first cell of the first has one switch, and that of the second four, which assign parameters, as
	// a cell that the editor moved, copied or swapped there has.
	const Json one = cell("Gain", control(0, "standard"), Json::array({control(1, "momentary")}));
	const Json four = cell("Gain", control(0, "standard"),
		Json::array(
			{control(0, "momentary"), control(1, "momentary"), control(0, "momentary"), control(1, "momentary")}));
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot},
			{"layouts",
				Json::array({{{"hardware", "mackieControl"},
					{"pages", Json::array({{{"cells", Json::array({one})}}, {{"cells", Json::array({four})}}})}}})}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-switches .remote-switch").size() == 1; }));
	click(app, window, "#remote-cell-layout");
	REQUIRE(app.waitUntil([&] { return configuring(app, window); }));
	CHECK(has(element(app, window, configSwitch(0, 0)), "checked"));
	CHECK_FALSE(has(element(app, window, configSwitch(0, 1)), "checked"));

	// A switch that turns on adds the switch to the cell that has fewer, and the other page's cell keeps its four, with
	// what they assign.
	click(app, window, configSwitch(0, 1));
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-switches .remote-switch").size() == 2; }));
	CHECK(has(element(app, window, configSwitch(0, 1)), "checked"));
	CHECK(element(app, window, ".remote-switch[switch=0] .remote-switch-parameter").at("value") == "1");
	CHECK(element(app, window, ".remote-switch[switch=1] .remote-switch-parameter").at("value") == "");
	click(app, window, "#remote-page-next");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-switches .remote-switch").size() == 4; }));
	CHECK(has(element(app, window, configSwitch(0, 2)), "checked"));
	CHECK(has(element(app, window, configSwitch(0, 3)), "checked"));
	CHECK(element(app, window, ".remote-switch[switch=2] .remote-switch-parameter").at("value") == "0");
	CHECK(element(app, window, ".remote-switch[switch=3] .remote-switch-parameter").at("value") == "1");

	// A switch that turns off takes it and the switches after it away, and only from the cells that have more: this
	// page's cell keeps its two.
	click(app, window, configSwitch(0, 3));
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-switches .remote-switch").size() == 3; }));
	CHECK(has(element(app, window, configSwitch(0, 2)), "checked"));
	CHECK_FALSE(has(element(app, window, configSwitch(0, 3)), "checked"));
	CHECK(element(app, window, ".remote-switch[switch=2] .remote-switch-parameter").at("value") == "0");
	click(app, window, "#remote-page-previous");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-switches .remote-switch").size() == 2; }));
	CHECK(has(element(app, window, configSwitch(0, 1)), "checked"));
	CHECK(element(app, window, ".remote-switch[switch=1] .remote-switch-parameter").at("value") == "");

	// Apply Current Layout saves the two switches of the page's cell and the three of the other one's.
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json layouts = saved(app, editor);
			return !layouts.empty() && layouts.at(0).at("pages").at(0).at("cells").at(0).at("switches").size() == 2 &&
				layouts.at(0).at("pages").at(1).at("cells").at(0).at("switches").size() == 3;
		}));
	const Json kept = saved(app, editor).at(0).at("pages");
	CHECK(kept.at(0).at("cells").at(0).at("switches").at(0).at("parameter") == 1);
	CHECK(kept.at(0).at("cells").at(0).at("switches").at(1).at("parameter").is_null());
	CHECK(kept.at(1).at("cells").at(0).at("switches").at(2).at("parameter") == 0);
}

TEST_CASE("the Remote Control Editor ends Learn mode and closes the configuration with Esc after a list", "[ui]")
{
	test::UiApp app;
	const Editor editor = open(app);
	const Window window = editor.window;

	// Learn mode on, and the list of a cell's parameters open from a double-click, which the keys choose in: the
	// manual's procedure is a double-click, the keys and Esc (p. 1086), which ends the mode after the choice.
	click(app, window, "#remote-learn");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#remote-learn"), "checked"); }));
	app.ui().click(window, {cellAt(2), 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == 2; }));
	app.ui().key(window, "Down");
	app.ui().key(window, "Enter");
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(2) + " .remote-cell-parameter") == "Gain"; }));
	app.ui().key(window, "Esc");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, "#remote-learn"), "checked"); }));
	CHECK_FALSE(has(element(app, window, "#remote-knob"), "selected"));

	// The same after the number of cells of a page, which the configuration's list chooses.
	click(app, window, "#remote-cell-layout");
	REQUIRE(app.waitUntil([&] { return configuring(app, window); }));
	choose(app, window, "#remote-cells-per-page", "4");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-cells .remote-cell").size() == 4; }));
	app.ui().key(window, "Esc");
	REQUIRE(app.waitUntil([&] { return !configuring(app, window); }));
	CHECK_FALSE(has(element(app, window, "#remote-cell-layout"), "checked"));
}

TEST_CASE("the Remote Control Editor's Learn mode assigns the parameter that the plug-in panel touches", "[ui]")
{
	test::UiApp app;
	Editor editor = open(app);
	const Window window = editor.window;

	// Learn mode is off until its button turns it on.
	CHECK_FALSE(has(element(app, window, "#remote-learn"), "checked"));
	click(app, window, "#remote-learn");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#remote-learn"), "checked"); }));

	// The selected cell's knob is the control that it assigns next, and the inspector marks it so.
	CHECK(has(element(app, window, "#remote-knob"), "selected"));

	// The plug-in panel's Pan goes to the third cell, which assigns nothing, and its long label takes the name.
	click(app, window, cellAt(2));
	REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == 2; }));
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "");
	movePanelControl(app, editor, 1);
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(2) + " .remote-cell-parameter") == "Pan"; }));
	CHECK(text(app, window, cellAt(2) + " .remote-cell-label") == "Pan");
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "1");
	REQUIRE(app.waitUntil([&] { return !disabled(app, window, "#remote-apply"); }));

	// The other cells keep their assignments, which Apply Current Layout saves with the learned one.
	CHECK(text(app, window, cellAt(0) + " .remote-cell-parameter") == "Gain");
	click(app, window, "#remote-apply");
	REQUIRE(app.waitUntil([&] { return saved(app, editor).size() == 1; }));
	const Json learned = saved(app, editor).at(0).at("pages").at(0).at("cells").at(2);
	CHECK(learned.at("knob").at("parameter") == 1);
	CHECK(learned.at("label").at("long") == "Pan");
	CHECK(learned.at("label").at("short") == "");
}

TEST_CASE("the Remote Control Editor's Learn mode leaves a parameter that its list doesn't have", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-plugin") == "Gain and pan"; }));

	// Learn mode assigns the parameter that the plug-in panel touches to a cell that assigns nothing.
	click(app, window, "#remote-learn");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#remote-learn"), "checked"); }));
	click(app, window, cellAt(2));
	REQUIRE(app.waitUntil([&] { return selectedCell(app, window) == 2; }));
	movePanelControl(app, editor, 1);
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(2) + " .remote-cell-parameter") == "Pan"; }));

	// The plug-in reports one more parameter after the editor read its list, as one that reports them once it runs
	// does, and something touches it, such as its own window: the cell keeps the assignment that it has, as the engine
	// would refuse the whole Apply with a parameter that the plug-in doesn't list.
	report(app, editor, Json::array({reported(0, "Gain"), reported(1, "Pan"), reported(100, "Extra")}));
	app.call("parameter.set",
		{{"channel", editor.channel}, {"target", {{"type", "plugin"}, {"slot", editor.slot}, {"parameter", 100}}},
			{"value", 0.5}});
	app.shell().step(std::chrono::milliseconds(0));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text(app, window, cellAt(2) + " .remote-cell-parameter") == "Pan");
	CHECK(text(app, window, cellAt(2) + " .remote-cell-label") == "Pan");
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "1");
	CHECK(has(element(app, window, "#remote-knob"), "selected"));
}

TEST_CASE("the Remote Control Editor's Learn mode steps through a cell's controls and clears them with Delete", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// One page of two cells, the first of which assigns the knob and one switch.
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot},
			{"layouts",
				layout(cell("Gain", control(0, "standard"), Json::array({control(1, "momentary")})),
					cell("Pan", control(1, "standard")))}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;
	const std::string knob = "#remote-knob";
	const std::string sw = "#remote-switches .remote-switch";
	const std::string swParameter = sw + " .remote-switch-parameter";
	REQUIRE(app.waitUntil([&] { return elements(app, window, sw).size() == 1; }));

	click(app, window, "#remote-learn");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#remote-learn"), "checked"); }));
	CHECK(has(element(app, window, knob), "selected"));
	CHECK_FALSE(has(element(app, window, sw), "selected"));

	// Shift and the cursor keys step through the controls of the cell, which marks the one it selects and stops at
	// its last control.
	app.ui().key(window, "Shift+Right");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, sw), "selected"); }));
	CHECK_FALSE(has(element(app, window, knob), "selected"));
	app.ui().key(window, "Shift+Right");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(has(element(app, window, sw), "selected"));
	app.ui().key(window, "Shift+Left");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, knob), "selected"); }));

	// Delete clears the assignment of the control that the mode marks and leaves the others: the switch goes first,
	// then the knob.
	app.ui().key(window, "Shift+Right");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, sw), "selected"); }));
	app.ui().key(window, "Delete");
	REQUIRE(app.waitUntil([&] { return element(app, window, swParameter).at("value").get<std::string>().empty(); }));
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "0");
	app.ui().key(window, "Shift+Left");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, knob), "selected"); }));
	app.ui().key(window, "Delete");
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, "#remote-knob-parameter").at("value").get<std::string>().empty(); }));
	CHECK(text(app, window, cellAt(0) + " .remote-cell-parameter").empty());
	CHECK(text(app, window, cellAt(0) + " .remote-cell-label") == "Gain");

	// Esc ends Learn mode: it marks no control any more, and Delete then leaves the cell as it is.
	app.ui().key(window, "Esc");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, "#remote-learn"), "checked"); }));
	CHECK_FALSE(has(element(app, window, sw), "selected"));
	app.ui().key(window, "Delete");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(element(app, window, "#remote-knob-parameter").at("value") == "");
}

TEST_CASE("the Remote Control Editor's Learn mode marks the knob of the cell of the page that it turns to", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// Two pages: the first cell of the first has three switches, and that of the second one.
	const Json three = cell("Gain", control(0, "standard"),
		Json::array({control(0, "momentary"), control(1, "momentary"), control(0, "momentary")}));
	const Json one = cell("Gain", control(0, "standard"), Json::array({control(0, "momentary")}));
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot},
			{"layouts",
				Json::array({{{"hardware", "mackieControl"},
					{"pages", Json::array({{{"cells", Json::array({three})}}, {{"cells", Json::array({one})}}})}}})}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-switches .remote-switch").size() == 3; }));

	// Learn mode steps to the third switch of the cell.
	click(app, window, "#remote-learn");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#remote-learn"), "checked"); }));
	for (int step = 0; step < 3; ++step)
	{
		app.ui().key(window, "Shift+Right");
		const std::string which = "#remote-switches .remote-switch[switch=" + std::to_string(step) + "]";
		REQUIRE(app.waitUntil([&] { return has(element(app, window, which), "selected"); }));
	}

	// The page that it turns to has a cell of one switch: the knob is the control the mode marks, and the parameter
	// that the plug-in panel touches goes into it, not into the switch.
	click(app, window, "#remote-page-next");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-switches .remote-switch").size() == 1; }));
	CHECK(has(element(app, window, "#remote-knob"), "selected"));
	CHECK_FALSE(has(element(app, window, "#remote-switches .remote-switch[switch=0]"), "selected"));
	movePanelControl(app, editor, 1);
	REQUIRE(app.waitUntil([&] { return text(app, window, cellAt(0) + " .remote-cell-parameter") == "Pan"; }));
	CHECK(element(app, window, ".remote-switch[switch=0] .remote-switch-parameter").at("value") == "0");
}

TEST_CASE("the Remote Control Editor's Assignment Inspection View shows every page's assignments", "[ui]")
{
	test::UiApp app;
	const Editor editor = open(app, "builtin:eq", "Parametric EQ");
	const Window window = editor.window;
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 1 of 5"; }));

	// The view shows the whole layout instead of one page, so the page buttons have nothing to turn.
	CHECK(elements(app, window, "#remote-inspection .remote-inspected-page").empty());
	click(app, window, "#remote-inspect");
	REQUIRE(
		app.waitUntil([&] { return elements(app, window, "#remote-inspection .remote-inspected-page").size() == 5; }));
	CHECK(has(element(app, window, "#remote-inspect"), "checked"));
	CHECK(has(element(app, window, "#remote-cells"), "hidden"));
	CHECK(disabled(app, window, "#remote-page-next"));
	CHECK(disabled(app, window, "#remote-page-previous"));
	CHECK(disabled(app, window, "#remote-page-add"));
	CHECK(disabled(app, window, "#remote-page-remove"));

	// Every page shows its cells, with the label and the parameter of each.
	const auto inspected = [&](int page, int cell, const char* which)
	{
		return "#remote-inspection .remote-inspected-page[page=" + std::to_string(page) +
			"] .remote-inspected-cell[cell=" + std::to_string(cell) + "] .remote-inspected-" + which;
	};
	CHECK(text(app, window, inspected(0, 0, "label")) == "Output");
	CHECK(text(app, window, inspected(0, 0, "parameter")) == "Output");
	CHECK(text(app, window, inspected(0, 7, "parameter")) == "Band 2 on");
	CHECK(text(app, window, inspected(1, 0, "parameter")) == "Band 2 type");
	CHECK(
		elements(app, window, "#remote-inspection .remote-inspected-page[page=1] .remote-inspected-cell").size() == 8);

	// Learn mode and the view exclude each other: turning one on turns the other off.
	click(app, window, "#remote-learn");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#remote-learn"), "checked"); }));
	CHECK_FALSE(has(element(app, window, "#remote-inspect"), "checked"));
	CHECK(elements(app, window, "#remote-inspection .remote-inspected-page").empty());
	CHECK_FALSE(has(element(app, window, "#remote-cells"), "hidden"));

	// Turning the view back on shows every page again and ends Learn mode.
	click(app, window, "#remote-inspect");
	REQUIRE(
		app.waitUntil([&] { return elements(app, window, "#remote-inspection .remote-inspected-page").size() == 5; }));
	CHECK_FALSE(has(element(app, window, "#remote-learn"), "checked"));
	click(app, window, "#remote-inspect");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#remote-inspection .remote-inspected-page").empty(); }));
	CHECK(elements(app, window, "#remote-cells .remote-cell").size() == 8);
	CHECK_FALSE(disabled(app, window, "#remote-page-next"));
}

TEST_CASE("the Remote Control Editor's Assignment Inspection View shows the switches of a cell", "[ui]")
{
	test::UiApp app;
	Editor editor = addTrack(app, "builtin:gainPan");
	// Two pages: a cell that assigns a knob and two switches, of which one assigns nothing, and one that assigns no
	// parameter at all.
	const Json switches = Json::array({control(0, "momentary"), control(Json(nullptr), "smartSwitch")});
	app.call("remoteControlEditor.set",
		{{"slot", editor.slot},
			{"layouts",
				Json::array({{{"hardware", "mackieControl"},
					{"pages",
						Json::array({{{"cells", Json::array({cell("Gain", control(0, "standard"), switches)})}},
							{{"cells", Json::array({cell("", control(Json(nullptr), "standard"))})}}})}}})}});
	openEditor(app, editor, 0, "Gain and pan");
	const Window window = editor.window;
	REQUIRE(app.waitUntil([&] { return text(app, window, "#remote-page") == "Page 1 of 2"; }));

	click(app, window, "#remote-inspect");
	REQUIRE(
		app.waitUntil([&] { return elements(app, window, "#remote-inspection .remote-inspected-page").size() == 2; }));
	// The cell lists the parameter of its knob and of the switch that assigns one, and a cell that assigns none lists
	// nothing.
	CHECK(elements(app, window,
			  "#remote-inspection .remote-inspected-page[page=0] .remote-inspected-cell[cell=0] "
			  ".remote-inspected-parameter")
			  .size() == 2);
	CHECK(text(app, window,
		"#remote-inspection .remote-inspected-page[page=1] .remote-inspected-cell[cell=0] "
		".remote-inspected-label")
			.empty());
	CHECK(elements(app, window,
		"#remote-inspection .remote-inspected-page[page=1] .remote-inspected-cell[cell=0] "
		".remote-inspected-parameter")
			.empty());
}
