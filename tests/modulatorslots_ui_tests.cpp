// SPDX-License-Identifier: GPL-3.0-or-later
// A track's modulator slots in a mixer strip (#187, reference manual pp. 188, 1068, docs/features/modulators.md): the
// same rows as the inspector's Modulators section, from ui::ModulatorSlots, driven with ui::Automation as MCP's UI
// tools drive them, including a pseudo-localization audit.
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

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

	void click(test::UiApp& app, Window window, const std::string& selector)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	bool has(const Json& element, const std::string& name)
	{
		const Json names = element.value("classes", Json::array());
		return std::find(names.begin(), names.end(), name) != names.end();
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

	std::string strip(uint64_t channel)
	{
		return ".mixer-channel[channel=" + std::to_string(channel) + "]";
	}

	// Opens the mixer window and shows the Modulators section of a strip in it, which the window hides until Set up
	// Sections shows it (reference manual p. 477).
	Window showModulators(test::UiApp& app, uint64_t channel)
	{
		app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
		const Window window = app.appUi().mixerWindow(1);
		const std::string section = strip(channel) + " [section=modulators]";
		REQUIRE(app.waitUntil([&] { return elements(app, window, section).size() == 1; }));
		CHECK(has(element(app, window, section), "hidden"));
		click(app, window, "#mixer-layout");
		REQUIRE(elements(app, window, "#mixer-layout-pane [setup-section=modulators]").size() == 1);
		click(app, window, "#mixer-layout-pane [setup-section=modulators]");
		REQUIRE(app.waitUntil([&] { return !has(element(app, window, section), "hidden"); }));
		app.ui().key(window, "Escape");
		return window;
	}
}

TEST_CASE("a mixer strip lists a track's modulator slots and adds a modulator in a free one", "[ui]")
{
	test::UiApp app({1280, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added track = addTrack(app, "audio", "Modulated");
	const Window window = showModulators(app, track.channel);

	// The strip has the track's eight slots, all free at first (pp. 475-476, 1068).
	const std::string section = strip(track.channel) + " [section=modulators]";
	const std::string slots = section + " .mixer-modulator-slot";
	REQUIRE(app.waitUntil([&] { return elements(app, window, slots).size() == 8; }));
	CHECK(elements(app, window, section + " .mixer-modulator").empty());
	CHECK(elements(app, window, section + " .mixer-modulator-type").empty());
	// A click on a free slot lists the types in it, and a click on one adds a modulator of it there.
	click(app, window, slots + "[slot=\"0\"] .mixer-modulator-empty");
	REQUIRE(app.waitUntil([&] { return elements(app, window, section + " .mixer-modulator-type").size() == 11; }));
	click(app, window, section + " .mixer-modulator-type[data-type=lfo]");
	REQUIRE(app.waitUntil(
		[&] { return app.call("modulator.list", {{"track", track.track}}).at("modulators").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, section + " .mixer-modulator").size() == 1; }));
	const Json added = app.call("modulator.list", {{"track", track.track}}).at("modulators");
	REQUIRE(added.size() == 1);
	CHECK(added.at(0).at("type") == "lfo");
	// The list closes again, and the row shows the modulator's own name, which the tab lets the user change, and the
	// tab's short Bypass text.
	const std::string name = section + " .mixer-modulator-name";
	const std::string bypass = section + " .mixer-modulator .modulator-bypass";
	REQUIRE(app.waitUntil([&] { return element(app, window, name).at("text") == "LFO"; }));
	CHECK(element(app, window, name).at("attributes").contains("data-i18n-user"));
	CHECK(element(app, window, bypass).at("text") == "B");
	REQUIRE(app.waitUntil([&] { return elements(app, window, slots).size() == 7; }));
	const uint64_t lfo = added.at(0).at("id").get<uint64_t>();
	app.call("modulator.set", {{"modulator", lfo}, {"name", "Slow Vibe"}});
	REQUIRE(app.waitUntil([&] { return element(app, window, name).at("text") == "Slow Vibe"; }));
	// A click on the name opens the modulator's control panel (p. 1068).
	const auto panelOpen = [&app]
	{
		for (const ui::Window* open : app.appUi().shell().windows())
			if (!app.ui().dom(open->id(), "#modulator-panel", 0).at("elements").empty())
				return true;
		return false;
	};
	click(app, window, name);
	CHECK(app.waitUntil(panelOpen));
	// A click on the Bypass button switches the modulator off, in the project and in the button.
	click(app, window, bypass);
	REQUIRE(app.waitUntil([&]
		{ return app.call("modulator.list", {{"track", track.track}}).at("modulators").at(0).at("bypass") == true; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, window, bypass), "checked"); }));
	// A change elsewhere in the project keeps the buttons that are there, with the focus that a click gave them: the
	// section builds its rows only when what they show changes.
	Rml::Element* button = findElement(app, bypass);
	REQUIRE(button != nullptr);
	app.call("track.set", {{"track", track.track}, {"name", "Modulated Too"}});
	REQUIRE(app.waitUntil([&] { return element(app, window, name).at("text") == "Slow Vibe"; }));
	CHECK(findElement(app, bypass) == button);
	// A MIDI track's channel takes no modulators, so its strip stays without slots.
	const Added midi = addTrack(app, "midi", "Notes");
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, window, strip(midi.channel) + " [section=modulators] .mixer-modulator-slot").empty();
		}));
}

TEST_CASE("a mixer strip's modulator slots have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1280, 800}, true);
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Added track = addTrack(app, "audio", "Guitar");
	const Window window = showModulators(app, track.channel);

	const std::string section = strip(track.channel) + " [section=modulators]";
	REQUIRE(app.waitUntil([&] { return elements(app, window, section + " .mixer-modulator-empty").size() == 8; }));
	const auto audit = [&](const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(test::translatedTree(found[0]));
	};
	audit(section);
	click(app, window, section + " .mixer-modulator-slot[slot=\"2\"] .mixer-modulator-empty");
	REQUIRE(app.waitUntil([&] { return elements(app, window, section + " .mixer-modulator-type").size() == 11; }));
	audit(section);
}
