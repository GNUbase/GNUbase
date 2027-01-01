// SPDX-License-Identifier: GPL-3.0-or-later
// The inspector's Quick Controls section (#195, reference manual pp. 1007-1010, docs/features/quick-controls.md) in
// the app's project window, driven with ui::Automation as MCP's UI tools drive them: a row per slot assigns a
// parameter of the track's channel and shows its value, Remove All QC Assignments clears the slots, and changes from
// another client show.
#include "testutils/testutils.h"
#include "uiapp.h"

#include "engine/engine.h"
#include "engine/processors/midieffects.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/rmlui.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementUtilities.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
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

	Json element(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	bool hasClass(test::UiApp& app, const std::string& selector, const std::string& name)
	{
		const Json classes = element(app, selector).value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), name) != classes.end();
	}

	std::string attribute(test::UiApp& app, const std::string& selector, const std::string& name)
	{
		const Json attributes = element(app, selector).value("attributes", Json::object());
		return attributes.contains(name) ? attributes.at(name).get<std::string>() : std::string();
	}

	// The project window at a dp ratio of 1 with the inspector shown.
	struct Window
	{
		explicit Window(int width = 1200)
			: app{{width, 600}, midi::makeBackends()}, display(app.appUi().showProject()),
			  list(*app.appUi().trackList())
		{
			app.setDpRatio(1.0F);
			app.appUi().docking().setVisible("project", "infoLine", true);
			app.appUi().docking().open("inspector");
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			return app.call(command, parameters);
		}

		uint64_t addTrack(const Json& parameters)
		{
			return call("track.add", parameters).at("track").at("id").get<uint64_t>();
		}

		Json find(const char* list, uint64_t id)
		{
			const Json objects = call("project.get").at(list);
			const auto found = std::find_if(
				objects.begin(), objects.end(), [id](const Json& object) { return object.at("id") == id; });
			REQUIRE(found != objects.end());
			return *found;
		}

		Json channel(uint64_t track) { return find("channels", find("tracks", track).at("channel").get<uint64_t>()); }

		void click(const std::string& selector, ui::MouseButton button = ui::MouseButton::Left, int count = 1)
		{
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, button, count, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Double-clicks a value field, types into it and presses Enter.
		void type(const std::string& selector, const std::string& text)
		{
			click(selector, ui::MouseButton::Left, 2);
			app.ui().key(std::nullopt, "Mod+A");
			app.ui().text(std::nullopt, text);
			app.ui().key(std::nullopt, "Enter");
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Chooses the option steps down (negative: up) from the one selected in the drop-down list.
		void choose(const std::string& selector, int steps)
		{
			click(selector);
			for (int i = 0; i < std::abs(steps); ++i)
				app.ui().key(std::nullopt, steps > 0 ? "Down" : "Up");
			click(selector);
		}

		// How many options a drop-down list has.
		int optionCount(const std::string& selector)
		{
			Rml::Context& context = app.main().context();
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				if (auto* select =
						dynamic_cast<Rml::ElementFormControlSelect*>(context.GetDocument(i)->QuerySelector(selector)))
					return select->GetNumOptions();
			return 0;
		}

		// Whether the one element the selector matches shows the value; waits for it, also while the control is
		// rebuilt.
		bool shows(const std::string& selector, const std::string& value)
		{
			return app.waitUntil(
				[&]
				{
					const Json found = elements(app, selector);
					if (found.size() != 1)
						return false;
					const Json attributes = found[0].value("attributes", Json::object());
					return attributes.contains("value") && attributes.at("value") == value;
				});
		}

		test::UiApp app;
		ui::EventDisplay& display;
		ui::TrackList& list;
	};

	// The Quick Controls section's selector prefix.
	std::string section()
	{
		return ".inspector [section=quickControls] ";
	}

	// The one Rml element the selector matches, in any of the context's documents.
	Rml::Element* findElement(test::UiApp& app, const std::string& selector)
	{
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (Rml::Element* found = context.GetDocument(i)->QuerySelector(selector))
				return found;
		return nullptr;
	}
}

TEST_CASE("the inspector's Quick Controls section assigns parameters to slots and changes their values", "[ui]")
{
	Window window;
	const uint64_t keys = window.addTrack({{"type", "audio"}, {"name", "Keys"}});
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK_FALSE(hasClass(window.app, section(), "unavailable"));
	const std::string slot0 = section() + "select[control=quickControl-0]";
	const std::string slot1 = section() + "select[control=quickControl-1]";

	// The slots start empty, with the track's parameters to assign in the list.
	REQUIRE(window.app.waitUntil([&] { return window.optionCount(slot0) > 1; }));
	CHECK(attribute(window.app, slot0, "value") == "");
	CHECK(elements(window.app, section() + "valuefield[control=quickControl-0-value]").empty());

	// Assign Volume to the first slot: the parameter's name shows, and its value field.
	window.choose(slot0, 1);
	const Json volume = {{"type", "volume"}};
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(0) == volume; }));
	CHECK(window.shows(slot0, volume.dump()));
	REQUIRE(window.app.waitUntil(
		[&] { return elements(window.app, section() + "valuefield[control=quickControl-0-value]").size() == 1; }));

	// The value field changes the parameter, one undo step.
	const int64_t history = window.call("history.get").at("position").get<int64_t>();
	window.type(section() + "valuefield[control=quickControl-0-value]", "-6");
	REQUIRE(window.app.waitUntil([&] { return window.channel(keys).at("volume") == -6.0; }));
	CHECK(window.shows(section() + "valuefield[control=quickControl-0-value]", "-6"));
	CHECK(window.call("history.get").at("position").get<int64_t>() == history + 1);
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return window.channel(keys).at("volume") == 0.0; }));

	// Assign Mute to the second slot: a stepped parameter, so its value is a drop-down list of its options. Wait for
	// the first assignment to show before choosing in the second list, so that its re-fill is done.
	REQUIRE(window.shows(slot0, volume.dump()));
	window.choose(slot1, 5);
	const Json mute = {{"type", "mute"}};
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(1) == mute; }));
	const std::string value1 = section() + "select[control=quickControl-1-value]";
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, value1).size() == 1; }));
	CHECK(attribute(window.app, value1, "value") == "Off");
	window.choose(value1, 1);
	REQUIRE(window.app.waitUntil([&] { return window.channel(keys).at("mute") == true; }));
	CHECK(attribute(window.app, value1, "value") == "On");

	// No Parameter clears the slot again.
	window.choose(slot0, -1);
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(0).is_null(); }));
	REQUIRE(window.app.waitUntil(
		[&] { return elements(window.app, section() + "valuefield[control=quickControl-0-value]").empty(); }));

	// Remove All QC Assignments, from the section header's context menu (p. 1010), clears every slot.
	window.choose(slot0, 1); // volume again
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(0) == volume; }));
	window.click(section() + ".section-header", ui::MouseButton::Right);
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#inspector-quickcontrols-menu", "open"); }));
	window.click("#inspector-quickcontrols-menu .quickcontrols-remove-all");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json slots = window.find("tracks", keys).at("quickControls");
			return std::all_of(slots.begin(), slots.end(), [](const Json& slot) { return slot.is_null(); });
		}));
}

TEST_CASE("the inspector's Quick Controls section is unavailable without a channel, and follows another client", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Guitar"}});
	const uint64_t marker = window.addTrack({{"type", "marker"}});
	window.list.select({marker});
	REQUIRE(window.shows(
		".inspector textdisplay.inspector-name", window.find("tracks", marker).at("name").get<std::string>()));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, section(), "unavailable"); }));

	// An audio track's slots and values, assigned and changed by another client, show.
	window.list.select({audio});
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, section(), "unavailable"); }));
	const std::string slot0 = section() + "select[control=quickControl-0]";
	REQUIRE(window.app.waitUntil([&] { return window.optionCount(slot0) > 1; }));
	window.call("quickControl.assign", {{"track", audio}, {"slot", 0}, {"target", {{"type", "volume"}}}});
	CHECK(window.shows(slot0, Json{{"type", "volume"}}.dump()));
	REQUIRE(window.app.waitUntil(
		[&] { return elements(window.app, section() + "valuefield[control=quickControl-0-value]").size() == 1; }));
	window.call("channel.set", {{"channel", window.channel(audio).at("id")}, {"volume", -12.0}});
	CHECK(window.shows(section() + "valuefield[control=quickControl-0-value]", "-12"));
	// Clearing from another client empties the slot in the list again.
	window.call("quickControl.clear", {{"track", audio}});
	CHECK(window.shows(slot0, ""));
}

TEST_CASE("the inspector's Quick Controls section's assignment lists are wide enough for their text", "[ui]")
{
	Window window;
	const uint64_t keys = window.addTrack({{"type", "audio"}, {"name", "Keys"}});
	window.list.select({keys});
	const std::string slot0 = section() + "select[control=quickControl-0]";
	REQUIRE(window.app.waitUntil([&] { return window.optionCount(slot0) > 1; }));

	// Every slot's assignment list fits its selected text on one line. The window is at a dp ratio of 1, so the
	// list's box must be at least the text's width plus the 24 dp the arrow takes, the value's 6 dp left padding and
	// the 2 dp border.
	for (size_t slot = 0; slot < engine::g_maxQuickControls; ++slot)
	{
		const std::string selector = section() + "select[control=quickControl-" + std::to_string(slot) + "]";
		REQUIRE(window.app.waitUntil([&] { return window.optionCount(selector) > 1; }));
		const Json found = element(window.app, selector);
		const int width = found.at("box").at("width").get<int>();
		std::string selected;
		for (const Json& option : found.at("options"))
			if (option.at("selected").get<bool>())
				selected = option.at("text").get<std::string>();
		REQUIRE(!selected.empty());
		Rml::Element* list = findElement(window.app, selector);
		REQUIRE(list != nullptr);
		const int textWidth = Rml::ElementUtilities::GetStringWidth(list, selected);
		CHECK(width >= textWidth + 32);
	}
}

TEST_CASE("the Quick Controls section header's Presets submenu saves, loads, renames and removes presets", "[ui]")
{
	Window window;
	const uint64_t keys = window.addTrack({{"type", "audio"}, {"name", "Keys"}});
	const uint64_t bass = window.addTrack({{"type", "audio"}, {"name", "Bass"}});
	const Json volume = {{"type", "volume"}};
	const Json mute = {{"type", "mute"}};
	window.call("quickControl.assign", {{"track", keys}, {"slot", 0}, {"target", volume}});
	window.call("quickControl.assign", {{"track", keys}, {"slot", 1}, {"target", mute}});
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	const auto presets = [&] { return window.call("quickControl.presets").at("presets"); };
	const std::string menu = "#inspector-quickcontrols-menu ";
	const auto visible = [&](const std::string& selector)
	{
		const Json found = elements(window.app, selector);
		return found.size() == 1 && found.at(0).at("visible").get<bool>();
	};
	// Opens the section header's context menu and its Presets submenu (and the submenu in that), and clicks the item.
	const auto choose = [&](const std::string& item, const std::string& submenu = "")
	{
		window.click(section() + ".section-header", ui::MouseButton::Right);
		REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#inspector-quickcontrols-menu", "open"); }));
		for (const std::string& opened : {std::string("presets"), submenu})
			if (!opened.empty())
			{
				std::string selector = menu + "menuitem[submenu=";
				selector += opened + "]";
				REQUIRE(window.app.waitUntil([&] { return visible(selector); }));
				window.app.ui().move(std::nullopt, {selector, 0, std::nullopt});
				window.app.shell().step(std::chrono::milliseconds(0));
			}
		REQUIRE(window.app.waitUntil([&] { return visible(menu + item); }));
		window.click(menu + item);
	};
	// Types the name into the preset dialog, replacing what it shows, and closes it with OK (Enter).
	const auto name = [&](const std::string& text)
	{
		window.app.ui().key(std::nullopt, "Mod+A");
		window.app.ui().text(std::nullopt, text);
		window.app.ui().key(std::nullopt, "Enter");
		REQUIRE(window.app.waitUntil([&] { return elements(window.app, "#quick-control-preset-name").empty(); }));
	};

	// Save Preset (p. 1011) asks for the name and saves the track's assignments under it.
	choose(".quickcontrols-save-preset");
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, "#quick-control-preset-name").size() == 1; }));
	CHECK(attribute(window.app, "#quick-control-preset-name", "value").empty());
	CHECK(attribute(window.app, "#quick-control-preset-name", "title") == "Name");
	CHECK(attribute(window.app, "#quick-control-preset-ok", "help") ==
		window.app.appUi().strings().text("help.dialog.quickControlPreset.ok"));
	CHECK(attribute(window.app, "#quick-control-preset-name", "help") ==
		window.app.appUi().strings().text("help.dialog.quickControlPreset.name"));
	name("Mix");
	REQUIRE(window.app.waitUntil([&] { return presets().size() == 1; }));
	CHECK(presets().at(0).at("name") == "Mix");
	CHECK(presets().at(0).at("quickControls").at(0) == volume);
	CHECK(presets().at(0).at("quickControls").at(1) == mute);

	// The preset in the submenu loads the assignments onto another track, one undo step.
	window.list.select({bass});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Bass"));
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, menu + "menuitem[qc-preset=Mix]").size() == 1; }));
	const int64_t history = window.call("history.get").at("position").get<int64_t>();
	choose("menuitem[qc-preset=Mix]");
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", bass).at("quickControls").at(1) == mute; }));
	CHECK(window.find("tracks", bass).at("quickControls").at(0) == volume);
	CHECK(window.call("history.get").at("position").get<int64_t>() == history + 1);

	// Rename asks for the new name, starting with the old one (p. 244), and its controls describe renaming.
	choose("menuitem[qc-rename-preset=Mix]", "rename");
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, "#quick-control-preset-name").size() == 1; }));
	CHECK(attribute(window.app, "#quick-control-preset-name", "value") == "Mix");
	CHECK(attribute(window.app, "#quick-control-preset-name", "title") == "Name");
	CHECK(attribute(window.app, "#quick-control-preset-name", "help") ==
		window.app.appUi().strings().text("help.dialog.renamePreset.name"));
	CHECK(attribute(window.app, "#quick-control-preset-name", "help") !=
		window.app.appUi().strings().text("help.dialog.quickControlPreset.name"));
	CHECK(attribute(window.app, "#quick-control-preset-ok", "help") ==
		window.app.appUi().strings().text("help.dialog.renamePreset.ok"));
	CHECK(attribute(window.app, "#quick-control-preset-ok", "help") !=
		window.app.appUi().strings().text("help.dialog.quickControlPreset.ok"));
	CHECK(attribute(window.app, "#quick-control-preset-cancel", "help") ==
		window.app.appUi().strings().text("help.dialog.renamePreset.cancel"));
	name("Drums");
	REQUIRE(window.app.waitUntil([&] { return presets().at(0).at("name") == "Drums"; }));
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, menu + "menuitem[qc-preset=Drums]").size() == 1; }));

	// Remove takes it away, from the submenu too.
	choose("menuitem[qc-remove-preset=Drums]", "remove");
	REQUIRE(window.app.waitUntil([&] { return presets().empty(); }));
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, menu + "menuitem[qc-preset]").empty(); }));
}

TEST_CASE("a Ctrl+click on a quick control slot assigns another track's parameter from the Mixer folder", "[ui]")
{
	Window window;
	const uint64_t keys = window.addTrack({{"type", "audio"}, {"name", "Keys"}});
	const uint64_t bass = window.addTrack({{"type", "audio"}, {"name", "Bass"}});
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	const std::string slot0 = section() + "select[control=quickControl-0]";
	REQUIRE(window.app.waitUntil([&] { return window.optionCount(slot0) > 1; }));
	const std::string menu = "#inspector-quickcontrols-targets ";
	const auto visible = [&](const std::string& selector)
	{
		const Json found = elements(window.app, selector);
		return !found.empty() && found.at(0).at("visible").get<bool>();
	};

	// The selector lists the track's own parameters and the Mixer folder with the other tracks' (p. 1012).
	window.app.ui().click(std::nullopt, {slot0, 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#inspector-quickcontrols-targets", "open"); }));
	const auto parameters = [&](uint64_t track)
	{ return window.call("parameter.list", {{"channel", window.channel(track).at("id")}}).at("parameters"); };
	// One of Keys's own parameters comes before the Mixer folder.
	const Json own = parameters(keys).at(0).at("target");
	const Json items = elements(window.app, menu + "menuitem");
	const auto at = [&](const auto& matches)
	{ return std::find_if(items.begin(), items.end(), matches) - items.begin(); };
	const auto ownAt = at(
		[&](const Json& item)
		{
			const std::string target = item.at("attributes").value("qc-target", std::string());
			return !target.empty() && Json::parse(target) == own;
		});
	const auto mixerAt =
		at([](const Json& item) { return item.at("attributes").value("submenu", std::string()) == "mixer"; });
	CHECK(ownAt < mixerAt);
	CHECK(mixerAt < static_cast<std::ptrdiff_t>(items.size()));
	const std::string bassItem = menu + "menuitem[qc-track=\"" + std::to_string(bass) + "\"]";
	for (const std::string& item : {menu + "menuitem[submenu=mixer]", bassItem})
	{
		REQUIRE(window.app.waitUntil([&] { return visible(item); }));
		window.app.ui().move(std::nullopt, {item, 0, std::nullopt});
		window.app.shell().step(std::chrono::milliseconds(0));
	}
	// The first of Bass's parameters, as parameter.list lists them: its volume.
	const Json parameter = parameters(bass).at(0);
	REQUIRE(parameter.at("target") == Json{{"type", "volume"}});
	const std::string first = bassItem + " menuitem[qc-target]";
	REQUIRE(window.app.waitUntil([&] { return visible(first); }));
	window.click(first);
	Json target = parameter.at("target");
	target["track"] = bass;
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(0) == target; }));

	// The slot shows the other track's name with the parameter's, and its value changes that track's channel.
	const std::string label = "Bass: " + parameter.at("name").get<std::string>();
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json found = elements(window.app, slot0);
			if (found.size() != 1)
				return false;
			for (const Json& option : found[0].at("options"))
				if (option.at("selected").get<bool>())
					return option.at("text") == label;
			return false;
		}));
	const std::string value0 = section() + "valuefield[control=quickControl-0-value]";
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, value0).size() == 1; }));
	const Json keysBefore = parameters(keys);
	window.type(value0, "-6");
	REQUIRE(window.app.waitUntil([&] { return parameters(bass).at(0).at("value") == -6.0; }));
	CHECK(parameters(keys) == keysBefore);

	// No Parameter at the top of the selector clears the slot.
	window.app.ui().click(std::nullopt, {slot0, 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(window.app.waitUntil([&] { return visible(menu + "menuitem.qc-no-parameter"); }));
	window.click(menu + "menuitem.qc-no-parameter");
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(0).is_null(); }));
}

namespace
{
	// The track's automation lane of the target, null without one.
	Json laneOf(Window& window, uint64_t track, const Json& target)
	{
		const Json project = window.call("project.get");
		for (const Json& lane : project.at("automation"))
			if (lane.at("track") == track && lane.at("target") == target)
				return lane;
		return {};
	}

	bool checked(test::UiApp& app, const std::string& selector)
	{
		return element(app, selector).value("attributes", Json::object()).contains("checked");
	}
}

TEST_CASE("the Quick Controls section's R and W switch reading and writing of the assigned parameters", "[ui]")
{
	// Reference manual p. 1007: the parameters in the section are automated with its Read/Write buttons.
	Window window;
	const uint64_t keys = window.addTrack({{"type", "audio"}, {"name", "Keys"}});
	const Json volume = {{"type", "volume"}};
	const Json mute = {{"type", "mute"}};
	window.call("quickControl.assign", {{"track", keys}, {"slot", 0}, {"target", volume}});
	window.call("quickControl.assign", {{"track", keys}, {"slot", 1}, {"target", mute}});
	window.call("automationLane.add", {{"track", keys}, {"target", volume}, {"read", false}});
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	const std::string read = section() + "button[control=quickControls-read]";
	const std::string write = section() + "button[control=quickControls-write]";
	REQUIRE(window.shows(section() + "select[control=quickControl-1]", mute.dump()));
	CHECK_FALSE(checked(window.app, read));
	CHECK_FALSE(checked(window.app, write));

	// R makes the assigned parameters' lanes read, one undo step.
	int64_t history = window.call("history.get").at("position").get<int64_t>();
	window.click(read);
	REQUIRE(window.app.waitUntil([&] { return laneOf(window, keys, volume).at("read") == true; }));
	CHECK(window.call("history.get").at("position").get<int64_t>() == history + 1);
	REQUIRE(window.app.waitUntil([&] { return checked(window.app, read); }));

	// W makes them write, adding the lane a parameter lacks, in one undo step.
	history = window.call("history.get").at("position").get<int64_t>();
	window.click(write);
	REQUIRE(window.app.waitUntil([&] { return !laneOf(window, keys, mute).is_null(); }));
	CHECK(laneOf(window, keys, mute).at("write") == true);
	CHECK(laneOf(window, keys, volume).at("write") == true);
	CHECK(window.call("history.get").at("position").get<int64_t>() == history + 1);
	REQUIRE(window.app.waitUntil([&] { return checked(window.app, write); }));

	// Clicked again, they switch writing and reading off.
	window.click(write);
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return laneOf(window, keys, volume).at("write") == false && laneOf(window, keys, mute).at("write") == false;
		}));
	REQUIRE(window.app.waitUntil([&] { return !checked(window.app, write); }));
	REQUIRE(window.app.waitUntil([&] { return checked(window.app, read); }));
	window.click(read);
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return laneOf(window, keys, volume).at("read") == false && laneOf(window, keys, mute).at("read") == false;
		}));
	REQUIRE(window.app.waitUntil([&] { return !checked(window.app, read); }));
}

TEST_CASE("Show Automated QC Assignments opens the automation tracks of the automated quick controls", "[ui]")
{
	// Reference manual pp. 1012-1013: the automated parameters' automation tracks open, and volume always shows.
	Window window;
	const uint64_t keys = window.addTrack({{"type", "audio"}, {"name", "Keys"}});
	const Json volume = {{"type", "volume"}};
	const Json pan = {{"type", "pan"}};
	const Json mute = {{"type", "mute"}};
	window.call("quickControl.assign", {{"track", keys}, {"slot", 0}, {"target", volume}});
	window.call("quickControl.assign", {{"track", keys}, {"slot", 1}, {"target", pan}});
	window.call("quickControl.assign", {{"track", keys}, {"slot", 2}, {"target", mute}});
	const uint64_t panLane =
		window.call("automationLane.add", {{"track", keys}, {"target", pan}}).at("lane").at("id").get<uint64_t>();
	window.call("automationPoint.add", {{"lane", panLane}, {"points", {{{"position", 0}, {"value", 0.5}}}}});
	const uint64_t muteLane =
		window.call("automationLane.add", {{"track", keys}, {"target", mute}}).at("lane").at("id").get<uint64_t>();
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	REQUIRE(window.shows(section() + "select[control=quickControl-2]", mute.dump()));
	REQUIRE(window.app.waitUntil([&] { return !window.display.automationShown(keys); }));

	window.click(section() + ".section-header", ui::MouseButton::Right);
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#inspector-quickcontrols-menu", "open"); }));
	window.click("#inspector-quickcontrols-menu .quickcontrols-show-automated");
	// The pan lane with its point, and volume without a lane (unadded); not the mute lane without points.
	const auto shown = [&]
	{
		std::vector<uint64_t> lanes;
		const auto& automation = window.display.laneAutomation();
		for (size_t i = 0; i < automation.size(); ++i)
			if (automation[i] != 0 && window.display.laneTracks().at(i) == keys)
				lanes.push_back(automation[i]);
		return lanes;
	};
	REQUIRE(window.app.waitUntil([&] { return shown().size() == 2; }));
	const std::vector<uint64_t> lanes = shown();
	CHECK(std::count(lanes.begin(), lanes.end(), panLane) == 1);
	CHECK(std::count(lanes.begin(), lanes.end(), muteLane) == 0);
	const auto unadded = std::find_if(
		lanes.begin(), lanes.end(), [&](uint64_t lane) { return window.display.unaddedLane(lane) != nullptr; });
	REQUIRE(unadded != lanes.end());
	CHECK(window.display.unaddedLane(*unadded)->at("target") == volume);
}

TEST_CASE("QC Learn Mode assigns the parameter moved next to the selected slot", "[ui]")
{
	// Reference manual p. 1009: activate QC Learn Mode, select the slot, move the control.
	Window window;
	const uint64_t keys = window.addTrack({{"type", "audio"}, {"name", "Keys"}});
	const uint64_t bass = window.addTrack({{"type", "audio"}, {"name", "Bass"}});
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	const std::string slot2 = section() + "select[control=quickControl-2]";
	const std::string slot3 = section() + "select[control=quickControl-3]";
	REQUIRE(window.app.waitUntil([&] { return window.optionCount(slot2) > 1; }));
	const std::string learn = section() + "button[control=quickControls-learn]";
	window.click(learn);
	REQUIRE(window.app.waitUntil([&] { return checked(window.app, learn); }));

	// A click selects the slot instead of opening its list, and the next parameter moved goes into it.
	window.click(slot2);
	const std::string row2 = section() + ".quick-control[slot=2]";
	const std::string row3 = section() + ".quick-control[slot=3]";
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, row2, "selected"); }));
	window.call(
		"parameter.set", {{"channel", window.channel(keys).at("id")}, {"target", {{"type", "pan"}}}, {"value", 0.5}});
	const Json pan = {{"type", "pan"}};
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(2) == pan; }));

	// Another track's control goes in with that track (p. 1012).
	window.click(slot3);
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, row3, "selected"); }));
	CHECK_FALSE(hasClass(window.app, row2, "selected"));
	window.call("channel.set", {{"channel", window.channel(bass).at("id")}, {"volume", -3.0}});
	const Json bassVolume = {{"type", "volume"}, {"track", bass}};
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(3) == bassVolume; }));
	CHECK(window.find("tracks", keys).at("quickControls").at(2) == pan);

	// Off again, a moved control assigns nothing.
	window.click(learn);
	REQUIRE(window.app.waitUntil([&] { return !checked(window.app, learn); }));
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, row3, "selected"); }));
	window.call(
		"parameter.set", {{"channel", window.channel(keys).at("id")}, {"target", {{"type", "mute"}}}, {"value", 1.0}});
	REQUIRE(window.app.waitUntil([&] { return window.channel(keys).at("mute") == true; }));
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.find("tracks", keys).at("quickControls").at(3) == bassVolume);
}

TEST_CASE("QC Learn Mode assigns the parameter touched last before it was turned on when it is moved again", "[ui]")
{
	// Reference manual p. 1009: whatever control is moved goes into the selected slot, also the one tweaked just
	// before, and the one just learned into another slot.
	Window window;
	const uint64_t keys = window.addTrack({{"type", "audio"}, {"name", "Keys"}});
	const Json channel = window.channel(keys).at("id");
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	const std::string slot0 = section() + "select[control=quickControl-0]";
	REQUIRE(window.app.waitUntil([&] { return window.optionCount(slot0) > 1; }));
	window.call("channel.set", {{"channel", channel}, {"pan", 0.25}});

	const std::string learn = section() + "button[control=quickControls-learn]";
	window.click(learn);
	REQUIRE(window.app.waitUntil([&] { return checked(window.app, learn); }));
	window.click(slot0);
	REQUIRE(
		window.app.waitUntil([&] { return hasClass(window.app, section() + ".quick-control[slot=0]", "selected"); }));
	// A drag: several changes of the one parameter.
	for (const double value : {0.3, 0.35, 0.4})
		window.call("channel.set", {{"channel", channel}, {"pan", value}});
	const Json pan = {{"type", "pan"}};
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(0) == pan; }));

	// The parameter just learned, into another slot.
	window.click(section() + "select[control=quickControl-4]");
	REQUIRE(
		window.app.waitUntil([&] { return hasClass(window.app, section() + ".quick-control[slot=4]", "selected"); }));
	window.call("channel.set", {{"channel", channel}, {"pan", 0.5}});
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(4) == pan; }));
	CHECK(window.find("tracks", keys).at("quickControls").at(0) == pan);
}

TEST_CASE("W writes each assigned parameter's lane once and skips the slots whose parameter is gone", "[ui]")
{
	// Reference manual p. 1007, with a parameter in two slots and a slot whose insert was removed, which keeps its
	// target but lists no parameter.
	Window window;
	const uint64_t keys = window.addTrack({{"type", "audio"}, {"name", "Keys"}});
	const Json volume = {{"type", "volume"}};
	const Json channel = window.channel(keys).at("id");
	const Json slot =
		window.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	const Json gain = {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}};
	window.call("quickControl.assign", {{"track", keys}, {"slot", 0}, {"target", volume}});
	window.call("quickControl.assign", {{"track", keys}, {"slot", 1}, {"target", volume}});
	window.call("quickControl.assign", {{"track", keys}, {"slot", 2}, {"target", gain}});
	window.call("plugin.remove", {{"slot", slot}});
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	REQUIRE(window.shows(section() + "select[control=quickControl-1]", volume.dump()));
	const std::string write = section() + "button[control=quickControls-write]";
	CHECK_FALSE(checked(window.app, write));

	window.click(write);
	REQUIRE(window.app.waitUntil([&] { return !laneOf(window, keys, volume).is_null(); }));
	CHECK(laneOf(window, keys, volume).at("write") == true);
	const Json automation = window.call("project.get").at("automation");
	CHECK(std::count_if(
			  automation.begin(), automation.end(), [&](const Json& lane) { return lane.at("track") == keys; }) == 1);
	REQUIRE(window.app.waitUntil([&] { return checked(window.app, write); }));

	// Show Automated QC Assignments opens volume's lane alone, none for the removed insert's parameter.
	window.click(section() + ".section-header", ui::MouseButton::Right);
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#inspector-quickcontrols-menu", "open"); }));
	window.click("#inspector-quickcontrols-menu .quickcontrols-show-automated");
	const uint64_t volumeLane = laneOf(window, keys, volume).at("id").get<uint64_t>();
	const auto shown = [&]
	{
		std::vector<uint64_t> found;
		const auto& automation = window.display.laneAutomation();
		for (size_t i = 0; i < automation.size(); ++i)
			if (automation[i] != 0 && window.display.laneTracks().at(i) == keys)
				found.push_back(automation[i]);
		return found;
	};
	REQUIRE(window.app.waitUntil([&] { return shown() == std::vector<uint64_t>{volumeLane}; }));
}

TEST_CASE("an effect parameter's context menu adds it to the quick controls", "[ui]")
{
	// Reference manual p. 1009: Add "x" to Quick Controls into the next empty slot, or to the slot chosen.
	Window window;
	const uint64_t keys = window.addTrack({{"type", "audio"}, {"name", "Keys"}});
	const Json volume = {{"type", "volume"}};
	window.call("quickControl.assign", {{"track", keys}, {"slot", 0}, {"target", volume}});
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	REQUIRE(window.shows(section() + "select[control=quickControl-0]", volume.dump()));
	const std::string first = ".inspector [section=inserts] .insert[slot=0]";
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, first + " .insert-name").size() == 1; }));
	window.click(first + " .insert-name");
	REQUIRE(hasClass(window.app, "#inspector-effect-menu", "open"));
	window.click("#inspector-effect-menu menuitem[effect=\"builtin:gainPan\"]");
	const std::string gain = first + " valuefield[control=inserts-0-parameter-0]";
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, gain).size() == 1; }));
	const Json slot = window.channel(keys).at("slots").at(0);
	const Json target = {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}};
	const std::string menu = "#inspector-insert-menu ";

	// Into the next empty slot: the second.
	window.click(gain, ui::MouseButton::Right);
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#inspector-insert-menu", "open"); }));
	CHECK(element(window.app, menu + ".insert-menu-add-qc .qc-label").at("text") == "Add \"Gain\" to Quick Controls");
	window.click(menu + ".insert-menu-add-qc");
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(1) == target; }));

	// Into the slot chosen in the submenu.
	window.click(gain, ui::MouseButton::Right);
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#inspector-insert-menu", "open"); }));
	window.app.ui().move(std::nullopt, {menu + ".insert-menu-qc-slot", 0, std::nullopt});
	window.app.shell().step(std::chrono::milliseconds(0));
	const std::string sixth = menu + "menuitem[qc-insert-slot=\"5\"]";
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json found = elements(window.app, sixth);
			return found.size() == 1 && found.at(0).at("visible").get<bool>();
		}));
	window.click(sixth);
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(5) == target; }));

	// On the slot's own row, not a parameter, the items are off.
	window.click(first + " .insert-name", ui::MouseButton::Right);
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#inspector-insert-menu", "open"); }));
	CHECK(element(window.app, menu + ".insert-menu-add-qc").at("attributes").contains("disabled"));
	window.app.ui().key(std::nullopt, "Escape");
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, "#inspector-insert-menu", "open"); }));

	// With all 8 slots taken, Add to Quick Controls assigns nothing.
	for (const int each : {2, 3, 4, 6, 7})
		window.call("quickControl.assign", {{"track", keys}, {"slot", each}, {"target", volume}});
	REQUIRE(window.shows(section() + "select[control=quickControl-7]", volume.dump()));
	const Json before = window.find("tracks", keys).at("quickControls");
	window.click(gain, ui::MouseButton::Right);
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#inspector-insert-menu", "open"); }));
	window.click(menu + ".insert-menu-add-qc");
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.find("tracks", keys).at("quickControls") == before);
}

TEST_CASE("Get Default QCs from Plug-in gives an instrument track its instrument's quick controls again", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Guitar"}});
	const uint64_t synth = window.addTrack({{"type", "instrument"}, {"name", "Synth"}, {"instrument", "testSynth"}});
	const Json level = {{"type", "instrument"}, {"parameter", 0}};
	REQUIRE(window.find("tracks", synth).at("quickControls").at(0) == level);
	window.call("quickControl.clear", {{"track", synth}});

	// The item is unavailable on a track that plays no instrument (p. 1010).
	const std::string item = "#inspector-quickcontrols-menu .quickcontrols-defaults";
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Guitar"));
	const auto disabled = [&]
	{ return element(window.app, item).value("attributes", Json::object()).contains("disabled"); };
	REQUIRE(window.app.waitUntil(disabled));

	window.list.select({synth});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Synth"));
	REQUIRE(window.app.waitUntil([&] { return !disabled(); }));
	window.click(section() + ".section-header", ui::MouseButton::Right);
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#inspector-quickcontrols-menu", "open"); }));
	const int64_t history = window.call("history.get").at("position").get<int64_t>();
	window.click(item);
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", synth).at("quickControls").at(0) == level; }));
	CHECK(window.call("history.get").at("position").get<int64_t>() == history + 1);
	CHECK(window.shows(section() + "select[control=quickControl-0]", level.dump()));
}

TEST_CASE("a MIDI effect parameter's context menu adds it to the quick controls", "[ui]")
{
	// Reference manual p. 1009, from a MIDI insert's and a MIDI send's control panel.
	Window window;
	const uint64_t keys = window.addTrack({{"type", "midi"}, {"name", "Keys"}});
	const Json effect = {{"slots", {{{"effect", "arpeggiator"}}}}};
	window.call(
		"channel.set", {{"channel", window.channel(keys).at("id")}, {"midiInserts", effect}, {"midiSends", effect}});
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	for (const char* above : {"basics", "routing", "modifiers"})
		window.click(".inspector [section=" + std::string(above) + "] .section-header");
	const std::string menu = "#inspector-insert-menu ";
	const auto gate = static_cast<int>(engine::processors::Arpeggiator::Gate);
	// The insert's parameter goes into the first quick control slot, the send's into the second.
	for (const int slot : {0, 1})
	{
		const std::string section = slot == 0 ? "midiInserts" : "midiSends";
		const std::string box = ".inspector [section=" + section + "] .midi-effect-slot[slot=0]";
		window.click(box + " .midi-effect-edit");
		REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, box, "open"); }));
		std::string control = box;
		control += " valuefield[control=";
		control += section;
		control += "-0-parameter-gate]";
		REQUIRE(window.app.waitUntil([&] { return elements(window.app, control).size() == 1; }));
		window.click(control, ui::MouseButton::Right);
		REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#inspector-insert-menu", "open"); }));
		CHECK(
			element(window.app, menu + ".insert-menu-add-qc .qc-label").at("text") == "Add \"Gate\" to Quick Controls");
		// The items for an insert slot don't apply here.
		CHECK(element(window.app, menu + ".insert-menu-select").at("attributes").contains("disabled"));
		CHECK(element(window.app, menu + ".insert-menu-remove").at("attributes").contains("disabled"));
		window.click(menu + ".insert-menu-add-qc");
		// The send's slot comes after the 4 inserts.
		const Json target = {{"type", "midiEffect"}, {"parameter", gate}, {"number", section == "midiSends" ? 4 : 0}};
		REQUIRE(
			window.app.waitUntil([&] { return window.find("tracks", keys).at("quickControls").at(slot) == target; }));
	}
}

TEST_CASE("the quick controls' remote control focuses the track selected in the project window", "[ui]")
{
	// Reference manual p. 1088: the remote device drives the track selected in the track list, and so does the
	// generic remote's assignment to the selected channel (p. 1094).
	Window window;
	const uint64_t first = window.addTrack({{"type", "audio"}, {"name", "First"}});
	const uint64_t second = window.addTrack({{"type", "audio"}, {"name", "Second"}});
	window.list.select({first});
	REQUIRE(window.app.waitUntil([&] { return window.call("quickControl.remote").at("track") == first; }));
	CHECK(window.call("genericRemote.setup").at("track") == first);
	window.list.select({second});
	REQUIRE(window.app.waitUntil([&] { return window.call("quickControl.remote").at("track") == second; }));
	CHECK(window.call("genericRemote.setup").at("track") == second);
	window.list.select({});
	REQUIRE(window.app.waitUntil([&] { return window.call("quickControl.remote").at("track").is_null(); }));
	CHECK(window.call("genericRemote.setup").at("track").is_null());
}
