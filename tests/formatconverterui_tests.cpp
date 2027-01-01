// SPDX-License-Identifier: GPL-3.0-or-later
// The format converter's panel (#188, docs/features/surround.md, reference manual pp. 833-835) in the app, driven with
// ui::Automation as MCP's UI tools drive them. tests/formatconverter_tests.cpp checks what the engine keeps.
#include "engine/engine.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/keycommands.h"
#include "ui/shell.h"
#include "uiapp.h"

#include <RmlUi/Core/Element.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using Catch::Approx;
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

	// The text an element shows, or none while it has none yet.
	std::string textOf(test::UiApp& app, Window window, const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		return found.empty() ? std::string() : found.at(0).value("text", std::string());
	}

	bool visible(test::UiApp& app, Window window, const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		return !found.empty() && found.at(0).at("visible").get<bool>();
	}

	void click(test::UiApp& app, Window window, const std::string& selector, const std::vector<std::string>& keys = {})
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, keys);
		app.shell().step(std::chrono::milliseconds(0));
	}

	bool has(const Json& element, const std::string& name)
	{
		const Json names = element.value("classes", Json::array());
		return std::find(names.begin(), names.end(), name) != names.end();
	}

	bool checked(test::UiApp& app, Window window, const std::string& selector)
	{
		return element(app, window, selector).at("attributes").contains("checked");
	}

	bool disabled(test::UiApp& app, Window window, const std::string& selector)
	{
		return element(app, window, selector).at("attributes").contains("disabled");
	}

	double value(test::UiApp& app, Window window, const std::string& selector)
	{
		return test::controlValue(app, window, selector);
	}

	uint64_t bus(test::UiApp& app, const std::string& direction)
	{
		const Json project = app.call("project.get");
		for (const Json& item : project.at("busses"))
			if (item.at("direction") == direction)
				return item.at("id").get<uint64_t>();
		FAIL("no " << direction << " bus");
	}

	Json channelJson(test::UiApp& app, uint64_t id)
	{
		const Json project = app.call("project.get");
		for (const Json& item : project.at("channels"))
			if (item.at("id") == id)
				return item;
		FAIL("no channel " << id);
	}

	Json converterJson(test::UiApp& app, uint64_t id)
	{
		return channelJson(app, id).at("converter");
	}

	ui::WindowId openMixer(test::UiApp& app, int number)
	{
		app.keys().run(number == 1 ? std::string("window.mixer") : "window.mixer" + std::to_string(number),
			Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return app.appUi().mixer(number) != nullptr; }));
		return app.appUi().mixerWindow(number);
	}

	std::string strip(uint64_t channel)
	{
		return ".mixer-channel[channel=" + std::to_string(channel) + "]";
	}

	// A stereo track on a 5.1 group, which offers the Channel Panner choice, with the converter chosen: the strip
	// keeps the converter's name where the panner's miniature was, and that name opens the converter's panel.
	struct Chosen
	{
		uint64_t track = 0;
		uint64_t channel = 0;
		uint64_t room = 0;
	};

	Chosen chosenConverter(test::UiApp& app)
	{
		const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}});
		Chosen chosen;
		chosen.track = added.at("track").at("id").get<uint64_t>();
		chosen.channel = added.at("channel").at("id").get<uint64_t>();
		chosen.room = app.call("track.add", {{"type", "group"}, {"name", "Room"}, {"format", "5.1"}})
						  .at("channel")
						  .at("id")
						  .get<uint64_t>();
		app.call("channel.set", {{"channel", chosen.channel}, {"output", chosen.room}});
		app.call("channel.set", {{"channel", chosen.channel}, {"channelPanner", "converter"}});
		return chosen;
	}

	// The window the panel opens in: the last one after the double click.
	Window waitForWindow(test::UiApp& app, size_t before, const std::string& root)
	{
		REQUIRE(app.waitUntil([&] { return app.shell().windows().size() == before + 1; }));
		const Window window = app.shell().windows().back()->id();
		REQUIRE(app.waitUntil([&] { return !elements(app, window, root).empty(); }));
		return window;
	}
}

TEST_CASE("the format converter's panel shows its configurations, levels and switches", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	const Chosen chosen = chosenConverter(app);
	const Window mixer = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, mixer, strip(chosen.channel)).size() == 1; }));
	const std::string converter = strip(chosen.channel) + " .mixer-panner-converter";
	REQUIRE(app.waitUntil([&] { return visible(app, mixer, converter); }));

	// A double click on the converter's name opens its panel (reference manual pp. 833-835).
	const size_t windows = app.shell().windows().size();
	app.ui().click(mixer, {converter, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	const Window panel = waitForWindow(app, windows, "#converter");
	// The input and the output channel configuration (p. 834): the channel's format, and its destination's, which its
	// downmix plays into (p. 835).
	const auto text = [&](const char* id) { return textOf(app, panel, std::string("#converter-") + id); };
	REQUIRE(app.waitUntil([&] { return text("input-configuration") == "stereo"; }));
	CHECK(text("output-configuration") == "5.1");
	// The top says which channel's converter the window shows, by its track's name, as a second double click
	// gives it another one (p. 833).
	CHECK(textOf(app, panel, "#converter-name") == "Guitar");

	// The Input and the Output sections are hidden until their buttons show them (p. 833).
	CHECK(!checked(app, panel, ".converter-section-toggle[section=inputs]"));
	CHECK(!checked(app, panel, ".converter-section-toggle[section=outputs]"));
	CHECK(!visible(app, panel, ".converter-speakers[section=inputs]"));
	CHECK(!visible(app, panel, ".converter-speakers[section=outputs]"));
	click(app, panel, ".converter-section-toggle[section=inputs]");
	REQUIRE(app.waitUntil([&] { return visible(app, panel, ".converter-speakers[section=inputs]"); }));
	CHECK(checked(app, panel, ".converter-section-toggle[section=inputs]"));
	CHECK(elements(app, panel, ".converter-speakers[section=inputs] button").size() == 2);
	click(app, panel, ".converter-section-toggle[section=outputs]");
	REQUIRE(app.waitUntil([&] { return visible(app, panel, ".converter-speakers[section=outputs]"); }));
	CHECK(elements(app, panel, ".converter-speakers[section=outputs] button").size() == 6);
	click(app, panel, ".converter-section-toggle[section=inputs]");
	REQUIRE(app.waitUntil([&] { return !visible(app, panel, ".converter-speakers[section=inputs]"); }));

	// The six levels (p. 834) start at 0 dB, which is the downmix the fixed tables give.
	REQUIRE(elements(app, panel, "#converter knob[param]").size() == 6);
	for (const char* level : {"centerLevel", "lfeLevel", "surroundLevel", "sideLevel", "topLevel", "gain"})
	{
		CAPTURE(level);
		CHECK(value(app, panel, std::string("#converter-") + level) == Approx(0.0));
	}
	// A level without a channel of its kind in the channel's format does nothing, so its knob is disabled; the stereo
	// channel has L and R alone. So does the low-pass on an LFE channel it doesn't have.
	for (const char* level : {"centerLevel", "lfeLevel", "surroundLevel", "sideLevel", "topLevel"})
	{
		CAPTURE(level);
		CHECK(disabled(app, panel, std::string("#converter-") + level));
	}
	CHECK(!disabled(app, panel, "#converter-gain"));
	CHECK(disabled(app, panel, "#converter [param=\"converter.lfeLowPass\"]"));
	// The Solo Channel buttons of the kinds the channel has: the front channels, L and R (p. 834).
	CHECK(!disabled(app, panel, "#converter [param=\"converter.soloFront\"]"));
	for (const char* kind : {"soloSurround", "soloSide", "soloTop", "soloLfe"})
	{
		CAPTURE(kind);
		CHECK(disabled(app, panel, std::string("#converter [param=\"converter.") + kind + "\"]"));
	}
	// Lt/Rt and its phase shift are a 5.1 mix's into stereo alone (p. 835).
	CHECK(disabled(app, panel, "#converter [param=\"converter.ltRt\"]"));
	CHECK(disabled(app, panel, "#converter [param=\"converter.ltRtPhaseShift\"]"));
	CHECK(!checked(app, panel, "#converter [param=\"converter.listenToCenter\"]"));
	CHECK(!checked(app, panel, "#converter [param=\"converter.listenSurroundFront\"]"));

	// The panel follows the engine: a level from channel.set shows on its knob.
	app.call("channel.set", {{"channel", chosen.channel}, {"converter", {{"centerLevel", -6.0}}}});
	REQUIRE(app.waitUntil([&] { return value(app, panel, "#converter-centerLevel") == Approx(-6.0); }));
}

TEST_CASE("the converter's panel changes its settings, one undo step per click", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	const Chosen chosen = chosenConverter(app);
	const Window mixer = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, mixer, strip(chosen.channel)).size() == 1; }));
	const std::string converter = strip(chosen.channel) + " .mixer-panner-converter";
	REQUIRE(app.waitUntil([&] { return visible(app, mixer, converter); }));
	const size_t windows = app.shell().windows().size();
	app.ui().click(mixer, {converter, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	const Window panel = waitForWindow(app, windows, "#converter");
	REQUIRE(app.waitUntil([&] { return test::controlValue(app, panel, "#converter-gain") == 0.0; }));
	click(app, panel, ".converter-section-toggle[section=inputs]");
	REQUIRE(app.waitUntil([&] { return visible(app, panel, ".converter-speakers[section=inputs]"); }));
	const std::string left = ".converter-speakers[section=inputs] button[speaker=L]";
	const std::string right = ".converter-speakers[section=inputs] button[speaker=R]";
	const auto history = [&] { return app.call("history.get").at("position").get<int64_t>(); };
	const auto soloed = [&]
	{
		Json names = converterJson(app, chosen.channel).at("inputs").at("solo");
		std::vector<std::string> speakers;
		for (const Json& each : names)
			speakers.push_back(each.get<std::string>());
		return speakers;
	};

	// Soloing a channel lets it through alone while any channel is soloed (p. 836).
	int64_t before = history();
	click(app, panel, left);
	REQUIRE(app.waitUntil([&] { return soloed() == std::vector<std::string>{"L"}; }));
	CHECK(history() == before + 1);
	REQUIRE(app.waitUntil([&] { return has(element(app, panel, left), "solo"); }));
	click(app, panel, left);
	REQUIRE(app.waitUntil([&] { return soloed().empty(); }));
	REQUIRE(app.waitUntil([&] { return !has(element(app, panel, left), "solo"); }));

	// Ctrl/Cmd-click solos the channel alone, and Shift-click mutes it.
	click(app, panel, left);
	REQUIRE(app.waitUntil([&] { return soloed() == std::vector<std::string>{"L"}; }));
	click(app, panel, right, {"ctrl"});
	REQUIRE(app.waitUntil([&] { return soloed() == std::vector<std::string>{"R"}; }));
	REQUIRE(app.waitUntil([&] { return !has(element(app, panel, left), "solo"); }));
	before = history();
	click(app, panel, left, {"shift"});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json inputs = converterJson(app, chosen.channel).at("inputs");
			return inputs.at("mute") == Json::array({"L"}) && inputs.at("solo") == Json::array({"R"});
		}));
	CHECK(history() == before + 1);

	// Two clicks on two channels, with no step between them: the second builds on the first, so both are soloed
	// at the end. One that read the states of the last read of the project would take the first one back.
	click(app, panel, "#converter-reset", {"alt"});
	REQUIRE(app.waitUntil([&] { return soloed().empty(); }));
	app.ui().click(panel, {left, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.ui().click(panel, {right, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return soloed() == std::vector<std::string>{"L", "R"}; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, panel, left), "solo"); }));
	CHECK(has(element(app, panel, right), "solo"));

	// The Solo Channel buttons solo every channel of their kind at the input and the output.
	before = history();
	click(app, panel, "#converter [param=\"converter.soloFront\"]");
	REQUIRE(app.waitUntil([&] { return converterJson(app, chosen.channel).at("soloFront") == true; }));
	CHECK(history() == before + 1);
	REQUIRE(app.waitUntil([&] { return checked(app, panel, "#converter [param=\"converter.soloFront\"]"); }));

	// The listens.
	click(app, panel, "#converter [param=\"converter.listenToCenter\"]");
	REQUIRE(app.waitUntil([&] { return converterJson(app, chosen.channel).at("listenToCenter") == true; }));
	click(app, panel, "#converter [param=\"converter.listenSurroundFront\"]");
	REQUIRE(app.waitUntil([&] { return converterJson(app, chosen.channel).at("listenSurroundFront") == true; }));

	// A level drags in one undo step, and the engine keeps it.
	before = history();
	test::LateDrag drag(app, panel, "#converter-gain");
	const double dragged = drag.move(20, 1);
	drag.release();
	REQUIRE(app.waitUntil([&] { return converterJson(app, chosen.channel).at("gain").get<double>() != 0.0; }));
	CHECK(converterJson(app, chosen.channel).at("gain").get<double>() == Approx(dragged).margin(0.01));
	CHECK(history() == before + 1);
	// The step is the one the string table names (#52, docs/features/localization.md).
	CHECK(app.call("history.get").at("steps").back().at("action").get<std::string>() ==
		app.appUi().strings().text("undo.changeFormatConverter"));

	// Reset Parameters (p. 835) is Alt/Opt-click, one undo step that puts every setting back to its default.
	before = history();
	click(app, panel, "#converter-reset", {"alt"});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json converter = converterJson(app, chosen.channel);
			return converter.at("gain").get<double>() == 0.0 && converter.at("soloFront") == false &&
				converter.at("listenToCenter") == false && converter.at("listenSurroundFront") == false &&
				converter.at("inputs").at("solo") == Json::array() &&
				converter.at("inputs").at("mute") == Json::array();
		}));
	CHECK(history() == before + 1);
	REQUIRE(app.waitUntil([&] { return !has(element(app, panel, left), "solo"); }));
	// A plain click resets nothing.
	const Json beforePlain = converterJson(app, chosen.channel);
	click(app, panel, "#converter-reset");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(converterJson(app, chosen.channel) == beforePlain);
}

TEST_CASE("a channel wider than its destination opens the converter's panel and its Lt/Rt encoding", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	// A 5.1 track on the stereo main mix: the routing puts the converter in place of its panner (p. 835), and its name
	// stands where the panner's miniature would be.
	const uint64_t channel = app.call("track.add", {{"type", "audio"}, {"name", "Wide"}, {"format", "5.1"}})
								 .at("channel")
								 .at("id")
								 .get<uint64_t>();
	const uint64_t stereo = bus(app, "output");
	REQUIRE(channelJson(app, channel).at("output") == stereo);
	const Window mixer = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, mixer, strip(channel)).size() == 1; }));
	const std::string converter = strip(channel) + " .mixer-panner-converter";
	REQUIRE(app.waitUntil([&] { return visible(app, mixer, converter); }));
	REQUIRE(!visible(app, mixer, strip(channel) + " panner.mixer-panner-view"));

	const size_t windows = app.shell().windows().size();
	app.ui().click(mixer, {converter, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	const Window panel = waitForWindow(app, windows, "#converter");
	const auto text = [&](const char* id) { return textOf(app, panel, std::string("#converter-") + id); };
	REQUIRE(app.waitUntil([&] { return text("input-configuration") == "5.1"; }));
	CHECK(text("output-configuration") == "stereo");

	// Every kind of channel it has has its level and its Solo Channel button.
	for (const char* level : {"centerLevel", "lfeLevel", "surroundLevel"})
	{
		CAPTURE(level);
		CHECK(!disabled(app, panel, std::string("#converter-") + level));
	}
	CHECK(disabled(app, panel, "#converter-sideLevel"));
	CHECK(disabled(app, panel, "#converter-topLevel"));
	CHECK(!disabled(app, panel, "#converter [param=\"converter.soloLfe\"]"));
	CHECK(!disabled(app, panel, "#converter [param=\"converter.lfeLowPass\"]"));

	// Lt/Rt is the 5.1 mix's encoding into stereo alone, and its phase shift goes with it (p. 835).
	CHECK(!disabled(app, panel, "#converter [param=\"converter.ltRt\"]"));
	CHECK(disabled(app, panel, "#converter [param=\"converter.ltRtPhaseShift\"]"));
	click(app, panel, "#converter [param=\"converter.ltRt\"]");
	REQUIRE(app.waitUntil([&] { return converterJson(app, channel).at("ltRt") == true; }));
	// Switching the encoding on sets the Surround Level to -1.2 dB, which stays changeable.
	REQUIRE(app.waitUntil(
		[&] { return converterJson(app, channel).at("surroundLevel").get<double>() == Approx(-1.2).margin(0.001); }));
	REQUIRE(app.waitUntil([&] { return value(app, panel, "#converter-surroundLevel") == Approx(-1.2).margin(0.001); }));
	REQUIRE(app.waitUntil([&] { return !disabled(app, panel, "#converter [param=\"converter.ltRtPhaseShift\"]"); }));
	click(app, panel, "#converter [param=\"converter.ltRtPhaseShift\"]");
	REQUIRE(app.waitUntil([&] { return converterJson(app, channel).at("ltRtPhaseShift") == true; }));
	// Switching the encoding off disables its phase shift again and leaves the level where it is.
	click(app, panel, "#converter [param=\"converter.ltRt\"]");
	REQUIRE(app.waitUntil([&] { return converterJson(app, channel).at("ltRt") == false; }));
	REQUIRE(app.waitUntil([&] { return disabled(app, panel, "#converter [param=\"converter.ltRtPhaseShift\"]"); }));
	CHECK(converterJson(app, channel).at("surroundLevel").get<double>() == Approx(-1.2).margin(0.001));
}
TEST_CASE("the converter's window closes before the engine answers its change", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	const Chosen chosen = chosenConverter(app);
	const Window mixer = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, mixer, strip(chosen.channel)).size() == 1; }));
	const std::string converter = strip(chosen.channel) + " .mixer-panner-converter";
	REQUIRE(app.waitUntil([&] { return visible(app, mixer, converter); }));
	const size_t windows = app.shell().windows().size();
	app.ui().click(mixer, {converter, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	const Window panel = waitForWindow(app, windows, "#converter");
	REQUIRE(app.waitUntil([&] { return !textOf(app, panel, "#converter-input-configuration").empty(); }));

	// A click sends channel.set, and the window closes before the engine answered it: the panel goes with the window,
	// and its answer reaches nothing. It takes nothing of the panel the window ended, as PannerPanel's window does:
	// the callback checks that the panel is still there.
	const std::string listen = "#converter [param=\"converter.listenToCenter\"]";
	app.ui().click(panel, {listen, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.ui().close(panel, false);
	REQUIRE(app.waitUntil([&] { return app.shell().find(*panel) == nullptr; }));
	REQUIRE(app.waitUntil([&] { return converterJson(app, chosen.channel).at("listenToCenter") == true; }));

	// The same double click opens the window again, on the channel whose name it shows.
	app.ui().click(mixer, {converter, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	const Window again = waitForWindow(app, windows, "#converter");
	REQUIRE(app.waitUntil([&] { return checked(app, again, listen); }));
	CHECK(textOf(app, again, "#converter-name") == "Guitar");
}

TEST_CASE("the format converter's panel has no untranslated text in pseudo mode", "[ui]")
{
	// The panel's texts come from the string table (#52): in pseudo mode no plain English word shows and no id is
	// unknown. Its window is 480 wide, which a main window of 1024 x 700 leaves room for.
	test::UiApp app({1024, 700}, true);
	app.appUi().showProject();
	const Chosen chosen = chosenConverter(app);
	const Window mixer = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, mixer, strip(chosen.channel)).size() == 1; }));
	const std::string converter = strip(chosen.channel) + " .mixer-panner-converter";
	REQUIRE(app.waitUntil([&] { return visible(app, mixer, converter); }));
	const size_t windows = app.shell().windows().size();
	app.ui().click(mixer, {converter, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	const Window panel = waitForWindow(app, windows, "#converter");
	REQUIRE(app.waitUntil([&] { return !textOf(app, panel, "#converter-input-configuration").empty(); }));

	// Both sections open, for their buttons and the channels they hold.
	click(app, panel, ".converter-section-toggle[section=inputs]");
	REQUIRE(app.waitUntil([&] { return visible(app, panel, ".converter-speakers[section=inputs]"); }));
	click(app, panel, ".converter-section-toggle[section=outputs]");
	REQUIRE(app.waitUntil([&] { return visible(app, panel, ".converter-speakers[section=outputs]"); }));
	const Json found = app.ui().dom(panel, "#converter", 64).at("elements");
	REQUIRE(found.size() == 1);
	INFO(found[0].dump());
	CHECK(test::translatedTree(found[0]));
}
