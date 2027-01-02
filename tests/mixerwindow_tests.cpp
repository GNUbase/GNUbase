// SPDX-License-Identifier: GPL-3.0-or-later
// The mixer windows and the lower zone's mixer (#106, docs/features/mixer-window.md) in the app, driven with
// ui::Automation as MCP's UI tools drive them. tests/mixerviews_tests.cpp checks what the engine keeps.
#include "engine/engine.h"
#include "engine/plugins/pluginmanager.h"
#include "platform/log.h"
#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif
#include "testutils/commandholds.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"
#include "ui/livereload.h"
#include "ui/mixer.h"
#include "ui/renderer.h"
#include "ui/rmlui.h"
#include "ui/shell.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Property.h>
#include <RmlUi/Core/Types.h>
#include <RmlUi/Core/Variant.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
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

	void click(test::UiApp& app, Window window, const std::string& selector, int index = 0)
	{
		app.ui().click(window, {selector, index, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	bool has(const Json& element, const std::string& name)
	{
		const Json names = element.value("classes", Json::array());
		return std::find(names.begin(), names.end(), name) != names.end();
	}

	// The channels the strips show, in order.
	std::vector<uint64_t> strips(test::UiApp& app, Window window, const std::string& within = "")
	{
		std::vector<uint64_t> ids;
		for (const Json& strip : elements(app, window, within + " .mixer-channel"))
			ids.push_back(std::stoull(strip.at("attributes").at("channel").get<std::string>()));
		return ids;
	}

	std::string strip(uint64_t channel)
	{
		return ".mixer-channel[channel=" + std::to_string(channel) + "]";
	}

	struct Added
	{
		uint64_t track = 0;
		uint64_t channel = 0;
	};

	Added addTrack(test::UiApp& app, const std::string& type, const std::string& name)
	{
		const Json added = app.call("track.add", {{"type", type}, {"name", name}});
		return {added.at("track").at("id").get<uint64_t>(), added.at("channel").at("id").get<uint64_t>()};
	}

	uint64_t bus(test::UiApp& app, const std::string& direction)
	{
		const Json project = app.call("project.get");
		for (const Json& item : project.at("busses"))
			if (item.at("direction") == direction)
				return item.at("id").get<uint64_t>();
		FAIL("no " << direction << " bus");
	}

	Json busJson(test::UiApp& app, uint64_t id)
	{
		const Json project = app.call("project.get");
		for (const Json& item : project.at("busses"))
			if (item.at("id") == id)
				return item;
		FAIL("no bus " << id);
	}

	Json channelJson(test::UiApp& app, uint64_t id)
	{
		const Json project = app.call("project.get");
		for (const Json& item : project.at("channels"))
			if (item.at("id") == id)
				return item;
		FAIL("no channel " << id);
	}

	Json projectTrack(test::UiApp& app, uint64_t id)
	{
		const Json project = app.call("project.get");
		for (const Json& item : project.at("tracks"))
			if (item.at("id") == id)
				return item;
		FAIL("no track " << id);
	}

	// The element the selector finds in the window's documents.
	Rml::Element* findElement(test::UiApp& app, Window window, const std::string& selector)
	{
		Rml::Context& context = app.shell().find(window.value_or(0))->context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (Rml::Element* found = context.GetDocument(i)->QuerySelector(selector))
				return found;
		return nullptr;
	}

	ui::WindowId openMixer(test::UiApp& app, int number)
	{
		app.keys().run(number == 1 ? std::string("window.mixer") : "window.mixer" + std::to_string(number),
			Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return app.appUi().mixer(number) != nullptr; }));
		return app.appUi().mixerWindow(number);
	}

	// Shows a section of the first mixer window's strips, which get its controls then (#3177).
	void showSection(test::UiApp& app, Window window, uint64_t channel, const std::string& section)
	{
		REQUIRE(app.waitUntil([&] { return elements(app, window, strip(channel)).size() == 1; }));
		app.appUi().docking().setSectionHidden("mixer1", "channel", section, false);
		const std::string controls = strip(channel) + " [section=" + section + "] *";
		REQUIRE(app.waitUntil([&] { return !elements(app, window, controls).empty(); }));
	}

	// The sanitizer jobs run UI tests several times slower: fewer tracks, with wider strips so that fewer fit in a
	// window, still give enough channels to scroll past several strips and keep every check, with far fewer strips in
	// each window's DOM.
#ifdef GNUBASE_SANITIZED
	constexpr int g_linkedMixerTracks = 18;
#else
	constexpr int g_linkedMixerTracks = 30;
#endif
}

TEST_CASE("a mixer owns its send menu without document scripts", "[ui]")
{
	const int height = GENERATE(600, 684);
	CAPTURE(height);
	test::UiApp app({1024, height});
	app.setDpRatio(1.0F);
	const Added source = addTrack(app, "audio", "Source");
	Rml::ElementDocument& document = app.show("mixer-send-menu.rml");
	Rml::Element* root = document.GetElementById("standalone-mixer");
	REQUIRE(root != nullptr);
	ui::MeterReader meters(app.engine(), app.appUi().binding());
	uint64_t effectTrack = 0;
	int effectSend = 0;
	ui::MixerActions actions;
	actions.addEffectTrack = [&](Rml::Element& from, uint64_t track, int send)
	{
		CHECK(from.GetOwnerDocument() == &document);
		effectTrack = track;
		effectSend = send;
	};
	{
		ui::Mixer mixer(app.appUi().binding(), app.appUi().strings(), meters, app.appUi().docking(), *root, "",
			ui::MixerKind::ChannelSettings, std::move(actions));
		mixer.showTrack(source.track);
		REQUIRE(app.waitUntil([&] { return document.QuerySelector("[param=\"sends.1.preFader\"]") != nullptr; }));
		REQUIRE(document.GetElementById("mixer-send-slot-menu") != nullptr);
		const auto openMenu = [&]
		{
			app.ui().click(
				std::nullopt, {"[param=\"sends.1.preFader\"]", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
			REQUIRE(app.waitUntil([&] { return document.GetElementById("mixer-send-slot-menu")->IsClassSet("open"); }));
		};
		openMenu();
		click(app, std::nullopt, "#mixer-send-position");
		REQUIRE(app.waitUntil([&] { return channelJson(app, source.channel).at("sends")[0].at("preFader") == true; }));
		app.call("history.undo");
		REQUIRE(app.waitUntil(
			[&] { return !document.QuerySelector("[param=\"sends.1.preFader\"]")->HasAttribute("checked"); }));
		openMenu();
		click(app, std::nullopt, "#mixer-send-add-effect");
		CHECK(effectTrack == source.track);
		CHECK(effectSend == 1);
	}
	CHECK(document.GetElementById("mixer-send-slot-menu") == nullptr);
}

namespace
{
	// Each view has a test case of its own, since each run starts the app: all eight runs in one test case took 240 to
	// 300 s under the sanitizers on slower runners, and ctest stops a test at 300 s.
	void checkSendMenus(const std::string& view)
	{
		const int height = GENERATE(600, 684);
		CAPTURE(height, view);
		const test::TempDir logs;
		const auto logFile = logs.path() / "send-menu.log";
		const logging::Session session(logFile);
		test::UiApp app({1024, height});
		app.appUi().showProject();
		app.setDpRatio(1.0F);
		const Added source = addTrack(app, "audio", "Source");
		const Added other = addTrack(app, "audio", "Other");
		const Added effect = addTrack(app, "effect", "Existing Effect");
		app.call("channel.set",
			{{"channel", source.channel},
				{"sends", {{{"send", 16}, {"destination", effect.channel}, {"level", -12.0}}}}});
		const Json original = channelJson(app, source.channel).at("sends");
		if (view != "settings")
			// Keep all four send controls on one row without asking for a window wider than CI's screens.
			app.call("mixer.set", {{"mixer", view == "mixer" ? "window1" : "lower"}, {"channelWidth", 5}});
		Window window;
		if (view == "mixer")
		{
			window = openMixer(app, 1);
		}
		else if (view == "settings")
		{
			REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, strip(source.channel)).size() == 1; }));
			app.appUi().trackList()->select({source.track});
			app.keys().run("window.channelSettings", Json::object(), app.main(), nullptr);
			REQUIRE(app.waitUntil([&] { return app.appUi().channelSettings() != nullptr; }));
			window = app.appUi().channelSettingsWindow();
		}
		else if (view == "floating")
		{
			app.appUi().docking().setFloating("mixer", true);
			const ui::Window* detached = app.appUi().docking().windowOf("mixer");
			REQUIRE(detached != nullptr);
			window = detached->id();
			app.shell().setBounds(*window, {0, 0, 1024, height});
		}
		else
		{
			app.appUi().docking().open("mixer");
			app.appUi().docking().setSize("project", "lower", height - 160);
		}
		const std::string section = strip(source.channel) + " [section=sends]";
		REQUIRE(app.waitUntil([&] { return elements(app, window, section).size() == 1; }));
		if (view != "settings")
			REQUIRE(app.waitUntil(
				[&]
				{
					return element(app, window, ".mixer-channels").at("attributes").value("channel-width", "") == "5";
				}));
		click(app, window, "#mixer-layout");
		if (has(element(app, window, section), "hidden"))
			click(app, window, "#mixer-layout-pane [setup-section=sends]");
		for (const char* hidden : {"pre", "eq", "strip"})
		{
			const std::string selector = strip(source.channel) + " [section=" + hidden + "]";
			if (!has(element(app, window, selector), "hidden"))
				click(app, window, std::string("#mixer-layout-pane [setup-section=") + hidden + "]");
		}
		app.ui().key(window, "Escape");
		const auto control = [&](const char* field)
		{ return strip(source.channel) + " [param=\"sends.16." + field + "\"]"; };
		const auto openMenu = [&](const char* field)
		{
			const bool pre = channelJson(app, source.channel).at("sends")[15].at("preFader").get<bool>();
			REQUIRE(app.waitUntil(
				[&] { return element(app, window, control("preFader")).at("attributes").contains("checked") == pre; }));
			// Automation scrolls the last send into view, including in the shorter project lower zone.
			app.ui().click(window, {control(field), 0, std::nullopt}, ui::MouseButton::Right, 1, {});
			INFO(test::readText(logFile));
			REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-send-slot-menu.open").size() == 1; }));
		};
		const auto send = [&] { return channelJson(app, source.channel).at("sends")[15]; };
		const auto history = [&] { return app.call("history.get").at("position").get<int64_t>(); };
		openMenu("destination");
		CHECK(element(app, window, "#mixer-send-position").at("text") == "Move to Pre-Fader");
		// The named position stays explicit when another client changes the send while the menu is open.
		app.call("channel.set", {{"channel", source.channel}, {"sends", {{{"send", 16}, {"preFader", true}}}}});
		REQUIRE(app.waitUntil(
			[&] { return element(app, window, control("preFader")).at("attributes").contains("checked"); }));
		const int64_t before = history();
		click(app, window, "#mixer-send-position");
		CHECK(history() == before);
		CHECK(send().at("preFader") == true);
		app.call("history.undo");
		REQUIRE(app.waitUntil([&] { return send().at("preFader") == false; }));
		openMenu("on");
		click(app, window, "#mixer-send-position");
		REQUIRE(app.waitUntil([&] { return send().at("preFader") == true; }));
		CHECK(send().at("on") == false);
		openMenu("preFader");
		CHECK(element(app, window, "#mixer-send-position").at("text") == "Move to Post-Fader");
		click(app, window, "#mixer-send-position");
		REQUIRE(app.waitUntil([&] { return send().at("preFader") == false; }));
		app.call("history.undo");
		CHECK(send().at("preFader") == true);
		app.call("history.undo");
		CHECK(channelJson(app, source.channel).at("sends") == original);
		openMenu("level");
		click(app, window, "#mixer-send-add-effect");
		REQUIRE(app.waitUntil([&] { return elements(app, window, "#add-track-dialog").size() == 1; }));
		click(app, window, "#add-track-confirm");
		REQUIRE(app.waitUntil([&] { return send().at("destination") != effect.channel; }));
		CHECK(send().at("destination") != 0);
		CHECK(send().at("on") == true);
		CHECK(channelJson(app, source.channel).at("sends")[0] == original[0]);
		CHECK(channelJson(app, other.channel).at("sends")[15].at("destination") == 0);
		const std::string added = std::to_string(send().at("destination").get<uint64_t>());
		REQUIRE(app.waitUntil(
			[&] { return element(app, window, control("destination")).at("attributes").value("value", "") == added; }));
		app.call("history.undo");
		CHECK(channelJson(app, source.channel).at("sends") == original);
		REQUIRE(app.waitUntil(
			[&]
			{
				return element(app, window, control("destination")).at("attributes").value("value", "") ==
					std::to_string(effect.channel);
			}));
		if (view == "project")
		{
			// A reset can reuse the same channel ids and keep the same strip list. The old menu must not edit it.
			openMenu("destination");
			app.call("project.new");
			const Added replacement = addTrack(app, "audio", "Source");
			addTrack(app, "audio", "Other");
			addTrack(app, "effect", "Existing Effect");
			REQUIRE(replacement.channel == source.channel);
			REQUIRE(app.waitUntil([&]
				{ return element(app, window, control("destination")).at("attributes").value("value", "") == "0"; }));
			const int64_t reset = history();
			click(app, window, "#mixer-send-position");
			CHECK(history() == reset);
			CHECK(send().at("preFader") == false);
			app.call("mixer.set", {{"mixer", "lower"}, {"channelWidth", 5}});
			REQUIRE(app.waitUntil(
				[&]
				{
					return element(app, window, ".mixer-channels").at("attributes").value("channel-width", "") == "5";
				}));
		}
		openMenu("destination");
		app.call("track.remove", {{"track", source.track}});
		REQUIRE(app.waitUntil([&] { return elements(app, window, strip(source.channel)).empty(); }));
		const int64_t removed = history();
		click(app, window, "#mixer-send-position");
		CHECK(history() == removed);
		CHECK(channelJson(app, other.channel).at("sends")[15].at("preFader") == false);
		if (window)
		{
			if (view == "floating")
			{
				click(app, window, "#dock");
				REQUIRE(app.waitUntil([&] { return app.appUi().docking().windowOf("mixer") == nullptr; }));
			}
			else
			{
				REQUIRE(
					app.waitUntil([&] { return !elements(app, std::nullopt, ".mixer-channel[type=audio]").empty(); }));
				app.shell().close(*window);
			}
			app.call("project.new");
			REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, ".mixer-channel[type=audio]").empty(); }));
		}
		logging::flush();
		const std::string log = test::readText(logFile);
		INFO(log);
		CHECK(log.find("XML parse error") == std::string::npos);
		CHECK(log.find("mismatched") == std::string::npos);
		CHECK(log.find("error   RmlUi:") == std::string::npos);
	}
}

TEST_CASE("mixer send context menus in the lower zone set positions and add effects to their own send", "[ui]")
{
	checkSendMenus("project");
}

TEST_CASE("mixer send context menus in the mixer window set positions and add effects to their own send", "[ui]")
{
	checkSendMenus("mixer");
}

TEST_CASE("mixer send context menus in channel settings set positions and add effects to their own send", "[ui]")
{
	checkSendMenus("settings");
}

TEST_CASE("mixer send context menus in a floating mixer set positions and add effects to their own send", "[ui]")
{
	checkSendMenus("floating");
}

TEST_CASE("a floating mixer keeps its owning window's section setup across reload and redocking", "[ui]")
{
	const int height = GENERATE(600, 684);
	CAPTURE(height);
	test::UiApp app({1024, height});
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	const Added source = addTrack(app, "audio", "Source");
	ui::Docking& docking = app.appUi().docking();
	const int64_t history = app.call("history.get").at("position").get<int64_t>();
	docking.open("mixer");
	docking.setSize("project", "lower", height - 160);
	const std::string sends = strip(source.channel) + " [section=sends]";
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, sends).size() == 1; }));
	const ui::WindowId separate = openMixer(app, 1);
	app.shell().setBounds(separate, {0, 0, 1024, height});
	REQUIRE(app.waitUntil([&] { return elements(app, separate, sends).size() == 1; }));
	CHECK(has(element(app, separate, sends), "hidden"));
	docking.setFloating("mixer", true);
	const ui::Window* detached = docking.windowOf("mixer");
	REQUIRE(detached != nullptr);
	Window window = detached->id();
	app.shell().setBounds(*window, {0, 0, 1024, height});
	// The floating mixer builds its strips once the engine answers its project request.
	REQUIRE(app.waitUntil([&] { return elements(app, window, sends).size() == 1; }));
	app.ui().screenshot(window, {});
	const std::string pane = "#mixer-layout-pane ";
	click(app, window, "#mixer-layout");
	REQUIRE(elements(app, window, pane + "[setup-section=sends]").size() == 1);
	CHECK(has(element(app, window, sends), "hidden"));
	click(app, window, pane + "[setup-all=channel]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, sends), "hidden"); }));
	CHECK(element(app, window, pane + "[setup-section=sends]").at("attributes").contains("checked"));
	CHECK(has(element(app, separate, sends), "hidden"));
	click(app, window, pane + "[setup-reset=channel]");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, sends), "hidden"); }));
	click(app, window, pane + "[setup-section=sends]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, sends), "hidden"); }));
	std::vector<std::string> wanted = docking.sections("project", "channel");
	const auto send = std::find(wanted.begin(), wanted.end(), "sends");
	REQUIRE(send != wanted.end());
	REQUIRE(send != wanted.begin());
	std::iter_swap(send, send - 1);
	app.ui().key(window, "Alt+Up");
	REQUIRE(app.waitUntil([&] { return docking.sections("project", "channel") == wanted; }));
	const auto sectionOrder = [&](uint64_t channel)
	{
		std::vector<std::string> names;
		for (const Json& section : elements(app, window, strip(channel) + " > [section]"))
			names.push_back(section.at("attributes").at("section").get<std::string>());
		return names;
	};
	CHECK(sectionOrder(source.channel) == wanted);
	click(app, window, pane + "[setup-preset-save=channel]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#setup-preset-dialog").size() == 1; }));
	CHECK(elements(app, std::nullopt, "#setup-preset-dialog").empty());
	CHECK(elements(app, separate, "#setup-preset-dialog").empty());
	click(app, window, "#setup-preset-name");
	app.ui().text(window, "Send View");
	click(app, window, "#setup-preset-ok");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#setup-preset-dialog").empty(); }));
	if (!has(element(app, window, "#mixer-layout-pane"), "open"))
		click(app, window, "#mixer-layout");
	click(app, window, pane + "[setup-reset=channel]");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, sends), "hidden"); }));
	const std::string preset = pane + "[setup-presets=channel] [setup-preset=\"Send View\"]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, preset).size() == 1; }));
	click(app, window, preset);
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, sends), "hidden"); }));
	CHECK(sectionOrder(source.channel) == wanted);
	CHECK(has(element(app, separate, sends), "hidden"));
	app.ui().key(window, "Escape");
	const Added next = addTrack(app, "audio", "Next");
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(next.channel)).size() == 1; }));
	CHECK(sectionOrder(next.channel) == wanted);
	CHECK(!has(element(app, window, strip(next.channel) + " [section=sends]"), "hidden"));
	CHECK(elements(app, window, pane + "[setup-section=sends]").size() == 1);

	// The native component and the generic host both rebuild on live reload, including in Release tests.
	const Rml::Element* content = findElement(app, window, "#panel-content");
	REQUIRE(content != nullptr);
	Rml::ElementDocument* previous = content->GetOwnerDocument();
	REQUIRE(previous != nullptr);
	Rml::ElementDocument* loaded = detached->context().LoadDocument(
		(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "ui" / "panel-window.rml").generic_u8string());
	REQUIRE(loaded != nullptr);
	previous->DispatchEvent(ui::g_documentReloadEvent, {{"document", Rml::Variant(static_cast<void*>(loaded))}});
	loaded->Show();
	previous->Close();
	app.ui().screenshot(window, {});
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(source.channel)).size() == 1; }));
	CHECK(sectionOrder(source.channel) == wanted);
	CHECK(elements(app, window, "#mixer-send-slot-menu").size() == 1);
	CHECK(elements(app, window, pane + "[setup-section=sends]").size() == 1);
	CHECK(!has(element(app, window, sends), "hidden"));
	click(app, window, "#dock");
	REQUIRE(app.waitUntil([&] { return docking.windowOf("mixer") == nullptr; }));
	window.reset();
	REQUIRE(app.waitUntil([&] { return elements(app, window, sends).size() == 1; }));
	CHECK(sectionOrder(source.channel) == wanted);
	CHECK(!has(element(app, window, sends), "hidden"));
	CHECK(has(element(app, separate, sends), "hidden"));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json saved = app.call("settings.get", {{"key", "ui.layout"}}).at("value");
			return saved.at("windows").at("project").at("sections").at("channel").at("order") == wanted;
		}));
	CHECK(app.call("history.get").at("position") == history + 1); // only adding Next changed the project
}

TEST_CASE("a mixer window opens with F3 and follows the track list live", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added keys = addTrack(app, "midi", "Keys");
	const uint64_t input = bus(app, "input");
	const uint64_t output = bus(app, "output");

	// F3 and Studio > Mixer (reference manual p. 437).
	CHECK(elements(app, std::nullopt, "#studio-menu menuitem[command=\"window.mixer\"]").size() == 1);
	CHECK(app.keys().keysFor("window.mixer") == std::vector<std::string>{"F3"});
	app.ui().key(std::nullopt, "F3");
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const Window window = app.appUi().mixerWindow(1);
	REQUIRE(app.waitUntil(
		[&] { return strips(app, window) == std::vector<uint64_t>{input, guitar.channel, keys.channel, output}; }));
	CHECK(element(app, window, strip(guitar.channel) + " .mixer-channel-name").at("text") == "Guitar");
	CHECK(element(app, window, strip(guitar.channel)).at("attributes").at("type") == "audio");
	CHECK(element(app, window, strip(keys.channel)).at("attributes").at("type") == "midi");
	// MIDI channels have mute and solo but no fader; busses have faders and no channel state buttons, only R and W
	// (#2339).
	CHECK(elements(app, window, strip(keys.channel) + " fader").empty());
	CHECK(elements(app, window, strip(keys.channel) + " button[control=mute]").size() == 1);
	for (const uint64_t id : {input, output})
	{
		CHECK(elements(app, window, strip(id) + " fader").size() == 1);
		CHECK(elements(app, window, strip(id) + " .mixer-fader button[control]").size() == 2);
		CHECK(elements(app, window, strip(id) + " button[control=read]").size() == 1);
		CHECK(elements(app, window, strip(id) + " button[control=write]").size() == 1);
	}

	// Tracks that come, change, move and go show at once, whichever client changes them.
	const Added group = addTrack(app, "group", "Drums Bus");
	REQUIRE(app.waitUntil(
		[&]
		{
			return strips(app, window) ==
				std::vector<uint64_t>{input, guitar.channel, keys.channel, group.channel, output};
		}));
	app.call("track.set", {{"track", guitar.track}, {"name", "Lead Guitar"}});
	REQUIRE(app.waitUntil([&]
		{ return element(app, window, strip(guitar.channel) + " .mixer-channel-name").at("text") == "Lead Guitar"; }));
	app.call("track.move", {{"track", group.track}, {"parent", 0}, {"index", 0}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return strips(app, window) ==
				std::vector<uint64_t>{input, group.channel, guitar.channel, keys.channel, output};
		}));
	app.call("track.remove", {{"track", keys.track}});
	REQUIRE(app.waitUntil(
		[&] { return strips(app, window) == std::vector<uint64_t>{input, group.channel, guitar.channel, output}; }));

	// The fader and the buttons send channel.set, and show the engine's values.
	app.call("channel.set", {{"channel", guitar.channel}, {"volume", -6.0}});
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, strip(guitar.channel) + " .mixer-volume").at("text") == "-6.0"; }));
	CHECK(element(app, window, strip(guitar.channel) + " fader").at("attributes").at("value") == "-6");
	app.ui().drag(window, {strip(guitar.channel) + " .fader-cap", 0, std::nullopt},
		{strip(guitar.channel) + " .mixer-volume", 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("volume").get<double>() < -30.0; }));
	// The drag is one undo step.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("volume") == -6.0; }));
	click(app, window, strip(guitar.channel) + " button[control=mute]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("mute") == true; }));
	REQUIRE(app.waitUntil(
		[&] { return has(element(app, window, strip(guitar.channel) + " button[control=mute]"), "checked"); }));
	app.call("channel.set", {{"channel", guitar.channel}, {"solo", true}});
	REQUIRE(app.waitUntil(
		[&] { return has(element(app, window, strip(guitar.channel) + " button[control=solo]"), "checked"); }));

	// F3 again closes it.
	app.ui().key(window, "F3");
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) == nullptr; }));
	CHECK(app.shell().find(*window) == nullptr);
}

// #2339: a bus strip's R and W buttons, for the lanes of its section parameters.
TEST_CASE("bus strips switch and show their lanes' read and the bus's write", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 2; }));
	const std::string read = strip(output) + " button[control=read]";
	const std::string write = strip(output) + " button[control=write]";
	const auto shows = [&app, window](const std::string& selector, const char* state)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && has(found.at(0), state);
	};
	const auto busLanes = [&app, output] { return app.call("automationLane.list", {{"bus", output}}).at("lanes"); };
	const auto writes = [&app, output]
	{
		const Json project = app.call("project.get");
		for (const Json& each : project.at("busses"))
			if (each.at("id") == output)
				return each.value("writeAutomation", false);
		return false;
	};
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, window, read).size() == 1 &&
				elements(app, window, read).at(0).at("attributes").contains("disabled");
		}));

	// Read switches the bus's lanes in one undo step.
	app.call(
		"automationLane.add", {{"bus", output}, {"target", {{"type", "strip"}, {"parameter", 0}}}, {"read", false}});
	app.call(
		"automationLane.add", {{"bus", output}, {"target", {{"type", "strip"}, {"parameter", 1}}}, {"read", false}});
	REQUIRE(app.waitUntil([&] { return !elements(app, window, read).at(0).at("attributes").contains("disabled"); }));
	click(app, window, read);
	REQUIRE(app.waitUntil([&] { return busLanes().at(0).at("read") == true && busLanes().at(1).at("read") == true; }));
	REQUIRE(app.waitUntil([&] { return shows(read, "checked"); }));
	app.call("history.undo");
	REQUIRE(
		app.waitUntil([&] { return busLanes().at(0).at("read") == false && busLanes().at(1).at("read") == false; }));
	REQUIRE(app.waitUntil([&] { return !shows(read, "checked"); }));

	// W switches the bus's write enable, which turns reading on for its lanes.
	click(app, window, write);
	REQUIRE(app.waitUntil([&] { return writes(); }));
	REQUIRE(app.waitUntil([&] { return shows(write, "checked") && shows(read, "checked"); }));
	CHECK(busLanes().at(0).at("read") == true);

	// A change of a section parameter during playback writes a pass, and a click on W punches it out.
	app.call("transport.play");
	app.call("bus.set", {{"bus", output}, {"pre", {{"gain", 3.0}}}});
	REQUIRE(app.waitUntil([&] { return shows(write, "writing"); }));
	click(app, window, write);
	REQUIRE(app.waitUntil([&] { return !shows(write, "writing"); }));
	CHECK(shows(write, "checked"));
	CHECK(writes());
	app.call("transport.stop");

	// Not writing, a click turns the bus's writing off; another client's change shows too.
	click(app, window, write);
	REQUIRE(app.waitUntil([&] { return !writes(); }));
	REQUIRE(app.waitUntil([&] { return !shows(write, "checked"); }));
	app.call("bus.set", {{"bus", output}, {"writeAutomation", true}});
	REQUIRE(app.waitUntil([&] { return shows(write, "checked"); }));
}

// #122: the mixer's R and W buttons, from track.set's writeAutomation, the lanes' read flags and
// automation.writing, with the writing colors (reference manual pp. 870-871).
TEST_CASE("mixer strips switch and show their track's automation read and write, and its write status", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added audio = addTrack(app, "audio", "Guitar");
	const Added midi = addTrack(app, "midi", "Keys");
	const uint64_t input = bus(app, "input");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil(
		[&] { return strips(app, window) == std::vector<uint64_t>{input, audio.channel, midi.channel, output}; }));
	const std::string read = strip(audio.channel) + " button[control=read]";
	const std::string write = strip(audio.channel) + " button[control=write]";
	const auto shows = [&app, window](const std::string& selector, const char* state)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && has(found.at(0), state);
	};
	const auto disabled = [&app, window](const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && found.at(0).at("attributes").contains("disabled");
	};
	// Busses have R and W without trim (#2339); track channels do, and R is disabled without lanes.
	CHECK(elements(app, window, strip(input) + " button[control=read]").size() == 1);
	CHECK(elements(app, window, strip(output) + " button[control=write]").size() == 1);
	CHECK(elements(app, window, strip(output) + " button[control=trim]").empty());
	CHECK(elements(app, window, strip(midi.channel) + " button[control=read]").size() == 1);
	CHECK(elements(app, window, strip(midi.channel) + " button[control=write]").size() == 1);
	CHECK(disabled(read));
	CHECK(!shows(read, "checked"));
	CHECK(!disabled(write));
	CHECK(!shows(write, "checked"));

	// Read switches the track's lanes in one undo step.
	const Json volume =
		app.call("automationLane.add", {{"track", audio.track}, {"target", {{"type", "volume"}}}, {"read", false}})
			.at("lane")
			.at("id");
	const Json pan =
		app.call("automationLane.add", {{"track", audio.track}, {"target", {{"type", "pan"}}}, {"read", false}})
			.at("lane")
			.at("id");
	REQUIRE(app.waitUntil([&] { return !disabled(read) && !shows(read, "checked"); }));
	click(app, window, read);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json lanes = app.call("automationLane.list", {{"track", audio.track}}).at("lanes");
			return lanes.at(0).at("read") == true && lanes.at(1).at("read") == true;
		}));
	REQUIRE(app.waitUntil([&] { return shows(read, "checked"); }));
	app.call("history.undo");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json lanes = app.call("automationLane.list", {{"track", audio.track}}).at("lanes");
			return lanes.at(0).at("read") == false && lanes.at(1).at("read") == false;
		}));
	REQUIRE(app.waitUntil([&] { return !shows(read, "checked"); }));
	click(app, window, read);
	REQUIRE(app.waitUntil([&] { return app.call("automation.get").at("writingLanes").empty(); }));

	// Enabling W turns reading on for the existing lanes (reference manual p. 871) and shows enabled.
	app.call("automationLane.set", {{"lane", pan}, {"read", false}});
	REQUIRE(app.waitUntil([&] { return !shows(read, "checked"); }));
	click(app, window, write);
	REQUIRE(app.waitUntil([&] { return projectTrack(app, audio.track).at("writeAutomation") == true; }));
	REQUIRE(app.waitUntil([&] { return shows(write, "checked") && shows(read, "checked"); }));
	CHECK(app.call("automationLane.list", {{"track", audio.track}}).at("lanes").at(0).at("read") == true);
	CHECK(app.call("automationLane.list", {{"track", audio.track}}).at("lanes").at(1).at("read") == true);
	CHECK(!shows(write, "writing"));

	// A fader move during playback writes a pass through the track's lanes: writing, not only plugin parameters.
	app.call("transport.play");
	app.call("channel.set", {{"channel", audio.channel}, {"volume", -6.0}});
	REQUIRE(app.waitUntil([&] { return shows(write, "writing"); }));
	CHECK(!shows(write, "writing-plugin"));
	// A click while it writes punches the pass out and leaves W enabled (reference manual pp. 872, 885).
	click(app, window, write);
	REQUIRE(app.waitUntil([&] { return !shows(write, "writing"); }));
	CHECK(shows(write, "checked"));
	CHECK(projectTrack(app, audio.track).at("writeAutomation") == true);
	app.call("channel.set", {{"channel", audio.channel}, {"volume", -3.0}});
	REQUIRE(app.waitUntil([&] { return shows(write, "writing"); }));
	app.call("transport.stop");
	REQUIRE(app.waitUntil([&] { return !shows(write, "writing"); }));

	// Writing only plugin parameters shows the inverted writing color (reference manual p. 871).
	const Json slot =
		app.call("plugin.insert", {{"channel", audio.channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	app.call("transport.play");
	app.call("parameter.set",
		{{"channel", audio.channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}},
			{"value", -3.0}});
	REQUIRE(app.waitUntil([&] { return shows(write, "writing-plugin"); }));
	CHECK(shows(write, "writing"));
	app.call("channel.set", {{"channel", audio.channel}, {"volume", -6.0}});
	REQUIRE(app.waitUntil([&] { return !shows(write, "writing-plugin"); }));
	CHECK(shows(write, "writing"));
	app.call("transport.stop");
	REQUIRE(app.waitUntil([&] { return !shows(write, "writing"); }));

	// Not writing, a click turns track writing off, which punches nothing out and leaves reading as it was.
	click(app, window, write);
	REQUIRE(app.waitUntil([&] { return projectTrack(app, audio.track).at("writeAutomation") == false; }));
	REQUIRE(app.waitUntil([&] { return !shows(write, "checked") && !shows(write, "writing"); }));
	CHECK(shows(read, "checked"));
	// Another client's changes show too.
	app.call("track.set", {{"track", audio.track}, {"writeAutomation", true}});
	REQUIRE(app.waitUntil([&] { return shows(write, "checked"); }));
	app.call("automationLane.set", {{"lane", volume}, {"read", false}});
	REQUIRE(app.waitUntil([&] { return !shows(read, "checked"); }));
	app.call("automationLane.set", {{"lane", volume}, {"read", true}});
	REQUIRE(app.waitUntil([&] { return shows(read, "checked"); }));
}

// #122: the mixer's Trim Automation button follows track.set's trimAutomation. Off by default, the strip keeps
// its Read and Write Automation buttons, and the view setting mixer.showTrimAutomation shows it beside them.
TEST_CASE("the mixer's Trim Automation button switches a track's trim mode", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added audio = addTrack(app, "audio", "Guitar");
	const Added midi = addTrack(app, "midi", "Keys");
	const uint64_t input = bus(app, "input");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil(
		[&] { return strips(app, window) == std::vector<uint64_t>{input, audio.channel, midi.channel, output}; }));
	const std::string trim = strip(audio.channel) + " button[control=trim]";
	const auto hidden = [&](const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && has(found.at(0), "hidden");
	};
	const auto shows = [&](const std::string& selector, const char* state)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && has(found.at(0), state);
	};
	CHECK(app.call("settings.get", {{"key", "mixer.showTrimAutomation"}}).at("value") == false);
	REQUIRE(app.waitUntil([&] { return elements(app, window, trim).size() == 1; }));
	CHECK(hidden(trim));
	CHECK(elements(app, window, strip(input) + " button[control=trim]").empty());
	CHECK(elements(app, window, strip(output) + " button[control=trim]").empty());

	// Set up Window Layout shows the button, as the view setting does.
	click(app, window, "#mixer-layout");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#mixer-layout-pane [trim-toggle]").size() == 1; }));
	click(app, window, "#mixer-layout-pane [trim-toggle]");
	REQUIRE(app.waitUntil(
		[&] { return app.call("settings.get", {{"key", "mixer.showTrimAutomation"}}).at("value") == true; }));
	REQUIRE(app.waitUntil([&] { return !hidden(trim) && !hidden(strip(midi.channel) + " button[control=trim]"); }));
	app.ui().key(window, "Escape");

	// A click switches track.set's trimAutomation, and the button follows the engine's state.
	CHECK(!shows(trim, "checked"));
	click(app, window, trim);
	REQUIRE(app.waitUntil([&] { return projectTrack(app, audio.track).at("trimAutomation") == true; }));
	REQUIRE(app.waitUntil([&] { return shows(trim, "checked"); }));
	click(app, window, trim);
	REQUIRE(app.waitUntil([&] { return projectTrack(app, audio.track).at("trimAutomation") == false; }));
	REQUIRE(app.waitUntil([&] { return !shows(trim, "checked"); }));
	app.call("track.set", {{"track", audio.track}, {"trimAutomation", true}});
	REQUIRE(app.waitUntil([&] { return shows(trim, "checked"); }));
	app.call("settings.set", {{"key", "mixer.showTrimAutomation"}, {"value", false}});
	REQUIRE(app.waitUntil([&] { return hidden(trim); }));
}

TEST_CASE("the mixer's automation buttons have translated tooltips in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const Added audio = addTrack(app, "audio", "Guitar");
	const Window window = openMixer(app, 1);
	const std::string read = strip(audio.channel) + " button[control=read]";
	const std::string write = strip(audio.channel) + " button[control=write]";
	const std::string trim = strip(audio.channel) + " button[control=trim]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, read).size() == 1; }));
	app.call("settings.set", {{"key", "mixer.showTrimAutomation"}, {"value", true}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, trim);
			return found.size() == 1 && !has(found.at(0), "hidden");
		}));
	for (const std::string& selector : {read, write, trim})
	{
		INFO(selector);
		const Json found = elements(app, window, selector);
		REQUIRE(found.size() == 1);
		CHECK(test::translatedTree(found.at(0)));
	}
}

TEST_CASE("a channel strip's name shows its track's color, which the style sheets don't know", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}, {"color", "#204060"}});
	const auto track = added.at("track").at("id").get<uint64_t>();
	const auto channel = added.at("channel").at("id").get<uint64_t>();
	const Added keys = addTrack(app, "midi", "Keys");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	const std::string guitar = strip(channel) + " .mixer-channel-name";
	REQUIRE(app.waitUntil([&] { return elements(app, window, guitar).size() == 1; }));

	// The track's color is user data: code sets it as the name's background color (reference manual p. 1621), and
	// the classes tell the style sheets that a color shows and whether it's bright, for the text over it.
	CHECK(element(app, window, guitar).at("attributes").at("color") == "#204060");
	CHECK(has(element(app, window, guitar), "colored"));
	CHECK(!has(element(app, window, guitar), "bright"));
	Rml::Element* name = findElement(app, window, guitar);
	REQUIRE(name != nullptr);
	REQUIRE(name->GetLocalProperty("background-color") != nullptr);
	CHECK(name->GetLocalProperty("background-color")->Get<Rml::Colourb>() == Rml::Colourb(0x20, 0x40, 0x60, 255));

	// Tracks without a color and busses show the theme's.
	for (const uint64_t other : {keys.channel, output})
	{
		const std::string selector = strip(other) + " .mixer-channel-name";
		CHECK(!has(element(app, window, selector), "colored"));
		Rml::Element* plain = findElement(app, window, selector);
		REQUIRE(plain != nullptr);
		CHECK(plain->GetLocalProperty("background-color") == nullptr);
	}

	// The strip follows the track's color, whichever client changes it.
	app.call("track.set", {{"track", track}, {"color", "#f0e060"}});
	REQUIRE(app.waitUntil([&] { return element(app, window, guitar).at("attributes").at("color") == "#f0e060"; }));
	CHECK(has(element(app, window, guitar), "bright"));
	name = findElement(app, window, guitar);
	REQUIRE(name != nullptr);
	REQUIRE(name->GetLocalProperty("background-color") != nullptr);
	CHECK(name->GetLocalProperty("background-color")->Get<Rml::Colourb>() == Rml::Colourb(0xf0, 0xe0, 0x60, 255));
	app.call("track.set", {{"track", keys.track}, {"color", "#e12ad8"}});
	REQUIRE(app.waitUntil(
		[&] { return has(element(app, window, strip(keys.channel) + " .mixer-channel-name"), "colored"); }));
	// Bright from where black text has more contrast than white text (between #757575 and #767676), also in upper-case
	// digits, which track.set takes.
	for (const auto& [color, bright] :
		std::vector<std::pair<std::string, bool>>{{"#757575", false}, {"#767676", true}, {"#F0E060", true}})
	{
		INFO(color);
		const std::string shown = color;
		app.call("track.set", {{"track", track}, {"color", color}});
		REQUIRE(app.waitUntil([&] { return element(app, window, guitar).at("attributes").at("color") == shown; }));
		CHECK(has(element(app, window, guitar), "bright") == bright);
	}

	// Back to the default color: the theme's again.
	app.call("track.set", {{"track", track}, {"color", nullptr}});
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, guitar), "colored"); }));
	CHECK(!element(app, window, guitar).value("attributes", Json::object()).contains("color"));
	CHECK(!has(element(app, window, guitar), "bright"));
	name = findElement(app, window, guitar);
	REQUIRE(name != nullptr);
	CHECK(name->GetLocalProperty("background-color") == nullptr);
}

TEST_CASE("Mixer Channels tints channel strips in their tracks' colors at the Color Strength", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}, {"color", "#204060"}});
	const auto channel = added.at("channel").at("id").get<uint64_t>();
	const Added keys = addTrack(app, "midi", "Keys");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(channel)).size() == 1; }));
	// The background-color code gives the strip, the track's color with the strength as its alpha, or none: the
	// theme's.
	const auto tint = [&](uint64_t id) -> std::optional<Rml::Colourb>
	{
		Rml::Element* found = findElement(app, window, strip(id));
		if (found == nullptr)
			return std::nullopt;
		const Rml::PropertyMap& own = found->GetLocalStyleProperties();
		const auto color = own.find(Rml::PropertyId::BackgroundColor);
		return color != own.end() ? std::optional(color->second.Get<Rml::Colourb>()) : std::nullopt;
	};
	const auto tinted = [&](uint64_t id, int alpha)
	{
		return app.waitUntil([&] { return tint(id) == Rml::Colourb(0x20, 0x40, 0x60, static_cast<Rml::byte>(alpha)); });
	};

	// Off at first (reference manual pp. 1621-1622): the theme's look.
	CHECK(!tint(channel).has_value());
	app.call("settings.set", {{"key", "ui.colorizeMixerChannels"}, {"value", true}});
	REQUIRE(tinted(channel, 128)); // the default strength, 50 %
	// Tracks without a color and busses keep the theme's.
	CHECK(!tint(keys.channel).has_value());
	CHECK(!tint(output).has_value());
	app.call("settings.set", {{"key", "ui.colorStrength"}, {"value", 100}});
	REQUIRE(tinted(channel, 255));

	// A selected channel shows the theme's gray, unless Show Color for Selected Channel is on: then its color is
	// stronger by the Selection Brightness, halfway to opaque at 50 % from a strength of 50 %.
	app.call("settings.set", {{"key", "ui.colorStrength"}, {"value", 50}});
	REQUIRE(tinted(channel, 128));
	click(app, window, strip(channel) + " .mixer-channel-name");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, strip(channel)), "selected"); }));
	REQUIRE(app.waitUntil([&] { return !tint(channel).has_value(); }));
	app.call("settings.set", {{"key", "ui.showSelectedChannelColor"}, {"value", true}});
	REQUIRE(tinted(channel, 191));
	app.call("settings.set", {{"key", "ui.selectionBrightness"}, {"value", 100}});
	REQUIRE(tinted(channel, 255));
	click(app, window, strip(keys.channel) + " .mixer-channel-name");
	REQUIRE(tinted(channel, 128));

	// The tint follows the track's color, and goes with it.
	app.call("track.set", {{"track", added.at("track").at("id")}, {"color", nullptr}});
	REQUIRE(app.waitUntil([&] { return !tint(channel).has_value(); }));
	app.call("track.set", {{"track", added.at("track").at("id")}, {"color", "#204060"}});
	REQUIRE(tinted(channel, 128));
	app.call("settings.set", {{"key", "ui.colorizeMixerChannels"}, {"value", false}});
	REQUIRE(app.waitUntil([&] { return !tint(channel).has_value(); }));
}

TEST_CASE("a track color that isn't #rrggbb counts as no color on the track's mixer strip", "[unit]")
{
	// A project file's GNUbase entry is loaded without checking its colors; track.set and track.add take #rrggbb only.
	Json channels = Json::array();
	Json tracks = Json::array();
	uint64_t id = 0;
	for (const char* color : {"red", "#12345", "#12345g", "#1234567", "#F0E060", "#204060"})
	{
		++id;
		channels.push_back({{"id", id}, {"format", "stereo"}});
		tracks.push_back({{"id", 100 + id}, {"channel", id}, {"type", "audio"}, {"name", color}, {"color", color}});
	}
	const Json project = {{"busses", Json::array()}, {"channels", channels}, {"tracks", tracks}};
	const std::vector<ui::MixerChannel> shown = ui::mixerChannels(project);
	REQUIRE(shown.size() == 6);
	for (size_t i = 0; i < 4; ++i)
	{
		INFO(shown.at(i).name);
		CHECK(shown.at(i).color.empty());
	}
	CHECK(shown.at(4).color == "#F0E060");
	CHECK(shown.at(5).color == "#204060");
}

TEST_CASE("a surround channel's meters give way in a wide strip, not its fader and scales", "[ui]")
{
	// #3365: the bars are 8 dp wide in wide strips, more than a strip has room for with six, eight or twelve of them.
	test::UiApp app({1400, 800});
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("mixer");
	// Before the format converter that makes the channel as narrow as the stereo main mix (#188).
	app.call("settings.set", {{"key", "meter.position"}, {"value", "postFader"}});
	const uint64_t channel = app.call("track.add", {{"type", "audio"}, {"name", "Surround"}, {"format", "5.1"}})
								 .at("channel")
								 .at("id")
								 .get<uint64_t>();
	const std::string root = "#lower-zone .mixer-channel[channel=" + std::to_string(channel) + "] ";
	const auto boxes = [&app, &root](const std::string& selector)
	{ return app.ui().dom(std::nullopt, root + selector, 0).at("elements"); };
	for (const auto& [format, step, bars] :
		std::vector<std::tuple<std::string, int, size_t>>{{"5.1", 3, 6}, {"7.1", 4, 8}, {"7.1.4", 5, 12}})
	{
		INFO(format << " at width " << step);
		app.call("channel.set", {{"channel", channel}, {"format", format}});
		app.call("mixer.set", {{"mixer", "lower"}, {"channelWidth", step}});
		app.call("transport.play");
		REQUIRE(app.waitUntil(
			[&, bars = bars]
			{
				app.call("audio.render", {{"frames", 4096}}); // the strip gets a bar per channel of the levels
				return boxes(".mixer-meter meter").size() == bars;
			}));
		app.call("transport.stop");
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(boxes(".mixer-level fader").at(0).at("box").at("width") == 24);
		CHECK(boxes(".mixer-fader-scale").at(0).at("box").at("width") == 13);
		CHECK(boxes(".mixer-meter-scale").at(0).at("box").at("width") == 13);
		const Json strip = app.ui().dom(std::nullopt, root, 0).at("elements").at(0).at("box");
		const Json last = boxes(".mixer-meter meter").back().at("box");
		CHECK(last.at("x").get<int>() + last.at("width").get<int>() <=
			strip.at("x").get<int>() + strip.at("width").get<int>());
		CHECK(last.at("width").get<int>() >= 1);
	}
}

TEST_CASE("the lower zone's mixer in the default theme looks as its golden image", "[ui]")
{
	test::UiApp app({1000, 680}); // CI's screens are 1024 pixels wide, and macOS opens windows at most 684 tall
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	// Strips with dark and bright track colors, one without, a group, and the busses; a muted and a soloed channel, and
	// a selected one, lit in the second accent and outlined in it (#1317).
	const Json guitar = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}, {"color", "#e12ad8"}});
	const Json vocals = app.call("track.add", {{"type", "audio"}, {"name", "Vocals"}, {"color", "#10dff2"}});
	const Added keys = addTrack(app, "midi", "Keys");
	app.call("track.add", {{"type", "group"}, {"name", "Drums"}, {"color", "#8248ef"}});
	app.call("channel.set", {{"channel", guitar.at("channel").at("id")}, {"mute", true}, {"volume", -6.0}});
	app.call("channel.set", {{"channel", vocals.at("channel").at("id")}, {"solo", true}, {"pan", -0.5}});
	app.ui().key(std::nullopt, "Alt+F3");
	REQUIRE(app.waitUntil([&] { return strips(app, std::nullopt, "#lower-zone").size() == 6; }));
	app.appUi().docking().setSize("project", "lower", 320); // tall enough for the whole strips
	REQUIRE(app.waitUntil(
		[&]
		{
			return has(
				element(app, std::nullopt,
					"#lower-zone " + strip(guitar.at("channel").at("id").get<uint64_t>()) + " button[control=mute]"),
				"checked");
		}));
	app.ui().click(std::nullopt, {"#lower-zone " + strip(keys.channel) + " .mixer-channel-name", 0, std::nullopt},
		ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&] { return has(element(app, std::nullopt, "#lower-zone " + strip(keys.channel)), "selected"); }));
	app.shell().step(std::chrono::milliseconds(0));

	// The strips only, from the first one's left edge to the last one's right edge, so that changes elsewhere in the
	// window or the zone, or its width, don't touch this image.
	const ui::Image window = app.screenshot("lower-zone-mixer-window", {1000, 680});
	const Json shown = elements(app, std::nullopt, "#lower-zone .mixer-channel");
	REQUIRE(shown.size() == 6);
	const Json first = shown.front().at("box");
	const Json end = shown.back().at("box");
	const int x = first.at("x").get<int>();
	const int y = first.at("y").get<int>();
	const int width = end.at("x").get<int>() + end.at("width").get<int>() - x;
	const int height = first.at("height").get<int>();
	REQUIRE(x >= 0);
	REQUIRE(y >= 0);
	REQUIRE(x + width <= window.width);
	REQUIRE(y + height <= window.height);
	ui::Image zone{width, height, {}};
	for (int row = y; row < y + height; ++row)
	{
		const auto begin = window.pixels.begin() + (((static_cast<std::ptrdiff_t>(row) * window.width) + x) * 4);
		zone.pixels.insert(zone.pixels.end(), begin, begin + (static_cast<std::ptrdiff_t>(width) * 4));
	}
	test::UiApp::checkGolden("lower-zone-mixer", zone);
}

TEST_CASE("each mixer window and the lower zone's mixer hide channels of their own", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added piano = addTrack(app, "instrument", "Piano");
	const uint64_t input = bus(app, "input");
	const uint64_t output = bus(app, "output");
	const std::vector<uint64_t> all = {input, guitar.channel, piano.channel, output};
	const Window first = openMixer(app, 1);
	const Window second = openMixer(app, 2);
	CHECK(first != second);
	REQUIRE(app.waitUntil([&] { return strips(app, first) == all && strips(app, second) == all; }));

	// The Visibility tab in the first window's left zone hides a channel there only (reference manual p. 442).
	app.appUi().docking().setVisible("mixer1", "left", true);
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return elements(app, first, ".mixer-visibility-item").size() == all.size(); }));
	CHECK(has(
		element(app, first, ".mixer-visibility-item[visibility=" + std::to_string(piano.channel) + "]"), "checked"));
	click(app, first, ".mixer-visibility-item[visibility=" + std::to_string(piano.channel) + "]");
	REQUIRE(app.waitUntil([&] { return strips(app, first) == std::vector<uint64_t>{input, guitar.channel, output}; }));
	CHECK(app.call("mixer.get", {{"mixer", "window1"}}).at("hidden") == Json{piano.channel});
	CHECK(!has(
		element(app, first, ".mixer-visibility-item[visibility=" + std::to_string(piano.channel) + "]"), "checked"));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(strips(app, second) == all);

	// The channel type filter (p. 454) hides every channel of a type; its button shows that one is hidden.
	CHECK(!has(element(app, second, "#mixer-filter"), "checked"));
	click(app, second, "#mixer-filter");
	click(app, second, "#mixer-filter-menu menuitem[channel-type=audio]");
	REQUIRE(app.waitUntil([&] { return strips(app, second) == std::vector<uint64_t>{input, piano.channel, output}; }));
	CHECK(app.call("mixer.get", {{"mixer", "window2"}}).at("hiddenTypes") == Json{"audio"});
	CHECK(has(element(app, second, "#mixer-filter"), "checked"));
	CHECK(!has(element(app, second, "#mixer-filter-menu menuitem[channel-type=audio]"), "checked"));
	app.call("mixer.set", {{"mixer", "window2"}, {"hiddenTypes", {"input", "output"}}});
	REQUIRE(app.waitUntil([&] { return strips(app, second) == std::vector<uint64_t>{guitar.channel, piano.channel}; }));

	// The visibility agents' Show All Channels (p. 456) shows the hidden channels again.
	click(app, first, "#mixer-agents");
	click(app, first, "#mixer-agents-menu menuitem[agent=showAll]");
	REQUIRE(app.waitUntil([&] { return strips(app, first) == all; }));
	// Undo Visibility Change (p. 457) takes it back, Redo Visibility Change does it again.
	click(app, first, "#mixer-agents");
	click(app, first, "#mixer-agents-menu menuitem[agent=undo]");
	REQUIRE(app.waitUntil([&] { return strips(app, first) == std::vector<uint64_t>{input, guitar.channel, output}; }));
	click(app, first, "#mixer-agents");
	click(app, first, "#mixer-agents-menu menuitem[agent=redo]");
	REQUIRE(app.waitUntil([&] { return strips(app, first) == all; }));

	// The lower zone's mixer (pp. 434-436): Alt+F3 and Studio > Mixer in Project Window show it, with a view of its
	// own; again hides the zone.
	CHECK(elements(app, std::nullopt, "#studio-menu menuitem[command=\"window.lowerZoneMixer\"]").size() == 1);
	// Opt+F3 on macOS.
	CHECK(
		app.keys().keysFor("window.lowerZoneMixer") == std::vector<std::string>{ui::keyName(ui::parseKeys("Alt+F3"))});
	app.ui().key(std::nullopt, "Alt+F3");
	REQUIRE(app.waitUntil([&] { return app.appUi().docking().showing("mixer"); }));
	REQUIRE(app.appUi().lowerZoneMixer() != nullptr);
	REQUIRE(app.waitUntil([&] { return strips(app, std::nullopt, "#lower-zone") == all; }));
	CHECK(elements(app, std::nullopt, "#lower-zone #mixer-left-zone")
			.empty()); // the project window's left zone isn't its
	app.call("mixer.set", {{"mixer", "lower"}, {"hidden", {output}}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return strips(app, std::nullopt, "#lower-zone") ==
				std::vector<uint64_t>{input, guitar.channel, piano.channel};
		}));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(strips(app, first) == all);
	app.ui().key(std::nullopt, "Alt+F3");
	REQUIRE(app.waitUntil([&] { return !app.appUi().docking().visible("project", "lower"); }));

	// A window the user closed lets go of its mixer: the ui::Mixer goes.
	app.shell().close(*second);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(2) == nullptr; }));
}

TEST_CASE(
	"window.lowerZoneMixer brings the lower zone mixer's window to the front when it is in one of its own", "[ui]")
{
	std::vector<ui::WindowId> raised;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Json commands = app.keys().commands();
	const auto command = std::find_if(commands.begin(), commands.end(),
		[](const Json& entry) { return entry.at("command") == "window.lowerZoneMixer"; });
	REQUIRE(command != commands.end());
	CHECK(command->at("description").get<std::string>().find("brings that window to the front") != std::string::npos);

	ui::Docking& docking = app.appUi().docking();
	docking.setFloating("mixer", true);
	const ui::Window* window = docking.windowOf("mixer");
	REQUIRE(window != nullptr);
	app.shell().onRaise([&raised](ui::WindowId id) { raised.push_back(id); });
	app.keys().run("window.lowerZoneMixer", Json::object(), app.main(), nullptr);
	CHECK(raised == std::vector<ui::WindowId>{window->id()});
	CHECK(docking.windowOf("mixer") == window);
}

TEST_CASE("a mixer window's Zones tab locks channels to the sides of its fader section", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added piano = addTrack(app, "instrument", "Piano");
	const uint64_t input = bus(app, "input");
	const uint64_t output = bus(app, "output");
	const std::vector<uint64_t> all = {input, guitar.channel, piano.channel, output};
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window) == all; }));

	// The Zones tab in the window's left zone (reference manual pp. 436-437, 443): a row per channel with a dot on
	// each side.
	ui::Docking& docking = app.appUi().docking();
	docking.setVisible("mixer1", "left", true);
	docking.showTab("mixer1Zones");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return elements(app, window, ".mixer-zone-item").size() == all.size(); }));
	const std::string leftDot = ".mixer-zone-dot[zone-lock=left][zone-channel=" + std::to_string(input) + "]";
	const std::string rightDot = ".mixer-zone-dot[zone-lock=right][zone-channel=" + std::to_string(input) + "]";
	CHECK(!has(element(app, window, leftDot), "checked"));

	// Locking the input bus to the left moves its strip there, out of the scrolling.
	click(app, window, leftDot);
	REQUIRE(
		app.waitUntil([&] { return app.call("mixer.get", {{"mixer", "window1"}}).at("lockedLeft") == Json{input}; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return strips(app, window, ".mixer-locked-zone[side=left]") == std::vector<uint64_t>{input} &&
				strips(app, window, ".mixer-channels") == std::vector<uint64_t>{guitar.channel, piano.channel, output};
		}));
	CHECK(has(element(app, window, leftDot), "checked"));

	// A locked channel is always shown, also while hidden (p. 443), and the lock is no visibility change to undo.
	app.call("mixer.set", {{"mixer", "window1"}, {"hidden", {input}}});
	REQUIRE(app.waitUntil([&] { return app.call("mixer.get", {{"mixer", "window1"}}).at("hidden").empty(); }));
	REQUIRE(app.waitUntil([&] { return strips(app, window, ".mixer-locked-zone[side=left]").size() == 1; }));
	app.call("mixer.set", {{"mixer", "window1"}, {"hidden", {guitar.channel}}});
	app.call("mixer.undoVisibility", {{"mixer", "window1"}});
	CHECK(app.call("mixer.get", {{"mixer", "window1"}}).at("lockedLeft") == Json{input});

	// Locking a channel to the right moves it there; a channel is on one side only.
	click(app, window, rightDot);
	REQUIRE(
		app.waitUntil([&] { return app.call("mixer.get", {{"mixer", "window1"}}).at("lockedRight") == Json{input}; }));
	CHECK(app.call("mixer.get", {{"mixer", "window1"}}).at("lockedLeft").empty());
	REQUIRE(app.waitUntil(
		[&]
		{
			return strips(app, window, ".mixer-locked-zone[side=right]") == std::vector<uint64_t>{input} &&
				strips(app, window, ".mixer-channels").size() == 3;
		}));

	// Taking the lock off puts the strip back into the scrolling part; the channel hidden meanwhile stays hidden,
	// and showing it again brings all four strips back in the mixer's order.
	click(app, window, rightDot);
	REQUIRE(app.waitUntil([&] { return app.call("mixer.get", {{"mixer", "window1"}}).at("lockedRight").empty(); }));
	REQUIRE(app.waitUntil(
		[&] { return strips(app, window) == std::vector<uint64_t>{guitar.channel, piano.channel, output}; }));
	app.call("mixer.set", {{"mixer", "window1"}, {"hidden", Json::array()}});
	REQUIRE(app.waitUntil([&] { return strips(app, window) == all; }));
}

TEST_CASE("a mixer window opened again still has its locked channels (#1880)", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added piano = addTrack(app, "audio", "Piano");
	const uint64_t input = bus(app, "input");
	const Window first = openMixer(app, 1);
	app.call("mixer.set", {{"mixer", "window1"}, {"lockedLeft", {input}}, {"lockedRight", {piano.channel}}});
	const auto locked = [&](Window window)
	{
		return strips(app, window, ".mixer-locked-zone[side=left]") == std::vector<uint64_t>{input} &&
			strips(app, window, ".mixer-locked-zone[side=right]") == std::vector<uint64_t>{piano.channel};
	};
	REQUIRE(app.waitUntil([&] { return locked(first); }));

	app.shell().close(*first);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) == nullptr; }));
	const Window second = openMixer(app, 1);
	CHECK(app.waitUntil([&] { return locked(second); }));

	// A channel that goes leaves the locks.
	app.call("track.remove", {{"track", piano.track}});
	CHECK(app.waitUntil(
		[&]
		{
			return strips(app, second, ".mixer-locked-zone[side=left]") == std::vector<uint64_t>{input} &&
				strips(app, second, ".mixer-locked-zone[side=right]").empty();
		}));
	CHECK(strips(app, second, ".mixer-channels") == std::vector<uint64_t>{guitar.channel, bus(app, "output")});
}

TEST_CASE("a mixer window's History tab lists the mixer parameter changes and undoes and redoes them", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; })); // the input bus, A, B, the output bus

	// Parameter changes in the mixer, and a track rename that is none.
	app.call("channel.set", {{"channel", a.channel}, {"volume", -6.0}});
	app.call("track.set", {{"track", b.track}, {"name", "B2"}});
	app.call("channel.set", {{"channel", a.channel}, {"pan", 0.5}});
	CHECK(app.call("history.get").at("position") == 5);

	// The History tab in the window's left zone (reference manual pp. 443-444, 450): the two parameter changes, not
	// the track rename.
	ui::Docking& docking = app.appUi().docking();
	docking.setVisible("mixer1", "left", true);
	docking.showTab("mixer1History");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return elements(app, window, ".mixer-history-step").size() == 2; }));
	for (const Json& row : elements(app, window, ".mixer-history-step"))
	{
		CHECK(row.at("text").get<std::string>().find("Change channel") != std::string::npos);
		CHECK(has(row, "done"));
	}
	CHECK(elements(app, window, ".mixer-history-grip").size() == 1);

	// The toolbar's Undo (pp. 443-444, 450) takes the last parameter change back; the tab shows it undone.
	CHECK(!element(app, window, "#mixer-undo").at("attributes").contains("disabled"));
	click(app, window, "#mixer-undo");
	REQUIRE(app.waitUntil([&] { return app.call("history.get").at("position") == 4; }));
	REQUIRE(app.waitUntil([&] { return has(elements(app, window, ".mixer-history-step")[1], "undone"); }));
	CHECK(has(elements(app, window, ".mixer-history-step")[0], "done"));
	CHECK(channelJson(app, a.channel).value("pan", 0.0) == 0.0);

	// A click on the undone row redoes up to it (p. 443).
	click(app, window, ".mixer-history-step", 1);
	REQUIRE(app.waitUntil([&] { return app.call("history.get").at("position") == 5; }));
	CHECK(channelJson(app, a.channel).value("pan", 0.0) == 0.5);

	// Alt+Z undoes and Alt+Shift+Z redoes the last parameter change (p. 450).
	app.ui().key(window, "Alt+Z");
	REQUIRE(app.waitUntil([&] { return app.call("history.get").at("position") == 4; }));
	app.ui().key(window, "Alt+Shift+Z");
	REQUIRE(app.waitUntil([&] { return app.call("history.get").at("position") == 5; }));

	// A change that is no mixer parameter change comes on top: the mixer's Undo and Redo are disabled then, and
	// Alt+Z leaves the change alone.
	app.call("track.set", {{"track", b.track}, {"name", "B3"}});
	REQUIRE(app.waitUntil([&] { return app.call("history.get").at("position") == 6; }));
	const auto trackName = [&]
	{
		const Json project = app.call("project.get");
		for (const Json& each : project.at("tracks"))
			if (each.at("id").get<uint64_t>() == b.track)
				return each.at("name").get<std::string>();
		return std::string();
	};
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, "#mixer-undo").at("attributes").contains("disabled") &&
				element(app, window, "#mixer-redo").at("attributes").contains("disabled");
		}));
	app.ui().key(window, "Alt+Z");
	app.ui().key(window, "Alt+Shift+Z");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.call("history.get").at("position") == 6);
	CHECK(trackName() == "B3");

	// A jump in the tab never crosses a step it doesn't list: clicking the first row would undo the rename too, so
	// nothing moves.
	click(app, window, ".mixer-history-step", 0);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.call("history.get").at("position") == 6);
	CHECK(trackName() == "B3");

	// With the rename undone by the plain undo, the mixer's Undo is enabled again and Alt+Z takes the last parameter
	// change back.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return app.call("history.get").at("position") == 5; }));
	REQUIRE(app.waitUntil([&] { return !element(app, window, "#mixer-undo").at("attributes").contains("disabled"); }));
	app.ui().key(window, "Alt+Z");
	REQUIRE(app.waitUntil([&] { return app.call("history.get").at("position") == 4; }));
	// The tab's own state follows, so that a drag counts from the position it shows.
	REQUIRE(app.waitUntil([&] { return has(elements(app, window, ".mixer-history-step")[1], "undone"); }));
	CHECK(channelJson(app, a.channel).value("pan", 0.0) == 0.0);

	// Dragging the line down below the last change redoes it (p. 443); up above the first one would cross the track
	// rename and the track adds, so it is refused.
	const auto point = [](int x, int y) { return ui::Target{"", 0, ui::Point{x, y}}; };
	const auto boxOf = [](const Json& element, const char* key) { return element.at("box").at(key).get<int>(); };
	{
		const Json rows = elements(app, window, ".mixer-history-step");
		REQUIRE(rows.size() == 2);
		const int x = boxOf(rows[1], "x") + (boxOf(rows[1], "width") / 2);
		app.ui().drag(window, {".mixer-history-grip", 0, std::nullopt},
			point(x, boxOf(rows[1], "y") + boxOf(rows[1], "height") - 1));
	}
	REQUIRE(app.waitUntil([&] { return app.call("history.get").at("position") == 5; }));
	CHECK(channelJson(app, a.channel).value("pan", 0.0) == 0.5);
	{
		const Json rows = elements(app, window, ".mixer-history-step");
		REQUIRE(rows.size() == 2);
		const int x = boxOf(rows[0], "x") + (boxOf(rows[0], "width") / 2);
		app.ui().drag(window, {".mixer-history-grip", 0, std::nullopt}, point(x, boxOf(rows[0], "y") + 1));
	}
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.call("history.get").at("position") == 5);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json rows = elements(app, window, ".mixer-history-step");
			return rows.size() == 2 && has(rows[0], "done") && has(rows[1], "done");
		}));
}

TEST_CASE("Find Track/Channel lists the channels, narrows them as typed and shows the one picked", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	for (int i = 1; i <= 24; ++i)
		addTrack(app, "audio", "Track " + std::to_string(i));
	const Added drums = addTrack(app, "audio", "Drums");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 27; }));
	app.call("mixer.set", {{"mixer", "window1"}, {"hidden", {drums.channel}}, {"hiddenTypes", {"input"}}});
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 25; }));
	const auto scrolled = [&]
	{
		Rml::Element* channels = findElement(app, window, ".mixer-channels");
		REQUIRE(channels != nullptr);
		return channels->GetScrollLeft();
	};
	REQUIRE(scrolled() == 0.0F);

	// The selector lists the channels, hidden ones too, but not those of the types the filter hides (reference manual
	// pp. 449-450).
	click(app, window, "#mixer-find");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-find-menu"), "open"); }));
	CHECK(elements(app, window, "#mixer-find-menu menuitem").size() == 26);
	// Typing narrows it, in any case.
	click(app, window, "#mixer-find-menu .mixer-find-search");
	app.ui().text(window, "dRU");
	app.shell().step(std::chrono::milliseconds(0));
	std::vector<std::string> found;
	for (const Json& item : elements(app, window, "#mixer-find-menu menuitem"))
		if (!has(item, "hidden"))
			found.push_back(item.at("text").get<std::string>());
	CHECK(found == std::vector<std::string>{"Drums"});

	// The channel picked shows, hidden or outside the view.
	click(app, window, "#mixer-find-menu menuitem[find=" + std::to_string(drums.channel) + "]");
	REQUIRE(app.waitUntil([&] { return app.call("mixer.get", {{"mixer", "window1"}}).at("hidden").empty(); }));
	REQUIRE(app.waitUntil([&] { return scrolled() > 0.0F; }));
	click(app, window, "#mixer-find");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-find-menu"), "open"); }));
	click(app, window, "#mixer-find-menu menuitem", 0);
	REQUIRE(app.waitUntil([&] { return scrolled() == 0.0F; }));
}

TEST_CASE("a double click on a channel's name in the mixers renames its track or bus, undoably", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added keys = addTrack(app, "midi", "Keys");
	const uint64_t output = bus(app, "output");
	app.appUi().docking().open("mixer");
	const Window window = openMixer(app, 1);
	const auto name = [](uint64_t channel) { return strip(channel) + " .mixer-channel-name"; };
	REQUIRE(app.waitUntil([&] { return elements(app, window, name(keys.channel)).size() == 1; }));
	const auto type = [&](Window in, const std::string& selector, const std::string& text)
	{
		app.ui().click(in, {selector, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(has(element(app, in, selector), "editing"));
		app.ui().text(in, text); // the text is selected: typing replaces it
	};
	const auto shows = [&](Window in, const std::string& selector, const std::string& text)
	{
		return app.waitUntil(
			[&] { return element(app, in, selector).at("attributes").value("value", std::string()) == text; });
	};
	const auto listed = [&](const std::string& text)
	{
		return app.waitUntil(
			[&]
			{
				return element(app, std::nullopt,
						   "#track-list listitem[value=\"" + std::to_string(guitar.track) + "\"] .track-name")
						   .at("text") == text;
			});
	};
	const auto steps = [&] { return app.call("history.get").at("position").get<int64_t>(); };

	// Return applies it, as one undo step, in the track list and the other mixer too.
	const int64_t before = steps();
	type(window, name(guitar.channel), "Lead");
	app.ui().key(window, "Enter");
	REQUIRE(listed("Lead"));
	CHECK(projectTrack(app, guitar.track).at("name") == "Lead");
	CHECK(steps() == before + 1);
	CHECK(shows(window, name(guitar.channel), "Lead"));
	CHECK(shows(std::nullopt, "#lower-zone " + name(guitar.channel), "Lead"));
	app.call("history.undo");
	CHECK(listed("Guitar"));
	CHECK(shows(window, name(guitar.channel), "Guitar"));

	// Escape and an empty name keep the old one; clicking away applies.
	type(window, name(guitar.channel), "Nothing");
	app.ui().key(window, "Escape");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!has(element(app, window, name(guitar.channel)), "editing"));
	type(window, name(guitar.channel), "x");
	app.ui().key(window, "Backspace");
	app.ui().key(window, "Enter");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(projectTrack(app, guitar.track).at("name") == "Guitar");
	CHECK(steps() == before);
	type(std::nullopt, "#lower-zone " + name(guitar.channel), "Solo");
	click(app, std::nullopt, "#lower-zone " + name(keys.channel));
	CHECK(listed("Solo"));

	// A drag inside the name being typed selects text and moves no channel.
	const Json order = app.call("project.get").at("tracks");
	type(window, name(guitar.channel), "Drag");
	app.ui().drag(window, {name(guitar.channel), 0, std::nullopt}, {name(keys.channel), 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.call("project.get").at("tracks")[0].at("id") == order[0].at("id"));
	app.ui().key(window, "Escape");

	// An output bus.
	type(window, name(output), "Main");
	app.ui().key(window, "Enter");
	REQUIRE(app.waitUntil([&] { return busJson(app, output).at("name") == "Main"; }));
	CHECK(shows(window, name(output), "Main"));

	// A name being typed reaches its track when its strip goes.
	type(window, name(guitar.channel), "Kept");
	addTrack(app, "audio", "New");
	CHECK(listed("Kept"));

	// The channel settings window's name, which another track selected while it is typed doesn't get.
	REQUIRE(app.appUi().openChannelSettings(guitar.track) != nullptr);
	const Window settingsWindow = app.appUi().channelSettingsWindow();
	REQUIRE(shows(settingsWindow, ".settings-name", "Kept"));
	type(settingsWindow, ".settings-name", "Rhythm");
	app.appUi().trackList()->select({keys.track});
	CHECK(listed("Rhythm"));
	CHECK(projectTrack(app, keys.track).at("name") == "Keys");
	REQUIRE(shows(settingsWindow, ".settings-name", "Keys"));
}

TEST_CASE("another project drops the notes being typed in a mixer channel's notepad", "[ui]")
{
	const test::TempDir dir;
	const std::string file = (dir.path() / "song.dawproject").string();
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	app.call("project.save", {{"path", file}});
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=notes]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, strip(a.channel) + " .mixer-notes"), "hidden"); }));
	app.ui().key(window, "Escape");

	// Another client loads the project, whose channels have the same ids: the notes typed are dropped, not saved to
	// the loaded project's channel when the field is left.
	click(app, window, strip(a.channel) + " .mixer-notes-field");
	app.ui().text(window, "Bass DI");
	app.call("project.load", {{"path", file}});
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, strip(a.channel) + " .mixer-notes-field").value("value", "").empty(); }));
	click(app, window, strip(b.channel) + " .mixer-channel-name");
	CHECK_FALSE(app.waitUntil(
		[&] { return !channelJson(app, a.channel).value("notes", "").empty(); }, std::chrono::milliseconds(300)));
}

TEST_CASE("mixer channels show notes and pictures, and a channel dragged onto another moves its track", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added c = addTrack(app, "audio", "C");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));

	// Set up Window Layout (p. 439): the pictures and the notepad are hidden until the pane shows them.
	click(app, window, "#mixer-layout");
	CHECK(has(element(app, window, "#mixer-layout-pane"), "open"));
	for (const char* section : {"picture", "notes", "fader"})
		CHECK(elements(app, window, std::string("#mixer-layout-pane [setup-section=") + section + "]").size() == 1);
	CHECK(has(element(app, window, strip(a.channel) + " .mixer-notes"), "hidden"));
	CHECK(!has(element(app, window, strip(a.channel) + " .mixer-fader"), "hidden"));
	click(app, window, "#mixer-layout-pane [setup-section=notes]");
	click(app, window, "#mixer-layout-pane [setup-section=picture]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, strip(a.channel) + " .mixer-notes"), "hidden"); }));
	CHECK(!has(element(app, window, strip(c.channel) + " .mixer-picture"), "hidden"));
	app.ui().key(window, "Escape");

	// Notes (p. 497) from the engine, and typed into the notepad, sent when it loses the focus.
	app.call("channel.set", {{"channel", b.channel}, {"notes", "Room mic"}});
	REQUIRE(app.waitUntil([&]
		{ return element(app, window, strip(b.channel) + " .mixer-notes-field").value("value", "") == "Room mic"; }));
	click(app, window, strip(a.channel) + " .mixer-notes-field");
	app.ui().text(window, "Bass DI");
	click(app, window, strip(c.channel) + " .mixer-channel-name");
	REQUIRE(app.waitUntil([&] { return channelJson(app, a.channel).at("notes") == "Bass DI"; }));

	// A track's picture (p. 497) shows in its channel's picture section.
	const std::string picture = (dir.path() / "guitar.png").generic_u8string();
	ui::Image image;
	image.width = 8;
	image.height = 8;
	image.pixels.assign(size_t{8} * 8 * 4, 200);
	REQUIRE(ui::writePng(image, dir.path() / "guitar.png"));
	const Json absolute = app.call("track.set", {{"track", c.track}, {"picture", picture}}).at("track").at("picture");
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(c.channel) + " .mixer-picture img").size() == 1; }));
	CHECK(element(app, window, strip(c.channel) + " .mixer-picture img").at("attributes").at("src") == absolute);
	app.call("track.set", {{"track", c.track}, {"picture", ""}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(c.channel) + " .mixer-picture img").empty(); }));

	// A channel's name dragged onto another channel takes its place (p. 496): its track moves there.
	app.ui().drag(window, {strip(a.channel) + " .mixer-channel-name", 0, std::nullopt},
		{strip(c.channel) + " .mixer-channel-name", 0, std::nullopt});
	const auto order = [&]
	{
		std::vector<uint64_t> ids;
		const Json project = app.call("project.get");
		for (const Json& track : project.at("tracks"))
			ids.push_back(track.at("id").get<uint64_t>());
		return ids;
	};
	REQUIRE(app.waitUntil([&] { return order() == std::vector<uint64_t>{b.track, c.track, a.track}; }));
	REQUIRE(app.waitUntil([&] { return strips(app, window).at(3) == a.channel; }));
	app.ui().drag(window, {strip(a.channel) + " .mixer-channel-name", 0, std::nullopt},
		{strip(b.channel) + " .mixer-channel-name", 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return order() == std::vector<uint64_t>{a.track, b.track, c.track}; }));
	// Busses keep their places.
	app.ui().drag(
		window, {".mixer-channel-name", 0, std::nullopt}, {strip(c.channel) + " .mixer-channel-name", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(order() == std::vector<uint64_t>{a.track, b.track, c.track});
}

TEST_CASE("the notepad's text reaches the engine on Escape, when its strip or window goes, and before a save", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added c = addTrack(app, "audio", "C");
	app.call("project.save", {{"path", (dir.path() / "notes.dawproject").u8string()}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=notes]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, strip(a.channel) + " .mixer-notes"), "hidden"); }));
	app.ui().key(window, "Escape");
	const auto type = [&](const Added& added, const std::string& text)
	{
		click(app, window, strip(added.channel) + " .mixer-notes-field");
		app.ui().text(window, text);
	};

	// Escape closes the notepad (reference manual p. 498), keeping what was typed.
	type(a, "Bass DI");
	app.ui().key(window, "Escape");
	REQUIRE(app.waitUntil([&] { return channelJson(app, a.channel).value("notes", "") == "Bass DI"; }));

	// Saving from the project window saves the notes being typed in a mixer window.
	type(b, "Room mic");
	app.keys().run("file.save", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !app.call("project.revision").at("modified").get<bool>(); }));
	CHECK(channelJson(app, b.channel).value("notes", "") == "Room mic");

	// A note being typed is an unsaved change when Revert, Open, New or Quit asks first.
	type(a, " 2");
	app.keys().run("file.revert", Json::object(), app.main(), nullptr);
	const auto asked = [&]
	{
		const Json found = elements(app, app.main().id(), "#discard-changes-dialog");
		return found.size() == 1 && found[0].at("visible").get<bool>();
	};
	REQUIRE(app.waitUntil(asked));
	click(app, app.main().id(), "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return !asked(); }));

	// A strip made again, here for a new track, and a window closed with F3 keep them too.
	type(c, "Overheads");
	const Added d = addTrack(app, "audio", "D");
	REQUIRE(app.waitUntil([&] { return channelJson(app, c.channel).value("notes", "") == "Overheads"; }));
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, strip(d.channel) + " .mixer-notes"), "hidden"); }));
	type(d, "Tambourine");
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr); // F3's command
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) == nullptr; }));
	REQUIRE(app.waitUntil([&] { return channelJson(app, d.channel).value("notes", "") == "Tambourine"; }));
}

TEST_CASE(
	"a double click on a strip's picture section chooses its track's picture in that window's file dialog", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=picture]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, strip(a.channel) + " .mixer-picture"), "hidden"); }));
	app.ui().key(window, "Escape");

	app.ui().click(window, {strip(a.channel) + " .mixer-picture", 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
	const auto [id, dialog] = *app.shell().fileDialogs().begin();
	CHECK(dialog.parent == window); // the mixer window, not the project window
	const std::filesystem::path picture = dir.path() / "guitar.png";
	REQUIRE(app.shell().answerFileDialog(id, {picture}));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json tracks = app.call("project.get").at("tracks");
			return tracks.at(0).value("picture", "") == picture.u8string();
		}));
}

TEST_CASE("a mixer takes every visibility change made before the engine's answer, and a drag ended elsewhere", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added c = addTrack(app, "audio", "C");
	const uint64_t input = bus(app, "input");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	app.appUi().docking().setVisible("mixer1", "left", true);
	REQUIRE(app.waitUntil([&] { return elements(app, window, ".mixer-visibility-item").size() == 5; }));

	// Two channels hidden one after the other, within one step.
	for (const uint64_t channel : {a.channel, b.channel})
		app.ui().click(window, {".mixer-visibility-item[visibility=" + std::to_string(channel) + "]", 0, std::nullopt},
			ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return strips(app, window) == std::vector<uint64_t>{input, c.channel, output}; }));
	CHECK(app.call("mixer.get", {{"mixer", "window1"}}).at("hidden") == Json{a.channel, b.channel});
	click(app, window, "#mixer-agents");
	click(app, window, "#mixer-agents-menu menuitem[agent=showAll]");
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));

	// A channel name's drag that ends outside the mixer moves nothing, also not at a later mouse button release on a
	// strip.
	app.ui().press(window, {strip(a.channel) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, {});
	app.ui().release(window, {"#left-zone", 0, std::nullopt}, ui::MouseButton::Left, {});
	app.ui().release(window, {strip(c.channel) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(app.waitUntil([&] { return strips(app, window).at(3) == a.channel; }, std::chrono::milliseconds(300)));
}

TEST_CASE("a mixer window's Visibility tab in a window of its own opens and closes with its mixer window", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	addTrack(app, "audio", "A");
	ui::Docking& docking = app.appUi().docking();
	docking.setFloating("mixer1Visibility", true);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(docking.windowOf("mixer1Visibility") == nullptr); // its mixer window isn't open

	openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return docking.windowOf("mixer1Visibility") != nullptr; }));
	const Window panel = docking.windowOf("mixer1Visibility")->id();
	REQUIRE(app.waitUntil([&] { return elements(app, panel, ".mixer-visibility-item").size() == 3; }));

	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return docking.windowOf("mixer1Visibility") == nullptr; }));
	CHECK(docking.layout().at("panels").at("mixer1Visibility").at("floating") == true);
	openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return docking.windowOf("mixer1Visibility") != nullptr; }));
}

TEST_CASE("the mixer's setup pane saves and recalls presets, and Reset All brings the default order back", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));
	ui::Docking& docking = app.appUi().docking();
	const std::vector<std::string> defaults = docking.sections("mixer1", "channel");
	REQUIRE(defaults.size() > 1);
	const auto openPane = [&app, &window]
	{
		if (!has(element(app, window, "#mixer-layout-pane"), "open"))
			click(app, window, "#mixer-layout");
		REQUIRE(has(element(app, window, "#mixer-layout-pane"), "open"));
	};
	const auto notesShown = [&] { return !has(element(app, window, strip(a.channel) + " .mixer-notes"), "hidden"); };

	// The notes shown and the last section first.
	openPane();
	click(app, window, "#mixer-layout-pane [setup-section=notes]");
	REQUIRE(app.waitUntil(notesShown));
	docking.moveSection("mixer1", "channel", defaults.back(), defaults.front());
	const std::vector<std::string> moved = docking.sections("mixer1", "channel");
	REQUIRE(moved.front() == defaults.back());

	// Save Preset, in the mixer window.
	openPane();
	click(app, window, "#mixer-layout-pane [setup-preset-save=channel]");
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "#setup-preset-name").empty(); }));
	click(app, window, "#setup-preset-name");
	app.ui().text(window, "Notes");
	REQUIRE(
		app.waitUntil([&] { return !element(app, window, "#setup-preset-ok").at("attributes").contains("disabled"); }));
	click(app, window, "#setup-preset-ok");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("settings.get", {{"key", "ui.setupPresets"}}).at("value").contains("channel"); }));

	// Reset All: the default order and sections.
	openPane();
	click(app, window, "#mixer-layout-pane [setup-reset=channel]");
	REQUIRE(app.waitUntil([&] { return !notesShown(); }));
	CHECK(docking.sections("mixer1", "channel") == defaults);

	// The preset brings its order and sections back.
	openPane();
	click(app, window, "#mixer-layout-pane [setup-preset=Notes]");
	REQUIRE(app.waitUntil(notesShown));
	CHECK(docking.sections("mixer1", "channel") == moved);
}

TEST_CASE("a mixer's hidden sections have no controls until they are shown", "[ui]")
{
	// Hidden elements cost every frame time too, and a strip's controls are some thousand (#3177).
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	const Added source = addTrack(app, "audio", "Source");
	const ui::WindowId window = openMixer(app, 1);
	const std::string shown = strip(source.channel);
	REQUIRE(app.waitUntil([&] { return elements(app, window, shown + " [section=sends]").size() == 1; }));
	for (const char* section : {"pre", "inserts", "eq", "strip", "sends", "cueSends", "directRouting"})
	{
		CAPTURE(section);
		CHECK(has(element(app, window, shown + " > [section=" + section + "]"), "hidden"));
		CHECK(elements(app, window, shown + " > [section=" + section + "] *").empty());
	}
	CHECK(elements(app, window, shown + " *").size() < 300);

	// One that the window's setup shows gets them.
	app.appUi().docking().setSectionHidden("mixer1", "channel", "sends", false);
	const std::string slot = shown + " [section=sends] [contextmenu=mixer-send-slot-menu]";
	REQUIRE(app.waitUntil([&] { return !elements(app, window, slot).empty(); }));
	CHECK(elements(app, window, shown + " > [section=eq] *").empty());
	// So do two that show in one step after the other.
	for (const char* section : {"pre", "eq"})
	{
		app.appUi().docking().setSectionHidden("mixer1", "channel", section, false);
		app.shell().step(std::chrono::milliseconds(0));
	}
	REQUIRE(app.waitUntil([&] { return !elements(app, window, shown + " > [section=eq] [param]").empty(); }));
}

TEST_CASE("the channel strip's pre, equalizer and strip sections and the panner send channel.set", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added piano = addTrack(app, "midi", "Piano");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	const auto control = [&](const std::string& param) { return strip(guitar.channel) + " [param=\"" + param + "\"]"; };

	// The fader section has the panner (reference manual p. 465); MIDI channels have MIDI pan instead (CC 10, 0 to
	// 127, none until set), without pan bypass.
	app.ui().wheel(window, {control("pan"), 0, std::nullopt}, 0.0F, -10.0F);
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("pan") > 0.0; }));
	CHECK(channelJson(app, piano.channel).at("midiPan").is_null());
	app.ui().wheel(window, {strip(piano.channel) + " [param=\"midiPan\"]", 0, std::nullopt}, 0.0F, -10.0F);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json pan = channelJson(app, piano.channel).at("midiPan");
			return pan.is_number_integer() && pan > 64;
		}));
	// Undone, the channel has no MIDI pan again, and the knob shows its default, the center.
	const std::string midiPan = strip(piano.channel) + " [param=\"midiPan\"]";
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, midiPan).at("attributes").value("value", std::string()) != "64"; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return channelJson(app, piano.channel).at("midiPan").is_null(); }));
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, midiPan).at("attributes").value("value", std::string()) == "64"; }));
	CHECK(elements(app, window, strip(piano.channel) + " [param=panBypass]").empty());
	// The pan bypass button to its left; the combined panner's two controls instead of the pan control.
	click(app, window, control("panBypass"));
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("panBypass") == true; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, control("panBypass")), "checked"); }));
	CHECK(!element(app, window, control("panLeft")).at("visible").get<bool>());
	app.call("channel.set", {{"channel", guitar.channel}, {"panner", "combined"}, {"panBypass", false}});
	REQUIRE(app.waitUntil([&] { return element(app, window, control("panLeft")).at("visible").get<bool>(); }));
	CHECK(!element(app, window, control("pan")).at("visible").get<bool>());
	app.ui().wheel(window, {control("panRight"), 0, std::nullopt}, 0.0F, 10.0F);
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("panRight") < 1.0; }));
	CHECK(channelJson(app, guitar.channel).at("panLeft") == -1.0);
	// A channel whose routing gives it no panner, mono into mono, shows none.
	const auto group =
		app.call("track.add", {{"type", "group"}, {"format", "mono"}}).at("channel").at("id").get<uint64_t>();
	app.call(
		"channel.set", {{"channel", guitar.channel}, {"format", "mono"}, {"panner", "balance"}, {"output", group}});
	REQUIRE(app.waitUntil([&] { return !element(app, window, control("panBypass")).at("visible").get<bool>(); }));
	CHECK(!element(app, window, control("pan")).at("visible").get<bool>());
	// The group's format counts too: mono into stereo has a panner.
	app.call("channel.set", {{"channel", group}, {"format", "stereo"}});
	REQUIRE(app.waitUntil([&] { return element(app, window, control("pan")).at("visible").get<bool>(); }));
	app.call("channel.set", {{"channel", group}, {"format", "mono"}});
	REQUIRE(app.waitUntil([&] { return !element(app, window, control("pan")).at("visible").get<bool>(); }));
	app.call("channel.set", {{"channel", guitar.channel}, {"output", bus(app, "output")}});
	REQUIRE(app.waitUntil([&] { return element(app, window, control("panBypass")).at("visible").get<bool>(); }));
	CHECK(element(app, window, control("pan")).at("visible").get<bool>());

	// Set up Window Layout shows the sections, which are hidden until then; MIDI channels' are empty.
	click(app, window, "#mixer-layout");
	for (const std::string section : {"pre", "eq", "strip"})
	{
		const std::string inStrip = strip(guitar.channel) + " [section=" + section + "]";
		CHECK(elements(app, window, "#mixer-layout-pane [setup-section=" + section + "]").size() == 1);
		CHECK(has(element(app, window, inStrip), "hidden"));
		click(app, window, "#mixer-layout-pane [setup-section=" + section + "]");
		REQUIRE(app.waitUntil([&] { return !has(element(app, window, inStrip), "hidden"); }));
		CHECK(elements(app, window, strip(piano.channel) + " [section=" + section + "] [param]").empty());
	}
	app.ui().key(window, "Escape");

	// The toggles and knobs send channel.set.
	for (const char* param : {"pre.phase", "pre.lowCut.on", "eq.bands.3.on", "strip.compressor.on"})
		click(app, window, control(param));
	REQUIRE(
		app.waitUntil([&] { return channelJson(app, guitar.channel).at("strip").at("compressor").at("on") == true; }));
	const Json channel = channelJson(app, guitar.channel);
	CHECK(channel.at("pre").at("phase") == true);
	CHECK(channel.at("pre").at("lowCut").at("on") == true);
	CHECK(channel.at("eq").at("bands")[2].at("on") == true);
	REQUIRE(app.waitUntil([&] { return has(element(app, window, control("pre.phase")), "checked"); }));
	app.ui().wheel(window, {control("eq.bands.3.gain"), 0, std::nullopt}, 0.0F, -5.0F);
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("eq").at("bands")[2].at("gain") > 0.0; }));

	// The cut filters' slopes and the types of EQ bands 1 and 4 are drop-down lists (reference manual pp. 474 and 480):
	// each goes to its next choice, the bands from their shelves to their cuts.
	for (const char* param : {"pre.lowCut.slope", "pre.highCut.slope", "eq.bands.1.type", "eq.bands.4.type"})
	{
		click(app, window, control(param));
		app.ui().key(window, "Down");
		click(app, window, control(param));
	}
	REQUIRE(app.waitUntil(
		[&] { return channelJson(app, guitar.channel).at("eq").at("bands")[3].at("type") == "highCut"; }));
	const Json picked = channelJson(app, guitar.channel);
	CHECK(picked.at("pre").at("lowCut").at("slope") == 24);
	CHECK(picked.at("pre").at("highCut").at("slope") == 24);
	CHECK(picked.at("eq").at("bands")[0].at("type") == "lowCut");

	// And they show what the engine has, whoever changed it.
	app.call("channel.set",
		{{"channel", guitar.channel}, {"pre", {{"gain", 6.5}, {"phase", false}}},
			{"eq", {{"bands", {{{"band", 1}, {"frequency", 250.0}}}}}}});
	REQUIRE(
		app.waitUntil([&] { return element(app, window, control("pre.gain")).at("attributes").at("value") == "6.5"; }));
	CHECK(element(app, window, control("eq.bands.1.frequency")).at("attributes").at("value") == "250");
	app.call("channel.set",
		{{"channel", guitar.channel}, {"pre", {{"lowCut", {{"slope", 48}}}}},
			{"eq", {{"bands", {{{"band", 1}, {"type", "bell"}}}}}}});
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, control("pre.lowCut.slope")).at("attributes").at("value") == "48"; }));
	CHECK(element(app, window, control("eq.bands.1.type")).at("attributes").at("value") == "bell");
	CHECK(!has(element(app, window, control("pre.phase")), "checked"));
}

TEST_CASE("a strip on a surround output has the surround panner's knobs and section", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(guitar.channel)).size() == 1; }));
	const auto shown = [&](const std::string& param)
	{ return element(app, window, strip(guitar.channel) + " [param=\"" + param + "\"]").at("visible").get<bool>(); };
	const std::string inFader = strip(guitar.channel) + " .mixer-pan-front";
	const auto front = [&] { return element(app, window, inFader); };
	CHECK(!front().at("visible").get<bool>());
	CHECK(!has(element(app, window, strip(guitar.channel)), "surround"));
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=surround]");
	const std::string section = strip(guitar.channel) + " [section=surround]";
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, section), "hidden"); }));
	app.ui().key(window, "Escape");
	CHECK(elements(app, window, section + " knob").size() == 14); // the position's front is beside the pan
	// Its scale controls and tilts come with their own controls, and Elevation On/Off as a switch (p. 820).
	CHECK(elements(app, window, section + " [param=\"surround.elevation\"]").size() == 1);
	CHECK(!shown("surround.width"));

	// The combined panner's knobs make way for the surround panner's position, and its settings show.
	app.call("channel.set", {{"channel", guitar.channel}, {"panner", "combined"}, {"output", room}});
	REQUIRE(app.waitUntil([&] { return front().at("visible").get<bool>() && shown("surround.width"); }));
	CHECK(shown("pan"));
	CHECK(!shown("panLeft"));
	CHECK(front().at("attributes").at("value") == "1");

	app.ui().wheel(window, {inFader, 0, std::nullopt}, 0.0F, 5.0F);
	REQUIRE(
		app.waitUntil([&] { return channelJson(app, guitar.channel).at("surround").at("front").get<double>() < 1.0; }));
	app.call("channel.set", {{"channel", guitar.channel}, {"surround", {{"front", -0.5}, {"rotation", 45.0}}}});
	REQUIRE(app.waitUntil([&] { return front().at("attributes").at("value") == "-0.5"; }));
	CHECK(element(app, window, strip(guitar.channel) + " [param=\"surround.rotation\"]").at("attributes").at("value") ==
		"45");

	app.call("channel.set", {{"channel", guitar.channel}, {"output", bus(app, "output")}});
	REQUIRE(app.waitUntil([&] { return !front().at("visible").get<bool>() && shown("panLeft"); }));
	CHECK(!shown("surround.width"));
}

TEST_CASE("an Ambisonics channel shows the Ambisonics Decoder section", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	const Json added = app.call("track.add", {{"type", "group"}, {"name", "Ambi"}, {"format", "1OA"}});
	const uint64_t group = added.at("channel").at("id").get<uint64_t>();
	app.call("channel.set", {{"channel", group}, {"output", room}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(group)).size() == 1; }));
	const std::string s = strip(group);
	REQUIRE(app.waitUntil([&] { return has(element(app, window, s), "decoder"); }));
	CHECK(!has(element(app, window, s), "surround"));
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=decoder]");
	const std::string section = s + " [section=decoder]";
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, section), "hidden"); }));
	app.ui().key(window, "Escape");
	CHECK(elements(app, window, section + " knob").size() == 9);
	CHECK(elements(app, window, section + " button.toggle").size() == 7);
	const auto control = [&](const char* param) { return s + " [param=\"surround." + param + "\"]"; };
	CHECK(element(app, window, control("decoderFollowHead")).at("text") == "Follow");
	CHECK(element(app, window, control("decoderHeadTracking")).at("text") == "Head");
	app.call("channel.set", {{"channel", group}, {"surround", {{"decoderOutput", -6.0}}}});
	CHECK(channelJson(app, group).at("surround").at("decoderOutput").get<double>() == -6.0);
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, control("decoderOutput")).at("attributes").at("value") == "-6"; }));
	click(app, window, control("decoderFlipLeftRight"));
	REQUIRE(app.waitUntil([&] { return channelJson(app, group).at("surround").at("decoderFlipLeftRight") == true; }));
	click(app, window, control("decoderHeadphones"));
	REQUIRE(app.waitUntil([&] { return channelJson(app, group).at("surround").at("decoderHeadphones") == true; }));
}

namespace
{
	// Whether the panner window shows that many speakers. They exist an update before the window shows its views and
	// controls.
	bool speakersShown(test::UiApp& app, Window window, size_t count)
	{
		const Json speakers = elements(app, window, "#panner-top .panner-speaker");
		return speakers.size() == count && speakers.at(0).at("visible").get<bool>();
	}
}

TEST_CASE("the panner's miniature in a strip and the panner's window", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(guitar.channel)).size() == 1; }));
	const std::string view = strip(guitar.channel) + " panner.mixer-panner-view";
	// The miniature at the top of the fader section (p. 820) shows only while the strip has the surround panner.
	CHECK(!element(app, window, view).at("visible").get<bool>());
	app.call("channel.set", {{"channel", guitar.channel}, {"output", room}});
	REQUIRE(app.waitUntil([&] { return element(app, window, view).at("visible").get<bool>(); }));
	// The strip's miniature has no speaker buttons (p. 821), only the source's handle; its room fills the view.
	REQUIRE(app.waitUntil([&] { return elements(app, window, view + " .panner-handle").size() == 1; }));
	CHECK(elements(app, window, view + " .panner-speaker").empty());

	// A drag in the miniature pans the source (p. 823): the press and its drag are one undo step.
	const Json box = element(app, window, view).at("box");
	const int x = box.at("x").get<int>();
	const int y = box.at("y").get<int>();
	const int w = box.at("width").get<int>();
	const int h = box.at("height").get<int>();
	app.ui().drag(
		window, {"", 0, ui::Point{x + (w / 4), y + (h / 2)}}, {"", 0, ui::Point{x + ((3 * w) / 4), y + (h / 2)}});
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("pan").get<double>() > 0.4; }));
	CHECK(channelJson(app, guitar.channel).at("surround").at("front").get<double>() == Approx(0.0).margin(0.05));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("pan").get<double>() == 0.0; }));
	CHECK(channelJson(app, guitar.channel).at("surround").at("front").get<double>() == Approx(1.0).margin(0.01));

	// A double click on the miniature opens the panner's window (p. 815) without moving the source.
	const size_t windowsBefore = app.shell().windows().size();
	app.ui().click(window, {view, 0, ui::Point{x + (w / 2), y + (h / 2)}}, ui::MouseButton::Left, 2, {});
	REQUIRE(app.waitUntil([&] { return app.shell().windows().size() == windowsBefore + 1; }));
	CHECK(channelJson(app, guitar.channel).at("pan").get<double>() == 0.0);
	CHECK(channelJson(app, guitar.channel).at("surround").at("front").get<double>() == Approx(1.0).margin(0.01));
	const Window pannerWindow = app.shell().windows().back()->id();
	// The window shows the room from the top and from the rear, with the speakers and the controls.
	REQUIRE(app.waitUntil([&] { return speakersShown(app, pannerWindow, 6); }));
	CHECK(element(app, pannerWindow, "#panner-rear").at("visible").get<bool>());
	CHECK(elements(app, pannerWindow, "#panner-top .panner-handle").size() == 1);
	// Its speaker buttons work too, and the restriction buttons set the views' restriction.
	click(app, pannerWindow, "#panner-top .panner-speaker[speaker=Rs]");
	REQUIRE(app.waitUntil(
		[&] { return channelJson(app, guitar.channel).at("speakerStates").at("Rs").at("solo") == true; }));
	click(app, pannerWindow, ".panner-restriction[restriction=horizontal]");
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, pannerWindow, "#panner-top").at("attributes").value("restriction", std::string()) ==
				"horizontal";
		}));
	CHECK(
		element(app, pannerWindow, ".panner-restriction[restriction=horizontal]").at("attributes").contains("checked"));
	CHECK(!element(app, pannerWindow, ".panner-restriction[restriction=none]").at("attributes").contains("checked"));
	// Extended shows and hides the rear view; Overview shows the views' handles outside the room (p. 825).
	click(app, pannerWindow, "[control=extended]");
	REQUIRE(app.waitUntil([&] { return !element(app, pannerWindow, "#panner-rear").at("visible").get<bool>(); }));
	click(app, pannerWindow, "[control=extended]");
	REQUIRE(app.waitUntil([&] { return element(app, pannerWindow, "#panner-rear").at("visible").get<bool>(); }));
	click(app, pannerWindow, "[control=overview]");
	REQUIRE(
		app.waitUntil([&] { return element(app, pannerWindow, "#panner-top").at("attributes").contains("overview"); }));
	click(app, pannerWindow, "[control=overview]");
	REQUIRE(app.waitUntil(
		[&] { return !element(app, pannerWindow, "#panner-top").at("attributes").contains("overview"); }));
	// The window follows the channel: a pan change from the engine moves the handle (the Orbit knob shows the angle).
	app.call("channel.set", {{"channel", guitar.channel}, {"pan", -1.0}, {"surround", {{"front", 0.0}}}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, pannerWindow, "#panner-orbit").at("attributes").value("value", std::string()) == "-90";
		}));
	CHECK(element(app, pannerWindow, "#panner-radius").at("attributes").value("value", std::string()) == "100");
	// Counter Shot turns the source by 180 degrees (p. 826).
	click(app, pannerWindow, "#panner-counter-shot");
	REQUIRE(app.waitUntil(
		[&] { return channelJson(app, guitar.channel).at("pan").get<double>() == Approx(1.0).margin(0.01); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, pannerWindow, "#panner-orbit").at("attributes").value("value", std::string()) == "90";
		}));
	// The window and the mixer's miniature follow the automation playing the pan.
	const int handleBefore = element(app, window, view + " .panner-handle").at("box").at("x").get<int>();
	const uint64_t lane =
		app.call("automationLane.add", {{"track", guitar.track}, {"target", {{"type", "pan"}}}, {"read", true}})
			.at("lane")
			.at("id")
			.get<uint64_t>();
	app.call("automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", -1.0}}}}});
	app.call("automation.syncValues");
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, pannerWindow, "#panner-orbit").at("attributes").value("value", std::string()) ==
				"-90" &&
				element(app, window, view + " .panner-handle").at("box").at("x").get<int>() < handleBefore;
		}));
}

TEST_CASE("the panner window lights the restriction button whose key is held", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Pad"}, {"format", "stereo"}});
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", channel}, {"output", room}});
	REQUIRE(app.appUi().openPanner(channel) != nullptr);
	const Window window = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, window, 6); }));
	const auto lit = [&](const char* restriction)
	{
		const Json found = elements(app, window, std::string(".panner-restriction[restriction=") + restriction + "]");
		return found.size() == 1 && found.at(0).at("attributes").contains("checked");
	};
	// The keys held are the ones the mouse carries, so a hover with a modifier shows the restriction it makes (p. 824).
	// The moves differ in a few pixels, since the view tells the shell only of moves that go somewhere.
	const Json box = element(app, window, "#panner-top").at("box");
	int moves = 0;
	const auto hover = [&](const std::vector<std::string>& modifiers)
	{
		++moves;
		app.ui().move(window,
			{"", 0,
				ui::Point{box.at("x").get<int>() + (box.at("width").get<int>() / 2) + moves,
					box.at("y").get<int>() + (box.at("height").get<int>() / 2)}},
			modifiers);
	};
	// Standard is the restriction until one is chosen.
	hover({});
	REQUIRE(app.waitUntil([&] { return lit("none"); }));
	CHECK(!lit("horizontal"));
	// Ctrl/Cmd lights the horizontal restriction, with Shift the vertical one, and the chosen one goes out meanwhile.
	hover({"ctrl"});
	REQUIRE(app.waitUntil([&] { return lit("horizontal"); }));
	CHECK(!lit("none"));
	hover({"ctrl", "shift"});
	REQUIRE(app.waitUntil([&] { return lit("vertical"); }));
	hover({});
	REQUIRE(app.waitUntil([&] { return lit("none"); }));
	// Alt/Opt lights the diagonal, with Shift the other one.
	hover({"alt"});
	REQUIRE(app.waitUntil([&] { return lit("diagonal"); }));
	hover({"alt", "shift"});
	REQUIRE(app.waitUntil([&] { return lit("antidiagonal"); }));
	hover({});
	REQUIRE(app.waitUntil([&] { return lit("none"); }));
	// Shift alone scales the movement down, which no button names: none lights, and the chosen one stays.
	hover({"shift"});
	REQUIRE(app.waitUntil([&] { return lit("none"); }));
	// The mouse's last move carried Shift, and the window keeps what it says is held, as it would if the key stayed
	// down: a move with no key down lets it go, so the keys pressed next are the only ones held.
	hover({});
	REQUIRE(app.waitUntil([&] { return lit("none"); }));
	// The keys themselves light and dim their button as they go down and up, while the mouse rests (p. 824).
	app.ui().key(window, "Ctrl", ui::KeyAction::Down);
	REQUIRE(app.waitUntil([&] { return lit("horizontal"); }));
	app.ui().key(window, "Shift", ui::KeyAction::Down);
	REQUIRE(app.waitUntil([&] { return lit("vertical"); }));
	// Ctrl/Cmd+Alt/Opt+Shift is Jump to Positioning Handle, which applies the chosen restriction: none of the three
	// keys lights a button.
	app.ui().key(window, "Alt", ui::KeyAction::Down);
	REQUIRE(app.waitUntil([&] { return lit("none"); }));
	CHECK(!lit("vertical"));
	CHECK(!lit("diagonal"));
	app.ui().key(window, "Alt", ui::KeyAction::Up);
	REQUIRE(app.waitUntil([&] { return lit("vertical"); }));
	app.ui().key(window, "Shift", ui::KeyAction::Up);
	REQUIRE(app.waitUntil([&] { return lit("horizontal"); }));
	app.ui().key(window, "Ctrl", ui::KeyAction::Up);
	REQUIRE(app.waitUntil([&] { return lit("none"); }));
	hover({});
	// A chosen restriction is lit again once the key is let go, and the views keep it.
	click(app, window, ".panner-restriction[restriction=diagonal]");
	REQUIRE(app.waitUntil([&] { return lit("diagonal"); }));
	CHECK(element(app, window, "#panner-top").at("attributes").value("restriction", std::string()) == "diagonal");
	hover({"ctrl"});
	REQUIRE(app.waitUntil([&] { return lit("horizontal"); }));
	CHECK(!lit("diagonal"));
	hover({});
	REQUIRE(app.waitUntil([&] { return lit("diagonal"); }));
	CHECK(element(app, window, "#panner-top").at("attributes").value("restriction", std::string()) == "diagonal");
}

TEST_CASE("the panner window mutes, solos, reads and writes its channel and shows its levels", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	// A stereo track that plays a tone into a 5.1 room, so that the surround panner shows with a meter per channel.
	test::Audio audio;
	audio.channels = 2;
	for (int frame = 0; frame < 48000; ++frame)
		for (int channel = 0; channel < 2; ++channel)
			audio.samples.push_back(channel == 0 ? 0.5F : 0.25F);
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "tone.wav";
	test::writeWav(file, audio);
	const uint64_t media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id").get<uint64_t>();
	const uint64_t clip = app.call("clip.add", {{"media", media}}).at("clip").at("id").get<uint64_t>();
	const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Pad"}, {"format", "stereo"}});
	const uint64_t track = added.at("track").at("id").get<uint64_t>();
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 48000}});
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", channel}, {"output", room}});
	REQUIRE(app.appUi().openPanner(channel) != nullptr);
	const Window window = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, window, 6); }));
	const auto checked = [&](const char* control)
	{
		const Json found = elements(app, window, std::string("#panner [control=") + control + "]");
		return found.size() == 1 && found.at(0).at("attributes").contains("checked");
	};
	const auto disabled = [&](const char* control)
	{
		const Json found = elements(app, window, std::string("#panner [control=") + control + "]");
		return found.size() == 1 && found.at(0).at("attributes").contains("disabled");
	};
	// Mute and Solo are the channel's, above the views (p. 821), and one undo step each.
	const int64_t beforeMute = app.call("history.get").at("position").get<int64_t>();
	click(app, window, "#panner-mute");
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("mute") == true && checked("mute"); }));
	CHECK(app.call("history.get").at("position").get<int64_t>() == beforeMute + 1);
	click(app, window, "#panner-mute");
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("mute") == false && !checked("mute"); }));
	click(app, window, "#panner-solo");
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("solo") == true && checked("solo"); }));
	click(app, window, "#panner-solo");
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("solo") == false && !checked("solo"); }));
	// Read and Write are its track's: a track without lanes has nothing to read.
	CHECK(disabled("read"));
	const uint64_t lane = app.call("automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}})
							  .at("lane")
							  .at("id")
							  .get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return !disabled("read"); }));
	const auto laneRead = [&](uint64_t id)
	{
		const Json lanes = app.call("automationLane.list", {{"track", track}});
		for (const Json& each : lanes.at("lanes"))
			if (each.at("id") == id)
				return each.at("read").get<bool>();
		return false;
	};
	REQUIRE(laneRead(lane));
	click(app, window, "#panner-read");
	REQUIRE(app.waitUntil([&] { return !laneRead(lane) && !checked("read"); }));
	click(app, window, "#panner-read");
	REQUIRE(app.waitUntil([&] { return laneRead(lane) && checked("read"); }));
	const auto writes = [&](uint64_t id)
	{
		const Json project = app.call("project.get");
		for (const Json& each : project.at("tracks"))
			if (each.at("id") == id)
				return each.value("writeAutomation", false);
		return false;
	};
	REQUIRE(!writes(track));
	click(app, window, "#panner-write");
	REQUIRE(app.waitUntil([&] { return writes(track) && checked("write"); }));
	click(app, window, "#panner-write");
	REQUIRE(app.waitUntil([&] { return !writes(track) && !checked("write"); }));
	// W shows that the track writes while one of its lanes runs a pass (p. 872), and the click that comes then punches
	// the pass out and leaves the write enable on, as the track list's W does.
	const uint64_t panLane = app.call("automationLane.add", {{"track", track}, {"target", {{"type", "pan"}}}})
								 .at("lane")
								 .at("id")
								 .get<uint64_t>();
	app.call("automationLane.set", {{"lane", panLane}, {"write", true}});
	app.call("automation.set", {{"writeMode", "touch"}});
	click(app, window, "#panner-write");
	REQUIRE(app.waitUntil([&] { return writes(track) && checked("write"); }));
	const auto writing = [&] { return has(element(app, window, "#panner-write"), "writing"); };
	app.call("transport.play");
	app.call("channel.set", {{"channel", channel}, {"pan", 0.5}});
	REQUIRE(app.waitUntil([&] { return !app.call("automation.get").at("writingLanes").empty(); }));
	REQUIRE(app.waitUntil(writing));
	click(app, window, "#panner-write");
	REQUIRE(app.waitUntil([&] { return app.call("automation.get").at("writingLanes").empty(); }));
	REQUIRE(app.waitUntil([&] { return !writing(); }));
	CHECK(writes(track)); // punched out, not switched off
	CHECK(checked("write"));
	app.call("transport.stop");
	// A meter per channel of the format shows the level the channel plays at (p. 821).
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#panner .panner-meters meter").size() == 2; }));
	app.call("transport.play");
	REQUIRE(app.waitUntil(
		[&]
		{
			app.call("audio.render", {{"frames", 4096}});
			const Json meters = elements(app, window, "#panner .panner-meters meter");
			return meters.size() == 2 && meters.at(0).at("attributes").value("value", std::string()) != "-200" &&
				meters.at(1).at("attributes").value("value", std::string()) != "-200";
		}));
	app.call("transport.stop");
}

TEST_CASE("the panner window's meters show its channel's level as it opens, and end without a panner", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	// A stereo track that plays a tone into a 5.1 room, so that the window shows a meter per channel.
	test::Audio audio;
	audio.channels = 2;
	for (int frame = 0; frame < 48000; ++frame)
		for (int channel = 0; channel < 2; ++channel)
			audio.samples.push_back(channel == 0 ? 0.5F : 0.25F);
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "tone.wav";
	test::writeWav(file, audio);
	const uint64_t media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id").get<uint64_t>();
	const uint64_t clip = app.call("clip.add", {{"media", media}}).at("clip").at("id").get<uint64_t>();
	const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Pad"}, {"format", "stereo"}});
	const uint64_t track = added.at("track").at("id").get<uint64_t>();
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 48000}});
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", channel}, {"output", room}});
	app.call("transport.play");
	REQUIRE(app.appUi().openPanner(channel) != nullptr);
	const Window window = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#panner .panner-meters meter").size() == 2; }));
	// The window shows the level the channel plays at, and no click in between gives the meters their channel.
	REQUIRE(app.waitUntil(
		[&]
		{
			app.call("audio.render", {{"frames", 4096}});
			const Json meters = elements(app, window, "#panner .panner-meters meter");
			return meters.size() == 2 && meters.at(0).at("attributes").value("value", std::string()) != "-200";
		}));
	app.call("transport.stop");
	// A destination that gives the channel no surround panner shows no meters, and the reader stops reading it.
	app.call("channel.set", {{"channel", channel}, {"output", bus(app, "output")}});
	REQUIRE(app.waitUntil([&] { return !element(app, window, ".panner-channel").at("visible").get<bool>(); }));
	CHECK(!element(app, window, "#panner .panner-meters").at("visible").get<bool>());
}

TEST_CASE("a stereo source's sides go where a drag puts them, each on its own", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Pad"}, {"format", "stereo"}});
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set",
		{{"channel", channel}, {"output", room}, {"pan", 0.0}, {"surround", {{"front", 0.5}, {"width", 50.0}}}});
	REQUIRE(app.appUi().openPanner(channel) != nullptr);
	const Window window = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, window, 6); }));
	// Position Left/Right Channels Independently (p. 823): its button makes a press move the nearer side alone.
	click(app, window, ".panner-restriction[restriction=independent]");
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, "#panner-top").at("attributes").value("restriction", std::string()) ==
				"independent";
		}));
	const auto centre = [&](const std::string& selector)
	{
		const Json box = element(app, window, selector).at("box");
		return ui::Point{box.at("x").get<int>() + (box.at("width").get<int>() / 2),
			box.at("y").get<int>() + (box.at("height").get<int>() / 2)};
	};
	const auto surround = [&](const char* key)
	{ return channelJson(app, channel).at("surround").at(key).get<double>(); };
	const auto history = [&] { return app.call("history.get").at("position").get<int64_t>(); };
	const ui::Point leftAt = centre("#panner-top .panner-side.left");
	const ui::Point rightAt = centre("#panner-top .panner-side.right");
	CHECK(leftAt.x < rightAt.x);
	// The left side goes further out and the right one stays where it is, so the center moves left and the signal
	// gets wider (p. 823). One drag is one undo step.
	const int64_t beforeDrag = history();
	app.ui().drag(window, {"", 0, leftAt}, {"", 0, ui::Point{leftAt.x - ((rightAt.x - leftAt.x) / 2), leftAt.y}});
	REQUIRE(app.waitUntil(
		[&] { return channelJson(app, channel).at("pan").get<double>() < -0.1 && surround("width") > 55.0; }));
	CHECK(history() == beforeDrag + 1);
	// The side went straight out, so the line between the sides stays level: the rotation hardly moves, and neither
	// does the rear-front position at the middle of it.
	CHECK(surround("rotation") == Approx(0.0).margin(5.0));
	CHECK(surround("front") == Approx(0.5).margin(0.1));
	const ui::Point rightAfter = centre("#panner-top .panner-side.right");
	CHECK(rightAfter.x == Approx(rightAt.x).margin(5));
	CHECK(rightAfter.y == Approx(rightAt.y).margin(5));
	// The other side moves on its own as well: the left one stays where the first drag left it.
	const ui::Point leftBefore = centre("#panner-top .panner-side.left");
	const double widthBefore = surround("width");
	app.ui().drag(window, {"", 0, rightAfter},
		{"", 0, ui::Point{rightAfter.x - ((rightAfter.x - leftBefore.x) / 3), rightAfter.y}});
	REQUIRE(app.waitUntil([&] { return surround("width") < widthBefore - 5.0; }));
	const ui::Point leftAfter = centre("#panner-top .panner-side.left");
	CHECK(leftAfter.x == Approx(leftBefore.x).margin(5));
	CHECK(leftAfter.y == Approx(leftBefore.y).margin(5));
}

TEST_CASE("Position Left/Right Channels Independently moves the nearer side from anywhere", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Pad"}, {"format", "stereo"}});
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	// The sides sit at (-0.5, 0.5) and (0.5, 0.5), a room unit apart.
	app.call("channel.set",
		{{"channel", channel}, {"output", room}, {"pan", 0.0}, {"surround", {{"front", 0.5}, {"width", 50.0}}}});
	REQUIRE(app.appUi().openPanner(channel) != nullptr);
	const Window window = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, window, 6); }));
	const auto centre = [&](const std::string& selector)
	{
		const Json box = element(app, window, selector).at("box");
		return ui::Point{box.at("x").get<int>() + (box.at("width").get<int>() / 2),
			box.at("y").get<int>() + (box.at("height").get<int>() / 2)};
	};
	const auto surround = [&](const char* key)
	{ return channelJson(app, channel).at("surround").at(key).get<double>(); };
	// Its own button, beside the movement restrictions (p. 823), switches the mode on.
	const auto mode = [&]
	{
		return element(app, window, "#panner-top")
			.value("attributes", Json::object())
			.value("restriction", std::string());
	};
	CHECK(mode().empty()); // the window starts with Standard
	click(app, window, ".panner-restriction[restriction=independent]");
	REQUIRE(app.waitUntil([&] { return mode() == "independent"; }));
	CHECK(element(app, window, ".panner-restriction[restriction=independent]").at("attributes").contains("checked"));
	CHECK(!element(app, window, ".panner-restriction[restriction=none]").at("attributes").contains("checked"));

	const ui::Point leftAt = centre("#panner-top .panner-side.left");
	const ui::Point rightAt = centre("#panner-top .panner-side.right");
	const int unit = rightAt.x - leftAt.x; // a room unit, from the left side to the right one
	REQUIRE(unit > 20);
	// A press between the left side and the center takes the nearer side, not the source: the left side goes a
	// quarter of a unit further out, the right one stays, and the center, the width and the rotation follow.
	app.ui().drag(window, {"", 0, ui::Point{leftAt.x + (unit / 4), leftAt.y}},
		{"", 0, ui::Point{leftAt.x - (unit / 4), leftAt.y}});
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("pan").get<double>() < -0.05; }));
	CHECK(channelJson(app, channel).at("pan").get<double>() == Approx(-0.125).margin(0.03));
	CHECK(surround("width") == Approx(62.5).margin(3.0));
	CHECK(surround("front") == Approx(0.5).margin(0.03));
	CHECK(surround("rotation") == Approx(0.0).margin(2.0));
	const ui::Point rightAfter = centre("#panner-top .panner-side.right");
	CHECK(rightAfter.x == Approx(rightAt.x).margin(3));
	// The press took the side and didn't place the source: the handle sits between the sides, not where the mouse
	// went down.
	CHECK(centre("#panner-top .panner-handle").x == Approx(leftAt.x + (0.375 * unit)).margin(4));

	// The chosen mode lights while the mode is on, and the modifier keys still name their own restriction.
	app.ui().move(window, {"", 0, ui::Point{leftAt.x + (unit / 2), leftAt.y}}, {"ctrl"});
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, ".panner-restriction[restriction=horizontal]")
				.at("attributes")
				.contains("checked");
		}));
	app.ui().move(window, {"", 0, ui::Point{leftAt.x + (unit / 2), leftAt.y + 1}}, {});
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, ".panner-restriction[restriction=independent]")
				.at("attributes")
				.contains("checked");
		}));
}

TEST_CASE("a stereo side takes the restrictions from its own position, not from the center's", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Pad"}, {"format", "stereo"}});
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", channel}, {"output", room}});
	REQUIRE(app.appUi().openPanner(channel) != nullptr);
	const Window window = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, window, 6); }));
	click(app, window, ".panner-restriction[restriction=independent]");
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, "#panner-top").at("attributes").value("restriction", std::string()) ==
				"independent";
		}));
	const auto centre = [&](const std::string& selector)
	{
		const Json box = element(app, window, selector).at("box");
		return ui::Point{box.at("x").get<int>() + (box.at("width").get<int>() / 2),
			box.at("y").get<int>() + (box.at("height").get<int>() / 2)};
	};
	const auto surround = [&](const char* key)
	{ return channelJson(app, channel).at("surround").at(key).get<double>(); };
	const auto setPosition = [&]
	{
		app.call("channel.set",
			{{"channel", channel}, {"output", room}, {"pan", 0.0}, {"surround", {{"front", 0.5}, {"width", 50.0}}}});
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json sides = elements(app, window, "#panner-top .panner-side");
				if (channelJson(app, channel).at("pan").get<double>() != 0.0 || surround("width") != 50.0 ||
					sides.size() != 2)
					return false;
				// The window follows what the channel now holds: with the width at 50 the sides sit half as far
				// apart as the view is wide, not in its corners as the default width 100 puts them.
				const Json view = element(app, window, "#panner-top").at("box");
				const int span =
					std::abs(sides.at(1).at("box").at("x").get<int>() - sides.at(0).at("box").at("x").get<int>());
				return span < (view.at("width").get<int>() * 3 / 4);
			}));
	};
	setPosition();
	// The sides are at (-0.5, 0.5) and (0.5, 0.5), so a room unit is the distance between them on screen.
	const ui::Point leftAt = centre("#panner-top .panner-side.left");
	const ui::Point rightAt = centre("#panner-top .panner-side.right");
	const int unit = rightAt.x - leftAt.x;
	REQUIRE(unit > 20);
	// Shift scales the movement down from the side's own position: the left side goes a tenth of the way from
	// (-0.5, 0.5) to (-0.9, 0.5), so to (-0.54, 0.5), and the right one stays. From the center it would go to
	// (-0.09, 0.5) instead, wide apart from where the mouse went.
	app.ui().drag(window, {"", 0, leftAt}, {"", 0, ui::Point{leftAt.x - ((4 * unit) / 10), leftAt.y}}, {"shift"});
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("pan").get<double>() < -0.01; }));
	CHECK(channelJson(app, channel).at("pan").get<double>() == Approx(-0.02).margin(0.02));
	CHECK(surround("width") == Approx(52.0).margin(2.0));
	CHECK(surround("front") == Approx(0.5).margin(0.02));
	// Ctrl/Cmd+Shift restricts the movement to the vertical from the side's own left-right position: the side keeps
	// its place across the room and follows the mouse down.
	setPosition();
	REQUIRE(app.waitUntil([&] { return std::abs(centre("#panner-top .panner-side.left").x - leftAt.x) <= 2; }));
	app.ui().drag(
		window, {"", 0, leftAt}, {"", 0, ui::Point{leftAt.x - ((4 * unit) / 10), leftAt.y + 20}}, {"ctrl", "shift"});
	REQUIRE(app.waitUntil([&] { return surround("front") < 0.45; }));
	CHECK(surround("width") == Approx(50.0).margin(2.0));
	CHECK(centre("#panner-top .panner-side.left").x == Approx(leftAt.x).margin(3));
}

TEST_CASE("without Position Left/Right Channels Independently a front corner drags the whole source", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Pad"}, {"format", "stereo"}});
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	// The default settings, front 1 and width 100, put the sides in the two front corners (p. 823).
	app.call("channel.set", {{"channel", channel}, {"output", room}});
	const Window mixer = openMixer(app, 1);
	const std::string view = strip(channel) + " panner.mixer-panner-view";
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, mixer, view + " .panner-side").size() == 2 &&
				element(app, mixer, view).at("visible").get<bool>();
		}));
	REQUIRE(app.appUi().openPanner(channel) != nullptr);
	const Window window = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, window, 6); }));
	const auto centre = [&](Window in, const std::string& selector)
	{
		const Json box = element(app, in, selector).at("box");
		return ui::Point{box.at("x").get<int>() + (box.at("width").get<int>() / 2),
			box.at("y").get<int>() + (box.at("height").get<int>() / 2)};
	};
	// Where a handle's middle is drawn: the panner centres the handle on the point it put it at (transform:
	// translate(-50%, -50%) in panner.rcss), and the box that ui.dom gives is the one before that transform, so the
	// box's upper left corner is the handle's middle, where centre takes the box to be its own size instead.
	const auto middle = [&](const std::string& selector)
	{
		const Json box = element(app, mixer, selector).at("box");
		return ui::Point{box.at("x").get<int>(), box.at("y").get<int>()};
	};
	const auto surround = [&](const char* key)
	{ return channelJson(app, channel).at("surround").at(key).get<double>(); };
	// The miniature's two front corners with the source in the middle, which it comes back to below.
	const ui::Point miniLeftAt = middle(view + " .panner-side.left");
	const ui::Point miniRightAt = middle(view + " .panner-side.right");
	const int miniUnit = miniRightAt.x - miniLeftAt.x;
	REQUIRE(miniUnit > 20);
	// In the window, a press at a front corner places the source there, and the drag moves the whole source a quarter
	// of the way in: the source ends at pan -0.5 with the width still 100, and its sides went with it, where a side
	// alone would give pan 0.25 and width 75. The drag's steps reach the engine one after another, so the source is
	// waited for where it ends.
	const ui::Point leftAt = centre(window, "#panner-top .panner-side.left");
	const ui::Point rightAt = centre(window, "#panner-top .panner-side.right");
	const int unit = rightAt.x - leftAt.x; // the sides are two room units apart here
	REQUIRE(unit > 40);
	app.ui().drag(window, {"", 0, leftAt}, {"", 0, ui::Point{leftAt.x + (unit / 4), leftAt.y}});
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("pan").get<double>() < -0.4; }));
	REQUIRE(app.waitUntil([&] { return std::abs(channelJson(app, channel).at("pan").get<double>() + 0.5) < 0.05; }));
	CHECK(channelJson(app, channel).at("pan").get<double>() == Approx(-0.5).margin(0.05));
	CHECK(surround("width") == Approx(100.0).margin(1.0));
	CHECK(surround("front") == Approx(1.0).margin(0.05));
	// The handle went with the mouse, and the right side a room unit right of it, as the width 100 says.
	CHECK(centre(window, "#panner-top .panner-handle").x == Approx(leftAt.x + (unit / 4)).margin(6));
	CHECK(centre(window, "#panner-top .panner-side.right").x == Approx(leftAt.x + ((3 * unit) / 4)).margin(8));
	// In the mixer's miniature, a press at the left front corner moves the source too, not its side alone. The source
	// starts in the middle again, so that the miniature shows its two front corners as it did first. The miniature
	// draws and reads the mouse with the same geometry as the window, so the same quarter of the room unit takes the
	// source to pan -0.5 and front 1, as in the window, with the width still 100, where one side alone would leave the
	// pan positive and the width at 75.
	app.call("channel.set", {{"channel", channel}, {"pan", 0.0}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return channelJson(app, channel).at("pan").get<double>() == 0.0 &&
				std::abs(middle(view + " .panner-side.left").x - miniLeftAt.x) <= 2 &&
				std::abs(middle(view + " .panner-side.right").x - miniRightAt.x) <= 2;
		}));
	app.ui().drag(mixer, {"", 0, miniLeftAt}, {"", 0, ui::Point{miniLeftAt.x + (miniUnit / 4), miniLeftAt.y}});
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("pan").get<double>() < -0.4; }));
	REQUIRE(app.waitUntil([&] { return std::abs(channelJson(app, channel).at("pan").get<double>() + 0.5) < 0.05; }));
	CHECK(channelJson(app, channel).at("pan").get<double>() == Approx(-0.5).margin(0.05));
	CHECK(surround("width") == Approx(100.0).margin(1.0));
	CHECK(surround("front") == Approx(1.0).margin(0.05));
}

TEST_CASE("the panner window's knobs, Reset and Bypass change the panner's settings", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Synth"}, {"format", "stereo"}});
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", channel}, {"output", room}});
	const size_t windowsBefore = app.shell().windows().size();
	REQUIRE(app.appUi().openPanner(channel) != nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().windows().size() == windowsBefore + 1; }));
	const Window pannerWindow = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, pannerWindow, 6); }));
	const auto value = [&](const char* key)
	{ return test::controlValue(app, pannerWindow, std::string("#panner-") + key); };
	const auto history = [&] { return app.call("history.get").at("position").get<int64_t>(); };
	// One knob for the pan and one for each of the panner's settings (reference manual pp. 816-820), with Object
	// Size for the Object Mode (p. 854); Elevation On/Off is the switch beside them.
	CHECK(elements(app, pannerWindow, "#panner knob[param]").size() == 17);
	CHECK(value("pan") == Approx(0.0));
	CHECK(value("front") == Approx(1.0));
	CHECK(value("height") == Approx(0.0));
	CHECK(value("width") == Approx(100.0));
	CHECK(value("rotation") == Approx(0.0));
	CHECK(value("centerDistribution") == Approx(0.0));
	CHECK(value("frontDivergence") == Approx(0.0));
	CHECK(value("sideDivergence") == Approx(0.0));
	CHECK(value("rearDivergence") == Approx(0.0));
	CHECK(value("heightDivergence") == Approx(0.0));
	CHECK(value("lfe") == Approx(0.0));
	CHECK(value("sourceSize") == Approx(0.0));
	CHECK(value("depth") == Approx(0.0));
	CHECK(value("signalHeight") == Approx(0.0));
	CHECK(value("tiltY") == Approx(0.0));
	CHECK(value("tiltX") == Approx(0.0));
	CHECK(has(element(app, pannerWindow, "#panner-elevation"), "checked"));

	// The knobs follow what the engine has.
	app.call("channel.set",
		{{"channel", channel}, {"pan", 0.25},
			{"surround",
				{{"front", -0.5}, {"height", 0.75}, {"width", 40.0}, {"rotation", -120.0}, {"centerDistribution", 30.0},
					{"frontDivergence", 10.0}, {"sideDivergence", 20.0}, {"rearDivergence", 30.0},
					{"heightDivergence", 40.0}, {"lfe", 50.0}, {"sourceSize", 60.0}, {"depth", 45.0},
					{"signalHeight", 25.0}, {"tiltY", -30.0}, {"tiltX", 15.0}, {"elevation", false}}}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return value("pan") == Approx(0.25) && value("front") == Approx(-0.5) && value("height") == Approx(0.75) &&
				value("width") == Approx(40.0) && value("rotation") == Approx(-120.0) &&
				value("centerDistribution") == Approx(30.0) && value("frontDivergence") == Approx(10.0) &&
				value("sideDivergence") == Approx(20.0) && value("rearDivergence") == Approx(30.0) &&
				value("heightDivergence") == Approx(40.0) && value("lfe") == Approx(50.0) &&
				value("sourceSize") == Approx(60.0) && value("depth") == Approx(45.0) &&
				value("signalHeight") == Approx(25.0) && value("tiltY") == Approx(-30.0) &&
				value("tiltX") == Approx(15.0) && !has(element(app, pannerWindow, "#panner-elevation"), "checked");
		}));
	// Elevation On/Off (p. 820) follows the engine: the switch shows what it is and its click sends it.
	const auto elevationOn = [&] { return has(element(app, pannerWindow, "#panner-elevation"), "checked"); };
	CHECK(!elevationOn());
	click(app, pannerWindow, "#panner-elevation");
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("surround").at("elevation") == true; }));
	REQUIRE(app.waitUntil(elevationOn));
	app.call("channel.set", {{"channel", channel}, {"surround", {{"elevation", false}}}});
	REQUIRE(app.waitUntil([&] { return !elevationOn(); }));

	// Dragging a knob changes its setting in one undo step, and the views follow.
	const int64_t beforeDrag = history();
	test::LateDrag drag(app, pannerWindow, "#panner-lfe");
	const double dragged = drag.move(20, 1);
	drag.release();
	REQUIRE(app.waitUntil([&]
		{ return channelJson(app, channel).at("surround").at("lfe").get<double>() == Approx(dragged).margin(0.001); }));
	CHECK(value("lfe") == Approx(dragged).margin(0.001));
	CHECK(history() == beforeDrag + 1);
	// The step is the one the string table names (#52, docs/features/localization.md).
	CHECK(app.call("history.get").at("steps").back().at("action").get<std::string>() ==
		app.appUi().strings().text("undo.panInSurround"));

	// Alt/Opt-click on Reset Parameters puts every setting back to its default in one undo step (p. 816).
	const int64_t beforeReset = history();
	app.ui().click(pannerWindow, {"#panner-reset", 0, std::nullopt}, ui::MouseButton::Left, 1, {"alt"});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json current = channelJson(app, channel);
			return current.at("pan").get<double>() == 0.0 && current.at("surround").at("front").get<double>() == 1.0 &&
				current.at("surround").at("height").get<double>() == 0.0 &&
				current.at("surround").at("width").get<double>() == 100.0 &&
				current.at("surround").at("rotation").get<double>() == 0.0 &&
				current.at("surround").at("centerDistribution").get<double>() == 0.0 &&
				current.at("surround").at("frontDivergence").get<double>() == 0.0 &&
				current.at("surround").at("sideDivergence").get<double>() == 0.0 &&
				current.at("surround").at("rearDivergence").get<double>() == 0.0 &&
				current.at("surround").at("heightDivergence").get<double>() == 0.0 &&
				current.at("surround").at("lfe").get<double>() == 0.0 &&
				current.at("surround").at("sourceSize").get<double>() == 0.0 &&
				current.at("surround").at("depth").get<double>() == 0.0 &&
				current.at("surround").at("signalHeight").get<double>() == 0.0 &&
				current.at("surround").at("tiltY").get<double>() == 0.0 &&
				current.at("surround").at("tiltX").get<double>() == 0.0 &&
				current.at("surround").at("elevation") == true;
		}));
	CHECK(history() == beforeReset + 1);
	REQUIRE(app.waitUntil(
		[&]
		{
			return value("pan") == Approx(0.0) && value("front") == Approx(1.0) && value("width") == Approx(100.0) &&
				value("rotation") == Approx(0.0) && value("lfe") == Approx(0.0) && value("sourceSize") == Approx(0.0);
		}));
	// Undoing the reset brings the settings back.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&]
		{ return channelJson(app, channel).at("surround").at("lfe").get<double>() == Approx(dragged).margin(0.001); }));
	// A plain click resets nothing.
	const Json beforePlain = channelJson(app, channel);
	click(app, pannerWindow, "#panner-reset");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(channelJson(app, channel).at("surround") == beforePlain.at("surround"));
	CHECK(channelJson(app, channel).at("pan") == beforePlain.at("pan"));

	// Bypass (p. 821) is the channel's pan bypass, on the button and from the engine.
	CHECK(!has(element(app, pannerWindow, "#panner-bypass"), "checked"));
	click(app, pannerWindow, "#panner-bypass");
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("panBypass") == true; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, pannerWindow, "#panner-bypass"), "checked"); }));
	app.call("channel.set", {{"channel", channel}, {"panBypass", false}});
	REQUIRE(app.waitUntil([&] { return !has(element(app, pannerWindow, "#panner-bypass"), "checked"); }));
	click(app, pannerWindow, "#panner-bypass");
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("panBypass") == true; }));
}

TEST_CASE("the panner's Object Mode shows speaker zones, Speaker Snap and Object Size for ADM objects", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Json added = app.call("track.add", {{"type", "audio"}, {"name", "Voice"}, {"channels", 1}});
	const uint64_t track = added.at("track").at("id").get<uint64_t>();
	const uint64_t channel = added.at("channel").at("id").get<uint64_t>();
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", channel}, {"output", room}});
	REQUIRE(app.appUi().openPanner(channel) != nullptr);
	const Window pannerWindow = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return elements(app, pannerWindow, "#panner-top .panner-speaker").size() == 6; }));
	const auto surround = [&] { return channelJson(app, channel).at("surround"); };
	const auto zones = [&] { return surround().at("objectZones"); };

	// Without an object using the track as its source there is no Object Mode.
	CHECK(!has(element(app, pannerWindow, "#panner"), "object-mode"));
	CHECK(!element(app, pannerWindow, "#panner .panner-object").at("visible").get<bool>());

	// Making the track a source track of an ADM object switches the panel to Object Mode (p. 853).
	const Json structure = app.call("adm.createFromTracks", {{"tracks", {track}}});
	const uint64_t object = structure.at("objects").at(0).at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return has(element(app, pannerWindow, "#panner"), "object-mode"); }));
	REQUIRE(
		app.waitUntil([&] { return element(app, pannerWindow, "#panner .panner-object").at("visible").get<bool>(); }));
	// All four speaker zones are active at first, shown as small squares around the top view.
	CHECK(elements(app, pannerWindow, "#panner-top .panner-zone").size() == 4);
	CHECK(elements(app, pannerWindow, "#panner-top .panner-zone.active").size() == 4);
	CHECK(zones() == Json::array({"front", "rear", "left", "right"}));

	// Select Object Zone toggles a speaker zone and its square.
	click(app, pannerWindow, ".panner-zone-toggle[objectzone=front]");
	REQUIRE(app.waitUntil([&] { return zones() == Json::array({"rear", "left", "right"}); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return !has(element(app, pannerWindow, "#panner-top .panner-zone[objectzone=front]"), "active") &&
				elements(app, pannerWindow, "#panner-top .panner-zone.active").size() == 3;
		}));
	// Toggling it again puts it back, in the zone list's order.
	const auto activeZones = [&] { return elements(app, pannerWindow, "#panner-top .panner-zone.active").size(); };
	click(app, pannerWindow, ".panner-zone-toggle[objectzone=front]");
	REQUIRE(app.waitUntil(
		[&] { return zones() == Json::array({"front", "rear", "left", "right"}) && activeZones() == 4; }));

	// The last active zone can't be switched off: its toggle stays on and the engine keeps it (p. 854).
	click(app, pannerWindow, ".panner-zone-toggle[objectzone=rear]");
	REQUIRE(app.waitUntil([&] { return zones() == Json::array({"front", "left", "right"}) && activeZones() == 3; }));
	click(app, pannerWindow, ".panner-zone-toggle[objectzone=left]");
	REQUIRE(app.waitUntil([&] { return zones() == Json::array({"front", "right"}) && activeZones() == 2; }));
	click(app, pannerWindow, ".panner-zone-toggle[objectzone=right]");
	REQUIRE(app.waitUntil([&] { return zones() == Json::array({"front"}) && activeZones() == 1; }));
	click(app, pannerWindow, ".panner-zone-toggle[objectzone=front]");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(zones() == Json::array({"front"}));
	REQUIRE(app.waitUntil(
		[&] { return has(element(app, pannerWindow, ".panner-zone-toggle[objectzone=front]"), "checked"); }));
	CHECK(activeZones() == 1);
	click(app, pannerWindow, ".panner-zone-toggle[objectzone=rear]");
	REQUIRE(app.waitUntil([&] { return zones() == Json::array({"front", "rear"}) && activeZones() == 2; }));
	click(app, pannerWindow, ".panner-zone-toggle[objectzone=left]");
	REQUIRE(app.waitUntil([&] { return zones() == Json::array({"front", "rear", "left"}) && activeZones() == 3; }));
	click(app, pannerWindow, ".panner-zone-toggle[objectzone=right]");
	REQUIRE(app.waitUntil(
		[&] { return zones() == Json::array({"front", "rear", "left", "right"}) && activeZones() == 4; }));

	// Speaker Snap disables Object Size, which has its own knob that follows the engine.
	CHECK(!element(app, pannerWindow, "#panner-objectSize").at("attributes").contains("disabled"));
	click(app, pannerWindow, "[param=\"surround.speakerSnap\"]");
	REQUIRE(app.waitUntil([&] { return surround().at("speakerSnap") == true; }));
	REQUIRE(app.waitUntil(
		[&] { return element(app, pannerWindow, "#panner-objectSize").at("attributes").contains("disabled"); }));
	click(app, pannerWindow, "[param=\"surround.speakerSnap\"]");
	REQUIRE(app.waitUntil([&] { return surround().at("speakerSnap") == false; }));
	REQUIRE(app.waitUntil(
		[&] { return !element(app, pannerWindow, "#panner-objectSize").at("attributes").contains("disabled"); }));
	app.call("channel.set", {{"channel", channel}, {"surround", {{"objectSize", 40.0}}}});
	REQUIRE(app.waitUntil([&] { return test::controlValue(app, pannerWindow, "#panner-objectSize") == Approx(40.0); }));

	// Removing the object leaves Object Mode.
	app.call("adm.remove", {{"objects", {object}}});
	REQUIRE(app.waitUntil([&] { return !has(element(app, pannerWindow, "#panner"), "object-mode"); }));
	REQUIRE(
		app.waitUntil([&] { return !element(app, pannerWindow, "#panner .panner-object").at("visible").get<bool>(); }));
}

TEST_CASE("the panner window disables the settings the channel and destination have no effect for", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Json monoAdded = app.call("track.add", {{"type", "audio"}, {"name", "Mono"}, {"format", "mono"}});
	const uint64_t monoChannel = monoAdded.at("channel").at("id").get<uint64_t>();
	const Json stereoAdded = app.call("track.add", {{"type", "audio"}, {"name", "Stereo"}, {"format", "stereo"}});
	const uint64_t stereoChannel = stereoAdded.at("channel").at("id").get<uint64_t>();
	const uint64_t room51 = app.call("bus.add", {{"direction", "output"}, {"name", "Room 5.1"}, {"format", "5.1"}})
								.at("bus")
								.at("id")
								.get<uint64_t>();
	const uint64_t room714 = app.call("bus.add", {{"direction", "output"}, {"name", "Room 7.1.4"}, {"format", "7.1.4"}})
								 .at("bus")
								 .at("id")
								 .get<uint64_t>();
	const uint64_t ambi = app.call("bus.add", {{"direction", "output"}, {"name", "Ambi"}, {"format", "1OA"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", monoChannel}, {"output", room51}});
	const size_t windowsBefore = app.shell().windows().size();
	REQUIRE(app.appUi().openPanner(monoChannel) != nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().windows().size() == windowsBefore + 1; }));
	const Window pannerWindow = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, pannerWindow, 6); }));
	const auto disabled = [&](const char* key)
	{ return element(app, pannerWindow, std::string("#panner-") + key).at("attributes").contains("disabled"); };
	const auto visible = [&](const char* key)
	{ return element(app, pannerWindow, std::string("#panner-") + key).at("visible").get<bool>(); };

	// The pan and the two position axes always count. Rear-Front Pan and Bottom-Top Pan show two decimals
	// (pp. 816-817).
	CHECK(!disabled("pan"));
	CHECK(!disabled("front"));
	CHECK(!element(app, pannerWindow, "#panner-front").at("attributes").contains("decimals"));
	CHECK(!element(app, pannerWindow, "#panner-height").at("attributes").contains("decimals"));

	// A mono channel has no sides to spread or rotate (pp. 816-817); on 5.1, which has no top speakers, Bottom-Top
	// Pan and Height Divergence do nothing (p. 818), and a speaker destination has no Ambisonics source size.
	CHECK(disabled("width"));
	CHECK(disabled("rotation"));
	CHECK(disabled("depth"));
	CHECK(disabled("signalHeight"));
	CHECK(disabled("tiltY"));
	CHECK(disabled("tiltX"));
	CHECK(disabled("height"));
	CHECK(disabled("heightDivergence"));
	CHECK(disabled("sourceSize"));
	CHECK(!disabled("centerDistribution"));
	CHECK(!disabled("frontDivergence"));
	CHECK(!disabled("sideDivergence"));
	CHECK(!disabled("rearDivergence"));
	CHECK(!disabled("lfe"));
	CHECK(!disabled("elevation"));

	// The extended display hides Bottom-Top Pan, the scale controls, the tilts and Elevation too (pp. 815, 818-820).
	for (const char* key : {"height", "heightDivergence", "depth", "signalHeight", "tiltY", "tiltX", "elevation"})
		CHECK(visible(key));
	click(app, pannerWindow, "[control=extended]");
	REQUIRE(app.waitUntil(
		[&]
		{
			return !visible("height") && !visible("heightDivergence") && !visible("depth") &&
				!visible("signalHeight") && !visible("tiltY") && !visible("tiltX") && !visible("elevation");
		}));
	CHECK(visible("front"));
	CHECK(visible("lfe"));
	click(app, pannerWindow, "[control=extended]");
	REQUIRE(app.waitUntil([&] { return visible("height") && visible("heightDivergence") && visible("depth"); }));

	// Changing the output while the window is open updates the knobs: 7.1.4 has top speakers and LFE.
	app.call("channel.set", {{"channel", monoChannel}, {"output", room714}});
	REQUIRE(app.waitUntil(
		[&] { return !disabled("height") && !disabled("heightDivergence") && speakersShown(app, pannerWindow, 12); }));
	CHECK(disabled("width"));
	CHECK(disabled("rotation"));
	CHECK(disabled("sourceSize"));
	CHECK(!disabled("lfe"));
	CHECK(!disabled("centerDistribution"));

	// An Ambisonics destination has no LFE, speaker divergences or center distribution; it does use height and the
	// source size.
	app.call("channel.set", {{"channel", monoChannel}, {"output", ambi}});
	REQUIRE(app.waitUntil([&] { return !disabled("sourceSize") && disabled("centerDistribution"); }));
	CHECK(disabled("width"));
	CHECK(disabled("rotation"));
	CHECK(!disabled("height"));
	CHECK(disabled("heightDivergence"));
	CHECK(disabled("frontDivergence"));
	CHECK(disabled("sideDivergence"));
	CHECK(disabled("rearDivergence"));
	CHECK(disabled("centerDistribution"));
	CHECK(disabled("lfe"));

	// A stereo channel on 7.1.4 can use every setting but the Ambisonics source size.
	app.call("channel.set", {{"channel", stereoChannel}, {"output", room714}});
	app.appUi().openPanner(stereoChannel);
	REQUIRE(app.waitUntil([&] { return !disabled("width") && disabled("sourceSize"); }));
	for (const char* key :
		{"pan", "front", "height", "width", "rotation", "centerDistribution", "frontDivergence", "sideDivergence",
			"rearDivergence", "heightDivergence", "lfe", "depth", "signalHeight", "tiltY", "tiltX", "elevation"})
	{
		INFO(key);
		CHECK(!disabled(key));
	}

	// On an Ambisonics bus, a stereo channel still has both sides, height and the source size, and loses the speaker
	// divergences, center distribution and LFE (pp. 817-818, 857).
	app.call("channel.set", {{"channel", stereoChannel}, {"output", ambi}});
	REQUIRE(app.waitUntil([&] { return !disabled("sourceSize") && disabled("centerDistribution"); }));
	CHECK(!disabled("width"));
	CHECK(!disabled("rotation"));
	CHECK(!disabled("height"));
	CHECK(!disabled("front"));
	CHECK(disabled("frontDivergence"));
	CHECK(disabled("sideDivergence"));
	CHECK(disabled("rearDivergence"));
	CHECK(disabled("heightDivergence"));
	CHECK(disabled("centerDistribution"));
	CHECK(disabled("lfe"));
	// Its sides still spread and tilt on an Ambisonics destination, which has the room's depth and height.
	CHECK(!disabled("depth"));
	CHECK(!disabled("signalHeight"));
	CHECK(!disabled("tiltY"));
	CHECK(!disabled("tiltX"));
	// Elevation off puts the source at the bottom, which leaves Bottom-Top Pan without an effect (p. 820).
	CHECK(!disabled("height"));
	app.call("channel.set", {{"channel", stereoChannel}, {"surround", {{"elevation", false}}}});
	REQUIRE(app.waitUntil([&] { return disabled("height"); }));
	app.call("channel.set", {{"channel", stereoChannel}, {"surround", {{"elevation", true}}}});
	REQUIRE(app.waitUntil([&] { return !disabled("height"); }));
}

TEST_CASE("the panner's drags apply the restrictions, the jump and the middle button", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", guitar.channel}, {"output", room}});
	const size_t windowsBefore = app.shell().windows().size();
	REQUIRE(app.appUi().openPanner(guitar.channel) != nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().windows().size() == windowsBefore + 1; }));
	const Window pannerWindow = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, pannerWindow, 6); }));
	const Json box = element(app, pannerWindow, "#panner-top").at("box");
	const int cx = box.at("x").get<int>() + (box.at("width").get<int>() / 2);
	const int cy = box.at("y").get<int>() + (box.at("height").get<int>() / 2);
	const int w = box.at("width").get<int>();
	const int h = box.at("height").get<int>();
	const auto pot = [](int x, int y) { return ui::Point{x, y}; };
	const auto waitKnobs = [&](double pan, double front)
	{
		const int angle = static_cast<int>(std::lround(std::atan2(pan, front) * 180.0 / 3.14159265358979323846));
		const int radius = static_cast<int>(std::lround(std::max(std::abs(pan), std::abs(front)) * 100.0));
		REQUIRE(app.waitUntil(
			[&]
			{
				return element(app, pannerWindow, "#panner-orbit").at("attributes").value("value", std::string()) ==
					std::to_string(angle) &&
					element(app, pannerWindow, "#panner-radius").at("attributes").value("value", std::string()) ==
					std::to_string(radius);
			}));
	};
	const auto setPosition = [&](double pan, double front, double height)
	{
		// A distinct position first, so that a view still showing an earlier value catches up before the target.
		app.call("channel.set",
			{{"channel", guitar.channel}, {"pan", 0.9}, {"surround", {{"front", -0.9}, {"height", 0.0}}}});
		waitKnobs(0.9, -0.9);
		app.call("channel.set",
			{{"channel", guitar.channel}, {"pan", pan}, {"surround", {{"front", front}, {"height", height}}}});
		waitKnobs(pan, front);
	};
	const auto drag = [&](int x1, int y1, int x2, int y2, const std::vector<std::string>& modifiers,
						  const std::function<bool(const Json&)>& done)
	{
		app.ui().drag(pannerWindow, {"", 0, pot(x1, y1)}, {"", 0, pot(x2, y2)}, modifiers);
		REQUIRE(app.appUi().binding().settle(std::chrono::seconds(5)));
		REQUIRE(app.waitUntil([&] { return done(channelJson(app, guitar.channel)); }));
	};

	// Horizontal Movements Only: the press keeps the front where the source was, and the drag changes the pan.
	setPosition(-0.5, 0.5, 0.0);
	drag(cx, cy, cx + (w / 8), cy - (h / 8), {"ctrl"},
		[&](const Json& channel) { return channel.at("pan").get<double>() > 0.0; });
	CHECK(channelJson(app, guitar.channel).at("surround").at("front").get<double>() == Approx(0.5).margin(0.01));

	// Vertical Movements Only: the press keeps the pan where the source was, and the drag changes the front.
	setPosition(-0.5, 0.5, 0.0);
	drag(cx, cy, cx + (w / 8), cy + (h / 4), {"ctrl", "shift"},
		[&](const Json& channel) { return channel.at("surround").at("front").get<double>() < 0.0; });
	CHECK(channelJson(app, guitar.channel).at("pan").get<double>() == Approx(-0.5).margin(0.01));

	// Diagonals: bottom left to top right keeps front - pan, the other keeps front + pan.
	setPosition(-0.2, 0.2, 0.0);
	drag(cx, cy, cx + (w / 10), cy - (h / 10), {"alt"},
		[&](const Json& channel) { return channel.at("pan").get<double>() > 0.1; });
	const Json diagonal = channelJson(app, guitar.channel);
	CHECK((diagonal.at("surround").at("front").get<double>() - diagonal.at("pan").get<double>()) ==
		Approx(0.4).margin(0.02));
	setPosition(-0.2, 0.2, 0.0);
	drag(cx, cy, cx + (w / 10), cy - (h / 10), {"alt", "shift"},
		[&](const Json& channel) { return channel.at("pan").get<double>() > 0.1; });
	const Json antidiagonal = channelJson(app, guitar.channel);
	CHECK((antidiagonal.at("surround").at("front").get<double>() + antidiagonal.at("pan").get<double>()) ==
		Approx(0.0).margin(0.02));

	// Shift scales the movement down.
	setPosition(0.0, 0.0, 0.0);
	drag(cx, cy, cx + (w / 10), cy - (h / 10), {},
		[](const Json& channel) { return channel.at("pan").get<double>() > 0.1; });
	const double normalPan = channelJson(app, guitar.channel).at("pan").get<double>();
	const double normalFront = channelJson(app, guitar.channel).at("surround").at("front").get<double>();
	setPosition(0.0, 0.0, 0.0);
	drag(cx, cy, cx + (w / 10), cy - (h / 10), {"shift"},
		[&](const Json& channel) { return channel.at("pan").get<double>() > 0.0; });
	const Json fine = channelJson(app, guitar.channel);
	CHECK(fine.at("pan").get<double>() == Approx(normalPan * 0.1).margin(0.02));
	CHECK(fine.at("surround").at("front").get<double>() == Approx(normalFront * 0.1).margin(0.02));

	// Jump to Positioning Handle moves in both directions, not only vertically.
	setPosition(-0.5, 0.5, 0.0);
	app.ui().drag(pannerWindow, {"", 0, pot(cx - (w / 10), cy + (h / 10))}, {"", 0, pot(cx + (w / 10), cy - (h / 10))},
		{"ctrl", "alt", "shift"});
	REQUIRE(app.appUi().binding().settle(std::chrono::seconds(5)));
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("pan").get<double>() > -0.4; }));
	const Json jumped = channelJson(app, guitar.channel);
	CHECK(jumped.at("pan").get<double>() > -0.4);
	CHECK(jumped.at("surround").at("front").get<double>() > 0.55);

	// The middle button drags the height in the top view, through Mousemove, not Drag.
	setPosition(0.0, 0.5, 0.0);
	app.ui().press(pannerWindow, {"", 0, pot(cx, cy)}, ui::MouseButton::Middle, {});
	app.ui().move(pannerWindow, {"", 0, pot(cx, cy - (h / 5))}, {});
	app.ui().release(pannerWindow, {"", 0, pot(cx, cy - (h / 5))}, ui::MouseButton::Middle, {});
	REQUIRE(app.appUi().binding().settle(std::chrono::seconds(5)));
	REQUIRE(app.waitUntil(
		[&] { return channelJson(app, guitar.channel).at("surround").at("height").get<double>() > 0.1; }));
	Json middle = channelJson(app, guitar.channel);
	CHECK(middle.at("pan").get<double>() == Approx(0.0).margin(0.01));
	CHECK(middle.at("surround").at("front").get<double>() == Approx(0.5).margin(0.01));
	CHECK(middle.at("surround").at("height").get<double>() > 0.1);

	// On a speaker destination the height stops at the floor.
	setPosition(0.0, 0.5, 0.3);
	app.ui().press(pannerWindow, {"", 0, pot(cx, cy)}, ui::MouseButton::Middle, {});
	app.ui().move(pannerWindow, {"", 0, pot(cx, cy + (h / 2))}, {});
	app.ui().release(pannerWindow, {"", 0, pot(cx, cy + (h / 2))}, ui::MouseButton::Middle, {});
	REQUIRE(app.appUi().binding().settle(std::chrono::seconds(5)));
	REQUIRE(app.waitUntil(
		[&] { return std::abs(channelJson(app, guitar.channel).at("surround").at("height").get<double>()) < 1e-6; }));

	// In the rear view the middle button drags the front instead.
	setPosition(0.0, 0.2, 0.2);
	const Json rearBox = element(app, pannerWindow, "#panner-rear").at("box");
	const int rx = rearBox.at("x").get<int>() + (rearBox.at("width").get<int>() / 2);
	const int ry = rearBox.at("y").get<int>() + (rearBox.at("height").get<int>() / 2);
	const int rh = rearBox.at("height").get<int>();
	app.ui().press(pannerWindow, {"", 0, pot(rx, ry)}, ui::MouseButton::Middle, {});
	app.ui().move(pannerWindow, {"", 0, pot(rx, ry - (rh / 5))}, {});
	app.ui().release(pannerWindow, {"", 0, pot(rx, ry - (rh / 5))}, ui::MouseButton::Middle, {});
	REQUIRE(app.appUi().binding().settle(std::chrono::seconds(5)));
	REQUIRE(
		app.waitUntil([&] { return channelJson(app, guitar.channel).at("surround").at("front").get<double>() > 0.3; }));
	middle = channelJson(app, guitar.channel);
	CHECK(middle.at("pan").get<double>() == Approx(0.0).margin(0.01));
	CHECK(middle.at("surround").at("height").get<double>() == Approx(0.2).margin(0.01));
}

TEST_CASE(
	"the panner's buttons sit around the room, with no buttons in Ambisonics and a stereo position handle", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Json mono = app.call("track.add", {{"type", "audio"}, {"name", "Lead"}, {"format", "mono"}});
	const uint64_t channel = mono.at("channel").at("id").get<uint64_t>();
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "7.1.4"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", channel}, {"output", room}});
	const size_t windowsBefore = app.shell().windows().size();
	REQUIRE(app.appUi().openPanner(channel) != nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().windows().size() == windowsBefore + 1; }));
	const Window pannerWindow = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, pannerWindow, 12); }));

	const auto overlaps = [](const Json& a, const Json& b)
	{
		const int ax = a.at("x").get<int>();
		const int ay = a.at("y").get<int>();
		const int aw = a.at("width").get<int>();
		const int ah = a.at("height").get<int>();
		const int bx = b.at("x").get<int>();
		const int by = b.at("y").get<int>();
		const int bw = b.at("width").get<int>();
		const int bh = b.at("height").get<int>();
		return ax < bx + bw && bx < ax + aw && ay < by + bh && by < ay + ah;
	};
	for (const char* viewId : {"#panner-top", "#panner-rear"})
	{
		INFO(viewId);
		const Json view = element(app, pannerWindow, viewId).at("box");
		const int vx = view.at("x").get<int>();
		const int vy = view.at("y").get<int>();
		const int vw = view.at("width").get<int>();
		const int vh = view.at("height").get<int>();
		const Json buttons = elements(app, pannerWindow, std::string(viewId) + " .panner-speaker");
		REQUIRE(buttons.size() == 12);
		for (size_t i = 0; i < buttons.size(); ++i)
		{
			const Json& button = buttons.at(i);
			const Json& box = button.at("box");
			CHECK(box.at("x").get<int>() >= vx);
			CHECK(box.at("y").get<int>() >= vy);
			CHECK(box.at("x").get<int>() + box.at("width").get<int>() <= vx + vw);
			CHECK(box.at("y").get<int>() + box.at("height").get<int>() <= vy + vh);
			for (size_t j = i + 1; j < buttons.size(); ++j)
			{
				INFO(button.at("attributes").at("speaker").get<std::string>()
					<< " overlaps " << buttons.at(j).at("attributes").at("speaker").get<std::string>());
				CHECK(!overlaps(box, buttons.at(j).at("box")));
			}
		}
		const Json handle = element(app, pannerWindow, std::string(viewId) + " .panner-handle").at("box");
		for (const Json& button : buttons)
		{
			INFO(button.at("attributes").at("speaker").get<std::string>() << " covers the handle");
			CHECK(!overlaps(handle, button.at("box")));
		}
		const Json lfe = element(app, pannerWindow, std::string(viewId) + " .panner-speaker[speaker=LFE]").at("box");
		CHECK(lfe.at("y").get<int>() + (lfe.at("height").get<int>() / 2) > vy + (vh / 2));
	}
	// In the rear view the floor is at the bottom: the source at height 0 sits in the lower half.
	const Json rearView = element(app, pannerWindow, "#panner-rear").at("box");
	const Json rearHandle = element(app, pannerWindow, "#panner-rear .panner-handle").at("box");
	CHECK(rearHandle.at("y").get<int>() + (rearHandle.at("height").get<int>() / 2) >
		rearView.at("y").get<int>() + (rearView.at("height").get<int>() / 2));
	// Speakers that shared a place before can be clicked now, also in the top view.
	click(app, pannerWindow, "#panner-top .panner-speaker[speaker=Tfl]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("speakerStates").at("Tfl").at("solo") == true; }));
	click(app, pannerWindow, "#panner-top .panner-speaker[speaker=Ls]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, channel).at("speakerStates").at("Ls").at("solo") == true; }));
	CHECK(channelJson(app, channel).at("speakerStates").at("Tfl").at("solo") == true);

	// A stereo source has its position handle as well as its sides; overview marks where an outside side plays.
	const Json stereoAdded = app.call("track.add", {{"type", "audio"}, {"name", "Synth"}, {"format", "stereo"}});
	const uint64_t stereo = stereoAdded.at("channel").at("id").get<uint64_t>();
	const uint64_t room51 = app.call("bus.add", {{"direction", "output"}, {"name", "Room 5.1"}, {"format", "5.1"}})
								.at("bus")
								.at("id")
								.get<uint64_t>();
	app.call("channel.set",
		{{"channel", stereo}, {"output", room51}, {"pan", 0.5}, {"surround", {{"width", 100.0}, {"rotation", 0.0}}}});
	app.appUi().openPanner(stereo);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json handle = elements(app, pannerWindow, "#panner-top .panner-handle");
			const Json left = elements(app, pannerWindow, "#panner-top .panner-side.left");
			const Json right = elements(app, pannerWindow, "#panner-top .panner-side.right");
			return handle.size() == 1 && handle.at(0).at("visible").get<bool>() && left.size() == 1 &&
				left.at(0).at("visible").get<bool>() && right.size() == 1 && right.at(0).at("visible").get<bool>();
		}));
	click(app, pannerWindow, "[control=overview]");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json right = elements(app, pannerWindow, "#panner-top .panner-effective.right");
			const Json left = elements(app, pannerWindow, "#panner-top .panner-effective.left");
			return right.size() == 1 && right.at(0).at("visible").get<bool>() && left.size() == 1 &&
				!left.at(0).at("visible").get<bool>();
		}));
	const Json view = element(app, pannerWindow, "#panner-top").at("box");
	const Json mark = element(app, pannerWindow, "#panner-top .panner-effective.right").at("box");
	CHECK(mark.at("x").get<int>() >= view.at("x").get<int>());
	CHECK(mark.at("y").get<int>() >= view.at("y").get<int>());
	CHECK(
		mark.at("x").get<int>() + mark.at("width").get<int>() <= view.at("x").get<int>() + view.at("width").get<int>());
	CHECK(mark.at("y").get<int>() + mark.at("height").get<int>() <=
		view.at("y").get<int>() + view.at("height").get<int>());
	// The overview line is a Curve: its points run from the wall mark to the side's handle, with the value counted from
	// the bottom.
	const auto curveOf = [&](const char* selector) -> ui::Curve*
	{ return dynamic_cast<ui::Curve*>(findElement(app, pannerWindow, selector)); };
	const auto screenPoint = [](const ui::CurvePoint& point)
	{ return std::pair<double, double>{point.position, 1.0 - point.value}; };
	const auto fractionOf = [&](const Json& box, const char* key, const char* origin, const char* extent)
	{ return (box.at(key).get<int>() - view.at(origin).get<int>()) / static_cast<double>(view.at(extent).get<int>()); };
	const auto checkLinePoint = [&](const ui::CurvePoint& point, const char* what)
	{
		INFO(what);
		const Json box = element(app, pannerWindow, what).at("box");
		const auto [x, y] = screenPoint(point);
		CHECK(x == Approx(fractionOf(box, "x", "x", "width")).margin(0.02));
		CHECK(y == Approx(fractionOf(box, "y", "y", "height")).margin(0.02));
	};
	auto* linesCurve = curveOf("#panner-top curve.panner-overview-lines");
	REQUIRE(linesCurve != nullptr);
	CHECK(linesCurve->virginTerritory());
	{
		const auto& points = linesCurve->points();
		REQUIRE(points.size() == 2);
		CHECK(points.at(1).terminator);
		checkLinePoint(points.at(0), "#panner-top .panner-effective.right");
		checkLinePoint(points.at(1), "#panner-top .panner-side.right");
	}
	// Turning the sides around brings the left side outside; its mark shows instead.
	app.call("channel.set", {{"channel", stereo}, {"surround", {{"rotation", 180.0}}}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json right = elements(app, pannerWindow, "#panner-top .panner-effective.right");
			const Json left = elements(app, pannerWindow, "#panner-top .panner-effective.left");
			return left.size() == 1 && left.at(0).at("visible").get<bool>() && right.size() == 1 &&
				!right.at(0).at("visible").get<bool>();
		}));
	linesCurve = curveOf("#panner-top curve.panner-overview-lines");
	REQUIRE(linesCurve != nullptr);
	{
		const auto& points = linesCurve->points();
		REQUIRE(points.size() == 2);
		CHECK(points.at(1).terminator);
		checkLinePoint(points.at(0), "#panner-top .panner-effective.left");
		checkLinePoint(points.at(1), "#panner-top .panner-side.left");
	}
	// Both sides outside at once make two separate lines, each ended with a terminator.
	app.call("channel.set",
		{{"channel", stereo}, {"pan", 0.5}, {"surround", {{"front", 0.5}, {"rotation", 53.13010235415598}}}});
	REQUIRE(app.waitUntil(
		[&]
		{
			auto* curve = curveOf("#panner-top curve.panner-overview-lines");
			if (curve == nullptr || curve->points().size() != 4)
				return false;
			const Json right = elements(app, pannerWindow, "#panner-top .panner-effective.right");
			const Json left = elements(app, pannerWindow, "#panner-top .panner-effective.left");
			return left.size() == 1 && left.at(0).at("visible").get<bool>() && right.size() == 1 &&
				right.at(0).at("visible").get<bool>();
		}));
	linesCurve = curveOf("#panner-top curve.panner-overview-lines");
	REQUIRE(linesCurve != nullptr);
	{
		const auto& points = linesCurve->points();
		REQUIRE(points.size() == 4);
		CHECK(points.at(1).terminator);
		CHECK(points.at(3).terminator);
	}

	// Ambisonics has no speaker buttons.
	const uint64_t ambi = app.call("bus.add", {{"direction", "output"}, {"name", "Ambi"}, {"format", "1OA"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", channel}, {"output", ambi}});
	app.appUi().openPanner(channel);
	REQUIRE(app.waitUntil([&] { return elements(app, pannerWindow, "#panner-top .panner-speaker").empty(); }));
	CHECK(elements(app, pannerWindow, "#panner-rear .panner-speaker").empty());
}

TEST_CASE("the panner's curves follow the handles and a height below the floor shows the floor", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added lead = addTrack(app, "audio", "Lead");
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "7.1.4"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", lead.channel}, {"output", room}});
	const size_t windowsBefore = app.shell().windows().size();
	REQUIRE(app.appUi().openPanner(lead.channel) != nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().windows().size() == windowsBefore + 1; }));
	const Window pannerWindow = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, pannerWindow, 12); }));

	const auto waitKnobs = [&](double pan, double front)
	{
		const int angle = static_cast<int>(std::lround(std::atan2(pan, front) * 180.0 / 3.14159265358979323846));
		const int radius = static_cast<int>(std::lround(std::max(std::abs(pan), std::abs(front)) * 100.0));
		REQUIRE(app.waitUntil(
			[&]
			{
				return element(app, pannerWindow, "#panner-orbit").at("attributes").value("value", std::string()) ==
					std::to_string(angle) &&
					element(app, pannerWindow, "#panner-radius").at("attributes").value("value", std::string()) ==
					std::to_string(radius);
			}));
	};
	const auto setPosition = [&](double pan, double front, double height)
	{
		app.call("channel.set",
			{{"channel", lead.channel}, {"pan", pan}, {"surround", {{"front", front}, {"height", height}}}});
		waitKnobs(pan, front);
	};
	const auto roomRect = [&](const char* viewId)
	{
		auto* curve =
			dynamic_cast<ui::Curve*>(findElement(app, pannerWindow, std::string(viewId) + " curve.panner-room"));
		REQUIRE(curve != nullptr);
		const std::vector<ui::CurvePoint>& points = curve->points();
		REQUIRE(points.size() == 5);
		CHECK(curve->virginTerritory());
		CHECK(points.at(4).terminator);
		std::array<double, 4> rect{2.0, 2.0, -1.0, -1.0}; // left, top, right, bottom as screen fractions
		for (const ui::CurvePoint& point : points)
		{
			rect[0] = std::min(rect[0], point.position);
			rect[2] = std::max(rect[2], point.position);
			rect[1] = std::min(rect[1], 1.0 - point.value);
			rect[3] = std::max(rect[3], 1.0 - point.value);
		}
		return rect;
	};
	const auto checkHandleCorner = [&](const char* viewId, double expectedX, double expectedY)
	{
		const Json view = element(app, pannerWindow, viewId).at("box");
		const Json handle = element(app, pannerWindow, std::string(viewId) + " .panner-handle").at("box");
		const double x =
			(handle.at("x").get<int>() - view.at("x").get<int>()) / static_cast<double>(view.at("width").get<int>());
		const double y =
			(handle.at("y").get<int>() - view.at("y").get<int>()) / static_cast<double>(view.at("height").get<int>());
		CHECK(x == Approx(expectedX).margin(0.02));
		CHECK(y == Approx(expectedY).margin(0.02));
	};

	// The room's outline points lie at the room's corners, where the handles at the walls are, in both views.
	setPosition(-1.0, -1.0, 0.0);
	for (const char* viewId : {"#panner-top", "#panner-rear"})
	{
		INFO(viewId);
		const std::array<double, 4> rect = roomRect(viewId);
		checkHandleCorner(viewId, rect[0], rect[3]);
	}
	const Json topAtFloor = element(app, pannerWindow, "#panner-top .panner-handle").at("box");
	const Json rearAtFloor = element(app, pannerWindow, "#panner-rear .panner-handle").at("box");
	// On a speaker destination a height below the floor shows the floor in both views, at the floor's handle size.
	setPosition(-1.0, 0.0, -1.0);
	const Json topBelowFloor = element(app, pannerWindow, "#panner-top .panner-handle").at("box");
	CHECK(topBelowFloor.at("width") == topAtFloor.at("width"));
	CHECK(topBelowFloor.at("height") == topAtFloor.at("height"));
	const Json rearViewBox = element(app, pannerWindow, "#panner-rear").at("box");
	const Json rearHandleBox = element(app, pannerWindow, "#panner-rear .panner-handle").at("box");
	CHECK(rearHandleBox.at("x") == rearAtFloor.at("x"));
	CHECK(rearHandleBox.at("y") == rearAtFloor.at("y"));
	CHECK(rearHandleBox.at("y").get<int>() >= rearViewBox.at("y").get<int>());
	CHECK(rearHandleBox.at("y").get<int>() + rearHandleBox.at("height").get<int>() <=
		rearViewBox.at("y").get<int>() + rearViewBox.at("height").get<int>());
	const std::array<double, 4> rearRect = roomRect("#panner-rear");
	checkHandleCorner("#panner-rear", rearRect[0], rearRect[3]);
}

TEST_CASE("a mixer strip's panner miniature gives its room the strip's width on 7.1.4", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added lead = addTrack(app, "audio", "Lead");
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "7.1.4"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", lead.channel}, {"output", room}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(lead.channel)).size() == 1; }));
	const std::string view = strip(lead.channel) + " panner.mixer-panner-view";
	REQUIRE(app.waitUntil([&] { return element(app, window, view).at("visible").get<bool>(); }));
	REQUIRE(app.waitUntil([&] { return findElement(app, window, view + " curve.panner-room") != nullptr; }));
	CHECK(elements(app, window, view + " .panner-speaker").empty());
	auto* curve = dynamic_cast<ui::Curve*>(findElement(app, window, view + " curve.panner-room"));
	REQUIRE(curve != nullptr);
	const std::vector<ui::CurvePoint>& points = curve->points();
	REQUIRE(points.size() == 5);
	CHECK(curve->virginTerritory());
	double left = 2.0;
	double right = -1.0;
	double top = 2.0;
	double bottom = -1.0;
	for (const ui::CurvePoint& point : points)
	{
		left = std::min(left, point.position);
		right = std::max(right, point.position);
		top = std::min(top, 1.0 - point.value);
		bottom = std::max(bottom, 1.0 - point.value);
	}
	CAPTURE(left, right, top, bottom);
	CHECK((right - left) >= 0.5);
	CHECK((bottom - top) >= 0.5);
}

TEST_CASE("a middle-button drag in a strip's panner miniature leaves the mixer unscrolled", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added lead = addTrack(app, "audio", "Lead");
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", lead.channel}, {"output", room}});
	for (int i = 2; i <= 24; ++i)
		addTrack(app, "audio", "Track " + std::to_string(i));
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, window, ".mixer-channel").size() >= 24; }));
	const std::string view = strip(lead.channel) + " panner.mixer-panner-view";
	REQUIRE(app.waitUntil([&] { return element(app, window, view).at("visible").get<bool>(); }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, view + " .panner-handle").size() == 1; }));
	Rml::Element* channels = findElement(app, window, ".mixer-channels");
	REQUIRE(channels != nullptr);
	REQUIRE(channels->GetScrollLeft() == 0.0F);
	const Json box = element(app, window, view).at("box");
	const int x = box.at("x").get<int>() + (box.at("width").get<int>() / 2);
	const int y = box.at("y").get<int>() + (box.at("height").get<int>() / 2);
	const int h = box.at("height").get<int>();
	app.ui().press(window, {"", 0, ui::Point{x, y}}, ui::MouseButton::Middle, {});
	app.ui().move(window, {"", 0, ui::Point{x + 120, y - (h / 4)}}, {});
	for (int i = 0; i < 20; ++i)
		app.shell().step(std::chrono::milliseconds(10));
	CHECK(findElement(app, window, ".mixer-channels")->GetScrollLeft() == 0.0F);
	app.ui().release(window, {"", 0, ui::Point{x + 120, y - (h / 4)}}, ui::MouseButton::Middle, {});
	REQUIRE(
		app.waitUntil([&] { return channelJson(app, lead.channel).at("surround").at("height").get<double>() > 0.05; }));
}

TEST_CASE("a stereo channel's pan control menu chooses the balance or combined panner", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Json monoAdded = app.call("track.add", {{"type", "audio"}, {"name", "Mono"}, {"format", "mono"}});
	const uint64_t mono = monoAdded.at("channel").at("id").get<uint64_t>();
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	const auto control = [&](uint64_t channel, const char* param)
	{ return strip(channel) + " [param=\"" + param + "\"]"; };
	const auto openMenu = [&](Window which, uint64_t channel, const char* param)
	{
		app.ui().click(which, {control(channel, param), 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil([&] { return has(element(app, which, "#mixer-panner-menu"), "open"); }));
	};
	const auto checked = [&](Window which, const char* mode)
	{
		return has(
			element(app, which, std::string("#mixer-panner-menu menuitem[panner-mode=") + mode + "]"), "checked");
	};
	const auto history = [&] { return app.call("history.get").at("position").get<int64_t>(); };

	// Balance by default. Choosing it again changes nothing.
	openMenu(window, guitar.channel, "pan");
	CHECK(checked(window, "balance"));
	CHECK(!checked(window, "combined"));
	const int64_t before = history();
	click(app, window, "#mixer-panner-menu menuitem[panner-mode=balance]");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(history() == before);
	CHECK(channelJson(app, guitar.channel).at("panner") == "balance");

	// Combined: one undo step and the strip shows the two controls.
	openMenu(window, guitar.channel, "pan");
	click(app, window, "#mixer-panner-menu menuitem[panner-mode=combined]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("panner") == "combined"; }));
	CHECK(history() == before + 1);
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, control(guitar.channel, "panLeft")).at("visible").get<bool>(); }));
	CHECK(!element(app, window, control(guitar.channel, "pan")).at("visible").get<bool>());

	// The menu opens from either combined control with Combined checked, and Balance switches back.
	openMenu(window, guitar.channel, "panLeft");
	CHECK(checked(window, "combined"));
	CHECK(!checked(window, "balance"));
	click(app, window, "#mixer-panner-menu menuitem[panner-mode=balance]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("panner") == "balance"; }));
	CHECK(history() == before + 2);
	REQUIRE(
		app.waitUntil([&] { return element(app, window, control(guitar.channel, "pan")).at("visible").get<bool>(); }));

	// Another client's change shows the next time the menu opens.
	app.call("channel.set", {{"channel", guitar.channel}, {"panner", "combined"}});
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, control(guitar.channel, "panLeft")).at("visible").get<bool>(); }));
	openMenu(window, guitar.channel, "panRight");
	CHECK(checked(window, "combined"));
	click(app, window, "#mixer-panner-menu menuitem[panner-mode=combined]"); // already combined: no change
	app.shell().step(std::chrono::milliseconds(0));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("panner") == "balance"; }));
	app.call("history.redo");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("panner") == "combined"; }));

	// Mono channels have no stereo panner menu.
	app.ui().click(window, {control(mono, "pan"), 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!has(element(app, window, "#mixer-panner-menu"), "open"));

	// The channel settings window has the same menu.
	app.appUi().trackList()->select({guitar.track});
	app.keys().run("window.channelSettings", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().channelSettings() != nullptr; }));
	const Window settings = app.appUi().channelSettingsWindow();
	REQUIRE(app.waitUntil([&] { return elements(app, settings, control(guitar.channel, "panRight")).size() == 1; }));
	openMenu(settings, guitar.channel, "panRight");
	CHECK(checked(settings, "combined"));
	click(app, settings, "#mixer-panner-menu menuitem[panner-mode=balance]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("panner") == "balance"; }));
}

TEST_CASE("the mixer's Quick Controls section assigns parameters to slots and changes their values", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added keys = addTrack(app, "audio", "Keys");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));
	const std::string section = strip(keys.channel) + " [section=quickControls]";
	const auto slot = [](size_t number) { return "select[control=quickControl-" + std::to_string(number) + "]"; };
	const auto value = [](size_t number) { return "[control=quickControl-" + std::to_string(number) + "-value]"; };
	const auto quickControls = [&]
	{ return app.call("quickControl.list", {{"track", keys.track}}).at("quickControls"); };
	const auto select = [&](const std::string& selector)
	{ return dynamic_cast<Rml::ElementFormControlSelect*>(findElement(app, window, selector)); };
	const Json volume = {{"type", "volume"}};
	const Json mute = {{"type", "mute"}};

	// The section is hidden until Set up Window Layout shows it (reference manual p. 495), and only the track's strip
	// has it: busses have no quick controls.
	CHECK(has(element(app, window, section), "hidden"));
	CHECK(elements(app, window, ".mixer-channel[type=input] [section=quickControls]").empty());
	click(app, window, "#mixer-layout");
	CHECK(elements(app, window, "#mixer-layout-pane [setup-section=quickControls]").size() == 1);
	click(app, window, "#mixer-layout-pane [setup-section=quickControls]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, section), "hidden"); }));
	app.ui().key(window, "Escape");

	// The slots start empty, with the track's parameters to assign in each list.
	REQUIRE(app.waitUntil([&] { return select(section + " " + slot(0)) != nullptr; }));
	REQUIRE(app.waitUntil([&] { return select(section + " " + slot(0))->GetNumOptions() > 1; }));
	CHECK(element(app, window, section + " " + slot(0)).at("attributes").value("value", "x").empty());
	CHECK(elements(app, window, section + " " + value(0)).empty());

	// Assign Volume to the first slot; its value field shows. A value typed into the field changes the parameter in one
	// undo step.
	select(section + " " + slot(0))->SetValue(volume.dump());
	REQUIRE(app.waitUntil([&] { return quickControls().at(0).at("target") == volume; }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, section + " valuefield" + value(0)).size() == 1; }));
	const int64_t history = app.call("history.get").at("position").get<int64_t>();
	const std::string field = section + " valuefield" + value(0);
	app.ui().click(window, {field, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().key(window, "Mod+A");
	app.ui().text(window, "-6");
	app.ui().key(window, "Enter");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return channelJson(app, keys.channel).at("volume") == -6.0; }));
	CHECK(app.call("history.get").at("position").get<int64_t>() == history + 1);
	REQUIRE(app.waitUntil([&] { return element(app, window, field).at("attributes").value("value", "") == "-6"; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return channelJson(app, keys.channel).at("volume") == 0.0; }));
	CHECK(app.waitUntil([&] { return element(app, window, field).at("attributes").value("value", "") == "0"; }));

	// A stepped parameter gets a drop-down list of its options, and picking one sends parameter.set.
	REQUIRE(app.waitUntil([&] { return select(section + " " + slot(0))->GetValue() == volume.dump(); }));
	select(section + " " + slot(1))->SetValue(mute.dump());
	REQUIRE(app.waitUntil([&] { return quickControls().at(1).at("target") == mute; }));
	REQUIRE(app.waitUntil([&] { return select(section + " select" + value(1)) != nullptr; }));
	REQUIRE(app.waitUntil([&] { return select(section + " select" + value(1))->GetNumOptions() == 2; }));
	select(section + " select" + value(1))->SetValue("On");
	REQUIRE(app.waitUntil([&] { return channelJson(app, keys.channel).at("mute") == true; }));
	CHECK(element(app, window, section + " select" + value(1)).at("attributes").value("value", "") == "On");

	// No Parameter clears a slot.
	select(section + " " + slot(1))->SetValue("");
	REQUIRE(app.waitUntil([&] { return quickControls().at(1).at("target").is_null(); }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, section + " " + value(1)).empty(); }));

	// Another client's assignments and values show, and quickControl.clear empties every slot.
	app.call("quickControl.assign", {{"track", keys.track}, {"slot", 2}, {"target", mute}});
	REQUIRE(app.waitUntil([&] { return select(section + " " + slot(2))->GetValue() == mute.dump(); }));
	app.call("quickControl.set", {{"track", keys.track}, {"slot", 0}, {"value", -12.0}});
	REQUIRE(app.waitUntil([&] { return channelJson(app, keys.channel).at("volume") == -12.0; }));
	CHECK(app.waitUntil([&] { return element(app, window, field).at("attributes").value("value", "") == "-12"; }));
	app.call("quickControl.clear", {{"track", keys.track}});
	REQUIRE(app.waitUntil([&] { return quickControls().at(0).at("target").is_null(); }));
	CHECK(app.waitUntil([&] { return select(section + " " + slot(0))->GetValue().empty(); }));
	CHECK(select(section + " " + slot(2))->GetValue().empty());
}

TEST_CASE("the mixer's Quick Controls header menu shows the slots combined or separate", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added keys = addTrack(app, "audio", "Keys");
	const Added bass = addTrack(app, "audio", "Bass");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	const std::string section = strip(keys.channel) + " [section=quickControls]";
	const std::string other = strip(bass.channel) + " [section=quickControls]";
	const std::string header = section + " .mixer-quick-controls-header";
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=quickControls]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, section), "hidden"); }));
	app.ui().key(window, "Escape");
	REQUIRE(app.waitUntil([&] { return elements(app, window, header).size() == 1; }));
	CHECK(element(app, window, header).at("text") == "Quick Controls");
	const Json volume = {{"type", "volume"}};
	app.call("quickControl.assign", {{"track", keys.track}, {"slot", 0}, {"target", volume}});
	const std::string destination = section + " select[control=quickControl-0]";
	const std::string value = section + " valuefield[control=quickControl-0-value]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, value).size() == 1; }));
	const std::string items = "#mixer-quickcontrols-menu ";
	const auto openMenu = [&]
	{
		app.ui().click(window, {header, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-quickcontrols-menu"), "open"); }));
		app.ui().move(window, {items + "menuitem[submenu=quickControlsView]", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil(
			[&] { return elements(app, window, items + "menuitem[quick-controls-view=combined]").size() == 1; }));
	};
	const auto checked = [&](const std::string& selector) { return has(element(app, window, selector), "checked"); };
	const auto y = [&](const std::string& selector) { return element(app, window, selector).at("box").at("y"); };

	// Separate Destination & Value is the default: the section is not .combined, and its destination and value are
	// stacked.
	CHECK(!has(element(app, window, section), "combined"));
	CHECK(y(value).get<double>() > y(destination).get<double>());
	openMenu();
	CHECK(element(app, window, items + "menuitem[submenu=quickControlsView]")
			  .at("text")
			  .get<std::string>()
			  .rfind("Show Quick Controls as", 0) == 0);
	CHECK(element(app, window, items + "menuitem[quick-controls-view=combined]").at("text") ==
		"Combined Destination & Value");
	CHECK(element(app, window, items + "menuitem[quick-controls-view=separate]").at("text") ==
		"Separate Destination & Value");
	CHECK(checked(items + "menuitem[quick-controls-view=separate]"));
	CHECK(!checked(items + "menuitem[quick-controls-view=combined]"));

	// Choosing Combined shows destination and value together, on one row, in every strip's section, as view state
	// without an undo step.
	const int64_t history = app.call("history.get").at("position").get<int64_t>();
	click(app, window, items + "menuitem[quick-controls-view=combined]");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, section), "combined"); }));
	CHECK(has(element(app, window, other), "combined"));
	CHECK(checked(items + "menuitem[quick-controls-view=combined]"));
	CHECK(!checked(items + "menuitem[quick-controls-view=separate]"));
	CHECK(std::abs(y(value).get<double>() - y(destination).get<double>()) < 1.0);
	CHECK(app.call("history.get").at("position").get<int64_t>() == history);

	// Separate Destination & Value stacks them again.
	openMenu();
	click(app, window, items + "menuitem[quick-controls-view=separate]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, section), "combined"); }));
	CHECK(!has(element(app, window, other), "combined"));
	CHECK(checked(items + "menuitem[quick-controls-view=separate]"));
	CHECK(!checked(items + "menuitem[quick-controls-view=combined]"));
	CHECK(y(value).get<double>() > y(destination).get<double>());
	CHECK(app.call("history.get").at("position").get<int64_t>() == history);
}

TEST_CASE("the mixer's Quick Controls header menu shows the automated assignments", "[ui]")
{
	// Reference manual pp. 1012-1013: Show Automated QC Assignments opens the automation tracks of the assigned
	// parameters with points, and of volume whether or not it has a lane, also from the mixer's section.
	test::UiApp app({1200, 900});
	ui::EventDisplay& display = app.appUi().showProject();
	const Added keys = addTrack(app, "audio", "Keys");
	const Added bass = addTrack(app, "audio", "Bass");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	const std::string section = strip(keys.channel) + " [section=quickControls]";
	const std::string header = section + " .mixer-quick-controls-header";
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=quickControls]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, section), "hidden"); }));
	app.ui().key(window, "Escape");
	REQUIRE(app.waitUntil([&] { return elements(app, window, header).size() == 1; }));

	const Json volume = {{"type", "volume"}};
	const Json pan = {{"type", "pan"}};
	const Json mute = {{"type", "mute"}};
	const Json bassPan = {{"type", "pan"}, {"track", bass.track}};
	app.call("quickControl.assign", {{"track", keys.track}, {"slot", 0}, {"target", volume}});
	app.call("quickControl.assign", {{"track", keys.track}, {"slot", 1}, {"target", pan}});
	app.call("quickControl.assign", {{"track", keys.track}, {"slot", 2}, {"target", mute}});
	app.call("quickControl.assign", {{"track", keys.track}, {"slot", 3}, {"target", bassPan}});
	const uint64_t panLane =
		app.call("automationLane.add", {{"track", keys.track}, {"target", pan}}).at("lane").at("id").get<uint64_t>();
	app.call("automationPoint.add", {{"lane", panLane}, {"points", {{{"position", 0}, {"value", 0.5}}}}});
	const uint64_t muteLane =
		app.call("automationLane.add", {{"track", keys.track}, {"target", mute}}).at("lane").at("id").get<uint64_t>();
	const uint64_t bassLane =
		app.call("automationLane.add", {{"track", bass.track}, {"target", pan}}).at("lane").at("id").get<uint64_t>();
	app.call("automationPoint.add", {{"lane", bassLane}, {"points", {{{"position", 0}, {"value", -0.5}}}}});
	REQUIRE(app.waitUntil([&] { return !display.automationShown(keys.track); }));
	REQUIRE(app.waitUntil([&] { return !display.automationShown(bass.track); }));
	const auto select = [&](const std::string& selector)
	{ return dynamic_cast<Rml::ElementFormControlSelect*>(findElement(app, window, selector)); };
	REQUIRE(app.waitUntil(
		[&]
		{
			const Rml::ElementFormControlSelect* list = select(section + " select[control=quickControl-3]");
			return list != nullptr && list->GetValue() == bassPan.dump();
		}));

	const std::string items = "#mixer-quickcontrols-menu ";
	app.ui().click(window, {header, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-quickcontrols-menu"), "open"); }));
	CHECK(element(app, window, items + "menuitem[quick-controls-show-automated]").at("text") ==
		"Show Automated QC Assignments");
	const int64_t history = app.call("history.get").at("position").get<int64_t>();
	click(app, window, items + "menuitem[quick-controls-show-automated]");

	// The pan lane with its point and volume without a lane (unadded), not the mute lane without points; the other
	// track's parameter opens on that track's lane.
	const auto lanesOn = [&](uint64_t track)
	{
		std::vector<uint64_t> found;
		const auto& automation = display.laneAutomation();
		for (size_t i = 0; i < automation.size(); ++i)
			if (automation[i] != 0 && display.laneTracks().at(i) == track)
				found.push_back(automation[i]);
		return found;
	};
	REQUIRE(app.waitUntil([&] { return lanesOn(keys.track).size() == 2 && lanesOn(bass.track).size() == 1; }));
	const std::vector<uint64_t> lanes = lanesOn(keys.track);
	CHECK(std::count(lanes.begin(), lanes.end(), panLane) == 1);
	CHECK(std::count(lanes.begin(), lanes.end(), muteLane) == 0);
	const auto unadded =
		std::find_if(lanes.begin(), lanes.end(), [&](uint64_t lane) { return display.unaddedLane(lane) != nullptr; });
	REQUIRE(unadded != lanes.end());
	CHECK(display.unaddedLane(*unadded)->at("target") == volume);
	CHECK(lanesOn(bass.track) == std::vector<uint64_t>{bassLane});
	CHECK(app.call("history.get").at("position").get<int64_t>() == history);
}

TEST_CASE("the mixer's Quick Controls header and menu are translated in pseudo mode", "[ui]")
{
	test::UiApp app({1200, 900}, true);
	app.appUi().showProject();
	const Added keys = addTrack(app, "audio", "Keys");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));
	const std::string section = strip(keys.channel) + " [section=quickControls]";
	const std::string header = section + " .mixer-quick-controls-header";
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=quickControls]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, section), "hidden"); }));
	app.ui().key(window, "Escape");
	const auto audit = [&](const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(found.dump());
		CHECK(test::translatedTree(found[0]));
	};
	audit(header);
	app.ui().click(window, {header, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-quickcontrols-menu"), "open"); }));
	app.ui().move(window, {"#mixer-quickcontrols-menu menuitem[submenu=quickControlsView]", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json combined =
				elements(app, window, "#mixer-quickcontrols-menu menuitem[quick-controls-view=combined]");
			return combined.size() == 1 && combined[0].at("visible") == true;
		}));
	audit("#mixer-quickcontrols-menu");
}

TEST_CASE("the mixer's strips, tabs, toolbar and menus have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1200, 900}, true);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added reverb = addTrack(app, "effect", "Reverb");
	const Added keys = addTrack(app, "midi", "Keys");
	addTrack(app, "instrument", "Synth");
	const Added band = addTrack(app, "vca", "Band");
	const uint64_t output = bus(app, "output");
	app.call("linkGroup.add", {{"channels", {guitar.channel}}, {"name", "Rhythm"}, {"vca", band.channel}});
	app.call("linkGroup.add", {{"channels", {guitar.channel}}, {"name", "Solo"}});
	app.call("cue.add", {{"name", "Singer"}});
	app.call("channel.set",
		{{"channel", guitar.channel},
			{"sends", {{{"send", 1}, {"destination", reverb.channel}, {"on", true}, {"level", -6.0}}}}});
	app.call("channel.set", {{"channel", guitar.channel}, {"volume", -3.0}});
	app.call("mixer.saveSnapshot", {{"name", "Verse"}});
	app.call("settings.set", {{"key", "mixer.showTrimAutomation"}, {"value", true}});
	const Window window = openMixer(app, 1);
	app.shell().setBounds(*window, {0, 0, 1200, 900});
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 7; }));

	const auto audit = [&](const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found[0].dump());
		CHECK(test::translatedTree(found[0]));
	};
	const auto openMenu = [&](const std::string& button, const std::string& menu)
	{
		click(app, window, button);
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json found = elements(app, window, menu);
				return found.size() == 1 && has(found[0], "open");
			}));
	};
	const auto openPopup = [&](const std::string& target, const std::string& menu)
	{
		INFO(target << " -> " << menu);
		app.ui().click(window, {target, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json found = elements(app, window, menu);
				return found.size() == 1 && has(found[0], "open");
			}));
	};
	const auto closeMenu = [&]
	{
		app.ui().key(window, "Escape");
		app.shell().step(std::chrono::milliseconds(0));
	};

	// A snapshot saved with the toolbar is selected, so that the menu's named update item shows too.
	click(app, window, "#mixer-save-snapshot");
	REQUIRE(app.waitUntil([&] { return app.call("mixer.snapshots").at("snapshots").size() == 2; }));

	audit(".mixer-toolbar");
	for (const auto& [button, menu] :
		{std::pair{"#mixer-filter", "#mixer-filter-menu"}, std::pair{"#mixer-agents", "#mixer-agents-menu"},
			std::pair{"#mixer-find", "#mixer-find-menu"}, std::pair{"#mixer-functions", "#mixer-functions-menu"},
			std::pair{"#mixer-snapshot-functions", "#mixer-snapshot-menu"}})
	{
		INFO(button);
		openMenu(button, menu);
		if (std::string_view(menu) == "#mixer-snapshot-menu")
			REQUIRE(app.waitUntil([&]
				{ return elements(app, window, "#mixer-snapshot-menu menuitem[snapshot-recall=\"1\"]").size() == 1; }));
		audit(menu);
		closeMenu();
	}
	openMenu("#mixer-functions", "#mixer-functions-menu");
	app.ui().move(window, {"#mixer-functions-menu menuitem[submenu=meters]", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#mixer-functions-menu menuitem[meter=holdPeaks]");
			return found.size() == 1 && found[0].at("visible") == true;
		}));
	audit("#mixer-functions-menu");
	closeMenu();
	const std::string name = strip(guitar.channel) + " .mixer-channel-name";
	openPopup(name, "#mixer-channel-menu");
	audit("#mixer-channel-menu");
	closeMenu();
	const Json channelsBox = element(app, window, ".mixer-channels").at("box");
	app.ui().click(window,
		{"", 0,
			ui::Point{channelsBox.at("x").get<int>() + channelsBox.at("width").get<int>() - 4,
				channelsBox.at("y").get<int>() + 4}},
		ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "#mixer-channels-menu");
			return found.size() == 1 && has(found[0], "open");
		}));
	audit("#mixer-channels-menu");
	closeMenu();
	openPopup(strip(guitar.channel) + " [param=\"pan\"]", "#mixer-panner-menu");
	audit("#mixer-panner-menu");
	closeMenu();
	openMenu(strip(guitar.channel) + " .mixer-link", "#mixer-link-menu");
	audit("#mixer-link-menu");
	closeMenu();

	// Show every section of the audio strip, so that its controls, labels and option lists are visible.
	click(app, window, "#mixer-layout");
	for (const char* section :
		{"routing", "sends", "directRouting", "cueSends", "pre", "eq", "strip", "latency", "quickControls"})
	{
		const std::string inStrip = strip(guitar.channel) + " [section=" + section + "]";
		if (elements(app, window, inStrip).size() == 1 && has(element(app, window, inStrip), "hidden"))
		{
			click(app, window, std::string("#mixer-layout-pane [setup-section=") + section + "]");
			REQUIRE(app.waitUntil([&] { return !has(element(app, window, inStrip), "hidden"); }));
		}
	}
	audit("#mixer-layout-pane");
	closeMenu();
	for (const uint64_t channel : {guitar.channel, keys.channel, band.channel, output})
		audit(strip(channel));
	openPopup(strip(guitar.channel) + " [param=\"sends.1.preFader\"]", "#mixer-send-slot-menu");
	audit("#mixer-send-slot-menu");
	closeMenu();
	openPopup(strip(guitar.channel) + " [section=directRouting]", "#mixer-direct-routing-menu");
	audit("#mixer-direct-routing-menu");
	closeMenu();
}

TEST_CASE("the mixer window's panels have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1200, 900}, true);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	app.call("channel.set", {{"channel", guitar.channel}, {"volume", -3.0}});
	app.call("mixer.saveSnapshot", {{"name", "Verse"}});
	const Window window = openMixer(app, 1);
	app.shell().setBounds(*window, {0, 0, 1200, 900});
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));
	const auto audit = [&](const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found[0].dump());
		CHECK(test::translatedTree(found[0]));
	};

	ui::Docking& docking = app.appUi().docking();
	docking.setVisible("mixer1", "left", true);
	docking.open("mixer1Snapshots");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return elements(app, window, ".mixer-snapshots-toolbar").size() == 1; }));
	click(app, window, ".mixer-snapshots listitem[value=\"1\"]");
	REQUIRE(app.waitUntil(
		[&]
		{
			return !element(app, window, "#mixer-snapshot-recall")
						.value("attributes", Json::object())
						.contains("disabled");
		}));
	audit(".mixer-snapshots-toolbar");
	audit(".mixer-snapshots");
	audit(".mixer-snapshot-notes-label");
	audit("#mixer-snapshot-recall");

	docking.showTab("mixer1Visibility");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return !elements(app, window, ".mixer-visibility-item").empty(); }));
	audit(".mixer-visibility-toolbar");
	audit(".mixer-visibility");

	docking.showTab("mixer1Zones");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return !elements(app, window, ".mixer-zone-item").empty(); }));
	audit(".mixer-zones");

	docking.showTab("mixer1History");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return !elements(app, window, ".mixer-history-step").empty(); }));
	audit(".mixer-history-list");
}

TEST_CASE(
	"the sends section picks a send's destination, switches it on and before the fader and sets its level", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added reverb = addTrack(app, "effect", "Reverb");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	const auto control = [&](uint64_t channel, const std::string& param)
	{ return strip(channel) + " [param=\"" + param + "\"]"; };
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=sends]");
	REQUIRE(app.waitUntil(
		[&] { return !has(element(app, window, strip(guitar.channel) + " [section=sends]"), "hidden"); }));
	app.ui().key(window, "Escape");
	const auto send = [&] { return channelJson(app, guitar.channel).at("sends")[1]; };

	// The destinations are No Destination and the group and effect channels: Reverb comes next.
	click(app, window, control(guitar.channel, "sends.2.destination"));
	app.ui().key(window, "Down");
	click(app, window, control(guitar.channel, "sends.2.destination"));
	REQUIRE(app.waitUntil([&] { return send().at("destination") == reverb.channel; }));
	click(app, window, control(guitar.channel, "sends.2.on"));
	click(app, window, control(guitar.channel, "sends.2.preFader"));
	REQUIRE(app.waitUntil([&] { return send().at("preFader") == true; }));
	CHECK(send().at("on") == true);
	app.ui().wheel(window, {control(guitar.channel, "sends.2.level"), 0, std::nullopt}, 0.0F, 5.0F);
	REQUIRE(app.waitUntil([&] { return send().at("level") < 0.0; }));
	// Ctrl-click gives it the default send level (reference manual p. 552).
	app.call("settings.set", {{"key", "audio.defaultSendLevel"}, {"value", -12.0}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, control(guitar.channel, "sends.2.level"))
					   .at("attributes")
					   .value("default", "") == "-12";
		}));
	app.ui().click(
		window, {control(guitar.channel, "sends.2.level"), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	REQUIRE(app.waitUntil([&] { return send().at("level") == -12.0; }));
	// Ctrl-click gives every default send level that track.add gives a send: up to the project's maximum volume, to
	// which the knob goes, and down to silence, its lowest level.
	app.call("project.set", {{"maxVolume", 12.0}});
	app.call("settings.set", {{"key", "audio.defaultSendLevel"}, {"value", 10.0}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, control(guitar.channel, "sends.2.level")).at("attributes").value("max", "") ==
				"12";
		}));
	app.ui().click(
		window, {control(guitar.channel, "sends.2.level"), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	REQUIRE(app.waitUntil([&] { return send().at("level") == 10.0; }));
	app.call("settings.set", {{"key", "audio.defaultSendLevel"}, {"value", -144.0}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, control(guitar.channel, "sends.2.level"))
					   .at("attributes")
					   .value("default", "") == "-144";
		}));
	CHECK(element(app, window, control(guitar.channel, "sends.2.level")).at("attributes").value("min", "") == "-144");
	app.ui().click(
		window, {control(guitar.channel, "sends.2.level"), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	REQUIRE(app.waitUntil([&] { return send().at("level") == -144.0; }));
	// The wheel turns it up from silence to -60 dB.
	app.ui().wheel(window, {control(guitar.channel, "sends.2.level"), 0, std::nullopt}, 0.0F, -1.0F);
	REQUIRE(app.waitUntil([&] { return send().at("level") == -60.0; }));

	// What another client changes shows.
	app.call(
		"channel.set", {{"channel", guitar.channel}, {"sends", {{{"send", 2}, {"destination", 0}, {"on", false}}}}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, control(guitar.channel, "sends.2.destination")).at("attributes").at("value") ==
				"0";
		}));
	CHECK(!has(element(app, window, control(guitar.channel, "sends.2.on")), "checked"));
}

TEST_CASE("a send's destination list leaves out the channels whose audio would come back", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added drums = addTrack(app, "group", "Drums");
	const Added bus = addTrack(app, "group", "Bus");
	const Added reverb = addTrack(app, "effect", "Reverb");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	// The values of a channel's send 1 destination list.
	const auto options = [&](uint64_t channel)
	{
		std::vector<std::string> values;
		if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(
				findElement(app, window, strip(channel) + " [param=\"sends.1.destination\"]")))
			for (int option = 0; option < select->GetNumOptions(); ++option)
				values.push_back(select->GetOption(option)->GetAttribute<Rml::String>("value", ""));
		return values;
	};
	const auto id = [](const Added& added) { return std::to_string(added.channel); };
	showSection(app, window, guitar.channel, "sends");
	REQUIRE(app.waitUntil([&]
		{ return options(guitar.channel) == std::vector<std::string>{"0", id(drums), id(bus), id(reverb), "add"}; }));

	// Drums send to Reverb: Reverb can't send to Drums, which the engine refuses; the other strips' lists follow.
	app.call("channel.set", {{"channel", drums.channel}, {"sends", {{{"send", 1}, {"destination", reverb.channel}}}}});
	REQUIRE(app.waitUntil([&] { return options(reverb.channel) == std::vector<std::string>{"0", id(bus), "add"}; }));
	CHECK(options(drums.channel) == std::vector<std::string>{"0", id(bus), id(reverb), "add"});
	// And play into Bus: Bus can't send to Drums either, nor Reverb to Bus through them.
	app.call("channel.set", {{"channel", reverb.channel}, {"output", bus.channel}});
	REQUIRE(app.waitUntil([&] { return options(bus.channel) == std::vector<std::string>{"0", "add"}; }));
	CHECK(options(reverb.channel) == std::vector<std::string>{"0", id(bus), "add"});
	CHECK(options(guitar.channel) == std::vector<std::string>{"0", id(drums), id(bus), id(reverb), "add"});
}

TEST_CASE("the mixer's output and send lists offer plugins with side-chaining on", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added kick = addTrack(app, "audio", "Kick");
	const Added bass = addTrack(app, "audio", "Bass");
	const uint64_t slot = app.call("plugin.insert", {{"channel", bass.channel}, {"plugin", "builtin:compressor"}})
							  .at("slot")
							  .at("id")
							  .get<uint64_t>();
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	const auto select = [&](uint64_t channel, const char* param)
	{
		return dynamic_cast<Rml::ElementFormControlSelect*>(
			findElement(app, window, strip(channel) + " [param=\"" + param + "\"]"));
	};
	// The text of the plugin's option in a list, or nothing.
	const auto offered = [&](uint64_t channel, const char* param) -> std::string
	{
		if (Rml::ElementFormControlSelect* list = select(channel, param))
			for (int option = 0; option < list->GetNumOptions(); ++option)
				if (list->GetOption(option)->GetAttribute<Rml::String>("value", "") == std::to_string(slot))
					return list->GetOption(option)->GetInnerRML();
		return {};
	};
	showSection(app, window, kick.channel, "sends");
	// Not before side-chaining is on: the plugin has a source (reference manual p. 559).
	REQUIRE(app.waitUntil([&] { return select(kick.channel, "output") != nullptr; }));
	CHECK(offered(kick.channel, "output").empty());
	app.call("plugin.set", {{"slot", slot}, {"sideChain", {{{"channel", kick.channel}}}}});
	REQUIRE(app.waitUntil([&] { return !offered(kick.channel, "output").empty(); }));
	CHECK(offered(kick.channel, "output").find("Bass / ") == 0);
	CHECK(offered(kick.channel, "output").find(" Side-Chain") != std::string::npos);
	CHECK(offered(kick.channel, "sends.1.destination") == offered(kick.channel, "output"));
	// The plugin's own channel can't play into it.
	CHECK(offered(bass.channel, "output").empty());
	CHECK(offered(bass.channel, "sends.1.destination").empty());

	select(kick.channel, "output")->SetValue(std::to_string(slot));
	REQUIRE(app.waitUntil([&] { return channelJson(app, kick.channel).at("output") == slot; }));
	select(kick.channel, "sends.1.destination")->SetValue(std::to_string(slot));
	REQUIRE(app.waitUntil([&] { return channelJson(app, kick.channel).at("sends").at(0).at("destination") == slot; }));
	// A route keeps the plugin in the lists without a source.
	app.call("plugin.set", {{"slot", slot}, {"sideChain", nullptr}});
	app.call("channel.set", {{"channel", kick.channel}, {"output", 0}});
	REQUIRE(app.waitUntil([&] { return select(kick.channel, "output")->GetValue() == "0"; }));
	CHECK(!offered(kick.channel, "output").empty());
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("the mixer's and the inspector's routing lists offer each side-chain input of a plugin", "[ui]")
{
	test::UiApp app({1200, 900});
	app.engine().setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/, plugin::Host& host)
		{ return testformat::createTestPlugin(plugin, host); });
	plugin::Descriptor descriptor;
	descriptor.id = "test:twosidechains";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.sidechain";
	descriptor.name = "Ducker";
	descriptor.vendor = "GNUbase";
	descriptor.version = "1";
	descriptor.features = {"audio-effect"};
	app.engine().pluginManager().noteLoaded({descriptor.id, "", "GNUbase"}, descriptor);
	app.appUi().showProject();
	const Added kick = addTrack(app, "audio", "Kick");
	const Added bass = addTrack(app, "audio", "Bass");
	const uint64_t slot = app.call("plugin.insert", {{"channel", bass.channel}, {"plugin", "test:twosidechains"}})
							  .at("slot")
							  .at("id")
							  .get<uint64_t>();
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	const auto list = [&](Window in, const std::string& selector)
	{ return dynamic_cast<Rml::ElementFormControlSelect*>(findElement(app, in, selector)); };
	const auto select = [&](const std::string& param)
	{ return list(window, strip(kick.channel) + " [param=\"" + param + "\"]"); };
	// The plugin's options in a list, as value and text.
	const auto offered = [&](Rml::ElementFormControlSelect* from)
	{
		std::vector<std::pair<std::string, std::string>> options;
		for (int option = 0; from != nullptr && option < from->GetNumOptions(); ++option)
			if (const auto value = from->GetOption(option)->GetAttribute<Rml::String>("value", "");
				value.rfind(std::to_string(slot), 0) == 0)
				options.emplace_back(value, from->GetOption(option)->GetInnerRML());
		return options;
	};
	showSection(app, window, kick.channel, "sends");
	showSection(app, window, kick.channel, "directRouting");
	// Switching side-chaining on is enough to route something there (reference manual p. 559), and once the plugin is
	// loaded, each of its inputs has an entry.
	app.call("plugin.set", {{"slot", slot}, {"sideChainEnabled", true}});
	const std::string first = std::to_string(slot);
	const std::string second = first + ":1";
	const std::vector<std::pair<std::string, std::string>> both{
		{first, "Bass / Ducker Side-Chain: Side-chain In"}, {second, "Bass / Ducker Side-Chain: Second Side-chain"}};
	for (const char* param : {"output", "sends.1.destination", "directRouting.routes.2.destination"})
	{
		CAPTURE(param);
		REQUIRE(app.waitUntil([&] { return offered(select(param)) == both; }, std::chrono::seconds(30)));
	}

	select("output")->SetValue(second);
	REQUIRE(app.waitUntil([&] { return channelJson(app, kick.channel).value("outputSideChainInput", 0) == 1; }));
	CHECK(channelJson(app, kick.channel).at("output") == slot);
	// The other direct routing slots offer only the input that the output doesn't use.
	REQUIRE(app.waitUntil(
		[&] { return offered(select("directRouting.routes.2.destination")) == std::vector{both.front()}; }));
	select("directRouting.routes.2.destination")->SetValue(first);
	REQUIRE(app.waitUntil([&]
		{ return channelJson(app, kick.channel).at("directRouting").at("routes").at(1).at("destination") == slot; }));
	select("sends.1.destination")->SetValue(second);
	const auto send = [&] { return channelJson(app, kick.channel).at("sends").at(0); };
	REQUIRE(app.waitUntil([&] { return send().value("sideChainInput", 0) == 1; }));
	CHECK(send().at("destination") == slot);
	// The lists show what another client picks.
	REQUIRE(app.waitUntil([&] { return select("output")->GetValue() == second; }));
	app.call("channel.set",
		{{"channel", kick.channel}, {"directRouting", {{"routes", {{{"slot", 2}, {"destination", 0}}}}}}});
	app.call("channel.set", {{"channel", kick.channel}, {"output", slot}});
	REQUIRE(app.waitUntil([&] { return select("output")->GetValue() == first; }));

	// The inspector's lists have the same entries.
	app.appUi().trackList()->select({kick.track});
	const auto inspector = [&](const std::string& control)
	{ return list(app.main().id(), ".inspector select[control=" + control + "]"); };
	for (const char* control : {"output", "send-1-destination"})
	{
		CAPTURE(control);
		REQUIRE(app.waitUntil([&] { return offered(inspector(control)) == both; }));
	}
	CHECK(inspector("send-1-destination")->GetValue() == second);
	inspector("send-1-destination")->SetValue(first);
	REQUIRE(app.waitUntil([&] { return !send().contains("sideChainInput"); }));
	inspector("output")->SetValue(second);
	REQUIRE(app.waitUntil([&] { return channelJson(app, kick.channel).value("outputSideChainInput", 0) == 1; }));
	REQUIRE(app.waitUntil([&] { return select("output")->GetValue() == second; }));
}
#endif

TEST_CASE("the mixer's Routing section picks a channel's input and output bus", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added drums = addTrack(app, "group", "Drums");
	const Added synth = addTrack(app, "instrument", "Synth");
	const Added piano = addTrack(app, "midi", "Piano");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	const auto select = [&](uint64_t channel, const char* param)
	{
		return dynamic_cast<Rml::ElementFormControlSelect*>(
			findElement(app, window, strip(channel) + " [param=" + param + "]"));
	};
	const auto options = [&](uint64_t channel, const char* param)
	{
		std::vector<std::string> values;
		if (Rml::ElementFormControlSelect* list = select(channel, param))
			for (int option = 0; option < list->GetNumOptions(); ++option)
				values.push_back(list->GetOption(option)->GetAttribute<Rml::String>("value", ""));
		return values;
	};
	const std::string in = std::to_string(bus(app, "input"));
	const std::string out = std::to_string(bus(app, "output"));
	const auto id = [](const Added& added) { return std::to_string(added.channel); };

	// Input Routing lists the input busses and the output busses, group and effect channels whose audio doesn't come
	// back, Output Routing the output busses and the group and effect channels' (reference manual pp. 471-473); a MIDI
	// track plays into an instrument. The main mix is where the track plays, so it can't record it.
	REQUIRE(app.waitUntil(
		[&] { return options(guitar.channel, "input") == std::vector<std::string>{"0", in, id(drums)}; }));
	CHECK(options(guitar.channel, "output") == std::vector<std::string>{"0", out, id(drums)});
	CHECK(options(drums.channel, "output") == std::vector<std::string>{"0", out});
	CHECK(options(drums.channel, "input").empty()); // only audio tracks record
	CHECK(options(piano.channel, "output") == std::vector<std::string>{"0", id(synth)});
	CHECK(select(guitar.channel, "output")->GetValue() == out);

	// Picking an entry sends channel.set; the list follows what other clients set.
	select(guitar.channel, "output")->SetValue(id(drums));
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("output") == drums.channel; }));
	// Playing into Drums, the track can record neither it nor the main mix its audio reaches through it.
	REQUIRE(app.waitUntil([&] { return options(guitar.channel, "input") == std::vector<std::string>{"0", in}; }));
	// Disconnected, it can record either, and picking the main mix sends channel.set.
	select(guitar.channel, "output")->SetValue("0");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("output") == 0; }));
	REQUIRE(app.waitUntil(
		[&] { return options(guitar.channel, "input") == std::vector<std::string>{"0", in, out, id(drums)}; }));
	select(guitar.channel, "input")->SetValue(out);
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("input") == bus(app, "output"); }));
	select(guitar.channel, "input")->SetValue("0");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("input") == 0; }));
	app.call("channel.set", {{"channel", guitar.channel}, {"output", bus(app, "output")}});
	REQUIRE(app.waitUntil([&] { return select(guitar.channel, "output")->GetValue() == out; }));
}

namespace
{
	// The Routing section and its real drop-downs, with the same input injection as the UI tools.
	void showRouting(test::UiApp& app, Window window, uint64_t channel)
	{
		click(app, window, "#mixer-layout");
		click(app, window, "#mixer-layout-pane [setup-section=routing]");
		REQUIRE(
			app.waitUntil([&] { return !has(element(app, window, strip(channel) + " [section=routing]"), "hidden"); }));
		app.ui().key(window, "Escape");
	}

	std::vector<uint64_t> selectedChannels(test::UiApp& app, Window window)
	{
		std::vector<uint64_t> result;
		for (const Json& channel : elements(app, window, ".mixer-channel.selected"))
			result.push_back(std::stoull(channel.at("attributes").at("channel").get<std::string>()));
		return result;
	}

	void pickRoute(test::UiApp& app, Window window, uint64_t channel, const char* param, const std::string& destination,
		const std::vector<std::string>& modifiers, bool openWithModifiers = false)
	{
		const std::string select = strip(channel) + " select[param=" + param + "]";
		if (openWithModifiers)
			app.ui().click(window, {select, 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
		else
			click(app, window, select);
		// An open drop-down lays its options out when drawn, also in a hidden test window.
		app.ui().screenshot(window, {});
		auto* list = dynamic_cast<Rml::ElementFormControlSelect*>(findElement(app, window, select));
		REQUIRE(list != nullptr);
		Rml::Element* option = nullptr;
		for (int i = 0; i < list->GetNumOptions(); ++i)
			if (list->GetOption(i)->GetAttribute<Rml::String>("value", "") == destination)
				option = list->GetOption(i);
		REQUIRE(option != nullptr);
		const Rml::Vector2f at =
			option->GetAbsoluteOffset(Rml::BoxArea::Border) + (option->GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
		app.ui().click(window,
			{"", 0, ui::Point{static_cast<int>(std::lround(at.x)), static_cast<int>(std::lround(at.y))}},
			ui::MouseButton::Left, 1, modifiers);
		REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
	}
}

namespace
{
	void pickRoute(test::UiApp& app, Window window, uint64_t channel, const char* param, uint64_t destination,
		const std::vector<std::string>& modifiers, bool openWithModifiers = false)
	{
		pickRoute(app, window, channel, param, std::to_string(destination), modifiers, openWithModifiers);
	}
}

TEST_CASE("the mixer's Input Routing gives mono tracks single channels of a stereo input bus", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	for (const uint64_t id : {a.channel, b.channel})
		app.call("channel.set", {{"channel", id}, {"format", "mono"}});
	const uint64_t input = bus(app, "input");
	const auto second = app.call("bus.add", {{"direction", "input"}}).at("bus").at("id").get<uint64_t>();
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	showRouting(app, window, a.channel);
	const auto shows = [&](uint64_t channel, const std::string& value)
	{
		return app.waitUntil(
			[&]
			{
				return element(app, window, strip(channel) + " select[param=input]").at("attributes").at("value") ==
					value;
			});
	};
	const auto route = [&](uint64_t channel)
	{
		const Json json = channelJson(app, channel);
		return Json{json.at("input"), json.at("inputChannel")};
	};

	pickRoute(app, window, a.channel, "input", std::to_string(input) + ":1", {});
	CHECK(route(a.channel) == Json{input, 1});
	CHECK(route(b.channel) == Json{input, nullptr});
	REQUIRE(shows(a.channel, std::to_string(input) + ":1"));

	// Shift gives the selected channels one after the other: single channels, or whole busses.
	click(app, window, strip(a.channel) + " .mixer-channel-name");
	app.ui().click(
		window, {strip(b.channel) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	pickRoute(app, window, a.channel, "input", std::to_string(input) + ":0", {"shift"});
	CHECK(route(a.channel) == Json{input, 0});
	CHECK(route(b.channel) == Json{input, 1});
	REQUIRE(shows(b.channel, std::to_string(input) + ":1"));
	pickRoute(app, window, a.channel, "input", std::to_string(input), {"shift"});
	CHECK(route(a.channel) == Json{input, nullptr});
	CHECK(route(b.channel) == Json{second, nullptr});
}

TEST_CASE("Shift-Alt routing sends selected audio channels to one bus as one undo step", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added other = addTrack(app, "audio", "Other");
	const Added group = addTrack(app, "group", "Group");
	const Added midi = addTrack(app, "midi", "MIDI");
	const uint64_t output = bus(app, "output");
	const uint64_t destination =
		app.call("bus.add", {{"direction", "output"}, {"format", "stereo"}}).at("bus").at("id").get<uint64_t>();
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 8; }));
	showRouting(app, window, a.channel);
	click(app, window, strip(a.channel) + " .mixer-channel-name");
	for (const uint64_t id : {b.channel, group.channel, midi.channel, output})
		app.ui().click(
			window, {strip(id) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	const std::vector<uint64_t> selected{a.channel, b.channel, group.channel, midi.channel, output};
	REQUIRE(selectedChannels(app, window) == selected);
	const int64_t before = app.call("history.get").at("position").get<int64_t>();

	// The modifiers belong to the option picked, not the press that opened its list (reference manual p. 471).
	pickRoute(app, window, a.channel, "output", destination, {"shift", "alt"});
	for (const uint64_t id : {a.channel, b.channel, group.channel})
		CHECK(channelJson(app, id).at("output") == destination);
	CHECK(channelJson(app, other.channel).at("output") == output);
	CHECK(channelJson(app, midi.channel).at("output") == 0); // its routing takes instruments, not audio busses
	CHECK(selectedChannels(app, window) == selected);
	CHECK(app.call("history.get").at("position").get<int64_t>() == before + 1);
	app.call("history.undo");
	for (const uint64_t id : {a.channel, b.channel, group.channel})
		CHECK(channelJson(app, id).at("output") == output);
	app.call("history.redo");
	REQUIRE(app.waitUntil([&] { return channelJson(app, b.channel).at("output") == destination; }));

	// A plain choice changes only its own channel and keeps the selection for the next shared routing choice.
	pickRoute(app, window, a.channel, "output", 0, {});
	CHECK(channelJson(app, a.channel).at("output") == 0);
	CHECK(channelJson(app, b.channel).at("output") == destination);
	CHECK(selectedChannels(app, window) == selected);
	// Picking the bus the clicked channel already uses must still route the other selected channels.
	pickRoute(app, window, b.channel, "output", destination, {"shift", "alt"});
	CHECK(channelJson(app, a.channel).at("output") == destination);
	pickRoute(app, window, b.channel, "output", 0, {"shift", "alt"});
	for (const uint64_t id : {a.channel, b.channel, group.channel})
		CHECK(channelJson(app, id).at("output") == 0);
	CHECK(channelJson(app, other.channel).at("output") == output);

	// Opening the routing of a channel outside the selection selects that channel alone.
	pickRoute(app, window, other.channel, "output", destination, {"shift", "alt"});
	CHECK(selectedChannels(app, window) == std::vector<uint64_t>{other.channel});
	CHECK(channelJson(app, other.channel).at("output") == destination);
	CHECK(channelJson(app, b.channel).at("output") == 0);
}

TEST_CASE("Shift-Alt routing changes selected audio inputs with the keyboard", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added group = addTrack(app, "group", "Group");
	const uint64_t input = bus(app, "input");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	showRouting(app, window, a.channel);
	click(app, window, strip(a.channel) + " .mixer-channel-name");
	for (const uint64_t id : {b.channel, group.channel})
		app.ui().click(
			window, {strip(id) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	const std::vector<uint64_t> selected{a.channel, b.channel, group.channel};
	REQUIRE(selectedChannels(app, window) == selected);
	const std::string select = strip(a.channel) + " select[param=input]";
	click(app, window, select);
	app.ui().key(window, "Shift+Alt+Up"); // from the default input to No Bus
	REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
	CHECK(channelJson(app, a.channel).at("input") == 0);
	CHECK(channelJson(app, b.channel).at("input") == 0);
	CHECK(selectedChannels(app, window) == selected);
	app.call("history.undo");
	CHECK(channelJson(app, a.channel).at("input") == input);
	CHECK(channelJson(app, b.channel).at("input") == input);

	// Releasing the modifiers before the next key prevents them carrying over to a plain routing change.
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, select).at("attributes").at("value") == std::to_string(input); }));
	app.ui().key(window, "Up");
	REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
	CHECK(channelJson(app, a.channel).at("input") == 0);
	CHECK(channelJson(app, b.channel).at("input") == input);
}

TEST_CASE("Shift-Alt routing to a selected group skips the group's own output", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added group = addTrack(app, "group", "Group");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	showRouting(app, window, a.channel);
	click(app, window, strip(a.channel) + " .mixer-channel-name");
	app.ui().click(
		window, {strip(group.channel) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	const int64_t before = app.call("history.get").at("position").get<int64_t>();
	// Group is in A's list but not its own: A goes to Group, which keeps its output.
	pickRoute(app, window, a.channel, "output", group.channel, {"shift", "alt"});
	CHECK(channelJson(app, a.channel).at("output") == group.channel);
	CHECK(channelJson(app, group.channel).at("output") == output);
	CHECK(app.call("history.get").at("position").get<int64_t>() == before + 1);
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, strip(a.channel) + " select[param=output]").at("attributes").at("value") ==
				std::to_string(group.channel);
		}));
	app.call("history.undo");
	CHECK(channelJson(app, a.channel).at("output") == output);
	CHECK(channelJson(app, group.channel).at("output") == output);
	app.call("history.redo");
	CHECK(channelJson(app, a.channel).at("output") == group.channel);
	CHECK(channelJson(app, group.channel).at("output") == output);
}

TEST_CASE("Shift-Alt routing skips a selected audio input whose list excludes the source", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added group = addTrack(app, "group", "Group");
	const uint64_t input = bus(app, "input");
	app.call("channel.set", {{"channel", b.channel}, {"output", group.channel}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	showRouting(app, window, a.channel);
	click(app, window, strip(a.channel) + " .mixer-channel-name");
	app.ui().click(
		window, {strip(b.channel) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	const int64_t before = app.call("history.get").at("position").get<int64_t>();
	// A can record Group, but B already plays into it, so Group is absent from B's Input Routing list.
	pickRoute(app, window, a.channel, "input", group.channel, {"shift", "alt"});
	CHECK(channelJson(app, a.channel).at("input") == group.channel);
	CHECK(channelJson(app, b.channel).at("input") == input);
	CHECK(channelJson(app, b.channel).at("output") == group.channel);
	CHECK(app.call("history.get").at("position").get<int64_t>() == before + 1);
	app.call("history.undo");
	CHECK(channelJson(app, a.channel).at("input") == input);
	CHECK(channelJson(app, b.channel).at("input") == input);
}

TEST_CASE("Shift-Alt routing shares a MIDI output only with the selected MIDI channels", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added a = addTrack(app, "midi", "A");
	const Added b = addTrack(app, "midi", "B");
	const Added other = addTrack(app, "midi", "Other");
	const Added synth = addTrack(app, GENERATE("instrument", "rackInstrument"), "Synth");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	showRouting(app, window, a.channel);
	click(app, window, strip(a.channel) + " .mixer-channel-name");
	for (const uint64_t id : {b.channel, synth.channel})
		app.ui().click(
			window, {strip(id) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	pickRoute(app, window, a.channel, "output", synth.channel, {"shift", "alt"});
	CHECK(channelJson(app, a.channel).at("output") == synth.channel);
	CHECK(channelJson(app, b.channel).at("output") == synth.channel);
	CHECK(channelJson(app, other.channel).at("output") == 0);
	CHECK(channelJson(app, synth.channel).at("output") == output);
}

TEST_CASE("Shift routing increments selected audio outputs in mixer order as one undo step", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added other = addTrack(app, "audio", "Other");
	const Added group = addTrack(app, "group", "Group");
	const Added midi = addTrack(app, "midi", "MIDI");
	const uint64_t output = bus(app, "output");
	std::vector<uint64_t> destinations;
	destinations.reserve(3);
	for (int i = 0; i < 3; ++i)
		destinations.push_back(
			app.call("bus.add", {{"direction", "output"}, {"format", "stereo"}}).at("bus").at("id").get<uint64_t>());
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 10; }));
	showRouting(app, window, a.channel);
	// Select in reverse order, with a MIDI channel and a bus mixed in. Only the audio routing advances.
	click(app, window, strip(group.channel) + " .mixer-channel-name");
	for (const uint64_t id : {b.channel, a.channel, midi.channel, output})
		app.ui().click(
			window, {strip(id) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	const std::vector<uint64_t> selected{a.channel, b.channel, group.channel, midi.channel, output};
	REQUIRE(selectedChannels(app, window) == selected);
	const int64_t before = app.call("history.get").at("position").get<int64_t>();
	// The chosen bus goes to the first selected channel, even when the middle channel's list was clicked.
	pickRoute(app, window, b.channel, "output", destinations[0], {"shift"});
	CHECK(channelJson(app, a.channel).at("output") == destinations[0]);
	CHECK(channelJson(app, b.channel).at("output") == destinations[1]);
	CHECK(channelJson(app, group.channel).at("output") == destinations[2]);
	CHECK(channelJson(app, other.channel).at("output") == output);
	CHECK(channelJson(app, midi.channel).at("output") == 0);
	CHECK(selectedChannels(app, window) == selected);
	CHECK(app.call("history.get").at("position").get<int64_t>() == before + 1);
	app.call("history.undo");
	for (const uint64_t id : {a.channel, b.channel, group.channel})
		CHECK(channelJson(app, id).at("output") == output);
	app.call("history.redo");
	CHECK(channelJson(app, a.channel).at("output") == destinations[0]);
	CHECK(channelJson(app, b.channel).at("output") == destinations[1]);
	CHECK(channelJson(app, group.channel).at("output") == destinations[2]);
	// No Bus disconnects the selected audio channels; it is not the first entry of an incrementing sequence.
	pickRoute(app, window, b.channel, "output", 0, {"shift"});
	for (const uint64_t id : {a.channel, b.channel, group.channel})
		CHECK(channelJson(app, id).at("output") == 0);
	CHECK(channelJson(app, other.channel).at("output") == output);
	CHECK(app.call("history.get").at("position").get<int64_t>() == before + 2);
}

TEST_CASE("Shift routing increments audio inputs from the keyboard and leaves plain choices local", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added group = addTrack(app, "group", "Group");
	const uint64_t input = bus(app, "input");
	const uint64_t second =
		app.call("bus.add", {{"direction", "input"}, {"format", "stereo"}}).at("bus").at("id").get<uint64_t>();
	const uint64_t third =
		app.call("bus.add", {{"direction", "input"}, {"format", "stereo"}}).at("bus").at("id").get<uint64_t>();
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 7; }));
	showRouting(app, window, a.channel);
	click(app, window, strip(a.channel) + " .mixer-channel-name");
	for (const uint64_t id : {b.channel, group.channel})
		app.ui().click(
			window, {strip(id) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	const std::string select = strip(a.channel) + " select[param=input]";
	click(app, window, select);
	app.ui().key(window, "Shift+Down");
	REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
	CHECK(channelJson(app, a.channel).at("input") == second);
	CHECK(channelJson(app, b.channel).at("input") == third);
	CHECK(selectedChannels(app, window) == std::vector<uint64_t>{a.channel, b.channel, group.channel});
	app.call("history.undo");
	CHECK(channelJson(app, a.channel).at("input") == input);
	CHECK(channelJson(app, b.channel).at("input") == input);
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, select).at("attributes").at("value") == std::to_string(input); }));
	app.ui().key(window, "Down");
	REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
	CHECK(channelJson(app, a.channel).at("input") == second);
	CHECK(channelJson(app, b.channel).at("input") == input);
}

TEST_CASE("Shift routing increments MIDI outputs even when the chosen instrument is already shown", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added a = addTrack(app, "midi", "A");
	const Added b = addTrack(app, "midi", "B");
	const Added first = addTrack(app, "instrument", "First");
	const Added second = addTrack(app, "instrument", "Second");
	app.call("channel.set", {{"channel", a.channel}, {"output", first.channel}});
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	showRouting(app, window, a.channel);
	click(app, window, strip(a.channel) + " .mixer-channel-name");
	for (const uint64_t id : {b.channel, first.channel})
		app.ui().click(
			window, {strip(id) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	pickRoute(app, window, a.channel, "output", first.channel, {"shift"});
	CHECK(channelJson(app, a.channel).at("output") == first.channel);
	CHECK(channelJson(app, b.channel).at("output") == second.channel);
	CHECK(channelJson(app, first.channel).at("output") == output);
}

TEST_CASE("Shift routing keeps channels past the last destination unchanged in one undo step", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added c = addTrack(app, "audio", "C");
	const Added d = addTrack(app, "audio", "D");
	const Added first = addTrack(app, "group", "First");
	const Added last = addTrack(app, "group", "Last");
	const uint64_t output = bus(app, "output");
	app.call("channel.set", {{"channel", c.channel}, {"output", first.channel}});
	app.call("channel.set", {{"channel", d.channel}, {"output", 0}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 8; }));
	showRouting(app, window, a.channel);
	click(app, window, strip(a.channel) + " .mixer-channel-name");
	for (const uint64_t id : {b.channel, c.channel, d.channel})
		app.ui().click(
			window, {strip(id) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	const int64_t before = app.call("history.get").at("position").get<int64_t>();
	pickRoute(app, window, a.channel, "output", first.channel, {"shift"});
	CHECK(channelJson(app, a.channel).at("output") == first.channel);
	CHECK(channelJson(app, b.channel).at("output") == last.channel);
	CHECK(channelJson(app, c.channel).at("output") == first.channel);
	CHECK(channelJson(app, d.channel).at("output") == 0);
	CHECK(app.call("history.get").at("position").get<int64_t>() == before + 1);
	app.call("history.undo");
	CHECK(channelJson(app, a.channel).at("output") == output);
	CHECK(channelJson(app, b.channel).at("output") == output);
	CHECK(channelJson(app, c.channel).at("output") == first.channel);
	CHECK(channelJson(app, d.channel).at("output") == 0);
	app.call("history.redo");
	CHECK(channelJson(app, a.channel).at("output") == first.channel);
	CHECK(channelJson(app, b.channel).at("output") == last.channel);
	CHECK(channelJson(app, c.channel).at("output") == first.channel);
	CHECK(channelJson(app, d.channel).at("output") == 0);
}

TEST_CASE("Shift routing skips an unavailable assignment without shifting later destinations", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added first = addTrack(app, "group", "First");
	const Added second = addTrack(app, "group", "Second");
	const Added third = addTrack(app, "group", "Third");
	const Added c = addTrack(app, "audio", "C");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 7; }));
	showRouting(app, window, a.channel);
	click(app, window, strip(a.channel) + " .mixer-channel-name");
	for (const uint64_t id : {second.channel, c.channel})
		app.ui().click(
			window, {strip(id) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	const int64_t before = app.call("history.get").at("position").get<int64_t>();
	// Second cannot route into itself, but C is still the third selected audio channel and gets Third.
	pickRoute(app, window, a.channel, "output", first.channel, {"shift"});
	CHECK(channelJson(app, a.channel).at("output") == first.channel);
	CHECK(channelJson(app, second.channel).at("output") == output);
	CHECK(channelJson(app, c.channel).at("output") == third.channel);
	CHECK(app.call("history.get").at("position").get<int64_t>() == before + 1);
}

TEST_CASE(
	"solo, mute and listen in the mixer: exclusive solo, solo defeat, listen and the Deactivate All buttons", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Added keys = addTrack(app, "midi", "Keys");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	const auto button = [&](const Added& added, const char* control)
	{ return element(app, window, strip(added.channel) + " button[control=" + control + "]"); };
	const auto toolbar = [&](const char* state)
	{ return element(app, window, std::string(".mixer-toolbar button[deactivate=") + state + "]"); };
	const auto clickWith = [&](const std::string& selector, const char* modifier)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {modifier});
		app.shell().step(std::chrono::milliseconds(0));
	};
	// Audio channels listen; MIDI channels have no listen button.
	CHECK(elements(app, window, strip(keys.channel) + " button[control=listen]").empty());
	CHECK_FALSE(has(toolbar("solo"), "checked"));

	// A click solos, Ctrl-click solos exclusively (reference manual p. 466).
	click(app, window, strip(guitar.channel) + " button[control=solo]");
	REQUIRE(app.waitUntil([&] { return has(toolbar("solo"), "checked"); }));
	CHECK(channelJson(app, guitar.channel).at("solo") == true);
	clickWith(strip(bass.channel) + " button[control=solo]", "ctrl");
	REQUIRE(app.waitUntil([&] { return channelJson(app, bass.channel).at("solo") == true; }));
	CHECK(channelJson(app, guitar.channel).at("solo") == false);
	REQUIRE(app.waitUntil([&] { return !has(button(guitar, "solo"), "checked"); }));
	// Alt-click switches solo defeat, which the button shows.
	clickWith(strip(guitar.channel) + " button[control=solo]", "alt");
	REQUIRE(app.waitUntil([&] { return has(button(guitar, "solo"), "defeated"); }));
	CHECK(channelJson(app, guitar.channel).at("soloDefeat") == true);
	CHECK_FALSE(has(button(guitar, "solo"), "checked"));
	// So does a click held down, on a soloed channel too.
	const std::string bassSolo = strip(bass.channel) + " button[control=solo]";
	app.ui().press(window, {bassSolo, 0, std::nullopt}, ui::MouseButton::Left);
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->advance(1.0);
	app.ui().release(window, {bassSolo, 0, std::nullopt}, ui::MouseButton::Left);
	REQUIRE(app.waitUntil([&] { return has(button(bass, "solo"), "defeated"); }));
	CHECK(channelJson(app, bass.channel).at("solo") == true);
	// Deactivate All Solo States takes both.
	click(app, window, ".mixer-toolbar button[deactivate=solo]");
	REQUIRE(app.waitUntil([&] { return !has(toolbar("solo"), "checked"); }));
	CHECK(channelJson(app, bass.channel).at("solo") == false);
	CHECK(channelJson(app, bass.channel).at("soloDefeat") == false);
	CHECK(channelJson(app, guitar.channel).at("soloDefeat") == false);

	// Listen and mute, and their Deactivate All buttons.
	click(app, window, strip(guitar.channel) + " button[control=listen]");
	click(app, window, strip(keys.channel) + " button[control=mute]");
	REQUIRE(app.waitUntil([&] { return has(button(guitar, "listen"), "checked") && has(toolbar("mute"), "checked"); }));
	CHECK(channelJson(app, guitar.channel).at("listen") == true);
	CHECK(has(toolbar("listen"), "checked"));
	click(app, window, ".mixer-toolbar button[deactivate=listen]");
	click(app, window, ".mixer-toolbar button[deactivate=mute]");
	REQUIRE(app.waitUntil([&] { return !has(toolbar("listen"), "checked") && !has(toolbar("mute"), "checked"); }));
	CHECK(channelJson(app, guitar.channel).at("listen") == false);
	CHECK(channelJson(app, keys.channel).at("mute") == false);
}

// #1880: the mixer's Mute and Solo buttons show their click at once, as the track list's do, and keep it against an
// older project read.
TEST_CASE("the mixer's mute and solo buttons show their click at once and keep it against an older read", "[ui]")
{
	test::CommandHolds holds;
	test::UiApp app({1200, 700});
	const test::ReleaseHolds releaseHolds{holds};
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(app.engine(), "holder");
	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
	const auto checked = [&](const Added& added, const char* control)
	{ return has(element(app, window, strip(added.channel) + " button[control=" + control + "]"), "checked"); };
	const auto defeated = [&](const Added& added)
	{ return has(element(app, window, strip(added.channel) + " button[control=solo]"), "defeated"); };
	const auto clickWith = [&](const Added& added, const char* control, const std::vector<std::string>& modifiers = {})
	{
		app.ui().click(window, {strip(added.channel) + " button[control=" + control + "]", 0, std::nullopt},
			ui::MouseButton::Left, 1, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	};
	// A change from another client makes the mixer read the project; the reads before the clicks wait behind two holds.
	app.call("track.set", {{"track", guitar.track}, {"name", "Lead"}});
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(binding.waiting("project.get") != 0);
	holder.send("test.hold");

	// Each click shows at once, while the engine has none of them; a second click goes from what the first shows.
	clickWith(guitar, "mute");
	CHECK(checked(guitar, "mute"));
	clickWith(guitar, "solo");
	CHECK(checked(guitar, "solo"));
	clickWith(bass, "solo", {"alt"}); // solo defeat
	CHECK(defeated(bass));
	CHECK(!checked(bass, "solo"));
	clickWith(bass, "mute");
	CHECK(checked(bass, "mute"));
	clickWith(bass, "mute");
	CHECK(!checked(bass, "mute"));
	CHECK(binding.waiting("channel.set") == 5);

	// The read from before the clicks comes in: the buttons stay as clicked.
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	REQUIRE(app.waitUntil([&] { return binding.waiting("project.get") == 0; }));
	CHECK(checked(guitar, "mute"));
	CHECK(checked(guitar, "solo"));
	CHECK(defeated(bass));
	CHECK(!checked(bass, "mute"));

	// The engine takes them, and the buttons and the engine agree.
	holds.release(2);
	REQUIRE(app.waitUntil([&] { return binding.waiting("channel.set") == 0; }));
	CHECK(channelJson(app, guitar.channel).at("mute") == true);
	CHECK(channelJson(app, guitar.channel).at("solo") == true);
	CHECK(channelJson(app, bass.channel).at("soloDefeat") == true);
	CHECK(channelJson(app, bass.channel).at("mute") == false);
	REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
	CHECK(checked(guitar, "mute"));
	CHECK(checked(guitar, "solo"));
	CHECK(defeated(bass));
	CHECK(!checked(bass, "mute"));
}

// #1880: a refused Mute or Solo click shows the engine's state again.
TEST_CASE("a refused mixer mute click shows the engine's state again", "[ui]")
{
	test::CommandHolds holds;
	test::UiApp app({1200, 700});
	const test::ReleaseHolds releaseHolds{holds};
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));
	app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(app.engine(), "holder");
	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
	const std::string mute = strip(guitar.channel) + " button[control=mute]";
	const auto checked = [&] { return has(element(app, window, mute), "checked"); };

	// The engine is held while the track is removed and a second hold behind the click: the click's command is refused
	// while the project read that removes the strip waits behind the second hold.
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	holder.send("track.remove", {{"track", guitar.track}});
	app.ui().click(window, {mute, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(checked());
	holder.send("test.hold");
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!checked());
	holds.release(2);
	REQUIRE(app.waitUntil([&] { return binding.waiting() == 0; }));
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 2; }));
}

namespace
{
	double valueOf(test::UiApp& app, Window window, const std::string& selector)
	{
		return test::controlValue(app, window, selector);
	}

	int64_t historyPosition(test::UiApp& app)
	{
		return app.call("history.get").at("position").get<int64_t>();
	}
}

TEST_CASE(
	"the sixteen sends scroll inside the strip and leave the fader its room, and a strip without sends has no gap",
	"[ui]")
{
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added keys = addTrack(app, "midi", "Keys");
	const Window window = openMixer(app, 1);
	app.shell().setBounds(*window, {0, 0, 1024, 600});
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, window, strip(guitar.channel)).size() == 1 &&
				elements(app, window, strip(keys.channel)).size() == 1;
		}));
	showSection(app, window, guitar.channel, "sends");
	const auto height = [&](const std::string& selector)
	{ return element(app, window, selector).at("box").at("height").get<int>(); };
	const auto bottom = [&](const std::string& selector)
	{
		const Json box = element(app, window, selector).at("box");
		return box.at("y").get<int>() + box.at("height").get<int>();
	};
	const std::string sends = strip(guitar.channel) + " [section=sends]";

	// The section is at most as tall as eight sends were and scrolls the rest, and the fader stays inside its strip.
	REQUIRE(app.waitUntil([&] { return height(sends) > 0; }));
	CHECK(height(sends) <= 432);
	Rml::Element* section = findElement(app, window, sends);
	REQUIRE(section != nullptr);
	CHECK(section->GetScrollHeight() > section->GetClientHeight());
	const std::string fader = strip(guitar.channel) + " .mixer-fader";
	CHECK(height(fader) >= 100);
	CHECK(bottom(fader) <= bottom(strip(guitar.channel)));

	// A MIDI strip has no sends: its empty Sends section takes no height.
	CHECK(height(strip(keys.channel) + " [section=sends]") == 0);
}

TEST_CASE("mixer controls changed while the engine answers late follow the mouse, as one undo step", "[ui]")
{
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	addTrack(app, "effect", "Reverb");
	const Window window = openMixer(app, 1);
	const std::string fader = strip(guitar.channel) + " fader";
	REQUIRE(app.waitUntil([&] { return elements(app, window, fader).size() == 1; }));
	const auto channel = [&] { return channelJson(app, guitar.channel); };

	SECTION("the fader")
	{
		const int64_t position = historyPosition(app);
		test::LateDrag drag(app, window, fader);
		const double dragged = drag.move(30, 1);
		CHECK(dragged < -4.0);
		drag.release();
		// Then the control and the engine agree, on where the mouse left it, in one undo step.
		REQUIRE(app.waitUntil([&] { return channel().at("volume") == Catch::Approx(dragged).margin(0.001); }));
		CHECK(valueOf(app, window, fader) == Catch::Approx(dragged).margin(0.001));
		const std::string text =
			element(app, window, strip(guitar.channel) + " .mixer-volume").at("text").get<std::string>();
		CHECK(std::stod(text) == Catch::Approx(dragged).margin(0.051));
		CHECK(historyPosition(app) == position + 1);
	}

	SECTION("the fader moved faster than the engine answers")
	{
		const auto sent = [&]
		{
			const Json commands = app.call("engine.commandLog").at("commands");
			return std::count_if(commands.begin(), commands.end(),
				[](const Json& command) { return command.at("command") == "history.transaction"; });
		};
		const auto before = sent();
		const int64_t position = historyPosition(app);
		Rml::Context& context = app.shell().find(window.value_or(0))->context();
		const Json box = element(app, window, fader).at("box");
		const int x = box.at("x").get<int>() + (box.at("width").get<int>() / 2);
		const int y = box.at("y").get<int>() + (box.at("height").get<int>() / 2);
		context.ProcessMouseMove(x, y, 0);
		context.ProcessMouseButtonDown(0, 0);
		int moved = 0;
		// Three moves for each answer: the newest waits, replacing the one before.
		const double dragged = test::lateSteps(app, window, fader, 10, 1,
			[&]
			{
				for (int move = 0; move < 3; ++move)
				{
					moved += 2;
					context.ProcessMouseMove(x, y + moved, 0);
				}
			});
		// Not one for each of the 30 moves: at most two for each round of three, one sent at once if nothing was in
		// flight, and the waiting one, the newest of the round, once the engine answered. Counted before the button
		// goes up, which can send one more to let go of the control.
		CHECK(sent() - before <= 20);
		context.ProcessMouseButtonUp(0, 0);
		REQUIRE(app.waitUntil([&] { return channel().at("volume") == Catch::Approx(dragged).margin(0.001); }));
		CHECK(valueOf(app, window, fader) == Catch::Approx(dragged).margin(0.001));
		CHECK(historyPosition(app) == position + 1);
	}

	SECTION("the panner's wheel turns")
	{
		const std::string pan = strip(guitar.channel) + " [param=pan]";
		const int64_t position = historyPosition(app);
		const double turned = test::lateSteps(
			app, window, pan, 10, 1, [&] { app.ui().wheel(window, {pan, 0, std::nullopt}, 0.0F, 1.0F); });
		CHECK(turned == Catch::Approx(-0.1).margin(1e-5));
		REQUIRE(app.waitUntil([&] { return channel().at("pan") == Catch::Approx(turned).margin(1e-5); }));
		CHECK(historyPosition(app) == position + 1);
	}

	SECTION("a send's level")
	{
		showSection(app, window, guitar.channel, "sends");
		const std::string knob = strip(guitar.channel) + " [param=\"sends.1.level\"]";
		const int64_t position = historyPosition(app);
		test::LateDrag drag(app, window, knob);
		const double dragged = drag.move(30, 1);
		CHECK(dragged < -4.0);
		drag.release();
		REQUIRE(app.waitUntil(
			[&] { return channel().at("sends")[0].at("level") == Catch::Approx(dragged).margin(0.001); }));
		CHECK(valueOf(app, window, knob) == Catch::Approx(dragged).margin(0.001));
		CHECK(historyPosition(app) == position + 1);
	}
}

TEST_CASE("a mixer control shows what another client sets at once, and during a drag once the drag ends", "[ui]")
{
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	addTrack(app, "effect", "Reverb");
	const Window window = openMixer(app, 1);
	app.shell().setBounds(*window, {0, 0, 1000, 684}); // tall enough for the sends section and the strip
	const std::string fader = strip(guitar.channel) + " fader";
	const std::string pan = strip(guitar.channel) + " [param=pan]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, fader).size() == 1; }));
	showSection(app, window, guitar.channel, "sends");
	const std::string knob = strip(guitar.channel) + " [param=\"sends.1.level\"]";

	// Without a gesture, a value set through MCP shows at once.
	app.call(
		"channel.set", {{"channel", guitar.channel}, {"volume", -12.0}, {"sends", {{{"send", 1}, {"level", -9}}}}});
	REQUIRE(app.waitUntil([&] { return valueOf(app, window, fader) == -12.0; }));
	CHECK(valueOf(app, window, knob) == -9.0);
	CHECK(element(app, window, strip(guitar.channel) + " .mixer-volume").at("text") == "-12.0");

	// During a drag the fader stays where the mouse put it; it shows the engine's value when the drag ends.
	test::LateDrag drag(app, window, fader);
	const double dragged = drag.move(5, -1);
	CHECK(dragged > -12.0);
	app.call("channel.set", {{"channel", guitar.channel}, {"volume", -20.0}, {"pan", 0.5}});
	REQUIRE(app.waitUntil([&] { return valueOf(app, window, pan) == 0.5; })); // the mixer has the project
	CHECK(valueOf(app, window, fader) == Catch::Approx(dragged).margin(0.001));
	const std::string text =
		element(app, window, strip(guitar.channel) + " .mixer-volume").at("text").get<std::string>();
	CHECK(std::stod(text) == Catch::Approx(dragged).margin(0.051)); // the dB text with it
	drag.release(false);
	REQUIRE(app.waitUntil([&] { return valueOf(app, window, fader) == -20.0; }));
	CHECK(channelJson(app, guitar.channel).at("volume") == -20.0);
	CHECK(element(app, window, strip(guitar.channel) + " .mixer-volume").at("text") == "-20.0");
}

TEST_CASE("the other views of a channel follow a control dragged while the engine answers late", "[ui]")
{
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	app.appUi().docking().open("inspector");
	app.appUi().trackList()->select({guitar.track});
	const Window first = openMixer(app, 1);
	const Window second = openMixer(app, 2);
	const Window main = std::nullopt;
	const std::string fader = strip(guitar.channel) + " fader";
	const std::string field = ".inspector valuefield[control=volume]";
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, first, fader).size() == 1 && elements(app, second, fader).size() == 1 &&
				elements(app, main, field).size() == 1;
		}));
	using View = std::pair<Window, std::string>;

	// Only the control that sends waits for the engine. Moved faster than the engine answers, it always has a step on
	// its way, and the other views still show the steps the engine took during the drag (#716).
	const auto checkDrag = [&](const View& dragged, const std::vector<View>& others, const char* parameter = "volume")
	{
		const double before = valueOf(app, dragged.first, dragged.second);
		test::LateDrag drag(app, dragged.first, dragged.second);
		const double moved = drag.move(5, 1, 3);
		REQUIRE(moved < before);
		for (const View& other : others)
		{
			INFO(other.second);
			CHECK(valueOf(app, other.first, other.second) < before);
		}
		drag.release();
		REQUIRE(app.waitUntil(
			[&] { return channelJson(app, guitar.channel).at(parameter) == Catch::Approx(moved).margin(1e-4); }));
		for (const View& other : others)
			CHECK(app.waitUntil(
				[&] { return valueOf(app, other.first, other.second) == Catch::Approx(moved).margin(1e-4); }));
	};
	SECTION("the inspector's volume")
	{
		checkDrag({main, field}, {{first, fader}, {second, fader}});
	}
	SECTION("a mixer's fader")
	{
		checkDrag({first, fader}, {{second, fader}, {main, field}});
	}
	SECTION("a mixer's panner")
	{
		const std::string pan = strip(guitar.channel) + " [param=pan]";
		checkDrag({first, pan}, {{second, pan}}, "pan");
	}
}

TEST_CASE("the display line's menu moves a channel between link groups, unlinks them and lists their channels; a "
		  "double click renames the group",
	"[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Added keys = addTrack(app, "audio", "Keys");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	const auto groups = [&] { return app.call("project.get").at("linkGroups"); };
	const auto showsLines = [&] { return has(element(app, window, ".mixer-channels"), "link-groups"); };
	const auto line = [&](const Added& added) { return strip(added.channel) + " .mixer-link"; };
	const auto lineText = [&](const Added& added)
	{ return element(app, window, line(added)).at("attributes").value("value", ""); };
	// Opens the display line's menu and, if given, the submenu of its item at that index.
	const auto openMenu = [&](const Added& added, std::optional<int> submenu = std::nullopt)
	{
		clock->advance(1.0); // no double click with the click before, which would type the group's name
		click(app, window, line(added));
		REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-link-menu"), "open"); }));
		if (submenu)
		{
			app.ui().move(window, {"#mixer-link-menu > menuitem", *submenu, std::nullopt});
			app.shell().step(std::chrono::milliseconds(0));
		}
	};
	CHECK(!showsLines()); // no display line without a link group (reference manual p. 458)
	app.call("linkGroup.add", {{"channels", {guitar.channel, bass.channel}}, {"name", "Rhythm"}});
	const uint64_t solo = app.call("linkGroup.add", {{"channels", {keys.channel}}, {"name", "Solo"}})
							  .at("group")
							  .at("id")
							  .get<uint64_t>();
	REQUIRE(app.waitUntil(showsLines));
	REQUIRE(app.waitUntil([&] { return lineText(bass) == "1 Rhythm"; }));

	// Linked Channels shows the group's channels (p. 459).
	openMenu(bass);
	const Json linked = elements(app, window, "#mixer-link-menu menuitem[disabled]");
	REQUIRE(linked.size() == 2);
	CHECK(linked[0].at("text") == "Guitar");
	CHECK(linked[1].at("text") == "Bass");
	app.ui().key(window, "Escape");

	// Included in Link Group moves the channel into another group (p. 460).
	openMenu(bass, 2);
	click(app, window, "#mixer-link-menu menuitem[link=\"" + std::to_string(solo) + "\"]");
	REQUIRE(app.waitUntil([&] { return groups().at(1).at("channels") == Json::array({keys.channel, bass.channel}); }));
	CHECK(groups().at(0).at("channels") == Json::array({guitar.channel}));
	REQUIRE(app.waitUntil([&] { return lineText(bass) == "2 Solo"; }));
	// The submenu checks the channel's own group (p. 459), and picking that group again sends nothing.
	const auto sets = [&]
	{
		const Json commands = app.call("engine.commandLog").at("commands");
		return std::count_if(commands.begin(), commands.end(),
			[](const Json& command) { return command.at("command") == "linkGroup.set"; });
	};
	const auto checked = [&](const std::string& link)
	{
		return element(app, window, "#mixer-link-menu menuitem[link=\"" + link + "\"]")
			.value("attributes", Json::object())
			.contains("checked");
	};
	openMenu(bass, 2);
	CHECK(checked(std::to_string(solo)));
	CHECK(!checked("0"));
	const auto before = sets();
	click(app, window, "#mixer-link-menu menuitem[link=\"" + std::to_string(solo) + "\"]");
	REQUIRE(app.appUi().binding().settle(std::chrono::seconds(5)));
	CHECK(sets() == before);
	// None takes it out of its group (p. 461), which goes with its last channel.
	openMenu(guitar, 2);
	click(app, window, "#mixer-link-menu menuitem[link=\"0\"]");
	REQUIRE(app.waitUntil([&] { return groups().size() == 1; }));
	REQUIRE(app.waitUntil([&] { return lineText(guitar).empty() && lineText(bass) == "1 Solo"; }));
	// And into a group again.
	openMenu(guitar, 0); // without a group, Included in Link Group is the first item
	click(app, window, "#mixer-link-menu menuitem[link=\"" + std::to_string(solo) + "\"]");
	REQUIRE(app.waitUntil([&] { return groups().at(0).at("channels").size() == 3; }));

	// A double click on the display line types the group's name (p. 459).
	clock->advance(1.0);
	app.ui().click(window, {line(keys), 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().key(window, "Mod+A");
	app.ui().text(window, "Band");
	app.ui().key(window, "Enter");
	REQUIRE(app.waitUntil([&] { return groups().at(0).at("name") == "Band"; }));
	REQUIRE(app.waitUntil([&] { return lineText(guitar) == "1 Band"; }));

	// Unlink Selected Channels unlinks the line's group.
	openMenu(keys);
	click(app, window, "#mixer-link-menu menuitem[link=unlink]");
	REQUIRE(app.waitUntil([&] { return groups().empty(); }));
	REQUIRE(app.waitUntil([&] { return !showsLines(); }));
}

TEST_CASE("a VCA strip has a fader and buttons and picks the link group it controls; strips show their group", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Added vca = addTrack(app, "vca", "Band");
	const uint64_t group = app.call("linkGroup.add", {{"channels", {guitar.channel, bass.channel}}, {"name", "Rhythm"}})
							   .at("group")
							   .at("id")
							   .get<uint64_t>();
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	CHECK(element(app, window, strip(vca.channel)).at("attributes").at("type") == "vca");

	// The display line shows the number and the name of the link group (reference manual p. 458).
	const auto line = [&](const Added& added)
	{ return element(app, window, strip(added.channel) + " .mixer-link").at("attributes").value("value", ""); };
	REQUIRE(app.waitUntil([&] { return line(guitar) == "1 Rhythm"; }));
	CHECK(line(vca).empty());

	// A VCA fader has a fader with the meter of its channels summed (p. 516), M, S and L, and no panner (p. 515).
	CHECK(elements(app, window, strip(vca.channel) + " fader").size() == 1);
	CHECK(elements(app, window, strip(vca.channel) + " .mixer-meter").size() == 1);
	CHECK(elements(app, window, strip(vca.channel) + " .mixer-peak").size() == 1);
	CHECK(elements(app, window, strip(vca.channel) + " .mixer-pan").empty());
	CHECK(elements(app, window, strip(vca.channel) + " button[control=listen]").size() == 1);

	// VCA Channel Controls Link Group: None, then the groups.
	const std::string select = strip(vca.channel) + " .mixer-vca-group";
	CHECK(element(app, window, select).at("attributes").at("value") == "0");
	click(app, window, select);
	app.ui().key(window, "Down");
	click(app, window, select);
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("linkGroups").at(0).at("vca") == vca.channel; }));

	// Its mute goes on to the group's channels.
	click(app, window, strip(vca.channel) + " button[control=mute]");
	REQUIRE(app.waitUntil(
		[&] { return has(element(app, window, strip(bass.channel) + " button[control=mute]"), "checked"); }));
	CHECK(channelJson(app, guitar.channel).at("mute") == true);

	// What another client changes shows.
	app.call("linkGroup.set", {{"group", group}, {"vca", 0}});
	REQUIRE(app.waitUntil([&] { return element(app, window, select).at("attributes").at("value") == "0"; }));
}

TEST_CASE("the VCA fader's pop-up menu edits the settings of the group it controls and lists its channels", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Added vca = addTrack(app, "vca", "Band");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	const std::string menu = "#mixer-link-menu";
	const auto openMenu = [&]
	{
		click(app, window, strip(vca.channel) + " .mixer-vca-menu");
		REQUIRE(app.waitUntil([&] { return has(element(app, window, menu), "open"); }));
	};

	// With no group, Edit Link Group Settings and Combine Automation are off and no channels are linked (reference
	// manual p. 516).
	openMenu();
	REQUIRE(elements(app, window, menu + " > menuitem").size() == 2);
	CHECK(element(app, window, menu + " > menuitem[link=settings]").at("attributes").contains("disabled"));
	CHECK(element(app, window, menu + " > menuitem[link=combine]").at("attributes").contains("disabled"));
	app.ui().key(window, "Escape");

	// Linked Channels shows the channels of the group it controls, Edit Link Group Settings opens that group's dialog.
	const uint64_t group =
		app.call("linkGroup.add",
			   {{"channels", {guitar.channel, bass.channel}}, {"name", "Rhythm"}, {"vca", vca.channel}})
			.at("group")
			.at("id")
			.get<uint64_t>();
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, strip(vca.channel) + " .mixer-vca-group").at("attributes").at("value") ==
				std::to_string(group);
		}));
	openMenu();
	const Json linked = elements(app, window, menu + " menu menuitem[disabled]");
	REQUIRE(linked.size() == 2);
	CHECK(linked[0].at("text") == "Guitar");
	CHECK(linked[1].at("text") == "Bass");
	click(app, window, menu + " > menuitem[link=settings]");
	const std::string dialog = "#link-group-settings-dialog";
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	CHECK(element(app, window, dialog + " [link=name]").at("attributes").at("value") == "Rhythm");
	CHECK(element(app, window, dialog + " [link=vca]").at("attributes").contains("checked"));
	click(app, window, dialog + " button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).empty(); }));

	// Combine Automation of VCA and Linked Channels passes the VCA fader's volume on to the channels.
	app.call("channel.set", {{"channel", vca.channel}, {"volume", -6.0}});
	openMenu();
	click(app, window, menu + " > menuitem[link=combine]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, vca.channel).at("volume") == 0.0; }));
	CHECK(channelJson(app, guitar.channel).at("volume") == -6.0);
	CHECK(channelJson(app, bass.channel).at("volume") == -6.0);
}

TEST_CASE("a right click in the mixer's fader section adds a VCA track", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	addTrack(app, "audio", "Guitar");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));

	// Add VCA Track (reference manual p. 516) adds one that controls no group.
	app.ui().click(window, {".mixer-channels", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-channels-menu"), "open"); }));
	click(app, window, "#mixer-channels-menu menuitem[add-track=vca]");
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	const Json vca = elements(app, window, ".mixer-channel[type=vca]");
	REQUIRE(vca.size() == 1);
	CHECK(element(app, window, ".mixer-channel[type=vca] .mixer-vca-group").at("attributes").at("value") == "0");
}

TEST_CASE("channels leaving a VCA fader ask whether they keep the combined automation; the Link Group Settings dialog "
		  "adds a new VCA fader",
	"[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Added vca = addTrack(app, "vca", "Band");
	app.call("linkGroup.add", {{"channels", {guitar.channel, bass.channel}}, {"name", "Rhythm"}, {"vca", vca.channel}});
	app.call("channel.set", {{"channel", vca.channel}, {"volume", 3.0}});
	app.call("channel.set", {{"channel", guitar.channel}, {"volume", -6.0}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	const auto group = [&] { return app.call("project.get").at("linkGroups").at(0); };
	const std::string keep = "#link-group-automation-dialog";
	const std::string select = strip(vca.channel) + " .mixer-vca-group";
	const auto openLineMenu = [&](const Added& added)
	{
		clock->advance(1.0); // no double click with the click before
		click(app, window, strip(added.channel) + " .mixer-link");
		REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-link-menu"), "open"); }));
	};
	REQUIRE(app.waitUntil([&] { return element(app, window, select).at("attributes").at("value") != "0"; }));

	// None on the display line takes the channel out of the group (reference manual p. 461): it keeps the combined
	// automation, the VCA fader's +3 dB in its fader.
	openLineMenu(guitar);
	app.ui().move(window, {"#mixer-link-menu > menuitem", 2, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, "#mixer-link-menu menuitem[link=\"0\"]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, keep).size() == 1; }));
	click(app, window, keep + " button[result=keep]");
	REQUIRE(app.waitUntil([&] { return group().at("channels") == Json::array({bass.channel}); }));
	CHECK(channelJson(app, guitar.channel).at("volume") == -3.0);

	// The VCA fader's drop-down list's None (p. 516): Cancel changes nothing and the list shows the group again,
	// Revert takes the VCA fader away and leaves the channel's own fader.
	const std::string controlled = element(app, window, select).at("attributes").at("value").get<std::string>();
	const auto pickNone = [&]
	{
		click(app, window, select);
		app.ui().key(window, "Up");
		click(app, window, select);
		REQUIRE(app.waitUntil([&] { return elements(app, window, keep).size() == 1; }));
	};
	pickNone();
	click(app, window, keep + " button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return element(app, window, select).at("attributes").at("value") == controlled; }));
	CHECK(group().at("vca") == vca.channel);
	pickNone();
	click(app, window, keep + " button[result=revert]");
	// The mixer reads the project again after the engine's history.changed, which comes before the answer: once the UI
	// has every answer, the Link Group Settings dialog below opens without the VCA fader, not from the read before.
	REQUIRE(app.waitUntil([&] { return group().at("vca") == 0 && app.appUi().binding().waiting() == 0; }));
	CHECK(channelJson(app, bass.channel).at("volume") == 0.0);

	// The Link Group Settings dialog's Select VCA Fader lists the VCA faders and New VCA Fader, which adds one that
	// controls the group (p. 517).
	openLineMenu(bass);
	click(app, window, "#mixer-link-menu menuitem[link=settings]");
	const std::string dialog = "#link-group-settings-dialog";
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	CHECK(!element(app, window, dialog + " [link=vca]").at("attributes").contains("checked"));
	click(app, window, dialog + " [link=vca]");
	CHECK(
		element(app, window, dialog + " [link=vcaFader]").at("attributes").at("value") == std::to_string(vca.channel));
	click(app, window, dialog + " [link=vcaFader]");
	app.ui().key(window, "Down");
	click(app, window, dialog + " [link=vcaFader]");
	CHECK(element(app, window, dialog + " [link=vcaFader]").at("attributes").at("value") == "new");
	click(app, window, dialog + " button[result=ok]");
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	CHECK(group().at("vca") != 0);
	CHECK(group().at("vca") != vca.channel);
	CHECK(elements(app, window, keep).empty()); // nothing left a VCA fader

	// The toolbar's Link on a linked channel unlinks its group, asking first as Unlink Selected Channels does
	// (pp. 459-461): Keep leaves the new VCA fader's +2 dB in the channel's fader.
	app.call("channel.set", {{"channel", group().at("vca")}, {"volume", 2.0}});
	clock->advance(1.0);
	click(app, window, strip(bass.channel) + " .mixer-channel-name");
	click(app, window, "#mixer-link-channels");
	REQUIRE(app.waitUntil([&] { return elements(app, window, keep).size() == 1; }));
	click(app, window, keep + " button[result=keep]");
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("linkGroups").empty(); }));
	CHECK(channelJson(app, bass.channel).at("volume") == 2.0);
}

TEST_CASE("the display line's Edit Link Group Settings and a modifier double click open the Link Group Settings dialog",
	"[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Added vca = addTrack(app, "vca", "Band");
	app.call("linkGroup.add", {{"channels", {guitar.channel, bass.channel}}, {"name", "Rhythm"}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	const auto group = [&] { return app.call("project.get").at("linkGroups").at(0); };
	const std::string line = strip(bass.channel) + " .mixer-link";
	REQUIRE(
		app.waitUntil([&] { return element(app, window, line).at("attributes").value("value", "") == "1 Rhythm"; }));
	const std::string dialog = "#link-group-settings-dialog";
	const auto field = [&](const std::string& link) { return element(app, window, dialog + " [link=" + link + "]"); };
	const auto checked = [&](const std::string& link) { return field(link).at("attributes").contains("checked"); };
	const auto disabled = [&](const std::string& link) { return field(link).at("attributes").contains("disabled"); };

	// The display line's menu opens it for the line's group (reference manual p. 459), with what the group links.
	clock->advance(1.0);
	click(app, window, line);
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-link-menu"), "open"); }));
	click(app, window, "#mixer-link-menu menuitem[link=settings]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	CHECK(field("name").at("attributes").at("value") == "Rhythm");
	CHECK(checked("volume"));
	CHECK(checked("sends"));
	CHECK(checked("routing"));   // on by default (reference manual p. 458)
	CHECK(checked("selection")); // likewise
	CHECK(!checked("pan"));
	CHECK(!checked("inserts"));
	CHECK(!checked("automation"));
	CHECK(!checked("vca"));
	CHECK(disabled("vcaFader"));

	// Use VCA Fader turns the volume off (p. 517) and picks the VCA fader; with a VCA fader only the sends and the
	// routing stay on (p. 458), so the dialog disables the rest. OK sends what the dialog shows.
	click(app, window, dialog + " [link=pan]");
	click(app, window, dialog + " [link=mute]");
	click(app, window, dialog + " [link=vca]");
	CHECK(disabled("volume"));
	CHECK(disabled("eq"));
	CHECK(disabled("inserts"));
	CHECK(disabled("automation"));
	CHECK(disabled("selection"));
	CHECK(!disabled("sends"));
	CHECK(!disabled("routing"));
	CHECK(!disabled("vcaFader"));
	CHECK(field("vcaFader").at("attributes").at("value") == std::to_string(vca.channel));
	click(app, window, dialog + " [link=name]");
	app.ui().key(window, "Mod+A");
	app.ui().text(window, "Band");
	click(app, window, dialog + " button[result=ok]");
	REQUIRE(app.waitUntil([&] { return group().at("vca") == vca.channel; }));
	const Json linked = group();
	CHECK(linked.at("name") == "Band");
	CHECK(linked.at("pan") == false); // with a VCA fader only the sends and the routing are linked (p. 458)
	CHECK(linked.at("mute") == false);
	CHECK(linked.at("volume") == false);
	CHECK(linked.at("sends") == true);
	CHECK(linked.at("routing") == true);
	CHECK(linked.at("selection") == false);
	CHECK(linked.at("inserts") == false);
	CHECK(linked.at("eq") == false);
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).empty(); }));
	// The mixer has the change too: the VCA strip picks the group.
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, strip(vca.channel) + " .mixer-vca-group").at("attributes").at("value") ==
				linked.at("id").dump();
		}));

	// A double click with a modifier key opens it too, instead of typing the name; Cancel changes nothing.
	const auto sets = [&]
	{
		const Json commands = app.call("engine.commandLog").at("commands");
		return std::count_if(commands.begin(), commands.end(),
			[](const Json& command) { return command.at("command") == "linkGroup.set"; });
	};
	const auto before = sets();
	clock->advance(1.0);
	app.ui().click(window, {line, 0, std::nullopt}, ui::MouseButton::Left, 2, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	CHECK(!has(element(app, window, line), "editing"));
	CHECK(checked("vca"));
	CHECK(!checked("volume"));
	// Turning Use VCA Fader off again turns the volume back on (p. 517).
	click(app, window, dialog + " [link=vca]");
	CHECK(checked("volume"));
	CHECK(!disabled("volume"));
	CHECK(!disabled("inserts"));
	CHECK(!disabled("selection"));
	CHECK(disabled("vcaFader"));
	click(app, window, dialog + " button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).empty(); }));
	REQUIRE(app.appUi().binding().settle(std::chrono::seconds(5)));
	CHECK(sets() == before);

	// OK without a VCA fader sends the new links too: inserts on, routing off, the volume link back on.
	clock->advance(1.0);
	click(app, window, line);
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-link-menu"), "open"); }));
	click(app, window, "#mixer-link-menu menuitem[link=settings]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	CHECK(checked("vca"));
	click(app, window, dialog + " [link=vca]");
	click(app, window, dialog + " [link=inserts]");
	click(app, window, dialog + " [link=routing]");
	click(app, window, dialog + " [link=selection]");
	click(app, window, dialog + " button[result=ok]");
	// Its channels leave the VCA fader: the mixer asks whether they keep the combined automation (p. 518).
	const std::string keep = "#link-group-automation-dialog";
	REQUIRE(app.waitUntil([&] { return elements(app, window, keep).size() == 1; }));
	click(app, window, keep + " button[result=revert]");
	REQUIRE(app.waitUntil([&] { return group().at("vca") == 0; }));
	CHECK(group().at("volume") == true);
	CHECK(group().at("inserts") == true);
	CHECK(group().at("routing") == false);
	CHECK(group().at("selection") == true);
}

TEST_CASE("the toolbar's Link links the selected channels through the Link Group Settings dialog and unlinks them; "
		  "Edit Link Group Settings edits the selected channel's group",
	"[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	addTrack(app, "audio", "Keys");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	const auto groups = [&] { return app.call("project.get").at("linkGroups"); };
	const auto name = [](const Added& track) { return strip(track.channel) + " .mixer-channel-name"; };
	const auto disabled = [&](const std::string& selector)
	{ return element(app, window, selector).at("attributes").contains("disabled"); };
	const std::string link = "#mixer-link-channels";
	const std::string edit = "#mixer-link-settings";
	const std::string dialog = "#link-group-settings-dialog";
	const auto field = [&](const std::string& item) { return element(app, window, dialog + " [link=" + item + "]"); };
	const auto checked = [&](const std::string& item) { return field(item).at("attributes").contains("checked"); };

	// Without a selection there is nothing to link or edit.
	CHECK(disabled(link));
	CHECK(disabled(edit));

	// Link opens the Link Group Settings dialog for the selected channels (reference manual p. 459), with what a new
	// group links by default: the volume, the sends, the routing and the selection (p. 458).
	click(app, window, name(guitar));
	app.ui().click(window, {name(bass), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!disabled(link));
	CHECK(disabled(edit)); // neither is linked yet
	click(app, window, link);
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	CHECK(field("name").at("attributes").value("value", "").empty());
	CHECK(checked("volume"));
	CHECK(checked("sends"));
	CHECK(checked("routing"));
	CHECK(checked("selection"));
	CHECK(!checked("pan"));
	CHECK(!checked("vca"));
	CHECK(!field("vca").at("attributes").contains("disabled")); // New VCA Fader is always there (p. 517)
	click(app, window, dialog + " [link=pan]");
	click(app, window, dialog + " [link=name]");
	app.ui().text(window, "Rhythm");
	click(app, window, dialog + " button[result=ok]");
	REQUIRE(app.waitUntil([&] { return groups().size() == 1; }));
	const Json group = groups().at(0);
	CHECK(group.at("name") == "Rhythm");
	CHECK(group.at("channels") == Json::array({guitar.channel, bass.channel}));
	CHECK(group.at("pan") == true);
	CHECK(group.at("volume") == true);
	CHECK(group.at("selection") == true);
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, strip(bass.channel) + " .mixer-link").at("attributes").value("value", "") ==
				"1 Rhythm";
		}));

	// Edit Link Group Settings opens the dialog for the selected channel's group (p. 460); Cancel sends nothing.
	CHECK(!disabled(edit));
	click(app, window, edit);
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	CHECK(field("name").at("attributes").at("value") == "Rhythm");
	CHECK(checked("pan"));
	click(app, window, dialog + " button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).empty(); }));

	// Link with a linked channel selected unlinks its group (p. 460).
	click(app, window, link);
	REQUIRE(app.waitUntil([&] { return groups().empty(); }));
}

TEST_CASE(
	"selecting a channel of a link group selects the group's channels while the group links the selection", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Added keys = addTrack(app, "audio", "Keys");
	const Added pads = addTrack(app, "audio", "Pads");
	app.call("linkGroup.add", {{"channels", {guitar.channel, bass.channel}}, {"name", "Rhythm"}});
	app.call("linkGroup.add", {{"channels", {keys.channel, pads.channel}}, {"name", "Chords"}, {"selection", false}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, window, strip(pads.channel) + " .mixer-link").at("attributes").value("value", "") ==
				"2 Chords";
		}));
	const auto name = [](const Added& track) { return strip(track.channel) + " .mixer-channel-name"; };
	const auto selected = [&]
	{
		std::vector<uint64_t> ids;
		for (const Json& each : elements(app, window, ".mixer-channel.selected"))
			ids.push_back(std::stoull(each.at("attributes").at("channel").get<std::string>()));
		return ids;
	};

	// Selection is on by default (reference manual pp. 458, 460): the group comes along, also out of the selection.
	// A Shift-click with no anchor yet, the first click in the mixer, acts as a plain click and takes the group too.
	app.ui().click(window, {name(bass), 0, std::nullopt}, ui::MouseButton::Left, 1, {"shift"});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(selected() == std::vector<uint64_t>{guitar.channel, bass.channel});
	click(app, window, name(bass));
	CHECK(selected() == std::vector<uint64_t>{guitar.channel, bass.channel});
	// A Shift-click range takes along the groups of every channel in it: Bass to Keys keeps Bass's group mate Guitar.
	app.ui().click(window, {name(keys), 0, std::nullopt}, ui::MouseButton::Left, 1, {"shift"});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(selected() == std::vector<uint64_t>{guitar.channel, bass.channel, keys.channel});
	click(app, window, name(bass));
	CHECK(selected() == std::vector<uint64_t>{guitar.channel, bass.channel});
	app.ui().click(window, {name(guitar), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(selected().empty());
	// Without it, a channel is selected alone.
	click(app, window, name(keys));
	CHECK(selected() == std::vector<uint64_t>{keys.channel});
}

TEST_CASE("a strip's context menu links the selected channels and adds a VCA track for them", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Added keys = addTrack(app, "audio", "Keys");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	const auto groups = [&] { return app.call("project.get").at("linkGroups"); };
	const auto name = [](const Added& track) { return strip(track.channel) + " .mixer-channel-name"; };
	const std::string dialog = "#link-group-settings-dialog";
	const std::string menu = "#mixer-channel-menu";

	// Link Selected Channels opens the Link Group Settings dialog for them (reference manual p. 459); without a name
	// the engine names the group.
	click(app, window, name(guitar));
	app.ui().click(window, {name(bass), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().click(window, {name(bass), 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&] { return has(element(app, window, menu), "open"); }));
	click(app, window, menu + " menuitem[link-selected=new]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	click(app, window, dialog + " button[result=ok]");
	REQUIRE(app.waitUntil([&] { return groups().size() == 1; }));
	CHECK(groups().at(0).at("name") == "Link Group 1");
	CHECK(groups().at(0).at("channels") == Json::array({guitar.channel, bass.channel}));

	// Add VCA Track to Selected Tracks (p. 517) links them in a new group that a new VCA fader controls; with a VCA
	// fader the group doesn't link the selection.
	click(app, window, name(keys));
	app.ui().click(window, {name(keys), 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&] { return has(element(app, window, menu), "open"); }));
	click(app, window, menu + " menuitem[link-selected=vca]");
	REQUIRE(app.waitUntil([&] { return groups().size() == 2; }));
	const Json group = groups().at(1);
	CHECK(group.at("channels") == Json::array({keys.channel}));
	CHECK(group.at("vca") != 0);
	CHECK(group.at("selection") == false);
	REQUIRE(app.waitUntil([&] { return elements(app, window, ".mixer-channel[type=vca]").size() == 1; }));
}

TEST_CASE("Sus on the mixer's toolbar changes a linked channel alone", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	app.call("linkGroup.add", {{"channels", {guitar.channel, bass.channel}}, {"mute", true}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	const std::string sus = "#mixer-link-suspend";

	// While Sus is on, the strip's changes don't go on to the linked channels (reference manual p. 460).
	click(app, window, sus);
	CHECK(has(element(app, window, sus), "checked"));
	app.ui().drag(window, {strip(guitar.channel) + " .fader-cap", 0, std::nullopt},
		{strip(guitar.channel) + " .mixer-volume", 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("volume").get<double>() < -30.0; }));
	CHECK(channelJson(app, bass.channel).at("volume") == 0.0);
	click(app, window, strip(guitar.channel) + " button[control=mute]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("mute") == true; }));
	CHECK(channelJson(app, bass.channel).at("mute") == false);

	// Off again, they do.
	click(app, window, sus);
	CHECK(!has(element(app, window, sus), "checked"));
	click(app, window, strip(guitar.channel) + " button[control=mute]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("mute") == false; }));
	click(app, window, strip(bass.channel) + " button[control=mute]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("mute") == true; }));
}

TEST_CASE("Sus keeps routing the selection to the selected channels", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Added keys = addTrack(app, "audio", "Keys");
	app.call("linkGroup.add", {{"channels", {guitar.channel, bass.channel}}, {"routing", true}, {"selection", false}});
	const uint64_t output = bus(app, "output");
	const uint64_t destination =
		app.call("bus.add", {{"direction", "output"}, {"format", "stereo"}}).at("bus").at("id").get<uint64_t>();
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	showRouting(app, window, guitar.channel);
	click(app, window, strip(guitar.channel) + " .mixer-channel-name");
	app.ui().click(
		window, {strip(keys.channel) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	REQUIRE(selectedChannels(app, window) == std::vector<uint64_t>{guitar.channel, keys.channel});

	// Shift-Alt routing (reference manual p. 471) with Sus on (p. 460) leaves Guitar's group mate Bass alone.
	click(app, window, "#mixer-link-suspend");
	pickRoute(app, window, guitar.channel, "output", destination, {"shift", "alt"});
	CHECK(channelJson(app, guitar.channel).at("output") == destination);
	CHECK(channelJson(app, keys.channel).at("output") == destination);
	CHECK(channelJson(app, bass.channel).at("output") == output);
}

TEST_CASE("Alt held suspends linking, Abs passes values on as given and Q-Link links the selected channels", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Added keys = addTrack(app, "audio", "Keys");
	app.call("linkGroup.add", {{"channels", {guitar.channel, bass.channel}}, {"mute", true}, {"selection", false}});
	app.call("channel.set", {{"channel", bass.channel}, {"volume", -10.0}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	// As the strips show it, which is what the next click toggles.
	const auto muted = [&](const Added& track)
	{ return has(element(app, window, strip(track.channel) + " button[control=mute]"), "checked"); };
	const auto clickMute = [&](const Added& track, const std::vector<std::string>& modifiers)
	{
		app.ui().click(window, {strip(track.channel) + " button[control=mute]", 0, std::nullopt}, ui::MouseButton::Left,
			1, modifiers);
	};

	// Alt held changes the channel alone, as Sus does (reference manual p. 460).
	clickMute(guitar, {"alt"});
	REQUIRE(app.waitUntil([&] { return muted(guitar); }));
	CHECK(!muted(bass));
	app.call("channel.set", {{"channel", guitar.channel}, {"mute", false}});
	REQUIRE(app.waitUntil([&] { return !muted(guitar); }));

	// Abs: the linked fader takes the value as given instead of moving by as much (p. 460).
	click(app, window, "#mixer-link-absolute");
	CHECK(has(element(app, window, "#mixer-link-absolute"), "checked"));
	app.ui().drag(window, {strip(guitar.channel) + " .fader-cap", 0, std::nullopt},
		{strip(guitar.channel) + " .mixer-volume", 0, std::nullopt});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json project = app.call("project.get");
			const auto volume = [&](uint64_t id)
			{
				for (const Json& channel : project.at("channels"))
					if (channel.at("id") == id)
						return channel.at("volume").get<double>();
				return 0.0;
			};
			return volume(guitar.channel) < -30.0 && volume(bass.channel) == volume(guitar.channel);
		}));
	click(app, window, "#mixer-link-absolute");
	CHECK(!has(element(app, window, "#mixer-link-absolute"), "checked"));

	// Q-Link: a change of a selected channel goes on to the other selected ones, also without a group (p. 461).
	click(app, window, strip(keys.channel) + " .mixer-channel-name");
	app.ui().click(
		window, {strip(guitar.channel) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	REQUIRE(selectedChannels(app, window) == std::vector<uint64_t>{guitar.channel, keys.channel});
	click(app, window, "#mixer-link-quick");
	CHECK(has(element(app, window, "#mixer-link-quick"), "checked"));
	// Pressing a selected channel's control keeps the selection; Guitar's group takes Bass along (p. 460).
	clickMute(keys, {});
	REQUIRE(app.waitUntil([&] { return muted(keys) && muted(guitar) && muted(bass); }));
	CHECK(selectedChannels(app, window) == std::vector<uint64_t>{guitar.channel, keys.channel});
	click(app, window, "#mixer-link-quick");
	CHECK(!has(element(app, window, "#mixer-link-quick"), "checked"));
	// Shift+Alt held links them for as long as it is held.
	clickMute(guitar, {"shift", "alt"});
	REQUIRE(app.waitUntil([&] { return !muted(guitar) && !muted(keys) && !muted(bass); }));
	CHECK(selectedChannels(app, window) == std::vector<uint64_t>{guitar.channel, keys.channel});
	// Without either, the change stays on the channel (and its group).
	clickMute(keys, {});
	REQUIRE(app.waitUntil([&] { return muted(keys) && !muted(guitar) && !muted(bass); }));
}

TEST_CASE(
	"Edit Link Group Settings for a selected VCA fader opens the group it controls, also when it is in another", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Added rhythm = addTrack(app, "vca", "Rhythm VCA");
	const Added band = addTrack(app, "vca", "Band VCA");
	// Nested VCA faders (reference manual p. 518): Rhythm VCA controls Rhythm and is in Band, which Band VCA controls.
	app.call(
		"linkGroup.add", {{"channels", {guitar.channel, bass.channel}}, {"name", "Rhythm"}, {"vca", rhythm.channel}});
	app.call("linkGroup.add", {{"channels", {rhythm.channel}}, {"name", "Band"}, {"vca", band.channel}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	const std::string edit = "#mixer-link-settings";
	const std::string dialog = "#link-group-settings-dialog";

	click(app, window, strip(rhythm.channel) + " .mixer-channel-name");
	REQUIRE(selectedChannels(app, window) == std::vector<uint64_t>{rhythm.channel});
	REQUIRE(app.waitUntil([&] { return !element(app, window, edit).at("attributes").contains("disabled"); }));
	click(app, window, edit);
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).size() == 1; }));
	CHECK(element(app, window, dialog + " [link=name]").at("attributes").at("value") == "Rhythm");
	CHECK(element(app, window, dialog + " [link=vca]").at("attributes").contains("checked"));
	click(app, window, dialog + " button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, window, dialog).empty(); }));
}

TEST_CASE("a mixer step the engine refuses shows the engine's value again and leaves no undo step", "[ui]")
{
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Window window = openMixer(app, 1);
	const std::string fader = strip(guitar.channel) + " fader";
	REQUIRE(app.waitUntil([&] { return elements(app, window, fader).size() == 1; }));
	app.call("channel.set", {{"channel", guitar.channel}, {"volume", -12.0}});
	REQUIRE(app.waitUntil([&] { return valueOf(app, window, fader) == -12.0; }));
	const int64_t position = historyPosition(app);

	// Two wheel turns: the first step goes, the second waits for its answer. Removing the track in between makes the
	// engine refuse the second: the channel its command changes is gone.
	app.ui().wheel(window, {fader, 0, std::nullopt}, 0.0F, 1.0F);
	app.ui().wheel(window, {fader, 0, std::nullopt}, 0.0F, 1.0F);
	app.call("track.remove", {{"track", guitar.track}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(guitar.channel)).empty(); }));
	// The refused step shows in the command log, as the inspector's refused change does.
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json commands = app.call("engine.commandLog").at("commands");
			return std::any_of(commands.begin(), commands.end(), [](const Json& command)
				{ return command.at("command") == "history.transaction" && command.contains("error"); });
		}));

	// Undo brings the track back: the strip is built again and its fader shows the engine's volume, the value the
	// first turn took, not the refused second's and not the widget's default.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, window, fader).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return valueOf(app, window, fader) == Catch::Approx(-12.1).margin(1e-4); }));
	CHECK(channelJson(app, guitar.channel).at("volume").get<double>() == Catch::Approx(-12.1).margin(1e-4));
	CHECK(historyPosition(app) == position + 1); // the gesture's one step; the refused one left none
}

TEST_CASE("a strip made again while its fader's step is in flight shows the engine's volume at once", "[ui]")
{
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Window window = openMixer(app, 1);
	const std::string fader = strip(guitar.channel) + " fader";
	REQUIRE(app.waitUntil([&] { return elements(app, window, fader).size() == 1; }));
	app.call("channel.set", {{"channel", guitar.channel}, {"volume", -12.0}});
	REQUIRE(app.waitUntil([&] { return valueOf(app, window, fader) == -12.0; }));
	const int64_t position = historyPosition(app);

	// A slow query, sent just before the shell step: the engine runs everything the UI sends after it only once it is
	// through, so the step hands on just what is queued already, the wheel turns' steps and the visibility changes,
	// and none of the project reads they bring on their way. What the rebuilt strip shows can be checked then.
	// It is through when the test says so, not after a time that a slow machine, or more to draw in the rebuilt strips,
	// could outlast.
	const auto through = std::make_shared<std::atomic<bool>>(false);
	app.engine().registerCommand(
		{"test.slowRead", 1, "Reads slowly.", engine::CommandInfo{}.parameters, Json::object(), true},
		[through](engine::CommandContext&)
		{
			const auto limit = std::chrono::steady_clock::now() + test::g_waitTimeout;
			while (!through->load() && std::chrono::steady_clock::now() < limit)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			return Json::object();
		});

	// Two wheel turns: the first step goes and runs, the second waits for the first's answer. Hiding and showing the
	// output bus makes every strip again while the second step is still in flight, since its answer waits behind the
	// slow query.
	app.ui().wheel(window, {fader, 0, std::nullopt}, 0.0F, 1.0F);
	app.ui().wheel(window, {fader, 0, std::nullopt}, 0.0F, 1.0F);
	REQUIRE(app.appUi().binding().waiting("history.transaction") == 1);
	const uint64_t output = bus(app, "output");
	app.call("mixer.set", {{"mixer", "window1"}, {"hidden", {output}}});
	app.call("mixer.set", {{"mixer", "window1"}, {"hidden", Json::array()}});
	engine::Client(app.engine()).send("test.slowRead");
	app.shell().step(std::chrono::milliseconds(0));

	// The new fader has no value of its own, so it shows the engine's volume as the mixer's project has it, right
	// away, instead of the widget's default of 0 until the step in flight is answered (the HasAttribute exceptions
	// in Mixer::updateStrip). The project has the first step's volume from its channel.changed (#1881).
	REQUIRE(app.waitUntil([&] { return elements(app, window, fader).size() == 1; }));
	CHECK(valueOf(app, window, fader) == Catch::Approx(-12.1).margin(1e-4));

	// Once the slow query is through, the fader follows the answered step and the engine and the control agree.
	through->store(true);
	REQUIRE(app.waitUntil([&] { return valueOf(app, window, fader) == Catch::Approx(-12.2).margin(1e-4); }));
	CHECK(channelJson(app, guitar.channel).at("volume").get<double>() == Catch::Approx(-12.2).margin(1e-4));
	CHECK(historyPosition(app) == position + 1); // the gesture's one undo step; visibility isn't one
}

TEST_CASE("an inspector wheel turn follows a released mixer's waiting fader step", "[ui]")
{
	test::CommandHolds holds;
	test::UiApp app({1024, 600});
	const test::ReleaseHolds releaseHolds{holds};
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	app.appUi().docking().open("inspector");
	app.appUi().trackList()->select({guitar.track});
	const Window window = openMixer(app, 1);
	const std::string fader = strip(guitar.channel) + " fader";
	const std::string field = ".inspector valuefield[control=volume]";
	app.call("channel.set", {{"channel", guitar.channel}, {"volume", -12.0}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, window, fader).size() == 1 && elements(app, std::nullopt, field).size() == 1 &&
				valueOf(app, window, fader) == -12.0 && valueOf(app, std::nullopt, field) == -12.0;
		}));
	const int64_t position = historyPosition(app);
	app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test.", engine::CommandInfo{}.parameters, Json::object(), true},
		[&](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(app.engine());
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	test::LateDrag drag(app, window, fader);
	drag.nudge(1);
	drag.nudge(1);
	const double dragged = drag.value();
	CHECK(app.appUi().binding().waiting("history.transaction") == 1);
	drag.release(false);
	app.ui().wheel(std::nullopt, {field, 0, std::nullopt}, 0.0F, 1.0F);
	const double wanted = valueOf(app, std::nullopt, field);
	CHECK(wanted != dragged);
	holds.release(1);
	REQUIRE(app.appUi().binding().settle(std::chrono::seconds(5)));
	REQUIRE(channelJson(app, guitar.channel).at("volume") == Catch::Approx(wanted).margin(1e-4));
	CHECK(historyPosition(app) == position + 2);
	REQUIRE(app.waitUntil(
		[&]
		{
			return valueOf(app, window, fader) == Catch::Approx(wanted).margin(1e-4) &&
				valueOf(app, std::nullopt, field) == Catch::Approx(wanted).margin(1e-4);
		}));
	app.call("history.undo");
	CHECK(channelJson(app, guitar.channel).at("volume") == Catch::Approx(dragged).margin(1e-4));
}

namespace
{
	// A drag of a strip control by moves of a pixel, each answered by the engine before the next, as when the mouse
	// moves once a frame: down and up again in a zigzag 20 pixels deep, ending 20 pixels down. Or with Wheel, as many
	// turns of the mouse wheel over it, each a step down, until the mouse leaves. Counts the project reads that the
	// UI's views sent meanwhile, and how long each move or turn took until the UI had handed on what the engine
	// answered and drawn it.
	struct Drag
	{
		size_t reads = 0;   // project.get
		size_t queries = 0; // what the views showing no channel ask after a project read: editor.inPlace, event.get
		std::vector<double> milliseconds; // per move
		double value = 0.0;               // the control's when the drag ended
	};

	enum class Gesture : std::uint8_t
	{
		Drag,
		Wheel
	};

	Drag drag(test::UiApp& app, Window window, const std::string& selector, int moves, Gesture gesture = Gesture::Drag)
	{
		ui::EngineBinding& binding = app.appUi().binding();
		const auto settled = [&binding]
		{ return binding.waiting("history.transaction") == 0 && binding.waiting("project.get") == 0; };
		// Every answer to what the setup's views asked, not only to their reads: a query of theirs answered once the
		// counting had begun counted as the drag's. The step hands on the events of the setup's last commands, which
		// reach the binding before their results reach the test, so the views have sent what those events make them
		// ask (64 tracks under sanitizers).
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil([&binding] { return binding.waiting() == 0; }, std::chrono::seconds(60)));
		Drag result;
		const ui::Subscription reads =
			binding.onResult("project.get", [&result](const engine::Result&) { ++result.reads; });
		std::vector<ui::Subscription> queries;
		for (const char* query : {"editor.inPlace", "editor.get", "event.get"})
			queries.push_back(binding.onResult(query, [&result](const engine::Result&) { ++result.queries; }));
		Rml::Context& context = window ? app.shell().find(*window)->context() : app.main().context();
		const Json box = element(app, window, selector).at("box");
		const int x = box.at("x").get<int>() + (box.at("width").get<int>() / 2);
		const int y = box.at("y").get<int>() + (box.at("height").get<int>() / 2);
		const bool wheel = gesture == Gesture::Wheel;
		context.ProcessMouseMove(x, y, 0);
		if (!wheel)
			context.ProcessMouseButtonDown(0, 0);
		for (int move = 0; move < moves; ++move)
		{
			const int phase = move % 40;
			const auto start = std::chrono::steady_clock::now();
			if (wheel)
				context.ProcessMouseWheel(Rml::Vector2f(0.0F, 1.0F), 0);
			else
				context.ProcessMouseMove(x, y + 1 + (phase < 20 ? phase : 40 - phase), 0);
			do
			{
				app.shell().step(std::chrono::milliseconds(0));
			} while (!settled());
			result.milliseconds.push_back(
				std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
		}
		result.value = valueOf(app, window, selector);
		if (wheel)
			context.ProcessMouseMove(0, 0, 0); // leaves the control, which ends the turns' gesture
		else
			context.ProcessMouseButtonUp(0, 0);
		REQUIRE(app.waitUntil(settled, std::chrono::seconds(60)));
		return result;
	}

	// Adds audio tracks, the first called Guitar, and an effect track for their sends.
	Added addTracks(test::UiApp& app, int count)
	{
		const Added guitar = addTrack(app, "audio", "Guitar");
		addTrack(app, "effect", "Reverb");
		for (int track = 1; track < count; ++track)
			addTrack(app, "audio", "Track " + std::to_string(track + 1));
		return guitar;
	}

	// A click on a switch of a track in the track list, until the UI has handed on everything that it led to.
	struct Switched
	{
		size_t reads = 0; // project.get
		double milliseconds = 0.0;
		double longestStep = 0.0; // of the UI's loop, in milliseconds
	};

	Switched switchTrack(test::UiApp& app, uint64_t track, const std::string& control)
	{
		ui::EngineBinding& binding = app.appUi().binding();
		// What the setup's views asked is answered first, as in drag().
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil([&binding] { return binding.waiting() == 0; }));
		Switched result;
		const ui::Subscription reads =
			binding.onResult("project.get", [&result](const engine::Result&) { ++result.reads; });
		const std::string button =
			"#track-list listitem[value=\"" + std::to_string(track) + "\"] button[control=" + control + "]";
		using Milliseconds = std::chrono::duration<double, std::milli>;
		const auto start = std::chrono::steady_clock::now();
		app.ui().click(std::nullopt, {button, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		REQUIRE(binding.waiting() != 0);
		// Every step is timed, also the one that waits for the answer and rebuilds the views: waitUntil would run
		// steps of its own between two looks.
		while (binding.waiting() != 0)
		{
			const auto step = std::chrono::steady_clock::now();
			REQUIRE(step - start < test::g_waitTimeout);
			app.shell().step(std::chrono::milliseconds(0));
			result.longestStep =
				std::max(result.longestStep, Milliseconds(std::chrono::steady_clock::now() - step).count());
		}
		result.milliseconds = Milliseconds(std::chrono::steady_clock::now() - start).count();
		return result;
	}

	// Every view read the whole project after each step of a drag, which lagged behind the mouse in large projects
	// (#1881): the views take channel.changed instead, and read only after other changes. The test cases below drag in
	// a project of 18 tracks, with the project window, the inspector and the mixer open. Each gesture has a test case
	// of its own, since each starts the app: all five in one took 170 to 300 s under tsan, and ctest stops a test at
	// 300 s. 20 moves are enough to see a read per move: 100 took up to 54 s in CI, and over 300 s in a Debug build.
	struct DragFixture
	{
		DragFixture() : app({1024, 600}), display(app.appUi().showProject())
		{
			app.appUi().docking().open("inspector");
			guitar = addTracks(app, 16);
			// A selected part, which the info line shows (event.get) after each project read.
			const Added keys = addTrack(app, "midi", "Keys");
			const Json part =
				app.call("midiPart.add", {{"track", keys.track}, {"position", 0}, {"length", 1920}}).at("part");
			REQUIRE(app.waitUntil([&] { return display.project().at("midiParts").size() == 1; }));
			display.select({part.at("id").get<uint64_t>()});
			app.appUi().trackList()->select({guitar.track});
			window = openMixer(app, 1);
			fader = strip(guitar.channel) + " fader";
			REQUIRE(app.waitUntil(
				[this] { return elements(app, window, fader).size() == 1 && valueOf(app, main, field) == 0.0; }));
			position = historyPosition(app);
		}

		Json channel() { return channelJson(app, guitar.channel); }

		test::UiApp app;
		ui::EventDisplay& display;
		Added guitar;
		Window window;
		const Window main = std::nullopt;
		std::string fader;
		const std::string field = ".inspector valuefield[control=volume]";
		int64_t position = 0;
	};
}

TEST_CASE("a fader drag follows the mouse without reading the project, in one undo step", "[ui]")
{
	DragFixture f;
	const Drag dragged = drag(f.app, f.window, f.fader, 20);
	CHECK(dragged.reads <= 1);
	CHECK(dragged.queries <= 2);
	CHECK(dragged.value < 0.0);
	// The fader, its dB text, the inspector and the engine end at the same value, in one undo step.
	CHECK(f.channel().at("volume") == Catch::Approx(dragged.value).margin(0.001));
	const auto text = [&f]
	{ return element(f.app, f.window, strip(f.guitar.channel) + " .mixer-volume").at("text").get<std::string>(); };
	CHECK(std::stod(text()) == Catch::Approx(dragged.value).margin(0.051));
	CHECK(valueOf(f.app, f.main, f.field) == Catch::Approx(dragged.value).margin(0.051));
	CHECK(historyPosition(f.app) == f.position + 1);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil(
		[&f] { return valueOf(f.app, f.window, f.fader) == 0.0 && valueOf(f.app, f.main, f.field) == 0.0; }));
	CHECK(text() == "0.0");
	CHECK(f.channel().at("volume") == 0.0);

	// A step that changes more than a channel still has those views ask, so the counts above see them.
	size_t asked = 0;
	const ui::Subscription inPlace =
		f.app.appUi().binding().onResult("editor.inPlace", [&asked](const engine::Result&) { ++asked; });
	f.app.call("track.set", {{"track", f.guitar.track}, {"name", "Lead"}});
	CHECK(f.app.waitUntil([&asked] { return asked != 0; }));
}

TEST_CASE("a fader drag with the MIDI Remote tab open reads the project at most once", "[ui]")
{
	DragFixture f;
	f.app.appUi().docking().open("midiRemote");
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().docking().showing("midiRemote"); }));
	const Drag dragged = drag(f.app, f.window, f.fader, 20);
	CHECK(dragged.reads <= 1);
	CHECK(dragged.queries <= 2);
	CHECK(dragged.value < 0.0);
	CHECK(f.channel().at("volume") == Catch::Approx(dragged.value).margin(0.001));
	CHECK(historyPosition(f.app) == f.position + 1);
}

TEST_CASE(
	"a drag of the inspector's volume field follows the mouse without reading the project, in one undo step", "[ui]")
{
	DragFixture f;
	const Drag dragged = drag(f.app, f.main, f.field, 20);
	CHECK(dragged.reads <= 1);
	CHECK(dragged.queries <= 2);
	CHECK(dragged.value != 0.0);
	CHECK(f.channel().at("volume") == Catch::Approx(dragged.value).margin(0.051));
	REQUIRE(f.app.waitUntil(
		[&] { return valueOf(f.app, f.window, f.fader) == Catch::Approx(dragged.value).margin(0.051); }));
	CHECK(historyPosition(f.app) == f.position + 1);
}

TEST_CASE("a panner drag follows the mouse without reading the project, in one undo step", "[ui]")
{
	DragFixture f;
	const std::string pan = strip(f.guitar.channel) + " [param=pan]";
	const Drag dragged = drag(f.app, f.window, pan, 20);
	CHECK(dragged.reads <= 1);
	CHECK(dragged.queries <= 2);
	CHECK(dragged.value != 0.0);
	CHECK(f.channel().at("pan") == Catch::Approx(dragged.value).margin(1e-4));
	CHECK(historyPosition(f.app) == f.position + 1);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return valueOf(f.app, f.window, pan) == 0.0; }));
	CHECK(f.channel().at("pan") == 0.0);
}

TEST_CASE("wheel turns on a panner follow the mouse without reading the project, in one undo step", "[ui]")
{
	// The ticket's other gestures, wheel turns and held arrow keys, send their steps as a drag does (sendStep).
	DragFixture f;
	const std::string pan = strip(f.guitar.channel) + " [param=pan]";
	const Drag turned = drag(f.app, f.window, pan, 20, Gesture::Wheel);
	CHECK(turned.reads <= 1);
	CHECK(turned.queries <= 2);
	CHECK(turned.value < 0.0);
	CHECK(f.channel().at("pan") == Catch::Approx(turned.value).margin(1e-4));
	CHECK(historyPosition(f.app) == f.position + 1);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return valueOf(f.app, f.window, pan) == 0.0; }));
	CHECK(f.channel().at("pan") == 0.0);
}

TEST_CASE("a send level drag follows the mouse without reading the project, in one undo step", "[ui]")
{
	DragFixture f;
	showSection(f.app, f.window, f.guitar.channel, "sends");
	const std::string knob = strip(f.guitar.channel) + " [param=\"sends.1.level\"]";
	const double before = valueOf(f.app, f.window, knob);
	const Drag dragged = drag(f.app, f.window, knob, 20);
	CHECK(dragged.reads <= 1);
	CHECK(dragged.queries <= 2);
	CHECK(dragged.value < before);
	CHECK(f.channel().at("sends")[0].at("level") == Catch::Approx(dragged.value).margin(0.001));
	CHECK(historyPosition(f.app) == f.position + 1);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return valueOf(f.app, f.window, knob) == before; }));
	CHECK(f.channel().at("sends")[0].at("level") == before);
}

TEST_CASE("an editor opened after a channel last changed asks for no view when a fader moves it", "[ui]")
{
	// The editor follows only the channel changes that may change its view, which it tells by the channels as they
	// were (#1881). It has them from its project reads too: one opened after a channel's last channel.changed asked
	// for its view at a fader's first step (CI, Linux).
	test::UiApp app({1024, 600});
	ui::EventDisplay& display = app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added keys = addTrack(app, "midi", "Keys");
	const Json part = app.call("midiPart.add", {{"track", keys.track}, {"position", 0}, {"length", 1920}}).at("part");
	app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part.at("id")})}});
	REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil(
		[&binding] { return binding.waiting("project.get") == 0 && binding.waiting("editor.get") == 0; }));
	app.shell().step(std::chrono::milliseconds(0));

	size_t views = 0;
	const ui::Subscription counted = binding.onResult("editor.get", [&views](const engine::Result&) { ++views; });
	app.call("channel.set", {{"channel", guitar.channel}, {"volume", -6.0}});
	REQUIRE(app.waitUntil(
		[&]
		{
			for (const Json& channel : display.project().at("channels"))
				if (channel.at("id") == guitar.channel)
					return channel.at("volume") == -6.0;
			return false;
		}));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(binding.waiting("editor.get") == 0);
	CHECK(views == 0);
}

TEST_CASE("a fader drag in a project of 64 tracks reports its time per move", "[ui][slow][benchmark]")
{
#ifdef GNUBASE_SANITIZED
	// Under tsan it took 190-220 s of its 300 s and timed out on a slower runner; the drag tests above check the reads.
	SKIP("sanitizer builds are too slow to measure this");
#endif
	// A benchmark: the time from a move of the mouse to the UI having drawn the engine's answer, so that a regression
	// shows in the test output (#1881). The engine answers each move before the next.
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	app.appUi().docking().open("inspector");
	const Added guitar = addTracks(app, 64);
	app.appUi().trackList()->select({guitar.track});
	const Window window = openMixer(app, 1);
	const std::string fader = strip(guitar.channel) + " fader";
	REQUIRE(app.waitUntil([&] { return elements(app, window, fader).size() == 1; }, std::chrono::seconds(60)));
	Drag dragged = drag(app, window, fader, 100);
	CHECK(dragged.reads <= 1);
	std::vector<double>& times = dragged.milliseconds;
	std::sort(times.begin(), times.end());
	double sum = 0.0;
	for (const double time : times)
		sum += time;
	WARN("A fader drag in a project of 64 tracks, mixer and project window open: "
		<< sum / static_cast<double>(times.size()) << " ms per move on average, " << times[times.size() / 2]
		<< " ms median, " << times[(times.size() * 9) / 10] << " ms at the 90th percentile; " << dragged.reads
		<< " project reads");
}

TEST_CASE("the views share one project read after a track list switch", "[ui]")
{
	// #1880: each view that shows something of the project's tracks read the whole project for itself after a switch
	// that changes its track, about nine reads. The project window, the inspector, the mixer, the tempo track editor
	// and the floating transport panel are open.
	DragFixture f;
	REQUIRE(f.app.appUi().toggleTempoEditor() != nullptr);
	f.app.keys().run("window.transportPanel", Json::object(), f.app.main(), nullptr);
	CHECK(switchTrack(f.app, f.guitar.track, "write").reads == 1);
	// The channel's switches change only channels, which the views take without a read (#1881).
	CHECK(switchTrack(f.app, f.guitar.track, "mute").reads == 0);
}

TEST_CASE("a track list switch in a project of 64 tracks reports its time", "[ui][slow][benchmark]")
{
#ifdef GNUBASE_SANITIZED
	SKIP("sanitizer builds are too slow to measure this");
#endif
	// A benchmark: from the click to every view showing the engine's answer, and the longest step of the UI's loop
	// meanwhile, which is how long the UI doesn't react (#1880).
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	app.appUi().docking().open("inspector");
	const Added guitar = addTracks(app, 64);
	app.appUi().trackList()->select({guitar.track});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, strip(guitar.channel) + " fader").size() == 1; }, std::chrono::seconds(60)));
	for (const char* control : {"write", "mute"})
	{
		std::vector<double> times;
		std::vector<double> steps;
		size_t reads = 0;
		for (int click = 0; click < 20; ++click)
		{
			const Switched switched = switchTrack(app, guitar.track, control);
			times.push_back(switched.milliseconds);
			steps.push_back(switched.longestStep);
			reads += switched.reads;
		}
		std::sort(times.begin(), times.end());
		std::sort(steps.begin(), steps.end());
		WARN("The track list's " << control << " in a project of 64 tracks, mixer and project window open: "
								 << times[times.size() / 2] << " ms median until every view shows it, longest step "
								 << steps[steps.size() / 2] << " ms median; " << reads << " project reads for "
								 << times.size() << " clicks");
	}
}

TEST_CASE("a drag counts only the queries sent during it, not those that the setup left out", "[ui]")
{
	// drag() waited only for the setup's reads, so the answers to queries that the setup's views sent counted as the
	// drag's when they came after its start: 4 where the drags above allow 2, on a slow runner. A rename right before
	// the drag has the inspector and the track list ask whether in-place editors are open, as soon as the UI hands on
	// its history.changed.
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	app.appUi().docking().open("inspector");
	const Added guitar = addTrack(app, "audio", "Guitar");
	app.appUi().trackList()->select({guitar.track});
	const Window window = openMixer(app, 1);
	const std::string fader = strip(guitar.channel) + " fader";
	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil([&] { return elements(app, window, fader).size() == 1 && binding.waiting() == 0; }));
	app.call("track.set", {{"track", guitar.track}, {"name", "Lead"}});
	CHECK(drag(app, window, fader, 4).queries == 0);
}

TEST_CASE("the mixer's Channel Latency section and overview show a channel's latency (#119)", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));

	// The section is hidden by default; the setup pane's Channel Latency shows it (reference manual p. 498).
	CHECK(has(element(app, window, strip(guitar.channel) + " .mixer-latency"), "hidden"));
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=latency]");
	REQUIRE(
		app.waitUntil([&] { return !has(element(app, window, strip(guitar.channel) + " .mixer-latency"), "hidden"); }));
	// No latency yet: the readout shows none and the overview button is disabled.
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, strip(guitar.channel) + " .mixer-latency-value").at("text") == "0.00 ms"; }));
	CHECK(
		element(app, window, strip(guitar.channel) + " .mixer-latency-overview").at("attributes").contains("disabled"));

	// A limiter in a slot reports its 1 ms of look-ahead: the readout shows it, and the overview opens.
	const Json slot =
		app.call("plugin.insert", {{"channel", guitar.channel}, {"plugin", "builtin:limiter"}}).at("slot");
	REQUIRE(app.waitUntil(
		[&] { return app.call("plugin.get", {{"slot", slot.at("id")}}).at("slot").at("status") == "active"; }));
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, strip(guitar.channel) + " .mixer-latency-value").at("text") == "1.00 ms"; }));
	CHECK(!element(app, window, strip(guitar.channel) + " .mixer-latency-overview")
			.at("attributes")
			.contains("disabled"));

	// The overview (reference manual p. 499): the insert and the panner, then the total in the foot, in ms and
	// samples. The limiter builtin has no low-latency mode, so its latency is marked (**).
	click(app, window, strip(guitar.channel) + " .mixer-latency-overview");
	CHECK(element(app, window, "#channel-latency-dialog .dialog-titlebar").at("text") ==
		"Channel Latency Overview - Guitar");
	REQUIRE(
		app.waitUntil([&] { return elements(app, window, "#channel-latency-dialog .latency-rows tr").size() == 2; }));
	const Json rows = elements(app, window, "#channel-latency-dialog .latency-rows tr");
	CHECK(rows.at(0).at("text").get<std::string>().find("Limiter") == 0);
	CHECK(rows.at(0).at("text").get<std::string>().find("Insert effect") != std::string::npos);
	CHECK(rows.at(0).at("text").get<std::string>().find("1.00 (**)") != std::string::npos);
	CHECK(rows.at(0).at("text").get<std::string>().find("48") != std::string::npos);
	CHECK(rows.at(1).at("text").get<std::string>().find("Panner") != std::string::npos);
	const Json total = elements(app, window, "#channel-latency-dialog .latency-total tr");
	REQUIRE(total.size() == 1);
	CHECK(total.at(0).at("text").get<std::string>().find("Total Channel Latency") == 0);
	CHECK(total.at(0).at("text").get<std::string>().find("1.00") != std::string::npos);
	click(app, window, "#channel-latency-dialog .buttons button");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#channel-latency-dialog").empty(); }));

	// The strip's limiter on adds its look-ahead to the readout too.
	app.call("channel.set", {{"channel", guitar.channel}, {"strip", {{"limiter", {{"on", true}}}}}});
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, strip(guitar.channel) + " .mixer-latency-value").at("text") == "2.00 ms"; }));
}

TEST_CASE("the mixer shows a bus's latency and the effect latency constraining has on the main mix", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	addTrack(app, "audio", "Guitar");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));

	// An output bus has the Channel Latency section too, hidden until it is shown, and no latency yet.
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=latency]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, strip(output) + " .mixer-latency"), "hidden"); }));
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, strip(output) + " .mixer-latency-value").at("text") == "0.00 ms"; }));
	CHECK(element(app, window, strip(output) + " .mixer-latency-overview").at("attributes").contains("disabled"));

	// A limiter on the main mix shows its look-ahead in the strip and in the overview.
	const Json slot = app.call("plugin.insert", {{"channel", output}, {"plugin", "builtin:limiter"}}).at("slot");
	REQUIRE(app.waitUntil(
		[&] { return app.call("plugin.get", {{"slot", slot.at("id")}}).at("slot").at("status") == "active"; }));
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, strip(output) + " .mixer-latency-value").at("text") == "1.00 ms"; }));
	CHECK(!element(app, window, strip(output) + " .mixer-latency-overview").at("attributes").contains("disabled"));
	click(app, window, strip(output) + " .mixer-latency-overview");
	REQUIRE(
		app.waitUntil([&] { return elements(app, window, "#channel-latency-dialog .latency-rows tr").size() == 2; }));
	const Json rows = elements(app, window, "#channel-latency-dialog .latency-rows tr");
	CHECK(rows.at(0).at("text").get<std::string>().find("Limiter") == 0);
	CHECK(rows.at(0).at("text").get<std::string>().find("Insert effect") != std::string::npos);
	CHECK(rows.at(0).at("text").get<std::string>().find("48") != std::string::npos);
	click(app, window, "#channel-latency-dialog .buttons button");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#channel-latency-dialog").empty(); }));

	// Constraining latency turns the main mix's insert off, which the strip shows as no latency.
	app.call("settings.set", {{"key", "audio.constrainLatency"}, {"value", true}});
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, strip(output) + " .mixer-latency-value").at("text") == "0.00 ms"; }));
	app.call("settings.set", {{"key", "audio.constrainLatency"}, {"value", false}});
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, strip(output) + " .mixer-latency-value").at("text") == "1.00 ms"; }));
}

TEST_CASE("the mixer selects channels, and the agents and Move Selected Channels work on the selection", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added c = addTrack(app, "audio", "C");
	const Added d = addTrack(app, "audio", "D");
	const uint64_t input = bus(app, "input");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));

	const auto selected = [&]
	{
		std::vector<uint64_t> ids;
		for (const Json& strip : elements(app, window, ".mixer-channel.selected"))
			ids.push_back(std::stoull(strip.at("attributes").at("channel").get<std::string>()));
		return ids;
	};
	const auto trackOrder = [&]
	{
		const Json project = app.call("project.get");
		std::vector<uint64_t> ids;
		for (const Json& track : project.at("tracks"))
			ids.push_back(track.at("id").get<uint64_t>());
		return ids;
	};
	const auto name = [](const Added& track) { return strip(track.channel) + " .mixer-channel-name"; };
	// Opens the strip context menu's Move Selected Channels submenu.
	const auto openMoveMenu = [&]
	{
		REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-channel-menu"), "open"); }));
		app.ui().move(window, {"#mixer-channel-menu > menuitem", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
	};

	// A click selects the channel, and one in the fader section outside the strips clears the selection.
	click(app, window, name(a));
	CHECK(selected() == std::vector<uint64_t>{a.channel});
	click(app, window, name(b));
	CHECK(selected() == std::vector<uint64_t>{b.channel});
	app.ui().click(window, {".mixer-channels", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(selected().empty());

	// Ctrl-click adds a channel to the selection, Shift-click selects the range from the anchor.
	click(app, window, name(a));
	app.ui().click(window, {name(c), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(selected() == std::vector<uint64_t>{a.channel, c.channel});
	app.ui().click(window, {name(d), 0, std::nullopt}, ui::MouseButton::Left, 1, {"shift"});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(selected() == std::vector<uint64_t>{c.channel, d.channel});
	app.ui().click(window, {name(a), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(selected() == std::vector<uint64_t>{a.channel, c.channel, d.channel});

	// The agents that use the selection (reference manual p. 456) are disabled while nothing is selected.
	app.ui().click(window, {".mixer-channels", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, "#mixer-agents");
	CHECK(
		element(app, window, "#mixer-agents-menu menuitem[agent=showSelected]").at("attributes").contains("disabled"));
	CHECK(
		element(app, window, "#mixer-agents-menu menuitem[agent=hideSelected]").at("attributes").contains("disabled"));
	app.ui().key(window, "Escape");

	// Show Only Selected Channels shows the selected ones alone, Hide Selected hides them.
	click(app, window, name(a));
	app.ui().click(window, {name(c), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, "#mixer-agents");
	click(app, window, "#mixer-agents-menu menuitem[agent=showSelected]");
	REQUIRE(app.waitUntil([&] { return strips(app, window) == std::vector<uint64_t>{a.channel, c.channel}; }));
	const Json hidden = app.call("mixer.get", {{"mixer", "window1"}}).at("hidden");
	CHECK(std::set<uint64_t>(hidden.begin(), hidden.end()) == std::set<uint64_t>{input, b.channel, d.channel, output});
	click(app, window, "#mixer-agents");
	click(app, window, "#mixer-agents-menu menuitem[agent=showAll]");
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	click(app, window, "#mixer-agents");
	click(app, window, "#mixer-agents-menu menuitem[agent=hideSelected]");
	REQUIRE(app.waitUntil(
		[&] { return strips(app, window) == std::vector<uint64_t>{input, b.channel, d.channel, output}; }));
	click(app, window, "#mixer-agents");
	click(app, window, "#mixer-agents-menu menuitem[agent=showAll]");
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));

	// A right click on a channel that isn't selected selects it alone, for the strip's context menu.
	app.ui().click(window, {name(b), 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(selected() == std::vector<uint64_t>{b.channel});
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-channel-menu"), "open"); }));

	// Move Selected Channels (reference manual p. 496): the selected channels move as one block.
	click(app, window, name(a));
	app.ui().click(window, {name(b), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(selected() == std::vector<uint64_t>({a.channel, b.channel}));
	app.ui().click(window, {name(b), 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	openMoveMenu();
	click(app, window, "#mixer-channel-menu menuitem[move-selected=next]");
	REQUIRE(app.waitUntil([&] { return trackOrder() == std::vector<uint64_t>{c.track, a.track, b.track, d.track}; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return strips(app, window) ==
				std::vector<uint64_t>{input, c.channel, a.channel, b.channel, d.channel, output};
		}));
	app.ui().click(window, {name(a), 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	openMoveMenu();
	click(app, window, "#mixer-channel-menu menuitem[move-selected=first]");
	REQUIRE(app.waitUntil([&] { return trackOrder() == std::vector<uint64_t>{a.track, b.track, c.track, d.track}; }));
	app.ui().click(window, {name(b), 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	openMoveMenu();
	click(app, window, "#mixer-channel-menu menuitem[move-selected=last]");
	REQUIRE(app.waitUntil([&] { return trackOrder() == std::vector<uint64_t>{c.track, d.track, a.track, b.track}; }));

	// Dragging several selected channels at once (pp. 496-497) shows the drop line where they go, and moves them all
	// there: A and B are selected and dragged onto C, which they came from behind, so they go before it.
	click(app, window, name(a));
	app.ui().click(window, {name(b), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(selected() == std::vector<uint64_t>({a.channel, b.channel}));
	app.ui().press(window, {name(a), 0, std::nullopt}, ui::MouseButton::Left, {});
	app.ui().move(window, {name(c), 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(has(element(app, window, ".mixer-drop-line"), "shown"));
	app.ui().release(window, {name(c), 0, std::nullopt}, ui::MouseButton::Left, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!has(element(app, window, ".mixer-drop-line"), "shown"));
	REQUIRE(app.waitUntil([&] { return trackOrder() == std::vector<uint64_t>{a.track, b.track, c.track, d.track}; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return strips(app, window) ==
				std::vector<uint64_t>{input, a.channel, b.channel, c.channel, d.channel, output};
		}));

	// To New Folder moves the selected tracks into a new folder.
	app.ui().click(window, {name(a), 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	openMoveMenu();
	click(app, window, "#mixer-channel-menu menuitem[move-selected=newFolder]");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json project = app.call("project.get");
			uint64_t parent = 0;
			for (const Json& track : project.at("tracks"))
				if (track.at("id") == a.track)
					parent = track.at("parent").get<uint64_t>();
			REQUIRE(parent != 0);
			for (const Json& track : project.at("tracks"))
				if (track.at("id") == b.track)
					CHECK(track.at("parent") == parent);
			return true;
		}));
}

// #542: the agents that show channels by their tracks' data or their connections (reference manual p. 456).
TEST_CASE("the agents show the channels of tracks with data and those connected to the first selected one", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added a = addTrack(app, "midi", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added c = addTrack(app, "audio", "C");
	const uint64_t output = bus(app, "output");
	app.call("midiPart.add", {{"track", a.track}, {"position", 0}, {"length", 4 * int64_t{1720320}}});
	app.call("channel.set", {{"channel", b.channel}, {"input", 0}, {"output", output}});
	app.call("channel.set", {{"channel", c.channel}, {"input", 0}, {"output", 0}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	const auto agent = [&](const std::string& name)
	{
		click(app, window, "#mixer-agents");
		click(app, window, "#mixer-agents-menu menuitem[agent=" + name + "]");
	};

	// Data anywhere, at the cursor and between the locators: the MIDI track's part, at the project's start.
	app.call("transport.locate", {{"position", 0}});
	app.call("transport.set", {{"left", 0}, {"right", 1000}});
	for (const char* name : {"data-all", "data-cursor", "data-locators"})
	{
		agent(name);
		REQUIRE(app.waitUntil([&] { return strips(app, window) == std::vector<uint64_t>{a.channel}; }));
		agent("showAll");
		REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	}

	// Connected to the first selected channel: disabled while nothing is selected, then the leftmost selected one, b
	// though c is clicked first, and its output bus.
	click(app, window, "#mixer-agents");
	CHECK(element(app, window, "#mixer-agents-menu menuitem[agent=connected]").at("attributes").contains("disabled"));
	app.ui().key(window, "Escape");
	click(app, window, strip(c.channel) + " .mixer-channel-name");
	app.ui().click(
		window, {strip(b.channel) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	agent("connected");
	REQUIRE(app.waitUntil([&] { return strips(app, window) == std::vector<uint64_t>{b.channel, output}; }));
}

TEST_CASE("Find Track/Channel selects the channel it finds, and a bus's strip has a fader that sends bus.set", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	addTrack(app, "audio", "Alpha");
	const Added b = addTrack(app, "audio", "Beta");
	const uint64_t input = bus(app, "input");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));

	const auto selected = [&]
	{
		std::vector<uint64_t> ids;
		for (const Json& strip : elements(app, window, ".mixer-channel.selected"))
			ids.push_back(std::stoull(strip.at("attributes").at("channel").get<std::string>()));
		return ids;
	};

	// The channel Find Track/Channel picks is selected (reference manual pp. 449-450).
	click(app, window, "#mixer-find");
	REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-find-menu"), "open"); }));
	click(app, window, "#mixer-find-menu menuitem[find=" + std::to_string(b.channel) + "]");
	CHECK(selected() == std::vector<uint64_t>{b.channel});

	// An input or output bus's strip has a fader and its dB text (reference manual p. 440), which sends bus.set as one
	// undo step, and the engine's answer shows.
	CHECK(elements(app, window, strip(input) + " fader").size() == 1);
	CHECK(elements(app, window, strip(output) + " fader").size() == 1);
	CHECK(element(app, window, strip(output) + " .mixer-volume").at("text") == "0.0");
	const std::string fader = strip(output) + " fader";
	const int64_t position = historyPosition(app);
	const Drag dragged = drag(app, window, fader, 20);
	// Each step of the drag is a bus.volume.changed, which the views that show no bus name or ports take without a
	// project read, as a channel's levels (#1881).
	CHECK(dragged.reads <= 1);
	CHECK(dragged.value < 0.0);
	const auto busVolume = [&]
	{
		const Json project = app.call("project.get");
		for (const Json& entry : project.at("busses"))
			if (entry.at("id") == output)
				return entry.at("volume").get<double>();
		return 0.0;
	};
	CHECK(busVolume() == Catch::Approx(dragged.value).margin(0.001));
	CHECK(valueOf(app, window, fader) == Catch::Approx(dragged.value).margin(0.001));
	CHECK(std::stod(element(app, window, strip(output) + " .mixer-volume").at("text").get<std::string>()) ==
		Catch::Approx(dragged.value).margin(0.051));
	CHECK(historyPosition(app) == position + 1);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return busVolume() == 0.0 && valueOf(app, window, fader) == 0.0; }));
	CHECK(element(app, window, strip(output) + " .mixer-volume").at("text") == "0.0");

	// The input bus's fader works the same, and a MIDI channel's strip still has none.
	const Added midi = addTrack(app, "midi", "Keys");
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	CHECK(elements(app, window, strip(midi.channel) + " fader").empty());
	const std::string inFader = strip(input) + " fader";
	const Drag inDragged = drag(app, window, inFader, 20);
	CHECK(inDragged.reads <= 1);
	CHECK(inDragged.value < 0.0);
	const Json project = app.call("project.get");
	for (const Json& entry : project.at("busses"))
		if (entry.at("id") == input)
			CHECK(entry.at("volume") == Catch::Approx(inDragged.value).margin(0.001));
}

TEST_CASE("bus section steps update the mixer without full project reads", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	addTrack(app, "audio", "Audio");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));
	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil([&] { return binding.waiting("project.get") == 0; }));
	size_t reads = 0;
	const ui::Subscription subscription = binding.onResult("project.get", [&](const engine::Result&) { ++reads; });
	for (int step = 1; step <= 3; ++step)
	{
		app.call("bus.set", {{"bus", output}, {"volume", -step}, {"pre", {{"gain", step}}}});
		REQUIRE(app.waitUntil([&] { return valueOf(app, window, strip(output) + " fader") == -step; }));
	}
	CHECK(reads == 0);
}

TEST_CASE("a channel strip's Freeze Channel button freezes and unfreezes its track, lit while frozen", "[ui]")
{
	// Reference manual pp. 220, 991-993: Freeze Channel on the strip opens the Freeze Channel Options dialog, in the
	// mixer's own window, and on a frozen track the Unfreeze Channel Options dialog; the button lights up while the
	// track is frozen.
	test::UiApp app({1200, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json synthAdded =
		app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}, {"name", "Synth"}});
	const Added synth{
		synthAdded.at("track").at("id").get<uint64_t>(), synthAdded.at("channel").at("id").get<uint64_t>()};
	const Json part = app.call("midiPart.add", {{"track", synth.track}, {"position", 0}, {"length", 4800}});
	app.call("note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 0}, {"length", 100000}, {"pitch", 60}, {"velocity", 0.8}}}}});
	const Added keys = addTrack(app, "midi", "Keys");
	// The track list reads the display's project before it can freeze a track.
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 2; }));
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil(
		[&] { return strips(app, window).size() == 4; }, std::chrono::seconds(30))); // input, synth, keys, output

	// Only audio and instrument tracks' strips have the button.
	const std::string freeze = strip(synth.channel) + " button[control=freeze]";
	CHECK(elements(app, window, freeze).size() == 1);
	CHECK(elements(app, window, strip(keys.channel) + " button[control=freeze]").empty());
	CHECK(!has(element(app, window, freeze), "checked"));

	const auto frozen = [&app, track = synth.track]
	{
		const Json project = app.call("project.get");
		for (const Json& each : project.at("tracks"))
			if (each.at("id") == track)
				return !each.at("frozen").is_null();
		return false;
	};
	// The dialogs open in the mixer's own window, not the project window's.
	const auto dialog = [&app, window](const char* id)
	{
		return app.waitUntil(
			[&] { return elements(app, window, id).size() == 1 && elements(app, std::nullopt, id).empty(); });
	};
	const std::chrono::seconds rendering(60);

	// Click Freeze Channel: the Freeze Channel Options dialog opens in the mixer window; OK freezes the track, and
	// the strip's button lights up.
	click(app, window, freeze);
	REQUIRE(dialog("#freeze-options-dialog"));
	click(app, window, "#freeze-options-ok");
	REQUIRE(app.waitUntil([&] { return frozen(); }, rendering));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, freeze), "checked"); }));

	// On the frozen track, the Unfreeze Channel Options dialog opens in the mixer window too; OK unfreezes it, and
	// the button goes dark.
	click(app, window, freeze);
	REQUIRE(dialog("#unfreeze-options-dialog"));
	click(app, window, "#unfreeze-options-ok");
	REQUIRE(app.waitUntil([&] { return !frozen(); }, rendering));
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, freeze), "checked"); }));
}

TEST_CASE("a strip's Freeze Channel while a render dialog is open leaves nothing behind for the next dialog", "[ui]")
{
	// A strip's Freeze Channel clicked while a render or freeze dialog is already open does nothing then, and must
	// not leave its element behind: the next Render Settings dialog from the project window's menu (reference manual
	// pp. 1471-1477) opens in the project window again, not in the mixer's.
	test::UiApp app({1200, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json synthAdded =
		app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}, {"name", "Synth"}});
	const Added synth{
		synthAdded.at("track").at("id").get<uint64_t>(), synthAdded.at("channel").at("id").get<uint64_t>()};
	const Json part = app.call("midiPart.add", {{"track", synth.track}, {"position", 0}, {"length", 4800}});
	app.call("note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 0}, {"length", 100000}, {"pitch", 60}, {"velocity", 0.8}}}}});
	// The track list reads the display's project before it can render or freeze a track.
	REQUIRE(app.waitUntil([&] { return display.project().at("tracks").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#track-list listitem").size() == 1; }));
	// Render Settings renders the selected tracks (reference manual pp. 1474-1477).
	REQUIRE(app.waitUntil(
		[&]
		{
			app.appUi().trackList()->select({synth.track});
			return app.appUi().trackList()->selection() == std::vector<uint64_t>{synth.track};
		}));
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil(
		[&] { return strips(app, window).size() == 3; }, std::chrono::seconds(30))); // input, synth, output
	const std::string freeze = strip(synth.channel) + " button[control=freeze]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, freeze).size() == 1; }));

	// Render Settings from the project window's menu opens its dialog in the project window, not the mixer's.
	const auto renderSettings = [&app] { app.keys().run("track.renderSettings", Json::object(), app.main(), nullptr); };
	const auto inProject = [&app, window](const char* id)
	{
		return app.waitUntil(
			[&] { return elements(app, std::nullopt, id).size() == 1 && elements(app, window, id).empty(); });
	};
	renderSettings();
	REQUIRE(inProject("#render-settings-dialog"));

	// The strip's Freeze Channel while that dialog is open: no second dialog opens anywhere, the render dialog stays.
	click(app, window, freeze);
	// Until the freeze path's settings reads have all been answered, so that its openRenderDialog ran and returned.
	REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, window, "#freeze-options-dialog").empty());
	CHECK(elements(app, std::nullopt, "#freeze-options-dialog").empty());
	CHECK(elements(app, std::nullopt, "#render-settings-dialog").size() == 1);

	// Cancel the render dialog, then Render Settings again: its dialog opens in the project window again.
	click(app, std::nullopt, "#render-settings-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#render-settings-dialog").empty(); }));
	renderSettings();
	REQUIRE(inProject("#render-settings-dialog"));
}

// #542: the zoom palette's Set Number of Channels (reference manual p. 448).
TEST_CASE("Set Number of Channels fits that many strips into the fader section", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	addTrack(app, "audio", "B");
	addTrack(app, "audio", "C");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	const std::string field = ".mixer-toolbar #mixer-channel-count";
	const auto width = [&](const std::string& selector)
	{ return element(app, window, selector).at("box").at("width").get<double>(); };
	const auto shown = [&] { return std::stoi(element(app, window, field).at("attributes").value("value", "0")); };
	const auto fits = [&](int count)
	{ return std::abs(width(strip(a.channel)) - (width(".mixer-channels") / count)) < 1.5; };
	const auto view = [&] { return app.call("mixer.get", {{"mixer", "window1"}}).at("channelCount").get<int>(); };

	// Without a number set, the field shows how many strips of the width's step fit.
	REQUIRE(app.waitUntil([&] { return shown() > 2; }));
	CHECK(std::abs(shown() - (width(".mixer-channels") / width(strip(a.channel)))) < 1.0);

	// A number typed into it shares the section's width out among that many strips.
	app.ui().click(window, {field, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	app.ui().key(window, "Mod+A");
	app.ui().text(window, "2");
	app.ui().key(window, "Enter");
	REQUIRE(app.waitUntil([&] { return view() == 2; }));
	REQUIRE(app.waitUntil([&] { return fits(2); }));
	CHECK(shown() == 2);

	// The engine's mixer.set shows at once; a width step takes its place again.
	app.call("mixer.set", {{"mixer", "window1"}, {"channelCount", 4}});
	REQUIRE(app.waitUntil([&] { return fits(4) && shown() == 4; }));
	// A new strip is fitted too.
	const Added d = addTrack(app, "audio", "D");
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	REQUIRE(app.waitUntil(
		[&] { return std::abs(width(strip(d.channel)) - (width(".mixer-channels") / 4)) < 1.5 && fits(4); }));
	click(app, window, ".mixer-toolbar button[zoom=width+]");
	REQUIRE(app.waitUntil([&] { return view() == 0; }));
	REQUIRE(app.waitUntil([&] { return !fits(4) && shown() != 4; }));
}

// #542: the Functions menu's Global Meter Settings (reference manual pp. 462, 467).
TEST_CASE("the Functions menu has the meters' Global Meter Settings, which follow the settings", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	addTrack(app, "audio", "A");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));
	const std::string items = "#mixer-functions-menu menuitem[submenu=meters] ";
	const auto checked = [&](const std::string& selector)
	{ return element(app, window, selector).at("attributes").contains("checked"); };
	const auto openMeterMenu = [&]
	{
		click(app, window, "#mixer-functions");
		REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-functions-menu"), "open"); }));
		app.ui().move(window, {"#mixer-functions-menu menuitem[submenu=meters]", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
	};
	openMeterMenu();
	click(app, window, items + "menuitem[meter=holdForever]");
	REQUIRE(
		app.waitUntil([&] { return app.call("settings.get", {{"key", "meter.holdForever"}}).at("value") == true; }));
	REQUIRE(app.waitUntil([&] { return checked(items + "menuitem[meter=holdForever]"); }));
	app.call("settings.set", {{"key", "meter.position"}, {"value", "input"}});
	REQUIRE(app.waitUntil([&] { return checked(items + "menuitem[meter-position=input]"); }));
	CHECK(!checked(items + "menuitem[meter-position=postPanner]"));
	app.call("settings.set", {{"key", "meter.holdForever"}, {"value", false}});
	app.call("settings.set", {{"key", "meter.position"}, {"value", "postPanner"}});
}

// #542: the zoom palette (reference manual p. 448) and the Functions menu (pp. 461-462) of the mixer windows.
TEST_CASE(
	"the zoom palette and the Functions menu zoom the strips and copy the first selected channel's settings", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added c = addTrack(app, "audio", "C");
	const Added keys = addTrack(app, "midi", "Keys");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	const auto size = [&](const std::string& selector, const char* side)
	{ return element(app, window, selector).at("box").at(side).get<double>(); };
	const auto view = [&](const char* key) { return app.call("mixer.get", {{"mixer", "window1"}}).at(key); };
	const auto disabled = [&](const std::string& selector)
	{ return element(app, window, selector).at("attributes").contains("disabled"); };
	const std::string toolbar = ".mixer-toolbar ";

	// Increase Channel Width widens the strips a step at a time, up to the widest, where it is disabled; Reduce Channel
	// Width narrows them down to the narrowest.
	const double width = size(strip(a.channel), "width");
	for (int step = 3; step <= 5; ++step)
	{
		click(app, window, toolbar + "button[zoom=width+]");
		REQUIRE(app.waitUntil([&] { return view("channelWidth") == step; }));
	}
	REQUIRE(app.waitUntil([&] { return size(strip(a.channel), "width") > width; }));
	CHECK(disabled(toolbar + "button[zoom=width+]"));
	for (int step = 4; step >= 1; --step)
		click(app, window, toolbar + "button[zoom=width-]");
	REQUIRE(app.waitUntil([&] { return view("channelWidth") == 1; }));
	REQUIRE(app.waitUntil([&] { return size(strip(a.channel), "width") < width; }));
	CHECK(disabled(toolbar + "button[zoom=width-]"));
	CHECK(!disabled(toolbar + "button[zoom=width+]"));

	// The section height makes the notepad taller; the engine's mixer.set shows at once.
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=notes]");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, strip(a.channel) + " .mixer-notes"), "hidden"); }));
	app.ui().key(window, "Escape");
	const std::string notes = strip(a.channel) + " .mixer-notes-field";
	REQUIRE(app.waitUntil([&] { return size(notes, "height") > 0; }));
	const double height = size(notes, "height");
	click(app, window, toolbar + "button[zoom=height+]");
	REQUIRE(app.waitUntil([&] { return view("sectionHeight") == 3; }));
	REQUIRE(app.waitUntil([&] { return size(notes, "height") > height; }));
	app.call("mixer.set", {{"mixer", "window1"}, {"sectionHeight", 1}, {"channelWidth", 5}});
	REQUIRE(app.waitUntil([&] { return size(notes, "height") < height; }));
	REQUIRE(app.waitUntil([&] { return size(strip(a.channel), "width") > width; }));
	CHECK(disabled(toolbar + "button[zoom=height-]"));

	// The Functions menu's Zoom submenu does the same.
	const auto openZoomMenu = [&]
	{
		click(app, window, "#mixer-functions");
		REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-functions-menu"), "open"); }));
		app.ui().move(window, {"#mixer-functions-menu menuitem[submenu=zoom]", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
	};
	openZoomMenu();
	CHECK(disabled("#mixer-functions-menu menuitem[zoom=width+]"));
	click(app, window, "#mixer-functions-menu menuitem[zoom=width-]");
	REQUIRE(app.waitUntil([&] { return view("channelWidth") == 4; }));
	openZoomMenu();
	click(app, window, "#mixer-functions-menu menuitem[zoom=height+]");
	REQUIRE(app.waitUntil([&] { return view("sectionHeight") == 2; }));

	// Copy First Selected Channel's Settings and Paste Settings to Selected Channels, disabled without a selected
	// channel that has them; the MIDI channel selected with them is left out.
	app.call("channel.set", {{"channel", a.channel}, {"pre", {{"gain", 6.0}}}});
	click(app, window, "#mixer-functions");
	CHECK(disabled("#mixer-functions-menu menuitem[function=copy]"));
	CHECK(disabled("#mixer-functions-menu menuitem[function=paste]"));
	app.ui().key(window, "Escape");
	click(app, window, strip(a.channel) + " .mixer-channel-name");
	app.ui().click(
		window, {strip(b.channel) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, "#mixer-functions");
	CHECK(!disabled("#mixer-functions-menu menuitem[function=copy]"));
	click(app, window, "#mixer-functions-menu menuitem[function=copy]"); // A's, the first selected
	click(app, window, strip(c.channel) + " .mixer-channel-name");
	app.ui().click(
		window, {strip(keys.channel) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, "#mixer-functions");
	click(app, window, "#mixer-functions-menu menuitem[function=paste]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, c.channel).at("pre").at("gain") == 6.0; }));
	CHECK(channelJson(app, b.channel).at("pre").at("gain") == 0.0);

	// Constrain Delay Compensation is the user setting, checked as it says.
	click(app, window, "#mixer-functions");
	click(app, window, "#mixer-functions-menu menuitem[function=constrain]");
	REQUIRE(app.waitUntil(
		[&] { return app.call("settings.get", {{"key", "audio.constrainLatency"}}).at("value") == true; }));
	app.call("settings.set", {{"key", "audio.constrainLatency"}, {"value", false}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return !element(app, window, "#mixer-functions-menu menuitem[function=constrain]")
						.at("attributes")
						.contains("checked");
		}));

	// Open Audio Connections opens them in the settings window.
	click(app, window, "#mixer-functions");
	click(app, window, "#mixer-functions-menu menuitem[function=audioConnections]");
	REQUIRE(app.waitUntil(
		[&]
		{
			const ui::WindowId settings = app.appUi().settingsWindow();
			return app.shell().find(settings) != nullptr &&
				app.ui().dom(settings, "#audio-connections", 0).at("elements").size() == 1;
		}));
}

TEST_CASE("bus strip sections send bus.set and follow engine values", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added audio = addTrack(app, "audio", "Audio");
	const Added midi = addTrack(app, "midi", "MIDI");
	const Added vca = addTrack(app, "vca", "VCA");
	const Json unchanged = channelJson(app, audio.channel);
	const uint64_t input = bus(app, "input");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 5; }));
	click(app, window, "#mixer-layout");
	// Leave room for all three processing sections in the small mixer window.
	click(app, window, "#mixer-layout-pane [setup-section=fader]");
	for (const char* section : {"pre", "eq", "strip"})
	{
		CHECK(has(element(app, window, strip(input) + " [section=" + section + "]"), "hidden"));
		click(app, window, "#mixer-layout-pane [setup-section=" + std::string(section) + "]");
		REQUIRE(app.waitUntil(
			[&] { return !has(element(app, window, strip(input) + " [section=" + section + "]"), "hidden"); }));
		for (const uint64_t id : {midi.channel, vca.channel})
			CHECK(elements(app, window, strip(id) + " [section=" + section + "] [param]").empty());
	}
	app.ui().key(window, "Escape");
	const auto toggleEq = [&]
	{
		click(app, window, "#mixer-layout");
		click(app, window, "#mixer-layout-pane [setup-section=eq]");
		app.ui().key(window, "Escape");
	};
	for (const uint64_t id : {input, output})
	{
		const auto control = [&](const std::string& param) { return strip(id) + " [param=\"" + param + "\"]"; };
		for (const char* param : {"pre.gain", "pre.phase", "pre.lowCut.frequency", "pre.lowCut.slope",
				 "pre.highCut.frequency", "eq.bands.1.type", "eq.bands.4.type", "eq.bands.3.gain",
				 "strip.gate.threshold", "strip.compressor.ratio", "strip.limiter.threshold"})
			REQUIRE(elements(app, window, control(param)).size() == 1);
		CHECK(elements(app, window, strip(id) + " .mixer-sends [param]").empty());
		CHECK(elements(app, window, strip(id) + " .mixer-panner").empty());
		for (const char* param : {"pre.phase", "pre.lowCut.on", "pre.highCut.on", "eq.bands.3.on", "eq.bypass"})
			click(app, window, control(param));
		// Hide EQ while using the dynamics, so the limiter fits without clipping.
		toggleEq();
		for (const char* param : {"strip.gate.on", "strip.compressor.on", "strip.limiter.on"})
			click(app, window, control(param));
		REQUIRE(app.waitUntil([&] { return busJson(app, id).at("strip").at("limiter").at("on") == true; }));
		const Json toggled = busJson(app, id);
		CHECK(toggled.at("pre").at("phase") == true);
		CHECK(toggled.at("pre").at("lowCut").at("on") == true);
		CHECK(toggled.at("pre").at("highCut").at("on") == true);
		CHECK(toggled.at("eq").at("bands")[2].at("on") == true);
		CHECK(toggled.at("eq").at("bypass") == true);
		CHECK(toggled.at("strip").at("gate").at("on") == true);
		CHECK(toggled.at("strip").at("compressor").at("on") == true);
		toggleEq();
		for (const char* param : {"pre.lowCut.slope", "pre.highCut.slope", "eq.bands.1.type", "eq.bands.4.type"})
		{
			click(app, window, control(param));
			app.ui().key(window, "Down");
			click(app, window, control(param));
		}
		REQUIRE(app.waitUntil([&] { return busJson(app, id).at("eq").at("bands")[3].at("type") == "highCut"; }));
		const Json picked = busJson(app, id);
		CHECK(picked.at("pre").at("lowCut").at("slope") == 24);
		CHECK(picked.at("pre").at("highCut").at("slope") == 24);
		CHECK(picked.at("eq").at("bands")[0].at("type") == "lowCut");
		app.ui().wheel(window, {control("pre.lowCut.frequency"), 0, std::nullopt}, 0.0F, -5.0F);
		REQUIRE(app.waitUntil([&] { return busJson(app, id).at("pre").at("lowCut").at("frequency") > 20.0; }));
		app.call("bus.set",
			{{"bus", id}, {"pre", {{"gain", 6.5}, {"phase", false}}},
				{"eq", {{"bands", {{{"band", 1}, {"type", "bell"}, {"frequency", 250.0}}}}}}});
		REQUIRE(app.waitUntil(
			[&] { return element(app, window, control("pre.gain")).at("attributes").value("value", "") == "6.5"; }));
		CHECK(!has(element(app, window, control("pre.phase")), "checked"));
		CHECK(element(app, window, control("eq.bands.1.type")).at("attributes").at("value") == "bell");
		CHECK(element(app, window, control("eq.bands.1.frequency")).at("attributes").at("value") == "250");
		app.call("history.undo");
		REQUIRE(app.waitUntil([&] { return has(element(app, window, control("pre.phase")), "checked"); }));
	}
	CHECK(channelJson(app, audio.channel) == unchanged);
}

TEST_CASE("the Side-Chain Routing panel sets up a bus's strip", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added source = addTrack(app, "audio", "Kick");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=strip]");
	app.ui().key(window, "Escape");
	const std::string header = strip(output) + " .mixer-strip-header[strip-channel]";
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, header);
			return found.size() == 1 && found.at(0).value("visible", false);
		}));
	app.ui().click(window, {header, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	const std::string item = "#mixer-chain-menu.open .strip-sidechain-routing";
	REQUIRE(app.waitUntil([&] { return elements(app, window, item).size() == 1; }));
	click(app, window, item);

	const std::string dialog = "#sidechain-routing-dialog";
	const std::string input = dialog + " #sidechain-input";
	REQUIRE(app.waitUntil([&]
		{ return elements(app, window, input).size() == 1 && test::selectOptions(app, input, window).size() == 3; }));
	click(app, window, input);
	app.ui().key(window, "Down");
	click(app, window, input);
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, input).at("attributes").value("value", "") == "1"; })); // the compressor
	click(app, window, dialog + " #sidechain-enabled");
	const auto sideChain = [&](const char* module)
	{ return busJson(app, output).at("strip").at(module).at("sideChain").get<bool>(); };
	REQUIRE(app.waitUntil([&] { return sideChain("compressor"); }));
	CHECK(!sideChain("gate"));

	const std::string add = dialog + " #sidechain-add";
	click(app, window, add);
	app.ui().key(window, "Down");
	click(app, window, add);
	const auto sources = [&] { return busJson(app, output).value("stripSideChain", Json::array()); };
	REQUIRE(app.waitUntil([&] { return sources().size() == 1; }));
	CHECK(sources().at(0).at("input") == 1);
	CHECK(sources().at(0).at("channel") == source.channel);
}

TEST_CASE("bus strip section gestures keep one undo step without full project reads", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	addTrack(app, "audio", "Audio");
	const uint64_t input = bus(app, "input");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 3; }));
	click(app, window, "#mixer-layout");
	for (const char* section : {"pre", "eq", "strip"})
		click(app, window, "#mixer-layout-pane [setup-section=" + std::string(section) + "]");
	app.ui().key(window, "Escape");
	for (const uint64_t id : {input, output})
		for (const char* param : {"pre.gain", "eq.bands.3.gain", "strip.compressor.threshold"})
		{
			const std::string selector = strip(id) + " [param=\"" + param + "\"]";
			REQUIRE(elements(app, window, selector).size() == 1);
			const double before = valueOf(app, window, selector);
			const int64_t position = historyPosition(app);
			// The Equalizer section scrolls in this window: the mouse goes there, which brings the knob into view.
			app.ui().move(window, {selector, 0, std::nullopt});
			const Drag moved = drag(app, window, selector, 4);
			CHECK(moved.reads == 0);
			CHECK(moved.value != before);
			CHECK(historyPosition(app) == position + 1);
			app.call("history.undo");
			REQUIRE(app.waitUntil([&] { return valueOf(app, window, selector) == Catch::Approx(before); }));
			app.call("history.redo");
			REQUIRE(app.waitUntil([&] { return valueOf(app, window, selector) == Catch::Approx(moved.value); }));
		}
}

TEST_CASE("mixer sends choose group effect children and follow feedback through their parents", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added source = addTrack(app, "audio", "Source");
	const Added group = addTrack(app, "group", "Group");
	const Added effect = addTrack(app, "effect", "Effect");
	app.call("channel.set", {{"channel", group.channel}, {"format", "5.1"}});
	app.call("channel.set", {{"channel", effect.channel}, {"format", "5.1"}});
	const Json child = app.call("bus.add", {{"parent", group.channel}, {"name", "Rear"}}).at("bus").at("id");
	const Json other = app.call("bus.add", {{"parent", effect.channel}, {"name", "Front"}}).at("bus").at("id");
	const Window window = openMixer(app, 1);
	const auto select = [&](uint64_t channel)
	{
		return dynamic_cast<Rml::ElementFormControlSelect*>(
			findElement(app, window, strip(channel) + " [param=\"sends.1.destination\"]"));
	};
	showSection(app, window, source.channel, "sends");
	const auto contains = [&](uint64_t channel, const Json& id)
	{
		auto* control = select(channel);
		if (control == nullptr)
			return false;
		for (int i = 0; i < control->GetNumOptions(); ++i)
			if (control->GetOption(i)->GetAttribute<Rml::String>("value", "") == std::to_string(id.get<uint64_t>()))
				return true;
		return false;
	};
	REQUIRE(app.waitUntil([&] { return contains(source.channel, child) && contains(source.channel, other); }));
	CHECK(!contains(group.channel, child));
	select(source.channel)->SetValue(std::to_string(child.get<uint64_t>()));
	REQUIRE(app.waitUntil([&] { return channelJson(app, source.channel).at("sends")[0].at("destination") == child; }));
	app.call("channel.set", {{"channel", group.channel}, {"sends", {{{"send", 1}, {"destination", effect.channel}}}}});
	REQUIRE(app.waitUntil([&] { return !contains(effect.channel, child); }));
}

// Link Mixer Windows (reference manual p. 462): the linked windows continue one another, so that together they show
// all channels of the fader section; their scrollbars, visibility and filter are linked, the lower zone is not.
TEST_CASE("linked mixer windows continue one another and share what their fader sections show", "[ui]")
{
	test::UiApp app({1400, 800});
	app.appUi().showProject();
	for (int i = 1; i <= g_linkedMixerTracks; ++i)
		addTrack(app, "audio", "Track " + std::to_string(i));
	const Window first = openMixer(app, 1);
	const Window second = openMixer(app, 2);
#ifdef GNUBASE_SANITIZED
	for (const char* mixer : {"window1", "window2"})
		app.call("mixer.set", {{"mixer", mixer}, {"channelWidth", 5}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const auto widthOf = [&](Window window)
			{
				const Json found = elements(app, window, ".mixer-channels");
				return found.size() == 1 ? found.at(0).at("attributes").value("channel-width", "") : std::string();
			};
			return widthOf(first) == "5" && widthOf(second) == "5";
		}));
#endif
	constexpr size_t stripCount = static_cast<size_t>(g_linkedMixerTracks) + 2;
	REQUIRE(app.waitUntil(
		[&] { return strips(app, first).size() == stripCount && strips(app, second).size() == stripCount; }));
	const auto channels = [&](Window window) { return findElement(app, window, ".mixer-channels"); };
	REQUIRE(app.waitUntil([&] { return channels(first) != nullptr && channels(second) != nullptr; }));
	const float width = findElement(app, first, ".mixer-channel")->GetOffsetWidth();
	REQUIRE(width > 0.0F);
	const auto visible = [&](Window window) { return static_cast<int>(channels(window)->GetClientWidth() / width); };
	const auto at = [&](Window window)
	{ return static_cast<int>(std::lround(channels(window)->GetScrollLeft() / width)); };
	const auto near = [](int a, int b) { return std::abs(a - b) <= 1; };
	REQUIRE(visible(first) > 2);

	// Link both windows from the Functions menu.
	for (const Window& window : {first, second})
	{
		click(app, window, "#mixer-functions");
		REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-functions-menu"), "open"); }));
		click(app, window, "#mixer-functions-menu menuitem[function=linkMixers]");
	}
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.call("mixer.get", {{"mixer", "window1"}}).at("linked") == true &&
				app.call("mixer.get", {{"mixer", "window2"}}).at("linked") == true;
		}));
	CHECK(app.call("mixer.get", {{"mixer", "lower"}}).at("linked") == false);

	// The second window starts where the first one's visible channels end.
	REQUIRE(app.waitUntil([&] { return near(at(second), visible(first)); }));
	// Scrolling the first moves the second along by the same amount.
	channels(first)->SetScrollLeft(5.0F * width);
	REQUIRE(app.waitUntil([&] { return near(at(first), 5) && near(at(second), 5 + visible(first)); }));
	// And scrolling the second moves the first the same way.
	channels(second)->SetScrollLeft(static_cast<float>(visible(first) + 3) * width);
	REQUIRE(app.waitUntil([&] { return near(at(first), 3) && near(at(second), visible(first) + 3); }));

	// What one hides and its filter reach the other window.
	const Added hidden = addTrack(app, "audio", "Hidden");
	REQUIRE(app.waitUntil(
		[&] { return strips(app, first).size() == stripCount + 1 && strips(app, second).size() == stripCount + 1; }));
	app.call("mixer.set", {{"mixer", "window1"}, {"hidden", {hidden.channel}}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const std::vector<uint64_t> left = strips(app, first);
			return left == strips(app, second) && std::find(left.begin(), left.end(), hidden.channel) == left.end();
		}));
	const uint64_t input = bus(app, "input");
	app.call("mixer.set", {{"mixer", "window2"}, {"hiddenTypes", {"input"}}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const std::vector<uint64_t> left = strips(app, first);
			return left == strips(app, second) && !left.empty() && left.front() != input;
		}));
}

// Link Mixer Windows (reference manual p. 462): the chain counts the channels in one list, so a channel a window
// locks to a side of its fader section, out of its scrolling, doesn't shift where the next window starts.
TEST_CASE("a channel locked in one linked window doesn't shift the chain", "[ui]")
{
	test::UiApp app({1400, 800});
	app.appUi().showProject();
	for (int i = 1; i <= g_linkedMixerTracks; ++i)
		addTrack(app, "audio", "Track " + std::to_string(i));
	const Window first = openMixer(app, 1);
	const Window second = openMixer(app, 2);
#ifdef GNUBASE_SANITIZED
	for (const char* mixer : {"window1", "window2"})
		app.call("mixer.set", {{"mixer", mixer}, {"channelWidth", 5}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const auto widthOf = [&](Window window)
			{
				const Json found = elements(app, window, ".mixer-channels");
				return found.size() == 1 ? found.at(0).at("attributes").value("channel-width", "") : std::string();
			};
			return widthOf(first) == "5" && widthOf(second) == "5";
		}));
#endif
	constexpr size_t stripCount = static_cast<size_t>(g_linkedMixerTracks) + 2;
	REQUIRE(app.waitUntil(
		[&] { return strips(app, first).size() == stripCount && strips(app, second).size() == stripCount; }));
	const auto channels = [&](Window window) { return findElement(app, window, ".mixer-channels"); };
	REQUIRE(app.waitUntil([&] { return channels(first) != nullptr && channels(second) != nullptr; }));
	const auto stripWidth = [&](Window window)
	{
		Rml::Element* strip = findElement(app, window, ".mixer-channels .mixer-channel");
		return strip != nullptr ? strip->GetOffsetWidth() : 0.0F;
	};
	const auto at = [&](Window window)
	{
		const float width = stripWidth(window);
		return width > 0.0F ? static_cast<int>(std::lround(channels(window)->GetScrollLeft() / width)) : 0;
	};
	const auto visible = [&](Window window)
	{
		const float width = stripWidth(window);
		return width > 0.0F ? static_cast<int>(channels(window)->GetClientWidth() / width) : 0;
	};
	const auto near = [](int a, int b) { return std::abs(a - b) <= 1; };

	for (const char* mixer : {"window1", "window2"})
		app.call("mixer.set", {{"mixer", mixer}, {"linked", true}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.call("mixer.get", {{"mixer", "window1"}}).at("linked") == true &&
				app.call("mixer.get", {{"mixer", "window2"}}).at("linked") == true;
		}));
	REQUIRE(app.waitUntil([&] { return near(at(second), visible(first)); }));
	REQUIRE(visible(first) > 3);

	// Lock the third channel in the first window: it leaves the scrolling but stays in the chain's list, so the
	// second window starts after it rather than a channel early.
	const std::vector<uint64_t> all = strips(app, second, ".mixer-channels");
	REQUIRE(all.size() > 4);
	app.call("mixer.set", {{"mixer", "window1"}, {"lockedLeft", {all[2]}}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const std::vector<uint64_t> scrolled = strips(app, first, ".mixer-channels");
			return std::find(scrolled.begin(), scrolled.end(), all[2]) == scrolled.end() && !scrolled.empty();
		}));
	REQUIRE(app.waitUntil([&] { return near(at(second), visible(first) + 1); }));
}

// Reference manual p. 1600: Select Channel/Track on Solo.
TEST_CASE(
	"Select Channel/Track on Solo selects the mixer channel on a click on Solo only while the preference is on", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	const auto selected = [&app, window]
	{
		std::vector<uint64_t> ids;
		for (const Json& strip : elements(app, window, ".mixer-channel.selected"))
			ids.push_back(std::stoull(strip.at("attributes").at("channel").get<std::string>()));
		return ids;
	};
	const std::string nameA = strip(a.channel) + " .mixer-channel-name";
	const std::string nameB = strip(b.channel) + " .mixer-channel-name";
	const std::string soloA = strip(a.channel) + " button[control=solo]";
	const std::string soloB = strip(b.channel) + " button[control=solo]";
	click(app, window, nameA);
	REQUIRE(selected() == std::vector<uint64_t>{a.channel});

	// Off by default: a click on Solo leaves the selection as it is, including a multi-selection.
	click(app, window, soloB);
	REQUIRE(app.waitUntil([&] { return channelJson(app, b.channel).at("solo") == true; }));
	CHECK(selected() == std::vector<uint64_t>{a.channel});
	app.ui().click(window, {nameB, 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(selected() == std::vector<uint64_t>{a.channel, b.channel});
	click(app, window, soloA);
	CHECK(selected() == std::vector<uint64_t>{a.channel, b.channel});

	// On from another client: a click on Solo selects that channel alone.
	app.call("settings.set", {{"key", "ui.selectOnSolo"}, {"value", true}});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, soloB);
	CHECK(selected() == std::vector<uint64_t>{b.channel});

	// Off again: the selection stays where it is.
	app.call("settings.set", {{"key", "ui.selectOnSolo"}, {"value", false}});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, soloA);
	CHECK(selected() == std::vector<uint64_t>{b.channel});
}

TEST_CASE("output bus direct routing edits hardware ports and switches and sums slots in the mixer", "[ui]")
{
	const int height = GENERATE(600, 684);
	test::UiApp app({1024, height});
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.call("audio.setDevice", {{"outputChannels", 6}});
	const uint64_t out = bus(app, "output");
	app.call("bus.set",
		{{"bus", out}, {"directRouting", {{"routes", {{{"slot", 2}, {"ports", {"Output 3", "Output 4"}}}}}}}});
	const Window window = openMixer(app, 1);
	app.shell().setBounds(*window, {0, 0, 1024, height});
	const std::string section = strip(out) + " [section=directRouting]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, section).size() == 1; }));
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=directRouting]");
	for (const char* hidden : {"pre", "eq", "strip"})
		if (!has(element(app, window, strip(out) + " [section=" + hidden + "]"), "hidden"))
			click(app, window, std::string("#mixer-layout-pane [setup-section=") + hidden + "]");
	app.ui().key(window, "Escape");
	const std::string port = section + " select[hardware-route=2][hardware-port=0]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, port).size() == 1; }));
	click(app, window, port);
	app.ui().screenshot(window, {});
	auto* list = dynamic_cast<Rml::ElementFormControlSelect*>(findElement(app, window, port));
	REQUIRE(list != nullptr);
	Rml::Element* option = nullptr;
	for (int i = 0; i < list->GetNumOptions(); ++i)
		if (list->GetOption(i)->GetAttribute<Rml::String>("value", "") == "Output 5")
			option = list->GetOption(i);
	REQUIRE(option != nullptr);
	const Rml::Vector2f at =
		option->GetAbsoluteOffset(Rml::BoxArea::Border) + (option->GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
	app.ui().click(window, {"", 0, ui::Point{static_cast<int>(std::lround(at.x)), static_cast<int>(std::lround(at.y))}},
		ui::MouseButton::Left, 1, {});
	const auto routes = [&] { return busJson(app, out).at("directRouting").at("routes"); };
	REQUIRE(app.waitUntil([&] { return routes()[1].at("ports")[0] == "Output 5"; }));
	CHECK(routes()[1].at("ports")[1] == "Output 4");
	const auto active = [&](int slot)
	{ return section + " [param='directRouting.routes." + std::to_string(slot) + ".active']"; };
	click(app, window, active(2));
	REQUIRE(app.waitUntil([&] { return routes()[1].at("active") == true && routes()[0].at("active") == false; }));
	app.ui().click(window, {section, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&] { return findElement(app, window, "#mixer-direct-routing-menu")->IsClassSet("open"); }));
	click(app, window, "#mixer-direct-routing-menu [direct-routing=summing]");
	REQUIRE(app.waitUntil([&] { return busJson(app, out).at("directRouting").at("summing") == true; }));
	click(app, window, active(1));
	REQUIRE(app.waitUntil([&] { return routes()[0].at("active") == true && routes()[1].at("active") == true; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, active(1)), "checked"); }));
	app.call("bus.set", {{"bus", out}, {"ports", {"Output 2", "Output 1"}}});
	const std::string mainPort = section + " select[hardware-route=1][hardware-port=0]";
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, mainPort).at("attributes").value("value", "") == "Output 2"; }));
	CHECK(elements(app, window, strip(bus(app, "input")) + " [hardware-route]").empty());
}

TEST_CASE("the Direct Routing section picks destinations, switches and sums them and omits used ones", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added reverb = addTrack(app, "effect", "Reverb");
	const uint64_t output = bus(app, "output");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 4; }));
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=directRouting]");
	REQUIRE(app.waitUntil(
		[&] { return !has(element(app, window, strip(guitar.channel) + " [section=directRouting]"), "hidden"); }));
	app.ui().key(window, "Escape");
	const auto control = [&](const std::string& param) { return strip(guitar.channel) + " [param=\"" + param + "\"]"; };
	const auto select = [&](const std::string& param)
	{ return dynamic_cast<Rml::ElementFormControlSelect*>(findElement(app, window, control(param))); };
	const auto options = [&](const std::string& param)
	{
		std::vector<std::string> values;
		if (Rml::ElementFormControlSelect* list = select(param))
			for (int option = 0; option < list->GetNumOptions(); ++option)
				values.push_back(list->GetOption(option)->GetAttribute<Rml::String>("value", ""));
		return values;
	};
	const auto route = [&](int slot)
	{ return channelJson(app, guitar.channel).at("directRouting").at("routes").at(slot - 1); };

	// The first slot mirrors the main output and is active; the second is empty and off.
	REQUIRE(app.waitUntil([&] { return select("directRouting.routes.1.destination") != nullptr; }));
	CHECK(select("directRouting.routes.1.destination")->GetValue() == std::to_string(output));
	CHECK(has(element(app, window, control("directRouting.routes.1.active")), "checked"));
	CHECK(!has(element(app, window, control("directRouting.routes.2.active")), "checked"));
	CHECK(options("directRouting.routes.1.destination") ==
		std::vector<std::string>{"0", std::to_string(output), std::to_string(reverb.channel)});

	// Picking another destination and activating it switches the channel to it, and the destination lists of the
	// other slots leave it out.
	pickRoute(app, window, guitar.channel, "directRouting.routes.2.destination", reverb.channel, {});
	REQUIRE(app.waitUntil([&] { return route(2).at("destination") == reverb.channel; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return options("directRouting.routes.1.destination") ==
				std::vector<std::string>{"0", std::to_string(output)};
		}));
	CHECK(
		options("directRouting.routes.2.destination") == std::vector<std::string>{"0", std::to_string(reverb.channel)});
	CHECK(options("directRouting.routes.3.destination") == std::vector<std::string>{"0"});
	click(app, window, control("directRouting.routes.2.active"));
	REQUIRE(app.waitUntil([&] { return route(2).at("active") == true; }));
	CHECK(route(1).at("active") == false);
	CHECK(channelJson(app, guitar.channel).at("output") == output);
	REQUIRE(
		app.waitUntil([&] { return !has(element(app, window, control("directRouting.routes.1.active")), "checked"); }));

	// Activating the first slot switches back.
	click(app, window, control("directRouting.routes.1.active"));
	REQUIRE(app.waitUntil([&] { return route(1).at("active") == true && route(2).at("active") == false; }));
	REQUIRE(
		app.waitUntil([&] { return !has(element(app, window, control("directRouting.routes.2.active")), "checked"); }));

	// Summing Mode in the section's context menu lets both play.
	app.ui().click(
		window, {strip(guitar.channel) + " [section=directRouting]", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil(
		[&] { return elements(app, window, "#mixer-direct-routing-menu [direct-routing=summing]").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return findElement(app, window, "#mixer-direct-routing-menu")->IsClassSet("open"); }));
	click(app, window, "#mixer-direct-routing-menu [direct-routing=summing]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("directRouting").at("summing") == true; }));
	click(app, window, control("directRouting.routes.2.active"));
	REQUIRE(app.waitUntil([&] { return route(1).at("active") == true && route(2).at("active") == true; }));
	REQUIRE(
		app.waitUntil([&] { return has(element(app, window, control("directRouting.routes.2.active")), "checked"); }));

	// Clearing the second slot's destination makes it available to the first again, whose destination is the
	// channel's output.
	pickRoute(app, window, guitar.channel, "directRouting.routes.2.destination", 0, {});
	REQUIRE(app.waitUntil([&] { return route(2).at("destination") == 0; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return options("directRouting.routes.1.destination") ==
				std::vector<std::string>{"0", std::to_string(output), std::to_string(reverb.channel)};
		}));
	pickRoute(app, window, guitar.channel, "directRouting.routes.1.destination", reverb.channel, {});
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("output") == reverb.channel; }));
	CHECK(route(1).at("destination") == reverb.channel);
	app.call("channel.set",
		{{"channel", guitar.channel}, {"output", output},
			{"directRouting", {{"summing", false}, {"routes", {{{"slot", 2}, {"destination", 0}}}}}}});
	REQUIRE(app.waitUntil(
		[&] { return select("directRouting.routes.1.destination")->GetValue() == std::to_string(output); }));
	REQUIRE(app.waitUntil([&] { return select("directRouting.routes.2.destination")->GetValue() == "0"; }));
	REQUIRE(
		app.waitUntil([&] { return !has(element(app, window, control("directRouting.routes.2.active")), "checked"); }));
	CHECK(select("directRouting.routes.1.active") == nullptr);
}

TEST_CASE("Shift-Alt direct routing sets and activates a slot on the selected channels, and a link group passes "
		  "Summing Mode on",
	"[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added a = addTrack(app, "audio", "A");
	const Added b = addTrack(app, "audio", "B");
	const Added reverb = addTrack(app, "effect", "Reverb");
	const Added delay = addTrack(app, "effect", "Delay");
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return strips(app, window).size() == 6; }));
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=directRouting]");
	REQUIRE(app.waitUntil(
		[&] { return !has(element(app, window, strip(a.channel) + " [section=directRouting]"), "hidden"); }));
	app.ui().key(window, "Escape");
	const auto control = [&](uint64_t channel, const std::string& param)
	{ return strip(channel) + " [param=\"" + param + "\"]"; };
	const auto route = [&](uint64_t channel, int slot)
	{ return channelJson(app, channel).at("directRouting").at("routes").at(slot - 1); };
	click(app, window, strip(a.channel) + " .mixer-channel-name");
	app.ui().click(
		window, {strip(b.channel) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	REQUIRE(
		app.waitUntil([&] { return selectedChannels(app, window) == std::vector<uint64_t>{a.channel, b.channel}; }));
	const int64_t before = app.call("history.get").at("position").get<int64_t>();

	// The destination picked in one selected channel's slot goes to the other one, in one undo step (p. 493).
	pickRoute(app, window, a.channel, "directRouting.routes.2.destination", reverb.channel, {"shift", "alt"}, true);
	REQUIRE(app.waitUntil([&] { return route(b.channel, 2).at("destination") == reverb.channel; }));
	CHECK(route(a.channel, 2).at("destination") == reverb.channel);
	CHECK(app.call("history.get").at("position").get<int64_t>() == before + 1);

	// Clicking the slot with Shift+Alt activates it for both; a plain click switches only its own channel back.
	app.ui().click(window, {control(a.channel, "directRouting.routes.2.active"), 0, std::nullopt},
		ui::MouseButton::Left, 1, {"shift", "alt"});
	REQUIRE(app.waitUntil(
		[&] { return route(a.channel, 2).at("active") == true && route(b.channel, 2).at("active") == true; }));
	REQUIRE(app.waitUntil(
		[&] { return !has(element(app, window, control(b.channel, "directRouting.routes.1.active")), "checked"); }));
	click(app, window, control(b.channel, "directRouting.routes.1.active"));
	REQUIRE(app.waitUntil([&] { return route(b.channel, 1).at("active") == true; }));
	CHECK(route(a.channel, 2).at("active") == true);
	CHECK(route(b.channel, 2).at("active") == false);

	// Picking the destination a slot's list already shows goes on to the other selected channel too.
	app.call("channel.set",
		{{"channel", a.channel}, {"directRouting", {{"routes", {{{"slot", 3}, {"destination", delay.channel}}}}}}});
	const std::string list = strip(a.channel) + " select[param=\"directRouting.routes.3.destination\"]";
	REQUIRE(app.waitUntil(
		[&]
		{
			const auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(findElement(app, window, list));
			return select != nullptr && select->GetValue() == std::to_string(delay.channel);
		}));
	CHECK(route(b.channel, 3).at("destination") == 0);
	pickRoute(app, window, a.channel, "directRouting.routes.3.destination", delay.channel, {"shift", "alt"}, true);
	REQUIRE(app.waitUntil([&] { return route(b.channel, 3).at("destination") == delay.channel; }));
	CHECK(route(a.channel, 3).at("destination") == delay.channel);

	// Summing Mode in the section's menu goes on to the channels of a link group with Routing (p. 494).
	app.call("linkGroup.add", {{"channels", {a.channel, b.channel}}});
	app.ui().click(
		window, {strip(a.channel) + " [section=directRouting]", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&] { return findElement(app, window, "#mixer-direct-routing-menu")->IsClassSet("open"); }));
	click(app, window, "#mixer-direct-routing-menu [direct-routing=summing]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, b.channel).at("directRouting").at("summing") == true; }));
	CHECK(channelJson(app, a.channel).at("directRouting").at("summing") == true);
}

TEST_CASE("the Cue Sends section has a send for each of eight cue mixes, in the mixer windows only", "[ui]")
{
	const int height = GENERATE(600, 684);
	test::UiApp app({1024, height});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added vocals = addTrack(app, "audio", "Vocals");
	const Added keys = addTrack(app, "midi", "Keys");
	app.call("mixer.set", {{"mixer", "window1"}, {"channelWidth", 5}});
	const Window window = openMixer(app, 1);
	app.shell().setBounds(*window, {0, 0, 1024, height});
	const auto section = [](uint64_t channel) { return strip(channel) + " [section=cueSends]"; };
	const auto control = [&](int slot, const std::string& field)
	{ return section(guitar.channel) + " [param=\"cueSends." + std::to_string(slot) + "." + field + "\"]"; };
	const auto send = [&](uint64_t channel, size_t slot)
	{ return channelJson(app, channel).at("cueSends").at(slot - 1); };
	// The names of the cue sends that show.
	const auto shown = [&](uint64_t channel)
	{
		std::vector<std::string> names;
		const Json rows = elements(app, window, section(channel) + " [cue]");
		const Json texts = elements(app, window, section(channel) + " .mixer-cue-name");
		for (size_t row = 0; row < rows.size(); ++row)
			if (!has(rows[row], "hidden"))
				names.push_back(texts.at(row).value("text", ""));
		return names;
	};
	const std::string clickable = "#mixer-layout-pane [setup-section=cueSends]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, section(guitar.channel)).size() == 1; }));
	CHECK(has(element(app, window, section(guitar.channel)), "hidden"));
	click(app, window, "#mixer-layout");
	click(app, window, clickable);
	app.ui().key(window, "Escape");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, section(guitar.channel)), "hidden"); }));
	CHECK(shown(guitar.channel).empty());

	// A cue send for every cue mix (reference manual p. 492); a MIDI channel and a bus have none.
	std::vector<std::string> names;
	for (int slot = 1; slot <= 8; ++slot)
	{
		names.push_back("Phones <" + std::to_string(slot) + ">");
		app.call("cue.add", {{"name", names.back()}});
	}
	REQUIRE(app.waitUntil([&] { return shown(guitar.channel) == names; }));
	CHECK(shown(vocals.channel) == names);
	CHECK(shown(keys.channel).empty());
	CHECK(shown(bus(app, "output")).empty());

	// The last one, which the section scrolls to: on, pre-fader, level and pan.
	click(app, window, control(8, "on"));
	REQUIRE(app.waitUntil([&] { return send(guitar.channel, 8).at("on") == true; }));
	click(app, window, control(8, "preFader"));
	REQUIRE(app.waitUntil([&] { return send(guitar.channel, 8).at("preFader") == true; }));
	app.ui().wheel(window, {control(8, "level"), 0, std::nullopt}, 0.0F, 1.0F);
	REQUIRE(app.waitUntil([&] { return send(guitar.channel, 8).at("level") < 0.0; }));
	app.ui().wheel(window, {control(8, "pan"), 0, std::nullopt}, 0.0F, 1.0F);
	REQUIRE(app.waitUntil([&] { return send(guitar.channel, 8).at("pan") < 0.0; }));
	CHECK(
		send(guitar.channel, 7) == Json{{"cue", 7}, {"on", false}, {"level", 0.0}, {"pan", 0.0}, {"preFader", false}});
	CHECK(send(vocals.channel, 8).at("on") == false);
	REQUIRE(app.waitUntil([&] { return element(app, window, control(8, "on")).at("attributes").contains("checked"); }));

	// Another client's changes show: values, the maximum volume, a mono cue mix, a name, a removed cue mix.
	app.call("channel.set",
		{{"channel", guitar.channel}, {"cueSends", {{{"cue", 2}, {"on", true}, {"level", -9.0}, {"pan", 0.5}}}}});
	REQUIRE(app.waitUntil([&] { return valueOf(app, window, control(2, "level")) == -9.0; }));
	CHECK(valueOf(app, window, control(2, "pan")) == 0.5);
	CHECK(element(app, window, control(2, "on")).at("attributes").contains("checked"));
	app.call("project.set", {{"maxVolume", 12.0}});
	REQUIRE(app.waitUntil(
		[&] { return element(app, window, control(2, "level")).at("attributes").value("max", "") == "12"; }));
	app.call("cue.set", {{"slot", 2}, {"name", "Drummer"}});
	names[1] = "Drummer";
	REQUIRE(app.waitUntil([&] { return shown(guitar.channel) == names; }));
	app.call("cue.remove", {{"slot", 2}});
	names.erase(names.begin() + 1);
	REQUIRE(app.waitUntil([&] { return shown(guitar.channel) == names; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return shown(guitar.channel).size() == 8; }));
	CHECK(valueOf(app, window, control(2, "level")) == -9.0);

	// The project window's mixer has no cue sends (p. 492).
	app.appUi().docking().open("mixer");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, strip(guitar.channel)).size() == 1; }));
	CHECK(elements(app, std::nullopt, section(guitar.channel)).empty());
}

TEST_CASE("a cue send takes two lines in a strip of the default width", "[ui]")
{
	// Borders are whole pixels, so at other scales than 1 they take more or less than their dp (#1865).
	const double scale = GENERATE(1.0, 1.1, 1.5);
	CAPTURE(scale);
	test::UiApp app({1024, 684});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	for (int slot = 1; slot <= 8; ++slot)
		app.call("cue.add", {{"name", "Headphones " + std::to_string(slot)}});
	const Window window = openMixer(app, 1);
	app.shell().setBounds(*window, {0, 0, 1024, 684});
	const std::string section = strip(guitar.channel) + " [section=cueSends]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, section).size() == 1; }));
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=cueSends]");
	app.ui().key(window, "Escape");
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, section + " [cue='8']"), "hidden"); }));
	const auto width = [&] { return element(app, window, section).at("box").at("width").get<double>(); };
	app.ui().screenshot(window, {}); // lays the strips out
	const double unscaled = width();
	app.call("settings.set", {{"key", "ui.scale"}, {"value", scale}});
	REQUIRE(app.waitUntil([&] { return std::abs(width() - (unscaled * scale)) <= 2.0; }));

	struct Box
	{
		double left;
		double right;
		double top;
		double bottom;
	};
	const auto box = [&](const std::string& selector)
	{
		const Json found = element(app, window, selector).at("box");
		const double left = found.at("x").get<double>();
		const double top = found.at("y").get<double>();
		return Box{left, left + found.at("width").get<double>(), top, top + found.at("height").get<double>()};
	};
	// One after the other on one line. The boxes are in whole pixels, their position and size rounded separately.
	const auto beside = [](const Box& left, const Box& right)
	{ return left.right <= right.left + 1.0 && left.top < right.bottom && right.top < left.bottom; };
	const Box whole = box(section);
	for (const int slot : {1, 4})
	{
		CAPTURE(slot);
		const std::string row = section + " [cue='" + std::to_string(slot) + "'] ";
		const std::string param = row + "[param=\"cueSends." + std::to_string(slot) + ".";
		const Box on = box(param + "on\"]");
		const Box name = box(row + ".mixer-cue-name");
		const Box pre = box(param + "preFader\"]");
		const Box level = box(param + "level\"]");
		const Box pan = box(param + "pan\"]");
		CHECK(beside(on, name));
		CHECK(name.right - name.left >= 30.0 * scale);
		CHECK(pre.top >= on.bottom - 1.0);
		CHECK(beside(pre, level));
		CHECK(beside(level, pan));
		CHECK(pan.right <= whole.right - (10.0 * scale)); // beside the scrollbar
		CHECK(pan.bottom <= whole.bottom + 1.0);          // four cue sends show without scrolling
	}

	// The name stays beside the switch in the narrowest strip too.
	const double wide = width();
	app.call("mixer.set", {{"mixer", "window1"}, {"channelWidth", 1}});
	REQUIRE(app.waitUntil([&] { return width() < wide; }));
	CHECK(beside(box(section + " [param=\"cueSends.1.on\"]"), box(section + " [cue='1'] .mixer-cue-name")));
}

TEST_CASE("a cue send's pan is off where a mono channel plays into a mono cue mix", "[ui]")
{
	test::UiApp app({1024, 684});
	app.appUi().showProject();
	const uint64_t channel =
		app.call("track.add", {{"type", "audio"}, {"format", "mono"}}).at("channel").at("id").get<uint64_t>();
	app.call("cue.add", {{"format", "stereo"}});
	app.call("cue.add", {{"format", "mono"}});
	const Window window = openMixer(app, 1);
	const auto pan = [&](int slot)
	{ return strip(channel) + " [param=\"cueSends." + std::to_string(slot) + ".pan\"]"; };
	const auto disabled = [&](int slot)
	{ return element(app, window, pan(slot)).at("attributes").contains("disabled"); };
	showSection(app, window, channel, "cueSends");
	REQUIRE(app.waitUntil([&] { return elements(app, window, pan(1)).size() == 1 && disabled(2); }));
	CHECK(!disabled(1));
	app.call("cue.set", {{"slot", 2}, {"format", "stereo"}});
	REQUIRE(app.waitUntil([&] { return !disabled(2); }));
}

TEST_CASE("a channel wider than its destination has no panner controls until its converter has a panel", "[ui]")
{
	test::UiApp app({1024, 684});
	app.appUi().showProject();
	// A 5.1 track on the stereo main mix: its format converter stands in for its panner (#188, p. 831), and has no
	// panel of its own yet, so the strip shows no panner controls and its sends to a stereo mix no pan.
	const uint64_t channel = app.call("track.add", {{"type", "audio"}, {"name", "Wide"}, {"format", "5.1"}})
								 .at("channel")
								 .at("id")
								 .get<uint64_t>();
	const uint64_t stereo = app.call("track.add", {{"type", "effect"}, {"name", "Stereo"}, {"format", "stereo"}})
								.at("channel")
								.at("id")
								.get<uint64_t>();
	const uint64_t room = app.call("track.add", {{"type", "group"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("channel")
							  .at("id")
							  .get<uint64_t>();
	app.call("cue.add", {{"format", "stereo"}});
	app.call("channel.set",
		{{"channel", channel}, {"sends", {{{"send", 1}, {"destination", stereo}, {"on", true}, {"linkPan", false}}}}});
	const Window window = openMixer(app, 1);
	const auto noPanner = [&] { return has(element(app, window, strip(channel)), "no-panner"); };
	const auto disabled = [&](const char* param)
	{
		return element(app, window, strip(channel) + " [param=\"" + param + "\"]")
			.at("attributes")
			.contains("disabled");
	};
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(channel)).size() == 1; }));
	showSection(app, window, channel, "sends");
	showSection(app, window, channel, "cueSends");
	REQUIRE(
		app.waitUntil([&] { return elements(app, window, strip(channel) + " [param=\"sends.1.pan\"]").size() == 1; }));
	CHECK(noPanner());
	CHECK(disabled("sends.1.pan"));
	CHECK(disabled("cueSends.1.pan"));

	// A channel that is no longer wider than its destination has its panner controls back: on the 5.1 group it gets
	// the surround panner, and its send into a 5.1 mix its pan. Only the converter stands in for a panner without
	// controls, which is why a 5.1 channel into a 5.1 mix has none either: it plays through unchanged, unpanned.
	const uint64_t hall = app.call("track.add", {{"type", "effect"}, {"name", "Hall"}, {"format", "5.1"}})
							  .at("channel")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", channel}, {"output", room}});
	app.call("channel.set", {{"channel", channel}, {"sends", {{{"send", 1}, {"destination", hall}}}}});
	app.call("channel.set", {{"channel", channel}, {"format", "stereo"}});
	REQUIRE(app.waitUntil([&] { return !noPanner() && !disabled("sends.1.pan") && !disabled("cueSends.1.pan"); }));
}

TEST_CASE("a send into a surround channel has the surround panner's miniature and window", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added stereo = addTrack(app, "effect", "Stereo");
	const uint64_t hall = app.call("track.add", {{"type", "effect"}, {"name", "Hall"}, {"format", "5.1"}})
							  .at("channel")
							  .at("id")
							  .get<uint64_t>();
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	const Window window = openMixer(app, 1);
	const auto setSend = [&](Json change)
	{
		change["send"] = 2;
		app.call("channel.set", {{"channel", guitar.channel}, {"sends", Json::array({std::move(change)})}});
	};
	const auto send = [&] { return channelJson(app, guitar.channel).at("sends").at(1); };
	setSend({{"destination", stereo.channel}, {"linkPan", false}, {"panner", "combined"}});
	showSection(app, window, guitar.channel, "sends");
	const std::string section = strip(guitar.channel) + " [section=sends]";
	click(app, window, section + " [control=sendPanning]");
	const std::string row = section + " [send-pan='2'] ";
	const std::string view = row + "panner.send-panner-view";
	const auto visible = [&](const std::string& selector)
	{ return element(app, window, row + selector).at("visible").get<bool>(); };
	REQUIRE(app.waitUntil([&] { return visible("[param=\"sends.2.panLeft\"]"); }));
	CHECK(elements(app, window, strip(guitar.channel) + " .send-panner-view").empty());

	// On a 5.1 destination the send has the room from the top beside its pan, and no Balance or Combined.
	setSend({{"destination", hall}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, view + " .panner-handle").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return visible("panner.send-panner-view") && visible("[param=\"sends.2.pan\"]"); }));
	CHECK(!visible("[param=\"sends.2.panLeft\"]"));
	CHECK(!visible("[param=\"sends.2.panner\"]"));
	CHECK(!element(app, window, row + "[param=\"sends.2.pan\"]").at("attributes").contains("disabled"));
	CHECK(elements(app, window, view + " .panner-speaker").empty());

	// A drag pans the send alone, in one undo step.
	const auto dragView = [&]
	{
		app.ui().move(window, {view, 0, std::nullopt}); // scrolls it into view
		const Json box = element(app, window, view).at("box");
		const int x = box.at("x").get<int>();
		const int y = box.at("y").get<int>() + (box.at("height").get<int>() / 2);
		const int w = box.at("width").get<int>();
		app.ui().drag(window, {"", 0, ui::Point{x + (w / 4), y}}, {"", 0, ui::Point{x + ((3 * w) / 4), y}});
	};
	const int64_t before = historyPosition(app);
	dragView();
	REQUIRE(app.waitUntil([&] { return send().at("pan").get<double>() > 0.4; }));
	CHECK(send().at("surround").at("front").get<double>() == Approx(0.0).margin(0.1));
	CHECK(channelJson(app, guitar.channel).at("pan") == 0.0);
	CHECK(historyPosition(app) == before + 1);

	// A double click opens the panner's window for the send, which it names. Its speaker buttons
	// are the send's own (p. 829), and it has no bypass.
	const size_t windowsBefore = app.shell().windows().size();
	app.ui().click(window, {view, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	REQUIRE(app.waitUntil([&] { return app.shell().windows().size() == windowsBefore + 1; }));
	const Window panner = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, panner, 6); }));
	CHECK(element(app, panner, "#panner-track").at("text") == "Guitar");
	CHECK(element(app, panner, "#panner-send").at("text") == "Send 2");
	CHECK(elements(app, panner, ".panner-parameter .label").at(0).at("box").at("width").get<int>() > 20); // its text
	CHECK(!element(app, panner, ".panner-linked").at("visible").get<bool>());
	CHECK(!element(app, panner, "#panner-bypass").at("visible").get<bool>());
	click(app, panner, "#panner-top .panner-speaker[speaker=Rs]");
	REQUIRE(
		app.waitUntil([&] { return has(element(app, panner, "#panner-top .panner-speaker[speaker=Rs]"), "solo"); }));
	CHECK(send().at("speakerStates").at("Rs").at("solo") == true);
	CHECK(channelJson(app, guitar.channel).at("speakerStates").empty());
	const auto value = [&](const char* key) { return test::controlValue(app, panner, std::string("#panner-") + key); };
	CHECK(value("pan") == Approx(send().at("pan").get<double>()).margin(0.01));
	test::LateDrag knob(app, panner, "#panner-lfe");
	const double lfe = knob.move(20, -1);
	knob.release();
	REQUIRE(app.waitUntil([&] { return send().at("surround").at("lfe").get<double>() == Approx(lfe).margin(0.001); }));
	CHECK(channelJson(app, guitar.channel).at("surround").at("lfe") == 0.0);
	app.ui().click(panner, {"#panner-reset", 0, std::nullopt}, ui::MouseButton::Left, 1, {"alt"});
	REQUIRE(app.waitUntil([&] { return send().at("pan") == 0.0 && !send().contains("surround"); }));
	REQUIRE(app.waitUntil([&] { return value("front") == Approx(1.0) && value("lfe") == Approx(0.0); }));

	// A linked send's panner shows its channel's, here only the pan, as the channel plays in stereo, and can't be
	// moved in the strip or the window.
	setSend({{"surround", {{"front", -1.0}}}});
	setSend({{"linkPan", true}});
	app.call("channel.set", {{"channel", guitar.channel}, {"pan", -0.5}});
	REQUIRE(app.waitUntil([&] { return value("pan") == Approx(-0.5) && value("front") == Approx(1.0); }));
	CHECK(element(app, panner, ".panner-linked").at("visible").get<bool>());
	CHECK(element(app, panner, "#panner-front").at("attributes").contains("disabled"));
	CHECK(element(app, panner, "#panner-reset").at("attributes").contains("disabled"));
	const Json linked = channelJson(app, guitar.channel);
	const int64_t whileLinked = historyPosition(app);
	dragView();
	click(app, panner, "#panner-top .panner-speaker[speaker=L]");
	click(app, panner, "#panner-counter-shot");
	app.ui().click(panner, {"#panner-reset", 0, std::nullopt}, ui::MouseButton::Left, 1, {"alt"});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(channelJson(app, guitar.channel) == linked);
	CHECK(historyPosition(app) == whileLinked);
	// With the surround panner on the channel too, the send has all of its settings, as its automation plays them.
	app.call("channel.set", {{"channel", guitar.channel}, {"output", room}, {"surround", {{"front", 0.25}}}});
	REQUIRE(app.waitUntil([&] { return value("front") == Approx(0.25); }));
	const auto handleX = [&] { return element(app, window, view + " .panner-handle").at("box").at("x").get<int>(); };
	const int left = handleX();
	const uint64_t lane =
		app.call("automationLane.add", {{"track", guitar.track}, {"target", {{"type", "pan"}}}, {"read", true}})
			.at("lane")
			.at("id")
			.get<uint64_t>();
	app.call("automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	app.call("automation.syncValues");
	REQUIRE(app.waitUntil([&] { return value("pan") == Approx(1.0) && handleX() > left; }));

	// Without the surround destination the miniature goes, and the window has no panner to show.
	setSend({{"destination", stereo.channel}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, view).empty(); }));
	REQUIRE(app.waitUntil([&] { return !element(app, panner, ".panner-controls").at("visible").get<bool>(); }));
}

TEST_CASE("removing a send's panner miniature during a middle-button drag leaves nothing behind", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added stereo = addTrack(app, "effect", "Stereo");
	const uint64_t hall = app.call("track.add", {{"type", "effect"}, {"name", "Hall"}, {"format", "5.1"}})
							  .at("channel")
							  .at("id")
							  .get<uint64_t>();
	const Window window = openMixer(app, 1);
	app.call("channel.set",
		{{"channel", guitar.channel}, {"sends", {{{"send", 2}, {"destination", hall}, {"linkPan", false}}}}});
	showSection(app, window, guitar.channel, "sends");
	const std::string section = strip(guitar.channel) + " [section=sends]";
	click(app, window, section + " [control=sendPanning]");
	const std::string view = section + " [send-pan='2'] panner.send-panner-view";
	REQUIRE(app.waitUntil([&] { return elements(app, window, view + " .panner-handle").size() == 1; }));
	app.ui().move(window, {view, 0, std::nullopt}); // scrolls it into view
	const Json box = element(app, window, view).at("box");
	const int x = box.at("x").get<int>() + (box.at("width").get<int>() / 2);
	const int y = box.at("y").get<int>() + (box.at("height").get<int>() / 2);
	app.ui().press(window, {"", 0, ui::Point{x, y}}, ui::MouseButton::Middle, {});
	app.call("channel.set", {{"channel", guitar.channel}, {"sends", {{{"send", 2}, {"destination", stereo.channel}}}}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, view).empty(); }));
	app.ui().move(window, {"", 0, ui::Point{x + 40, y + 20}}, {});
	app.ui().release(window, {"", 0, ui::Point{x + 40, y + 20}}, ui::MouseButton::Middle, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(channelJson(app, guitar.channel).at("sends").at(1).at("destination") == Json(stereo.channel));
}

TEST_CASE("a cue send into a surround cue mix has the surround panner's miniature and window", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	const uint64_t channel = app.call("track.add", {{"type", "audio"}, {"name", "Keys"}, {"format", "stereo"}})
								 .at("channel")
								 .at("id")
								 .get<uint64_t>();
	app.call("cue.add", {{"format", "stereo"}});
	app.call("cue.add", {{"format", "5.1"}});
	const Window window = openMixer(app, 1);
	showSection(app, window, channel, "cueSends");
	const std::string section = strip(channel) + " [section=cueSends] ";
	const std::string view = section + "[cue='2'] panner";
	const auto cueSend = [&] { return channelJson(app, channel).at("cueSends").at(1); };
	REQUIRE(app.waitUntil([&] { return elements(app, window, view + " .panner-side").size() == 2; }));
	REQUIRE(app.waitUntil([&] { return element(app, window, view).at("visible").get<bool>(); }));
	CHECK(elements(app, window, section + "panner").size() == 1); // the stereo cue mix's send has none
	CHECK(!element(app, window, section + "[param=\"cueSends.2.pan\"]").at("attributes").contains("disabled"));
	app.ui().move(window, {view, 0, std::nullopt}); // scrolls it into view
	const Json box = element(app, window, view).at("box");
	const int x = box.at("x").get<int>();
	const int y = box.at("y").get<int>() + (box.at("height").get<int>() / 2);
	const int w = box.at("width").get<int>();
	app.ui().drag(window, {"", 0, ui::Point{x + (w / 2), y}}, {"", 0, ui::Point{x + (w / 4), y}});
	REQUIRE(app.waitUntil([&] { return cueSend().at("pan").get<double>() < -0.4; }));
	CHECK(cueSend().at("surround").at("front").get<double>() == Approx(0.0).margin(0.1));
	CHECK(channelJson(app, channel).at("pan") == 0.0);

	const size_t windowsBefore = app.shell().windows().size();
	app.ui().click(window, {view, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	REQUIRE(app.waitUntil([&] { return app.shell().windows().size() == windowsBefore + 1; }));
	const Window panner = app.shell().windows().back()->id();
	REQUIRE(app.waitUntil([&] { return speakersShown(app, panner, 6); }));
	CHECK(element(app, panner, "#panner-send").at("text") == "Cue Send 2");
	app.ui().wheel(panner, {"#panner-width", 0, std::nullopt}, 0.0F, 5.0F);
	REQUIRE(app.waitUntil([&] { return cueSend().at("surround").at("width").get<double>() < 100.0; }));
	// The cue mix gone, the window has no panner to show.
	app.call("cue.remove", {{"slot", 2}});
	REQUIRE(app.waitUntil([&] { return !element(app, panner, ".panner-controls").at("visible").get<bool>(); }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, section + "panner").empty(); }));
}

TEST_CASE("send pan controls unlink without moving the dry pan and reset to center", "[ui]")
{
	const int height = GENERATE(600, 684);
	test::UiApp app({1024, height});
	app.appUi().showProject();
	const Added source = addTrack(app, "audio", "Source");
	const Added effect = addTrack(app, "effect", "Effect");
	const Window window = openMixer(app, 1);
	app.shell().setBounds(*window, {0, 0, 1024, height});
	showSection(app, window, source.channel, "sends");
	const std::string section = strip(source.channel) + " [section=sends]";
	click(app, window, section + " [control=sendPanning]");
	const std::string pan = section + " [param=\"sends.1.pan\"]";
	const std::string link = section + " [param=\"sends.1.linkPan\"]";
	app.call("channel.set",
		{{"channel", source.channel}, {"pan", -0.75},
			{"sends", {{{"send", 1}, {"pan", 0.5}, {"linkPan", false}, {"destination", effect.channel}}}}});
	REQUIRE(app.waitUntil([&] { return valueOf(app, window, pan) == 0.5; }));
	click(app, window, link);
	REQUIRE(app.waitUntil([&] { return element(app, window, pan).at("attributes").contains("disabled"); }));
	CHECK(valueOf(app, window, pan) == -0.75);
	app.call("channel.set", {{"channel", source.channel}, {"pan", 0.75}});
	REQUIRE(app.waitUntil([&] { return valueOf(app, window, pan) == 0.75; }));
	click(app, window, link);
	REQUIRE(app.waitUntil([&] { return !element(app, window, pan).at("attributes").contains("disabled"); }));
	REQUIRE(app.waitUntil([&] { return valueOf(app, window, pan) == 0.5; }));
	const Drag moved = drag(app, window, pan, 20);
	CHECK(moved.value < 0.5);
	CHECK(moved.reads <= 1);
	CHECK(channelJson(app, source.channel).at("pan") == 0.75);
	// The previous press was a drag: click elsewhere before the reset, including in Release.
	click(app, window, section + " [control=sendPanning]");
	click(app, window, section + " [control=sendPanning]");
	app.ui().click(window, {pan, 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	REQUIRE(app.waitUntil([&] { return channelJson(app, source.channel).at("sends")[0].at("pan") == 0.0; }));
	CHECK(channelJson(app, source.channel).at("pan") == 0.75);
	click(app, window, section + " [control=linkSendPanners]");
	REQUIRE(
		app.waitUntil([&] { return has(element(app, window, section + " [control=linkSendPanners]"), "checked"); }));
	const Json allLinked = channelJson(app, source.channel).at("sends");
	for (const Json& send : allLinked)
		CHECK(send.at("linkPan") == true);
	app.call("history.undo");
	REQUIRE(
		app.waitUntil([&] { return !has(element(app, window, section + " [control=linkSendPanners]"), "checked"); }));
	app.call("channel.set",
		{{"channel", source.channel},
			{"sends", {{{"send", 1}, {"panner", "combined"}, {"panLeft", -0.4}, {"panRight", 0.4}}}}});
	for (const auto& reset : {std::pair{"panLeft", -1.0}, std::pair{"panRight", 1.0}})
	{
		const char* const field = reset.first;
		const double expected = reset.second;
		const std::string knob = section + " [param=\"sends.1." + field + "\"]";
		const double before = expected * 0.4;
		REQUIRE(app.waitUntil([&] { return valueOf(app, window, knob) == before; }));
		app.ui().click(window, {knob, 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
		REQUIRE(app.waitUntil([&] { return channelJson(app, source.channel).at("sends")[0].at(field) != before; }));
		CHECK(channelJson(app, source.channel).at("sends")[0].at(field) == expected);
		CHECK(valueOf(app, window, knob) == expected);
	}
	CHECK(channelJson(app, source.channel).at("pan") == 0.75);
}

TEST_CASE("a mixer window's right zone shows the control room", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("controlRoom.addChannel", {{"type", "monitor"}});
	app.call("controlRoom.addChannel", {{"type", "phones"}});
	app.call("controlRoom.set", {{"enabled", true}});
	const ui::WindowId window = openMixer(app, 1);
	// Wide enough for the toolbar beside the zone it shows (p. 520).
	app.shell().setBounds(window, {0, 0, 1400, 700});
	const auto checked = [&](const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && found[0].at("attributes").contains("checked");
	};
	const auto shows = [&](const std::string& selector, double value)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && std::stod(found[0].at("attributes").value("value", std::string("0"))) == value;
	};
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#right-zone").size() == 1; }));
	// The toolbar's Show/Hide Right Zone shows the zone with the control room in it (p. 520).
	CHECK(element(app, window, "#right-zone").at("visible") == false);
	REQUIRE(elements(app, window, "#mixer-right-zone").size() == 1);
	click(app, window, "#mixer-right-zone");
	REQUIRE(app.waitUntil([&] { return element(app, window, "#right-zone").at("visible") == true; }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, "#control-room-panel").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, "[room=phones1]").size() == 1; }));
	// Its controls set the control room, as the Control Room window's do, and follow what any client changes.
	const std::string dim = R"([room-type="room"][room-number="0"][room-field="dim"])";
	click(app, window, dim);
	REQUIRE(app.waitUntil([&] { return app.call("controlRoom.get").at("dim") == true; }));
	REQUIRE(app.waitUntil([&] { return checked(dim); }));
	app.call("controlRoom.set", {{"dim", false}});
	REQUIRE(app.waitUntil([&] { return !checked(dim); }));
	app.call("controlRoom.setChannel", {{"type", "phones"}, {"level", -12}});
	REQUIRE(app.waitUntil([&] { return shows(R"([room="phones1"] [room-field="level"])", -12.0); }));
	// Hiding the zone takes the panel away with it.
	click(app, window, "#mixer-right-zone");
	REQUIRE(app.waitUntil([&] { return !app.appUi().docking().visible("mixer1", "right"); }));
}

TEST_CASE("a strip's miniature chooses the Channel Panner, which its converter keeps reachable", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const uint64_t room = app.call("track.add", {{"type", "group"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("channel")
							  .at("id")
							  .get<uint64_t>();
	const uint64_t mono = app.call("track.add", {{"type", "audio"}, {"name", "Mono"}, {"format", "mono"}})
							  .at("channel")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set", {{"channel", guitar.channel}, {"output", room}});
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(guitar.channel)).size() == 1; }));
	const std::string view = strip(guitar.channel) + " panner.mixer-panner-view";
	const std::string converter = strip(guitar.channel) + " .mixer-panner-converter";
	const std::string monoView = strip(mono) + " panner.mixer-panner-view";
	REQUIRE(app.waitUntil([&] { return element(app, window, view).at("visible").get<bool>(); }));
	// The submenu opens from the miniature, whose menu is there where the routing gives the channel a panner of its
	// own (reference manual pp. 820, 831-833).
	const auto menuOpen = [&] { return has(element(app, window, "#mixer-panner-menu"), "open"); };
	const auto openSubmenu = [&](const std::string& selector)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil(menuOpen));
		app.ui().move(window, {"#mixer-panner-menu menuitem[submenu=channelPanner]", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
		app.shell().step(std::chrono::milliseconds(0));
	};
	// The element's menu, which only elements that have one carry an attribute for.
	const auto hasMenu = [&](const std::string& selector)
	{
		const Json found = element(app, window, selector);
		return found.contains("attributes") && found.at("attributes").contains("contextmenu");
	};
	const auto checked = [&](const char* choice)
	{
		return has(
			element(app, window, std::string("#mixer-panner-menu menuitem[channel-panner=") + choice + "]"), "checked");
	};

	// The panner the routing gives is checked: the surround panner on this 5.1 destination.
	openSubmenu(view);
	CHECK(checked("panner"));
	CHECK(!checked("converter"));

	// The converter is one undo step, and the strip keeps its name in the panner's place, which opens the menu.
	const int64_t before = app.call("history.get").at("position").get<int64_t>();
	click(app, window, "#mixer-panner-menu menuitem[channel-panner=converter]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("channelPanner") == "converter"; }));
	CHECK(app.call("history.get").at("position").get<int64_t>() == before + 1);
	REQUIRE(app.waitUntil([&] { return has(element(app, window, strip(guitar.channel)), "converter"); }));
	REQUIRE(app.waitUntil([&] { return element(app, window, converter).at("visible").get<bool>(); }));
	CHECK(!element(app, window, view).at("visible").get<bool>());
	CHECK(hasMenu(converter));
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, strip(guitar.channel)), "no-panner"); }));

	// The check mark follows the choice, and the surround panner is a click away again.
	openSubmenu(converter);
	CHECK(checked("converter"));
	CHECK(!checked("panner"));
	click(app, window, "#mixer-panner-menu menuitem[channel-panner=panner]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, guitar.channel).at("channelPanner") == "panner"; }));
	REQUIRE(app.waitUntil([&] { return element(app, window, view).at("visible").get<bool>(); }));
	CHECK(!element(app, window, converter).at("visible").get<bool>());

	// A mono channel into the stereo mix has the standard panner alone; routed into the 5.1 group later, its
	// miniature offers the choice without the strip being built again.
	REQUIRE(app.waitUntil([&] { return elements(app, window, monoView).size() == 1; }));
	CHECK(!hasMenu(monoView));
	app.call("channel.set", {{"channel", mono}, {"output", room}});
	REQUIRE(app.waitUntil([&] { return hasMenu(monoView); }));
	REQUIRE(app.waitUntil([&] { return element(app, window, monoView).at("visible").get<bool>(); }));
	openSubmenu(monoView);
	CHECK(checked("panner"));
	app.ui().key(window, "Escape");

	// A menu opened on the guitar's strip and closed without a choice leaves nothing behind: the choice on the mono
	// strip's miniature changes that channel alone.
	openSubmenu(view);
	app.ui().key(window, "Escape");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return !menuOpen(); }));
	app.ui().click(window, {monoView, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(menuOpen));
	app.ui().move(window, {"#mixer-panner-menu menuitem[submenu=channelPanner]", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, "#mixer-panner-menu menuitem[channel-panner=converter]");
	REQUIRE(app.waitUntil([&] { return channelJson(app, mono).at("channelPanner") == "converter"; }));
	CHECK(channelJson(app, guitar.channel).at("channelPanner") == "panner");
}

TEST_CASE("a mono channel's pan keeps Assign to Modulator where the routing offers no panner", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	const uint64_t mono = app.call("track.add", {{"type", "audio"}, {"name", "Mono"}, {"format", "mono"}})
							  .at("channel")
							  .at("id")
							  .get<uint64_t>();
	const uint64_t stereo = bus(app, "output");
	const uint64_t room = app.call("track.add", {{"type", "group"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("channel")
							  .at("id")
							  .get<uint64_t>();
	REQUIRE(channelJson(app, mono).at("output") == stereo);
	const Window window = openMixer(app, 1);
	REQUIRE(app.waitUntil([&] { return elements(app, window, strip(mono)).size() == 1; }));
	const std::string pan = strip(mono) + " [param=\"pan\"]";
	const std::string rearFront = strip(mono) + " [param=\"surround.front\"]";
	// The menu the control says a right click opens, which the strip puts there as its routing changes.
	const auto menuOf = [&](const std::string& selector)
	{
		const Json found = element(app, window, selector);
		const Json attributes = found.value("attributes", Json::object());
		return attributes.value("contextmenu", std::string());
	};
	const auto openMenu = [&](const std::string& selector, const char* menu)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil([&] { return has(element(app, window, menu), "open"); }));
	};
	REQUIRE(app.waitUntil([&] { return element(app, window, pan).at("visible").get<bool>(); }));

	// A mono channel into the stereo mix has the standard panner alone (reference manual p. 831), so neither of its
	// pans has a panner menu: a right click on them assigns the parameter to a modulator instead (p. 1072).
	REQUIRE(app.waitUntil([&] { return menuOf(pan) == "mixer-parameter-menu"; }));
	CHECK(menuOf(rearFront) == "mixer-parameter-menu");
	openMenu(pan, "#mixer-parameter-menu");
	app.ui().key(window, "Escape");
	app.shell().step(std::chrono::milliseconds(0));

	// Routed into a 5.1 group, the routing gives it a panner of its own, and the panner's menu takes the pan's place
	// (pp. 831-833).
	app.call("channel.set", {{"channel", mono}, {"output", room}});
	REQUIRE(app.waitUntil([&] { return has(element(app, window, strip(mono)), "surround"); }));
	REQUIRE(app.waitUntil([&] { return menuOf(pan) == "mixer-panner-menu"; }));
	openMenu(pan, "#mixer-panner-menu");
	app.ui().key(window, "Escape");
	app.shell().step(std::chrono::milliseconds(0));

	// And back into the stereo mix it is the modulator's menu again, the strip not being built anew.
	app.call("channel.set", {{"channel", mono}, {"output", stereo}});
	REQUIRE(app.waitUntil([&] { return !has(element(app, window, strip(mono)), "surround"); }));
	REQUIRE(app.waitUntil([&] { return menuOf(pan) == "mixer-parameter-menu"; }));
	CHECK(menuOf(rearFront) == "mixer-parameter-menu");
	openMenu(pan, "#mixer-parameter-menu");
}
