// SPDX-License-Identifier: GPL-3.0-or-later
// The MIDI Remote tab in the project window's lower zone (#193, docs/features/controller-surfaces.md, reference manual
// pp. 1014-1018), driven with ui::Automation as MCP's UI tools drive it: the info line with the controllers overview
// and selection, the mapping page, zoom, the last touched and hovered controls and the scripting tools.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;

namespace
{
	Json message(int status, int channel, int data1, int data2 = 0)
	{
		return {{"status", status}, {"channel", channel}, {"data1", data1}, {"data2", data2}};
	}

	Json control(const std::string& name, const std::string& type, const std::string& status, int number, double x)
	{
		return {{"name", name}, {"type", type}, {"x", x}, {"y", 0.0}, {"width", 1.0}, {"height", 1.0},
			{"message", {{"status", status}, {"number", number}}}};
	}

	Json parameter(int channel, const std::string& type)
	{
		return {{"target", {{"type", "parameter"}, {"channel", channel}, {"target", {{"type", type}}}}}};
	}

	Json pageTarget(int step)
	{
		return {{"target", {{"type", "page"}, {"step", step}}}};
	}

	Json surface(const std::string& model, const std::vector<Json>& controls, const Json& pages)
	{
		return {{"vendor", "Acme"}, {"model", model}, {"controls", controls}, {"pages", pages}};
	}

	struct Window
	{
		explicit Window(bool pseudoLocalized = false) : app{{1200, 700}, pseudoLocalized}
		{
			app.appUi().showProject();
			app.setDpRatio(0.5F);
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			return app.call(command, parameters);
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		bool visible(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.size() == 1 && found[0].value("visible", false);
		}

		bool hasClass(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.size() != 1)
				return false;
			const Json classes = found[0].value("classes", Json::array());
			return std::find(classes.begin(), classes.end(), name) != classes.end();
		}

		std::string text(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.size() == 1 ? found[0].value("text", std::string()) : std::string();
		}

		void step() { app.shell().step(std::chrono::milliseconds(0)); }

		void click(const std::string& selector)
		{
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			step();
		}

		void move(const std::string& selector)
		{
			app.ui().move(std::nullopt, {selector, 0, std::nullopt});
			step();
		}

		void open()
		{
			app.appUi().docking().open("midiRemote");
			REQUIRE(app.waitUntil([&] { return !elements(".midi-remote-panel").empty(); }));
			step();
		}

		Json box(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.size() == 1 ? found[0].at("box") : Json{{"x", 0}, {"y", 0}, {"width", 0}, {"height", 0}};
		}

		// Chooses an option of a drop-down list.
		void pick(const std::string& list, const std::string& value)
		{
			const auto optionAt = [&]
			{
				const Json options = test::selectOptions(app, list);
				for (size_t i = 0; i < options.size(); ++i)
					if (options.at(i).at("value") == value)
						return static_cast<int>(i);
				return -1;
			};
			REQUIRE(app.waitUntil([&] { return visible(list) && optionAt() >= 0; }));
			const int index = optionAt();
			click(list);
			Rml::Element* option = nullptr;
			Rml::Context& context = app.main().context();
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				if (auto* select =
						dynamic_cast<Rml::ElementFormControlSelect*>(context.GetDocument(i)->QuerySelector(list)))
					option = select->GetOption(index);
			REQUIRE(option != nullptr);
			app.ui().screenshot(std::nullopt, {});
			const Rml::Vector2f at = option->GetAbsoluteOffset(Rml::BoxArea::Border) +
				(option->GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
			app.ui().click(std::nullopt,
				{"", 0, ui::Point{static_cast<int>(std::lround(at.x)), static_cast<int>(std::lround(at.y))}},
				ui::MouseButton::Left, 1, {});
			step();
		}

		test::UiApp app;
	};
}

TEST_CASE("the MIDI Remote tab shows the controller surfaces with the info line", "[ui]")
{
	Window window;
	window.open();
	REQUIRE(window.visible(".midi-remote-panel"));
	// No script defined a surface yet.
	CHECK(window.visible(".midi-empty"));
	CHECK(!window.visible(".midi-surface-canvas"));

	const Json added = window.call("track.add", {{"type", "audio"}});
	const auto channel = added.at("channel").at("id").get<uint64_t>();

	window.call("controllerSurface.define",
		surface("Mini",
			{control("Knob", "knob", "cc", 7, 0.0), control("Fader", "fader", "cc", 8, 1.0),
				control("Mute", "button", "note", 36, 2.0)},
			Json::array({{{"name", "Mix"}, {"mappings", {{"Knob", parameter(0, "pan")}, {"Mute", pageTarget(1)}}}},
				{{"name", "Pan"}, {"mappings", {{"Knob", parameter(0, "volume")}}}}})));
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Mini"; }));
	window.step();
	CHECK(window.visible(".midi-surface-canvas"));
	CHECK(!window.visible(".midi-empty"));
	REQUIRE(window.elements(".midi-control").size() == 3);
	CHECK(window.hasClass(".midi-control[control=\"Knob\"]", "mapped"));
	CHECK(!window.hasClass(".midi-control[control=\"Fader\"]", "mapped"));
	CHECK(window.text(".midi-control[control=\"Knob\"] .midi-control-function") == "Channel 1: Pan");
	CHECK(window.text(".midi-control[control=\"Fader\"] .midi-control-function") == "Not Mapped");

	// The mapping page selector lists the pages and shows the active one.
	Json pages = test::selectOptions(window.app, "select[action=page]");
	REQUIRE(pages.size() == 2);
	CHECK(pages.at(0).at("value") == "Mix");
	CHECK(pages.at(0).at("selected") == true);
	CHECK(pages.at(1).at("value") == "Pan");
	CHECK(window.text(".midi-last-touched .midi-field-value") == "None");
	CHECK(window.text(".midi-last-hovered .midi-field-value") == "None");

	// Touching a control shows it in the Last Touched Control field and marks it on the surface.
	window.call("controllerSurface.remoteInput",
		{{"surface", "Acme/Mini"}, {"events", Json::array({message(0xB0, 0, 7, 64)})}});
	const Json pan =
		window.call("parameter.get", {{"channel", channel}, {"target", {{"type", "pan"}}}}).at("parameter");
	const std::string panText = pan.value("text", std::string());
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-touched .midi-field-value").find("Knob") != std::string::npos; }));
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-touched .midi-field-value").find(panText) != std::string::npos; }));
	CHECK(window.hasClass(".midi-control[control=\"Knob\"]", "touched"));
	CHECK_THAT(window.text(".midi-last-touched .midi-field-value"), ContainsSubstring("Channel 1: Pan"));

	// Hovering a control shows it in the Last Hovered Control field; a control without a mapping says so.
	window.move(".midi-control[control=\"Knob\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-hovered .midi-field-value").find("Knob") != std::string::npos; }));
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-hovered .midi-field-value").find(panText) != std::string::npos; }));
	CHECK(window.hasClass(".midi-control[control=\"Knob\"]", "hovered"));
	CHECK_THAT(window.text(".midi-last-hovered .midi-field-value"), ContainsSubstring("Channel 1: Pan"));
	window.move(".midi-control[control=\"Fader\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-hovered .midi-field-value").find("Fader") != std::string::npos; }));
	CHECK_THAT(window.text(".midi-last-hovered .midi-field-value"), ContainsSubstring("Not Mapped"));

	// The pages switch with the info line's buttons and the selector, and the mapping shown follows the page.
	window.click(".midi-remote-info-line [action=nextPage]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("page") == "Pan"; }));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json options = test::selectOptions(window.app, "select[action=page]");
			return options.size() == 2 && options.at(1).value("selected", false);
		}));
	window.step();
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.text(".midi-control[control=\"Knob\"] .midi-control-function").find("Volume") !=
				std::string::npos;
		}));
	window.click(".midi-remote-info-line [action=previousPage]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("page") == "Mix"; }));
	window.pick("select[action=page]", "Pan");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("page") == "Pan"; }));
	window.pick("select[action=page]", "Mix");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("page") == "Mix"; }));

	// A second controller: the info line switches with Previous and Next and the overview shows both.
	window.call("controllerSurface.define",
		surface("Maxi", {control("Pad", "pad", "cc", 10, 0.0)},
			Json::array({{{"name", "Main"}, {"mappings", {{"Pad", parameter(0, "pan")}}}}})));
	REQUIRE(window.app.waitUntil([&] { return window.call("controllerSurface.list").at("surfaces").size() == 2; }));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json found = window.elements(".midi-remote-info-line [action=nextController]");
			return found.size() == 1 && !found[0].at("attributes").contains("disabled");
		}));
	window.click(".midi-remote-info-line [action=nextController]");
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Maxi"; }));
	window.click(".midi-remote-info-line [action=previousController]");
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Mini"; }));
	window.click(".midi-remote-info-line [action=overview]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-remote-overview"); }));
	REQUIRE(window.elements(".midi-overview-item").size() == 2);
	CHECK(window.text(".midi-overview-item[surface=\"Acme/Mini\"] .midi-overview-status") == "Not Connected");
	window.click(".midi-overview-item[surface=\"Acme/Maxi\"]");
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Maxi"; }));
	CHECK(!window.visible(".midi-remote-overview"));
	window.click(".midi-remote-info-line [action=previousController]");
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Mini"; }));

	// A control that moves on another controller lights the incoming indicator.
	CHECK(!window.hasClass(".midi-incoming", "active"));
	window.call("controllerSurface.remoteInput",
		{{"surface", "Acme/Maxi"}, {"events", Json::array({message(0xB0, 0, 10, 64)})}});
	REQUIRE(window.app.waitUntil([&] { return window.hasClass(".midi-incoming", "active"); }));

	// Zoom in and out resizes the controls; Fit makes the whole surface fit the canvas, also with G and H.
	const double before = window.box(".midi-control[control=\"Knob\"]").at("width").get<double>();
	window.click(".midi-remote-info-line [action=zoomIn]");
	window.step();
	CHECK(window.box(".midi-control[control=\"Knob\"]").at("width").get<double>() > before);
	window.click(".midi-remote-info-line [action=zoomOut]");
	window.step();
	CHECK(window.box(".midi-control[control=\"Knob\"]").at("width").get<double>() <= before);
	window.click(".midi-remote-info-line [action=zoomFit]");
	window.step();
	const Json fitted = window.box(".midi-control[control=\"Knob\"]");
	const Json canvas = window.box(".midi-surface-canvas");
	CHECK(fitted.at("width").get<double>() > 0.0);
	CHECK(fitted.at("x").get<double>() + fitted.at("width").get<double>() <=
		canvas.at("x").get<double>() + canvas.at("width").get<double>() + 1.0);
	window.app.ui().click(
		std::nullopt, {".midi-control[control=\"Knob\"]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	window.step();
	const double fittedWidth = window.box(".midi-control[control=\"Knob\"]").at("width").get<double>();
	window.app.ui().key(std::nullopt, "G");
	window.step();
	CHECK(window.box(".midi-control[control=\"Knob\"]").at("width").get<double>() > fittedWidth);
	window.app.ui().key(std::nullopt, "H");
	window.step();
	CHECK(window.box(".midi-control[control=\"Knob\"]").at("width").get<double>() <= fittedWidth + 0.5);

	// Show Surface Element Rectangles shows the place of each control.
	CHECK(!window.visible(".midi-control[control=\"Knob\"] .midi-control-place"));
	window.click(".midi-remote-info-line [action=showRectangles]");
	REQUIRE(window.app.waitUntil([&] { return window.hasClass(".midi-remote-panel", "rectangles"); }));
	window.step();
	CHECK(window.visible(".midi-control[control=\"Knob\"] .midi-control-place"));
	window.click(".midi-remote-info-line [action=showRectangles]");
	CHECK(!window.hasClass(".midi-remote-panel", "rectangles"));

	// Reload Scripts sends the engine command, and Open Script Folder opens the controllers folder.
	bool reloaded = false;
	const ui::Subscription reload = window.app.appUi().binding().on(
		"controllerSurface.reload", [&reloaded](const engine::Event&) { reloaded = true; });
	window.click(".midi-remote-info-line [action=reloadScripts]");
	REQUIRE(window.app.waitUntil([&] { return reloaded; }));
	std::vector<std::filesystem::path> opened;
	window.app.appUi().openExternallyWith(
		[&opened](const std::filesystem::path& path, bool) { opened.push_back(path); });
	window.click(".midi-remote-info-line [action=openScriptsFolder]");
	REQUIRE(opened.size() == 1);
	CHECK(opened.front().filename().u8string() == "controllers");

	// Open in Separate Window shows the panel in a window of its own.
	window.click(".midi-remote-info-line [action=separateWindow]");
	REQUIRE(window.app.waitUntil([&] { return window.app.appUi().docking().windowOf("midiRemote") != nullptr; }));
	const ui::Window* floating = window.app.appUi().docking().windowOf("midiRemote");
	REQUIRE(window.app.waitUntil(
		[&] { return !window.app.ui().dom(floating->id(), ".midi-remote-panel", 0).at("elements").empty(); }));
	window.app.appUi().docking().setFloating("midiRemote", false);
	REQUIRE(window.app.waitUntil([&] { return window.app.appUi().docking().windowOf("midiRemote") == nullptr; }));
}

TEST_CASE("the MIDI Remote tab has no untranslated text in pseudo mode", "[ui]")
{
	Window window(true);
	window.open();
	CHECK(test::translatedTree(window.app.ui().dom(std::nullopt, ".midi-remote-panel", 32).at("elements").at(0)));
	window.call("track.add", {{"type", "audio"}});
	window.call("controllerSurface.define",
		surface("Mini", {control("Knob", "knob", "cc", 7, 0.0), control("Mute", "button", "note", 36, 1.0)},
			Json::array({{{"name", "Mix"}, {"mappings", {{"Knob", parameter(0, "pan")}, {"Mute", pageTarget(1)}}}},
				{{"name", "Pan"}, {"mappings", {{"Knob", parameter(0, "volume")}}}}})));
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Mini"; }));
	window.call("controllerSurface.remoteInput",
		{{"surface", "Acme/Mini"}, {"events", Json::array({message(0xB0, 0, 7, 64)})}});
	window.move(".midi-control[control=\"Knob\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-hovered .midi-field-value").find("Knob") != std::string::npos; }));
	window.step();
	window.app.screenshot("midi-remote-pseudo", {1200, 700});
	const auto audit = [&window](const std::string& selector)
	{
		const Json found = window.app.ui().dom(std::nullopt, selector, 32).at("elements");
		REQUIRE(!found.empty());
		INFO(found.at(0).dump());
		CHECK(test::translatedTree(found.at(0)));
	};
	audit(".midi-remote-panel");
	window.click(".midi-remote-info-line [action=overview]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-remote-overview"); }));
	window.step();
	audit(".midi-remote-overview");
}
