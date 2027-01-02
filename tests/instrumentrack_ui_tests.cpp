// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "testutils/pseudoaudit.h"
#include "uiapp.h"

#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/mixer.h"
#include "ui/pseudolocale.h"
#include "ui/tracklist.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	void click(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	}

	void rightClick(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	}

	void open(test::UiApp& app)
	{
		app.appUi().showProject();
		app.keys().run("window.instrumentRack", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-rack")[0].at("visible") == true; }));
	}

	std::string row(const Json& track)
	{
		return "#instrument-" + std::to_string(track.at("track").at("id").get<uint64_t>());
	}

	std::optional<ui::WindowId> panel(test::UiApp& app, const Json& channel)
	{
		for (const ui::Window* window : app.shell().windows())
		{
			const Json found = elements(app, "#instrument-panel", window->id());
			if (!found.empty() && found[0].at("attributes").at("channel") == channel.dump())
				return window->id();
		}
		return std::nullopt;
	}

	ui::WindowId edit(test::UiApp& app, const Json& synth)
	{
		REQUIRE(app.waitUntil([&] { return !elements(app, row(synth) + " .instrument-edit").empty(); }));
		click(app, row(synth) + " .instrument-edit");
		const Json channel = synth.at("channel").at("id");
		ui::WindowId window{};
		REQUIRE(app.waitUntil(
			[&]
			{
				const auto found = panel(app, channel);
				if (!found.has_value())
					return false;
				window = *found;
				return true;
			}));
		return window;
	}

	void choose(test::UiApp& app, const std::string& selector, const std::string& value,
		std::optional<ui::WindowId> window = std::nullopt)
	{
		const Json choices = test::selectOptions(app, selector, window);
		const auto found =
			std::find_if(choices.begin(), choices.end(), [&](const Json& item) { return item.at("value") == value; });
		REQUIRE(found != choices.end());
		const auto selected = std::find_if(
			choices.begin(), choices.end(), [](const Json& item) { return item.at("selected").get<bool>(); });
		REQUIRE(selected != choices.end());
		click(app, selector, window);
		for (auto option = selected; option != found; option += found > selected ? 1 : -1)
			app.ui().key(window, found > selected ? "Down" : "Up");
		app.ui().key(window, "Enter");
	}

}

TEST_CASE("the instrument rack follows track instruments and project history", "[ui]")
{
	test::UiApp app({900, 640});
	const Json synth =
		app.call("track.add", {{"type", "instrument"}, {"name", "Lead <one>"}, {"instrument", "testSynth"}});
	app.call("track.add", {{"type", "audio"}});
	app.call("track.add", {{"type", "midi"}, {"output", synth.at("channel").at("id")}});
	app.call("track.add", {{"type", "instrument"}}); // no instrument loaded
	open(app);
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").size() == 1; }));
	CHECK(elements(app, row(synth) + " .instrument-name")[0].at("text") == "Lead <one>");
	CHECK(elements(app, row(synth) + " .instrument-type")[0].at("text") == "Test synth");

	app.call("track.set", {{"track", synth.at("track").at("id")}, {"name", "Renamed"}});
	REQUIRE(app.waitUntil([&] { return elements(app, row(synth) + " .instrument-name")[0].at("text") == "Renamed"; }));
	app.call("channel.set", {{"channel", synth.at("channel").at("id")}, {"instrument", ""}});
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").empty(); }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").size() == 1; }));
	app.call("track.remove", {{"track", synth.at("track").at("id")}});
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").empty(); }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").size() == 1; }));
	app.call("project.new");
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").empty(); }));
	CHECK(elements(app, "#instrument-rack-empty")[0].at("visible") == true);
}

// A step that changed only a channel, such as MIDI sends to an instrument or a mute, before the project window has
// read its project: the window, the rack, the inspector and the mixer open on it.
TEST_CASE("the project window opens after a step that changed only a channel", "[ui]")
{
	const bool sends = GENERATE(true, false);
	test::UiApp app({1024, 600});
	const Json synth = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json keys = app.call("track.add", {{"type", "midi"}, {"name", "Keys"}});
	const Json send = {{"effect", "chordGenerator"}, {"on", true}, {"output", synth.at("channel").at("id")}};
	app.call("channel.set",
		sends ? Json{{"channel", keys.at("channel").at("id")}, {"midiSends", {{"slots", Json::array({send})}}}}
			  : Json{{"channel", keys.at("channel").at("id")}, {"mute", true}});
	open(app);
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").size() == 1; }));
	// The toolbar's Deactivate All Mute States lights up with the muted channel.
	REQUIRE(app.waitUntil([&] { return elements(app, "#toolbar button[deactivate=mute].checked").size() == !sends; }));
	app.appUi().docking().open("inspector");
	const uint64_t track = keys.at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil(
		[&]
		{
			app.appUi().trackList()->select({track});
			return app.appUi().trackList()->selection() == std::vector<uint64_t>{track};
		}));
	const std::string output = ".inspector select[control=midiSends-0-output]";
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, output);
			return found.size() == 1 &&
				found[0].at("attributes").value("value", std::string()) ==
				(sends ? synth.at("channel").at("id").dump() : std::string("0"));
		}));
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const std::string strip = ".mixer-channel[channel=" + keys.at("channel").at("id").dump() + "]";
	REQUIRE(app.waitUntil([&] { return elements(app, strip, app.appUi().mixerWindow(1)).size() == 1; }));
}

TEST_CASE("the instrument rack separates Track and Rack sections in both windows", "[ui]")
{
	test::UiApp app({900, 640});
	const bool floating = GENERATE(false, true);
	const Json firstRack = app.call("track.add", {{"type", "rackInstrument"}, {"instrument", "testSynth"}});
	const Json firstTrack = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json secondRack = app.call("track.add", {{"type", "rackInstrument"}}); // unloaded returns stay in Rack
	const Json secondTrack = app.call("track.add", {{"type", "instrument"}, {"instrument", "noteProbe"}});
	open(app);
	if (floating)
		app.keys().run("window.instruments", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return (app.appUi().docking().windowOf("instruments") != nullptr) == floating; }));
	const ui::Window* rackWindow = app.appUi().docking().windowOf("instruments");
	const std::optional<ui::WindowId> window =
		rackWindow != nullptr ? std::optional<ui::WindowId>(rackWindow->id()) : std::nullopt;
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-section", window).size() == 2; }));
	const Json sections = elements(app, ".instrument-section", window);
	CHECK(sections[0].at("attributes").at("kind") == "track");
	CHECK(sections[1].at("attributes").at("kind") == "rack");
	const Json headings = elements(app, ".instrument-section-title", window);
	REQUIRE(headings.size() == 2);
	CHECK(headings[0].at("text") == "Track");
	CHECK(headings[1].at("text") == "Rack");
	for (const auto& [kind, tracks] : {std::pair{"track", Json::array({firstTrack, secondTrack})},
			 std::pair{"rack", Json::array({firstRack, secondRack})}})
	{
		const std::string selector = ".instrument-section[kind=" + std::string(kind) + "] .instrument-entry";
		REQUIRE(app.waitUntil([&] { return elements(app, selector, window).size() == 2; }));
		const Json entries = elements(app, selector, window);
		for (size_t i = 0; i < tracks.size(); ++i)
		{
			CHECK(entries[i].at("id") == row(tracks[i]).substr(1));
			CHECK(entries[i].at("attributes").at("kind") == kind);
		}
	}
}

TEST_CASE("the instrument rack context menu adds a rack instrument in either window", "[ui]")
{
	test::UiApp app({900, 640});
	const bool floating = GENERATE(false, true);
	open(app);
	if (floating)
		app.keys().run("window.instruments", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return (app.appUi().docking().windowOf("instruments") != nullptr) == floating; }));
	const ui::Window* rackWindow = app.appUi().docking().windowOf("instruments");
	const std::optional<ui::WindowId> window =
		rackWindow != nullptr ? std::optional<ui::WindowId>(rackWindow->id()) : std::nullopt;
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-rack-list", window).size() == 1; }));
	app.ui().click(window, {"#instrument-rack-list", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json menu = elements(app, "#instrument-menu-add-rack", window);
			return !menu.empty() && menu[0].at("visible") == true;
		}));
	CHECK(elements(app, "#instrument-menu-add-rack", window)[0].at("text") == "Add Rack Instrument");
	click(app, "#instrument-menu-add-rack", window);
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-rack-instrument-dialog", window).size() == 1; }));
	const Json midiTrack = elements(app, "#rack-create-midi", window);
	REQUIRE(midiTrack.size() == 1);
	CHECK(midiTrack[0].at("attributes").value("help", "") ==
		"Adds a MIDI track that plays the rack instrument, with its output routed to the instrument.");
	click(app, "#add-rack-instrument-dialog button[result=cancel]", window);
	CHECK(app.call("project.get").at("tracks").empty());
}

TEST_CASE("the rack creates standalone instruments in either window and opens their panels", "[ui]")
{
	test::UiApp app({900, 640});
	open(app);
	for (const bool floating : {false, true})
	{
		if (floating)
			app.keys().run("window.instruments", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return (app.appUi().docking().windowOf("instruments") != nullptr) == floating; }));
		const ui::Window* rackWindow = app.appUi().docking().windowOf("instruments");
		const std::optional<ui::WindowId> window =
			rackWindow != nullptr ? std::optional<ui::WindowId>(rackWindow->id()) : std::nullopt;
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-add-rack", window).size() == 1; }));
		click(app, "#instrument-add-rack", window);
		REQUIRE(app.waitUntil([&] { return elements(app, "#add-rack-instrument-dialog", window).size() == 1; }));
		const Json choices = test::selectOptions(app, "#rack-instrument", window);
		size_t selected = 0;
		while (selected < choices.size() && choices[selected].at("value") != "testSynth")
			++selected;
		REQUIRE(selected < choices.size());
		click(app, "#rack-instrument", window);
		for (size_t option = 0; option < selected; ++option)
			app.ui().key(window, "Down");
		click(app, "#rack-instrument", window);
		click(app, "#rack-name", window);
		app.ui().text(window, floating ? "Second" : "Lead <one>");
		if (floating)
			click(app, "#rack-create-midi", window);
		const int position = app.call("history.get").at("position").get<int>();
		click(app, "#rack-create", window);
		REQUIRE(app.waitUntil([&] { return elements(app, "#add-rack-instrument-dialog", window).empty(); }));
		const bool listed = app.waitUntil([&]
			{ return elements(app, ".instrument-entry[kind=rack]", window).size() == (floating ? 2 : 1); },
			std::chrono::seconds(30));
		INFO(elements(app, ".instrument-entry", window).dump());
		REQUIRE(listed);
		const Json project = app.call("project.get");
		Json returned;
		for (const Json& track : project.at("tracks"))
			if (track.at("type") == "rackInstrument")
				returned = track;
		REQUIRE(!returned.is_null());
		REQUIRE(app.waitUntil([&] { return panel(app, returned.at("channel")).has_value(); }));
		CHECK(app.call("history.get").at("position").get<int>() == position + 1);
		CHECK(project.at("tracks").size() == (floating ? 6 : 4));
		CHECK(elements(app, "#instrument-" + returned.at("id").dump() + " .instrument-name", window)[0].at("text") ==
			(floating ? "Second" : "Lead <one>"));
	}
}

TEST_CASE("standalone rack entries follow external changes and select or unload their instruments", "[ui]")
{
	test::UiApp app({900, 640});
	const Json rack =
		app.call("track.add", {{"type", "rackInstrument"}, {"name", "Shared <synth>"}, {"instrument", "testSynth"}});
	open(app);
	// The selector's menu follows the plugin manager while it is closed too.
	const auto offered = [&](const std::string& id)
	{ return !elements(app, R"(#instrument-selector-menu menuitem[instrument=")" + id + R"("])").empty(); };
	REQUIRE(app.waitUntil([&] { return !elements(app, row(rack) + " .instrument-selector").empty(); }));
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return offered("noteProbe"); }));
	app.ui().key(std::nullopt, "Escape");
	app.call("plugins.setHidden", {{"plugin", "builtin:noteProbe"}, {"hidden", true}});
	REQUIRE(app.waitUntil([&] { return !offered("noteProbe"); }));
	app.call("plugins.setHidden", {{"plugin", "builtin:noteProbe"}, {"hidden", false}});
	REQUIRE(app.waitUntil([&] { return offered("noteProbe"); }));
	click(app, row(rack) + " .instrument-add-midi");
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("tracks").size() == 2; }));
	CHECK(app.call("project.get").at("channels")[1].at("output") == rack.at("channel").at("id"));
	app.keys().run("project.addTrack", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-track-dialog").size() == 1; }));
	click(app, "#type-midi");
	const Json outputs = test::selectOptions(app, "#track-output");
	CHECK(std::any_of(outputs.begin(), outputs.end(),
		[&](const Json& option) { return option.at("value") == rack.at("channel").at("id").dump(); }));
	click(app, "#add-track-dialog button[result=cancel]");
	const ui::WindowId window = edit(app, rack);
	const int position = app.call("history.get").at("position").get<int>();
	click(app, row(rack) + " .instrument-selector");
	click(app, "#instrument-selector-menu menuitem.instrument-none");
	const bool unloaded =
		app.waitUntil([&] { return elements(app, row(rack) + " .instrument-type")[0].at("text") == "No Instrument"; });
	INFO(elements(app, row(rack)).dump());
	INFO(elements(app, "#instrument-rack-message").dump());
	REQUIRE(unloaded);
	REQUIRE(app.waitUntil([&] { return !panel(app, rack.at("channel").at("id")); }));
	CHECK(elements(app, row(rack) + " .instrument-edit")[0].at("attributes").contains("disabled"));
	app.call("history.undo", {{"steps", app.call("history.get").at("position").get<int>() - position}});
	REQUIRE(
		app.waitUntil([&] { return elements(app, row(rack) + " .instrument-type")[0].at("text") == "Test synth"; }));
	CHECK(edit(app, rack) != window);
	app.call("track.set", {{"track", rack.at("track").at("id")}, {"name", "Renamed"}});
	REQUIRE(app.waitUntil([&] { return elements(app, row(rack) + " .instrument-name")[0].at("text") == "Renamed"; }));
	app.call("track.remove", {{"track", rack.at("track").at("id")}});
	REQUIRE(app.waitUntil([&] { return elements(app, row(rack)).empty(); }));
}

TEST_CASE("the instrument rack adds MIDI tracks routed to the chosen instrument", "[ui]")
{
	test::UiApp app({900, 640});
	app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json synth = app.call("track.add", {{"type", "instrument"}, {"name", "Lead"}, {"instrument", "testSynth"}});
	open(app);
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").size() == 2; }));
	click(app, row(synth) + " .instrument-add-midi");
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("tracks").size() == 3; }));
	const Json project = app.call("project.get");
	const Json& midi = project.at("tracks").back();
	CHECK(midi.at("type") == "midi");
	CHECK(midi.at("name") == "Lead");
	Json channel;
	for (const Json& each : project.at("channels"))
		if (each.at("id") == midi.at("channel"))
			channel = each;
	CHECK(channel.at("output") == synth.at("channel").at("id"));
	// It is selected, as other added tracks are, so that it plays the keyboard at once (#2887).
	const std::vector<uint64_t> added = {midi.at("id").get<uint64_t>()};
	CHECK(app.waitUntil([&] { return app.appUi().trackList()->selection() == added; }));
	app.call("history.undo");
	CHECK(app.call("project.get").at("tracks").size() == 2);
	app.call("history.redo");
	CHECK(app.call("project.get").at("tracks").size() == 3);
}

TEST_CASE("the instrument rack skips project reads for channel controls that leave its instruments unchanged", "[ui]")
{
	test::UiApp app({900, 640});
	const Json synth = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json bus = app.call("project.get").at("busses")[0].at("id");
	open(app);
	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
	size_t reads = 0;
	size_t steps = 0;
	const ui::Subscription counted = binding.onResult("project.get", [&](const engine::Result&) { ++reads; });
	const ui::Subscription changed = binding.on("history.changed", [&](const engine::Event&) { ++steps; });
	const auto step = [&](const std::string& command, const Json& parameters)
	{
		const size_t before = steps;
		app.call(command, parameters);
		REQUIRE(app.waitUntil([&] { return steps > before && binding.waiting() == 0; }));
	};
	// An already loaded channel must skip even its first level change. The hidden rack must skip them too.
	for (const bool visible : {true, false})
	{
		app.appUi().docking().setVisible("project", "right", visible);
		for (const double level : {-6.0, -12.0})
		{
			step("channel.set",
				{{"channel", synth.at("channel").at("id")}, {"volume", level}, {"pan", level / 24.0},
					{"sends", {{{"send", 1}, {"level", level}}}}});
			step("bus.set", {{"bus", bus}, {"volume", level}});
		}
	}
	step("channel.set", {{"channel", synth.at("channel").at("id")}, {"output", 0}});
	step("channel.set", {{"channel", synth.at("channel").at("id")}, {"mute", true}, {"recordEnable", true}});
	CHECK(reads == 0);

	// An instrument replacement is a channel-only step too, and still needs the rack's new contents.
	step("channel.set", {{"channel", synth.at("channel").at("id")}, {"instrument", "noteProbe"}});
	REQUIRE(
		app.waitUntil([&] { return elements(app, row(synth) + " .instrument-type")[0].at("text") == "Note probe"; }));
	CHECK(reads > 0);
}

TEST_CASE("the instruments window shares the rack and opens Add Track on the instrument page", "[ui]")
{
	test::UiApp app({900, 640});
	open(app);
	click(app, "button[menu=studio-menu]");
	click(app, "menuitem[command=window.instruments]");
	REQUIRE(app.waitUntil([&] { return app.appUi().docking().windowOf("instruments") != nullptr; }));
	const ui::WindowId window = app.appUi().docking().windowOf("instruments")->id();
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-rack", window).size() == 1; }));
	click(app, "#instrument-add-track", window);
	REQUIRE(app.waitUntil(
		[&] { return elements(app, "#track-types", window)[0].at("attributes").at("value") == "instrument"; }));
	click(app, "#track-instrument", window);
	app.ui().key(window, "Down");
	click(app, "#track-instrument", window);
	click(app, "#add-track-confirm", window);
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry", window).size() == 1; }));
	CHECK(app.call("project.get").at("tracks")[0].at("type") == "instrument");
	click(app, "#dock", window);
	REQUIRE(app.waitUntil([&] { return app.appUi().docking().windowOf("instruments") == nullptr; }));
	app.keys().run("window.instrumentRack", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, "#instrument-rack")[0].at("visible") == true &&
				elements(app, ".instrument-entry").size() == 1;
		}));
	click(app, "#instrument-add-track");
	REQUIRE(
		app.waitUntil([&] { return elements(app, "#track-types")[0].at("attributes").at("value") == "instrument"; }));
}

TEST_CASE("instrument control panels edit parameters as one undoable gesture and follow other clients", "[ui]")
{
	test::UiApp app({900, 640});
	const Json synth =
		app.call("track.add", {{"type", "instrument"}, {"name", "Lead <one>"}, {"instrument", "testSynth"}});
	const Json channel = synth.at("channel").at("id");
	open(app);
	const ui::WindowId window = edit(app, synth);
	REQUIRE(app.waitUntil([&] { return elements(app, "valuefield[parameter=0]", window).size() == 1; }));
	CHECK(elements(app, "#instrument-title", window)[0].at("text") == "Lead <one> — Test synth");
	click(app, row(synth) + " .instrument-edit");
	CHECK(panel(app, channel) == window); // opening it twice raises the same window
	const Json position = app.call("history.get").at("position");
	app.ui().wheel(window, {"valuefield[parameter=0]", 0, std::nullopt}, 0.0F, 1.0F);
	app.ui().wheel(window, {"valuefield[parameter=0]", 0, std::nullopt}, 0.0F, 1.0F);
	click(app, "#instrument-title", window);
	const Json target = {{"type", "instrument"}, {"parameter", 0}};
	CHECK(app.call("parameter.get", {{"channel", channel}, {"target", target}}).at("parameter").at("value") ==
		Catch::Approx(0.23));
	CHECK(app.call("history.get").at("position").get<int>() == position.get<int>() + 1);
	CHECK(app.call("automationLane.list").at("lanes").empty());
	app.call("history.undo");
	REQUIRE(app.waitUntil(
		[&]
		{
			return std::stod(elements(app, "valuefield[parameter=0]", window)[0]
						   .at("attributes")
						   .at("value")
						   .get<std::string>()) == 0.25;
		}));
	app.call("parameter.set", {{"channel", channel}, {"target", target}, {"value", 0.5}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return std::stod(elements(app, "valuefield[parameter=0]", window)[0]
						   .at("attributes")
						   .at("value")
						   .get<std::string>()) == 0.5;
		}));
	app.call("track.set", {{"track", synth.at("track").at("id")}, {"name", "Renamed"}});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, "#instrument-title", window)[0].at("text") == "Renamed — Test synth"; }));
}

TEST_CASE("instrument control panels have independent programs and automation controls and close with their instrument",
	"[ui]")
{
	test::UiApp app({900, 640});
	const Json a = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json b = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	open(app);
	const ui::WindowId first = edit(app, a);
	const ui::WindowId second = edit(app, b);
	REQUIRE(app.waitUntil([&] { return test::selectOptions(app, "#instrument-program", first).size() == 3; }));
	click(app, "#instrument-program", first);
	app.ui().key(first, "Down");
	click(app, "#instrument-program", first);
	const Json attack = {{"type", "instrument"}, {"parameter", 1}};
	CHECK(app.call("parameter.get", {{"channel", a.at("channel").at("id")}, {"target", attack}})
			  .at("parameter")
			  .at("value") == Catch::Approx(0.001));
	CHECK(app.call("parameter.get", {{"channel", b.at("channel").at("id")}, {"target", attack}})
			  .at("parameter")
			  .at("value") == Catch::Approx(0.005));
	CHECK(elements(app, "#instrument-write", first)[0].at("attributes").contains("disabled"));
	CHECK(elements(app, "#instrument-write", second)[0].at("attributes").contains("disabled"));
	CHECK(app.call("automationLane.list").at("lanes").empty());
	// Read without lanes must not create any, even after program edits.
	click(app, "#instrument-read", first);
	CHECK(app.call("automationLane.list").at("lanes").empty());
	app.call("automationLane.add", {{"track", a.at("track").at("id")}, {"target", {{"type", "volume"}}}});
	app.call("automationLane.add", {{"track", a.at("track").at("id")}, {"target", attack}, {"write", true}});
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-read.checked", first).size() == 1; }));
	CHECK(elements(app, "#instrument-read.checked", second).empty());
	click(app, "#instrument-read", first);
	REQUIRE(app.waitUntil(
		[&] { return !elements(app, "#instrument-read", first)[0].at("attributes").contains("checked"); }));
	const Json lanes = app.call("automationLane.list", {{"track", a.at("track").at("id")}}).at("lanes");
	REQUIRE(lanes.size() == 2);
	for (const Json& lane : lanes)
	{
		const bool instrument = lane.at("target").at("type") == "instrument";
		CHECK(lane.at("read") == !instrument);
		CHECK(lane.at("write") == instrument);
	}
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-read.checked", first).size() == 1; }));
	app.call("channel.set", {{"channel", a.at("channel").at("id")}, {"instrument", "noteProbe"}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, "#instrument-title", first)[0].at("text").get<std::string>().find("Note probe") !=
				std::string::npos;
		}));
	app.call("track.remove", {{"track", a.at("track").at("id")}});
	REQUIRE(app.waitUntil([&] { return !panel(app, a.at("channel").at("id")); }));
	app.call("project.new");
	REQUIRE(app.waitUntil([&] { return !panel(app, b.at("channel").at("id")); }));
}

TEST_CASE("instrument settings copy between matching panels in one undo step", "[ui]")
{
	test::UiApp app({900, 640});
	const Json a = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json b = app.call("track.add", {{"type", "rackInstrument"}, {"instrument", "testSynth"}});
	const Json other = app.call("track.add", {{"type", "instrument"}, {"instrument", "noteProbe"}});
	open(app);
	const ui::WindowId first = edit(app, a);
	const ui::WindowId second = edit(app, b);
	const ui::WindowId different = edit(app, other);
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-paste", second).size() == 1; }));
	CHECK(elements(app, "#instrument-paste", second)[0].at("attributes").contains("disabled"));
	app.call("instrument.loadProgram", {{"channel", a.at("channel").at("id")}, {"program", "Pad"}});
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-program", first)[0].at("value") == "Pad"; }));
	const Json before = app.call("parameter.list", {{"channel", b.at("channel").at("id")}});
	click(app, "#instrument-functions", first);
	click(app, "#instrument-copy", first);
	REQUIRE(app.waitUntil(
		[&] { return !elements(app, "#instrument-paste", second)[0].at("attributes").contains("disabled"); }));
	CHECK(elements(app, "#instrument-paste", different)[0].at("attributes").contains("disabled"));
	// Copy captures values; later source edits do not change the clipboard.
	app.call("instrument.loadProgram", {{"channel", a.at("channel").at("id")}, {"program", "Pluck"}});
	app.ui().close(first, false);
	REQUIRE(app.waitUntil([&] { return !panel(app, a.at("channel").at("id")); }));
	const int position = app.call("history.get").at("position").get<int>();
	app.ui().click(second, {"#instrument-title", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-paste", second)[0].at("visible") == true; }));
	click(app, "#instrument-paste", second);
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-program", second)[0].at("value") == "Pad"; }));
	CHECK(app.call("history.get").at("position").get<int>() == position + 1);
	CHECK(app.call("automationLane.list").at("lanes").empty());
	app.call("history.undo");
	CHECK(app.call("parameter.list", {{"channel", b.at("channel").at("id")}}) == before);
	app.call("history.redo");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-program", second)[0].at("value") == "Pad"; }));
	app.call("channel.set", {{"channel", b.at("channel").at("id")}, {"instrument", "noteProbe"}});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, "#instrument-paste", second)[0].at("attributes").contains("disabled"); }));
}

TEST_CASE("the rack renames instruments in either window with undo and Escape", "[ui]")
{
	test::UiApp app({900, 640});
	const char* type = GENERATE("instrument", "rackInstrument");
	const bool floating = GENERATE(false, true);
	const Json synth = app.call("track.add", {{"type", type}, {"name", "Before"}, {"instrument", "testSynth"}});
	open(app);
	const ui::WindowId editor = edit(app, synth);
	if (floating)
		app.keys().run("window.instruments", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return (app.appUi().docking().windowOf("instruments") != nullptr) == floating; }));
	const ui::Window* rackWindow = app.appUi().docking().windowOf("instruments");
	const std::optional<ui::WindowId> window =
		rackWindow != nullptr ? std::optional<ui::WindowId>(rackWindow->id()) : std::nullopt;
	const std::string name = row(synth) + " .instrument-name";
	REQUIRE(app.waitUntil([&] { return elements(app, name, window).size() == 1; }));
	const int position = app.call("history.get").at("position").get<int>();
	app.ui().click(window, {name, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	app.ui().text(window, "Lead <renamed>");
	app.ui().key(window, "Enter");
	REQUIRE(app.waitUntil([&] { return elements(app, name, window)[0].at("text") == "Lead <renamed>"; }));
	REQUIRE(app.waitUntil(
		[&] { return elements(app, "#instrument-title", editor)[0].at("text") == "Lead <renamed> — Test synth"; }));
	CHECK(app.call("history.get").at("position").get<int>() == position + 1);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, name, window)[0].at("text") == "Before"; }));
	app.ui().click(window, {name, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	app.ui().text(window, "Cancelled");
	app.ui().key(window, "Escape");
	CHECK(app.call("history.get").at("position").get<int>() == position);
	CHECK(elements(app, name, window)[0].at("text") == "Before");
}

TEST_CASE("instrument panel Write toggles only existing instrument lane flags", "[ui]")
{
	test::UiApp app({900, 640});
	const char* type = GENERATE("instrument", "rackInstrument");
	const Json synth = app.call("track.add", {{"type", type}, {"instrument", "testSynth"}});
	open(app);
	const ui::WindowId window = edit(app, synth);
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-write", window).size() == 1; }));
	CHECK(elements(app, "#instrument-write", window)[0].at("attributes").contains("disabled"));
	const Json track = synth.at("track").at("id");
	app.call("automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}, {"write", true}});
	for (const int parameter : {0, 1})
		app.call("automationLane.add",
			{{"track", track}, {"target", {{"type", "instrument"}, {"parameter", parameter}}}, {"read", false}});
	REQUIRE(app.waitUntil(
		[&] { return !elements(app, "#instrument-write", window)[0].at("attributes").contains("disabled"); }));
	const int position = app.call("history.get").at("position").get<int>();
	click(app, "#instrument-write", window);
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-write.checked", window).size() == 1; }));
	CHECK(app.call("history.get").at("position").get<int>() == position + 1);
	const Json lanes = app.call("automationLane.list", {{"track", track}}).at("lanes");
	REQUIRE(lanes.size() == 3);
	for (const Json& lane : lanes)
	{
		CHECK(lane.at("write") == true);
		CHECK(lane.at("read") == (lane.at("target").at("type") == "volume"));
		CHECK(lane.at("points").empty());
	}
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-write.checked", window).empty(); }));
	app.call("history.redo");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-write.checked", window).size() == 1; }));
	click(app, "#instrument-write", window);
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-write.checked", window).empty(); }));
	const Json off = app.call("automationLane.list", {{"track", track}}).at("lanes");
	for (const Json& lane : off)
		CHECK(lane.at("write") == (lane.at("target").at("type") == "volume"));
	app.call("automationLane.set", {{"lane", lanes[1].at("id")}, {"write", true}});
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-write.checked", window).size() == 1; }));
}

TEST_CASE("an open instrument panel does not add project reads during channel level changes", "[ui]")
{
	test::UiApp app({900, 640});
	const char* type = GENERATE("instrument", "rackInstrument");
	const Json synth = app.call("track.add", {{"type", type}, {"instrument", "testSynth"}});
	open(app);
	const ui::WindowId window = edit(app, synth);
	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil(
		[&] { return elements(app, "valuefield[parameter=0]", window).size() == 1 && binding.waiting() == 0; }));
	const auto reads = std::make_shared<std::atomic<size_t>>(0);
	size_t steps = 0;
	app.engine().setCommandRanHook(
		[reads](const std::string& command)
		{
			if (command == "project.get")
				reads->fetch_add(1);
		});
	const ui::Subscription changed = binding.on("history.changed", [&](const engine::Event&) { ++steps; });
	for (const double level : {-6.0, -12.0, -18.0})
	{
		const size_t before = steps;
		app.call("channel.set", {{"channel", synth.at("channel").at("id")}, {"volume", level}});
		REQUIRE(app.waitUntil([&] { return steps > before && binding.waiting() == 0; }));
	}
	app.engine().setCommandRanHook({});
	CHECK(reads->load() == 0);
	app.ui().close(window, false);
	REQUIRE(app.waitUntil([&] { return !panel(app, synth.at("channel").at("id")); }));
	CHECK(edit(app, synth) != window);
}

namespace
{
	void checkRackPanelActivation(const char* type, int height, bool floating)
	{
		test::UiApp app({1024, height});
		const Json synth = app.call("track.add", {{"type", type}, {"instrument", "testSynth"}});
		const Json channel = synth.at("channel").at("id");
		open(app);
		const ui::WindowId editor = edit(app, synth);
		if (floating)
			app.keys().run("window.instruments", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return (app.appUi().docking().windowOf("instruments") != nullptr) == floating; }));
		const ui::Window* rackWindow = app.appUi().docking().windowOf("instruments");
		const std::optional<ui::WindowId> window =
			rackWindow != nullptr ? std::optional<ui::WindowId>(rackWindow->id()) : std::nullopt;
		REQUIRE(app.waitUntil([&] { return elements(app, row(synth) + " .instrument-active", window).size() == 1; }));
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-active.checked", editor).size() == 1; }));
		click(app, row(synth) + " .instrument-active", window);
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-active.checked", editor).empty(); }));
		CHECK(!app.call("project.get").at("channels")[0].at("instrumentActive").get<bool>());
		click(app, "#instrument-active", editor);
		REQUIRE(app.waitUntil(
			[&] { return elements(app, row(synth) + " .instrument-active.checked", window).size() == 1; }));
		app.call("parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", 0}}}, {"value", 0.4}});
		click(app, row(synth) + " .instrument-ab", window);
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-ab", editor)[0].at("text") == "B"; }));
		app.call("parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", 0}}}, {"value", 0.7}});
		click(app, "#instrument-ab", editor);
		REQUIRE(
			app.waitUntil([&] { return elements(app, row(synth) + " .instrument-ab", window)[0].at("text") == "A"; }));
		CHECK(app.call("parameter.get", {{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", 0}}}})
				  .at("parameter")
				  .at("value") == 0.4);
		click(app, "#instrument-functions", editor);
		click(app, "#instrument-copy-ab", editor);
		click(app, "#instrument-ab", editor);
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-ab", editor)[0].at("text") == "B"; }));
		CHECK(app.call("parameter.get", {{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", 0}}}})
				  .at("parameter")
				  .at("value") == 0.4);
		app.call("history.undo");
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-ab", editor)[0].at("text") == "A"; }));
	}
}

TEST_CASE("rack and panel activation and A/B controls follow each other in compact windows: instrument track", "[ui]")
{
	const int height = GENERATE(600, 684);
	const bool floating = GENERATE(false, true);
	checkRackPanelActivation("instrument", height, floating);
}

TEST_CASE("rack and panel activation and A/B controls follow each other in compact windows: rack instrument", "[ui]")
{
	const int height = GENERATE(600, 684);
	const bool floating = GENERATE(false, true);
	checkRackPanelActivation("rackInstrument", height, floating);
}

namespace
{
	void checkRackQuickControls(const char* type, int height, bool floating)
	{
		test::UiApp app({1024, height});
		const Json synth = app.call("track.add", {{"type", type}, {"instrument", "testSynth"}});
		const Json track = synth.at("track").at("id");
		const Json channel = synth.at("channel").at("id");
		const Json target = {{"type", "instrument"}, {"parameter", 0}};
		app.call("quickControl.assign", {{"track", track}, {"slot", 0}, {"target", target}});
		app.call("quickControl.assign", {{"track", track}, {"slot", 1}, {"target", {{"type", "mute"}}}});
		app.call("quickControl.assign", {{"track", track}, {"slot", 2}, {"target", {{"type", "volume"}}}});
		open(app);
		if (floating)
			app.keys().run("window.instruments", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return (app.appUi().docking().windowOf("instruments") != nullptr) == floating; }));
		const ui::Window* rackWindow = app.appUi().docking().windowOf("instruments");
		const std::optional<ui::WindowId> window =
			rackWindow != nullptr ? std::optional<ui::WindowId>(rackWindow->id()) : std::nullopt;
		const std::string toggle = row(synth) + " .instrument-quick-toggle";
		REQUIRE(app.waitUntil([&] { return elements(app, toggle, window).size() == 1; }));
		CHECK(elements(app, row(synth) + " .instrument-quick-control", window).empty());
		click(app, toggle, window);
		const std::string value = row(synth) + " valuefield[slot=0]";
		REQUIRE(app.waitUntil([&] { return elements(app, value, window).size() == 1; }));
		CHECK(elements(app, row(synth) + " .instrument-quick-control", window).size() == 8);
		ui::EngineBinding& binding = app.appUi().binding();
		REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
		size_t reads = 0;
		const ui::Subscription counted = binding.onResult("project.get", [&](const engine::Result&) { ++reads; });
		const int position = app.call("history.get").at("position").get<int>();
		app.ui().wheel(window, {value, 0, std::nullopt}, 0.0F, 1.0F);
		app.ui().wheel(window, {value, 0, std::nullopt}, 0.0F, 1.0F);
		click(app, row(synth) + " .instrument-name", window);
		REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
		CHECK(app.call("parameter.get", {{"channel", channel}, {"target", target}}).at("parameter").at("value") ==
			Catch::Approx(0.23));
		CHECK(app.call("history.get").at("position").get<int>() == position + 1);
		CHECK(reads == 0);
		app.call("history.undo");
		REQUIRE(app.waitUntil([&] { return elements(app, value, window)[0].at("attributes").at("value") == "0.25"; }));
		REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
		reads = 0; // undo may refresh other project views; the next level-only edit must not
		app.call("channel.set", {{"channel", channel}, {"volume", -6.0}});
		REQUIRE(app.waitUntil(
			[&]
			{
				return elements(app, row(synth) + " valuefield[slot=2]", window)[0].at("attributes").at("value") ==
					"-6" &&
					binding.waiting() == 0;
			}));
		CHECK(reads == 0);
		app.call("parameter.set", {{"channel", channel}, {"target", target}, {"value", 0.6}});
		REQUIRE(app.waitUntil([&] { return elements(app, value, window)[0].at("attributes").at("value") == "0.6"; }));
		const std::string mute = row(synth) + " select[slot=1]";
		click(app, mute, window);
		app.ui().key(window, "Down");
		click(app, mute, window);
		REQUIRE(app.waitUntil([&] { return app.call("project.get").at("channels")[0].at("mute") == true; }));
		app.call("quickControl.assign", {{"track", track}, {"slot", 0}, {"target", nullptr}});
		REQUIRE(app.waitUntil([&] { return elements(app, value, window).empty(); }));
		click(app, toggle, window);
		CHECK(elements(app, row(synth) + " .instrument-quick-control", window).empty());
	}
}

TEST_CASE(
	"rack quick controls edit assigned parameters without project reads in compact windows: instrument track", "[ui]")
{
	const int height = GENERATE(600, 684);
	const bool floating = GENERATE(false, true);
	checkRackQuickControls("instrument", height, floating);
}

TEST_CASE(
	"rack quick controls edit assigned parameters without project reads in compact windows: rack instrument", "[ui]")
{
	const int height = GENERATE(600, 684);
	const bool floating = GENERATE(false, true);
	checkRackQuickControls("rackInstrument", height, floating);
}

namespace
{
	void checkRackReplacement(const char* type, int height, bool floating)
	{
		test::UiApp app({1024, height});
		const Json synth = app.call("track.add", {{"type", type}, {"instrument", "testSynth"}});
		const Json channel = synth.at("channel").at("id");
		open(app);
		const ui::WindowId editor = edit(app, synth);
		if (floating)
			app.keys().run("window.instruments", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return (app.appUi().docking().windowOf("instruments") != nullptr) == floating; }));
		const ui::Window* rackWindow = app.appUi().docking().windowOf("instruments");
		const std::optional<ui::WindowId> window =
			rackWindow != nullptr ? std::optional<ui::WindowId>(rackWindow->id()) : std::nullopt;
		const std::string program = row(synth) + " .instrument-program";
		REQUIRE(app.waitUntil([&] { return elements(app, program, window).size() == 1; }));
		app.call("instrument.setActive", {{"channel", channel}, {"active", false}});
		app.call("channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
		REQUIRE(app.waitUntil(
			[&] { return elements(app, row(synth) + " .instrument-type", window)[0].at("text") == "Note probe"; }));
		CHECK(app.call("project.get").at("channels")[0].at("instrumentActive") == true);
		CHECK(elements(app, program, window)[0].at("attributes").contains("disabled"));
		app.call("history.undo");
		REQUIRE(app.waitUntil(
			[&] { return elements(app, row(synth) + " .instrument-type", window)[0].at("text") == "Test synth"; }));
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-active.checked", editor).empty(); }));
		const int position = app.call("history.get").at("position").get<int>();
		choose(app, program, "Pluck", window);
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-program", editor)[0].at("value") == "Pluck"; }));
		CHECK(app.call("project.get").at("channels")[0].at("instrumentActive") == false);
		CHECK(app.call("history.get").at("position").get<int>() == position + 1);
		app.call("history.undo");
		REQUIRE(
			app.waitUntil([&] { return elements(app, program, window)[0].at("value").get<std::string>().empty(); }));
		app.call("instrument.loadProgram", {{"channel", channel}, {"program", "Pad"}});
		REQUIRE(app.waitUntil([&] { return elements(app, program, window)[0].at("value") == "Pad"; }));
		app.call("parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", 0}}}, {"value", 0.123}});
		REQUIRE(
			app.waitUntil([&] { return elements(app, program, window)[0].at("value").get<std::string>().empty(); }));
		app.call("channel.set", {{"channel", channel}, {"instrument", ""}});
		REQUIRE(app.waitUntil(
			[&] { return elements(app, "#instrument-find", window)[0].at("attributes").contains("disabled"); }));
	}
}

TEST_CASE("rack replacement activates instruments and factory programs follow the panel without activating it: "
		  "instrument track",
	"[ui]")
{
	const int height = GENERATE(600, 684);
	const bool floating = GENERATE(false, true);
	checkRackReplacement("instrument", height, floating);
}

TEST_CASE("rack replacement activates instruments and factory programs follow the panel without activating it: rack "
		  "instrument",
	"[ui]")
{
	const int height = GENERATE(600, 684);
	const bool floating = GENERATE(false, true);
	checkRackReplacement("rackInstrument", height, floating);
}

TEST_CASE("rack toolbar finds instruments and shows or hides all track quick controls in compact windows", "[ui]")
{
	const int height = GENERATE(600, 684);
	const bool floating = GENERATE(false, true);
	test::UiApp app({1024, height});
	std::vector<Json> synths;
	synths.reserve(10);
	for (int i = 0; i < 10; ++i)
		synths.push_back(app.call("track.add",
			{{"type", i % 2 == 0 ? "instrument" : "rackInstrument"}, {"instrument", "testSynth"},
				{"name", "Keys <" + std::to_string(i) + ">&"}}));
	open(app);
	if (floating)
		app.keys().run("window.instruments", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return (app.appUi().docking().windowOf("instruments") != nullptr) == floating; }));
	const ui::Window* rackWindow = app.appUi().docking().windowOf("instruments");
	const std::optional<ui::WindowId> window =
		rackWindow != nullptr ? std::optional<ui::WindowId>(rackWindow->id()) : std::nullopt;
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-find", window).size() == 1; }));
	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
	size_t reads = 0;
	const ui::Subscription counted = binding.onResult("project.get", [&](const engine::Result&) { ++reads; });
	const Json position = app.call("history.get").at("position");
	const Json target = synths.back().at("track").at("id");
	choose(app, "#instrument-find", target.dump(), window);
	REQUIRE(app.waitUntil([&] { return elements(app, row(synths.back()) + ".located", window).size() == 1; }));
	const Json name = elements(app, row(synths.back()) + " .instrument-name", window)[0].at("box");
	const Json list = elements(app, "#instrument-rack-list", window)[0].at("box");
	CHECK(name.at("y").get<double>() >= list.at("y").get<double>());
	CHECK(name.at("y").get<double>() + name.at("height").get<double>() <=
		list.at("y").get<double>() + list.at("height").get<double>());
	click(app, "#instrument-quick-all", window);
	REQUIRE(app.waitUntil(
		[&] { return elements(app, ".instrument-quick-control", window).size() == 80 && binding.waiting() == 0; }));
	choose(app, "#instrument-find", synths.front().at("track").at("id").dump(), window);
	choose(app, "#instrument-find", target.dump(), window);
	const Json expandedName = elements(app, row(synths.back()) + " .instrument-name", window)[0].at("box");
	CHECK(expandedName.at("y").get<double>() >= list.at("y").get<double>());
	CHECK(expandedName.at("y").get<double>() + expandedName.at("height").get<double>() <=
		list.at("y").get<double>() + list.at("height").get<double>());
	click(app, row(synths.back()) + " .instrument-quick-toggle", window);
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-quick-control", window).size() == 72; }));
	CHECK(elements(app, "#instrument-quick-all.checked", window).empty());
	click(app, "#instrument-quick-all", window);
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-quick-control", window).size() == 80; }));
	click(app, "#instrument-quick-all", window);
	REQUIRE(app.waitUntil(
		[&] { return elements(app, ".instrument-quick-control", window).empty() && binding.waiting() == 0; }));
	CHECK(reads == 0);
	CHECK(app.call("history.get").at("position") == position);
	app.call("track.set", {{"track", target}, {"name", "Renamed <keys>"}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json choices = test::selectOptions(app, "#instrument-find", window);
			return std::any_of(choices.begin(), choices.end(),
				[&](const Json& item) { return item.at("text") == "Rack: Renamed <keys>"; });
		}));
	app.call("track.remove", {{"track", target}});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, "#instrument-find", window)[0].at("value").get<std::string>().empty(); }));
	app.call("project.new");
	REQUIRE(app.waitUntil(
		[&] { return elements(app, "#instrument-quick-all", window)[0].at("attributes").contains("disabled"); }));
}

namespace
{
	void checkRackInputOptions(const char* type, int height, bool floating)
	{
		test::UiApp app({1024, height});
		const Json synth = app.call("track.add", {{"type", type}, {"instrument", "testSynth"}});
		const Json other = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
		const Json keys = app.call(
			"track.add", {{"type", "midi"}, {"name", "Keys <one>&"}, {"output", synth.at("channel").at("id")}});
		const Json rhythm =
			app.call("track.add", {{"type", "midi"}, {"name", "Rhythm"}, {"output", synth.at("channel").at("id")}});
		app.call("track.add", {{"type", "midi"}, {"name", "Elsewhere"}, {"output", other.at("channel").at("id")}});
		open(app);
		const Json send = {{"effect", "chordGenerator"}, {"on", true}, {"output", synth.at("channel").at("id")}};
		app.call("channel.set",
			{{"channel", other.at("channel").at("id")}, {"midiSends", {{"slots", Json::array({send})}}}});
		if (floating)
			app.keys().run("window.instruments", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return (app.appUi().docking().windowOf("instruments") != nullptr) == floating; }));
		const ui::Window* rackWindow = app.appUi().docking().windowOf("instruments");
		const std::optional<ui::WindowId> window =
			rackWindow != nullptr ? std::optional<ui::WindowId>(rackWindow->id()) : std::nullopt;
		const std::string inputs = row(synth) + " .instrument-inputs";
		REQUIRE(app.waitUntil([&] { return elements(app, inputs, window).size() == 1; }));
		const std::string mute = ".instrument-input-mute[channel=" + keys.at("channel").at("id").dump() + "]";
		const std::string solo = ".instrument-input-solo[channel=" + rhythm.at("channel").at("id").dump() + "]";
		click(app, inputs, window);
		REQUIRE(app.waitUntil(
			[&] { return elements(app, "#instrument-input-menu .instrument-input-select", window).size() == 3; }));
		CHECK(elements(app, mute, window)[0].at("text") == "Mute: Keys <one>&");
		ui::EngineBinding& binding = app.appUi().binding();
		REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
		size_t reads = 0;
		const ui::Subscription counted = binding.onResult("project.get", [&](const engine::Result&) { ++reads; });
		const auto flag = [&](const Json& channel, const char* property)
		{
			const Json channels = app.call("project.get").at("channels");
			const auto found = std::find_if(
				channels.begin(), channels.end(), [&](const Json& value) { return value.at("id") == channel; });
			REQUIRE(found != channels.end());
			return found->at(property).get<bool>();
		};
		const int position = app.call("history.get").at("position").get<int>();
		click(app, mute, window);
		REQUIRE(app.waitUntil([&] { return flag(keys.at("channel").at("id"), "mute") && binding.waiting() == 0; }));
		CHECK(app.call("history.get").at("position").get<int>() == position + 1);
		click(app, inputs, window);
		REQUIRE(app.waitUntil([&] { return elements(app, mute + ".checked", window).size() == 1; }));
		click(app, solo, window);
		REQUIRE(app.waitUntil([&] { return flag(rhythm.at("channel").at("id"), "solo") && binding.waiting() == 0; }));
		CHECK(!flag(keys.at("channel").at("id"), "solo"));
		CHECK(!flag(synth.at("channel").at("id"), "mute"));
		CHECK(reads == 0);
		app.call("history.undo");
		REQUIRE(app.waitUntil([&] { return !flag(rhythm.at("channel").at("id"), "solo") && binding.waiting() == 0; }));
		click(app, inputs, window);
		const std::string select = ".instrument-input-select[track=" + keys.at("track").at("id").dump() + "]";
		click(app, select, window);
		REQUIRE(app.waitUntil(
			[&]
			{
				return app.appUi().trackList()->selection() ==
					std::vector<uint64_t>{keys.at("track").at("id").get<uint64_t>()};
			}));
		click(app, inputs, window);
		app.call("track.set", {{"track", keys.at("track").at("id")}, {"name", "Renamed <keys>"}});
		REQUIRE(app.waitUntil([&] { return elements(app, mute, window)[0].at("text") == "Mute: Renamed <keys>"; }));
		app.call("channel.set", {{"channel", other.at("channel").at("id")}, {"midiSends", {{"bypass", true}}}});
		REQUIRE(app.waitUntil(
			[&] { return elements(app, "#instrument-input-menu .instrument-input-select", window).size() == 2; }));
		app.call("channel.set", {{"channel", keys.at("channel").at("id")}, {"output", 0}});
		REQUIRE(app.waitUntil(
			[&] { return elements(app, "#instrument-input-menu .instrument-input-select", window).size() == 1; }));
		app.call("track.remove", {{"track", rhythm.at("track").at("id")}});
		REQUIRE(app.waitUntil(
			[&] { return elements(app, "#instrument-input-menu .instrument-input-empty", window).size() == 1; }));
	}
}

TEST_CASE(
	"rack input options select mute and solo only tracks with MIDI routes to that instrument: instrument track", "[ui]")
{
	const int height = GENERATE(600, 684);
	const bool floating = GENERATE(false, true);
	checkRackInputOptions("instrument", height, floating);
}

TEST_CASE(
	"rack input options select mute and solo only tracks with MIDI routes to that instrument: rack instrument", "[ui]")
{
	const int height = GENERATE(600, 684);
	const bool floating = GENERATE(false, true);
	checkRackInputOptions("rackInstrument", height, floating);
}

namespace
{
	void checkRackFreeze(const char* type, int height, bool floating)
	{
		test::UiApp app({1024, height});
		app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
		app.call("settings.set", {{"key", "render.freezeTail"}, {"value", 0.0}});
		const Json synth = app.call("track.add", {{"type", type}, {"instrument", "testSynth"}});
		const Json source = std::string(type) == "rackInstrument"
			? app.call("track.add", {{"type", "midi"}, {"output", synth.at("channel").at("id")}})
			: synth;
		const Json part =
			app.call("midiPart.add", {{"track", source.at("track").at("id")}, {"position", 0}, {"length", 430080}});
		app.call("note.add",
			{{"part", part.at("part").at("id")},
				{"notes", {{{"position", 0}, {"length", 430080}, {"pitch", 60}, {"velocity", 0.8}}}}});
		const Json other = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
		const Json rack = app.call("track.add", {{"type", "rackInstrument"}});
		const test::TempDir dir;
		app.call("project.save", {{"path", (dir.path() / "rack-freeze.dawproject").u8string()}});
		open(app);
		app.appUi().trackList()->select({other.at("track").at("id").get<uint64_t>()});
		if (floating)
			app.keys().run("window.instruments", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return (app.appUi().docking().windowOf("instruments") != nullptr) == floating; }));
		const ui::Window* rackWindow = app.appUi().docking().windowOf("instruments");
		const std::optional<ui::WindowId> window =
			rackWindow != nullptr ? std::optional<ui::WindowId>(rackWindow->id()) : std::nullopt;
		const std::string freeze = row(synth) + " .instrument-freeze";
		REQUIRE(app.waitUntil([&] { return elements(app, freeze, window).size() == 1; }));
		REQUIRE(!elements(app, freeze, window)[0].at("attributes").contains("disabled"));
		CHECK(elements(app, row(rack) + " .instrument-freeze", window)[0].at("attributes").contains("disabled"));
		const auto frozen = [&](const Json& track)
		{
			const Json tracks = app.call("project.get").at("tracks");
			const auto found =
				std::find_if(tracks.begin(), tracks.end(), [&](const Json& value) { return value.at("id") == track; });
			REQUIRE(found != tracks.end());
			return found->at("frozen");
		};
		const Json position = app.call("history.get").at("position");
		click(app, freeze, window);
		REQUIRE(app.waitUntil([&] { return elements(app, "#freeze-options-dialog", window).size() == 1; }));
		click(app, "#freeze-options-dialog button[result=cancel]", window);
		CHECK(frozen(synth.at("track").at("id")).is_null());
		CHECK(app.call("history.get").at("position") == position);
		click(app, freeze, window);
		REQUIRE(app.waitUntil([&] { return elements(app, "#freeze-options-dialog", window).size() == 1; }));
		click(app, "#freeze-inserts", window);
		bool finished = false;
		const ui::Subscription done =
			app.appUi().binding().on("job.finished", [&](const engine::Event&) { finished = true; });
		click(app, "#freeze-options-ok", window);
		REQUIRE(app.waitUntil([&] { return finished && !frozen(synth.at("track").at("id")).is_null(); }));
		REQUIRE(app.waitUntil([&] { return elements(app, freeze + ".checked", window).size() == 1; }));
		CHECK(frozen(synth.at("track").at("id")).at("inserts") == false);
		CHECK(frozen(other.at("track").at("id")).is_null());
		click(app, freeze, window);
		REQUIRE(app.waitUntil([&] { return elements(app, "#unfreeze-options-dialog", window).size() == 1; }));
		click(app, "#unfreeze-options-ok", window);
		REQUIRE(app.waitUntil([&] { return frozen(synth.at("track").at("id")).is_null(); }));
		REQUIRE(app.waitUntil([&] { return elements(app, freeze + ".checked", window).empty(); }));
		app.call("history.undo");
		REQUIRE(app.waitUntil([&] { return elements(app, freeze + ".checked", window).size() == 1; }));
	}
}

TEST_CASE(
	"rack freeze controls use the existing dialogs in their own window for the chosen track only: instrument track",
	"[ui]")
{
	const int height = GENERATE(600, 684);
	const bool floating = GENERATE(false, true);
	checkRackFreeze("instrument", height, floating);
}

TEST_CASE(
	"rack freeze controls use the existing dialogs in their own window for the chosen track only: rack instrument",
	"[ui]")
{
	const int height = GENERATE(600, 684);
	const bool floating = GENERATE(false, true);
	checkRackFreeze("rackInstrument", height, floating);
}

TEST_CASE("the instrument selector searches the offered instruments and chooses the active collection", "[ui]")
{
	test::UiApp app({900, 640});
	const Json rack = app.call("track.add", {{"type", "rackInstrument"}, {"instrument", "testSynth"}});
	open(app);
	const std::string menu = "#instrument-selector-menu";
	const auto item = [&](const std::string& id) { return menu + R"( menuitem[instrument=")" + id + R"("])"; };
	const auto shown = [&](const std::string& id)
	{
		const Json found = elements(app, item(id));
		if (found.empty())
			return false;
		const Json classes = found[0].value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "hidden") == classes.end();
	};
	REQUIRE(app.waitUntil([&] { return !elements(app, row(rack) + " .instrument-selector").empty(); }));
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return shown("noteProbe") && shown("testSynth"); }));
	CHECK(elements(app, item("testSynth"))[0].at("attributes").contains("checked")); // the loaded one

	// The search finds instruments by a part of their name or their category, in any case (reference manual p. 984).
	click(app, menu + " input.insert-search");
	app.ui().text(std::nullopt, "PROBE");
	REQUIRE(app.waitUntil([&] { return shown("noteProbe") && !shown("testSynth"); }));
	for (int i = 0; i < 5; ++i)
		app.ui().key(std::nullopt, "Backspace");
	app.ui().text(std::nullopt, "instrument"); // a feature of every built-in instrument
	REQUIRE(app.waitUntil([&] { return shown("noteProbe") && shown("testSynth"); }));
	const int position = app.call("history.get").at("position").get<int>();
	click(app, item("noteProbe"));
	REQUIRE(
		app.waitUntil([&] { return elements(app, row(rack) + " .instrument-type")[0].at("text") == "Note probe"; }));
	CHECK(app.call("history.get").at("position").get<int>() == position + 1);

	// The Default collection sorts by category or vendor, under their headers.
	const std::string options = menu + " menuitem[submenu=collections]";
	const auto option = [&](const std::string& selector)
	{
		click(app, row(rack) + " .instrument-selector");
		REQUIRE(app.waitUntil([&] { return !elements(app, options).empty(); }));
		app.ui().move(std::nullopt, {options, 0, std::nullopt});
		REQUIRE(app.waitUntil([&] { return elements(app, menu + " " + selector)[0].at("visible") == true; }));
		click(app, menu + " " + selector);
	};
	option(".instrument-sort-category");
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return !elements(app, menu + " .instrument-group").empty(); }));
	// The categories of the plug-in manager's Sort By Category: Other has the probe.
	std::vector<std::string> categories;
	for (const Json& header : elements(app, menu + " .instrument-group"))
		categories.push_back(header.at("text").get<std::string>());
	CHECK(categories == std::vector<std::string>{"Drum Machine", "Other", "Sampler", "Synthesizer"});
	CHECK(elements(app, menu + " .instrument-sort-category")[0].at("attributes").contains("checked"));
	app.ui().key(std::nullopt, "Escape");
	option(".instrument-sort-vendor");
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return !elements(app, menu + " .instrument-group").empty(); }));
	CHECK(elements(app, menu + " .instrument-group")[0].at("text") == "GNUbase");
	CHECK(elements(app, menu + " .instrument-sort-vendor")[0].at("attributes").contains("checked"));
	CHECK(
		!elements(app, menu + " .instrument-sort-category")[0].value("attributes", Json::object()).contains("checked"));
	app.ui().key(std::nullopt, "Escape");
	// Choosing the checked sort again turns sorting off: the collection's own order, without headers.
	option(".instrument-sort-vendor");
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return shown("noteProbe") && shown("testSynth"); }));
	CHECK(elements(app, menu + " .instrument-group").empty());
	CHECK(!elements(app, menu + " .instrument-sort-vendor")[0].value("attributes", Json::object()).contains("checked"));
	app.ui().key(std::nullopt, "Escape");

	// Another collection: its folders and only its instruments; the Default's sort options don't apply to it.
	app.call("plugins.collectionAdd", {{"kind", "instrument"}, {"name", "Few & <far>"}});
	app.call("plugins.collectionSetEntries",
		{{"kind", "instrument"}, {"name", "Few & <far>"},
			{"entries", Json::array({{{"type", "folder"}, {"name", "Synths"}, {"plugins", {"builtin:testSynth"}}}})}});
	option(R"(.instrument-collection[collection="Few & <far>"])");
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.call("plugins.get").at("collections").at("instrument").at("activeCollection") == "Few & <far>";
		}));
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return !shown("noteProbe") && shown("testSynth"); }));
	CHECK(elements(app, menu + " .instrument-group")[0].at("text") == "Synths");
	CHECK(elements(app, menu + " .instrument-sort-category")[0].at("attributes").contains("disabled"));
	CHECK(elements(app, R"(.instrument-collection[collection="Few & <far>"])")[0].at("attributes").contains("checked"));
	app.ui().key(std::nullopt, "Escape");

	// The search hides the headers with no instrument left under them, and the collection's separators.
	app.call("plugins.collectionSetEntries",
		{{"kind", "instrument"}, {"name", "Few & <far>"},
			{"entries",
				Json::array({{{"type", "folder"}, {"name", "Synths"}, {"plugins", {"builtin:testSynth"}}},
					{{"type", "separator"}},
					{{"type", "folder"}, {"name", "Gone"}, {"plugins", {"clap:gone"}}}, // nothing to offer: no header
					{{"type", "folder"}, {"name", "Probes"}, {"plugins", {"builtin:noteProbe"}}}})}});
	const auto headers = [&]
	{
		std::vector<std::string> names;
		for (const Json& header : elements(app, menu + " .instrument-group"))
		{
			const Json classes = header.value("classes", Json::array());
			if (std::find(classes.begin(), classes.end(), "hidden") == classes.end())
				names.push_back(header.at("text").get<std::string>());
		}
		return names;
	};
	const auto separatorShown = [&]
	{
		const Json found = elements(app, menu + " menuseparator.instrument-separator");
		return !found.empty() && found[0].at("visible") == true;
	};
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return shown("noteProbe") && shown("testSynth"); }));
	CHECK(headers() == std::vector<std::string>{"Synths", "Probes"});
	CHECK(separatorShown());
	click(app, menu + " input.insert-search");
	app.ui().text(std::nullopt, "probe");
	REQUIRE(app.waitUntil([&] { return shown("noteProbe") && !shown("testSynth"); }));
	CHECK(headers() == std::vector<std::string>{"Probes"});
	CHECK(!separatorShown());
	for (int i = 0; i < 5; ++i)
		app.ui().key(std::nullopt, "Backspace");
	REQUIRE(app.waitUntil([&] { return shown("noteProbe") && shown("testSynth"); }));
	CHECK(headers() == std::vector<std::string>{"Synths", "Probes"});
	CHECK(separatorShown());

	// An instrument right after a folder isn't part of it: a separator is between them, and a search for the instrument
	// hides the folder's header. No instrument to offer leaves one separator between the selector's own items.
	app.call("plugins.collectionSetEntries",
		{{"kind", "instrument"}, {"name", "Few & <far>"},
			{"entries",
				Json::array({{{"type", "folder"}, {"name", "Synths"}, {"plugins", {"builtin:testSynth"}}},
					{{"type", "plugin"}, {"id", "builtin:noteProbe"}}})}});
	REQUIRE(app.waitUntil([&] { return headers() == std::vector<std::string>{"Synths"}; }));
	CHECK(separatorShown());
	app.ui().text(std::nullopt, "probe");
	REQUIRE(app.waitUntil([&] { return shown("noteProbe") && !shown("testSynth"); }));
	CHECK(headers().empty());
	CHECK(elements(app, menu + " > menuseparator").size() == 3);
	app.call("plugins.collectionSetEntries",
		{{"kind", "instrument"}, {"name", "Few & <far>"}, {"entries", Json::array({{{"type", "separator"}}})}});
	REQUIRE(app.waitUntil([&] { return elements(app, item("noteProbe")).empty(); }));
	CHECK(elements(app, menu + " > menuseparator").size() == 1);
	app.ui().key(std::nullopt, "Escape");
	option(R"(.instrument-collection[collection="Default"])");
	REQUIRE(app.waitUntil([&]
		{ return app.call("plugins.get").at("collections").at("instrument").at("activeCollection") == "Default"; }));
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return shown("noteProbe") && shown("testSynth"); }));
}

TEST_CASE("the instrument selector and Add Rack Instrument offer scanned third-party instruments", "[ui]")
{
	test::UiApp app({900, 640});
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	const test::TempDir dir;
	const auto writePlugin = [&dir](const std::string& name)
	{
		const std::filesystem::path file = dir.path() / name;
		std::ofstream(file, std::ios::binary | std::ios::trunc) << "plugin";
		return file.u8string();
	};
	app.call("plugins.scan",
		{{"paths", Json::array({writePlugin("gain.test"), writePlugin("synth.test")})}, {"timeout", 30000}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json plugins = app.call("plugins.get");
			return std::any_of(plugins.at("plugins").begin(), plugins.at("plugins").end(),
				[](const Json& plugin) { return plugin.at("id") == "test:synth"; });
		}));
	const Json rack = app.call("track.add", {{"type", "rackInstrument"}, {"instrument", "testSynth"}});
	open(app);
	const std::string menu = "#instrument-selector-menu";
	const auto item = [&](const std::string& id) { return menu + R"( menuitem[instrument=")" + id + R"("])"; };
	const auto shown = [&](const std::string& id)
	{
		const Json found = elements(app, item(id));
		if (found.empty())
			return false;
		const Json classes = found[0].value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "hidden") == classes.end();
	};
	REQUIRE(app.waitUntil([&] { return !elements(app, row(rack) + " .instrument-selector").empty(); }));
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return shown("test:synth") && shown("noteProbe"); }));
	CHECK(elements(app, item("test:gain")).empty()); // an effect stays out of the instrument selector

	// The search matches the third-party instrument's name.
	click(app, menu + " input.insert-search");
	app.ui().text(std::nullopt, "gnubase");
	REQUIRE(app.waitUntil([&] { return shown("test:synth") && !shown("noteProbe"); }));

	// A change of the plugins while the user searches keeps the search field's focus and text, and filters the new
	// items.
	app.call("plugins.setHidden", {{"plugin", "test:synth"}, {"hidden", true}});
	REQUIRE(app.waitUntil([&] { return elements(app, item("test:synth")).empty(); }));
	CHECK(!shown("noteProbe"));
	app.call("plugins.setHidden", {{"plugin", "test:synth"}, {"hidden", false}});
	REQUIRE(app.waitUntil([&] { return shown("test:synth"); }));
	app.ui().text(std::nullopt, " test");
	REQUIRE(app.waitUntil([&] { return shown("test:synth") && !shown("noteProbe"); }));
	CHECK(elements(app, menu + " input.insert-search")[0].at("value") == "gnubase test");
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().key(std::nullopt, "Backspace");
	REQUIRE(app.waitUntil([&] { return shown("test:synth") && shown("noteProbe"); }));

	// Choosing it loads the plugin instrument through channel.set and shows its plugin name.
	const int position = app.call("history.get").at("position").get<int>();
	click(app, item("test:synth"));
	REQUIRE(app.waitUntil(
		[&] { return elements(app, row(rack) + " .instrument-type")[0].at("text") == "GNUbase Test Synth"; }));
	CHECK(app.call("history.get").at("position").get<int>() == position + 1);

	// Hidden through the plugin manager, it leaves the open selector; the loaded entry keeps its plugin name.
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return elements(app, item("test:synth")).size() == 1; }));
	app.call("plugins.setHidden", {{"plugin", "test:synth"}, {"hidden", true}});
	REQUIRE(app.waitUntil([&] { return elements(app, item("test:synth")).empty(); }));
	CHECK(elements(app, row(rack) + " .instrument-type")[0].at("text") == "GNUbase Test Synth");
	app.call("plugins.setHidden", {{"plugin", "test:synth"}, {"hidden", false}});
	REQUIRE(app.waitUntil([&] { return elements(app, item("test:synth")).size() == 1; }));

	// Only the active collection's instruments show.
	app.call("plugins.collectionAdd", {{"kind", "instrument"}, {"name", "Few"}});
	app.call("plugins.collectionSetEntries",
		{{"kind", "instrument"}, {"name", "Few"},
			{"entries", Json::array({{{"type", "plugin"}, {"id", "builtin:noteProbe"}}})}});
	app.call("plugins.collectionActivate", {{"kind", "instrument"}, {"name", "Few"}});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, item("test:synth")).empty() && elements(app, item("noteProbe")).size() == 1; }));
	app.call("plugins.collectionActivate", {{"kind", "instrument"}, {"name", "Default"}});
	REQUIRE(app.waitUntil([&] { return elements(app, item("test:synth")).size() == 1; }));
	app.ui().key(std::nullopt, "Escape");
	app.shell().step(std::chrono::milliseconds(0));

	// Add Rack Instrument lists the third-party instrument, leaves the effect out, and creates the return with it.
	click(app, "#instrument-add-rack");
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-rack-instrument-dialog").size() == 1; }));
	const Json choices = test::selectOptions(app, "#rack-instrument");
	size_t selected = 0;
	while (selected < choices.size() && choices[selected].at("value") != "test:synth")
		++selected;
	REQUIRE(selected < choices.size());
	CHECK(std::none_of(
		choices.begin(), choices.end(), [](const Json& choice) { return choice.at("value") == "test:gain"; }));
	click(app, "#rack-instrument");
	for (size_t option = 0; option < selected; ++option)
		app.ui().key(std::nullopt, "Down");
	click(app, "#rack-instrument");
	REQUIRE(app.waitUntil([&] { return elements(app, "#rack-instrument")[0].at("value") == "test:synth"; }));
	click(app, "#rack-name");
	app.ui().text(std::nullopt, "Hosted");
	click(app, "#rack-create");
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-rack-instrument-dialog").empty(); }));
	const Json project = app.call("project.get");
	bool created = false;
	for (const Json& track : project.at("tracks"))
		if (track.at("type") == "rackInstrument" && track.at("name") == "Hosted")
			for (const Json& channel : project.at("channels"))
				if (channel.at("id") == track.at("channel"))
					created = channel.at("instrument") == "test:synth";
	CHECK(created);
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry[kind=rack]").size() == 2; }));
}

TEST_CASE("the instrument rack's selector offers the external instruments that are set up", "[ui]")
{
	test::UiApp app({900, 640});
	app.call("externalInstrument.add", {{"name", "Brass"}});
	app.call("externalInstrument.add", {{"name", "Pad"}});
	const Json rack = app.call("track.add", {{"type", "rackInstrument"}, {"instrument", "testSynth"}});
	open(app);
	const std::string menu = "#instrument-selector-menu";
	const auto item = [&](const std::string& id) { return menu + R"( menuitem[instrument=")" + id + R"("])"; };
	const auto shown = [&](const std::string& id)
	{
		const Json found = elements(app, item(id));
		if (found.empty())
			return false;
		const Json classes = found[0].value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "hidden") == classes.end();
	};
	REQUIRE(app.waitUntil([&] { return !elements(app, row(rack) + " .instrument-selector").empty(); }));
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return shown("externalInstrument:Brass") && shown("externalInstrument:Pad"); }));
	// They follow the collection's instruments, tagged External (reference manual p. 49).
	std::vector<std::string> order;
	for (const Json& choice : elements(app, menu + " menuitem.instrument-choice"))
		order.push_back(choice.at("attributes").value("instrument", ""));
	const auto brass = std::find(order.begin(), order.end(), "externalInstrument:Brass");
	REQUIRE(brass != order.end());
	CHECK(std::none_of(
		order.begin(), brass, [](const std::string& id) { return id.rfind("externalInstrument:", 0) == 0; }));
	CHECK_THAT(elements(app, item("externalInstrument:Brass"))[0].at("text").get<std::string>(),
		ContainsSubstring("External"));

	// The search finds one by its name, in any case.
	click(app, menu + " input.insert-search");
	app.ui().text(std::nullopt, "brass");
	REQUIRE(app.waitUntil([&] { return shown("externalInstrument:Brass") && !shown("externalInstrument:Pad"); }));
	for (int i = 0; i < 5; ++i)
		app.ui().key(std::nullopt, "Backspace");
	REQUIRE(app.waitUntil([&] { return shown("externalInstrument:Brass") && shown("externalInstrument:Pad"); }));

	// The Default collection sorts its instruments by category under headers, and the external ones stay after them,
	// where the search still finds them.
	const std::string options = menu + " menuitem[submenu=collections]";
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return !elements(app, options).empty(); }));
	app.ui().move(std::nullopt, {options, 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return elements(app, menu + " .instrument-sort-category")[0].at("visible") == true; }));
	click(app, menu + " .instrument-sort-category");
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil(
		[&] { return !elements(app, menu + " .instrument-group").empty() && shown("externalInstrument:Pad"); }));
	click(app, menu + " input.insert-search");
	app.ui().text(std::nullopt, "pad");
	REQUIRE(app.waitUntil([&] { return shown("externalInstrument:Pad") && !shown("externalInstrument:Brass"); }));
	for (int i = 0; i < 3; ++i)
		app.ui().key(std::nullopt, "Backspace");
	REQUIRE(app.waitUntil([&] { return shown("externalInstrument:Brass") && shown("externalInstrument:Pad"); }));

	// Choosing one makes the rack entry play it, named without the prefix of its id.
	click(app, item("externalInstrument:Brass"));
	REQUIRE(app.waitUntil([&] { return elements(app, row(rack) + " .instrument-type")[0].at("text") == "Brass"; }));
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return elements(app, item("externalInstrument:Brass")).size() == 1; }));
	CHECK(elements(app, item("externalInstrument:Brass"))[0].at("attributes").contains("checked"));

	// Its panel names it too, without the prefix (pp. 49, 984).
	app.ui().key(std::nullopt, "Escape"); // the selector's menu, so that the press reaches the row's Edit
	app.shell().step(std::chrono::milliseconds(0));
	const ui::WindowId panelWindow = edit(app, rack);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json title = elements(app, "#instrument-title", panelWindow);
			return !title.empty() && title[0].at("text").get<std::string>().find("Brass") != std::string::npos;
		}));
	const std::string title = elements(app, "#instrument-title", panelWindow)[0].at("text").get<std::string>();
	CHECK(title.find("externalInstrument:") == std::string::npos);
	app.ui().close(panelWindow, false);

	// An instrument that isn't set up any more leaves the open selector, and the entry that plays it keeps its name.
	click(app, row(rack) + " .instrument-selector");
	REQUIRE(app.waitUntil([&] { return elements(app, item("externalInstrument:Pad")).size() == 1; }));
	app.call("externalInstrument.remove", {{"name", "Pad"}});
	REQUIRE(app.waitUntil([&] { return elements(app, item("externalInstrument:Pad")).empty(); }));
	app.call("externalInstrument.remove", {{"name", "Brass"}});
	REQUIRE(app.waitUntil([&] { return elements(app, item("externalInstrument:Brass")).empty(); }));
	CHECK(elements(app, row(rack) + " .instrument-type")[0].at("text") == "Brass");
}

TEST_CASE("the instrument rack chooses the patches of an external instrument's MIDI device", "[ui]")
{
	test::UiApp app({900, 640});
	app.call("midiDevice.install", {{"name", "Sound Module"}, {"template", "gm"}});
	app.call("externalInstrument.add", {{"name", "Brass"}});
	const Json rack = app.call("track.add", {{"type", "rackInstrument"}, {"instrument", "externalInstrument:Brass"}});
	const auto program = [&app] { return app.call("project.get").at("channels").at(0).at("program"); };
	open(app);
	const std::string select = row(rack) + " .instrument-program";
	const auto disabled = [&] { return elements(app, select)[0].at("attributes").contains("disabled"); };
	REQUIRE(app.waitUntil([&] { return elements(app, select).size() == 1 && disabled(); }));
	app.call("externalInstrument.set", {{"name", "Brass"}, {"midiDevice", "Sound Module"}});
	REQUIRE(app.waitUntil([&] { return !disabled(); }));
	CHECK(test::selectedOption(app, select) == "Off");
	click(app, select);
	app.ui().key(std::nullopt, "Down");
	click(app, select);
	REQUIRE(app.waitUntil([&] { return program() == 0; }));
	app.call("channel.set", {{"channel", rack.at("channel").at("id")}, {"program", 56}});
	CHECK(app.waitUntil([&] { return test::selectedOption(app, select) == "Brass / Trumpet"; }));

	// Without the instrument there is nothing to choose, and the entry says why.
	app.call("externalInstrument.remove", {{"name", "Brass"}});
	REQUIRE(app.waitUntil([&] { return disabled(); }));
	CHECK(app.waitUntil(
		[&]
		{
			const Json type = elements(app, row(rack) + " .instrument-type")[0].at("attributes");
			return type.value("title", std::string()).find("no external instrument of this name") != std::string::npos;
		}));
}

TEST_CASE("Add Rack Instrument creates an external instrument's rack and opens its panel", "[ui]")
{
	test::UiApp app({900, 640});
	app.call("externalInstrument.add", {{"name", "Brass"}});
	open(app);
	click(app, "#instrument-add-rack");
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-rack-instrument-dialog").size() == 1; }));
	// Tagged External, as in the rack's own selector (reference manual p. 49).
	const Json choices = test::selectOptions(app, "#rack-instrument");
	const auto brass = std::find_if(choices.begin(), choices.end(),
		[](const Json& choice) { return choice.at("value") == "externalInstrument:Brass"; });
	REQUIRE(brass != choices.end());
	CHECK_THAT(brass->at("text").get<std::string>(), ContainsSubstring("External"));
	choose(app, "#rack-instrument", "externalInstrument:Brass");
	click(app, "#rack-name");
	app.ui().text(std::nullopt, "Hardware");
	click(app, "#rack-create");
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-rack-instrument-dialog").empty(); }));
	const Json project = app.call("project.get");
	Json channel;
	for (const Json& track : project.at("tracks"))
		if (track.at("type") == "rackInstrument" && track.at("name") == "Hardware")
			channel = track.at("channel");
	REQUIRE(channel.is_number());
	for (const Json& each : project.at("channels"))
		if (each.at("id") == channel)
			CHECK(each.at("instrument") == "externalInstrument:Brass");

	// It opens the new rack's panel, whose title names the instrument without the prefix of its id.
	ui::WindowId panelWindow{};
	REQUIRE(app.waitUntil(
		[&]
		{
			const auto found = panel(app, channel);
			if (!found.has_value())
				return false;
			panelWindow = *found;
			return true;
		}));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json title = elements(app, "#instrument-title", panelWindow);
			return !title.empty() && title[0].at("text").get<std::string>().find("Brass") != std::string::npos;
		}));
	const std::string title = elements(app, "#instrument-title", panelWindow)[0].at("text").get<std::string>();
	CHECK_THAT(title, ContainsSubstring("Hardware"));
	CHECK(title.find("externalInstrument:") == std::string::npos);
}

TEST_CASE("the save preset dialog's attribute inspector saves the preset's attributes", "[ui]")
{
	test::UiApp app({1024, 684});
	const Json synth = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	open(app);
	REQUIRE(app.waitUntil([&] { return !elements(app, row(synth) + " .instrument-presets").empty(); }));
	click(app, row(synth) + " .instrument-presets");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-presets-dialog").size() == 1; }));
	// Hidden until Show Attribute Inspector (reference manual p. 989).
	CHECK(elements(app, "#instrument-preset-attributes")[0].at("visible") == false);
	click(app, "#instrument-preset-show-attributes");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-preset-attributes")[0].at("visible") == true; }));
	click(app, R"(#instrument-preset-attributes input[attribute="category"])");
	app.ui().text(std::nullopt, "Synth Lead");
	click(app, R"(#instrument-preset-attributes input[attribute="author"])");
	app.ui().text(std::nullopt, "Me & <you>");
	click(app, "#instrument-preset-name");
	app.ui().text(std::nullopt, "Tagged");
	click(app, "#instrument-preset-save");
	REQUIRE(app.waitUntil([&] { return app.call("instrument.presets").at("presets").size() == 1; }));
	CHECK(app.call("instrument.presets").at("presets")[0].at("attributes") ==
		Json{{"category", "Synth Lead"}, {"author", "Me & <you>"}});
	click(app, "#instrument-preset-show-attributes");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-preset-attributes")[0].at("visible") == false; }));
}

namespace
{
	void soundPresetUi(int view, int height)
	{
		test::UiApp app({1024, height});
		const Json synth =
			app.call("track.add", {{"type", view == 2 ? "instrument" : "rackInstrument"}, {"instrument", "testSynth"}});
		const Json channel = synth.at("channel").at("id");
		const Json target = {{"type", "instrument"}, {"parameter", 0}};
		app.call("parameter.set", {{"channel", channel}, {"target", target}, {"value", 0.3}});
		open(app);
		std::optional<ui::WindowId> window;
		std::string browser = row(synth) + " .instrument-presets";
		if (view == 1)
		{
			app.keys().run("window.instruments", Json::object(), app.main(), nullptr);
			REQUIRE(app.waitUntil([&] { return app.appUi().docking().windowOf("instruments") != nullptr; }));
			const ui::Window* rack = app.appUi().docking().windowOf("instruments");
			REQUIRE(rack != nullptr);
			window = rack->id();
		}
		else if (view == 2)
		{
			window = edit(app, synth);
			browser = "#instrument-preset-browser";
		}
		REQUIRE(app.waitUntil([&] { return elements(app, browser, window).size() == 1; }));
		click(app, browser, window);
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-presets-dialog", window).size() == 1; }));
		const Json position = app.call("history.get").at("position");
		click(app, "#instrument-preset-name", window);
		app.ui().text(window, "Saved & tone");
		click(app, "#instrument-preset-save", window);
		REQUIRE(app.waitUntil([&] { return app.call("instrument.presets").at("presets").size() == 1; }));
		CHECK(app.call("history.get").at("position") == position);
		click(app, "#instrument-presets-dialog button[result=cancel]", window);
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-presets-dialog", window).empty(); }));
		app.call("parameter.set", {{"channel", channel}, {"target", target}, {"value", 0.7}});
		if (view == 2)
		{
			click(app, "#instrument-functions", window);
			click(app, "#instrument-preset-menu-load", window);
		}
		else
		{
			click(app, browser, window);
		}
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-presets-dialog", window).size() == 1; }));
		const Json choices = test::selectOptions(app, "#instrument-preset-list", window);
		REQUIRE(choices.size() == 1);
		CHECK(choices.at(0).at("text") == "Saved & tone");
		ui::EngineBinding& binding = app.appUi().binding();
		REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
		size_t reads = 0;
		const ui::Subscription counted = binding.onResult("project.get", [&](const engine::Result&) { ++reads; });
		app.call("channel.set", {{"channel", channel}, {"volume", -12}});
		const int before = app.call("history.get").at("position").get<int>();
		click(app, "#instrument-preset-load", window);
		REQUIRE(app.waitUntil(
			[&]
			{
				return app.call("parameter.get", {{"channel", channel}, {"target", target}})
						   .at("parameter")
						   .at("value") == 0.3;
			}));
		CHECK(app.call("history.get").at("position").get<int>() == before + 1);
		REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
		CHECK(reads == 0);
		app.call("history.undo");
		CHECK(app.call("parameter.get", {{"channel", channel}, {"target", target}}).at("parameter").at("value") == 0.7);
	}
}

TEST_CASE("the docked rack saves and loads user instrument sound presets", "[ui]")
{
	soundPresetUi(0, GENERATE(600, 684));
}

TEST_CASE("the floating rack saves and loads user instrument sound presets", "[ui]")
{
	soundPresetUi(1, GENERATE(600, 684));
}

TEST_CASE("the instrument panel saves and loads user instrument sound presets", "[ui]")
{
	soundPresetUi(2, GENERATE(600, 684));
}

TEST_CASE("the instrument panel's User Interface Scaling counts for every panel of the instrument", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	const Json first = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json second = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	open(app);
	const ui::WindowId window = edit(app, first);
	const auto ratio = [&app](ui::WindowId id) { return app.shell().find(id)->dpRatio(); };
	const float normal = ratio(window);
	const ui::Rect bounds = app.shell().bounds(window);
	click(app, "#instrument-functions", window);
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-settings-menu.open", window).size() == 1; }));
	const std::string item = ".instrument-scale[scale=\"1.5\"]";
	app.ui().move(window, {"#instrument-scaling", 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return elements(app, item, window).at(0).at("visible") == true; }));
	click(app, item, window);
	REQUIRE(app.waitUntil([&] { return ratio(window) == normal * 1.5F; }));
	CHECK(app.shell().bounds(window).width == bounds.width * 3 / 2);
	CHECK(app.call("settings.get", {{"key", "plugins.editorScale"}}).at("value") == Json{{"builtin:testSynth", 1.5}});
	CHECK(elements(app, item + ".checked", window).size() == 1);
	CHECK(ratio(app.main().id()) == normal); // only the panel

	const ui::WindowId other = edit(app, second);
	REQUIRE(app.waitUntil([&] { return ratio(other) == normal * 1.5F; }));
	app.call("plugin.setEditorScale", {{"plugin", "builtin:testSynth"}, {"scale", 1}});
	REQUIRE(app.waitUntil([&] { return ratio(other) == normal && ratio(window) == normal; }));
}

TEST_CASE("the instrument panel loads the previous and next factory program", "[ui]")
{
	test::UiApp app({1024, GENERATE(600, 684)});
	const Json synth = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	std::vector<std::string> programs;
	const Json processors = app.call("processor.list");
	for (const Json& processor : processors.at("processors"))
		if (processor.at("id") == "testSynth")
			for (const Json& program : processor.at("programs"))
				programs.push_back(program.at("name").get<std::string>());
	REQUIRE(programs.size() >= 2);
	open(app);
	const ui::WindowId window = edit(app, synth);
	REQUIRE(app.waitUntil([&] { return test::selectOptions(app, "#instrument-program", window).size() == 3; }));
	const auto shows = [&](const std::string& program)
	{ return app.waitUntil([&] { return elements(app, "#instrument-program", window)[0].at("value") == program; }); };
	const int position = app.call("history.get").at("position").get<int>();
	click(app, "#instrument-program-next", window);
	REQUIRE(shows(programs.front()));
	click(app, "#instrument-program-next", window);
	REQUIRE(shows(programs.at(1)));
	click(app, "#instrument-program-previous", window);
	REQUIRE(shows(programs.front()));
	click(app, "#instrument-program-previous", window);
	REQUIRE(shows(programs.back())); // wraps around
	CHECK(app.call("history.get").at("position").get<int>() == position + 4);
	app.call("history.undo");
	REQUIRE(shows(programs.front()));
	app.call("parameter.set",
		{{"channel", synth.at("channel").at("id")}, {"target", {{"type", "instrument"}, {"parameter", 0}}},
			{"value", 0.123}});
	REQUIRE(shows(""));
	click(app, "#instrument-program-previous", window);
	REQUIRE(shows(programs.back())); // from No Program, previous is the last one
	// Another instrument refills the list instead of adding to it.
	const auto titled = [&](const std::string& instrument)
	{
		return app.waitUntil(
			[&]
			{
				const std::string title = elements(app, "#instrument-title", window)[0].value("text", std::string());
				return title.size() >= instrument.size() &&
					title.compare(title.size() - instrument.size(), instrument.size(), instrument) == 0;
			});
	};
	app.call("channel.set", {{"channel", synth.at("channel").at("id")}, {"instrument", "sampler"}});
	REQUIRE(titled("Sampler"));
	app.call("channel.set", {{"channel", synth.at("channel").at("id")}, {"instrument", "testSynth"}});
	REQUIRE(titled("Test synth"));
	CHECK(test::selectOptions(app, "#instrument-program", window).size() == 3);
}

namespace
{
	std::vector<Json> userPresets(test::UiApp& app)
	{
		const Json presets = app.call("instrument.presets").at("presets");
		return {presets.begin(), presets.end()};
	}

	void presetLibraryUi(bool panel)
	{
		test::UiApp app({1024, GENERATE(600, 684)});
		const Json synth = app.call("track.add", {{"type", "rackInstrument"}, {"instrument", "testSynth"}});
		const Json channel = synth.at("channel").at("id");
		app.call("instrument.savePreset", {{"channel", channel}, {"name", "Alpha"}});
		app.call("instrument.savePreset", {{"channel", channel}, {"name", "Beta"}});
		open(app);
		std::optional<ui::WindowId> window;
		if (panel)
		{
			window = edit(app, synth);
			click(app, "#instrument-functions", window);
			click(app, "#instrument-preset-menu-default", window);
		}
		else
		{
			REQUIRE(app.waitUntil([&] { return elements(app, row(synth) + " .instrument-presets").size() == 1; }));
			click(app, row(synth) + " .instrument-presets");
		}
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-presets-dialog", window).size() == 1; }));
		const Json history = app.call("history.get");
		REQUIRE(app.waitUntil([&] { return test::selectOptions(app, "#instrument-preset-list", window).size() == 2; }));
		click(app, "#instrument-preset-list", window);
		app.ui().key(window, "Down");
		click(app, "#instrument-preset-list", window);
		REQUIRE(
			app.waitUntil([&] { return elements(app, "#instrument-preset-list", window)[0].at("value") == "Beta"; }));
		click(app, "#instrument-preset-name", window);
		app.ui().text(window, "Alpha");
		click(app, "#instrument-preset-rename", window); // refused: the selection stays on Beta
		REQUIRE(app.waitUntil([&]
			{ return !elements(app, "#instrument-preset-message", window)[0].value("text", std::string()).empty(); }));
		CHECK(elements(app, "#instrument-preset-list", window)[0].at("value") == "Beta");
		click(app, "#instrument-preset-name", window);
		app.ui().key(window, "Mod+A");
		app.ui().text(window, "Bright & wide");
		click(app, "#instrument-preset-rename", window);
		REQUIRE(app.waitUntil([&] { return userPresets(app).back().at("name") == "Bright & wide"; }));
		REQUIRE(app.waitUntil(
			[&] { return elements(app, "#instrument-preset-list", window)[0].at("value") == "Bright & wide"; }));
		click(app, "#instrument-preset-default", window);
		REQUIRE(app.waitUntil([&] { return userPresets(app).back().at("default") == true; }));
		REQUIRE(app.waitUntil([&]
			{ return elements(app, "#instrument-preset-default", window)[0].at("attributes").contains("checked"); }));
		CHECK(userPresets(app).front().at("default") == false);
		click(app, "#instrument-preset-default", window);
		REQUIRE(app.waitUntil([&] { return userPresets(app).back().at("default") == false; }));
		click(app, "#instrument-preset-default", window);
		REQUIRE(app.waitUntil([&] { return userPresets(app).back().at("default") == true; }));
		click(app, "#instrument-preset-remove", window);
		REQUIRE(app.waitUntil([&] { return userPresets(app).size() == 1; }));
		CHECK(userPresets(app).front().at("name") == "Alpha");
		REQUIRE(app.waitUntil([&] { return test::selectOptions(app, "#instrument-preset-list", window).size() == 1; }));
		click(app, "#instrument-preset-remove", window);
		REQUIRE(app.waitUntil([&] { return userPresets(app).empty(); }));
		REQUIRE(app.waitUntil([&]
			{ return elements(app, "#instrument-preset-remove", window)[0].at("attributes").contains("disabled"); }));
		CHECK(app.call("history.get") == history);
	}
}

TEST_CASE("the rack's preset browser keeps Revert to Last Setting off for a built-in instrument", "[ui]")
{
	test::UiApp app({1024, 684});
	const Json synth = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json channel = synth.at("channel").at("id");
	const Json target = {{"type", "instrument"}, {"parameter", 0}};
	const auto parameter = [&]
	{ return app.call("parameter.get", {{"channel", channel}, {"target", target}}).at("parameter").at("value"); };
	app.call("parameter.set", {{"channel", channel}, {"target", target}, {"value", 0.3}});
	app.call("instrument.savePreset", {{"channel", channel}, {"name", "Alpha"}});
	app.call("parameter.set", {{"channel", channel}, {"target", target}, {"value", 0.7}});
	app.call("instrument.savePreset", {{"channel", channel}, {"name", "Beta"}});
	open(app);
	REQUIRE(app.waitUntil([&] { return elements(app, row(synth) + " .instrument-presets").size() == 1; }));
	click(app, row(synth) + " .instrument-presets");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-presets-dialog").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return test::selectOptions(app, "#instrument-preset-list").size() == 2; }));
	// No preset is current, so Revert would have nothing to return to.
	CHECK(elements(app, "#instrument-preset-revert")[0].at("attributes").contains("disabled"));
	click(app, "#instrument-preset-load");
	REQUIRE(app.waitUntil([&] { return parameter() == 0.3; }));
	CHECK(elements(app, "#instrument-preset-revert")[0].at("attributes").contains("disabled"));
	click(app, "#instrument-preset-list");
	app.ui().key(std::nullopt, "Down");
	click(app, "#instrument-preset-list");
	click(app, "#instrument-preset-load");
	REQUIRE(app.waitUntil([&] { return parameter() == 0.7; }));
	CHECK(elements(app, "#instrument-preset-revert")[0].at("attributes").contains("disabled"));
}

TEST_CASE("the rack's preset browser renames removes and sets default instrument presets", "[ui]")
{
	presetLibraryUi(false);
}

TEST_CASE("the instrument panel's Default Preset opens the preset library", "[ui]")
{
	presetLibraryUi(true);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
namespace
{
	// Makes an instrument of the test format known and runs it in this process: the tests of the rack don't depend on
	// how fast a plugin host process starts.
	void useTestInstrument(test::UiApp& app, const std::string& name)
	{
		app.engine().setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/, plugin::Host& host)
			{ return testformat::createTestPlugin(plugin, host); });
		plugin::Descriptor descriptor;
		descriptor.id = "test:" + name;
		descriptor.format = "test";
		descriptor.formatId = "org.gnubase.test." + name;
		descriptor.name = "GNUbase Test " + name;
		descriptor.vendor = "GNUbase";
		descriptor.version = "1";
		descriptor.features = {"instrument"};
		app.engine().pluginManager().noteLoaded({descriptor.id, "", "GNUbase"}, descriptor);
	}
}

TEST_CASE("the rack's Input Options activate a hosted instrument's outputs", "[ui]")
{
	// Reference manual p. 987: Activate Outputs, in the Input/Output Options menu of an instrument with several.
	test::UiApp app({1024, 684});
	useTestInstrument(app, "multioutput");
	const Json kit = app.call("track.add", {{"type", "instrument"}, {"name", "Kit"}});
	const Json channel = kit.at("channel").at("id");
	app.call("channel.set", {{"channel", channel}, {"instrument", "test:multioutput"}});
	const auto outputs = [&] { return app.call("instrument.outputs", {{"channel", channel}}).at("outputs"); };
	REQUIRE(app.waitUntil([&] { return outputs().size() == 3; }, std::chrono::seconds(30)));
	open(app);
	const std::string inputs = row(kit) + " .instrument-inputs";
	REQUIRE(app.waitUntil([&] { return elements(app, inputs).size() == 1; }));
	const std::string items = "#instrument-input-menu .instrument-output";
	const std::string bass = items + "[output=1]";
	const auto checked = [&] { return elements(app, bass)[0].at("attributes").contains("checked"); };
	click(app, inputs);
	REQUIRE(app.waitUntil([&] { return elements(app, items).size() == 2; }));
	CHECK(elements(app, bass)[0].at("text") == "Bass");
	CHECK_FALSE(checked());
	click(app, bass);
	REQUIRE(app.waitUntil([&] { return outputs().at(1).at("return") != 0; }));

	// The return is a track and channel, but no instrument of the rack, and the menu shows the output as active.
	const Json project = app.call("project.get");
	const Json& tracks = project.at("tracks");
	REQUIRE(tracks.size() == 2);
	CHECK(tracks[1].at("name") == "Kit Bass");
	// The lists of outputs don't offer the return its instrument's side-chain input, as the engine refuses that loop.
	const uint64_t kitChannel = channel.get<uint64_t>();
	const uint64_t bassChannel = tracks[1].at("channel").get<uint64_t>();
	CHECK(gnubase::ui::routesTo(project, kitChannel, bassChannel));
	CHECK_FALSE(gnubase::ui::routesTo(project, bassChannel, kitChannel));
	click(app, inputs);
	REQUIRE(app.waitUntil([&] { return elements(app, items).size() == 2 && checked(); }));
	CHECK(elements(app, ".instrument-entry").size() == 1);
	click(app, bass);
	REQUIRE(app.waitUntil([&] { return outputs().at(1).at("return") == 0; }));
	CHECK(app.call("project.get").at("tracks").size() == 1);

	// Two clicks before the engine answers the first list each output once, and a menu closed by then stays closed.
	const auto answered = [&app]
	{
		app.call("engine.version"); // after the menu's request
		for (int i = 0; i < 3; ++i)
			app.shell().step(std::chrono::milliseconds(0));
	};
	click(app, inputs);
	click(app, inputs);
	answered();
	CHECK(elements(app, items).size() == 2);
	app.ui().key(std::nullopt, "Escape");
	REQUIRE(elements(app, "#instrument-input-menu.open").empty());
	click(app, inputs);
	app.ui().key(std::nullopt, "Escape");
	answered();
	CHECK(elements(app, "#instrument-input-menu.open").empty());
}

TEST_CASE("the inspector's MIDI Sends leave out the returns of an instrument's further outputs", "[ui]")
{
	test::UiApp app({1024, 684});
	useTestInstrument(app, "multioutput");
	const Json kit =
		app.call("track.add", {{"type", "instrument"}, {"name", "Kit"}, {"instrument", "test:multioutput"}});
	const Json channel = kit.at("channel").at("id");
	REQUIRE(
		app.waitUntil([&] { return app.call("instrument.outputs", {{"channel", channel}}).at("outputs").size() == 3; },
			std::chrono::seconds(30)));
	app.call("instrument.setOutputActive", {{"channel", channel}, {"output", 1}, {"active", true}});
	const Json rack = app.call("track.add", {{"type", "rackInstrument"}, {"name", "Rack"}});
	const uint64_t keys =
		app.call("track.add", {{"type", "midi"}, {"name", "Keys"}}).at("track").at("id").get<uint64_t>();
	open(app);
	app.appUi().docking().open("inspector");
	REQUIRE(app.waitUntil(
		[&]
		{
			app.appUi().trackList()->select({keys});
			return app.appUi().trackList()->selection() == std::vector<uint64_t>{keys};
		}));
	const std::string output = ".inspector select[control=midiSends-0-output]";
	const auto offered = [&](const std::string& value)
	{
		const Json options = test::selectOptions(app, output);
		return std::any_of(
			options.begin(), options.end(), [&](const Json& option) { return option.at("value") == value; });
	};
	REQUIRE(app.waitUntil([&] { return offered(channel.dump()) && offered(rack.at("channel").at("id").dump()); }));
	const Json plays = app.call("instrument.outputs", {{"channel", channel}}).at("outputs").at(1).at("return");
	REQUIRE(plays != 0);
	CHECK_FALSE(offered(plays.dump()));
}

TEST_CASE("the rack's preset browser lists loads saves and removes a hosted instrument's presets", "[ui]")
{
	test::UiApp app({1024, 684});
	app.setDpRatio(1.0F);
	useTestInstrument(app, "synth");
	const Json added = app.call("track.add", {{"type", "instrument"}});
	const Json channel = added.at("channel").at("id");
	app.call("channel.set", {{"channel", channel}, {"instrument", "test:synth"}});
	app.call("audio.updatePlugins");
	app.engine().pluginHosts().run([] {}).get();
	app.call("audio.updatePlugins");
	const Json target = {{"type", "instrument"}, {"parameter", 1}};
	const auto value = [&app, &channel, &target]() -> std::optional<double>
	{
		const engine::Result result =
			engine::Client(app.engine()).call("parameter.get", {{"channel", channel}, {"target", target}});
		if (!result.ok())
			return std::nullopt;
		return result.value.at("parameter").at("value").get<double>();
	};
	REQUIRE(app.waitUntil(
		[&]
		{
			const auto v = value();
			return v && *v == -12.0;
		},
		std::chrono::seconds(30)));
	open(app);
	REQUIRE(app.waitUntil([&] { return elements(app, row(added) + " .instrument-presets").size() == 1; }));
	click(app, row(added) + " .instrument-presets");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-presets-dialog").size() == 1; }));
	// Discovery runs in the background and the open browser fills in the plugin's factory presets when it finishes.
	REQUIRE(app.waitUntil(
		[&] { return test::selectOptions(app, "#instrument-preset-list").size() == 2; }, std::chrono::seconds(30)));
	const auto options = [&] { return test::selectOptions(app, "#instrument-preset-list"); };
	const auto disabled = [&](const std::string& id)
	{ return elements(app, id)[0].at("attributes").contains("disabled"); };
	const auto choosePreset = [&](const std::string& name)
	{
		const Json listed = options();
		size_t wanted = listed.size();
		size_t current = 0;
		for (size_t i = 0; i < listed.size(); ++i)
		{
			if (listed[i].at("text") == name)
				wanted = i;
			if (listed[i].at("selected").get<bool>())
				current = i;
		}
		REQUIRE(wanted < listed.size());
		click(app, "#instrument-preset-list");
		while (current < wanted)
		{
			app.ui().key(std::nullopt, "Down");
			++current;
		}
		while (current > wanted)
		{
			app.ui().key(std::nullopt, "Up");
			--current;
		}
		click(app, "#instrument-preset-list");
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json after = options();
				return after.size() > wanted && after[wanted].at("selected").get<bool>();
			}));
	};
	CHECK(options()[0].at("text") == "Bright");
	CHECK(options()[1].at("text") == "Soft");
	CHECK(disabled("#instrument-preset-rename"));
	CHECK(disabled("#instrument-preset-default"));
	CHECK(disabled("#instrument-preset-remove"));

	// Loading a factory preset loads it into the live plugin and updates the reported values; the browser stays open.
	click(app, "#instrument-preset-load");
	REQUIRE(app.waitUntil(
		[&]
		{
			const auto v = value();
			return v && *v == -6.0;
		},
		std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-presets-dialog").size() == 1; }));
	// The load job applies the value before job.finished reaches the browser, so wait until it can act again.
	REQUIRE(app.waitUntil([&] { return !disabled("#instrument-preset-load"); }));

	// Saving the live state as a user preset sends the attributes and lists the preset.
	REQUIRE(app.waitUntil([&] { return options().size() == 2; }));
	click(app, "#instrument-preset-name");
	app.ui().text(std::nullopt, "Mine");
	click(app, "#instrument-preset-show-attributes");
	click(app, R"(#instrument-preset-attributes input[attribute="category"])");
	app.ui().text(std::nullopt, "Lead");
	click(app, "#instrument-preset-save");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json listed = app.call("plugin.presets", {{"slot", channel}}).at("presets");
			return std::any_of(listed.begin(), listed.end(),
				[](const Json& preset) { return preset.at("source") == "user" && preset.at("name") == "Mine"; });
		},
		std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return options().size() == 3; }));
	// The preset is listed before the job that saves it has ended, and until then the browser loads nothing.
	REQUIRE(app.waitUntil([&] { return !disabled("#instrument-preset-load"); }));
	{
		const Json listed = app.call("plugin.presets", {{"slot", channel}}).at("presets");
		const auto mine = std::find_if(listed.begin(), listed.end(),
			[](const Json& preset) { return preset.at("source") == "user" && preset.at("name") == "Mine"; });
		REQUIRE(mine != listed.end());
		CHECK(mine->at("attributes") == Json{{"category", "Lead"}});
	}

	// Loading another factory preset changes the values; loading the user preset restores them.
	choosePreset("Soft");
	click(app, "#instrument-preset-load");
	REQUIRE(app.waitUntil(
		[&]
		{
			const auto v = value();
			return v && *v == -24.0;
		},
		std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return !disabled("#instrument-preset-load"); }));
	REQUIRE(app.waitUntil([&] { return options().size() == 3; }));
	choosePreset("Mine");
	CHECK(!disabled("#instrument-preset-remove"));
	CHECK(!disabled("#instrument-preset-rename"));
	CHECK(!disabled("#instrument-preset-default"));

	// Rename and Default work on user presets; the preset stays chosen and the default under its new name.
	const auto isDefault = [&]
	{ return elements(app, "#instrument-preset-default")[0].at("attributes").contains("checked"); };
	const auto defaultName = [&app]
	{
		const Json defaults = app.call("plugin.defaultPresets").at("defaults");
		return defaults.empty() ? std::string() : defaults[0].at("name").get<std::string>();
	};
	click(app, "#instrument-preset-default");
	REQUIRE(app.waitUntil([&] { return isDefault(); }));
	CHECK(defaultName() == "Mine");
	const auto rename = [&](const std::string& name)
	{
		click(app, "#instrument-preset-name");
		app.ui().key(std::nullopt, "Ctrl+A");
		app.ui().text(std::nullopt, name);
		click(app, "#instrument-preset-rename");
		REQUIRE(app.waitUntil([&] { return options()[2].at("text") == name; }));
		CHECK(options()[2].at("selected").get<bool>());
		CHECK(isDefault());
		CHECK(defaultName() == name);
	};
	rename("Yours");
	rename("Mine");
	click(app, "#instrument-preset-default");
	REQUIRE(app.waitUntil([&] { return !isDefault(); }));
	CHECK(defaultName().empty());
	click(app, "#instrument-preset-load");
	REQUIRE(app.waitUntil(
		[&]
		{
			const auto v = value();
			return v && *v == -6.0;
		},
		std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return !disabled("#instrument-preset-load"); }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-presets-dialog").size() == 1; }));

	// The open browser follows presets saved and removed by another client.
	REQUIRE(app.waitUntil([&] { return options().size() == 3; }));
	app.call("plugin.savePreset", {{"slot", channel}, {"name", "Remote"}});
	REQUIRE(app.waitUntil([&] { return options().size() == 4; }, std::chrono::seconds(30)));
	app.call("plugin.removePreset", {{"slot", channel}, {"name", "Remote"}});
	REQUIRE(app.waitUntil([&] { return options().size() == 3; }));
	choosePreset("Mine");
	click(app, "#instrument-preset-remove");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json listed = app.call("plugin.presets", {{"slot", channel}}).at("presets");
			return listed.size() == 2;
		},
		std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&] { return options().size() == 2; }));
	CHECK(disabled("#instrument-preset-remove"));
}

TEST_CASE("a hosted instrument's generic editor edits parameters and assigns track quick controls", "[ui]")
{
	const char* type = GENERATE("instrument", "rackInstrument");
	test::UiApp app({1024, 600});
	useTestInstrument(app, "synth");
	const Json synth = app.call("track.add", {{"type", type}, {"name", "Lead"}, {"instrument", "test:synth"}});
	const Json track = synth.at("track").at("id");
	const Json channel = synth.at("channel").at("id");
	const Json volume = {{"type", "instrument"}, {"parameter", 1}};
	const Json release = {{"type", "instrument"}, {"parameter", 2}};
	app.call("quickControl.clear", {{"track", track}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json parameters = app.call("parameter.list", {{"channel", channel}}).at("parameters");
			return std::any_of(
				parameters.begin(), parameters.end(), [&](const Json& item) { return item.at("target") == release; });
		}));
	open(app);
	const std::string editButton = row(synth) + " .instrument-edit";
	REQUIRE(app.waitUntil([&] { return elements(app, editButton).size() == 1; }));
	rightClick(app, editButton);
	const std::string generic = "#instrument-editor-menu.open #instrument-generic-editor";
	REQUIRE(app.waitUntil([&] { return elements(app, generic).size() == 1; }));
	click(app, generic);
	ui::WindowId window{};
	REQUIRE(app.waitUntil(
		[&]
		{
			const auto found = panel(app, channel);
			if (!found.has_value())
				return false;
			window = *found;
			return true;
		}));
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-parameter-1", window).size() == 1; }));
	CHECK(elements(app, "#instrument-title", window).at(0).at("text") == "Lead — GNUbase Test synth");
	const auto displayedVolume = [&](double value)
	{
		return app.waitUntil(
			[&] { return test::controlValue(app, window, "#instrument-parameter-1") == Catch::Approx(value); });
	};
	const auto lists = std::make_shared<std::atomic<size_t>>(0);
	app.engine().setCommandRanHook(
		[lists](const std::string& command)
		{
			if (command == "parameter.list")
				lists->fetch_add(1);
		});
	app.call("parameter.set", {{"channel", channel}, {"target", volume}, {"value", -24.0}});
	REQUIRE(displayedVolume(-24.0));
	app.ui().wheel(window, {"#instrument-parameter-1", 0, std::nullopt}, 0.0F, 1.0F);
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.call("parameter.get", {{"channel", channel}, {"target", volume}}).at("parameter").at("value") !=
				-24.0;
		}));
	CHECK(std::abs(test::controlValue(app, window, "#instrument-parameter-1") + 24.0) == Catch::Approx(0.6));
	app.call("parameter.set", {{"channel", channel}, {"target", volume}, {"value", -24.0}});
	REQUIRE(displayedVolume(-24.0));
	app.call("automation.pluginChanges",
		{{"slot", channel}, {"parameter", 1},
			{"changes",
				{{{"kind", "value"}, {"value", -30.0}, {"position", 0}, {"playing", false}, {"record", false}}}}});
	REQUIRE(displayedVolume(-30.0));
	bool levelChanged = false;
	const ui::Subscription changed = app.appUi().binding().on("channel.changed",
		[&](const engine::Event& event)
		{
			const Json& current = event.data.at("channel");
			levelChanged = levelChanged || (current.at("id") == channel && current.at("volume") == -12.0);
		});
	app.call("channel.set", {{"channel", channel}, {"volume", -12.0}, {"pan", 0.2}});
	REQUIRE(app.waitUntil([&] { return levelChanged; }));
	CHECK(test::controlValue(app, window, "#instrument-parameter-1") == Catch::Approx(-30.0));
	// An explicit set takes over even when its value is already in the saved parameter map.
	app.call("parameter.set", {{"channel", channel}, {"target", volume}, {"value", -24.0}});
	REQUIRE(displayedVolume(-24.0));
	app.engine().setCommandRanHook({});
	CHECK(lists->load() == 0);

	const auto assigned = [&](int slot)
	{ return app.call("quickControl.list", {{"track", track}}).at("quickControls").at(slot).at("target"); };
	const std::string menu = "#instrument-parameter-menu.open ";
	rightClick(app, "#instrument-parameter-1", window);
	REQUIRE(app.waitUntil([&] { return elements(app, menu + ".insert-menu-add-qc", window).size() == 1; }));
	CHECK(elements(app, menu + ".insert-menu-add-qc .qc-label", window).at(0).at("text") ==
		"Add \"Volume\" to Quick Controls");
	click(app, menu + ".insert-menu-add-qc", window);
	REQUIRE(app.waitUntil([&] { return assigned(0) == volume; }));

	rightClick(app, "#instrument-parameter-2", window);
	REQUIRE(app.waitUntil([&] { return elements(app, menu + ".insert-menu-qc-slot", window).size() == 1; }));
	app.ui().move(window, {menu + ".insert-menu-qc-slot", 0, std::nullopt});
	const std::string sixth = menu + "menuitem[qc-insert-slot=\"5\"]";
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, sixth, window);
			return found.size() == 1 && found.at(0).at("visible") == true;
		}));
	click(app, sixth, window);
	REQUIRE(app.waitUntil([&] { return assigned(5) == release; }));

	const auto changeBanks = [&](const std::string& kind, const std::string& selector, std::optional<ui::WindowId> at)
	{
		Json completed;
		const ui::Subscription finished = app.appUi().binding().on("job.finished",
			[&](const engine::Event& event)
			{
				const Json& job = event.data.at("job");
				if (job.at("kind") == kind)
					completed = job;
			});
		const Json clicked = app.ui().click(at, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		INFO(clicked.dump());
		REQUIRE(app.waitUntil([&] { return !completed.is_null(); }));
		INFO(completed.dump());
		REQUIRE(completed.at("state") == "done");
		return completed.at("result").at("channel").at("settingsB").get<bool>();
	};
	rightClick(app, "#instrument-title", window);
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-settings-menu.open", window).size() == 1; }));
	CHECK_FALSE(changeBanks("plugin.applyCompare", "#instrument-copy-ab", window));
	const std::string rackCompare = row(synth) + " .instrument-ab";
	REQUIRE(changeBanks("plugin.compare", rackCompare, std::nullopt));
	REQUIRE(app.waitUntil([&] { return elements(app, rackCompare).at(0).at("text") == "B"; }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-ab", window).at(0).at("text") == "B"; }));
	app.call("parameter.set", {{"channel", channel}, {"target", volume}, {"value", -32.0}});
	REQUIRE(displayedVolume(-32.0));
	// An engine query can deliver a metadata event before it returns. Force the nested refresh before switching back.
	const std::optional<std::string> refreshError =
		app.lua().run("local panel = assert(InstrumentPanels['" + std::to_string(window) + "'])\n" + R"(
			local metadata = {name = "instrument.parametersChanged", data = {channel = panel.channel.id, metadata = true}}
			local list = gnubase.processor.list
			gnubase.processor.list = function()
				gnubase.processor.list = list
				panel.follow(metadata)
				return list()
			end
			panel.follow(metadata)
			assert(panel.hosted, "a nested refresh lost the hosted instrument connection")
		)",
			"overlapping hosted instrument parameter refreshes");
	INFO(refreshError.value_or(""));
	REQUIRE(!refreshError.has_value());
	REQUIRE_FALSE(changeBanks("plugin.compare", "#instrument-ab", window));
	REQUIRE(app.waitUntil([&] { return elements(app, rackCompare).at(0).at("text") == "A"; }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-ab", window).at(0).at("text") == "A"; }));
	REQUIRE(displayedVolume(-24.0));
}

TEST_CASE("the instrument rack and inspector edit buttons open a hosted instrument's own editor", "[ui]")
{
	test::UiApp app({1080, 684});
	useTestInstrument(app, "synth");
	const Json added = app.call("track.add", {{"type", "instrument"}, {"instrument", "test:synth"}});
	const uint64_t track = added.at("track").at("id").get<uint64_t>();
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	app.call("audio.updatePlugins");
	app.engine().pluginHosts().run([] {}).get();
	app.call("audio.updatePlugins");
	open(app);
	app.appUi().docking().open("inspector");
	REQUIRE(app.waitUntil(
		[&]
		{
			app.appUi().trackList()->select({track});
			return app.appUi().trackList()->selection() == std::vector<uint64_t>{track};
		}));
	REQUIRE(app.waitUntil([&] { return elements(app, row(added) + " .instrument-edit").size() == 1; }));
	engine::Client client(app.engine());
	const auto heard = [&](const std::string& name)
	{
		return app.waitUntil(
			[&]
			{
				while (const std::optional<engine::Message> message = client.wait(std::chrono::milliseconds(0)))
					if (const auto* event = std::get_if<engine::Event>(&*message);
						event != nullptr && event->name == name && event->data.value("slot", uint64_t{0}) == channel)
						return true;
				return false;
			},
			std::chrono::seconds(30));
	};

	// The rack's Edit opens the hosted instrument's editor, not the generic control panel.
	click(app, row(added) + " .instrument-edit");
	REQUIRE(heard("plugin.editorOpened"));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(panel(app, added.at("channel").at("id")).has_value());

	// Close it; the inspector's Edit opens it again.
	app.call("plugin.closeEditor", {{"slot", channel}});
	REQUIRE(heard("plugin.editorClosed"));
	const auto editable = [&]
	{
		const Json button = elements(app, ".inspector .inspector-edit-instrument");
		return button.size() == 1 && !button[0].at("attributes").contains("disabled");
	};
	REQUIRE(app.waitUntil(editable));
	click(app, ".inspector .inspector-edit-instrument");
	REQUIRE(heard("plugin.editorOpened"));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(panel(app, added.at("channel").at("id")).has_value());

	// Hide it with Window > Hide Plug-in Windows; the inspector's Edit shows it again while it stays open.
	const std::string hide = "#window-menu menuitem[command=window.hidePluginWindows]";
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, hide).size() == 1 && !elements(app, hide).at(0).at("attributes").contains("disabled");
		}));
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(heard("plugin.editorHidden"));
	REQUIRE(app.waitUntil(editable));
	click(app, ".inspector .inspector-edit-instrument");
	REQUIRE(heard("plugin.editorShown"));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(panel(app, added.at("channel").at("id")).has_value());
}
TEST_CASE("the instrument panel sets a hosted instrument's side-chain and opens the routing panel", "[ui]")
{
	// Reference manual pp. 987-988, 996-997.
	test::UiApp app({1024, 684});
	useTestInstrument(app, "sidechaininstrument");
	const Json lead =
		app.call("track.add", {{"type", "instrument"}, {"name", "Lead"}, {"instrument", "test:sidechaininstrument"}});
	const Json kick = app.call("track.add", {{"type", "audio"}, {"name", "Kick"}});
	const uint64_t channel = lead.at("channel").at("id").get<uint64_t>();
	const uint64_t kickChannel = kick.at("channel").at("id").get<uint64_t>();
	const auto routing = [&] { return app.call("plugin.sideChainRouting", {{"slot", channel}}); };
	const auto channelJson = [&]
	{
		const Json project = app.call("project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == channel)
				return each;
		return Json::object();
	};
	REQUIRE(app.waitUntil([&] { return routing().at("inputs").size() == 1; }, std::chrono::seconds(30)));
	open(app);
	rightClick(app, row(lead) + " .instrument-edit");
	REQUIRE(app.waitUntil(
		[&] { return elements(app, "#instrument-editor-menu.open #instrument-generic-editor").size() == 1; }));
	click(app, "#instrument-editor-menu.open #instrument-generic-editor");
	ui::WindowId window{};
	REQUIRE(app.waitUntil(
		[&]
		{
			const auto found = panel(app, Json(channel));
			if (!found.has_value())
				return false;
			window = *found;
			return true;
		}));
	const auto visible = [&](const std::string& selector)
	{
		const Json found = elements(app, selector, window);
		if (found.size() != 1)
			return false;
		const Json classes = found[0].value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "hidden") == classes.end();
	};
	const std::string toggle = "#instrument-sidechain";
	const std::string setup = "#instrument-sidechain-routing";
	REQUIRE(app.waitUntil([&] { return visible(toggle); }));
	CHECK(visible(setup));
	CHECK(visible("#instrument-sidechain-menu"));
	CHECK(!elements(app, toggle, window)[0].at("attributes").contains("checked"));

	// The panel's switch activates side-chaining and the context menu's item deactivates it.
	click(app, toggle, window);
	REQUIRE(app.waitUntil([&] { return channelJson().at("instrumentSideChainEnabled") == true; }));
	REQUIRE(app.waitUntil([&] { return elements(app, toggle, window)[0].at("attributes").contains("checked"); }));
	click(app, "#instrument-functions", window);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#instrument-settings-menu.open", window).empty(); }));
	click(app, "#instrument-sidechain-menu", window);
	REQUIRE(app.waitUntil([&] { return channelJson().at("instrumentSideChainEnabled") == false; }));
	REQUIRE(app.waitUntil([&] { return !elements(app, toggle, window)[0].at("attributes").contains("checked"); }));

	// Set up Side-Chain Routing opens the panel for the instrument and adds a source.
	click(app, setup, window);
	const std::string dialog = "#sidechain-routing-dialog";
	REQUIRE(app.waitUntil([&] { return elements(app, dialog, window).size() == 1; }));
	const std::string add = dialog + " #sidechain-add";
	choose(app, add, std::to_string(kickChannel), window);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json sources = channelJson().value("instrumentSideChain", Json::array());
			return sources.size() == 1 && sources.at(0).at("channel") == kickChannel;
		}));
	const std::string sourceRow = dialog + " .sidechain-row[type=source]";
	REQUIRE(app.waitUntil([&] { return elements(app, sourceRow, window).size() == 1; }));
	CHECK(elements(app, sourceRow + " .sidechain-row-name", window)[0].at("text") == "Kick");
	// The panel's switch also switches the instrument's side-chain on again.
	click(app, dialog + " #sidechain-enabled", window);
	REQUIRE(app.waitUntil([&] { return channelJson().at("instrumentSideChainEnabled") == true; }));
	click(app, dialog + " button[result=cancel]", window);
	REQUIRE(app.waitUntil([&] { return elements(app, dialog, window).empty(); }));

	// With the source added and side-chaining on, the routing panel lists it again.
	click(app, setup, window);
	REQUIRE(app.waitUntil([&] { return elements(app, dialog + " .sidechain-row[type=source]", window).size() == 1; }));
	click(app, dialog + " button[result=cancel]", window);
	REQUIRE(app.waitUntil([&] { return elements(app, dialog, window).empty(); }));
}

#endif

TEST_CASE("rack input options and the panel's event received indicator light while an instrument receives MIDI", "[ui]")
{
	// Reference manual pp. 982, 987: both light at note-ons and controllers, for an instrument track's own input and
	// for the MIDI tracks routed to a standalone return.
	const char* type = GENERATE("instrument", "rackInstrument");
	INFO(type);
	test::UiApp app({1024, 600});
	app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json synth = app.call("track.add", {{"type", type}, {"instrument", "testSynth"}});
	const Json other = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json source = std::string(type) == "rackInstrument"
		? app.call("track.add", {{"type", "midi"}, {"output", synth.at("channel").at("id")}})
		: synth;
	app.call("channel.set", {{"channel", source.at("channel").at("id")}, {"monitor", true}});
	open(app);
	const ui::WindowId window = edit(app, synth);
	const std::string light = row(synth) + " .instrument-inputs .instrument-received";
	const std::string otherLight = row(other) + " .instrument-inputs .instrument-received";
	const auto lit = [&](const std::string& selector, std::optional<ui::WindowId> in = std::nullopt)
	{
		const Json found = elements(app, selector, in);
		if (found.size() != 1)
			return false;
		const Json& classes = found[0].at("classes");
		return std::find(classes.begin(), classes.end(), "lit") != classes.end();
	};
	REQUIRE(app.waitUntil([&] { return elements(app, light).size() == 1; }));
	CHECK_FALSE(lit(light));
	CHECK_FALSE(lit("#instrument-received", window));

	const auto play = [&](const std::vector<int>& bytes)
	{
		app.call("midi.inject",
			{{"channel", source.at("channel").at("id")}, {"messages", {{{"position", 0}, {"bytes", bytes}}}}});
		app.call("audio.render", {{"frames", 64}});
	};
	play({0x90, 60, 100});
	REQUIRE(app.waitUntil([&] { return lit(light) && lit("#instrument-received", window); }));
	CHECK_FALSE(lit(otherLight));                 // only the instrument that received it
	app.call("audio.render", {{"frames", 4800}}); // 100 ms of audio later
	REQUIRE(app.waitUntil([&] { return !lit(light) && !lit("#instrument-received", window); }));
	play({0xB0, 1, 64}); // a controller lights them too
	REQUIRE(app.waitUntil([&] { return lit(light) && lit("#instrument-received", window); }));
	app.call("audio.render", {{"frames", 4800}});
	REQUIRE(app.waitUntil([&] { return !lit(light) && !lit("#instrument-received", window); }));
}

TEST_CASE("the Window menu hides, shows and closes the instrument panels", "[ui]")
{
	// Reference manual pp. 983-984: Hide Plug-in Windows, Show Plug-in Windows and Close All Plug-in Windows.
	test::UiApp app({1024, 600});
	const Json first = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json second = app.call("track.add", {{"type", "rackInstrument"}, {"instrument", "testSynth"}});
	open(app);
	const std::string hide = "#window-menu menuitem[command=window.hidePluginWindows]";
	const std::string close = "#window-menu menuitem[command=window.closePluginWindows]";
	const auto has = [&](const std::string& selector, const char* attribute)
	{ return elements(app, selector).at(0).at("attributes").contains(attribute); };
	REQUIRE(app.waitUntil([&] { return has(hide, "disabled") && has(close, "disabled"); }));
	// A key command or a script still runs it while the item is disabled: it hides nothing then.
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);

	const ui::WindowId one = edit(app, first);
	const ui::WindowId two = edit(app, second);
	REQUIRE(app.waitUntil([&] { return !has(hide, "disabled") && !has(close, "disabled"); }));
	CHECK_FALSE(has(hide, "checked"));
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return has(hide, "checked"); }));
	CHECK(panel(app, first.at("channel").at("id")) == one); // hidden, not closed
	CHECK(panel(app, second.at("channel").at("id")) == two);
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr); // Show Plug-in Windows
	REQUIRE(app.waitUntil([&] { return !has(hide, "checked"); }));
	app.keys().run("window.hidePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return has(hide, "checked"); }));

	app.keys().run("window.closePluginWindows", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(
		[&]
		{
			return !panel(app, first.at("channel").at("id")).has_value() &&
				!panel(app, second.at("channel").at("id")).has_value();
		}));
	CHECK(app.shell().find(one) == nullptr);
	CHECK(app.shell().find(two) == nullptr);
	// With no panel left, nothing is hidden any more and both items are disabled.
	REQUIRE(app.waitUntil([&] { return has(hide, "disabled") && has(close, "disabled") && !has(hide, "checked"); }));
}

TEST_CASE("rack global quick controls show the instrument's own slots and edit them without project reads", "[ui]")
{
	test::UiApp app({1024, 640});
	const Json synth = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json rack = app.call("track.add", {{"type", "rackInstrument"}, {"instrument", "testSynth"}});
	const Json channel = synth.at("channel").at("id");
	const Json target = {{"type", "instrument"}, {"parameter", 0}};
	open(app);
	const std::string toggle = row(synth) + " .instrument-global-toggle";
	REQUIRE(app.waitUntil([&] { return elements(app, toggle).size() == 1; }));
	CHECK(elements(app, row(synth) + " .instrument-global-control").empty());
	click(app, toggle);
	const std::string value = row(synth) + " valuefield.instrument-global-value[slot=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, value).size() == 1; }));
	CHECK(elements(app, row(synth) + " .instrument-global-control").size() == 8);
	CHECK(elements(app, row(synth) + " .instrument-global-control[slot=0] > span")[0].at("text") == "1. Level");
	CHECK(elements(app, value)[0].at("attributes").at("value") == "0.25");

	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
	size_t reads = 0;
	const ui::Subscription counted = binding.onResult("project.get", [&](const engine::Result&) { ++reads; });
	const int position = app.call("history.get").at("position").get<int>();
	app.ui().wheel(std::nullopt, {value, 0, std::nullopt}, 0.0F, 1.0F);
	REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
	const double changed =
		app.call("parameter.get", {{"channel", channel}, {"target", target}}).at("parameter").at("value").get<double>();
	CHECK(changed != 0.25);
	CHECK(app.call("history.get").at("position").get<int>() == position + 1);
	CHECK(reads == 0);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, value)[0].at("attributes").at("value") == "0.25"; }));
	REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
	reads = 0;
	app.call("parameter.set", {{"channel", channel}, {"target", target}, {"value", 0.6}});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, value)[0].at("attributes").at("value") == "0.6" && binding.waiting() == 0; }));
	CHECK(reads == 0);

	// The slots follow the instrument the track plays.
	app.call("channel.set", {{"channel", channel}, {"instrument", "drumMachine"}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json names = elements(app, row(synth) + " .instrument-global-control > span");
			return names.size() == 8 && names[1].at("text") == "2. Delay time";
		}));
	CHECK(elements(app, row(synth) + " .instrument-global-control").size() == 8);
	CHECK(elements(app, row(rack) + " .instrument-global-control").empty());
}

TEST_CASE("rack global quick controls show/hide all, focus and follow the track selection", "[ui]")
{
	test::UiApp app({1024, 640});
	const Json first = app.call("track.add", {{"type", "instrument"}, {"name", "First"}, {"instrument", "testSynth"}});
	const Json second =
		app.call("track.add", {{"type", "rackInstrument"}, {"name", "Second"}, {"instrument", "testSynth"}});
	const Json unloaded = app.call("track.add", {{"type", "rackInstrument"}, {"name", "Empty"}});
	const Json midi =
		app.call("track.add", {{"type", "midi"}, {"name", "Keys"}, {"output", second.at("channel").at("id")}});
	open(app);
	const std::string all = "#instrument-global-all";
	REQUIRE(app.waitUntil(
		[&] { return elements(app, all).size() == 1 && elements(app, ".instrument-global-control").empty(); }));
	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
	CHECK(elements(app, row(unloaded) + " .instrument-global-toggle")[0]
			.value("attributes", Json::object())
			.contains("disabled"));
	CHECK(elements(app, row(unloaded) + " .instrument-global-focus")[0]
			.value("attributes", Json::object())
			.contains("disabled"));
	const int position = app.call("history.get").at("position").get<int>();
	const auto checked = [&](const std::string& selector)
	{ return elements(app, selector)[0].value("attributes", Json::object()).contains("checked"); };

	// The rack's remote-control focus is what the engine's global quick controls remote control drives.
	const uint64_t firstId = first.at("track").at("id").get<uint64_t>();
	const uint64_t secondId = second.at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return app.call("quickControl.globalRemote").at("track") == firstId; }));

	// Show All global quick controls expands every loaded instrument's slots.
	click(app, all);
	REQUIRE(app.waitUntil(
		[&] { return elements(app, ".instrument-global-control").size() == 16 && binding.waiting() == 0; }));
	CHECK(checked(all));
	click(app, row(first) + " .instrument-global-toggle");
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-global-control").size() == 8; }));
	CHECK(!checked(all));
	click(app, all);
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-global-control").size() == 16; }));

	// Remote-control focus: per-instrument button and Previous/Next with wrapping among loaded instruments.
	CHECK(checked(row(first) + " .instrument-global-focus"));
	CHECK(!checked(row(second) + " .instrument-global-focus"));
	click(app, row(second) + " .instrument-global-focus");
	REQUIRE(app.waitUntil([&] { return checked(row(second) + " .instrument-global-focus"); }));
	REQUIRE(app.waitUntil([&] { return app.call("quickControl.globalRemote").at("track") == secondId; }));
	CHECK(!checked(row(first) + " .instrument-global-focus"));
	click(app, "#instrument-focus-prev");
	REQUIRE(app.waitUntil([&] { return checked(row(first) + " .instrument-global-focus"); }));
	REQUIRE(app.waitUntil([&] { return app.call("quickControl.globalRemote").at("track") == firstId; }));
	click(app, "#instrument-focus-prev");
	REQUIRE(app.waitUntil([&] { return checked(row(second) + " .instrument-global-focus"); }));
	click(app, "#instrument-focus-next");
	REQUIRE(app.waitUntil([&] { return checked(row(first) + " .instrument-global-focus"); }));

	// Show global quick controls for One Slot Only shows only the focused instrument's controls.
	click(app, "#instrument-global-settings");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-global-settings-menu.open").size() == 1; }));
	click(app, "#instrument-global-one");
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, row(first) + " .instrument-global-control").size() == 8 &&
				elements(app, row(second) + " .instrument-global-control").empty();
		}));
	click(app, row(second) + " .instrument-global-focus");
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, row(second) + " .instrument-global-control").size() == 8 &&
				elements(app, row(first) + " .instrument-global-control").empty();
		}));

	// Remote-Control Focus for global quick controls follows track selection: an instrument track, a rack return, and
	// a MIDI track routed to one.
	click(app, "#instrument-global-settings");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-global-settings-menu.open").size() == 1; }));
	click(app, "#instrument-focus-follow");
	ui::TrackList& list = *app.appUi().trackList();
	const uint64_t firstTrack = first.at("track").at("id").get<uint64_t>();
	const uint64_t midiTrack = midi.at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil(
		[&]
		{
			list.select({firstTrack});
			return list.selection() == std::vector<uint64_t>{firstTrack} &&
				checked(row(first) + " .instrument-global-focus");
		}));
	REQUIRE(app.waitUntil(
		[&]
		{
			list.select({midiTrack});
			return list.selection() == std::vector<uint64_t>{midiTrack} &&
				checked(row(second) + " .instrument-global-focus");
		}));
	CHECK(app.call("history.get").at("position").get<int>() == position);
}

TEST_CASE("an instrument panel parameter's context menu adds it to the track's quick controls", "[ui]")
{
	// Reference manual p. 1009: Add "x" to Quick Controls into the next empty slot, or to the slot chosen, from the
	// instrument's control panel.
	const char* type = GENERATE("instrument", "rackInstrument");
	test::UiApp app({900, 640});
	const Json synth = app.call("track.add", {{"type", type}, {"name", "Lead"}, {"instrument", "testSynth"}});
	const uint64_t track = synth.at("track").at("id").get<uint64_t>();
	app.call("quickControl.clear", {{"track", track}});
	open(app);
	const ui::WindowId window = edit(app, synth);
	const std::string menu = "#instrument-parameter-menu ";
	const std::string first = menu + ".insert-menu-add-qc";
	const auto slots = [&] { return app.call("quickControl.list", {{"track", track}}).at("quickControls"); };
	REQUIRE(app.waitUntil([&] { return elements(app, "valuefield[parameter=0]", window).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return slots().at(0).at("target").is_null(); }));
	const Json level = {{"type", "instrument"}, {"parameter", 0}};
	const Json attack = {{"type", "instrument"}, {"parameter", 1}};

	// Into the next empty slot: the first.
	const Json position = app.call("history.get").at("position");
	rightClick(app, "valuefield[parameter=0]", window);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#instrument-parameter-menu.open", window).empty(); }));
	CHECK(elements(app, "#instrument-settings-menu.open", window).empty());
	const Json label = elements(app, menu + ".insert-menu-add-qc .qc-label", window);
	REQUIRE(label.size() == 1);
	CHECK(label[0].at("text") == "Add \"Level\" to Quick Controls");
	click(app, first, window);
	REQUIRE(app.waitUntil([&] { return slots().at(0).at("target") == level; }));
	CHECK(app.call("history.get").at("position").get<int>() == position.get<int>() + 1);

	// Into the slot chosen in the submenu.
	rightClick(app, "valuefield[parameter=1]", window);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#instrument-parameter-menu.open", window).empty(); }));
	CHECK(elements(app, menu + ".insert-menu-add-qc .qc-label", window)[0].at("text") ==
		"Add \"Attack\" to Quick Controls");
	app.ui().move(window, {menu + ".insert-menu-qc-slot", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	const std::string sixth = menu + "menuitem[qc-insert-slot=\"5\"]";
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, sixth, window);
			return found.size() == 1 && found[0].at("visible").get<bool>();
		}));
	click(app, sixth, window);
	REQUIRE(app.waitUntil([&] { return slots().at(5).at("target") == attack; }));

	// Right-clicking the panel elsewhere opens its Functions menu, not the parameter one.
	rightClick(app, "#instrument-title", window);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#instrument-settings-menu.open", window).empty(); }));
	CHECK(elements(app, "#instrument-parameter-menu.open", window).empty());
	app.ui().key(window, "Escape");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-settings-menu.open", window).empty(); }));

	// With all 8 slots taken, Add to Quick Controls assigns nothing.
	for (int each : {1, 2, 3, 4, 6, 7})
		app.call("quickControl.assign", {{"track", track}, {"slot", each}, {"target", level}});
	const Json before = slots();
	rightClick(app, "valuefield[parameter=0]", window);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#instrument-parameter-menu.open", window).empty(); }));
	click(app, first, window);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(slots() == before);
}

TEST_CASE("an instrument panel shows what automation plays, and lets go of a parameter after its drag", "[ui]")
{
	test::UiApp app({900, 640});
	app.call("audio.setDevice", {{"blockSize", 64}}); // not started: audio.render moves the cursor
	const Json synth =
		app.call("track.add", {{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}});
	const Json lane =
		app.call("automationLane.add",
			   {{"track", synth.at("track").at("id")}, {"target", {{"type", "instrument"}, {"parameter", 0}}}})
			.at("lane")
			.at("id");
	app.call("automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.75}, {"shape", "step"}},
					{{"position", 9600}, {"value", 0.25}, {"shape", "step"}}}}});
	open(app);
	const ui::WindowId window = edit(app, synth);
	const std::string level = "valuefield[parameter=0]";
	const auto shows = [&](double value)
	{
		return app.waitUntil(
			[&] { return test::controlValue(app, window, level) == Catch::Approx(value).margin(1e-3); });
	};
	CHECK(shows(0.75)); // also what plays as the panel opens
	app.call("transport.locate", {{"position", 9600}});
	CHECK(shows(0.25));

	app.call("automation.set", {{"writeMode", "touch"}});
	app.call("automationLane.set", {{"lane", lane}, {"write", true}});
	const auto writing = [&] { return !app.call("automation.get").at("writingLanes").empty(); };
	app.call("transport.play");
	test::LateDrag drag(app, window, level);
	CHECK(drag.move(5, -1) > 0.25);
	CHECK(writing());
	app.call("audio.render", {{"frames", 4800}});
	drag.release(false);
	CHECK(app.waitUntil([&] { return !writing(); }));
	CHECK(shows(0.25)); // the curve is back
	app.call("transport.stop");
}

TEST_CASE("an instrument panel's quick control menu is translated in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	const Json synth = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	open(app);
	const ui::WindowId window = edit(app, synth);
	REQUIRE(app.waitUntil([&] { return elements(app, "valuefield[parameter=0]", window).size() == 1; }));
	app.ui().click(window, {"valuefield[parameter=0]", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&] { return !elements(app, "#instrument-parameter-menu.open", window).empty(); }));
	const auto audit = [&](const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(test::translatedTree(found[0]));
	};
	audit("#instrument-parameter-menu");
	const std::string name = "#instrument-parameter-menu .insert-menu-add-qc .qc-label span[data-i18n-user]";
	const Json user = elements(app, name, window);
	REQUIRE(user.size() == 1);
	CHECK(user[0].at("text") == "\"Level\"");
	app.ui().move(window, {"#instrument-parameter-menu .insert-menu-qc-slot", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	const std::string slot = "#instrument-parameter-menu menuitem[qc-insert-slot=\"0\"]";
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, slot, window);
			return found.size() == 1 && found[0].at("visible").get<bool>();
		}));
	audit(slot);
	std::string quick = ui::pseudoLocalize("Quick Control {number}");
	quick.replace(quick.find("{number}"), std::string("{number}").size(), "1");
	CHECK(elements(app, slot, window)[0].at("text") == quick);
}

TEST_CASE("the rack's global quick controls are translated in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	const Json synth = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	open(app);
	const std::string toggle = row(synth) + " .instrument-global-toggle";
	REQUIRE(app.waitUntil([&] { return elements(app, toggle).size() == 1; }));
	const auto audit = [&](const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(test::translatedTree(found[0]));
	};
	audit("#instrument-global-all");
	audit("#instrument-focus-prev");
	audit("#instrument-focus-next");
	audit("#instrument-global-settings");
	audit(toggle);
	audit(row(synth) + " .instrument-global-focus");
	click(app, toggle);
	const std::string name = row(synth) + " .instrument-global-control[slot=0] > span";
	const std::string empty = row(synth) + " .instrument-global-control[slot=3] > span";
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, name);
			return found.size() == 1 && found[0].value("text", std::string("")) == "1. Level";
		}));
	audit(row(synth) + " .instrument-global-controls");
	const Json rows = elements(app, row(synth) + " .instrument-global-control");
	REQUIRE(rows.size() == 8);
	CHECK(!rows[0].value("attributes", Json::object()).contains("data-i18n-user"));
	CHECK(!rows[3].value("attributes", Json::object()).contains("data-i18n-user"));
	CHECK(elements(app, empty)[0].at("text") == "4. " + ui::pseudoLocalize("No Parameter"));
	click(app, "#instrument-global-settings");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-global-settings-menu.open").size() == 1; }));
	audit("#instrument-global-settings-menu");
}

TEST_CASE("an external instrument's panel activates and bypasses it and sets its delay and return gain", "[ui]")
{
	test::UiApp app({1024, 640});
	app.call("externalInstrument.add", {{"name", "Brass"}, {"delay", 2.0}});
	const Json added =
		app.call("track.add", {{"type", "instrument"}, {"name", "Horns"}, {"instrument", "externalInstrument:Brass"}});
	open(app);
	const ui::WindowId window = edit(app, added);
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-panel.external", window).size() == 1; }));
	CHECK(elements(app, "#instrument-title", window)[0].at("text") == "Horns — Brass");
	// A plugin's presets, programs, banks and automation don't apply.
	for (const char* control : {"#instrument-ab", "#instrument-read", "#instrument-write", "#instrument-preset-browser",
			 "#instrument-functions", "#instrument-program"})
	{
		CAPTURE(control);
		CHECK(elements(app, control, window)[0].at("visible") == false);
	}

	// Activate and Bypass, here and from another client.
	const auto flag = [&](const char* name) { return app.call("project.get").at("channels")[0].at(name).get<bool>(); };
	const auto isChecked = [&](const char* button)
	{ return elements(app, button, window)[0].value("attributes", Json::object()).contains("checked"); };
	click(app, "#instrument-bypass", window);
	REQUIRE(app.waitUntil([&] { return flag("instrumentBypass") && isChecked("#instrument-bypass"); }));
	CHECK(flag("instrumentActive"));
	app.call("instrument.setBypass", {{"channel", added.at("channel").at("id")}, {"bypass", false}});
	REQUIRE(app.waitUntil([&] { return !isChecked("#instrument-bypass"); }));
	click(app, "#instrument-active", window);
	REQUIRE(app.waitUntil([&] { return !flag("instrumentActive") && !isChecked("#instrument-active"); }));
	click(app, "#instrument-active", window);
	REQUIRE(app.waitUntil([&] { return flag("instrumentActive") && isChecked("#instrument-active"); }));

	// Delay and Return Gain are the instrument's settings.
	const auto setting = [&](const char* name)
	{ return app.call("externalInstrument.list").at("instruments")[0].at(name).get<double>(); };
	const auto shows = [&](const std::string& field, const std::string& text)
	{ return elements(app, field + " .valuefield-text", window)[0].at("text") == text; };
	REQUIRE(app.waitUntil([&] { return shows("#instrument-delay", "2.00 ms"); }));
	app.ui().click(window, {"#instrument-delay", 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	app.ui().key(window, "Mod+A");
	app.ui().text(window, "3.5");
	app.ui().key(window, "Return");
	REQUIRE(app.waitUntil([&] { return setting("delay") == 3.5 && shows("#instrument-delay", "3.50 ms"); }));
	app.ui().drag(window, {"#instrument-returnGain", 0, std::nullopt}, {"#instrument-title", 0, std::nullopt});
	const std::string dragged =
		elements(app, "#instrument-returnGain .valuefield-text", window)[0].at("text").get<std::string>();
	CHECK(std::stod(dragged) > 0.0);
	REQUIRE(app.waitUntil([&] { return std::abs(setting("returnGain") - std::stod(dragged)) < 0.01; }));
	app.call("externalInstrument.set", {{"name", "Brass"}, {"returnGain", -6.0}});
	REQUIRE(app.waitUntil([&] { return shows("#instrument-returnGain", "-6.00 dB"); }));
	CHECK(elements(app, "#instrument-message", window)[0].value("text", "").empty());

	// One that isn't set up any more has nothing to set, until it is there again.
	const auto disabled = [&](const char* field)
	{ return elements(app, field, window)[0].at("attributes").contains("disabled"); };
	CHECK(elements(app, "#instrument-not-set-up", window)[0].at("visible") == false);
	app.call("externalInstrument.remove", {{"name", "Brass"}});
	REQUIRE(app.waitUntil([&] { return disabled("#instrument-delay") && disabled("#instrument-returnGain"); }));
	CHECK(elements(app, "#instrument-not-set-up", window)[0].at("visible") == true);
	app.call("externalInstrument.add", {{"name", "Brass"}, {"delay", 1.0}});
	REQUIRE(app.waitUntil([&] { return !disabled("#instrument-delay") && shows("#instrument-delay", "1.00 ms"); }));

	// Another instrument has its parameters back.
	app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"instrument", "testSynth"}});
	REQUIRE(app.waitUntil([&] { return elements(app, "valuefield[parameter=0]", window).size() == 1; }));
	CHECK(elements(app, "#instrument-panel.external", window).empty());
	CHECK(elements(app, "#instrument-bypass", window)[0].at("visible") == false);
	CHECK(elements(app, "#instrument-functions", window)[0].at("visible") == true);
}

TEST_CASE("the instrument panel and its sound preset browser are translated in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	const Json synth = app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	open(app);
	const ui::WindowId window = edit(app, synth);
	REQUIRE(app.waitUntil([&] { return elements(app, "valuefield[parameter=0]", window).size() == 1; }));
	const auto audit = [&](const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(test::translatedTree(found[0]));
	};
	const auto documentTitle = [&](const std::string& file)
	{
		const Json windows = app.ui().windows().at("windows");
		for (const Json& openWindow : windows)
			if (openWindow.at("id") == window)
				for (const Json& document : openWindow.at("documents"))
					if (std::filesystem::u8path(document.at("source").get<std::string>()).filename().u8string() == file)
						return document.at("title").get<std::string>();
		return std::string();
	};
	audit("#instrument-panel");
	CHECK(documentTitle("instrument-panel.rml") == ui::pseudoLocalize("Instrument"));

	// The panel's Functions menu.
	rightClick(app, "#instrument-title", window);
	REQUIRE(app.waitUntil([&] { return !elements(app, "#instrument-settings-menu.open", window).empty(); }));
	audit("#instrument-settings-menu");
	app.ui().key(window, "Escape");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-settings-menu.open", window).empty(); }));

	// The preset browser from Default Preset: empty at first, then saving, setting and clearing the default, renaming,
	// a refused name and removing.
	click(app, "#instrument-functions", window);
	click(app, "#instrument-preset-menu-default", window);
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-presets-dialog", window).size() == 1; }));
	audit("#instrument-presets-dialog");
	CHECK(documentTitle("instrument-presets.rml") == ui::pseudoLocalize("Instrument Presets"));
	const auto message = [&]
	{ return elements(app, "#instrument-preset-message", window)[0].value("text", std::string()); };
	click(app, "#instrument-preset-show-attributes", window);
	REQUIRE(
		app.waitUntil([&] { return elements(app, "#instrument-preset-attributes", window)[0].at("visible") == true; }));
	audit("#instrument-presets-dialog");
	click(app, "#instrument-preset-name", window);
	app.ui().text(window, "Pad");
	click(app, "#instrument-preset-save", window);
	REQUIRE(app.waitUntil([&] { return message() == ui::pseudoLocalize("Saved"); }));
	audit("#instrument-presets-dialog");
	click(app, "#instrument-preset-default", window);
	REQUIRE(app.waitUntil([&] { return message() == ui::pseudoLocalize("Default preset set"); }));
	audit("#instrument-presets-dialog");
	click(app, "#instrument-preset-default", window);
	REQUIRE(app.waitUntil([&] { return message() == ui::pseudoLocalize("No default preset"); }));
	click(app, "#instrument-preset-name", window);
	app.ui().key(window, "Mod+A");
	app.ui().text(window, "Stage");
	click(app, "#instrument-preset-rename", window);
	REQUIRE(app.waitUntil([&] { return message() == ui::pseudoLocalize("Renamed"); }));
	audit("#instrument-presets-dialog");
	click(app, "#instrument-preset-name", window);
	app.ui().key(window, "Mod+A");
	app.ui().text(window, "../bad");
	click(app, "#instrument-preset-save", window);
	REQUIRE(app.waitUntil([&] { return !message().empty() && message() != ui::pseudoLocalize("Saved"); }));
	audit("#instrument-presets-dialog");
	click(app, "#instrument-preset-remove", window);
	REQUIRE(app.waitUntil([&] { return message() == ui::pseudoLocalize("Removed"); }));
	audit("#instrument-presets-dialog");
	click(app, "#instrument-presets-dialog button[result=cancel]", window);
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-presets-dialog", window).empty(); }));
}

TEST_CASE("the instrument rack and its menus are translated in pseudo mode", "[ui]")
{
	test::UiApp app({1280, 900}, true);
	const auto audit = [&](const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(found[0].at("visible") == true);
		CHECK(test::translatedTree(found[0]));
	};
	open(app);
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-rack-empty").size() == 1; }));
	audit("#instrument-rack");

	const Json synth = app.call("track.add", {{"type", "instrument"}, {"name", "Synth"}, {"instrument", "testSynth"}});
	const Json rack = app.call("track.add", {{"type", "rackInstrument"}, {"name", "Rack"}, {"instrument", ""}});
	REQUIRE(
		app.waitUntil([&] { return elements(app, row(synth)).size() == 1 && elements(app, row(rack)).size() == 1; }));
	CHECK(elements(app, row(rack) + " .instrument-type")[0].at("text") == ui::pseudoLocalize("No Instrument"));
	const Json found = test::selectOptions(app, "#instrument-find");
	REQUIRE(found.size() == 2);
	CHECK(found[0].at("text") == ui::pseudoLocalize("Find Instruments"));
	click(app, row(synth) + " .instrument-quick-toggle");
	const std::string value = row(synth) + " .instrument-quick-value";
	REQUIRE(app.waitUntil([&] { return !elements(app, value).empty(); }));
	CHECK(elements(app, row(synth) + " .instrument-quick-control[slot=3]")[0].at("text") ==
		"4. " + ui::pseudoLocalize("No Parameter"));
	audit("#instrument-rack");

	// Input Options: without a routed MIDI track, then with one.
	const std::string inputs = "#instrument-input-menu";
	click(app, row(synth) + " .instrument-inputs");
	REQUIRE(app.waitUntil([&] { return elements(app, inputs + ".open").size() == 1; }));
	REQUIRE(elements(app, inputs + " .instrument-input-empty").size() == 1);
	audit(inputs);
	app.call("track.add", {{"type", "midi"}, {"name", "Keys <1>"}, {"output", synth.at("channel").at("id")}});
	REQUIRE(app.waitUntil([&] { return elements(app, inputs + " .instrument-input-mute").size() == 1; }));
	CHECK(elements(app, inputs + " .instrument-input-mute span[data-i18n-user]")[0].at("text") == "Keys <1>");
	audit(inputs);
	app.ui().key(std::nullopt, "Escape");

	// The selector, with its collections and sort options.
	const std::string selector = "#instrument-selector-menu";
	click(app, row(synth) + " .instrument-selector");
	REQUIRE(
		app.waitUntil([&] { return elements(app, selector + ".open menuitem[instrument=testSynth]").size() == 1; }));
	const Json search = elements(app, selector + " input.insert-search");
	REQUIRE(search.size() == 1);
	CHECK(search[0].at("attributes").at("placeholder") == ui::pseudoLocalize("Search"));
	audit(selector);
	app.ui().move(std::nullopt, {selector + " menuitem[submenu=collections]", 0, std::nullopt});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json sort = elements(app, selector + " .instrument-sort-vendor");
			return sort.size() == 1 && sort[0].at("visible") == true;
		}));
	audit(selector);
	app.ui().key(std::nullopt, "Escape");

	rightClick(app, "#instrument-rack .instrument-section-title");
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-rack-menu.open").size() == 1; }));
	audit("#instrument-rack-menu");
}
