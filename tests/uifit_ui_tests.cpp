// SPDX-License-Identifier: GPL-3.0-or-later
// UI tests that texts fit where the shared style sheets put them, whatever their length: menus with their keys, the
// labels and drop-down lists of the inspector, the track list's name field, the format tags of the plugin selectors,
// and the lines that set strips apart from the zones.
#include "uiapp.h"

#include "engine/plugins/hostmanager.h"
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/eventdisplay.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/ElementUtilities.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;

namespace
{
	void step(test::UiApp& app)
	{
		app.shell().step(std::chrono::milliseconds(0));
	}

	Rml::ElementList all(test::UiApp& app, const std::string& selector)
	{
		Rml::ElementList found;
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			context.GetDocument(i)->QuerySelectorAll(found, selector);
		return found;
	}

	Rml::Element& one(test::UiApp& app, const std::string& selector)
	{
		INFO(selector);
		const Rml::ElementList found = all(app, selector);
		REQUIRE(found.size() == 1);
		return *found[0];
	}

	void setLanguage(test::UiApp& app, const std::string& language)
	{
		if (language == "en")
			return;
		app.call("settings.set", {{"key", "ui.language"}, {"value", language}});
		app.restart();
	}

	void setTheme(test::UiApp& app, const std::string& theme)
	{
		app.call("settings.set", {{"key", "ui.theme"}, {"value", theme}});
		REQUIRE(app.waitUntil([&] { return app.shell().theme() == theme; }));
		step(app);
	}

	float left(Rml::Element& element)
	{
		return element.GetAbsoluteOffset(Rml::BoxArea::Border).x;
	}

	float right(Rml::Element& element)
	{
		return left(element) + element.GetBox().GetSize(Rml::BoxArea::Border).x;
	}

	// Where the texts of the element's own children, and of their spans, end.
	float textEnd(Rml::Element& element)
	{
		float end = left(element);
		for (int i = 0; i < element.GetNumChildren(); ++i)
		{
			Rml::Element& child = *element.GetChild(i);
			if (auto* text = dynamic_cast<Rml::ElementText*>(&child); text != nullptr)
				end = std::max(end,
					text->GetAbsoluteOffset(Rml::BoxArea::Border).x +
						static_cast<float>(Rml::ElementUtilities::GetStringWidth(&element, text->GetText())));
			else if (child.GetTagName() == "span" && !child.IsClassSet("menu-keys"))
				end = std::max(end, textEnd(child));
		}
		return end;
	}

	// The tooltip's text with the mouse resting on the element.
	std::string tooltip(test::UiApp& app, const std::string& selector)
	{
		app.ui().move(std::nullopt, {selector, 0, std::nullopt});
		const auto shown = [&app]
		{
			const Json found = app.ui().dom(std::nullopt, "tooltip", 0).at("elements");
			return !found.empty() && found.at(0).at("visible") == true;
		};
		REQUIRE(app.waitUntil(shown));
		return app.ui().dom(std::nullopt, "tooltip", 0).at("elements").at(0).at("text").get<std::string>();
	}

	void openSections(test::UiApp& app)
	{
		const Rml::ElementList headers = all(app, ".inspector .section-header");
		for (Rml::Element* header : headers)
			if (header->IsVisible(true))
				if (const Rml::Element* body = header->GetNextSibling(); body != nullptr && !body->IsVisible())
					header->Click();
		step(app);
	}
}

TEST_CASE("every menu is wide enough for its labels, a gap and their keys (#3164)", "[ui]")
{
	const std::string language = GENERATE("en", "de");
	INFO(language);
	test::UiApp app({1024, 684}); // CI's Windows and macOS windows get no higher
	setLanguage(app, language);
	app.appUi().showProject();
	step(app);
	size_t withKeys = 0;
	// All open at once, so that one layout does for all of them, submenus included, which show beside their item. An
	// item with a submenu can be hidden until its menu has a use for it, such as Assign to Modulator (#187).
	const Rml::ElementList menus = all(app, "menu");
	for (Rml::Element* menu : menus)
	{
		menu->SetClass("open", true);
		if (Rml::Element* item = menu->GetParentNode(); item != nullptr && item->GetTagName() == "menuitem")
			item->SetClass("hidden", false);
	}
	app.main().context().Update();
	for (const Rml::Element* menu : menus)
	{
		for (int i = 0; i < menu->GetNumChildren(); ++i)
		{
			Rml::Element& item = *menu->GetChild(i);
			if (item.GetTagName() != "menuitem" || !item.IsVisible())
				continue;
			INFO(menu->GetId() << ": " << item.GetInnerRML().substr(0, 200));
			const float end = textEnd(item);
			CHECK(end <= right(item) + 0.5F);
			for (int part = 0; part < item.GetNumChildren(); ++part)
				if (Rml::Element& keys = *item.GetChild(part);
					keys.IsClassSet("menu-keys") && !keys.GetInnerRML().empty())
				{
					++withKeys;
					// The gap is the keys' own padding.
					CHECK(end <= left(keys) + 0.5F);
					CHECK(keys.GetAbsoluteOffset(Rml::BoxArea::Border).y <
						item.GetAbsoluteOffset(Rml::BoxArea::Border).y + item.GetBox().GetSize().y);
				}
		}
	}
	for (Rml::Element* menu : menus)
		menu->SetClass("open", false);
	CHECK(withKeys > 50);
	// The submenu of the ticket, for a look.
	app.ui().click(
		std::nullopt, {"#menu-bar button[menu=transport-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.ui().move(std::nullopt, {"#locators-submenu", 0, std::nullopt});
	step(app);
	app.screenshot("uifit-locators-" + language, {1024, 684});
}

TEST_CASE("the transport bar shows by default, set apart from the event display in every theme (#3161, #3163)", "[ui]")
{
	test::UiApp app({1024, 684});
	app.appUi().showProject();
	step(app);
	ui::Docking& docking = app.appUi().docking();
	Rml::Element& bar = one(app, "#transport-bar");
	REQUIRE(bar.IsVisible(true));
	Rml::Element& zones = one(app, ".docking .zones");
	const auto box = [](Rml::Element& element) { return element.GetBox(); };
	const auto top = [](Rml::Element& element) { return element.GetAbsoluteOffset(Rml::BoxArea::Border).y; };
	for (const std::string place : {"bottom", "top"})
	{
		docking.setStripPlace("project", "transportBar", place);
		REQUIRE(app.waitUntil([&] { return (top(bar) > top(zones)) == (place == "bottom"); }));
		for (const std::string& theme : test::themes(GNUBASE_RESOURCES_DIR))
		{
			INFO(place << ", " << theme);
			setTheme(app, theme);
			// The bar lies on the window's background, the zones are panels with an edge of their own (#3365), below
			// them with a gap between.
			Rml::Element& zone = one(app, "#main-zone");
			const Rml::Property* skin = zone.GetProperty("decorator");
			REQUIRE(skin != nullptr);
			CHECK(skin->ToString().find("panel.svg") != std::string::npos);
			CHECK(bar.GetComputedValues().background_color() ==
				bar.GetOwnerDocument()->GetComputedValues().background_color());
			if (place == "bottom")
				CHECK(top(bar) - (top(zone) + box(zone).GetSize(Rml::BoxArea::Border).y) >= 4.0F);
			if (theme != "high-contrast") // black on black, set apart by the panels' white edge
				CHECK(bar.GetComputedValues().background_color() !=
					one(app, "#event-display").GetComputedValues().background_color());
			app.screenshot(std::string("uifit-transport-").append(place).append("-").append(theme), {1024, 684});
		}
	}
}

TEST_CASE("the Transport menu shows and hides the transport bar and the transport panel (#3161)", "[ui]")
{
	test::UiApp app({1400, 800});
	app.appUi().showProject();
	step(app);
	const auto choose = [&app](const std::string& item)
	{
		app.ui().click(
			std::nullopt, {"#menu-bar button[menu=transport-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		step(app);
		INFO(item);
		CHECK(!one(app, item + " .menu-keys").GetInnerRML().empty());
		const bool checked = one(app, item).IsClassSet("checked");
		app.ui().click(std::nullopt, {item, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		return checked;
	};
	const auto shown = [&app] { return one(app, "#transport-bar").IsVisible(true); };
	const std::string bar = "#transport-menu > menuitem[toggle=transportBar]";
	CHECK(choose(bar));
	REQUIRE(app.waitUntil([&] { return !shown(); }));
	// A layout that hides it keeps hiding it.
	app.restart();
	app.appUi().showProject();
	step(app);
	CHECK(!shown());
	CHECK(!choose(bar));
	REQUIRE(app.waitUntil(shown));

	CHECK(app.appUi().transportPanel() == nullptr);
	choose("#transport-menu > menuitem[command=\"window.transportPanel\"]");
	CHECK(app.waitUntil([&app] { return app.appUi().transportPanel() != nullptr; }));
}

TEST_CASE("the labels and lists of the inspector show on one line, cut off ones with a tooltip (#3169, #3170)", "[ui]")
{
	const std::string language = GENERATE("en", "de");
	const float dpRatio = GENERATE(1.0F, 1.5F);
	INFO(language << ", dp ratio " << dpRatio);
	test::UiApp app({1000, 684});
	setLanguage(app, language);
	app.setDpRatio(dpRatio);
	app.appUi().showProject();
	app.appUi().docking().open("inspector");
	const std::string name = "Channel 1 Oscillator 1 Wavetable Position";
	const auto track = app.call("track.add", {{"type", "instrument"}, {"name", name}}).at("track").at("id");
	const auto audio = app.call("track.add", {{"type", "audio"}, {"name", name}}).at("track").at("id");
	app.call(
		"quickControl.assign", {{"track", track}, {"slot", 0}, {"target", {{"type", "volume"}, {"track", audio}}}});
	size_t labels = 0;
	for (const Json& each : {audio, track})
	{
		const std::string selector = ".track-list listitem[value=\"" + each.dump() + "\"] .track-name";
		REQUIRE(app.waitUntil([&] { return all(app, selector).size() == 1; }));
		step(app);
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		for (const char* section : {"modifiers", "quickControls"})
			app.appUi().docking().setSectionHidden("project", "inspector", section, false);
		step(app);
		openSections(app);
		for (const char* texts : {".inspector .inspector-row .inspector-label", ".inspector select selectvalue"})
			for (Rml::Element* label : all(app, texts))
			{
				if (!label->IsVisible(true) || label->GetTagName() == "textdisplay")
					continue;
				++labels;
				INFO(label->GetInnerRML());
				const auto& computed = label->GetComputedValues();
				CHECK(computed.white_space() == Rml::Style::WhiteSpace::Nowrap);
				CHECK(computed.text_overflow() == Rml::Style::TextOverflow::Ellipsis);
				if (Rml::Element* control = label->GetNextSibling())
					CHECK(right(*label) < left(*control));
			}
	}
	CHECK(labels > 20);

	// The instrument track is selected: the section's labels all fit at the inspector's default width.
	for (Rml::Element* label : all(app, ".inspector [section=modifiers] .inspector-label"))
	{
		INFO(label->GetInnerRML());
		CHECK(label->GetScrollWidth() <= label->GetClientWidth());
	}
	const std::string select = ".inspector select[control=quickControl-0]";
	one(app, select).ScrollIntoView();
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, select).find(name) != std::string::npos; }));
	step(app);
	// RmlUi lays out a list's selected text when it draws the list, and only then is the text cut off.
	app.screenshot("uifit-inspector-" + language + (dpRatio > 1.0F ? "-150" : ""), {600, 400});
	CHECK_THAT(tooltip(app, select), ContainsSubstring(name));
}

TEST_CASE("zero-padded positions fit their displays (#3162)", "[ui]")
{
	test::UiApp app({1024, 684});
	ui::EventDisplay& display = app.appUi().showProject();
	app.appUi().docking().setVisible("project", "infoLine", true);
	const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id");
	const auto part =
		app.call("midiPart.add", {{"track", track}, {"position", time::g_ticksPerQuarter}, {"length", 480}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	app.call("track.add", {{"type", "ruler"}});
	REQUIRE(app.waitUntil([&] { return all(app, "#track-list textdisplay.time-offset").size() == 1; }));
	display.select({part});
	REQUIRE(app.waitUntil(
		[&app]
		{
			return one(app, "#info-line textdisplay[field=start]").GetAttribute<Rml::String>("value", "") ==
				"0001.02.01.000";
		}));
	for (const std::string& theme : test::themes(GNUBASE_RESOURCES_DIR))
	{
		setTheme(app, theme);
		size_t positions = 0;
		for (Rml::Element* shown : all(app, "textdisplay"))
		{
			const auto text = shown->GetAttribute<Rml::String>("value", "");
			if (!shown->IsVisible(true) || std::count(text.begin(), text.end(), '.') != 3)
				continue;
			++positions;
			INFO(theme << ": " << shown->GetAddress() << ", " << text);
			CHECK(text.size() == 14);
			CHECK(
				static_cast<float>(Rml::ElementUtilities::GetStringWidth(shown, text)) <= shown->GetBox().GetSize().x);
		}
		CHECK(positions >= 6); // three on the info line, the ruler track's offset and at least two locators
	}
}

TEST_CASE("the track list's name field shows the whole name, centred (#3166)", "[ui]")
{
	test::UiApp app({1000, 684});
	app.appUi().showProject();
	std::vector<std::string> rows;
	for (const char* type : {"audio", "instrument", "midi", "folder", "marker"})
		rows.push_back(app.call("track.add", {{"type", type}}).at("track").at("id").dump());
	for (const std::string& theme : test::themes(GNUBASE_RESOURCES_DIR))
	{
		setTheme(app, theme);
		for (const std::string& id : rows)
		{
			INFO(theme << ", " << id);
			const std::string row = ".track-list listitem[value=\"" + id + "\"]";
			REQUIRE(app.waitUntil([&] { return all(app, row).size() == 1; }));
			step(app);
			app.ui().click(std::nullopt, {row + " .track-name", 0, std::nullopt}, ui::MouseButton::Left, 2, {});
			step(app);
			Rml::Element& field = one(app, row + " .track-name-field");
			REQUIRE(field.IsVisible(true));
			const Rml::Box& box = field.GetBox();
			const float content = box.GetSize().y;
			CHECK(field.GetLineHeight() <= content + 0.5F);
			CHECK(std::abs(box.GetEdge(Rml::BoxArea::Padding, Rml::BoxEdge::Top) -
					  box.GetEdge(Rml::BoxArea::Padding, Rml::BoxEdge::Bottom)) <= 1.0F);
			CHECK(content >= field.GetComputedValues().font_size() * 1.3F); // room for its descenders
			if (id == rows[1])
				app.screenshot("uifit-rename-" + theme, {600, 400});
			app.ui().key(std::nullopt, "Escape");
			step(app);
		}
	}
}

TEST_CASE("the lower edges of tracks and automation tracks show the resize cursor and drag (#3167)", "[ui]")
{
	test::UiApp app({1000, 684});
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	const auto track = app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	app.call("automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}});
	const std::string row = ".track-list listitem[value=\"" + std::to_string(track) + "\"]";
	const auto cursorAt = [&app](ui::Point at)
	{
		app.ui().move(std::nullopt, {"", 0, at});
		step(app);
		return std::string(app.main().context().GetHoverElement()->GetComputedValues().cursor());
	};
	const auto drag = [&app](ui::Point from)
	{
		const ui::Point to{from.x, from.y + 30};
		app.ui().press(std::nullopt, {"", 0, from}, ui::MouseButton::Left, {});
		app.ui().move(std::nullopt, {"", 0, to});
		app.ui().release(std::nullopt, {"", 0, to}, ui::MouseButton::Left);
		step(app);
	};
	const auto bottom = [&](const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 0).at("elements").at(0).at("box");
		return ui::Point{found.at("x").get<int>() + 5, found.at("y").get<int>() + found.at("height").get<int>() - 2};
	};
	REQUIRE(app.waitUntil([&] { return all(app, row).size() == 1; }));
	step(app);

	const ui::Point edge = bottom(row);
	CHECK(cursorAt({edge.x, edge.y - 10}) != "ns-resize");
	CHECK(cursorAt(edge) == "ns-resize");
	const double height = display.trackHeight(track);
	drag(edge);
	CHECK(display.trackHeight(track) == height + 30);

	display.showAutomation(track, true);
	REQUIRE(app.waitUntil([&] { return all(app, row + " .automation-row").size() == 1; }));
	step(app);
	const ui::Point lane = bottom(row + " .automation-row");
	const ui::Point own{edge.x, edge.y + 30};
	CHECK(cursorAt(own) == "ns-resize");
	CHECK(cursorAt({lane.x, lane.y - 10}) != "ns-resize");
	CHECK(cursorAt(lane) == "ns-resize");
	const auto automation = display.laneAutomation().at(1);
	const double laneHeight = display.automationHeight(automation);
	drag(lane);
	CHECK(display.automationHeight(automation) == laneHeight + 30);
	drag(own);
	CHECK(display.trackHeight(track) == height + 60);
	cursorAt({edge.x, 5}); // off the list
	CHECK(all(app, "#track-list [pointer]").empty());
}

TEST_CASE("the plugin selectors show each plugin's format (#3165)", "[ui]")
{
	test::UiApp app({1024, 684});
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	Json paths = Json::array();
	for (const char* name : {"gain.test", "synth.test"})
	{
		const std::filesystem::path file = dir.path() / name;
		std::ofstream(file, std::ios::binary | std::ios::trunc) << "plugin";
		paths.push_back(file.u8string());
	}
	app.call("plugins.scan", {{"paths", paths}, {"timeout", 30000}});
	REQUIRE(app.waitUntil(
		[&app] { return app.call("plugins.get").at("plugins").dump().find("test:synth") != std::string::npos; }));
	app.appUi().showProject();
	app.appUi().docking().open("inspector");
	const auto track = app.call("track.add", {{"type", "instrument"}}).at("track").at("id").dump();
	const std::string name = ".track-list listitem[value=\"" + track + "\"] .track-name";
	REQUIRE(app.waitUntil([&] { return all(app, name).size() == 1; }));
	step(app);
	app.ui().click(std::nullopt, {name, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	const auto textOf = [&app](const std::string& select, const std::string& value) -> std::string
	{
		for (const Json& option : test::selectOptions(app, select))
			if (option.at("value") == value)
				return option.at("text").get<std::string>();
		return {};
	};
	const std::string instrument = ".inspector select[control=instrument]";
	REQUIRE(
		app.waitUntil([&] { return all(app, instrument).size() == 1 && !textOf(instrument, "test:synth").empty(); }));
	CHECK_THAT(textOf(instrument, "test:synth"), ContainsSubstring(" TEST"));
	CHECK_THAT(textOf(instrument, "sampler"), ContainsSubstring(" Built-in"));

	app.ui().click(std::nullopt, {"#add-track", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return !all(app, "#track-types").empty(); }));
	app.ui().click(std::nullopt, {"#type-instrument", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return !all(app, "#track-instrument").empty(); }));
	CHECK_THAT(textOf("#track-instrument", "test:synth"), ContainsSubstring(" TEST"));
	CHECK_THAT(textOf("#track-instrument", "sampler"), ContainsSubstring(" Built-in"));
	step(app);
	app.ui().click(std::nullopt, {"#track-instrument", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	step(app);
	app.screenshot("uifit-add-track", {1024, 684});
}
