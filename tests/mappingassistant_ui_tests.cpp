// SPDX-License-Identifier: GPL-3.0-or-later
// The MIDI Remote Mapping Assistant (#193, docs/features/controller-surfaces.md, reference manual pp. 1022, 1033-1038),
// driven with ui::Automation as MCP's UI tools drive it: choosing a control and a function in every way, applying the
// mapping, the mapping pages, the list and configuration of the mappings, and the functions browser.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/surfaceview.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using engine::Json;

namespace
{
	const char* const g_surface = "Acme/Mini";

	Json parameter(const Json& channel, const std::string& type)
	{
		return {{"target", {{"type", "parameter"}, {"channel", channel}, {"target", {{"type", type}}}}}};
	}

	Json control(const std::string& name, const std::string& type, int number, double x)
	{
		return {{"name", name}, {"type", type}, {"x", x}, {"y", 0.0}, {"width", 1.0}, {"height", 1.0},
			{"message", {{"status", "cc"}, {"number", number}}}};
	}

	Json instrumentParameter(const Json& channel, int id)
	{
		return {{"target",
			{{"type", "parameter"}, {"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id}}}}}};
	}

	// The project window with two audio tracks and the surface Acme/Mini: a knob mapped to the first one's pan by the
	// script, a fader and a button, on the page Mix.
	struct Assistant
	{
		explicit Assistant(bool pseudoLocalized = false) : app{{1200, 700}, pseudoLocalized}
		{
			app.appUi().showProject();
			app.setDpRatio(0.5F);
			for (int i = 0; i < 2; ++i)
			{
				const Json added = app.call("track.add", {{"type", "audio"}});
				channels.push_back(added.at("channel").at("id").get<uint64_t>());
				tracks.push_back(added.at("track").at("id").get<uint64_t>());
			}
			app.call("controllerSurface.define",
				{{"vendor", "Acme"}, {"model", "Mini"},
					{"controls",
						{control("Knob", "knob", 7, 0.0), control("Fader", "fader", 8, 1.0),
							control("Play", "button", 9, 2.0)}},
					{"pages", Json::array({{{"name", "Mix"}, {"mappings", {{"Knob", parameter(0, "pan")}}}}})}});
			step();
		}

		void open()
		{
			app.keys().run("window.mappingAssistant", Json::object(), app.main(), nullptr);
			waitForWindow();
		}

		// Waits for the assistant's window that something other than open opens, with its list.
		void waitForWindow()
		{
			REQUIRE(app.waitUntil([&] { return app.appUi().mappingAssistantWindow() != 0; }));
			window = app.appUi().mappingAssistantWindow();
			REQUIRE(app.waitUntil([&] { return elements(controlAt("Knob")).size() == 1; }));
		}

		void step() { app.shell().step(std::chrono::milliseconds(0)); }

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		std::string text(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.size() == 1 ? found[0].value("text", std::string()) : std::string();
		}

		bool enabled(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.size() == 1 && !found[0].value("attributes", Json::object()).contains("disabled");
		}

		bool has(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			const Json classes = found.size() == 1 ? found[0].value("classes", Json::array()) : Json::array();
			return std::find(classes.begin(), classes.end(), name) != classes.end();
		}

		void click(const std::string& selector, int count = 1)
		{
			INFO(selector);
			REQUIRE(app.waitUntil([&] { return enabled(selector); }));
			app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, {});
			step();
		}

		static std::string controlAt(const std::string& name)
		{
			return "#mapping-surface .midi-control[control=\"" + name + "\"]";
		}

		// The value of the browser's row with this text, whose category must be open.
		std::string function(const std::string& name)
		{
			std::string value;
			INFO(name);
			REQUIRE(app.waitUntil(
				[&]
				{
					for (const Json& row : elements("#mapping-function-list listitem"))
						if (row.value("text", std::string()) == name)
						{
							value = row.at("attributes").at("value").get<std::string>();
							return true;
						}
					return false;
				}));
			return "#mapping-function-list listitem[value=" + value + "]";
		}

		// Opens a category of the functions browser.
		void expand(const std::string& name) { click(function(name) + " .tree-toggle"); }

		void search(const std::string& wanted)
		{
			click("#mapping-search");
			app.ui().text(window, wanted);
			step();
		}

		// Chooses an option of a drop-down list.
		void choose(const std::string& list, int index)
		{
			click(list);
			Rml::Element* option = nullptr;
			Rml::Context& context = app.shell().find(window.value_or(0))->context();
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				if (auto* select =
						dynamic_cast<Rml::ElementFormControlSelect*>(context.GetDocument(i)->QuerySelector(list)))
					option = select->GetOption(index);
			REQUIRE(option != nullptr);
			app.ui().screenshot(window, {}); // lays the open list out
			const Rml::Vector2f at = option->GetAbsoluteOffset(Rml::BoxArea::Border) +
				(option->GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
			app.ui().click(window,
				{"", 0, ui::Point{static_cast<int>(std::lround(at.x)), static_cast<int>(std::lround(at.y))}},
				ui::MouseButton::Left, 1, {});
			step();
		}

		// What the engine has mapped to a control on the active page, null for nothing.
		Json mapping(const std::string& name)
		{
			const Json surface = app.call("controllerSurface.list").at("surfaces").at(0);
			for (const Json& page : surface.at("pages"))
				if (page.at("name") == surface.at("page"))
					return page.at("mappings").value(name, Json());
			return {};
		}

		void touch(int number, int value)
		{
			app.call("controllerSurface.remoteInput",
				{{"surface", g_surface},
					{"events",
						Json::array({{{"status", 0xB0}, {"channel", 0}, {"data1", number}, {"data2", value}}})}});
		}

		// Moves a parameter as a view of the user interface does.
		void move(size_t track, const std::string& type, double value)
		{
			app.call("parameter.set",
				{{"channel", channels.at(track)}, {"target", {{"type", type}}}, {"value", value}, {"released", true}});
		}

		bool shows(const std::string& name, const std::string& function)
		{
			return app.waitUntil(
				[&] { return text("#mapping-control") == name && text("#mapping-function") == function; });
		}

		std::vector<uint64_t> channels;
		std::vector<uint64_t> tracks;
		std::optional<ui::WindowId> window;
		test::UiApp app;
	};
}

TEST_CASE("the mapping assistant maps the control and the function that the user touches", "[ui]")
{
	Assistant assistant;
	assistant.open();
	REQUIRE(assistant.shows("No Control", "No Function"));
	CHECK(!assistant.enabled("#mapping-apply"));
	CHECK(assistant.text("#mapping-surface-name") == g_surface);

	// The control touched on the device and the parameter moved in the project.
	assistant.touch(8, 64);
	REQUIRE(assistant.shows("Fader", "No Function"));
	CHECK(assistant.has(Assistant::controlAt("Fader"), "touched"));
	assistant.move(1, "pan", 0.25);
	REQUIRE(assistant.shows("Fader", "Channel 2: Pan"));

	// Another control that moves its own parameter doesn't change the function.
	assistant.touch(7, 10);
	REQUIRE(assistant.shows("Knob", "Channel 2: Pan"));
	CHECK(assistant.app.call("parameter.get", {{"channel", assistant.channels.at(0)}, {"target", {{"type", "pan"}}}})
			  .at("parameter")
			  .at("value")
			  .get<double>() < 0.0);

	assistant.touch(8, 65);
	REQUIRE(assistant.shows("Fader", "Channel 2: Pan"));
	assistant.click("#mapping-apply");
	REQUIRE(assistant.app.waitUntil([&] { return !assistant.mapping("Fader").is_null(); }));
	CHECK(assistant.mapping("Fader").at("target") == parameter(1, "pan").at("target"));
	CHECK(assistant.mapping("Fader").at("user") == true);
	// Both are free for the next mapping, and the new one shows on the surface and is selected in the list.
	REQUIRE(assistant.shows("No Control", "No Function"));
	REQUIRE(assistant.app.waitUntil(
		[&]
		{
			return assistant.text(Assistant::controlAt("Fader") + " .midi-control-function") == "Channel 2: Pan" &&
				assistant.text("#mapping-configured-control") == "Fader";
		}));

	// With both learn modes bypassed, only the assistant itself and Pick choose.
	assistant.click("#mapping-bypass-control");
	assistant.click("#mapping-bypass-function");
	assistant.touch(9, 127);
	assistant.move(0, "volume", -6.0);
	assistant.app.call("controllerSurface.pick",
		{{"track", assistant.tracks.at(0)}, {"target", {{"type", "volume"}}}}); // announced after both
	REQUIRE(assistant.shows("No Control", "Channel 1: Volume"));
	assistant.click(Assistant::controlAt("Play"));
	REQUIRE(assistant.shows("Play", "Channel 1: Volume"));
	assistant.click("#mapping-reset");
	REQUIRE(assistant.shows("No Control", "No Function"));
}

TEST_CASE("the mapping assistant's functions browser finds functions and maps them with a double click", "[ui]")
{
	Assistant assistant;
	assistant.open();
	assistant.expand("Mixer");
	assistant.expand("2: Audio 02");
	assistant.click(assistant.function("Volume"));
	REQUIRE(assistant.shows("No Control", "Channel 2: Volume"));

	// A function is chosen, so a double click on a control maps it; the click after it chooses nothing.
	assistant.click(Assistant::controlAt("Fader"), 2);
	REQUIRE(assistant.app.waitUntil([&] { return !assistant.mapping("Fader").is_null(); }));
	CHECK(assistant.mapping("Fader").at("target") == parameter(1, "volume").at("target"));
	REQUIRE(assistant.shows("No Control", "No Function"));

	// A command, found by a part of its name.
	assistant.search("transport.play");
	const std::string play = assistant.function("transport.play");
	CHECK(assistant.elements("#mapping-function-list listitem.function").size() <
		assistant.app.call("engine.commands").at("commands").size());
	assistant.click(Assistant::controlAt("Play"));
	REQUIRE(assistant.shows("Play", "No Function"));
	assistant.click(play, 2);
	REQUIRE(assistant.app.waitUntil([&] { return !assistant.mapping("Play").is_null(); }));
	CHECK(assistant.mapping("Play").at("target") ==
		Json{{"type", "command"}, {"command", "transport.play"}, {"parameters", Json::object()}});
	REQUIRE(assistant.shows("No Control", "No Function"));
	// A command with a long description shows its first sentence.
	assistant.click("#mapping-search-reset");
	assistant.search("settings.set");
	assistant.click(assistant.function("settings.set"));
	REQUIRE(assistant.app.waitUntil(
		[&]
		{
			const std::string shown = assistant.text("#mapping-function");
			return shown != "No Function" && shown.size() <= 123;
		}));
	CHECK(
		assistant.app.keys().description("settings.set").rfind(assistant.text("#mapping-function").substr(0, 20), 0) ==
		0);
	assistant.click("#mapping-search-reset");
	REQUIRE(assistant.app.waitUntil([&] { return assistant.elements(play + ".function").empty(); }));

	// The parameters of the selected track, and the mapping pages.
	assistant.click("#mapping-collapse");
	assistant.expand("Selected Track");
	assistant.click(assistant.function("Pan"));
	REQUIRE(assistant.shows("No Control", "Focused Track: Pan"));
	assistant.click("#mapping-collapse");
	assistant.expand("Mapping Pages");
	assistant.click(assistant.function("Next Page"));
	REQUIRE(assistant.shows("No Control", "Next Page"));

	// Without the browser the surface has its room.
	CHECK(assistant.elements("#mapping-functions").at(0).at("visible") == true);
	assistant.click("#mapping-browser");
	REQUIRE(assistant.app.waitUntil([&] { return assistant.has("#mapping-functions", "hidden"); }));
}

TEST_CASE("the mapping assistant lists, configures and removes the mappings of a page", "[ui]")
{
	Assistant assistant;
	Json fader = parameter(1, "volume");
	fader["surface"] = g_surface;
	fader["control"] = "Fader";
	assistant.app.call("controllerSurface.map", fader);
	assistant.app.call("genericRemote.focus", {{"track", assistant.tracks.at(1)}});
	assistant.open();
	const auto controls = [&]
	{
		std::vector<std::string> names;
		for (const Json& cell : assistant.elements("#mapping-rows .column-control"))
			names.push_back(cell.value("text", std::string()));
		return names;
	};
	REQUIRE(assistant.app.waitUntil([&] { return controls() == std::vector<std::string>{"Fader", "Knob"}; }));
	assistant.click("#mapping-head .column-control");
	REQUIRE(assistant.app.waitUntil([&] { return controls() == std::vector<std::string>{"Knob", "Fader"}; }));
	assistant.click("#mapping-head .column-page"); // Factory before User
	REQUIRE(assistant.app.waitUntil([&] { return assistant.has("#mapping-head .column-page", "sorted"); }));
	CHECK(controls() == std::vector<std::string>{"Knob", "Fader"});

	assistant.click("#mapping-rows tr[value=m1]");
	REQUIRE(assistant.app.waitUntil([&] { return assistant.text("#mapping-configured-control") == "Fader"; }));
	CHECK(assistant.text("#mapping-configured-function") == "Channel 2: Volume");

	assistant.choose("#mapping-mode", 1);
	REQUIRE(assistant.app.waitUntil([&] { return assistant.mapping("Fader").at("mode") == "pickup"; }));
	assistant.choose("#mapping-focus", 1);
	REQUIRE(assistant.app.waitUntil(
		[&] { return assistant.mapping("Fader").at("target").value("channel", Json()).is_null(); }));
	assistant.choose("#mapping-focus", 0); // the track that is selected now
	REQUIRE(assistant.app.waitUntil([&] { return assistant.mapping("Fader").at("target").at("channel") == 1; }));

	// The range: wheel turns in a row all count, and Invert swaps its ends.
	for (int i = 0; i < 5; ++i)
		assistant.app.ui().wheel(assistant.window, {"#mapping-minimum", 0, std::nullopt}, 0.0F, -1.0F);
	REQUIRE(assistant.app.waitUntil(
		[&] { return assistant.mapping("Fader").at("minimum").get<double>() == Approx(0.05).margin(0.001); }));
	assistant.click("#mapping-invert");
	REQUIRE(assistant.app.waitUntil(
		[&]
		{
			const Json mapping = assistant.mapping("Fader");
			return mapping.at("minimum").get<double>() == Approx(1.0) &&
				mapping.at("maximum").get<double>() == Approx(0.05).margin(0.001);
		}));
	CHECK(assistant.mapping("Fader").at("mode") == "pickup");
	REQUIRE(assistant.app.waitUntil(
		[&]
		{
			return test::controlValue(assistant.app, assistant.window, "#mapping-maximum") == Approx(5.0).margin(0.1);
		}));

	assistant.click("#mapping-remove");
	REQUIRE(assistant.app.waitUntil([&] { return controls() == std::vector<std::string>{"Knob"}; }));
	CHECK(assistant.mapping("Fader").is_null());
	// The script's own mapping can't be removed.
	assistant.click("#mapping-rows tr[value=m0]");
	REQUIRE(assistant.app.waitUntil([&] { return assistant.text("#mapping-configured-control") == "Knob"; }));
	CHECK(!assistant.enabled("#mapping-remove"));
}

TEST_CASE("the mapping assistant adds, duplicates, renames and deletes mapping pages", "[ui]")
{
	Assistant assistant;
	assistant.open();
	const auto surface = [&] { return assistant.app.call("controllerSurface.list").at("surfaces").at(0); };
	const auto name = [&](const std::string& page)
	{
		REQUIRE(assistant.app.waitUntil([&] { return assistant.elements("#mapping-page-name").size() == 1; }));
		assistant.step();
		assistant.app.ui().text(assistant.window, page);
		assistant.click("#mapping-page-ok");
		REQUIRE(assistant.app.waitUntil([&] { return surface().at("page") == page; }));
		REQUIRE(assistant.app.waitUntil(
			[&]
			{
				for (const Json& option : test::selectOptions(assistant.app, "#mapping-page", assistant.window))
					if (option.at("selected") == true)
						return option.at("value") == page;
				return false;
			}));
	};
	const auto settings = [&](const std::string& item)
	{
		assistant.click("#mapping-page-settings");
		REQUIRE(assistant.app.waitUntil([&] { return assistant.elements("#mapping-page-menu.open").size() == 1; }));
		assistant.click(item);
	};

	// The script's page can't be deleted or renamed.
	REQUIRE(assistant.app.waitUntil([&] { return assistant.enabled("#mapping-page"); }));
	CHECK(!assistant.enabled("#mapping-page-delete"));
	CHECK(!assistant.enabled("#mapping-page-rename"));

	assistant.click("#mapping-page-add");
	name("Empty");
	CHECK(surface().at("pages").at(1).at("mappings").empty());
	assistant.choose("#mapping-page", 0);
	REQUIRE(assistant.app.waitUntil([&] { return surface().at("page") == "Mix"; }));
	REQUIRE(assistant.app.waitUntil([&] { return !assistant.enabled("#mapping-page-delete"); }));
	settings("#mapping-page-duplicate");
	name("Mine");
	CHECK(assistant.mapping("Knob").at("user") == true);
	REQUIRE(assistant.app.waitUntil([&] { return assistant.enabled("#mapping-page-rename"); }));
	settings("#mapping-page-rename");
	name("Ours");
	CHECK(surface().at("pages").size() == 3);
	settings("#mapping-page-delete");
	REQUIRE(assistant.app.waitUntil([&] { return surface().at("pages").size() == 2; }));
}

TEST_CASE("Pick for MIDI Remote Mapping and the MIDI Remote tab open the mapping assistant", "[ui]")
{
	Assistant assistant;
	// A double click on a control in the tab chooses it in the assistant and selects its mapping.
	assistant.app.appUi().docking().open("midiRemote");
	const std::string knob = ".midi-remote-panel .midi-control[control=\"Knob\"]";
	REQUIRE(assistant.app.waitUntil([&] { return assistant.elements(knob).size() == 1; }));
	assistant.step();
	assistant.click(knob, 2);
	assistant.waitForWindow();
	REQUIRE(assistant.shows("Knob", "No Function"));
	REQUIRE(assistant.app.waitUntil([&] { return assistant.text("#mapping-configured-control") == "Knob"; }));

	// The context menu of a parameter: the mixer's pan of the second track.
	assistant.app.call("controllerSurface.pick", {{"track", assistant.tracks.at(1)}, {"target", {{"type", "pan"}}}});
	REQUIRE(assistant.shows("Knob", "Channel 2: Pan"));

	assistant.app.keys().run("window.mixer", Json::object(), assistant.app.main(), nullptr);
	std::optional<ui::WindowId> mixer;
	const std::string fader = ".mixer-channel[channel=" + std::to_string(assistant.channels.at(0)) + "] fader";
	REQUIRE(assistant.app.waitUntil(
		[&]
		{
			for (const ui::Window* each : assistant.app.shell().windows())
				if (each->id() != assistant.app.main().id() &&
					assistant.app.ui().dom(each->id(), fader, 0).at("elements").size() == 1)
					mixer = each->id();
			return mixer.has_value();
		}));
	assistant.step();
	assistant.app.ui().click(mixer, {fader, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	REQUIRE(assistant.app.waitUntil(
		[&] { return assistant.app.ui().dom(mixer, "#mixer-parameter-menu.open", 0).at("elements").size() == 1; }));
	assistant.step();
	assistant.app.ui().click(
		mixer, {"#mixer-parameter-menu .pick-mapping", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(assistant.shows("Knob", "Channel 1: Volume"));
}

TEST_CASE("the MIDI Remote tab's info line and the project toolbar open the mapping assistant", "[ui]")
{
	Assistant assistant;
	std::string button;
	SECTION("the info line's button")
	{
		assistant.app.appUi().docking().open("midiRemote");
		button = ".midi-remote-panel [action=mappingAssistant]";
	}
	SECTION("the toolbar's button, in a section that is hidden by default")
	{
		CHECK(assistant.has("#toolbar [section=midiRemote]", "hidden"));
		assistant.app.appUi().docking().setSectionHidden("project", "toolbar", "midiRemote", false);
		button = "#open-mapping-assistant";
	}
	REQUIRE(assistant.app.waitUntil(
		[&]
		{
			const Json found = assistant.elements(button);
			return found.size() == 1 && found[0].value("visible", false);
		}));
	assistant.step();
	assistant.click(button);
	assistant.waitForWindow();
	REQUIRE(assistant.shows("No Control", "No Function"));
	CHECK(assistant.text("#mapping-surface-name") == g_surface);
}

TEST_CASE("Pick for MIDI Remote Mapping in the instrument panel chooses the instrument's parameter", "[ui]")
{
	Assistant assistant;
	const Json synth = assistant.app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	assistant.app.keys().run("window.instrumentRack", Json::object(), assistant.app.main(), nullptr);
	const std::string edit =
		"#instrument-" + std::to_string(synth.at("track").at("id").get<uint64_t>()) + " .instrument-edit";
	REQUIRE(assistant.app.waitUntil([&] { return assistant.elements(edit).size() == 1; }));
	assistant.step();
	assistant.click(edit);
	const std::string level = "#instrument-panel valuefield[parameter=0]";
	REQUIRE(assistant.app.waitUntil(
		[&]
		{
			for (const ui::Window* each : assistant.app.shell().windows())
				if (assistant.app.ui().dom(each->id(), level, 0).at("elements").size() == 1)
					assistant.window = each->id();
			return assistant.window.has_value();
		}));
	assistant.step();
	assistant.app.ui().click(assistant.window, {level, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	REQUIRE(assistant.app.waitUntil([&] { return assistant.elements("#instrument-parameter-menu.open").size() == 1; }));
	assistant.step();
	assistant.click("#instrument-parameter-menu .pick-mapping");
	assistant.waitForWindow();
	REQUIRE(assistant.shows("No Control", "Channel 3: Level"));
	assistant.click(Assistant::controlAt("Fader"));
	assistant.click("#mapping-apply");
	REQUIRE(assistant.app.waitUntil([&] { return !assistant.mapping("Fader").is_null(); }));
	CHECK(assistant.mapping("Fader").at("target") == instrumentParameter(2, 0).at("target"));
}

TEST_CASE("the mapping assistant takes over the parameters of a channel's new instrument and MIDI effects", "[ui]")
{
	const char* section = GENERATE("midiInserts", "midiSends"); // where the effects go
	Assistant assistant;
	const Json added = assistant.app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json channel = added.at("channel").at("id");
	Json fader = instrumentParameter(2, 0);
	fader["surface"] = g_surface;
	fader["control"] = "Fader";
	assistant.app.call("controllerSurface.map", fader);
	assistant.open();
	const auto mapped = [&](const std::string& function)
	{
		return assistant.app.waitUntil(
			[&] { return assistant.text(Assistant::controlAt("Fader") + " .midi-control-function") == function; });
	};
	const auto lists = [&](const std::string& name)
	{
		const Json rows = assistant.elements("#mapping-function-list listitem.function");
		return std::any_of(
			rows.begin(), rows.end(), [&](const Json& row) { return row.value("text", std::string()) == name; });
	};
	REQUIRE(mapped("Channel 3: Level"));
	assistant.expand("Mixer");
	assistant.expand("3: " + added.at("track").at("name").get<std::string>());
	assistant.click(assistant.function("Level"));
	REQUIRE(assistant.shows("No Control", "Channel 3: Level"));

	// The chosen function was the old instrument's.
	assistant.app.call("channel.set", {{"channel", channel}, {"instrument", "sampler"}});
	REQUIRE(assistant.shows("No Control", "No Function"));
	REQUIRE(mapped("Channel 3: Root key"));
	REQUIRE(assistant.app.waitUntil([&] { return lists("Root key") && !lists("Level"); }));

	// The MIDI effects.
	const auto effect = [&](const std::string& id)
	{
		assistant.app.call(
			"channel.set", {{"channel", channel}, {section, {{"slots", Json::array({{{"effect", id}}})}}}});
	};
	effect("chordGenerator");
	REQUIRE(assistant.app.waitUntil([&] { return lists("Chord"); }));
	assistant.click(assistant.function("Chord"));
	REQUIRE(assistant.shows("No Control", "Channel 3: Chord"));
	effect("arpeggiator");
	REQUIRE(assistant.shows("No Control", "No Function"));
	REQUIRE(assistant.app.waitUntil([&] { return !lists("Chord"); }));
	// Another setting of the channel keeps the chosen function.
	assistant.click(assistant.function("Root key"));
	REQUIRE(assistant.shows("No Control", "Channel 3: Root key"));
	assistant.app.call("channel.set", {{"channel", channel}, {"monitor", true}});
	assistant.app.call("controllerSurface.map", fader); // announced after it
	assistant.step();
	CHECK(assistant.text("#mapping-function") == "Channel 3: Root key");
}

TEST_CASE("the mapping assistant zooms the surface with its buttons and G and H", "[ui]")
{
	Assistant assistant;
	assistant.open();
	const auto width = [&]
	{ return assistant.elements(Assistant::controlAt("Knob")).at(0).at("box").at("width").get<double>(); };
	const double fitted = width();
	const auto wider = [&](double than) { return assistant.app.waitUntil([&] { return width() > than + 1.0; }); };
	const auto fits = [&] { return assistant.app.waitUntil([&] { return std::abs(width() - fitted) <= 1.0; }); };
	assistant.click("#mapping-zoom-in");
	REQUIRE(wider(fitted));
	assistant.click("#mapping-zoom-out");
	REQUIRE(fits());

	// Reference manual p. 1035: G zooms in, H out.
	assistant.app.ui().key(assistant.window, "G");
	REQUIRE(wider(fitted));
	const double once = width();
	assistant.app.ui().key(assistant.window, "G");
	REQUIRE(wider(once));
	assistant.app.ui().key(assistant.window, "H");
	assistant.app.ui().key(assistant.window, "H");
	REQUIRE(fits());
	assistant.app.ui().key(assistant.window, "G");
	REQUIRE(wider(fitted));
	assistant.click("#mapping-zoom-fit");
	REQUIRE(fits());
}

TEST_CASE("a mapped command shows the first sentence of its description", "[ui]")
{
	Assistant assistant;
	const ui::KeyCommands& keys = assistant.app.keys();
	const std::string expected =
		"Shows or hides the Max. Record Time window: the remaining record time, as the status line shows it";
	CHECK(ui::commandText(keys, "window.maxRecordTime") == expected + ".");
	CHECK(ui::commandText(keys, "window.videoPlayer").rfind("Opens or closes the video player window, which", 0) == 0);
	CHECK(ui::commandText(keys, "midi.reset").rfind("MIDI > Reset: ends held instrument notes", 0) == 0);
	for (const Json& command : keys.commands())
	{
		const std::string text = ui::commandText(keys, command.at("command").get<std::string>());
		INFO(text);
		CHECK(!text.empty());
		CHECK(text.find("(reference manual") == std::string::npos);
		// Cut off in the middle only when the sentence is too long.
		if (text.size() < 3 || text.compare(text.size() - 3, 3, "...") != 0)
			CHECK(std::count(text.begin(), text.end(), '(') == std::count(text.begin(), text.end(), ')'));
	}

	// The MIDI Remote tab and the assistant both show it.
	assistant.app.call("controllerSurface.map",
		{{"surface", g_surface}, {"control", "Play"},
			{"target", {{"type", "uiCommand"}, {"command", "window.maxRecordTime"}}}});
	assistant.app.appUi().docking().open("midiRemote");
	const std::string play = ".midi-remote-panel .midi-control[control=\"Play\"] .midi-control-function";
	REQUIRE(assistant.app.waitUntil([&] { return assistant.text(play) == expected + "."; }));
	assistant.open();
	REQUIRE(assistant.app.waitUntil(
		[&] { return assistant.text(Assistant::controlAt("Play") + " .midi-control-function") == expected + "."; }));
}

TEST_CASE("Remove Mapping in a control's context menu removes the user's mapping in the MIDI Remote tab", "[ui]")
{
	Assistant assistant;
	Json own = parameter(1, "volume");
	own["surface"] = g_surface;
	own["control"] = "Knob"; // over the script's
	assistant.app.call("controllerSurface.map", own);
	assistant.app.appUi().docking().open("midiRemote");
	const std::string knob = ".midi-remote-panel .midi-control[control=\"Knob\"]";
	const auto shows = [&](const std::string& function)
	{ return assistant.app.waitUntil([&] { return assistant.text(knob + " .midi-control-function") == function; }); };
	const auto openMenu = [&]
	{
		assistant.step();
		assistant.app.ui().click(assistant.window, {knob, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		REQUIRE(
			assistant.app.waitUntil([&] { return assistant.elements("#midi-remote-control-menu.open").size() == 1; }));
		assistant.step();
	};
	REQUIRE(shows("Channel 2: Volume"));
	openMenu();
	assistant.click("#midi-remote-control-menu .remove-mapping");
	REQUIRE(shows("Channel 1: Pan"));
	CHECK(assistant.mapping("Knob").at("user") == false);
	openMenu();
	CHECK(!assistant.enabled("#midi-remote-control-menu .remove-mapping"));
}

TEST_CASE("the mapping assistant shows without a surface that there is none", "[ui]")
{
	Assistant assistant;
	assistant.open();
	assistant.app.call("controllerSurface.remove", {{"surface", g_surface}});
	REQUIRE(
		assistant.app.waitUntil([&] { return assistant.elements("#mapping-empty").at(0).value("visible", false); }));
	CHECK(!assistant.enabled("#mapping-page-add"));
	assistant.click("#mapping-page-settings .icon"); // does nothing, as it is disabled
	CHECK(assistant.elements("#mapping-page-menu.open").empty());

	// A control with curly brackets in its name, which RmlUi takes for data expressions, shows as any other.
	assistant.app.call("controllerSurface.define",
		{{"vendor", "Acme"}, {"model", "Braces"}, {"controls", {control("{{Knob}}", "knob", 7, 0.0)}}});
	REQUIRE(assistant.app.waitUntil(
		[&] { return assistant.text("#mapping-surface .midi-control .midi-control-name") == "{{Knob}}"; }));
	assistant.click("#mapping-surface .midi-control");
	REQUIRE(assistant.shows("{{Knob}}", "No Function"));
}

TEST_CASE("the mapping assistant has no untranslated text in pseudo mode", "[ui]")
{
	Assistant assistant(true);
	assistant.open();
	assistant.click("#mapping-rows tr[value=m0]");
	REQUIRE(assistant.app.waitUntil([&] { return !assistant.has("#mapping-configuration", "hidden"); }));
	assistant.click("#mapping-expand");
	assistant.step();
	const auto audit = [&](const std::string& selector)
	{
		const Json found = assistant.app.ui().dom(assistant.window, selector, 32).at("elements");
		REQUIRE(!found.empty());
		CHECK(test::translatedTree(found.at(0)));
	};
	audit("#mapping-assistant");
	audit("#mapping-page-menu");
	assistant.click("#mapping-page-add");
	REQUIRE(assistant.app.waitUntil([&] { return assistant.elements("#mapping-page-dialog").size() == 1; }));
	audit("#mapping-page-dialog");
}
