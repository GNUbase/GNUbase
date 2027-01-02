// SPDX-License-Identifier: GPL-3.0-or-later
#include "uiapp.h"

#include "platform/midi/dummyport.h"
#include "ui/automation.h"
#include "ui/docking.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	Json element(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		const Json found = elements(app, selector, window);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	void click(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	}

	bool checked(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return element(app, selector, window).at("attributes").contains("checked");
	}

	std::string value(test::UiApp& app, const std::string& selector)
	{
		return element(app, selector).at("attributes").value("value", std::string());
	}

	void type(test::UiApp& app, const std::string& selector, const std::string& text)
	{
		click(app, selector);
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
	}

	void open(test::UiApp& app)
	{
		app.keys().run("window.metronomeSetup", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return elements(app, "#metronome-setup").size() == 1; }));
	}

	bool closed(test::UiApp& app)
	{
		return app.waitUntil([&app] { return elements(app, "#metronome-setup").empty(); });
	}

	void sounds(test::UiApp& app)
	{
		open(app);
		click(app, "#metronome-sounds-tab");
		REQUIRE(app.waitUntil([&app] { return element(app, "#click-midi-channel").at("visible").get<bool>(); }));
	}

	void choose(test::UiApp& app, const std::string& selector, const std::string& picked)
	{
		const Json options = element(app, selector).at("options");
		int current = -1;
		int target = -1;
		for (size_t i = 0; i < options.size(); ++i)
		{
			const std::string option = options[i].at("value").get<std::string>();
			if (option == value(app, selector))
				current = static_cast<int>(i);
			if (option == picked)
				target = static_cast<int>(i);
		}
		REQUIRE(current >= 0);
		REQUIRE(target >= 0);
		click(app, selector);
		while (current != target)
		{
			app.ui().key(std::nullopt, current < target ? "Down" : "Up");
			current += current < target ? 1 : -1;
		}
		click(app, selector);
		CHECK(value(app, selector) == picked);
	}

	void auditionLevel(test::UiApp& app, int level)
	{
		REQUIRE(app.waitUntil(
			[&app, level]
			{
				const Json commands = app.call("engine.commandLog").at("commands");
				return std::any_of(commands.begin(), commands.end(),
					[level](const Json& entry)
					{
						return entry.at("command") == "metronome.audition" &&
							entry.at("parameters").contains("settings") &&
							entry.at("parameters").at("settings").at("audio").at("level") == level;
					});
			}));
	}
}

TEST_CASE("optional click patterns keep the transport sections centred when hidden or shown", "[ui]")
{
	test::UiApp app({GENERATE(800, 900, 1000), 600});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	for (const char* section : {"locators", "locatorRange", "punchPoints", "transportControls", "timeDisplays"})
		app.appUi().docking().setSectionHidden("project", "transport", section, true);
	for (const bool shown : {false, true, false})
	{
		app.appUi().docking().setSectionHidden("project", "transport", "clickPattern", !shown);
		REQUIRE(app.waitUntil([&app, shown] { return element(app, "#click-pattern").at("visible") == shown; }));
		app.shell().step(std::chrono::milliseconds(0));
		const Json bar = element(app, "#transport-bar").at("box");
		int first = bar.at("x").get<int>() + bar.at("width").get<int>();
		int last = bar.at("x").get<int>();
		for (const Json& section : elements(app, "#transport-bar [section]"))
			if (section.at("visible").get<bool>())
			{
				const Json& box = section.at("box");
				first = std::min(first, box.at("x").get<int>());
				last = std::max(last, box.at("x").get<int>() + box.at("width").get<int>());
			}
		const int leftGap = first - bar.at("x").get<int>();
		const int rightGap = bar.at("x").get<int>() + bar.at("width").get<int>() - last;
		REQUIRE(first < last);
		CHECK(std::abs(leftGap - rightGap) <= 2);
	}
}

TEST_CASE("transport click patterns follow the cursor and edit the current signature in a compact editor", "[ui]")
{
	test::UiApp app({1024, GENERATE(600, 684)});
	app.setDpRatio(GENERATE(1.0F, 2.0F));
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	for (const char* section : {"locators", "locatorRange", "punchPoints", "transportControls", "timeDisplays"})
		app.appUi().docking().setSectionHidden("project", "transport", section, true);
	app.appUi().docking().setSectionHidden("project", "transport", "clickPattern", false);
	app.call("signature.add", {{"bar", 1}, {"numerator", 7}, {"denominator", 8}});
	app.call("metronome.setPattern", {{"numerator", 7}, {"denominator", 8}, {"accents", {1, 3}}});
	REQUIRE(app.waitUntil([&app] { return element(app, "#click-pattern").value("text", "") == "4/4: 4"; }));
	app.call("transport.locate", {{"position", 96000}});
	REQUIRE(app.waitUntil([&app] { return element(app, "#click-pattern").value("text", "") == "7/8: 2"; }));
	const Json before = app.call("metronome.get");
	const Json history = app.call("history.get");
	const Json transport = app.call("transport.get");
	click(app, "#click-pattern");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#click-pattern-editor").size() == 1; }));
	REQUIRE(app.waitUntil([&app] { return value(app, "#click-pattern-count") == "2"; }));
	const auto projectReads = [&app]()
	{
		const Json commands = app.call("engine.commandLog").at("commands");
		return std::count_if(commands.begin(), commands.end(),
			[](const Json& command) { return command.at("command") == "project.get"; });
	};
	const auto reads = projectReads();
	type(app, "#click-pattern-count", "5");
	click(app, "#click-pattern-heading");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("metronome.get").at("patterns")[0].at("accents") == Json::array({1, 3, 2, 2, 2}); }));
	click(app, "#click-pattern-beat-2-0");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("metronome.get").at("patterns")[0].at("accents") == Json::array({1, 0, 2, 2, 2}); }));
	const Json edited = app.call("metronome.get");
	type(app, "#click-pattern-count", "65");
	click(app, "#click-pattern-heading");
	REQUIRE(app.waitUntil([&app] { return !element(app, "#click-pattern-error").value("text", "").empty(); }));
	CHECK(app.call("metronome.get") == edited);
	CHECK(edited.at("audio") == before.at("audio"));
	CHECK(edited.at("midi") == before.at("midi"));
	CHECK(app.call("history.get") == history);
	CHECK(app.call("transport.get") == transport);
	CHECK(projectReads() == reads);
	click(app, "#click-pattern-close");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#click-pattern-editor").empty(); }));
	click(app, "#click-pattern");
	REQUIRE(app.waitUntil([&app] { return value(app, "#click-pattern-count") == "5"; }));
	app.ui().click(std::nullopt, {"", 0, ui::Point{4, 4}}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return elements(app, "#click-pattern-editor").empty(); }));
	click(app, "#click-pattern");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#click-pattern-editor").size() == 1; }));
	app.call("transport.locate", {{"position", 0}});
	REQUIRE(app.waitUntil([&app] { return elements(app, "#click-pattern-editor").empty(); }));
	CHECK(element(app, "#click-pattern").value("text", "") == "4/4: 4");
}

TEST_CASE("transport click patterns edit the own pattern of the signature event at the cursor in an undo step", "[ui]")
{
	// Reference manual p. 322: the transport bar's editor shows the pattern at the project cursor, also a signature
	// event's own. 7/8 from bar 2 (2 seconds) with its own pattern, and again from bar 4 without one.
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	for (const char* section : {"locators", "locatorRange", "punchPoints", "transportControls", "timeDisplays"})
		app.appUi().docking().setSectionHidden("project", "transport", section, true);
	app.appUi().docking().setSectionHidden("project", "transport", "clickPattern", false);
	app.call("signature.add", {{"bar", 1}, {"numerator", 7}, {"denominator", 8}, {"clickPattern", {1, 0, 3}}});
	app.call("signature.add", {{"bar", 3}, {"numerator", 7}, {"denominator", 8}});
	app.call("transport.locate", {{"position", 96000}});
	REQUIRE(app.waitUntil([&app] { return element(app, "#click-pattern").value("text", "") == "7/8: 3"; }));
	const auto eventPattern = [&app] { return app.call("project.get").at("signatures")[1].at("clickPattern"); };
	const size_t steps = app.call("history.get").at("steps").size();
	const Json metronome = app.call("metronome.get");
	click(app, "#click-pattern");
	REQUIRE(app.waitUntil([&app] { return value(app, "#click-pattern-count") == "3"; }));
	CHECK(element(app, "#click-pattern-heading").value("text", "") == "Click Pattern Editor: 7/8, bar 2");
	click(app, "#click-pattern-beat-2-4");
	REQUIRE(app.waitUntil([&] { return eventPattern() == Json::array({1, 4, 3}); }));
	CHECK(app.call("history.get").at("steps").size() == steps + 1);
	CHECK(app.call("metronome.get") == metronome); // the signature's pattern for the project stays
	REQUIRE(app.waitUntil([&app] { return element(app, "#click-pattern").value("text", "") == "7/8: 3"; }));
	CHECK(elements(app, "#click-pattern-editor").size() == 1);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return eventPattern() == Json::array({1, 0, 3}); }));
	// The open editor shows the event's pattern again after the undo, and keeps it when the metronome's settings
	// change, here the click while playing, so that the next edit starts from it.
	REQUIRE(app.waitUntil([&app] { return checked(app, "#click-pattern-beat-2-0"); }));
	CHECK(!checked(app, "#click-pattern-beat-2-4"));
	app.call("metronome.set", {{"whilePlaying", false}});
	REQUIRE(app.waitUntil([&app] { return !app.call("metronome.get").at("whilePlaying").get<bool>(); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(checked(app, "#click-pattern-beat-2-0"));
	CHECK(checked(app, "#click-pattern-beat-3-3"));
	click(app, "#click-pattern-beat-1-2");
	REQUIRE(app.waitUntil([&] { return eventPattern() == Json::array({2, 0, 3}); }));

	// The event from bar 4 has none: the editor closes, and the field shows the signature's pattern.
	app.call("transport.locate", {{"position", 96000 + (2 * 84000)}});
	REQUIRE(app.waitUntil([&app] { return elements(app, "#click-pattern-editor").empty(); }));
	REQUIRE(app.waitUntil([&app] { return element(app, "#click-pattern").value("text", "") == "7/8: 7"; }));
	click(app, "#click-pattern");
	REQUIRE(app.waitUntil([&app] { return value(app, "#click-pattern-count") == "7"; }));
	CHECK(element(app, "#click-pattern-heading").value("text", "") == "Click Pattern Editor: 7/8");
	click(app, "#click-pattern-beat-2-3");
	REQUIRE(app.waitUntil([&app]
		{ return app.call("metronome.get").at("patterns")[0].at("accents") == Json::array({1, 3, 2, 2, 2, 2, 2}); }));
	CHECK(eventPattern() == Json::array({2, 0, 3}));
}

TEST_CASE("transport click patterns load and store library presets and close on project replacement", "[ui]")
{
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	for (const char* section : {"locators", "locatorRange", "punchPoints", "transportControls", "timeDisplays"})
		app.appUi().docking().setSectionHidden("project", "transport", section, true);
	app.appUi().docking().setSectionHidden("project", "transport", "clickPattern", false);
	REQUIRE(app.waitUntil([&app] { return element(app, "#click-pattern").at("visible").get<bool>(); }));
	click(app, "#click-pattern");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#click-pattern-editor").size() == 1; }));
	click(app, "#click-pattern-beat-2-4");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("metronome.get").at("patterns")[0].at("accents") == Json::array({1, 4, 2, 2}); }));
	REQUIRE(app.waitUntil([&app]
		{ return !element(app, "#click-pattern-store").value("attributes", Json::object()).contains("disabled"); }));
	click(app, "#click-pattern-store");
	REQUIRE(app.waitUntil([&app] { return value(app, "#click-pattern-preset") == "Untitled"; }));
	CHECK(app.call("metronome.patternLibrary").at("signatures")[0].at("patterns")[1].at("accents") ==
		Json::array({1, 4, 2, 2}));
	choose(app, "#click-pattern-preset", "Default");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("metronome.get").at("patterns")[0].at("accents") == Json::array({1, 2, 2, 2}); }));
	REQUIRE(app.waitUntil([&app]
		{ return !element(app, "#click-pattern-store").value("attributes", Json::object()).contains("disabled"); }));
	click(app, "#click-pattern-store");
	REQUIRE(app.waitUntil([&app] { return value(app, "#click-pattern-preset") == "Untitled 2"; }));
	CHECK(app.call("metronome.patternLibrary").at("signatures")[0].at("patterns").size() == 3);
	choose(app, "#click-pattern-preset", "Untitled");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("metronome.get").at("patterns")[0].at("accents") == Json::array({1, 4, 2, 2}); }));
	app.call("project.new");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#click-pattern-editor").empty(); }));
	app.ui().key(std::nullopt, "F2");
	REQUIRE(app.appUi().transportPanel() != nullptr);
	const ui::WindowId panel = app.appUi().transportPanel()->id();
	app.appUi().docking().setSectionHidden("transportPanel", "transport", "clickPattern", false);
	for (const char* section : {"locators", "locatorRange", "punchPoints", "transportControls", "timeDisplays"})
		app.appUi().docking().setSectionHidden("transportPanel", "transport", section, true);
	REQUIRE(app.waitUntil([&app, panel] { return element(app, "#click-pattern", panel).at("visible").get<bool>(); }));
	click(app, "#click-pattern", panel);
	REQUIRE(app.waitUntil([&app, panel] { return elements(app, "#click-pattern-editor", panel).size() == 1; }));
	CHECK(element(app, "#click-pattern-count", panel).at("attributes").at("value") == "4");
	// The native transport panel may be only one row high. Its modal scrolls controls into view too.
	click(app, "#click-pattern-beat-2-3", panel);
	REQUIRE(app.waitUntil(
		[&app] { return app.call("metronome.get").at("patterns")[0].at("accents") == Json::array({1, 3, 2, 2}); }));
	app.ui().key(panel, "Escape");
	REQUIRE(app.waitUntil([&app, panel] { return elements(app, "#click-pattern-editor", panel).empty(); }));
}

TEST_CASE("transport click patterns follow signatures during playback and reflect remote pattern changes", "[ui]")
{
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	for (const char* section : {"locators", "locatorRange", "punchPoints", "transportControls", "timeDisplays"})
		app.appUi().docking().setSectionHidden("project", "transport", section, true);
	app.appUi().docking().setSectionHidden("project", "transport", "clickPattern", false);
	app.call("signature.add", {{"bar", 1}, {"numerator", 7}, {"denominator", 8}});
	app.call("metronome.setPattern", {{"numerator", 7}, {"denominator", 8}, {"accents", {1, 0}}});
	REQUIRE(app.waitUntil([&app] { return element(app, "#click-pattern").value("text", "") == "4/4: 4"; }));
	app.call("transport.play");
	app.call("audio.render", {{"frames", 96000}});
	REQUIRE(app.waitUntil([&app] { return element(app, "#click-pattern").value("text", "") == "7/8: 2"; }));
	app.call("transport.stop");
	click(app, "#click-pattern");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#click-pattern-editor").size() == 1; }));
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json options = element(app, "#click-pattern-preset").at("options");
			return std::any_of(
				options.begin(), options.end(), [](const Json& option) { return option.at("value") == "Default"; });
		}));
	choose(app, "#click-pattern-preset", "Default");
	REQUIRE(app.waitUntil([&app] { return value(app, "#click-pattern-count") == "7"; }));
	CHECK(app.call("metronome.get").at("patterns")[0].at("accents") == Json::array({1, 2, 2, 2, 2, 2, 2}));
	app.call("metronome.setPattern", {{"numerator", 7}, {"denominator", 8}, {"accents", {1, 4, 3}}});
	REQUIRE(app.waitUntil([&app] { return value(app, "#click-pattern-count") == "3"; }));
	CHECK(checked(app, "#click-pattern-beat-2-4"));
	CHECK(element(app, "#click-pattern").value("text", "") == "7/8: 3");
}

TEST_CASE("Click Patterns selects new-project defaults independently of the project draft", "[ui]")
{
	test::UiApp app({1024, GENERATE(600, 684)});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.call("metronome.savePatternPreset",
		{{"numerator", 4}, {"denominator", 4}, {"name", "Three & <Quiet>"}, {"accents", {1, 0, 4}}});
	const Json before = app.call("project.get");
	open(app);
	click(app, "#metronome-patterns-tab");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#pattern-default").size() == 1; }));
	CHECK(value(app, "#pattern-default") == "Default");
	choose(app, "#pattern-default", "Three & <Quiet>");
	REQUIRE(app.waitUntil([&app]
		{ return app.call("metronome.patternLibrary").at("signatures")[0].at("default") == "Three & <Quiet>"; }));
	CHECK(value(app, "#pattern-clicks") == "4");
	CHECK(app.call("project.get") == before);
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
	CHECK(app.call("project.get") == before);
	app.call("project.new");
	CHECK(app.call("metronome.get").at("patterns")[0].at("accents") == Json::array({1, 0, 4}));
	open(app);
	click(app, "#metronome-patterns-tab");
	REQUIRE(app.waitUntil([&app] { return value(app, "#pattern-default") == "Three & <Quiet>"; }));
	choose(app, "#pattern-preset", "Three & <Quiet>");
	type(app, "#pattern-name", "Renamed");
	click(app, "#pattern-rename");
	REQUIRE(app.waitUntil([&app] { return value(app, "#pattern-default") == "Renamed"; }));
	click(app, "#pattern-delete");
	REQUIRE(app.waitUntil([&app] { return value(app, "#pattern-default").empty(); }));
	CHECK(value(app, "#pattern-clicks") == "3");
	choose(app, "#pattern-default", "Default");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("metronome.patternLibrary").at("signatures")[0].at("default") == "Default"; }));
	choose(app, "#pattern-default", "");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("metronome.patternLibrary").at("signatures")[0].at("default").is_null(); }));
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
	app.call("project.new");
	CHECK(app.call("metronome.get").at("patterns").empty());
}

TEST_CASE("Click Patterns edits clicks and accent levels as drafts and keeps saved patterns after Cancel", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.65F);
	app.appUi().showProject();
	app.call("metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 0, 3}}});
	const Json before = app.call("metronome.get");
	open(app);
	click(app, "#metronome-patterns-tab");
	REQUIRE(app.waitUntil([&app] { return value(app, "#pattern-clicks") == "3"; }));
	type(app, "#pattern-clicks", "5");
	click(app, "#pattern-name");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#pattern-beat-5-2").size() == 1; }));
	click(app, "#pattern-beat-2-4");
	click(app, "#pattern-beat-4-0");
	type(app, "#pattern-name", "Odd & <Five>");
	click(app, "#pattern-save");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("metronome.patternLibrary").at("signatures")[0].at("patterns").size() == 2; }));
	CHECK(app.call("metronome.get") == before);
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
	open(app);
	click(app, "#metronome-patterns-tab");
	choose(app, "#pattern-preset", "Odd & <Five>");
	REQUIRE(app.waitUntil([&app] { return value(app, "#pattern-clicks") == "5"; }));
	type(app, "#pattern-clicks", "65");
	click(app, "#metronome-ok");
	REQUIRE(app.waitUntil([&app] { return !element(app, "#metronome-message").value("text", "").empty(); }));
	CHECK(app.call("metronome.get") == before);
	type(app, "#pattern-clicks", "4");
	app.call("metronome.setPattern", {{"numerator", 7}, {"denominator", 8}, {"accents", {1, 4}}});
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	const Json after = app.call("metronome.get");
	CHECK(after.at("patterns") ==
		Json::array({{{"numerator", 4}, {"denominator", 4}, {"accents", {1, 4, 3, 0}}},
			{{"numerator", 7}, {"denominator", 8}, {"accents", {1, 4}}}}));
	CHECK(after.at("audio") == before.at("audio"));
	CHECK(after.at("midi") == before.at("midi"));
}

TEST_CASE("Click Patterns adds signatures and renames and removes patterns without changing the current draft", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.65F);
	app.appUi().showProject();
	const Json before = app.call("metronome.get");
	open(app);
	click(app, "#metronome-patterns-tab");
	type(app, "#pattern-numerator", "7");
	type(app, "#pattern-denominator", "8");
	click(app, "#pattern-add-signature");
	REQUIRE(app.waitUntil([&app] { return value(app, "#pattern-signature") == "7/8"; }));
	choose(app, "#pattern-preset", "Default");
	REQUIRE(app.waitUntil([&app] { return value(app, "#pattern-name") == "Default"; }));
	type(app, "#pattern-name", "Seven");
	click(app, "#pattern-rename");
	REQUIRE(app.waitUntil([&app] { return value(app, "#pattern-preset") == "Seven"; }));
	click(app, "#pattern-delete");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("metronome.patternLibrary").at("signatures")[1].at("patterns").empty(); }));
	CHECK(value(app, "#pattern-clicks") == "7");
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get") == before);
}

TEST_CASE("Click Patterns keeps drafts across signatures and updates audition with new patterns", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.65F);
	app.appUi().showProject();
	const Json before = app.call("metronome.get");
	sounds(app);
	click(app, "#click-audition");
	REQUIRE(app.waitUntil([&app] { return app.call("metronome.auditionStatus").at("enabled") == true; }));
	click(app, "#metronome-patterns-tab");
	click(app, "#pattern-new");
	REQUIRE(app.waitUntil([&app] { return value(app, "#pattern-preset") == "Untitled"; }));
	click(app, "#pattern-new");
	REQUIRE(app.waitUntil([&app] { return value(app, "#pattern-preset") == "Untitled 2"; }));
	click(app, "#pattern-beat-2-0");
	type(app, "#pattern-numerator", "7");
	type(app, "#pattern-denominator", "8");
	click(app, "#pattern-add-signature");
	REQUIRE(app.waitUntil([&app] { return value(app, "#pattern-signature") == "7/8"; }));
	choose(app, "#pattern-signature", "4/4");
	CHECK(checked(app, "#pattern-beat-2-0"));
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json commands = app.call("engine.commandLog").at("commands");
			return std::any_of(commands.begin(), commands.end(),
				[](const Json& entry)
				{
					return entry.at("command") == "metronome.audition" && entry.at("parameters").contains("settings") &&
						entry.at("parameters").at("settings").at("patterns") ==
						Json::array({{{"numerator", 4}, {"denominator", 4}, {"accents", {1, 0, 2, 2}}}});
				});
		}));
	CHECK(app.call("metronome.get") == before);
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.auditionStatus").at("enabled") == false);
}

TEST_CASE("Click Sounds saves and loads sound presets as drafts and protects factory sounds", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.65F);
	app.appUi().showProject();
	const Json before = app.call("metronome.get");
	const std::string name = "Soft & <bright>";
	sounds(app);
	type(app, "#click-audio-level", "-9");
	type(app, "#click-frequency-1", "789.25");
	type(app, "#click-midi-channel", "11");
	type(app, "#click-preset-name", name);
	click(app, "#click-preset-save");
	REQUIRE(app.waitUntil([&app] { return app.call("metronome.soundPresets").at("presets").size() == 2; }));
	CHECK(app.call("metronome.get") == before);
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
	sounds(app);
	type(app, "#click-midi-channel", "8");
	choose(app, "#click-sound-preset", name);
	REQUIRE(app.waitUntil([&app] { return std::stod(value(app, "#click-audio-level")) == -9; }));
	CHECK(value(app, "#click-frequency-1") == "789.25");
	CHECK(value(app, "#click-midi-channel") == "8");
	// An edit back to the original value overrides the loaded preset too.
	type(app, "#click-audio-level", "0");
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get").at("audio").at("level") == 0);
	CHECK(app.call("metronome.get").at("audio").at("beeps")[0].at("frequency") == 789.25);
	sounds(app);
	choose(app, "#click-sound-preset", "Default Sounds");
	REQUIRE(app.waitUntil([&app] { return std::stod(value(app, "#click-frequency-1")) == 1500; }));
	CHECK(element(app, "#click-preset-delete").at("attributes").contains("disabled"));
	click(app, "#click-preset-save");
	REQUIRE(app.waitUntil([&app] { return !element(app, "#metronome-message").value("text", "").empty(); }));
	choose(app, "#click-sound-preset", name);
	click(app, "#click-preset-delete");
	REQUIRE(app.waitUntil([&app] { return app.call("metronome.soundPresets").at("presets").size() == 1; }));
	CHECK(value(app, "#click-frequency-1") == "789.25");
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("Click Sounds presets retain custom samples and can clear them with factory sounds", "[ui]")
{
	const test::TempDir dir;
	const auto path = dir.path() / "accent.wav";
	test::Audio audio;
	audio.samples.assign(100, 0.1f);
	test::writeWav(path, audio);
	test::UiApp app({1024, 700});
	app.setDpRatio(0.65F);
	app.appUi().showProject();
	sounds(app);
	click(app, "#click-custom-sounds");
	type(app, "#click-sample-1", path.u8string());
	type(app, "#click-sample-level-1", "-4.5");
	type(app, "#click-preset-name", "Samples");
	click(app, "#click-preset-save");
	REQUIRE(app.waitUntil([&app] { return app.call("metronome.soundPresets").at("presets").size() == 2; }));
	const Json saved = app.call("metronome.soundPresets").at("presets")[1].at("settings");
	CHECK(saved.at("sounds") == "samples");
	CHECK(saved.at("samples")[0].at("path") == path.u8string());
	CHECK(saved.at("samples")[0].at("level") == -4.5);
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
	sounds(app);
	choose(app, "#click-sound-preset", "Samples");
	REQUIRE(app.waitUntil([&app] { return checked(app, "#click-custom-sounds"); }));
	CHECK(value(app, "#click-sample-1") == path.u8string());
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get").at("audio").at("samples")[0].at("path") == path.u8string());
	sounds(app);
	choose(app, "#click-sound-preset", "Default Sounds");
	REQUIRE(app.waitUntil([&app] { return checked(app, "#click-default-sounds"); }));
	click(app, "#click-custom-sounds"); // clearing belongs to the preset even after another source edit
	CHECK(value(app, "#click-sample-1").empty());
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get").at("audio").at("samples")[0].at("path").is_null());
}

TEST_CASE("Click Sounds auditions loaded presets without changing the project or restarting the clock", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.65F);
	app.appUi().showProject();
	app.call("audio.setDevice", {{"sampleRate", 48000}, {"blockSize", 128}, {"captureSeconds", 1}});
	app.call("metronome.saveSoundPreset", {{"name", "Quiet"}, {"settings", {{"level", -12}}}});
	app.call("metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 1, 1, 1}}});
	sounds(app);
	const Json before = app.call("metronome.set", {{"audio", {{"level", -3}}}});
	choose(app, "#click-sound-preset", "Quiet");
	click(app, "#click-audition");
	REQUIRE(app.waitUntil([&app] { return app.call("metronome.auditionStatus").at("enabled") == true; }));
	app.call("audio.render", {{"frames", 128}});
	choose(app, "#click-sound-preset", "Default Sounds");
	auditionLevel(app, 0);
	app.call("audio.render", {{"frames", 24000}});
	const auto samples = app.call("audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 24128}})
							 .at("samples")
							 .get<std::vector<float>>();
	const float first = *std::max_element(samples.begin(), samples.begin() + 128);
	const float second = *std::max_element(samples.begin() + 24000, samples.end());
	REQUIRE(first > 0.01f);
	CHECK(std::abs((second / first) - std::pow(10.0, 12.0 / 20.0)) < 0.001);
	CHECK(app.call("metronome.get") == before);
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("Click Sounds auditions the draft and stops on Stop or closing setup", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.65F);
	app.appUi().showProject();
	const Json settings = app.call("metronome.get");
	const Json transport = app.call("transport.get");
	for (const std::string action : {"#metronome-cancel", "#metronome-ok", "reset"})
	{
		sounds(app);
		type(app, "#click-audio-level", "-12");
		click(app, "#click-audition");
		REQUIRE(app.waitUntil([&app] { return app.call("metronome.auditionStatus").at("enabled") == true; }));
		CHECK(app.call("metronome.get") == settings);
		CHECK(app.call("transport.get") == transport);
		// Invalid edits keep the last valid audition and display the validation error.
		type(app, "#click-audio-level", "7");
		click(app, "#click-midi-channel");
		REQUIRE(app.waitUntil([&app] { return !element(app, "#metronome-message").value("text", "").empty(); }));
		CHECK(app.call("metronome.auditionStatus").at("enabled") == true);
		type(app, "#click-audio-level", "-6");
		click(app, "#click-audition");
		REQUIRE(app.waitUntil([&app] { return app.call("metronome.auditionStatus").at("enabled") == false; }));
		click(app, "#click-audition");
		REQUIRE(app.waitUntil([&app] { return app.call("metronome.auditionStatus").at("enabled") == true; }));
		const Json log = app.call("engine.commandLog").at("commands");
		type(app, "#click-audio-level", "-9");
		click(app, "#click-midi-channel"); // commits the field edit
		auditionLevel(app, -9);
		const Json after = app.call("engine.commandLog").at("commands");
		const auto reads = [](const Json& commands)
		{
			return std::count_if(commands.begin(), commands.end(),
				[](const Json& entry) { return entry.at("command") == "project.get"; });
		};
		CHECK(reads(after) == reads(log));
		if (action == "reset")
			app.call("project.new");
		else
			click(app, action);
		REQUIRE(closed(app));
		CHECK(app.call("metronome.auditionStatus").at("enabled") == false);
		CHECK(app.call("metronome.get").at("audio").at("level") == (action == "#metronome-ok" ? -9 : 0));
		app.call("metronome.set", {{"audio", {{"level", 0}}}});
	}
}

TEST_CASE("Click Sounds live audition plays edited levels without committing settings", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.65F);
	app.appUi().showProject();
	app.call("audio.setDevice", {{"sampleRate", 48000}, {"blockSize", 128}, {"captureSeconds", 1}});
	app.call("metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 1, 1, 1}}});
	sounds(app);
	const Json settings = app.call("metronome.set", {{"audio", {{"level", -3}}}}); // another client's edit
	type(app, "#click-audio-level", "-12");
	click(app, "#click-audition");
	REQUIRE(app.waitUntil([&app] { return app.call("metronome.auditionStatus").at("enabled") == true; }));
	app.call("audio.render", {{"frames", 128}});
	type(app, "#click-audio-level", "-6");
	click(app, "#click-midi-channel");
	auditionLevel(app, -6);
	app.call("audio.render", {{"frames", 24000}});
	const auto samples = app.call("audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 24128}})
							 .at("samples")
							 .get<std::vector<float>>();
	const float first = *std::max_element(samples.begin(), samples.begin() + 128);
	const float second = *std::max_element(samples.begin() + 24000, samples.end());
	REQUIRE(first > 0.01f);
	CHECK(std::abs((second / first) - std::pow(10.0, 6.0 / 20.0)) < 0.001);
	CHECK(app.call("metronome.get") == settings);
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("choosing a click sample updates the running draft audition", "[ui]")
{
	const test::TempDir dir;
	test::Audio audio;
	audio.sampleRate = 48000;
	audio.samples.assign(100, 0.1f);
	const auto firstPath = dir.path() / "first.wav";
	const auto secondPath = dir.path() / "second.wav";
	test::writeWav(firstPath, audio);
	audio.samples.assign(100, 0.2f);
	test::writeWav(secondPath, audio);
	test::UiApp app({1024, 700});
	app.setDpRatio(0.65F);
	app.appUi().showProject();
	app.call("audio.setDevice", {{"sampleRate", 48000}, {"blockSize", 128}, {"captureSeconds", 1}});
	app.call("metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 1, 1, 1}}});
	const Json settings = app.call("metronome.get");
	sounds(app);
	click(app, "#click-custom-sounds");
	type(app, "#click-sample-1", firstPath.u8string());
	click(app, "#click-audition");
	REQUIRE(app.waitUntil([&app] { return app.call("metronome.auditionStatus").at("enabled") == true; }));
	app.call("audio.render", {{"frames", 128}});
	click(app, "#click-browse-1");
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {secondPath}));
	REQUIRE(app.waitUntil(
		[&app, &secondPath]
		{
			const Json commands = app.call("engine.commandLog").at("commands");
			return std::any_of(commands.begin(), commands.end(),
				[&secondPath](const Json& entry)
				{
					return entry.at("command") == "metronome.audition" && entry.at("parameters").contains("settings") &&
						entry.at("parameters").at("settings").at("audio").at("samples")[0].at("path") ==
						secondPath.u8string();
				});
		}));
	app.call("audio.render", {{"frames", 24000}});
	const Json samples = app.call("audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 24128}}).at("samples");
	CHECK(samples[24000].get<float>() == 2.0f * samples[0].get<float>());
	CHECK(app.call("metronome.get") == settings);
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("the count-in switches in the transport bar and panel follow the metronome settings", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.65F);
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	app.call("metronome.set", {{"countIn", {{"enabled", true}, {"bars", 3}}}});
	REQUIRE(app.waitUntil([&app] { return elements(app, "#count-in").size() == 1; }));
	REQUIRE(app.waitUntil([&app] { return checked(app, "#count-in"); }));
	click(app, "#count-in");
	REQUIRE(app.waitUntil([&app] { return app.call("metronome.get").at("countIn").at("enabled") == false; }));
	CHECK(app.call("metronome.get").at("countIn").at("bars") == 3);
	app.ui().key(std::nullopt, "F2");
	REQUIRE(app.appUi().transportPanel() != nullptr);
	const ui::WindowId panel = app.appUi().transportPanel()->id();
	REQUIRE(app.waitUntil([&app, panel] { return !checked(app, "#count-in", panel); }));
	click(app, "#count-in", panel);
	REQUIRE(app.waitUntil([&app] { return checked(app, "#count-in"); }));
	CHECK(app.call("transport.get").at("metronome") == false);
	app.call("project.new");
	REQUIRE(app.waitUntil([&app, panel] { return !checked(app, "#count-in") && !checked(app, "#count-in", panel); }));
	click(app, "#metronome-setup-button", panel);
	REQUIRE(app.waitUntil([&app, panel] { return elements(app, "#metronome-setup", panel).size() == 1; }));
	click(app, "#metronome-sounds-tab", panel);
	click(app, "#click-custom-sounds", panel);
	click(app, "#click-browse-1", panel);
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().fileDialogs().begin()->second.parent == panel);
	CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {}));
}

TEST_CASE("metronome setup's radio buttons show their labels", "[ui]")
{
	// #3365: RmlUi draws no bare text in a flex row, so a label's text needs an element of its own.
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	open(app);
	const Json labels = elements(app, "#metronome-setup label.field input.radio + span");
	const Json radios = elements(app, "#metronome-setup label.field input.radio");
	CHECK(radios.size() >= 3);
	CHECK(labels.size() == radios.size());
	size_t shown = 0;
	for (const Json& label : labels)
		if (label.at("visible").get<bool>())
		{
			++shown;
			CHECK(label.at("box").at("width").get<double>() > 20.0);
		}
	CHECK(shown >= 3); // the count-in's, on the page that shows first
}

TEST_CASE("metronome setup changes the general settings and keeps the click sounds and patterns", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.85F);
	app.appUi().showProject();
	const Json bus = app.call("bus.add", {{"direction", "output"}, {"name", "Click"}, {"format", "stereo"}}).at("bus");
	app.call("metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 0, 3}}});
	const Json before = app.call("metronome.get");
	const Json history = app.call("history.get");
	open(app);
	CHECK(checked(app, "#click-audio"));
	CHECK(!checked(app, "#click-midi"));
	CHECK(value(app, "#count-in-bars") == "1");
	click(app, "#click-active");
	click(app, "#click-audio");
	click(app, "#click-midi");
	click(app, "#click-playing");
	click(app, "#click-recording");
	click(app, "#click-count-in");
	type(app, "#count-in-bars", "3");
	click(app, "#count-in-custom");
	type(app, "#count-in-numerator", "7");
	type(app, "#count-in-denominator", "8");
	click(app, "#click-output-" + bus.at("id").dump());
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	const Json after = app.call("metronome.get");
	CHECK(after.at("audio").at("enabled") == false);
	CHECK(after.at("audio").at("outputs") == Json::array({bus.at("id")}));
	CHECK(after.at("midi").at("enabled") == true);
	CHECK(after.at("whilePlaying") == false);
	CHECK(after.at("whileRecording") == false);
	CHECK(after.at("countIn") ==
		Json({{"enabled", true}, {"bars", 3}, {"signature", "custom"},
			{"customSignature", {{"numerator", 7}, {"denominator", 8}}}}));
	CHECK(after.at("patterns") == before.at("patterns"));
	CHECK(after.at("audio").at("beeps") == before.at("audio").at("beeps"));
	CHECK(app.call("transport.get").at("metronome") == true);
	CHECK(app.call("history.get") == history);
	open(app);
	CHECK(value(app, "#count-in-bars") == "3");
	CHECK(checked(app, "#count-in-custom"));
	click(app, "#count-in-project");
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get").at("countIn").at("signature") == "project");
}

TEST_CASE("metronome setup cancels changes and reports invalid count-ins without applying them", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.85F);
	app.appUi().showProject();
	const Json before = app.call("metronome.get");
	open(app);
	click(app, "#click-active");
	click(app, "#click-playing");
	type(app, "#count-in-bars", "0");
	click(app, "#metronome-ok");
	REQUIRE(app.waitUntil([&app] { return !element(app, "#metronome-message").value("text", "").empty(); }));
	CHECK(app.call("metronome.get") == before);
	CHECK(app.call("transport.get").at("metronome") == false);
	type(app, "#count-in-bars", "16");
	click(app, "#count-in-custom");
	type(app, "#count-in-denominator", "3");
	click(app, "#metronome-ok");
	CHECK(app.call("metronome.get") == before);
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
	open(app);
	CHECK(value(app, "#count-in-bars") == "1");
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("metronome setup preserves untouched remote edits and closes when the project changes", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.85F);
	app.appUi().showProject();
	const Json bus =
		app.call("bus.add", {{"direction", "output"}, {"name", "Click & Cue"}, {"format", "stereo"}}).at("bus");
	app.call("metronome.set", {{"audio", {{"outputs", {bus.at("id")}}}}});
	click(app, "#menu-bar button[menu=transport-menu]");
	click(app, "#transport-menu > menuitem[command=\"window.metronomeSetup\"]");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#metronome-setup").size() == 1; }));
	CHECK(checked(app, "#click-output-" + bus.at("id").dump()));
	// Bringing the open dialog forward keeps its edits.
	type(app, "#count-in-bars", "16");
	open(app);
	CHECK(value(app, "#count-in-bars") == "16");
	CHECK(elements(app, "#metronome-setup").size() == 1);
	app.call("metronome.set",
		{{"whilePlaying", false}, {"audio", {{"level", -12}}},
			{"countIn", {{"enabled", true}, {"signature", "project"}}}});
	app.call("metronome.setPattern", {{"numerator", 3}, {"denominator", 4}, {"accents", {1, 0, 4}}});
	const Json remote = app.call("metronome.get");
	click(app, "#click-output-" + bus.at("id").dump());
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	Json expected = remote;
	expected["audio"]["outputs"] = Json::array();
	expected["countIn"]["bars"] = 16;
	CHECK(app.call("metronome.get") == expected);
	open(app);
	app.call("project.new");
	REQUIRE(closed(app));
}

TEST_CASE("metronome click sounds edit every accent and keep the general settings", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.85F);
	app.appUi().showProject();
	app.call("metronome.set", {{"countIn", {{"enabled", true}, {"bars", 3}}}});
	const Json before = app.call("metronome.get");
	const Json history = app.call("history.get");
	sounds(app);
	type(app, "#click-midi-channel", "10");
	type(app, "#click-audio-level", "-9");
	for (int accent = 1; accent <= 4; ++accent)
	{
		const std::string suffix = std::to_string(accent);
		type(app, "#click-frequency-" + suffix, std::to_string(500 * accent));
		type(app, "#click-beep-level-" + suffix, std::to_string(-3 * accent));
		type(app, "#click-note-" + suffix, std::to_string(40 + accent));
		type(app, "#click-velocity-" + suffix, std::to_string(120 - accent));
	}
	click(app, "#metronome-general-tab");
	CHECK(value(app, "#count-in-bars") == "3");
	click(app, "#metronome-sounds-tab");
	CHECK(value(app, "#click-frequency-4") == "2000");
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	const Json after = app.call("metronome.get");
	CHECK(after.at("audio").at("level") == -9);
	CHECK(after.at("midi").at("channel") == 10);
	for (int accent = 1; accent <= 4; ++accent)
	{
		const auto index = static_cast<size_t>(accent - 1);
		CHECK(after.at("audio").at("beeps")[index] == Json({{"frequency", 500 * accent}, {"level", -3 * accent}}));
		CHECK(after.at("midi").at("notes")[index].at("note") == 40 + accent);
		CHECK(after.at("midi").at("notes")[index].at("velocity") == (120.0 - accent) / 127.0);
	}
	CHECK(after.at("countIn") == before.at("countIn"));
	CHECK(after.at("patterns") == before.at("patterns"));
	CHECK(after.at("audio").at("samples") == before.at("audio").at("samples"));
	CHECK(app.call("history.get") == history);
}

TEST_CASE("metronome click sounds choose custom files and discard late picker answers", "[ui]")
{
	const test::TempDir dir;
	const auto file = dir.path() / "click & accent.wav";
	test::Audio audio;
	audio.samples.assign(100, 0.1F);
	test::writeWav(file, audio);
	test::UiApp app({1024, 700});
	app.setDpRatio(0.85F);
	app.appUi().showProject();
	const Json before = app.call("metronome.get");
	sounds(app);
	click(app, "#click-custom-sounds");
	const Json pathBox = element(app, "#click-sample-1").at("box");
	const Json browseBox = element(app, "#click-browse-1").at("box");
	const Json levelBox = element(app, "#click-sample-level-1").at("box");
	CHECK(pathBox.at("x").get<int>() + pathBox.at("width").get<int>() <= browseBox.at("x").get<int>());
	CHECK(browseBox.at("x").get<int>() + browseBox.at("width").get<int>() <= levelBox.at("x").get<int>());
	click(app, "#click-browse-1");
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file}));
	REQUIRE(app.waitUntil([&app, &file] { return value(app, "#click-sample-1") == file.u8string(); }));
	type(app, "#click-sample-level-1", "-4.5");
	click(app, "#click-default-sounds");
	click(app, "#click-custom-sounds");
	CHECK(value(app, "#click-sample-1") == file.u8string());
	CHECK(app.call("metronome.get") == before);
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	const Json saved = app.call("metronome.get");
	CHECK(saved.at("audio").at("sounds") == "samples");
	CHECK(saved.at("audio").at("samples")[0] == Json({{"path", file.u8string()}, {"level", -4.5}}));
	sounds(app);
	type(app, "#click-sample-1", "");
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get").at("audio").at("samples")[0].at("path").is_null());
	sounds(app);
	click(app, "#click-browse-2");
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	const uint64_t picker = app.shell().fileDialogs().begin()->first;
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
	sounds(app);
	CHECK(app.shell().answerFileDialog(picker, {file}));
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().empty(); }));
	CHECK(value(app, "#click-sample-2").empty());
}

TEST_CASE("metronome click sounds route to output ports or instruments and disconnect either", "[ui]")
{
	auto dummy = std::make_unique<midi::DummyBackend>();
	dummy->addLoopback("Click");
	dummy->addLoopback("Hidden");
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(dummy));
	test::UiApp app({1024, 700}, std::move(backends));
	app.setDpRatio(0.85F);
	app.appUi().showProject();
	app.call("midi.setPort", {{"backend", "dummy"}, {"id", "Click"}, {"input", false}, {"showAs", "Timing & Notes"}});
	app.call("midi.setPort", {{"backend", "dummy"}, {"id", "Hidden"}, {"input", false}, {"visible", false}});
	const Json track = app.call("track.add", {{"type", "instrument"}, {"name", "Click Instrument"}});
	const std::string instrument = "instrument:" + track.at("channel").at("id").dump();
	sounds(app);
	const std::string options = element(app, "#click-midi-destination").at("options").dump();
	CHECK(options.find("Timing & Notes") != std::string::npos);
	CHECK(options.find("Hidden") == std::string::npos);
	CHECK(options.find("/in/") == std::string::npos);
	choose(app, "#click-midi-destination", "port:dummy/out/Click");
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get").at("midi").at("port") == "dummy/out/Click");
	sounds(app);
	choose(app, "#click-midi-destination", instrument);
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get").at("midi").at("destination") == track.at("channel").at("id"));
	CHECK(app.call("metronome.get").at("midi").at("port").get<std::string>().empty());
	sounds(app);
	choose(app, "#click-midi-destination", "");
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get").at("midi").at("destination").is_null());
	app.call("metronome.set", {{"midi", {{"port", "dummy/out/Unplugged"}}}});
	sounds(app);
	CHECK(value(app, "#click-midi-destination") == "port:dummy/out/Unplugged");
	type(app, "#click-midi-channel", "16");
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get").at("midi").at("port") == "dummy/out/Unplugged");
	sounds(app);
	choose(app, "#click-midi-destination", "");
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get").at("midi").at("port").get<std::string>().empty());
	const Json before = app.call("metronome.get");
	sounds(app);
	choose(app, "#click-midi-destination", instrument);
	app.call("track.remove", {{"track", track.at("track").at("id")}});
	click(app, "#metronome-ok");
	CHECK(!elements(app, "#metronome-setup").empty());
	CHECK(app.call("metronome.get") == before);
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("metronome click sounds validate edits before applying either page", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.85F);
	app.appUi().showProject();
	const Json before = app.call("metronome.get");
	open(app);
	click(app, "#click-active");
	click(app, "#metronome-sounds-tab");
	for (const auto& [field, invalid] : std::vector<std::pair<std::string, std::string>>{{"#click-frequency-1", "5"},
			 {"#click-beep-level-2", "7"}, {"#click-audio-level", "bad"}, {"#click-midi-channel", "17"},
			 {"#click-note-3", "128"}, {"#click-velocity-4", "-1"}})
	{
		const std::string original = value(app, field);
		type(app, field, invalid);
		click(app, "#metronome-ok");
		CHECK(!elements(app, "#metronome-setup").empty());
		CHECK(!element(app, "#metronome-message").value("text", "").empty());
		CHECK(app.call("metronome.get") == before);
		CHECK(app.call("transport.get").at("metronome") == false);
		type(app, field, original);
	}
	click(app, "#click-custom-sounds");
	type(app, "#click-sample-4", "no such click.wav");
	click(app, "#metronome-ok");
	CHECK(app.call("metronome.get") == before);
	CHECK(app.call("transport.get").at("metronome") == false);
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("metronome click sounds preserve precision and untouched remote accent fields", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.85F);
	app.appUi().showProject();
	app.call("metronome.set",
		{{"audio", {{"beeps", {{{"frequency", 1234.56789}}}}}}, {"midi", {{"notes", {{{"velocity", 0.123456789}}}}}}});
	sounds(app);
	type(app, "#click-beep-level-1", "-9");
	app.call("metronome.set",
		{{"audio", {{"beeps", {{{"frequency", 1900.12345}}}}}},
			{"midi", {{"notes", {Json::object(), {{"note", 49}}}}}}});
	Json expected = app.call("metronome.get");
	expected["audio"]["beeps"][0]["level"] = -9;
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get") == expected);
	sounds(app);
	type(app, "#click-midi-channel", "5");
	click(app, "#click-custom-sounds");
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get") == expected);
}
