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
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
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

	Json placedControl(const std::string& name, const std::string& type, const std::string& status, int number,
		double x, double y, double width, double height)
	{
		return {{"name", name}, {"type", type}, {"x", x}, {"y", y}, {"width", width}, {"height", height},
			{"message", {{"status", status}, {"number", number}}}};
	}

	Json control(const std::string& name, const std::string& type, const std::string& status, int number, double x)
	{
		return placedControl(name, type, status, number, x, 0.0, 1.0, 1.0);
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

		// Clicks a button once it is enabled: Undo and Redo follow the engine only when the window has read its change.
		void clickEnabled(const std::string& selector)
		{
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json found = elements(selector);
					return found.size() == 1 && !found[0].at("attributes").contains("disabled");
				}));
			click(selector);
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

		// Clicks a cell of the surface editor's grid, whose first columns are 8 cells wide.
		void clickCell(int column, int row)
		{
			const Json grid = box(".midi-controller-editor-grid");
			const double cell = grid.at("width").get<double>() / 8.0;
			const int x = static_cast<int>(std::lround(grid.at("x").get<double>() + ((column + 0.5) * cell)));
			const int y = static_cast<int>(std::lround(grid.at("y").get<double>() + ((row + 0.5) * cell)));
			app.ui().click(std::nullopt, {"", 0, ui::Point{x, y}}, ui::MouseButton::Left, 1, {});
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
	CHECK(window.text(".midi-last-touched .midi-field-description") == "None");
	CHECK(window.text(".midi-last-touched .midi-field-value").empty());
	CHECK(window.text(".midi-last-hovered .midi-field-description") == "None");
	CHECK(window.text(".midi-last-hovered .midi-field-value").empty());

	// Touching a control shows it in the Last Touched Control field and marks it on the surface.
	window.call("controllerSurface.remoteInput",
		{{"surface", "Acme/Mini"}, {"events", Json::array({message(0xB0, 0, 7, 64)})}});
	const Json pan =
		window.call("parameter.get", {{"channel", channel}, {"target", {{"type", "pan"}}}}).at("parameter");
	const std::string panText = pan.value("text", std::string());
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-touched .midi-field-description").find("Knob") != std::string::npos; }));
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-touched .midi-field-value").find(panText) != std::string::npos; }));
	CHECK(window.hasClass(".midi-control[control=\"Knob\"]", "touched"));
	CHECK_THAT(window.text(".midi-last-touched .midi-field-description"), ContainsSubstring("Channel 1: Pan"));

	// Hovering a control shows it in the Last Hovered Control field; a control without a mapping says so.
	window.move(".midi-control[control=\"Knob\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-hovered .midi-field-description").find("Knob") != std::string::npos; }));
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-hovered .midi-field-value").find(panText) != std::string::npos; }));
	CHECK(window.hasClass(".midi-control[control=\"Knob\"]", "hovered"));
	CHECK_THAT(window.text(".midi-last-hovered .midi-field-description"), ContainsSubstring("Channel 1: Pan"));
	window.move(".midi-control[control=\"Fader\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-hovered .midi-field-description").find("Fader") != std::string::npos; }));
	CHECK_THAT(window.text(".midi-last-hovered .midi-field-description"), ContainsSubstring("Not Mapped"));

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
	// It goes out shortly after the last movement, and lights again when the controller moves.
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".midi-incoming", "active"); }));
	window.call("controllerSurface.remoteInput",
		{{"surface", "Acme/Maxi"}, {"events", Json::array({message(0xB0, 0, 10, 65)})}});
	REQUIRE(window.app.waitUntil([&] { return window.hasClass(".midi-incoming", "active"); }));
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".midi-incoming", "active"); }));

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

TEST_CASE("the MIDI Remote surface fits its extent in any unit and Fit shows all of it", "[ui]")
{
	Window window;
	window.open();
	const auto scaled = [](const std::string& model, double divisor)
	{
		return surface(model,
			{placedControl("Knob", "knob", "cc", 7, 0.0, 0.0, 100.0 / divisor, 100.0 / divisor),
				placedControl("Fader", "fader", "cc", 8, 110.0 / divisor, 0.0, 100.0 / divisor, 100.0 / divisor),
				placedControl("Mute", "button", "note", 36, 220.0 / divisor, 0.0, 100.0 / divisor, 100.0 / divisor)},
			Json::array({{{"name", "Mix"}, {"mappings", Json::object()}}}));
	};
	window.call("controllerSurface.define", scaled("Millimetres", 1.0));
	window.call("controllerSurface.define", scaled("Grid", 100.0));
	window.call("controllerSurface.define", scaled("Fractions", 330.0));
	REQUIRE(window.app.waitUntil([&] { return window.call("controllerSurface.list").at("surfaces").size() == 3; }));
	const auto boxes = [&]
	{
		Json result = Json::object();
		for (const char* name : {"Knob", "Fader", "Mute"})
			result[name] = window.box(std::string(".midi-control[control=\"") + name + "\"]");
		return result;
	};
	const auto checkFits = [&]
	{
		const Json canvas = window.box(".midi-surface-canvas");
		for (const char* name : {"Knob", "Fader", "Mute"})
		{
			const Json control = window.box(std::string(".midi-control[control=\"") + name + "\"]");
			CHECK(control.at("x").get<double>() >= canvas.at("x").get<double>() - 1.0);
			CHECK(control.at("y").get<double>() >= canvas.at("y").get<double>() - 1.0);
			CHECK(control.at("x").get<double>() + control.at("width").get<double>() <=
				canvas.at("x").get<double>() + canvas.at("width").get<double>() + 1.0);
			CHECK(control.at("y").get<double>() + control.at("height").get<double>() <=
				canvas.at("y").get<double>() + canvas.at("height").get<double>() + 1.0);
		}
	};
	const auto same = [](const Json& a, const Json& b)
	{
		const auto close = [&a, &b](const char* key)
		{ return std::abs(a.at(key).get<double>() - b.at(key).get<double>()) <= 1.0; };
		return close("x") && close("y") && close("width") && close("height");
	};
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Millimetres"; }));
	window.step();
	const Json millimetres = boxes();
	checkFits();
	for (const char* next : {"Grid", "Fractions"})
	{
		window.click(".midi-remote-info-line [action=nextController]");
		REQUIRE(
			window.app.waitUntil([&] { return window.text(".midi-controller-name") == std::string("Acme/") + next; }));
		window.step();
		const Json other = boxes();
		checkFits();
		for (const char* name : {"Knob", "Fader", "Mute"})
		{
			INFO(name << " on " << next);
			CHECK(same(millimetres.at(name), other.at(name)));
		}
	}
	// Zooming in grows the controls; Fit brings the whole surface back.
	const double fitted = window.box(".midi-control[control=\"Knob\"]").at("width").get<double>();
	window.click(".midi-remote-info-line [action=zoomIn]");
	window.click(".midi-remote-info-line [action=zoomIn]");
	CHECK(window.box(".midi-control[control=\"Knob\"]").at("width").get<double>() > fitted + 0.5);
	window.click(".midi-remote-info-line [action=zoomFit]");
	window.step();
	const Json fittedBoxes = boxes();
	checkFits();
	for (const char* name : {"Knob", "Fader", "Mute"})
		CHECK(same(millimetres.at(name), fittedBoxes.at(name)));

	// Small controls keep inside their places, so the gap and the minimum size don't make them overlap.
	std::vector<Json> controls;
	controls.reserve(60);
	for (int i = 0; i < 60; ++i)
		controls.push_back(placedControl("Tiny " + std::to_string(i), "knob", "cc", 7 + (i % 100),
			static_cast<double>(i) / 60.0, 0.0, 1.0 / 60.0, 1.0));
	window.call("controllerSurface.define",
		surface("Tiny", controls, Json::array({{{"name", "Mix"}, {"mappings", Json::object()}}})));
	REQUIRE(window.app.waitUntil([&] { return window.call("controllerSurface.list").at("surfaces").size() == 4; }));
	window.click(".midi-remote-info-line [action=overview]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.visible(".midi-remote-overview") && window.elements(".midi-overview-item").size() == 4; }));
	window.click(".midi-overview-item[surface=\"Acme/Tiny\"]");
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Tiny"; }));
	window.step();
	const Json tiny = window.elements(".midi-control");
	REQUIRE(tiny.size() == 60);
	for (size_t i = 0; i + 1 < tiny.size(); ++i)
	{
		const Json& left = tiny.at(i).at("box");
		const Json& right = tiny.at(i + 1).at("box");
		CHECK(left.at("x").get<double>() + left.at("width").get<double>() <= right.at("x").get<double>() + 1.5);
	}
}

TEST_CASE("the MIDI Remote info line keeps its value visible and hides sections from its context menu", "[ui]")
{
	Window window;
	window.open();
	window.call("track.add", {{"type", "audio"}});
	const Json mapping = {{"target", {{"type", "command"}, {"command", "project.get"}}}};
	window.call("controllerSurface.define",
		surface("Mini", {control("Knob", "knob", "cc", 7, 0.0)},
			Json::array({{{"name", "Mix"}, {"mappings", {{"Knob", mapping}}}}})));
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Mini"; }));
	window.step();
	window.call("controllerSurface.remoteInput",
		{{"surface", "Acme/Mini"}, {"events", Json::array({message(0xB0, 0, 7, 64)})}});
	REQUIRE(window.app.waitUntil([&] { return !window.text(".midi-last-touched .midi-field-value").empty(); }));
	window.step();
	const Json field = window.box(".midi-last-touched");
	const Json description = window.box(".midi-last-touched .midi-field-description");
	const Json value = window.box(".midi-last-touched .midi-field-value");
	const double fieldRight = field.at("x").get<double>() + field.at("width").get<double>();
	const double valueRight = value.at("x").get<double>() + value.at("width").get<double>();
	CHECK(value.at("width").get<double>() > 0.0);
	CHECK(valueRight <= fieldRight + 1.0);
	CHECK(description.at("width").get<double>() > 0.0);
	CHECK(
		description.at("x").get<double>() + description.at("width").get<double>() <= value.at("x").get<double>() + 1.0);

	const ui::Docking& docking = window.app.appUi().docking();
	REQUIRE(window.app.waitUntil([&] { return docking.sections("project", "midiRemoteInfoLine").size() == 7; }));
	CHECK(docking.sections("project", "midiRemoteInfoLine") ==
		std::vector<std::string>{"overview", "controller", "page", "zoom", "lastTouched", "lastHovered", "scripting"});
	window.app.ui().click(std::nullopt, {".midi-remote-info-line", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	window.step();
	REQUIRE(window.app.waitUntil([&] { return window.hasClass("#midi-remote-info-setup", "open"); }));
	CHECK(window.elements("#midi-remote-info-setup [setup-section]").size() == 7);
	window.click("#midi-remote-info-setup [setup-section=zoom]");
	REQUIRE(window.app.waitUntil([&] { return window.hasClass(".midi-remote-info-line [section=zoom]", "hidden"); }));
	CHECK(!window.visible(".midi-remote-info-line [section=zoom]"));
	window.click("#midi-remote-info-setup [setup-reset]");
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".midi-remote-info-line [section=zoom]", "hidden"); }));
	CHECK(window.visible(".midi-remote-info-line [section=zoom]"));
}

TEST_CASE("an open MIDI Remote mapping page list keeps its options while a control moves", "[ui]")
{
	Window window;
	window.open();
	window.call("track.add", {{"type", "audio"}});
	window.call("controllerSurface.define",
		surface("Mini", {control("Knob", "knob", "cc", 7, 0.0)},
			Json::array({{{"name", "Mix"}, {"mappings", {{"Knob", parameter(0, "pan")}}}},
				{{"name", "Pan"}, {"mappings", Json::object()}}})));
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Mini"; }));
	window.step();
	const auto pageList = [&window]() -> Rml::ElementFormControlSelect*
	{
		Rml::Context& context = window.app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (Rml::Element* found = context.GetDocument(i)->QuerySelector("select[action=page]"))
				if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(found))
					return select;
		return nullptr;
	};
	window.click("select[action=page]");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			Rml::ElementFormControlSelect* select = pageList();
			return select != nullptr && select->IsSelectBoxVisible();
		}));
	const Rml::Element* const first = pageList()->GetOption(0);
	REQUIRE(first != nullptr);
	window.call("controllerSurface.remoteInput",
		{{"surface", "Acme/Mini"}, {"events", Json::array({message(0xB0, 0, 7, 64)})}});
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-touched .midi-field-description").find("Knob") != std::string::npos; }));
	window.step();
	Rml::ElementFormControlSelect* select = pageList();
	REQUIRE(select != nullptr);
	CHECK(select->IsSelectBoxVisible());
	CHECK(select->GetNumOptions() == 2);
	CHECK(select->GetOption(0) == first);
}

TEST_CASE("a MIDI Remote mapping to a plug-in parameter shows its name after the plug-in is inserted", "[ui]")
{
	Window window;
	window.open();
	const Json added = window.call("track.add", {{"type", "audio"}});
	const auto channel = added.at("channel").at("id").get<uint64_t>();
	window.call("controllerSurface.define",
		surface("Mini", {control("Knob", "knob", "cc", 7, 0.0)},
			Json::array({{{"name", "Mix"}, {"mappings", {{"Knob", parameter(0, "volume")}}}}})));
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-control[control=\"Knob\"] .midi-control-function") == "Channel 1: Volume"; }));
	window.step();
	const Json slot = window.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot");
	const uint64_t slotId = slot.at("id").get<uint64_t>();
	const Json pluginTarget = {{"type", "plugin"}, {"slot", slotId}, {"parameter", 0}};
	const Json parameters = window.call("parameter.list", {{"channel", channel}}).at("parameters");
	std::string name;
	for (const Json& listed : parameters)
		if (listed.value("target", Json()) == pluginTarget)
			name = listed.value("name", std::string());
	REQUIRE(!name.empty());
	window.call("controllerSurface.map",
		{{"surface", "Acme/Mini"}, {"control", "Knob"},
			{"target", {{"type", "parameter"}, {"channel", 0}, {"target", pluginTarget}}}});
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-control[control=\"Knob\"] .midi-control-function") == "Channel 1: " + name; }));
	// Every step of a gesture sends history.changed, so the panel reads the project again while the fader moves. The
	// mapped plug-in parameter keeps its name throughout, not only once parameter.list has answered.
	for (int changed = 0; changed < 4; ++changed)
	{
		window.call(
			"parameter.set", {{"channel", channel}, {"target", {{"type", "volume"}}}, {"value", -3.0 - changed}});
		for (int frame = 0; frame < 6; ++frame)
		{
			window.step();
			CHECK(window.text(".midi-control[control=\"Knob\"] .midi-control-function") == "Channel 1: " + name);
		}
	}
}

TEST_CASE("a MIDI Remote mapping shows a parameter of the channel's new instrument", "[ui]")
{
	Window window;
	window.open();
	const Json added = window.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const auto channel = added.at("channel").at("id").get<uint64_t>();
	const Json target = {{"type", "instrument"}, {"parameter", 0}};
	window.call("controllerSurface.define",
		surface("Mini", {control("Knob", "knob", "cc", 7, 0.0)},
			Json::array({{{"name", "Mix"},
				{"mappings",
					{{"Knob", {{"target", {{"type", "parameter"}, {"channel", 0}, {"target", target}}}}}}}}})));
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-control[control=\"Knob\"] .midi-control-function") == "Channel 1: Level"; }));
	window.call("channel.set", {{"channel", channel}, {"instrument", "sampler"}});
	REQUIRE(window.app.waitUntil([&]
		{ return window.text(".midi-control[control=\"Knob\"] .midi-control-function") == "Channel 1: Root key"; }));
}

TEST_CASE("the MIDI Remote tab takes up what it skipped while hidden", "[ui]")
{
	Window window;
	window.open();
	const Json command = {{"target", {{"type", "command"}, {"command", "project.get"}}}};
	const Json panLeft = {{"target", {{"type", "parameter"}, {"channel", 0}, {"target", {{"type", "panLeft"}}}}}};
	window.call("controllerSurface.define",
		surface("Mini", {control("Knob", "knob", "cc", 7, 0.0), control("Fader", "fader", "cc", 8, 1.0)},
			Json::array({{{"name", "Mix"}, {"mappings", {{"Knob", command}, {"Fader", panLeft}}}}})));
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Mini"; }));
	window.step();
	CHECK(window.text(".midi-control[control=\"Fader\"] .midi-control-function") == "Channel 1: panLeft");
	CHECK(window.text(".midi-last-touched .midi-field-description") == "None");
	// Hide the tab, touch a control and add a track while it is hidden.
	window.app.appUi().docking().open("mixer");
	REQUIRE(window.app.waitUntil([&] { return !window.app.appUi().docking().showing("midiRemote"); }));
	window.step();
	CHECK(!window.visible(".midi-remote-panel"));
	window.call("controllerSurface.remoteInput",
		{{"surface", "Acme/Mini"}, {"events", Json::array({message(0xB0, 0, 7, 64)})}});
	const Json added = window.call("track.add", {{"type", "audio"}});
	CHECK(added.at("channel").at("id").get<uint64_t>() != 0);
	window.step();
	// Showing the tab again reads what it skipped: the last touched control and the new channel.
	window.open();
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-remote-panel"); }));
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-last-touched .midi-field-description").find("Knob") != std::string::npos; }));
	REQUIRE(window.app.waitUntil([&]
		{ return window.text(".midi-control[control=\"Fader\"] .midi-control-function") == "Channel 1: Pan left"; }));
}

TEST_CASE("the MIDI Remote surface follows the lower zone's splitter", "[ui]")
{
	Window window;
	window.open();
	window.call("controllerSurface.define",
		surface("Mini",
			{placedControl("Knob", "knob", "cc", 7, 0.0, 0.0, 1.0, 1.0),
				placedControl("Fader", "fader", "cc", 8, 1.0, 0.0, 1.0, 1.0)},
			Json::array({{{"name", "Mix"}, {"mappings", Json::object()}}})));
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Mini"; }));
	window.step();
	REQUIRE(window.elements(".midi-control").size() == 2);
	const double before = window.box(".midi-control[control=\"Knob\"]").at("width").get<double>();
	REQUIRE(before > 0.0);
	const Json splitter = window.box("splitter[for=lower]");
	REQUIRE(splitter.at("height").get<int>() > 0);
	const ui::Point at{splitter.at("x").get<int>() + (splitter.at("width").get<int>() / 2),
		splitter.at("y").get<int>() + (splitter.at("height").get<int>() / 2)};
	window.app.ui().press(std::nullopt, {"", 0, at}, ui::MouseButton::Left);
	ui::Point to = at;
	for (int step = 1; step <= 8; ++step)
	{
		to = {at.x, at.y - (step * 4)};
		window.app.ui().move(std::nullopt, {"", 0, to});
		const Json controls = window.elements(".midi-control");
		REQUIRE(controls.size() == 2);
		for (const Json& control : controls)
			CHECK(control.at("box").at("width").get<double>() > 0.0);
	}
	window.app.ui().release(std::nullopt, {"", 0, to}, ui::MouseButton::Left);
	window.step();
	const double after = window.box(".midi-control[control=\"Knob\"]").at("width").get<double>();
	CHECK(after > before + 1.0);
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
		[&] { return window.text(".midi-last-hovered .midi-field-description").find("Knob") != std::string::npos; }));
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
	window.call("controllerSurface.create", {{"vendor", "Acme"}, {"model", "Editor"}, {"creator", "Me"}});
	REQUIRE(
		window.app.waitUntil([&] { return !window.elements(".midi-overview-item[surface=\"Acme/Editor\"]").empty(); }));
	window.click(".midi-overview-item[surface=\"Acme/Editor\"]");
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Editor"; }));
	window.click(".midi-remote-info-line [action=editSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-controller-editor"); }));
	window.click(".midi-controller-editor-types button[type=fader]");
	window.click(".midi-controller-editor-actions [action=addControl]");
	REQUIRE(window.app.waitUntil([&] { return !window.elements(".midi-controller-editor-control").empty(); }));
	window.step();
	window.click(".midi-controller-editor-control[control=\"Fader 1\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.hasClass(".midi-controller-editor-control[control=\"Fader 1\"]", "selected"); }));
	window.step();
	audit(".midi-controller-editor");
}

TEST_CASE("the Add MIDI Controller Surface dialog has no untranslated text in pseudo mode", "[ui]")
{
	Window window(true);
	window.open();
	window.click(".midi-remote-info-line [action=overview]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-remote-overview"); }));
	window.click(".midi-overview-actions [action=addSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible("#add-midi-controller-surface-dialog"); }));
	window.step();
	const Json found = window.app.ui().dom(std::nullopt, "#add-midi-controller-surface-dialog", 32).at("elements");
	REQUIRE(found.size() == 1);
	INFO(found.at(0).dump());
	CHECK(test::translatedTree(found.at(0)));
}

TEST_CASE("a MIDI Remote mapping asks for a hosted instrument's parameters when it reports them", "[ui]")
{
	Window window;
	window.open();
	const Json added = window.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const auto channel = added.at("channel").at("id").get<uint64_t>();
	const Json target = {{"type", "instrument"}, {"parameter", 0}};
	window.call("controllerSurface.define",
		surface("Mini", {control("Knob", "knob", "cc", 7, 0.0)},
			Json::array({{{"name", "Mix"},
				{"mappings",
					{{"Knob", {{"target", {{"type", "parameter"}, {"channel", 0}, {"target", target}}}}}}}}})));
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-control[control=\"Knob\"] .midi-control-function") == "Channel 1: Level"; }));
	window.step();
	const auto answered = [&window] { return window.app.appUi().binding().waiting() == 0; };
	REQUIRE(window.app.waitUntil(answered));                  // what the new track and the surface had the views ask
	const auto lists = std::make_shared<std::atomic<int>>(0); // the hook runs on the engine's thread
	window.app.engine().setCommandRanHook(
		[lists](const std::string& command)
		{
			if (command == "parameter.list")
				++*lists;
		});
	// A hosted instrument that loaded its parameters after the channel changed asks for their names again.
	window.app.engine().broadcast("instrument.parametersChanged", {{"channel", channel}, {"metadata", true}});
	REQUIRE(window.app.waitUntil([&] { return *lists > 0; }));
	// The Modulators panel asks for them too, as the destinations it offers: both requests are sent with the event,
	// and the engine may still have to answer the second one.
	REQUIRE(window.app.waitUntil(answered));
	REQUIRE(window.app.waitUntil(
		[&] { return window.text(".midi-control[control=\"Knob\"] .midi-control-function") == "Channel 1: Level"; }));
	*lists = 0;
	window.app.engine().broadcast(
		"instrument.parametersChanged", {{"channel", channel}, {"metadata", false}, {"values", Json::array()}});
	window.step(); // the views get the event, and would ask now
	REQUIRE(window.app.waitUntil(answered));
	CHECK(*lists == 0);
	window.app.engine().setCommandRanHook({});
}

TEST_CASE("the MIDI Controller Surface Editor adds, places, learns and edits controls", "[ui]")
{
	Window window;
	window.open();
	window.call("controllerSurface.create", {{"vendor", "Acme"}, {"model", "Pad"}, {"creator", "Me"}});
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Pad"; }));
	window.step();
	window.click(".midi-remote-info-line [action=editSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-controller-editor"); }));
	window.step();
	CHECK(!window.visible(".midi-surface-canvas"));
	CHECK_THAT(window.text(".midi-controller-editor-message"), ContainsSubstring("Placement Mode"));
	CHECK(window.elements(".midi-controller-editor-types button").size() == 12);
	CHECK(!window.visible(".midi-controller-editor-control"));

	// A fader is placed at a grid cell and added to the surface.
	window.click(".midi-controller-editor-types button[type=fader]");
	window.clickCell(2, 1);
	window.click(".midi-controller-editor-actions [action=addControl]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").size() == 1; }));
	Json state = window.call("controllerSurface.list").at("surfaces").at(0);
	const Json& fader = state.at("controls").at(0);
	CHECK(fader.at("name") == "Fader 1");
	CHECK(fader.at("type") == "fader");
	CHECK(fader.at("x") == 2.0);
	CHECK(fader.at("y") == 1.0);
	REQUIRE(window.app.waitUntil([&] { return window.elements(".midi-controller-editor-control").size() == 1; }));
	window.step();

	// Clicking a control edits it: the arrow keys move and resize it, and the properties change its message.
	window.click(".midi-controller-editor-control[control=\"Fader 1\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.hasClass(".midi-controller-editor-control[control=\"Fader 1\"]", "selected"); }));
	window.step();
	CHECK_THAT(window.text(".midi-controller-editor-message"), ContainsSubstring("Edit Mode"));
	// Two quick moves before the answer arrives both count.
	window.app.ui().key(std::nullopt, "Right");
	window.app.ui().key(std::nullopt, "Right");
	REQUIRE(window.app.waitUntil([&]
		{ return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").at(0).at("x") == 4.0; }));
	window.app.ui().key(std::nullopt, "Shift+Down");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").at(0).at("height") == 2.0;
		}));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json field = window.elements("#midi-prop-height");
			return field.size() == 1 && field.at(0).at("value") == "2";
		}));
	window.step();
	// Typing two digits one by one keeps the focus, and Enter commits one undo step.
	const auto number = [&]
	{
		return window.call("controllerSurface.list")
			.at("surfaces")
			.at(0)
			.at("controls")
			.at(0)
			.at("message")
			.at("number")
			.get<int>();
	};
	window.click("#midi-prop-number");
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().key(std::nullopt, "Backspace");
	window.step();
	for (const char digit : std::string("21"))
	{
		window.app.ui().text(std::nullopt, std::string(1, digit));
		window.step();
		CHECK(number() == 0); // nothing is written until Enter or leaving the field
	}
	CHECK(window.elements("#midi-prop-number").at(0).at("value") == "21");
	window.app.ui().key(std::nullopt, "Enter");
	window.step();
	REQUIRE(window.app.waitUntil([&] { return number() == 21; }));
	window.step();
	// An unchanged field that loses focus writes nothing.
	window.click("#midi-prop-number");
	window.app.ui().key(std::nullopt, "Enter");
	window.step();
	window.clickEnabled(".midi-remote-info-line [action=undoEdit]");
	REQUIRE(window.app.waitUntil([&] { return number() == 0; }));
	window.step();
	window.clickEnabled(".midi-remote-info-line [action=redoEdit]");
	REQUIRE(window.app.waitUntil([&] { return number() == 21; }));
	// The next list opens once the window shows the redone edit: its refresh would close an open one.
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json field = window.elements("#midi-prop-number");
			return field.size() == 1 && field.at(0).at("value") == "21";
		}));
	window.step();
	window.pick("#midi-prop-valueMode", "relativeSignedBit");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.call("controllerSurface.list")
					   .at("surfaces")
					   .at(0)
					   .at("controls")
					   .at(0)
					   .at("message")
					   .at("valueMode") == "relativeSignedBit";
		}));
	window.step();
	window.click("#midi-prop-transmit");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").at(0).at("transmit") ==
				false;
		}));
	window.step();

	// MIDI Monitor learns the control's message from the surface's input.
	window.click("#midi-prop-learn");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("learn") == "Fader 1"; }));
	window.call("controllerSurface.remoteInput",
		{{"surface", "Acme/Pad"}, {"events", Json::array({message(0x90, 4, 40, 100)})}});
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.call("controllerSurface.list")
					   .at("surfaces")
					   .at(0)
					   .at("controls")
					   .at(0)
					   .at("message")
					   .at("status") == "note";
		}));
	state = window.call("controllerSurface.list").at("surfaces").at(0);
	CHECK(state.at("controls").at(0).at("message").at("channel") == 4);
	CHECK(state.at("controls").at(0).at("message").at("number") == 40);
	window.step();

	// An X/Y pad adds its two controls in one undo step.
	window.click(".midi-controller-editor-types button[type=xyPad]");
	window.clickCell(0, 0);
	window.click(".midi-controller-editor-actions [action=addControl]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").size() == 3; }));
	state = window.call("controllerSurface.list").at("surfaces").at(0);
	CHECK(state.at("controls").at(1).at("name") == "XY Pad X 1");
	CHECK(state.at("controls").at(2).at("name") == "XY Pad Y 1");
	REQUIRE(window.app.waitUntil([&] { return window.elements(".midi-controller-editor-control").size() == 3; }));
	window.step();
	window.clickEnabled(".midi-remote-info-line [action=undoEdit]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").size() == 1; }));
	window.step();

	// Remove from Surface removes the selected control, and undo brings it back.
	window.click(".midi-controller-editor-control[control=\"Fader 1\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.hasClass(".midi-controller-editor-control[control=\"Fader 1\"]", "selected"); }));
	window.click(".midi-controller-editor-actions [action=removeControl]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").empty(); }));
	window.step();
	window.clickEnabled(".midi-remote-info-line [action=undoEdit]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").size() == 1; }));
	window.step();

	// Leaving the editor shows the surface again.
	window.click(".midi-remote-info-line [action=closeEditor]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-surface-canvas"); }));
	CHECK(!window.visible(".midi-controller-editor"));
}

TEST_CASE("the Add MIDI Controller Surface dialog creates a surface and opens the surface editor", "[ui]")
{
	Window window;
	window.open();
	window.click(".midi-remote-info-line [action=overview]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-remote-overview"); }));
	window.click(".midi-overview-actions [action=addSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible("#add-midi-controller-surface-dialog"); }));
	window.step();
	const auto typeInto = [&](const std::string& selector, const std::string& value)
	{
		window.click(selector);
		window.app.ui().key(std::nullopt, "Mod+A");
		window.app.ui().text(std::nullopt, value);
		window.step();
	};
	// Special characters are refused and the message stays in the dialog.
	typeInto("#add-surface-vendor", "Acme!");
	typeInto("#add-surface-model", "Pad");
	typeInto("#add-surface-creator", "Tester");
	window.click("#add-surface-create");
	REQUIRE(window.app.waitUntil([&] { return !window.text("#add-surface-error").empty(); }));
	CHECK(window.visible("#add-midi-controller-surface-dialog"));
	CHECK(window.call("controllerSurface.list").at("surfaces").empty());
	typeInto("#add-surface-vendor", "Acme");
	window.click("#add-surface-create");
	REQUIRE(window.app.waitUntil([&] { return window.call("controllerSurface.list").at("surfaces").size() == 1; }));
	REQUIRE(window.app.waitUntil([&] { return !window.visible("#add-midi-controller-surface-dialog"); }));
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-controller-editor"); }));
	const Json created = window.call("controllerSurface.list").at("surfaces").at(0);
	CHECK(created.at("surface") == "Acme/Pad");
	CHECK(created.at("creator") == "Tester");
	CHECK(created.at("editor") == true);
	CHECK(window.text(".midi-controller-name") == "Acme/Pad");
	const std::filesystem::path script = window.app.engine().settingsDirectory() / "controllers" / "Acme Pad.lua";
	CHECK(std::filesystem::exists(script));
}

TEST_CASE(
	"the MIDI Controller Surface Editor changes a lamp's shape, a message's width and shows the channel from 1", "[ui]")
{
	Window window;
	window.open();
	window.call("controllerSurface.create", {{"vendor", "Acme"}, {"model", "Props"}});
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Props"; }));
	window.click(".midi-remote-info-line [action=editSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-controller-editor"); }));
	window.step();

	// A lamp's shape can be changed, and the control shows it.
	window.click(".midi-controller-editor-types button[type=lamp]");
	window.clickCell(0, 0);
	window.click(".midi-controller-editor-actions [action=addControl]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").size() == 1; }));
	REQUIRE(window.app.waitUntil([&] { return window.elements(".midi-controller-editor-control").size() == 1; }));
	window.step();
	window.click(".midi-controller-editor-control[control=\"Lamp 1\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.hasClass(".midi-controller-editor-control[control=\"Lamp 1\"]", "selected"); }));
	window.pick("#midi-prop-shape", "circular");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").at(0).at("shape") ==
				"circular";
		}));
	REQUIRE(window.app.waitUntil(
		[&] { return window.hasClass(".midi-controller-editor-control[control=\"Lamp 1\"]", "shape-circular"); }));
	window.step();

	// A 14-bit message gets the full 14-bit range, and a channel shows from 1 to 16.
	window.click(".midi-controller-editor-types button[type=fader]");
	window.clickCell(1, 0);
	window.click(".midi-controller-editor-actions [action=addControl]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").size() == 2; }));
	REQUIRE(window.app.waitUntil([&] { return window.elements(".midi-controller-editor-control").size() == 2; }));
	window.step();
	window.click(".midi-controller-editor-control[control=\"Fader 1\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.hasClass(".midi-controller-editor-control[control=\"Fader 1\"]", "selected"); }));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.elements("#midi-prop-channel").size() == 1 &&
				window.elements("#midi-prop-channel").at(0).at("value") == "1";
		}));
	window.pick("#midi-prop-message", "pitchBend");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json message =
				window.call("controllerSurface.list").at("surfaces").at(0).at("controls").at(1).at("message");
			return message.at("status") == "pitchBend" && message.at("maximum") == 16383;
		}));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.elements("#midi-prop-maximum").size() == 1 &&
				window.elements("#midi-prop-maximum").at(0).at("value") == "16383";
		}));
	window.pick("#midi-prop-message", "cc");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json message =
				window.call("controllerSurface.list").at("surfaces").at(0).at("controls").at(1).at("message");
			return message.at("status") == "cc" && message.at("maximum") == 127;
		}));
	window.pick("#midi-prop-resolution", "cc14");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json message =
				window.call("controllerSurface.list").at("surfaces").at(0).at("controls").at(1).at("message");
			return message.at("status") == "cc14" && message.at("maximum") == 16383;
		}));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.elements("#midi-prop-resolution").size() == 1 &&
				window.elements("#midi-prop-resolution").at(0).at("value") == "cc14" &&
				window.elements("#midi-prop-maximum").at(0).at("value") == "16383";
		}));
	window.click("#midi-prop-channel");
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().text(std::nullopt, "16");
	window.app.ui().key(std::nullopt, "Enter");
	window.step();
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.call("controllerSurface.list")
					   .at("surfaces")
					   .at(0)
					   .at("controls")
					   .at(1)
					   .at("message")
					   .at("channel") == 15;
		}));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.elements("#midi-prop-channel").size() == 1 &&
				window.elements("#midi-prop-channel").at(0).at("value") == "16";
		}));
}

TEST_CASE(
	"the MIDI Controller Surface Editor shows a property's real value again when a typed value changes nothing", "[ui]")
{
	Window window;
	window.open();
	window.call("controllerSurface.create", {{"vendor", "Acme"}, {"model", "Typed"}});
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Typed"; }));
	window.click(".midi-remote-info-line [action=editSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-controller-editor"); }));
	window.step();
	window.click(".midi-controller-editor-types button[type=fader]");
	window.clickCell(0, 0);
	window.click(".midi-controller-editor-actions [action=addControl]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").size() == 1; }));
	REQUIRE(window.app.waitUntil([&] { return window.elements(".midi-controller-editor-control").size() == 1; }));
	window.step();
	window.click(".midi-controller-editor-control[control=\"Fader 1\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.hasClass(".midi-controller-editor-control[control=\"Fader 1\"]", "selected"); }));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.elements("#midi-prop-number").size() == 1 &&
				window.elements("#midi-prop-number").at(0).at("value") == "0";
		}));
	// Letters in a number field change nothing: the field shows the real value again.
	window.click("#midi-prop-number");
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().text(std::nullopt, "abc");
	window.app.ui().key(std::nullopt, "Enter");
	window.step();
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.elements("#midi-prop-number").size() == 1 &&
				window.elements("#midi-prop-number").at(0).at("value") == "0";
		}));
	// A channel beyond 16 while the channel is 16 changes nothing: the field shows 16 again.
	window.click("#midi-prop-channel");
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().key(std::nullopt, "Backspace");
	window.app.ui().text(std::nullopt, "16");
	window.app.ui().key(std::nullopt, "Enter");
	window.step();
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.call("controllerSurface.list")
					   .at("surfaces")
					   .at(0)
					   .at("controls")
					   .at(0)
					   .at("message")
					   .at("channel") == 15;
		}));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.elements("#midi-prop-channel").size() == 1 &&
				window.elements("#midi-prop-channel").at(0).at("value") == "16";
		}));
	window.step();
	window.click("#midi-prop-channel");
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().key(std::nullopt, "Backspace");
	window.app.ui().text(std::nullopt, "99");
	window.app.ui().key(std::nullopt, "Enter");
	window.step();
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.elements("#midi-prop-channel").size() == 1 &&
				window.elements("#midi-prop-channel").at(0).at("value") == "16";
		}));
}

TEST_CASE("the MIDI Controller Surface Editor keeps the focus when a property field is left without a change", "[ui]")
{
	Window window;
	window.open();
	window.call("controllerSurface.create", {{"vendor", "Acme"}, {"model", "Focus"}});
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Focus"; }));
	window.click(".midi-remote-info-line [action=editSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-controller-editor"); }));
	window.step();
	window.click(".midi-controller-editor-types button[type=fader]");
	window.clickCell(0, 0);
	window.click(".midi-controller-editor-actions [action=addControl]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").size() == 1; }));
	REQUIRE(window.app.waitUntil([&] { return window.elements(".midi-controller-editor-control").size() == 1; }));
	window.step();
	window.click(".midi-controller-editor-control[control=\"Fader 1\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.hasClass(".midi-controller-editor-control[control=\"Fader 1\"]", "selected"); }));
	REQUIRE(window.app.waitUntil([&] { return window.elements("#midi-prop-x").size() == 1; }));
	const auto control = [&]
	{ return window.call("controllerSurface.list").at("surfaces").at(0).at("controls").at(0); };
	const auto field = [&](const char* id)
	{
		const Json found = window.elements(id);
		return found.size() == 1 ? found.at(0).at("value").get<std::string>() : std::string();
	};

	// A click from one unchanged text field into the next gives the next field the focus, and typing reaches it.
	window.click("#midi-prop-x");
	window.click("#midi-prop-y");
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().text(std::nullopt, "3");
	window.app.ui().key(std::nullopt, "Enter");
	window.step();
	REQUIRE(window.app.waitUntil([&] { return control().at("y") == 3.0; }));
	REQUIRE(window.app.waitUntil([&] { return field("#midi-prop-y") == "3"; }));
	CHECK(field("#midi-prop-x") == "0");
	window.step();

	// The same with Tab.
	window.click("#midi-prop-x");
	window.app.ui().key(std::nullopt, "Tab");
	window.step();
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().text(std::nullopt, "4");
	window.app.ui().key(std::nullopt, "Enter");
	window.step();
	REQUIRE(window.app.waitUntil([&] { return control().at("y") == 4.0; }));
	REQUIRE(window.app.waitUntil([&] { return field("#midi-prop-y") == "4"; }));
	CHECK(field("#midi-prop-x") == "0");
	window.step();

	// MIDI Monitor starts learning on the first click after a text field.
	window.click("#midi-prop-x");
	window.click("#midi-prop-learn");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("learn") == "Fader 1"; }));
	window.step();
	window.click("#midi-prop-learn");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("learn").is_null(); }));
	window.step();

	// Transmit toggles on the first click after a text field.
	window.click("#midi-prop-x");
	window.click("#midi-prop-transmit");
	REQUIRE(window.app.waitUntil([&] { return control().at("transmit") == false; }));
}

TEST_CASE("MIDI Learn ends when the editor closes, another control or surface is chosen, the overview opens or the "
		  "button is clicked again",
	"[ui]")
{
	Window window;
	window.open();
	window.call("controllerSurface.create", {{"vendor", "Acme"}, {"model", "Learn"}});
	window.call("controllerSurface.create", {{"vendor", "Acme"}, {"model", "Other"}});
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Learn"; }));
	window.call("controllerSurface.addControl",
		{{"surface", "Acme/Learn"},
			{"controls",
				Json::array({placedControl("Knob 1", "knob", "cc", 1, 0, 0, 1, 1),
					placedControl("Knob 2", "knob", "cc", 2, 1, 0, 1, 1)})}});
	window.click(".midi-remote-info-line [action=editSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-controller-editor"); }));
	REQUIRE(window.app.waitUntil([&] { return window.elements(".midi-controller-editor-control").size() == 2; }));
	window.step();
	const auto learn = [&] { return window.call("controllerSurface.list").at("surfaces").at(0).at("learn"); };
	const auto message = [&] { return window.text(".midi-controller-editor-message"); };
	const auto armed = [&]
	{ REQUIRE(window.app.waitUntil([&] { return message().find("Waiting") != std::string::npos; })); };
	const auto disarmed = [&]
	{
		REQUIRE(
			window.app.waitUntil([&] { return !message().empty() && message().find("Waiting") == std::string::npos; }));
	};

	// A second click on the placement button cancels the learn.
	window.click(".midi-controller-editor-types button[type=fader]");
	window.click(".midi-controller-editor-actions [action=learnPlace]");
	REQUIRE(window.app.waitUntil([&] { return learn() == "Fader 1"; }));
	armed();
	window.click(".midi-controller-editor-actions [action=learnPlace]");
	REQUIRE(window.app.waitUntil([&] { return learn().is_null(); }));
	disarmed();

	// A second click on MIDI Monitor cancels it too.
	window.click(".midi-controller-editor-control[control=\"Knob 1\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.hasClass(".midi-controller-editor-control[control=\"Knob 1\"]", "selected"); }));
	window.click("#midi-prop-learn");
	REQUIRE(window.app.waitUntil([&] { return learn() == "Knob 1"; }));
	armed();
	window.click("#midi-prop-learn");
	REQUIRE(window.app.waitUntil([&] { return learn().is_null(); }));
	disarmed();

	// Choosing another control ends the learn.
	window.click("#midi-prop-learn");
	REQUIRE(window.app.waitUntil([&] { return learn() == "Knob 1"; }));
	armed();
	window.click(".midi-controller-editor-control[control=\"Knob 2\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.hasClass(".midi-controller-editor-control[control=\"Knob 2\"]", "selected"); }));
	REQUIRE(window.app.waitUntil([&] { return learn().is_null(); }));
	disarmed();

	// Closing the editor ends the learn.
	window.click("#midi-prop-learn");
	REQUIRE(window.app.waitUntil([&] { return learn() == "Knob 2"; }));
	armed();
	window.click(".midi-remote-info-line [action=closeEditor]");
	REQUIRE(window.app.waitUntil([&] { return !window.visible(".midi-controller-editor"); }));
	REQUIRE(window.app.waitUntil([&] { return learn().is_null(); }));
	window.step();

	// Opening the overview ends the learn.
	window.click(".midi-remote-info-line [action=editSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-controller-editor"); }));
	REQUIRE(window.app.waitUntil([&] { return window.elements(".midi-controller-editor-control").size() == 2; }));
	window.step();
	window.click(".midi-controller-editor-control[control=\"Knob 1\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.hasClass(".midi-controller-editor-control[control=\"Knob 1\"]", "selected"); }));
	window.click("#midi-prop-learn");
	REQUIRE(window.app.waitUntil([&] { return learn() == "Knob 1"; }));
	armed();
	window.click(".midi-remote-info-line [action=overview]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-remote-overview"); }));
	REQUIRE(window.app.waitUntil([&] { return learn().is_null(); }));
	window.step();

	// Choosing another surface ends the learn.
	window.click(".midi-overview-item[surface=\"Acme/Learn\"]");
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Learn"; }));
	window.click(".midi-remote-info-line [action=editSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-controller-editor"); }));
	window.click(".midi-controller-editor-control[control=\"Knob 1\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return window.hasClass(".midi-controller-editor-control[control=\"Knob 1\"]", "selected"); }));
	window.click("#midi-prop-learn");
	REQUIRE(window.app.waitUntil([&] { return learn() == "Knob 1"; }));
	armed();
	window.click(".midi-remote-info-line [action=nextController]");
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Other"; }));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json surfaces = window.call("controllerSurface.list").at("surfaces");
			return std::all_of(surfaces.begin(), surfaces.end(),
				[](const Json& each) { return each.at("surface") != "Acme/Learn" || each.at("learn").is_null(); });
		}));
}

TEST_CASE("the controllers overview stays open while there is no surface", "[ui]")
{
	Window window;
	window.open();
	window.click(".midi-remote-info-line [action=overview]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-remote-overview"); }));
	window.app.engine().broadcast("controllerSurface.changed", {{"surface", nullptr}});
	for (int frame = 0; frame < 5; ++frame)
		window.step();
	CHECK(window.visible(".midi-remote-overview"));
	CHECK(window.visible(".midi-overview-actions [action=addSurface]"));
}

TEST_CASE("a control at a large place draws the surface editor grid without a cell element per place", "[ui]")
{
	Window window;
	window.open();
	window.call("controllerSurface.create", {{"vendor", "Acme"}, {"model", "Big"}});
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Big"; }));
	window.click(".midi-remote-info-line [action=editSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-controller-editor"); }));
	window.call("controllerSurface.addControl",
		{{"surface", "Acme/Big"},
			{"control",
				{{"name", "Far"}, {"type", "knob"}, {"x", 1000.0}, {"y", 1000.0}, {"width", 1.0}, {"height", 1.0}}}});
	REQUIRE(window.app.waitUntil([&] { return window.elements(".midi-controller-editor-control").size() == 1; }));
	window.step();
	CHECK(window.elements(".midi-controller-editor-cell").empty());
	CHECK(window.elements(".midi-controller-editor-grid *").size() < 10);
	CHECK(window.box(".midi-controller-editor-grid").at("width").get<double>() > 1000.0);
}

TEST_CASE("the Add MIDI Controller Surface dialog shows an import error and closes on success", "[ui]")
{
	const test::TempDir dir;
	const std::filesystem::path script = dir.path() / "Acme Pad.lua";
	std::ofstream(script, std::ios::binary)
		<< "gnubase.controllerSurface.define{vendor = \"Acme\", model = \"Pad\", controls = {}}\n";
	Window window;
	window.open();
	window.click(".midi-remote-info-line [action=overview]");
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-remote-overview"); }));
	window.click(".midi-overview-actions [action=addSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible("#add-midi-controller-surface-dialog"); }));
	window.step();

	// A successful import closes the dialog.
	window.click("#add-surface-import");
	REQUIRE(window.app.waitUntil([&] { return window.app.shell().fileDialogs().size() == 1; }));
	REQUIRE(window.app.shell().answerFileDialog(window.app.shell().fileDialogs().begin()->first, {script}));
	REQUIRE(window.app.waitUntil([&] { return !window.visible("#add-midi-controller-surface-dialog"); }));
	CHECK(std::filesystem::exists(window.app.engine().settingsDirectory() / "controllers" / "Acme Pad.lua"));

	// Importing it again fails and says why in the dialog, which stays open.
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-overview-actions [action=addSurface]"); }));
	window.click(".midi-overview-actions [action=addSurface]");
	REQUIRE(window.app.waitUntil([&] { return window.visible("#add-midi-controller-surface-dialog"); }));
	window.step();
	window.click("#add-surface-import");
	REQUIRE(window.app.waitUntil([&] { return window.app.shell().fileDialogs().size() == 1; }));
	REQUIRE(window.app.shell().answerFileDialog(window.app.shell().fileDialogs().begin()->first, {script}));
	REQUIRE(window.app.waitUntil([&] { return !window.text("#add-surface-error").empty(); }));
	CHECK_THAT(window.text("#add-surface-error"), ContainsSubstring("already"));
	CHECK(window.visible("#add-midi-controller-surface-dialog"));
}

TEST_CASE("ui.midiRemoteEditSurface shows the tab when another tab hides it", "[ui]")
{
	Window window;
	window.open();
	window.call("controllerSurface.create", {{"vendor", "Acme"}, {"model", "Tab"}});
	REQUIRE(window.app.waitUntil([&] { return window.text(".midi-controller-name") == "Acme/Tab"; }));
	window.app.appUi().docking().open("mixer");
	REQUIRE(window.app.waitUntil([&] { return !window.app.appUi().docking().showing("midiRemote"); }));
	window.step();
	CHECK(
		!window.app.lua().run("gnubase.ui.midiRemoteEditSurface{surface = \"Acme/Tab\"}", "edit surface").has_value());
	REQUIRE(window.app.waitUntil([&] { return window.app.appUi().docking().showing("midiRemote"); }));
	REQUIRE(window.app.waitUntil([&] { return window.visible(".midi-controller-editor"); }));
}
