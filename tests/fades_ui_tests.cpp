// SPDX-License-Identifier: GPL-3.0-or-later
// The fade dialogs (#138, docs/features/fades.md) in the app's UI, driven with ui::Automation as MCP's UI tools drive
// them: the Auto Fades dialog of the project and of a track, the crossfade editor and the fade dialog. Fade handles and
// the Fades menu's commands are in tests/eventediting_tests.cpp, the commands themselves in tests/fade_tests.cpp.
#include "uiapp.h"

#include "engine/audio/fades.h"
#include "engine/engine.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <locale>
#include <optional>
#include <sstream>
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

	bool open(test::UiApp& app, const std::string& selector)
	{
		return !elements(app, selector).empty();
	}

	Json element(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		INFO(selector);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	bool checked(test::UiApp& app, const std::string& selector)
	{
		return element(app, selector).value("attributes", Json::object()).contains("checked");
	}

	Json attributes(test::UiApp& app, const std::string& selector)
	{
		return element(app, selector).value("attributes", Json::object());
	}

	bool disabled(test::UiApp& app, const std::string& selector)
	{
		return attributes(app, selector).contains("disabled");
	}

	void click(test::UiApp& app, const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	void type(test::UiApp& app, const std::string& selector, const std::string& text)
	{
		click(app, selector);
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
	}

	// Opens a drop-down list, moves the selection that many options down with the arrow keys, and closes it.
	void choose(test::UiApp& app, const std::string& select, int down)
	{
		click(app, select);
		for (int i = 0; i < down; ++i)
			app.ui().key(std::nullopt, "Down");
		click(app, select);
	}

	// As choose, upwards.
	void chooseUp(test::UiApp& app, const std::string& select, int up)
	{
		click(app, select);
		for (int i = 0; i < up; ++i)
			app.ui().key(std::nullopt, "Up");
		click(app, select);
	}

	void run(test::UiApp& app, const std::string& command, const std::string& dialog)
	{
		app.keys().run(command, Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app, &dialog] { return open(app, dialog); }));
		app.shell().step(std::chrono::milliseconds(0));
	}

	void closes(test::UiApp& app, const std::string& dialog)
	{
		CHECK(app.waitUntil([&app, &dialog] { return !open(app, dialog); }));
	}

	uint64_t addEvent(test::UiApp& app, uint64_t track, const Json& clip, int64_t position)
	{
		return app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", position}, {"length", 48000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	}

	// Two overlapping audio events on a linear audio track, from 0 to 1 second and from 0.75 to 1.75 seconds, of a
	// one minute 48 kHz clip.
	struct Events
	{
		explicit Events(test::UiApp& app)
			: track(app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}})
					  .at("track")
					  .at("id")
					  .get<uint64_t>())
		{
			const Json media =
				app.call(
					   "media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 2880000}})
					.at("media");
			const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
			first = addEvent(app, track, clip, 0);
			second = addEvent(app, track, clip, 36000);
		}

		uint64_t track = 0;
		uint64_t first = 0;
		uint64_t second = 0;
	};

	// An audio event as project.get has it.
	Json eventOf(test::UiApp& app, uint64_t id)
	{
		const Json project = app.call("project.get");
		for (const Json& found : project.at("audioEvents"))
			if (found.at("id") == id)
				return found;
		return {};
	}

	// A point in a fade display, from 0 to 1 across it left to right and bottom to top.
	ui::Target pointIn(test::UiApp& app, const std::string& selector, double x, double y)
	{
		const Json box = element(app, selector).at("box");
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(box.at("x").get<double>() + (x * box.at("width").get<double>()))),
				static_cast<int>(
					std::lround(box.at("y").get<double>() + ((1.0 - y) * box.at("height").get<double>())))}};
	}

	bool near(const Json& point, double position, double gain)
	{
		return std::abs(point.at("position").get<double>() - position) < 0.02 &&
			std::abs(point.at("gain").get<double>() - gain) < 0.02;
	}

	// The points a fade display shows, from its points attribute.
	Json shownPoints(test::UiApp& app, const std::string& selector)
	{
		std::istringstream in(
			element(app, selector).value("attributes", Json::object()).value("points", std::string()));
		in.imbue(std::locale::classic());
		Json points = Json::array();
		double position = 0.0;
		double gain = 0.0;
		char colon = 0;
		while (in >> position >> colon >> gain)
			points.push_back({{"position", position}, {"gain", gain}});
		return points;
	}

	// The parameters of every command of that name in the engine's command log, in order.
	Json commands(test::UiApp& app, const std::string& name)
	{
		Json found = Json::array();
		const Json log = app.call("engine.commandLog").at("commands");
		for (const Json& entry : log)
			if (entry.at("command") == name)
				found.push_back(entry.at("parameters"));
		return found;
	}

	// An element of the main window's documents, for what the DOM tools don't show.
	Rml::Element* rmlElement(test::UiApp& app, const std::string& selector)
	{
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (Rml::Element* found = context.GetDocument(i)->QuerySelector(selector))
				return found;
		return nullptr;
	}

	const ui::Curve* curveOf(test::UiApp& app, const std::string& selector)
	{
		return dynamic_cast<const ui::Curve*>(rmlElement(app, selector));
	}

	// A curve's value at a position, from its points when there is one there.
	std::optional<double> curveValue(const ui::Curve* curve, double position)
	{
		if (curve == nullptr)
			return std::nullopt;
		for (const ui::CurvePoint& point : curve->points())
			if (std::abs(point.position - position) < 1e-9)
				return point.value;
		return std::nullopt;
	}
}

TEST_CASE("the auto fades dialog sets the project's auto fades, and a track's own or the project's", "[ui]")
{
	test::UiApp app({900, 700});
	app.appUi().showProject();
	const Events events(app);

	run(app, "project.autoFades", "#auto-fades");
	CHECK(element(app, "#auto-fades-title").value("text", std::string()) == "Auto Fades: Project");
	CHECK(element(app, "#auto-fades-length").at("value") == "10.0");
	click(app, "#auto-fades-in");
	type(app, "#auto-fades-length", "20");
	choose(app, "#auto-fades-crossfade-mode", 1); // equal power
	click(app, "#auto-fades-ok");
	closes(app, "#auto-fades");
	const Json settings = app.call("project.get").at("autoFades");
	CHECK(settings.at("fadeIn") == true);
	CHECK(settings.at("fadeOut") == false);
	CHECK(settings.at("length") == 20.0);
	CHECK(settings.at("crossfadeMode") == "equalPower");

	// A length the engine refuses keeps the dialog open with its message.
	run(app, "project.autoFades", "#auto-fades");
	type(app, "#auto-fades-length", "900");
	click(app, "#auto-fades-ok");
	CHECK(open(app, "#auto-fades"));
	CHECK_THAT(
		element(app, "#auto-fades-message").value("text", std::string()), Catch::Matchers::ContainsSubstring("500"));
	click(app, "#auto-fades-cancel");
	closes(app, "#auto-fades");

	// The selected track: its own settings once Use Project Settings is off, the project's again once it is on.
	app.appUi().trackList()->select({events.track});
	run(app, "track.autoFades", "#auto-fades");
	CHECK(checked(app, "#auto-fades-project"));
	click(app, "#auto-fades-project");
	click(app, "#auto-fades-out");
	click(app, "#auto-fades-ok");
	closes(app, "#auto-fades");
	const Json track = app.call("project.get").at("tracks")[0];
	REQUIRE(track.at("autoFades").is_object());
	CHECK(track.at("autoFades").at("fadeOut") == true);
	CHECK(track.at("autoFades").at("fadeIn") == true); // from the project's
	run(app, "track.autoFades", "#auto-fades");
	CHECK(!checked(app, "#auto-fades-project"));
	click(app, "#auto-fades-project");
	click(app, "#auto-fades-ok");
	closes(app, "#auto-fades");
	CHECK(app.call("project.get").at("tracks")[0].at("autoFades").is_null());

	// Only audio tracks have auto fades: a MIDI track selected above the audio track doesn't count, and with only the
	// MIDI track selected the command can't run.
	const auto midi = app.call("track.add", {{"type", "midi"}, {"index", 0}}).at("track").at("id").get<uint64_t>();
	const auto selects = [&app](const std::vector<uint64_t>& tracks)
	{
		return app.waitUntil(
			[&app, &tracks]
			{
				app.appUi().trackList()->select(tracks);
				return app.appUi().trackList()->selection() == tracks;
			});
	};
	REQUIRE(selects({midi, events.track}));
	run(app, "track.autoFades", "#auto-fades");
	const Json tracks = app.call("project.get").at("tracks");
	const auto audio = std::find_if(
		tracks.begin(), tracks.end(), [&events](const Json& track) { return track.at("id") == events.track; });
	REQUIRE(audio != tracks.end());
	CHECK(element(app, "#auto-fades-title").value("text", std::string()) ==
		"Auto Fades: " + audio->at("name").get<std::string>());
	click(app, "#auto-fades-cancel");
	closes(app, "#auto-fades");
	REQUIRE(selects({midi}));
	CHECK_FALSE(app.keys().canRun("track.autoFades", app.main(), nullptr));
}

TEST_CASE("Crossfade crossfades the selected events, then opens the crossfade editor for them", "[ui]")
{
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	display.select({events.first, events.second});
	app.keys().run("audio.crossfade", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app, &events] { return eventOf(app, events.second).at("crossfade").is_object(); }));
	CHECK(eventOf(app, events.second).at("crossfade").at("from") == events.first);

	// Now the editor: the crossfade over the whole overlap of 250 ms.
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	run(app, "audio.crossfade", "#crossfade-editor");
	CHECK(element(app, "#crossfade-mode").at("value") == "equalGain");
	CHECK(element(app, "#crossfade-in-length").at("value") == "250.0");
	choose(app, "#crossfade-mode", 2);      // custom
	choose(app, "#crossfade-out-shape", 3); // S-curve
	type(app, "#crossfade-in-length", "100");
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	const Json crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("mode") == "custom");
	CHECK(crossfade.at("outShape") == "sCurve");
	CHECK(crossfade.at("length") == 4800);
	CHECK(crossfade.at("outLength") == 0);

	// OK without edits leaves the lengths as they were, not rounded to the 0.1 ms shown.
	app.call("crossfade.set", {{"from", events.first}, {"to", events.second}, {"length", 4801}});
	REQUIRE(app.waitUntil(
		[&display] { return display.project().at("audioEvents").at(1).at("crossfade").at("length") == 4801; }));
	run(app, "audio.crossfade", "#crossfade-editor");
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	CHECK(eventOf(app, events.second).at("crossfade").at("length") == 4801);
	CHECK(eventOf(app, events.second).at("crossfade").at("outLength") == 0);

	// A double click in the crossfade's zone, at 0.875 seconds on the track's lane, opens it too; Remove removes the
	// crossfade.
	app.setDpRatio(1.0F);
	app.shell().step(std::chrono::milliseconds(0));
	Rml::Element& area = display.eventArea();
	const double x = area.GetAbsoluteLeft() + ((0.875 - display.view().start) / display.view().scale);
	const double y = area.GetAbsoluteTop() + 20.0;
	app.ui().click(
		std::nullopt, {"", 0, ui::Point{static_cast<int>(x), static_cast<int>(y)}}, ui::MouseButton::Left, 2, {});
	REQUIRE(app.waitUntil([&app] { return open(app, "#crossfade-editor"); }));
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#crossfade-remove");
	closes(app, "#crossfade-editor");
	CHECK(eventOf(app, events.second).at("crossfade").is_null());
}

TEST_CASE("Crossfade opens the editor only for a crossfade that plays between selected events", "[ui]")
{
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	// A third event from 1.5 to 2.5 seconds; the first two crossfade.
	const uint64_t third = addEvent(app, events.track, eventOf(app, events.first).at("clip"), 72000);
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(app.waitUntil(
		[&display]
		{
			return display.project().at("audioEvents").size() == 3 &&
				display.project().at("audioEvents").at(1).at("crossfade").is_object();
		}));

	// The second and the third: the crossfade from the first one doesn't open, they crossfade.
	display.select({events.second, third});
	app.keys().run("audio.crossfade", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app, third] { return eventOf(app, third).at("crossfade").is_object(); }));
	CHECK(eventOf(app, third).at("crossfade").at("from") == events.second);
	CHECK_FALSE(open(app, "#crossfade-editor"));
	// The first event alone: it has one crossfade, which opens (reference manual p. 389).
	display.select({events.first});
	run(app, "audio.crossfade", "#crossfade-editor");
	click(app, "#crossfade-cancel");
	closes(app, "#crossfade-editor");

	// A crossfade that rests, as the events no longer overlap, doesn't open either.
	app.call("event.move", {{"events", {third}}, {"delta", 48000}});
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").at(2).at("position") == 120000; }));
	REQUIRE(eventOf(app, third).at("crossfade").is_object());
	display.select({events.second, third});
	app.keys().run("audio.crossfadeEditor", Json::object(), app.main(), nullptr);
	app.call("project.get");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(open(app, "#crossfade-editor"));
}

TEST_CASE(
	"the fade dialog shows the selected event's fades and gives them to its group in a folded folder (#2908)", "[ui]")
{
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	const auto track =
		app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const uint64_t shown = addEvent(app, track, eventOf(app, events.first).at("clip"), 0);
	const auto folder =
		app.call("track.add", {{"type", "folder"}, {"tracks", {events.track}}}).at("track").at("id").get<uint64_t>();
	app.call("event.group", {{"events", {events.first, shown}}});
	app.call("audioEvent.setFades", {{"event", events.first}, {"fadeIn", {{"length", 4800}}}});
	app.call("audioEvent.setFades", {{"event", shown}, {"fadeIn", {{"length", 9600}}}});
	const std::string toggle = "#track-list listitem[value=\"" + std::to_string(folder) + "\"] .tree-toggle";
	REQUIRE(app.waitUntil([&] { return open(app, toggle); }));
	click(app, toggle);
	display.select({shown});
	REQUIRE(app.waitUntil(
		[&]
		{
			display.select({shown});
			return display.selection() == std::vector<uint64_t>{shown};
		}));
	run(app, "audio.fadeEditor", "#fade-editor");
	CHECK(element(app, "#fade-in-length").at("value") == "200.0"); // not the hidden one's, whose id is lower
	click(app, "#fade-apply-length");
	click(app, "#fade-editor-ok");
	closes(app, "#fade-editor");
	CHECK(app.waitUntil([&] { return eventOf(app, events.first).at("fadeIn").at("length") == 9600; }));
	CHECK(eventOf(app, events.second).at("fadeIn").at("length") == 0);
}

TEST_CASE("the fade dialog gives every selected event the fades it shows, as one undo step", "[ui]")
{
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	app.call("audioEvent.setFades", {{"event", events.first}, {"fadeIn", {{"length", 2401}, {"shape", "sCurve"}}}});
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	display.select({events.first, events.second});
	run(app, "audio.fadeEditor", "#fade-editor");
	CHECK(element(app, "#fade-in-shape").at("value") == "sCurve");
	CHECK(element(app, "#fade-in-length").at("value") == "50.0");
	// Apply Length is off at first (reference manual p. 386): OK gives them the curves only.
	CHECK_FALSE(checked(app, "#fade-apply-length"));
	type(app, "#fade-out-length", "125");
	click(app, "#fade-editor-ok");
	closes(app, "#fade-editor");
	CHECK(eventOf(app, events.first).at("fadeIn") == Json{{"length", 2401}, {"shape", "sCurve"}});
	CHECK(eventOf(app, events.second).at("fadeIn") == Json{{"length", 0}, {"shape", "sCurve"}});
	CHECK(eventOf(app, events.second).at("fadeOut").at("length") == 0);

	// With it, the lengths too: the one typed, and the one left as shown exactly as it was, not rounded to 0.1 ms.
	run(app, "audio.fadeEditor", "#fade-editor");
	click(app, "#fade-apply-length");
	type(app, "#fade-out-length", "125");
	click(app, "#fade-editor-ok");
	closes(app, "#fade-editor");
	for (const uint64_t id : {events.first, events.second})
	{
		const Json event = eventOf(app, id);
		CHECK(event.at("fadeIn") == Json{{"length", 2401}, {"shape", "sCurve"}});
		CHECK(event.at("fadeOut") == Json{{"length", 6000}, {"shape", "linear"}});
	}
	CHECK(app.call("history.get").at("steps").back().at("action") == "Change fades");

	// A stretched warped event's fades fit into what it plays for, its fadeRoom (#965): at 240 BPM in musical mode
	// the clip plays at half speed at the project's 120, so the one second event plays for two.
	const Json clip = eventOf(app, events.first).at("clip");
	app.call("clip.setWarp", {{"clip", clip}, {"musical", true}});
	app.call("clip.setWarp", {{"clip", clip}, {"tempo", 240.0}});
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").at(0).contains("fadeRoom"); }));
	display.select({events.first});
	run(app, "audio.fadeEditor", "#fade-editor");
	click(app, "#fade-apply-length");
	type(app, "#fade-out-length", "1500");
	click(app, "#fade-editor-ok");
	closes(app, "#fade-editor");
	CHECK(eventOf(app, events.first).at("fadeOut") == Json{{"length", 72000}, {"shape", "linear"}});
}

TEST_CASE("the fade dialog gives the first event's curve drawn with points while it shows that one's shape", "[ui]")
{
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	const Json points = {{{"position", 0.25}, {"gain", 0.7}}};
	app.call("audioEvent.setFades",
		{{"event", events.first}, {"fadeIn", {{"length", 2400}, {"points", points}, {"interpolation", "linear"}}}});
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	display.select({events.first, events.second});
	run(app, "audio.fadeEditor", "#fade-editor");
	CHECK(element(app, "#fade-in-shape").at("value") == "linear");
	click(app, "#fade-editor-ok");
	closes(app, "#fade-editor");
	for (const uint64_t id : {events.first, events.second})
	{
		const Json fadeIn = eventOf(app, id).at("fadeIn");
		CHECK(fadeIn.at("points") == points);
		CHECK(fadeIn.at("interpolation") == "linear");
	}

	// Another shape is that shape, without the points.
	run(app, "audio.fadeEditor", "#fade-editor");
	choose(app, "#fade-in-shape", 3); // sCurve
	click(app, "#fade-editor-ok");
	closes(app, "#fade-editor");
	CHECK(eventOf(app, events.first).at("fadeIn") == Json{{"length", 2400}, {"shape", "sCurve"}});
	CHECK(eventOf(app, events.second).at("fadeIn") == Json{{"length", 0}, {"shape", "sCurve"}});
}

TEST_CASE(
	"the fade dialog's displays draw curves with points: a click adds one, a drag moves it or drags it out", "[ui]")
{
	// Reference manual pp. 386, 390: the fade display and the Curve Type buttons.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	display.select({events.first});
	const auto at = [&app](const std::string& selector, double x, double y) { return pointIn(app, selector, x, y); };
	const auto shown = [&app](const std::string& selector) { return shownPoints(app, selector); };

	// A click adds a point; a fade out's display shows its curve backwards, so its points are the fade in's mirrored
	// left to right.
	run(app, "audio.fadeEditor", "#fade-editor");
	app.ui().click(std::nullopt, at("#fade-in-display", 0.5, 0.8), ui::MouseButton::Left, 1, {});
	app.ui().click(std::nullopt, at("#fade-out-display", 0.25, 0.5), ui::MouseButton::Left, 1, {});
	choose(app, "#fade-in-interpolation", 2); // Linear
	click(app, "#fade-editor-ok");
	closes(app, "#fade-editor");
	Json fadeIn = eventOf(app, events.first).at("fadeIn");
	REQUIRE(fadeIn.at("points").size() == 1);
	CHECK(near(fadeIn.at("points").at(0), 0.5, 0.8));
	CHECK(fadeIn.at("interpolation") == "linear");
	const Json fadeOut = eventOf(app, events.first).at("fadeOut");
	REQUIRE(fadeOut.at("points").size() == 1);
	CHECK(near(fadeOut.at("points").at(0), 0.75, 0.5));
	CHECK(fadeOut.at("interpolation") == "spline");

	// A drag moves a point, and a drag out of the display removes it: the fade has its shape again.
	run(app, "audio.fadeEditor", "#fade-editor");
	const Json shownIn = shown("#fade-in-display");
	REQUIRE(shownIn.size() == 1);
	CHECK(near(shownIn.at(0), 0.5, 0.8));
	const Json shownOut = shown("#fade-out-display");
	REQUIRE(shownOut.size() == 1);
	CHECK(near(shownOut.at(0), 0.75, 0.5));
	const Json box = element(app, "#fade-editor").at("box");
	app.ui().drag(std::nullopt, at("#fade-in-display", 0.5, 0.8), at("#fade-in-display", 0.25, 0.6));
	app.ui().drag(std::nullopt, at("#fade-out-display", 0.25, 0.5), at("#fade-out-display", 0.5, -0.5));
	CHECK(element(app, "#fade-editor").at("box") == box); // the drags are the displays', not the dialog's
	click(app, "#fade-editor-ok");
	closes(app, "#fade-editor");
	fadeIn = eventOf(app, events.first).at("fadeIn");
	REQUIRE(fadeIn.at("points").size() == 1);
	CHECK(near(fadeIn.at("points").at(0), 0.25, 0.6));
	CHECK(eventOf(app, events.first).at("fadeOut") == Json{{"length", 0}, {"shape", "linear"}});
}

TEST_CASE("Apply in the fade dialog leaves it open, and Restore puts back what it showed and the events had", "[ui]")
{
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	app.call("audioEvent.setFades", {{"event", events.first}, {"fadeIn", {{"length", 2400}, {"shape", "sCurve"}}}});
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	display.select({events.first, events.second});
	const Json first = eventOf(app, events.first);
	const Json second = eventOf(app, events.second);
	run(app, "audio.fadeEditor", "#fade-editor");

	// Before Apply, Restore puts back what the dialog showed when it opened (reference manual p. 386).
	choose(app, "#fade-in-shape", 1); // Equal Power
	type(app, "#fade-out-length", "125");
	click(app, "#fade-editor-restore");
	CHECK(element(app, "#fade-in-shape").at("value") == "sCurve");
	CHECK(element(app, "#fade-out-length").at("value") == "0.0");

	// Apply gives every event the fades shown and leaves the dialog open.
	click(app, "#fade-apply-length");
	type(app, "#fade-out-length", "125");
	click(app, "#fade-editor-apply");
	CHECK(open(app, "#fade-editor"));
	CHECK(eventOf(app, events.second).at("fadeIn") == Json{{"length", 2400}, {"shape", "sCurve"}});
	CHECK(eventOf(app, events.second).at("fadeOut") == Json{{"length", 6000}, {"shape", "linear"}});

	// After it, Restore gives the events back the fades they had when the dialog opened, as one undo step.
	click(app, "#fade-editor-restore");
	CHECK(eventOf(app, events.first) == first);
	CHECK(eventOf(app, events.second) == second);
	CHECK(app.call("history.get").at("steps").back().at("action") == "Restore fades");
	CHECK_FALSE(checked(app, "#fade-apply-length"));
	CHECK(element(app, "#fade-out-length").at("value") == "0.0");
	click(app, "#fade-editor-cancel");
	closes(app, "#fade-editor");
}

TEST_CASE("As Default in the fade dialog sets the default fades, which Apply Standard Fade In and Out give", "[ui]")
{
	// Reference manual pp. 385-387: the default fades take the dialog's shapes and lengths, with Apply Length off too.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	display.select({events.first});
	run(app, "audio.fadeEditor", "#fade-editor");
	choose(app, "#fade-in-shape", 3); // S-Curve
	type(app, "#fade-in-length", "100");
	type(app, "#fade-out-length", "250.5");
	click(app, "#fade-editor-default");
	CHECK(app.call("settings.get", {{"key", "editing.defaultFadeIn"}}).at("value") ==
		Json{{"shape", "sCurve"}, {"length", 0.1}});
	CHECK(app.call("settings.get", {{"key", "editing.defaultFadeOut"}}).at("value") ==
		Json{{"shape", "linear"}, {"length", 0.2505}});
	// It changes no event, and the dialog stays open.
	CHECK(open(app, "#fade-editor"));
	click(app, "#fade-editor-cancel");
	closes(app, "#fade-editor");
	CHECK(eventOf(app, events.first).at("fadeIn").at("length") == 0);

	// Apply Standard Fade In and Out give the selected events the default fades.
	display.select({events.first, events.second});
	app.keys().run("audio.applyStandardFadeIn", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app, &events]
		{ return eventOf(app, events.second).at("fadeIn") == Json{{"length", 4800}, {"shape", "sCurve"}}; }));
	CHECK(eventOf(app, events.first).at("fadeIn") == Json{{"length", 4800}, {"shape", "sCurve"}});
	app.keys().run("audio.applyStandardFadeOut", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app, &events]
		{ return eventOf(app, events.first).at("fadeOut") == Json{{"length", 12024}, {"shape", "linear"}}; }));
	CHECK(eventOf(app, events.second).at("fadeOut") == Json{{"length", 12024}, {"shape", "linear"}});
	CHECK(app.call("history.get").at("steps").back().at("action") == "Apply Standard Fade Out");
}

TEST_CASE("As Default in the crossfade editor sets the default crossfade, which new crossfades get", "[ui]")
{
	// Reference manual p. 391: As Default keeps the editor's mode and curves for the crossfades made later, Recall
	// Default shows them again.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	choose(app, "#crossfade-mode", 2);      // custom
	choose(app, "#crossfade-out-shape", 3); // S-curve
	click(app, "#crossfade-default");
	CHECK(app.call("settings.get", {{"key", "editing.defaultCrossfade"}}).at("value") ==
		Json{{"mode", "custom"}, {"shape", "linear"}, {"outShape", "sCurve"}, {"length", 0.25}});
	// It changes no crossfade, and the editor stays open.
	CHECK(open(app, "#crossfade-editor"));
	click(app, "#crossfade-cancel");
	closes(app, "#crossfade-editor");
	CHECK(eventOf(app, events.second).at("crossfade").at("mode") == "equalGain");

	// A new crossfade is the default one.
	app.call("crossfade.remove", {{"event", events.second}});
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	CHECK(eventOf(app, events.second).at("crossfade").at("mode") == "custom");
	CHECK(eventOf(app, events.second).at("crossfade").at("outShape") == "sCurve");

	// Recall Default shows the default in the editor, which OK then gives the crossfade, with its length (p. 388).
	app.call("settings.set",
		{{"key", "editing.defaultCrossfade"},
			{"value", {{"mode", "custom"}, {"shape", "linear"}, {"outShape", "sCurve"}, {"length", 0.1}}}});
	app.call("crossfade.set", {{"from", events.first}, {"to", events.second}, {"mode", "equalPower"}});
	REQUIRE(app.waitUntil(
		[&display] { return display.project().at("audioEvents").at(1).at("crossfade").at("mode") == "equalPower"; }));
	run(app, "audio.crossfade", "#crossfade-editor");
	CHECK(element(app, "#crossfade-mode").at("value") == "equalPower");
	click(app, "#crossfade-recall-default");
	CHECK(element(app, "#crossfade-mode").at("value") == "custom");
	CHECK(element(app, "#crossfade-out-shape").at("value") == "sCurve");
	CHECK(element(app, "#crossfade-in-length").at("value") == "100.0");
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	CHECK(eventOf(app, events.second).at("crossfade").at("mode") == "custom");
	CHECK(eventOf(app, events.second).at("crossfade").at("outShape") == "sCurve");
	CHECK(eventOf(app, events.second).at("crossfade").at("length") == 4800);
	CHECK(eventOf(app, events.second).at("crossfade").at("outLength") == 4800);
}

TEST_CASE("the crossfade editor's Play buttons audition the crossfade's parts", "[ui]")
{
	// Reference manual p. 392: Play Fade Out, Play Crossfade and Play Fade In audition the crossfade's parts: the
	// outgoing event with its fade out, both events, the incoming event with its fade in. audition.start plays only
	// the given events of the track, from a position to an end.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	// A default crossfade takes the whole overlap, 36000 to 48000 samples: all three buttons play that range, each
	// its own events.
	CHECK(element(app, "#crossfade-in-length").at("value") == "250.0");
	CHECK(element(app, "#crossfade-out-length").at("value") == "250.0");

	size_t played = commands(app, "audition.start").size();
	const auto clickPlay = [&](const char* button, const Json& shownEvents)
	{
		click(app, button);
		REQUIRE(app.waitUntil([&app, &played] { return commands(app, "audition.start").size() > played; }));
		++played;
		const Json last = commands(app, "audition.start").back();
		CHECK(last.at("track") == events.track);
		CHECK(last.at("position") == 36000);
		CHECK(last.at("end") == 48000);
		CHECK(last.at("events") == shownEvents);
	};

	// Play Fade Out: only the outgoing event, with its fade out.
	clickPlay("#crossfade-play-out", Json::array({events.first}));
	// Play Crossfade: both events.
	clickPlay("#crossfade-play", Json::array({events.first, events.second}));
	// Play Fade In: only the incoming event, with its fade in.
	clickPlay("#crossfade-play-in", Json::array({events.second}));

	// A length typed in the dialog is the range the button auditions, up to the overlap.
	type(app, "#crossfade-in-length", "500");
	click(app, "#crossfade-play-in");
	REQUIRE(app.waitUntil([&app, &played] { return commands(app, "audition.start").size() > played; }));
	const Json last = commands(app, "audition.start").back();
	CHECK(last.at("position") == 36000);
	CHECK(last.at("end") == 48000); // 500 ms up to the overlap's end
	CHECK(last.at("events") == Json::array({events.second}));

	// Closing the editor stops the audition.
	const size_t stops = commands(app, "audition.stop").size();
	click(app, "#crossfade-cancel");
	closes(app, "#crossfade-editor");
	REQUIRE(app.waitUntil([&app, &stops] { return commands(app, "audition.stop").size() > stops; }));
}

TEST_CASE("the fade dialog saves what it shows as a preset, which it then shows again or removes", "[ui]")
{
	// Reference manual p. 386: the Presets pop-up menu of the fade dialog.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	display.select({events.first});
	run(app, "audio.fadeEditor", "#fade-editor");
	choose(app, "#fade-in-shape", 3); // S-Curve
	type(app, "#fade-in-length", "100");
	type(app, "#fade-out-length", "250");
	type(app, "#fade-preset-name", "Soft");
	click(app, "#fade-preset-save");
	const Json fades = {
		{"fadeIn", {{"shape", "sCurve"}, {"length", 0.1}}}, {"fadeOut", {{"shape", "linear"}, {"length", 0.25}}}};
	CHECK(app.call("fade.presets").at("presets") ==
		Json::array({{{"name", "Soft"}, {"factory", false}, {"fades", fades}}}));
	CHECK(element(app, "#fade-preset").at("value") == "Soft");
	click(app, "#fade-editor-cancel");
	closes(app, "#fade-editor");
	CHECK(eventOf(app, events.first).at("fadeIn").at("length") == 0);

	// Choosing it shows its fades, which OK gives the events, the lengths with Apply Length.
	run(app, "audio.fadeEditor", "#fade-editor");
	CHECK(element(app, "#fade-in-shape").at("value") == "linear");
	choose(app, "#fade-preset", 1);
	CHECK(element(app, "#fade-in-shape").at("value") == "sCurve");
	CHECK(element(app, "#fade-in-length").at("value") == "100.0");
	CHECK(element(app, "#fade-out-length").at("value") == "250.0");
	click(app, "#fade-apply-length");
	click(app, "#fade-editor-ok");
	closes(app, "#fade-editor");
	CHECK(eventOf(app, events.first).at("fadeIn") == Json{{"length", 4800}, {"shape", "sCurve"}});
	CHECK(eventOf(app, events.first).at("fadeOut") == Json{{"length", 12000}, {"shape", "linear"}});

	// Remove Preset removes the one chosen.
	run(app, "audio.fadeEditor", "#fade-editor");
	choose(app, "#fade-preset", 1);
	click(app, "#fade-preset-remove");
	CHECK(app.call("fade.presets").at("presets").empty());
	CHECK(element(app, "#fade-preset").at("value") == "");
	click(app, "#fade-editor-cancel");
	closes(app, "#fade-editor");
}

TEST_CASE("the crossfade editor saves what it shows as a preset, which it then shows again or removes", "[ui]")
{
	// Reference manual p. 391: Save Preset and Remove Preset of the crossfade editor's Presets pop-up menu keep the
	// settings as As Default does, to apply them to other crossfades.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	choose(app, "#crossfade-mode", 2);      // custom
	choose(app, "#crossfade-out-shape", 3); // S-curve
	type(app, "#crossfade-in-length", "100");
	type(app, "#crossfade-preset-name", "Custom");
	click(app, "#crossfade-preset-save");
	CHECK(app.call("crossfade.presets").at("presets") ==
		Json::array({{{"name", "Custom"}, {"factory", false},
			{"crossfade", {{"mode", "custom"}, {"shape", "linear"}, {"outShape", "sCurve"}, {"length", 0.25}}}}}));
	// Saving leaves the lengths shown as they are: the menu shows the saved preset without choosing it.
	CHECK(element(app, "#crossfade-preset").at("value") == "Custom");
	CHECK(element(app, "#crossfade-in-length").at("value") == "100");
	CHECK(element(app, "#crossfade-out-length").at("value") == "250.0");
	click(app, "#crossfade-cancel");
	closes(app, "#crossfade-editor");
	CHECK(eventOf(app, events.second).at("crossfade").at("mode") == "equalGain");

	// Choosing it shows its settings, its length up to the overlap, which OK gives the crossfade.
	run(app, "audio.crossfade", "#crossfade-editor");
	choose(app, "#crossfade-preset", 1);
	CHECK(element(app, "#crossfade-mode").at("value") == "custom");
	CHECK(element(app, "#crossfade-out-shape").at("value") == "sCurve");
	CHECK(element(app, "#crossfade-in-length").at("value") == "250.0");
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	CHECK(eventOf(app, events.second).at("crossfade").at("mode") == "custom");
	CHECK(eventOf(app, events.second).at("crossfade").at("outShape") == "sCurve");

	// Remove Preset removes the one chosen.
	run(app, "audio.crossfade", "#crossfade-editor");
	choose(app, "#crossfade-preset", 1);
	click(app, "#crossfade-preset-remove");
	CHECK(app.call("crossfade.presets").at("presets").empty());
	click(app, "#crossfade-cancel");
	closes(app, "#crossfade-editor");
}

TEST_CASE("the fade dialog's As Default and presets keep curves drawn with points", "[ui]")
{
	// Reference manual pp. 385-387: the default fades and the presets keep the curves the fade display draws.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	display.select({events.first});
	run(app, "audio.fadeEditor", "#fade-editor");
	app.ui().click(std::nullopt, pointIn(app, "#fade-in-display", 0.5, 0.8), ui::MouseButton::Left, 1, {});
	choose(app, "#fade-in-interpolation", 2); // Linear
	type(app, "#fade-in-length", "100");
	click(app, "#fade-editor-default");
	const Json fadeIn = app.call("settings.get", {{"key", "editing.defaultFadeIn"}}).at("value");
	REQUIRE(fadeIn.at("points").size() == 1);
	CHECK(near(fadeIn.at("points").at(0), 0.5, 0.8));
	CHECK(fadeIn.at("interpolation") == "linear");
	CHECK_FALSE(app.call("settings.get", {{"key", "editing.defaultFadeOut"}}).at("value").contains("points"));
	type(app, "#fade-preset-name", "Drawn");
	click(app, "#fade-preset-save");
	CHECK(app.call("fade.presets").at("presets").at(0).at("fades").at("fadeIn") == fadeIn);
	click(app, "#fade-editor-cancel");
	closes(app, "#fade-editor");

	// Apply Standard Fade In gives the default's curve.
	display.select({events.second});
	app.keys().run("audio.applyStandardFadeIn", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app, &events] { return eventOf(app, events.second).at("fadeIn").at("length") == 4800; }));
	CHECK(eventOf(app, events.second).at("fadeIn").at("points") == fadeIn.at("points"));
	CHECK(eventOf(app, events.second).at("fadeIn").at("interpolation") == "linear");

	// The preset shows its curve, which OK gives the event.
	display.select({events.first});
	run(app, "audio.fadeEditor", "#fade-editor");
	CHECK(shownPoints(app, "#fade-in-display").empty());
	choose(app, "#fade-preset", 1);
	REQUIRE(shownPoints(app, "#fade-in-display").size() == 1);
	CHECK(element(app, "#fade-in-interpolation").at("value") == "linear");
	click(app, "#fade-editor-ok");
	closes(app, "#fade-editor");
	CHECK(eventOf(app, events.first).at("fadeIn").at("points") == fadeIn.at("points"));
	CHECK(eventOf(app, events.first).at("fadeIn").at("interpolation") == "linear");
}

TEST_CASE("the crossfade editor's As Default and presets keep curves drawn with points", "[ui]")
{
	// Reference manual pp. 390-391: As Default, Recall Default and the presets keep the curves the displays draw.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	choose(app, "#crossfade-mode", 2); // custom
	app.ui().click(std::nullopt, pointIn(app, "#crossfade-in-display", 0.5, 0.8), ui::MouseButton::Left, 1, {});
	choose(app, "#crossfade-in-interpolation", 2); // Linear
	click(app, "#crossfade-default");
	const Json made = app.call("settings.get", {{"key", "editing.defaultCrossfade"}}).at("value");
	REQUIRE(made.at("points").size() == 1);
	CHECK(near(made.at("points").at(0), 0.5, 0.8));
	CHECK(made.at("interpolation") == "linear");
	CHECK_FALSE(made.contains("outPoints"));
	type(app, "#crossfade-preset-name", "Drawn");
	click(app, "#crossfade-preset-save");
	CHECK(app.call("crossfade.presets").at("presets").at(0).at("crossfade") == made);
	click(app, "#crossfade-cancel");
	closes(app, "#crossfade-editor");

	// Recall Default shows the default's curve; a shape drops it and the preset shows it again, which OK gives the
	// crossfade.
	app.call("crossfade.set", {{"from", events.first}, {"to", events.second}, {"mode", "equalPower"}});
	REQUIRE(app.waitUntil(
		[&display] { return display.project().at("audioEvents").at(1).at("crossfade").at("mode") == "equalPower"; }));
	run(app, "audio.crossfade", "#crossfade-editor");
	click(app, "#crossfade-recall-default");
	CHECK(element(app, "#crossfade-mode").at("value") == "custom");
	REQUIRE(shownPoints(app, "#crossfade-in-display").size() == 1);
	CHECK(element(app, "#crossfade-in-interpolation").at("value") == "linear");
	choose(app, "#crossfade-in-shape", 3); // S-curve
	CHECK(shownPoints(app, "#crossfade-in-display").empty());
	choose(app, "#crossfade-preset", 1);
	REQUIRE(shownPoints(app, "#crossfade-in-display").size() == 1);
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	const Json crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("points") == made.at("points"));
	CHECK(crossfade.at("interpolation") == "linear");
}

TEST_CASE("Symmetric Fades in the crossfade editor links the fade out's and the fade in's controls", "[ui]")
{
	// Reference manual p. 391: with Symmetric Fades on, the fade out's or the fade in's controls move both curves.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	choose(app, "#crossfade-mode", 2); // custom

	// Off at first: each fade has controls of its own.
	CHECK_FALSE(checked(app, "#crossfade-symmetric"));
	type(app, "#crossfade-in-length", "100");
	CHECK(element(app, "#crossfade-out-length").at("value") == "250.0");

	click(app, "#crossfade-symmetric");
	type(app, "#crossfade-out-length", "150");
	CHECK(element(app, "#crossfade-in-length").at("value") == "150");
	choose(app, "#crossfade-in-shape", 3); // S-curve
	CHECK(element(app, "#crossfade-out-shape").at("value") == "sCurve");
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	const Json crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("shape") == "sCurve");
	CHECK(crossfade.at("outShape") == "sCurve");
	CHECK(crossfade.at("length") == 7200);
	CHECK(crossfade.at("outLength") == 7200);
}

TEST_CASE("the crossfade editor's displays draw the fade out's and the fade in's curves with points", "[ui]")
{
	// Reference manual p. 390: the fade displays and the Curve Type buttons of the crossfade editor.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});

	// Custom: a point in each display; the fade out's shows its curve backwards, as the fade dialog's does.
	run(app, "audio.crossfade", "#crossfade-editor");
	choose(app, "#crossfade-mode", 2); // custom
	app.ui().click(std::nullopt, pointIn(app, "#crossfade-in-display", 0.5, 0.8), ui::MouseButton::Left, 1, {});
	app.ui().click(std::nullopt, pointIn(app, "#crossfade-out-display", 0.25, 0.5), ui::MouseButton::Left, 1, {});
	choose(app, "#crossfade-out-interpolation", 2); // Linear
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	Json crossfade = eventOf(app, events.second).at("crossfade");
	REQUIRE(crossfade.at("points").size() == 1);
	CHECK(near(crossfade.at("points").at(0), 0.5, 0.8));
	CHECK(crossfade.at("interpolation") == "spline");
	REQUIRE(crossfade.at("outPoints").size() == 1);
	CHECK(near(crossfade.at("outPoints").at(0), 0.75, 0.5));
	CHECK(crossfade.at("outInterpolation") == "linear");

	// It shows them again; another shape is that shape without points.
	run(app, "audio.crossfade", "#crossfade-editor");
	REQUIRE(shownPoints(app, "#crossfade-out-display").size() == 1);
	CHECK(element(app, "#crossfade-out-interpolation").at("value") == "linear");
	choose(app, "#crossfade-in-shape", 3); // S-curve
	CHECK(shownPoints(app, "#crossfade-in-display").empty());
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	crossfade = eventOf(app, events.second).at("crossfade");
	CHECK_FALSE(crossfade.contains("points"));
	CHECK(crossfade.at("shape") == "sCurve");
	CHECK(crossfade.at("outPoints").size() == 1);

	// With Symmetric Fades on, the points drawn in one display are the other's too (p. 391).
	run(app, "audio.crossfade", "#crossfade-editor");
	click(app, "#crossfade-symmetric");
	app.ui().click(std::nullopt, pointIn(app, "#crossfade-in-display", 0.5, 0.3), ui::MouseButton::Left, 1, {});
	REQUIRE(shownPoints(app, "#crossfade-out-display").size() == 1);
	CHECK(near(shownPoints(app, "#crossfade-out-display").at(0), 0.5, 0.3));
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("points") == crossfade.at("outPoints"));
	CHECK(crossfade.at("outInterpolation") == "spline");

	// Recall Default shows the default's shapes: the points drawn go, and OK leaves the crossfade without any.
	run(app, "audio.crossfade", "#crossfade-editor");
	app.ui().click(std::nullopt, pointIn(app, "#crossfade-in-display", 0.25, 0.6), ui::MouseButton::Left, 1, {});
	REQUIRE(shownPoints(app, "#crossfade-in-display").size() == 2);
	click(app, "#crossfade-recall-default");
	CHECK(shownPoints(app, "#crossfade-in-display").empty());
	CHECK(shownPoints(app, "#crossfade-out-display").empty());
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	crossfade = eventOf(app, events.second).at("crossfade");
	CHECK_FALSE(crossfade.contains("points"));
	CHECK_FALSE(crossfade.contains("outPoints"));
}

TEST_CASE(
	"the crossfade editor's Equal Gain mode mirrors the fade in's curve in the fade out's fields and display", "[ui]")
{
	// Reference manual p. 391: equal gain adjusts the curves so that their sum stays the same, so the fade out plays
	// the fade in's curve backwards, and an edit of either curve changes both.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	CHECK(element(app, "#crossfade-mode").at("value") == "equalGain");

	// Exponential's mirror image is logarithmic, and an edit of the fade out's shape changes the fade in's back.
	choose(app, "#crossfade-in-shape", 1); // Exponential
	CHECK(element(app, "#crossfade-out-shape").at("value") == "logarithmic");
	choose(app, "#crossfade-out-shape", 1); // S-Curve
	CHECK(element(app, "#crossfade-in-shape").at("value") == "sCurve");

	// A shape without a mirror, Equal Power's, leaves both curves linear, whichever field it is chosen in: the
	// dialog shows what OK gives.
	choose(app, "#crossfade-out-shape", 1); // Equal Power
	for (const char* control : {"#crossfade-in-shape", "#crossfade-out-shape"})
	{
		INFO(control);
		CHECK(attributes(app, control).at("value") == "linear");
	}
	for (const char* shownDisplay : {"#crossfade-in-display", "#crossfade-out-display"})
	{
		INFO(shownDisplay);
		CHECK(attributes(app, shownDisplay).at("shape") == "linear");
	}
	choose(app, "#crossfade-in-shape", 3); // S-Curve again
	CHECK(element(app, "#crossfade-out-shape").at("value") == "sCurve");

	// A point drawn in the fade in's display is in the fade out's too, at 1 - position and 1 - gain.
	app.ui().click(std::nullopt, pointIn(app, "#crossfade-in-display", 0.25, 0.8), ui::MouseButton::Left, 1, {});
	REQUIRE(shownPoints(app, "#crossfade-out-display").size() == 1);
	CHECK(near(shownPoints(app, "#crossfade-out-display").at(0), 0.75, 0.2));
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	Json crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("shape") == "sCurve");
	CHECK(crossfade.at("outShape") == "sCurve");
	REQUIRE(crossfade.at("points").size() == 1);
	CHECK(near(crossfade.at("points").at(0), 0.25, 0.8));
	REQUIRE(crossfade.at("outPoints").size() == 1);
	CHECK(near(crossfade.at("outPoints").at(0), 0.75, 0.2));

	// And a point drawn in the fade out's display is in the fade in's, mirrored back.
	run(app, "audio.crossfade", "#crossfade-editor");
	app.ui().click(std::nullopt, pointIn(app, "#crossfade-out-display", 0.75, 0.5), ui::MouseButton::Left, 1, {});
	REQUIRE(shownPoints(app, "#crossfade-in-display").size() == 2);
	CHECK(near(shownPoints(app, "#crossfade-in-display").at(1), 0.75, 0.5));

	// A point dragged in the fade in's display moves there and in the fade out's, mirrored: the display gives the
	// drag that moves it the point it drew.
	app.ui().drag(std::nullopt, pointIn(app, "#crossfade-in-display", 0.25, 0.8),
		pointIn(app, "#crossfade-in-display", 0.4, 0.6));
	REQUIRE(shownPoints(app, "#crossfade-in-display").size() == 2);
	CHECK(near(shownPoints(app, "#crossfade-in-display").at(0), 0.4, 0.6));
	REQUIRE(shownPoints(app, "#crossfade-out-display").size() == 2);
	CHECK(near(shownPoints(app, "#crossfade-out-display").at(0), 0.25, 0.5));
	CHECK(near(shownPoints(app, "#crossfade-out-display").at(1), 0.6, 0.4));

	// A drag out of the display removes the point, and the fade out's, mirrored, goes with it.
	app.ui().drag(std::nullopt, pointIn(app, "#crossfade-in-display", 0.4, 0.6),
		pointIn(app, "#crossfade-in-display", 0.5, -0.5));
	REQUIRE(shownPoints(app, "#crossfade-in-display").size() == 1);
	CHECK(near(shownPoints(app, "#crossfade-in-display").at(0), 0.75, 0.5));
	REQUIRE(shownPoints(app, "#crossfade-out-display").size() == 1);
	CHECK(near(shownPoints(app, "#crossfade-out-display").at(0), 0.25, 0.5));
	// And the fade out's point dragged out of its display leaves both without points: its display draws the curve
	// backwards, so its point at 0.25 is at three quarters of the way across.
	app.ui().drag(std::nullopt, pointIn(app, "#crossfade-out-display", 0.75, 0.5),
		pointIn(app, "#crossfade-out-display", 0.5, -0.5));
	CHECK(shownPoints(app, "#crossfade-in-display").empty());
	CHECK(shownPoints(app, "#crossfade-out-display").empty());

	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("shape") == "sCurve");
	CHECK_FALSE(crossfade.contains("points"));
	CHECK_FALSE(crossfade.contains("outPoints"));
}

TEST_CASE("the crossfade editor's Equal Gain mode mirrors the other curve while a point is dragged", "[ui]")
{
	// Reference manual p. 391: an edit of either curve changes both, so the other display follows the drag before the
	// button is released.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	CHECK(element(app, "#crossfade-mode").at("value") == "equalGain");

	app.ui().click(std::nullopt, pointIn(app, "#crossfade-in-display", 0.25, 0.8), ui::MouseButton::Left, 1, {});
	REQUIRE(shownPoints(app, "#crossfade-out-display").size() == 1);
	CHECK(near(shownPoints(app, "#crossfade-out-display").at(0), 0.75, 0.2));

	app.ui().press(std::nullopt, pointIn(app, "#crossfade-in-display", 0.25, 0.8), ui::MouseButton::Left, {});
	app.ui().move(std::nullopt, pointIn(app, "#crossfade-in-display", 0.4, 0.6), {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(shownPoints(app, "#crossfade-in-display").size() == 1);
	CHECK(near(shownPoints(app, "#crossfade-in-display").at(0), 0.4, 0.6));
	REQUIRE(shownPoints(app, "#crossfade-out-display").size() == 1);
	CHECK(near(shownPoints(app, "#crossfade-out-display").at(0), 0.6, 0.4));

	app.ui().release(std::nullopt, pointIn(app, "#crossfade-in-display", 0.4, 0.6), ui::MouseButton::Left, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(shownPoints(app, "#crossfade-out-display").size() == 1);
	CHECK(near(shownPoints(app, "#crossfade-out-display").at(0), 0.6, 0.4));
	click(app, "#crossfade-cancel");
	closes(app, "#crossfade-editor");
}

TEST_CASE(
	"the crossfade editor edits splice points with the Overlap controls and shows the Splice Point Offset", "[ui]")
{
	// Reference manual pp. 390-392: the dotted vertical line marks each fade's splice point, the Overlap controls
	// move them (together with Symmetric Fades, and always together in equal gain and equal power), and the Splice
	// Point Offset shows their distance.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	const auto overlap = [&app](const char* side)
	{ return std::stod(element(app, std::string("#crossfade-") + side + "-overlap").at("value").get<std::string>()); };
	const auto offset = [&app] { return attributes(app, "#crossfade-splice-offset").at("value").get<std::string>(); };
	const auto splice = [&app](const char* side)
	{ return attributes(app, std::string("#crossfade-") + side + "-display").at("splice").get<std::string>(); };
	const auto lineAt = [&app](const char* side, double x)
	{ return curveValue(curveOf(app, std::string("#crossfade-") + side + "-display curve.line"), x).value_or(-1.0); };

	CHECK(overlap("in") == Catch::Approx(50.0));
	CHECK(overlap("out") == Catch::Approx(50.0));
	CHECK(std::stod(offset()) == Catch::Approx(0.0));
	for (const char* side : {"in", "out"})
	{
		CHECK(splice(side) == "0.5");
		const ui::Curve* line = curveOf(app, std::string("#crossfade-") + side + "-display curve.splice");
		REQUIRE(line != nullptr);
		CHECK(line->dashed());
		REQUIRE(line->points().size() == 2);
		CHECK(line->points()[0].position == Catch::Approx(0.5));
		CHECK(line->points()[1].position == Catch::Approx(0.5));
	}

	// Equal gain: the fade out follows the fade in, splice point included, so editing the fade in's Overlap moves
	// both. A linear curve with its splice point at 0.25 is halfway at 0.25, not at 0.5.
	type(app, "#crossfade-in-overlap", "25");
	CHECK(overlap("in") == Catch::Approx(25.0));
	CHECK(overlap("out") == Catch::Approx(25.0));
	CHECK(std::stod(offset()) == Catch::Approx(0.0));
	CHECK(splice("in") == "0.25");
	CHECK(splice("out") == "0.25");
	CHECK(lineAt("in", 0.25) == Catch::Approx(0.5).margin(0.001));
	CHECK(lineAt("out", 0.25) == Catch::Approx(0.5).margin(0.001));
	const ui::Curve* mark = curveOf(app, "#crossfade-in-display curve.splice");
	REQUIRE(mark != nullptr);
	REQUIRE(mark->points().size() == 2);
	CHECK(mark->points()[0].position == Catch::Approx(0.25));

	// Custom: each fade has its own splice point and the Splice Point Offset shows the distance between them.
	choose(app, "#crossfade-mode", 2); // custom
	type(app, "#crossfade-out-overlap", "75");
	CHECK(overlap("in") == Catch::Approx(25.0));
	CHECK(overlap("out") == Catch::Approx(75.0));
	CHECK(std::stod(offset()) == Catch::Approx(50.0));
	CHECK(splice("in") == "0.25");
	CHECK(splice("out") == "0.75");
	CHECK(lineAt("out", 0.75) == Catch::Approx(0.5).margin(0.001));

	// A point added where the stretched curve is halfway gets that position on the curve.
	app.ui().click(std::nullopt, pointIn(app, "#crossfade-in-display", 0.25, 0.8), ui::MouseButton::Left, 1, {});
	REQUIRE(shownPoints(app, "#crossfade-in-display").size() == 1);
	CHECK(near(shownPoints(app, "#crossfade-in-display").at(0), 0.5, 0.8));

	// Symmetric Fades links them: editing one moves the other, and the offset is 0 again.
	click(app, "#crossfade-symmetric");
	type(app, "#crossfade-in-overlap", "40");
	CHECK(overlap("out") == Catch::Approx(40.0));
	CHECK(std::stod(offset()) == Catch::Approx(0.0));
	CHECK(splice("out") == "0.4");
	const ui::Curve* symmetricMark = curveOf(app, "#crossfade-out-display curve.splice");
	REQUIRE(symmetricMark != nullptr);
	REQUIRE(symmetricMark->points().size() == 2);
	CHECK(symmetricMark->points()[0].position == Catch::Approx(0.4));

	// An overlap that isn't between 0 and 100 percent is refused and keeps the dialog open.
	type(app, "#crossfade-in-overlap", "120");
	click(app, "#crossfade-ok");
	CHECK(open(app, "#crossfade-editor"));
	CHECK_THAT(
		element(app, "#crossfade-message").value("text", std::string()), Catch::Matchers::ContainsSubstring("Overlap"));
	type(app, "#crossfade-in-overlap", "40");
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	const Json crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("mode") == "custom");
	CHECK(crossfade.at("splicePoint").get<double>() == Catch::Approx(0.4));
	CHECK(crossfade.at("outSplicePoint").get<double>() == Catch::Approx(0.4));
}

TEST_CASE("the crossfade editor keeps the exact splice points it shows when OK changes nothing", "[ui]")
{
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("crossfade.set",
		{{"from", events.first}, {"to", events.second}, {"mode", "custom"}, {"splicePoint", 0.123456},
			{"outSplicePoint", 0.654321}});
	REQUIRE(app.waitUntil(
		[&display]
		{
			const Json crossfade = display.project().at("audioEvents").at(1).at("crossfade");
			return crossfade.is_object() && crossfade.contains("splicePoint") && crossfade.contains("outSplicePoint");
		}));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	CHECK(attributes(app, "#crossfade-splice-offset").at("value") == "53.1");
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	const Json crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("splicePoint") == 0.123456);
	CHECK(crossfade.at("outSplicePoint") == 0.654321);
}

TEST_CASE("the crossfade editor's As Default and presets keep the splice points", "[ui]")
{
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	choose(app, "#crossfade-mode", 2); // custom
	type(app, "#crossfade-in-overlap", "25");
	type(app, "#crossfade-out-overlap", "75");
	click(app, "#crossfade-default");
	const Json settings = {{"mode", "custom"}, {"shape", "linear"}, {"outShape", "linear"}, {"length", 0.25},
		{"splicePoint", 0.25}, {"outSplicePoint", 0.75}};
	CHECK(app.call("settings.get", {{"key", "editing.defaultCrossfade"}}).at("value") == settings);
	type(app, "#crossfade-preset-name", "Split");
	click(app, "#crossfade-preset-save");
	CHECK(app.call("crossfade.presets").at("presets") ==
		Json::array({{{"name", "Split"}, {"factory", false}, {"crossfade", settings}}}));
	click(app, "#crossfade-cancel");
	closes(app, "#crossfade-editor");

	// Recall Default shows them, their offset, and the displays' splice lines, and OK gives them to the crossfade.
	app.call("crossfade.set", {{"from", events.first}, {"to", events.second}, {"mode", "equalPower"}});
	REQUIRE(app.waitUntil(
		[&display] { return display.project().at("audioEvents").at(1).at("crossfade").at("mode") == "equalPower"; }));
	run(app, "audio.crossfade", "#crossfade-editor");
	click(app, "#crossfade-recall-default");
	CHECK(element(app, "#crossfade-mode").at("value") == "custom");
	CHECK(std::stod(element(app, "#crossfade-in-overlap").at("value").get<std::string>()) == Catch::Approx(25.0));
	CHECK(std::stod(element(app, "#crossfade-out-overlap").at("value").get<std::string>()) == Catch::Approx(75.0));
	CHECK(attributes(app, "#crossfade-splice-offset").at("value") == "50.0");
	CHECK(attributes(app, "#crossfade-in-display").at("splice") == "0.25");
	CHECK(attributes(app, "#crossfade-out-display").at("splice") == "0.75");
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	Json crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("mode") == "custom");
	CHECK(crossfade.at("splicePoint").get<double>() == Catch::Approx(0.25));
	CHECK(crossfade.at("outSplicePoint").get<double>() == Catch::Approx(0.75));

	// A preset shows its splice points too.
	run(app, "audio.crossfade", "#crossfade-editor");
	choose(app, "#crossfade-preset", 1);
	CHECK(std::stod(element(app, "#crossfade-in-overlap").at("value").get<std::string>()) == Catch::Approx(25.0));
	CHECK(std::stod(element(app, "#crossfade-out-overlap").at("value").get<std::string>()) == Catch::Approx(75.0));
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("splicePoint").get<double>() == Catch::Approx(0.25));
	CHECK(crossfade.at("outSplicePoint").get<double>() == Catch::Approx(0.75));
}

TEST_CASE("the crossfade editor's Equal Power mode disables the curve fields and displays", "[ui]")
{
	// Reference manual p. 391: equal power crossfades' curves can't be reshaped; OK drops the points shown.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	app.ui().click(std::nullopt, pointIn(app, "#crossfade-in-display", 0.5, 0.8), ui::MouseButton::Left, 1, {});
	REQUIRE(shownPoints(app, "#crossfade-in-display").size() == 1);
	choose(app, "#crossfade-mode", 1); // Equal Power
	for (const char* control : {"#crossfade-in-shape", "#crossfade-out-shape", "#crossfade-in-interpolation",
			 "#crossfade-out-interpolation", "#crossfade-in-display", "#crossfade-out-display"})
	{
		INFO(control);
		CHECK(disabled(app, control));
	}

	// The displays and fields show the quarter sines then, without the point drawn before: OK drops no curve the
	// dialog still shows.
	for (const char* shownDisplay : {"#crossfade-in-display", "#crossfade-out-display"})
	{
		INFO(shownDisplay);
		CHECK(attributes(app, shownDisplay).at("shape") == "equalPower");
		CHECK(shownPoints(app, shownDisplay).empty());
	}
	CHECK(attributes(app, "#crossfade-in-shape").at("value") == "equalPower");
	CHECK(attributes(app, "#crossfade-out-shape").at("value") == "equalPower");

	// The displays take no clicks, so no point is added.
	app.ui().click(std::nullopt, pointIn(app, "#crossfade-in-display", 0.2, 0.2), ui::MouseButton::Left, 1, {});
	CHECK(shownPoints(app, "#crossfade-in-display").empty());

	// Custom shows the curves put aside again, the point among them, and Equal Power hides them again.
	choose(app, "#crossfade-mode", 1); // Custom
	REQUIRE(shownPoints(app, "#crossfade-in-display").size() == 1);
	CHECK(near(shownPoints(app, "#crossfade-in-display").at(0), 0.5, 0.8));
	CHECK(attributes(app, "#crossfade-in-display").at("shape") == "linear");
	CHECK(attributes(app, "#crossfade-in-shape").at("value") == "linear");
	chooseUp(app, "#crossfade-mode", 1); // Equal Power again
	CHECK(disabled(app, "#crossfade-in-shape"));
	CHECK(shownPoints(app, "#crossfade-in-display").empty());

	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	Json crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("mode") == "equalPower");
	CHECK(crossfade.at("shape") == "equalPower");
	CHECK(crossfade.at("outShape") == "equalPower");
	CHECK_FALSE(crossfade.contains("points"));
	CHECK_FALSE(crossfade.contains("outPoints"));

	// Custom again: the fields and displays take edits, and OK sends the points drawn.
	run(app, "audio.crossfade", "#crossfade-editor");
	CHECK(disabled(app, "#crossfade-in-shape"));
	CHECK(attributes(app, "#crossfade-in-display").at("shape") == "equalPower");
	CHECK(shownPoints(app, "#crossfade-in-display").empty());
	choose(app, "#crossfade-mode", 1); // Custom
	CHECK_FALSE(disabled(app, "#crossfade-in-shape"));
	CHECK_FALSE(disabled(app, "#crossfade-in-display"));
	app.ui().click(std::nullopt, pointIn(app, "#crossfade-in-display", 0.5, 0.8), ui::MouseButton::Left, 1, {});
	REQUIRE(shownPoints(app, "#crossfade-in-display").size() == 1);
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("mode") == "custom");
	REQUIRE(crossfade.at("points").size() == 1);
	CHECK(near(crossfade.at("points").at(0), 0.5, 0.8));
}

TEST_CASE("the crossfade editor's Nudge buttons move the crossfade's area or the audio fading in", "[ui]")
{
	// Reference manual pp. 390-393: Move Fade moves the fade's end of the area, with Symmetric Fades on the whole
	// area; Move Audio the event fading in, as the chaining mode says. Each press is a crossfade.nudge.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	CHECK(element(app, "#crossfade-nudge-range").at("value") == "1ms");
	const auto nudged = [&app](size_t count, const Json& parameters)
	{
		REQUIRE(app.waitUntil([&app, count] { return commands(app, "crossfade.nudge").size() == count; }));
		CHECK(commands(app, "crossfade.nudge").back() == parameters);
	};
	const auto end = [&app](uint64_t id)
	{ return eventOf(app, id).at("position").get<int64_t>() + eventOf(app, id).at("length").get<int64_t>(); };

	// Move Fade without Symmetric Fades: the fade in's end of the area, 1 ms (48 samples) later. The fade in, which
	// took the whole overlap, still does.
	click(app, "#crossfade-nudge-in-right");
	nudged(1, {{"event", events.second}, {"delta", 48}, {"move", "fadeIn"}});
	CHECK(eventOf(app, events.second).at("position") == 36048);
	CHECK(eventOf(app, events.second).at("offset") == 48);
	CHECK(element(app, "#crossfade-in-length").at("value") == "249.0");
	CHECK(element(app, "#crossfade-out-length").at("value") == "249.0");

	// With Symmetric Fades, the whole area.
	click(app, "#crossfade-symmetric");
	click(app, "#crossfade-nudge-out-left");
	nudged(2, {{"event", events.second}, {"delta", -48}, {"move", "fade"}});
	CHECK(end(events.first) == 47952);
	CHECK(eventOf(app, events.second).at("position") == 36000);

	// Move Audio, the events after it until the end: the event fading in moves with its audio. The fade out's audio
	// can't move.
	choose(app, "#crossfade-nudge-mode", 1);
	choose(app, "#crossfade-chaining", 2);
	click(app, "#crossfade-nudge-in-right");
	nudged(3, {{"event", events.second}, {"delta", 48}, {"move", "audio"}, {"chaining", "untilEnd"}});
	CHECK(eventOf(app, events.second).at("position") == 36048);
	CHECK(eventOf(app, events.second).at("offset") == 0);
	CHECK(end(events.first) == 48000);
	click(app, "#crossfade-nudge-out-right");
	CHECK(commands(app, "crossfade.nudge").size() == 3);
	CHECK_THAT(element(app, "#crossfade-message").value("text", std::string()),
		Catch::Matchers::ContainsSubstring("can't move"));

	// The nudges are edits of their own, which Cancel keeps.
	click(app, "#crossfade-cancel");
	closes(app, "#crossfade-editor");
	CHECK(eventOf(app, events.second).at("position") == 36048);
}

namespace
{
	const ui::Waveform* waveIn(test::UiApp& app, const std::string& selector)
	{
		return dynamic_cast<const ui::Waveform*>(rmlElement(app, selector));
	}

	// The highest peak of a fade display's waveform's first or last column, as a share of full scale.
	double edgePeak(test::UiApp& app, const std::string& display, bool last)
	{
		const ui::Waveform* wave = waveIn(app, display + " waveform.unfaded");
		REQUIRE(wave != nullptr);
		REQUIRE(wave->channels().size() == 1);
		const std::vector<int16_t>& high = wave->channels()[0].high;
		REQUIRE(!high.empty());
		return (last ? high.back() : high.front()) / 32767.0;
	}

	// The gain a fade display's faded waveform is drawn with at its left (0) or right (1) edge.
	double fadedGain(test::UiApp& app, const std::string& display, double x)
	{
		const ui::Waveform* wave = waveIn(app, display + " waveform.faded");
		REQUIRE(wave != nullptr);
		const ui::VolumeLine& volume = wave->volume();
		REQUIRE(volume.rate > 0.0);
		return volume.gain * engine::curveGain(volume.points, x * volume.rate);
	}
}

TEST_CASE("the fade dialog's and the crossfade editor's displays show the waveform the fade plays", "[ui]")
{
	// Reference manual pp. 386, 389: a fade display shows the waveform of the fade's stretch in a lighter shade, and
	// over it the waveform as the fade plays it.
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "ramp.wav";
	std::vector<float> ramp(96000);
	for (size_t i = 0; i < ramp.size(); ++i)
		ramp[i] = static_cast<float>(i) / 96000.0F; // its level says which frame it is
	test::writeWav(file, {ramp, 1, 48000});
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	const uint64_t first = addEvent(app, track, clip, 0);
	const uint64_t second = addEvent(app, track, clip, 36000);
	REQUIRE(app.waitUntil([&app, &media]
		{ return app.call("media.peaks", {{"media", media}, {"pixels", 16}}).at("status") == "ready"; }));
	app.call("audioEvent.setFades",
		{{"event", first}, {"fadeIn", {{"length", 2400}, {"shape", "linear"}}},
			{"fadeOut", {{"length", 9600}, {"shape", "linear"}}}});
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));

	// The fade in's stretch from the event's start, the fade out's up to its end; the faded waveform rises with the
	// fade in and falls with the fade out.
	display.select({first});
	run(app, "audio.fadeEditor", "#fade-editor");
	REQUIRE(app.waitUntil([&app] { return waveIn(app, "#fade-in-display waveform.unfaded") != nullptr; }));
	CHECK(edgePeak(app, "#fade-in-display", false) < 0.01);
	CHECK(std::abs(edgePeak(app, "#fade-in-display", true) - (2400.0 / 96000.0)) < 0.002);
	CHECK(std::abs(edgePeak(app, "#fade-out-display", false) - (38400.0 / 96000.0)) < 0.002);
	CHECK(std::abs(edgePeak(app, "#fade-out-display", true) - 0.5) < 0.002);
	CHECK(fadedGain(app, "#fade-in-display", 0.0) < 0.01);
	CHECK(fadedGain(app, "#fade-in-display", 1.0) > 0.99);
	CHECK(fadedGain(app, "#fade-out-display", 0.0) > 0.99);
	CHECK(fadedGain(app, "#fade-out-display", 1.0) < 0.01);
	// A length typed shows that stretch; a point drawn changes the faded waveform.
	type(app, "#fade-in-length", "100");
	CHECK(std::abs(edgePeak(app, "#fade-in-display", true) - (4800.0 / 96000.0)) < 0.002);
	app.ui().click(std::nullopt, pointIn(app, "#fade-in-display", 0.5, 0.8), ui::MouseButton::Left, 1, {});
	CHECK(std::abs(fadedGain(app, "#fade-in-display", 0.5) - 0.8) < 0.02);
	click(app, "#fade-editor-cancel");
	closes(app, "#fade-editor");

	// The crossfade editor: the fade out's stretch of the event fading out, up to its end, and the fade in's of the
	// event fading in, from its start, both over the whole overlap here.
	app.call("event.crossfade", {{"events", {first, second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({first, second});
	run(app, "audio.crossfade", "#crossfade-editor");
	REQUIRE(app.waitUntil([&app] { return waveIn(app, "#crossfade-in-display waveform.unfaded") != nullptr; }));
	CHECK(std::abs(edgePeak(app, "#crossfade-out-display", false) - (36000.0 / 96000.0)) < 0.002);
	CHECK(std::abs(edgePeak(app, "#crossfade-out-display", true) - 0.5) < 0.002);
	CHECK(edgePeak(app, "#crossfade-in-display", false) < 0.01);
	CHECK(std::abs(edgePeak(app, "#crossfade-in-display", true) - (12000.0 / 96000.0)) < 0.002);
	CHECK(fadedGain(app, "#crossfade-out-display", 0.0) > 0.99);
	CHECK(fadedGain(app, "#crossfade-in-display", 0.0) < 0.01);
	type(app, "#crossfade-in-length", "100");
	CHECK(std::abs(edgePeak(app, "#crossfade-in-display", true) - (4800.0 / 96000.0)) < 0.002);
	click(app, "#crossfade-cancel");
	closes(app, "#crossfade-editor");
}

namespace
{
	// The highest peak of a fade display's waveform's last column, if it shows one.
	std::optional<double> lastPeak(test::UiApp& app, const std::string& display)
	{
		const ui::Waveform* wave = waveIn(app, display + " waveform.unfaded");
		if (wave == nullptr || wave->channels().empty() || wave->channels()[0].high.empty())
			return std::nullopt;
		return wave->channels()[0].high.back() / 32767.0;
	}

	bool lastPeakIs(test::UiApp& app, const std::string& display, double expected)
	{
		const std::optional<double> peak = lastPeak(app, display);
		return peak.has_value() && std::abs(*peak - expected) < 0.002;
	}
}

TEST_CASE("the fade displays show an event's own clip frames at any sample rate and after a nudge", "[ui]")
{
	// Reference manual pp. 386, 389-390: an event's length is in its clip's frames, so the fade out's stretch ends at
	// the event's end whatever the file's sample rate, also when a nudge moves it. The dialog opens without waiting
	// for the file's peaks: what is still being made shows when it is (media.peaksReady).
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "ramp.wav";
	std::vector<float> ramp(96000);
	for (size_t i = 0; i < ramp.size(); ++i)
		ramp[i] = static_cast<float>(i) / 96000.0F; // its level says which frame it is
	test::writeWav(file, {ramp, 1, 44100});
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	REQUIRE(app.call("project.get").at("sampleRate") == 48000);
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	// 48000 frames of the 44.1 kHz clip each, the first up to its frame 48000.
	const uint64_t first = addEvent(app, track, clip, 0);
	const uint64_t second = addEvent(app, track, clip, 36000);
	app.call("audioEvent.setFades", {{"event", first}, {"fadeOut", {{"length", 9600}, {"shape", "linear"}}}});
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));

	display.select({first});
	run(app, "audio.fadeEditor", "#fade-editor");
	CHECK(app.waitUntil([&app] { return lastPeakIs(app, "#fade-out-display", 0.5); }));
	CHECK(std::abs(edgePeak(app, "#fade-out-display", false) - (38400.0 / 96000.0)) < 0.002);
	click(app, "#fade-editor-cancel");
	closes(app, "#fade-editor");

	app.call("event.crossfade", {{"events", {first, second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({first, second});
	run(app, "audio.crossfade", "#crossfade-editor");
	CHECK(app.waitUntil([&app] { return lastPeakIs(app, "#crossfade-out-display", 0.5); }));
	// Move Fade, 100 ms: the fade out's left button moves the end of the event fading out, and the display with it.
	choose(app, "#crossfade-nudge-range", 2);
	click(app, "#crossfade-nudge-out-left");
	REQUIRE(app.waitUntil([&app] { return commands(app, "crossfade.nudge").size() == 1; }));
	const Json out = eventOf(app, first);
	const double end = (out.at("offset").get<double>() + out.at("length").get<double>()) / 96000.0;
	CHECK(end < 0.48);
	CHECK(app.waitUntil([&app, end] { return lastPeakIs(app, "#crossfade-out-display", end); }));
	click(app, "#crossfade-cancel");
	closes(app, "#crossfade-editor");
}

namespace
{
	// A "from:to" attribute of an element, in fractions.
	std::pair<double, double> rangeAttr(test::UiApp& app, const std::string& selector, const std::string& name)
	{
		const std::string text = attributes(app, selector).value(name, std::string());
		INFO(selector << " " << name << "=" << text);
		const size_t colon = text.find(':');
		REQUIRE(colon != std::string::npos);
		return {std::stod(text.substr(0, colon)), std::stod(text.substr(colon + 1))};
	}

	// The highest peak of the first or last column of a waveform, as a share of full scale.
	double columnPeak(const ui::Waveform* wave, bool last)
	{
		REQUIRE(wave != nullptr);
		REQUIRE(wave->channels().size() == 1);
		const std::vector<int16_t>& high = wave->channels()[0].high;
		REQUIRE(!high.empty());
		return (last ? high.back() : high.front()) / 32767.0;
	}
}

TEST_CASE(
	"the crossfade editor shows both events in one display, with the area where they overlap, and zooms it", "[ui]")
{
	// Reference manual pp. 389-392: the advanced editor's display shows the fade out event and the fade in event with
	// the crossfade area, their fades, and the splice points as handles, with Zoom to Fade and Auto Zoom.
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "ramp.wav";
	std::vector<float> ramp(96000);
	for (size_t i = 0; i < ramp.size(); ++i)
		ramp[i] = static_cast<float>(i) / 96000.0F; // its level says which frame it is
	test::writeWav(file, {ramp, 1, 48000});
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	const uint64_t first = addEvent(app, track, clip, 0);
	const uint64_t second = addEvent(app, track, clip, 36000); // the area is 36000 to 48000
	REQUIRE(app.waitUntil([&app, &media]
		{ return app.call("media.peaks", {{"media", media}, {"pixels", 16}}).at("status") == "ready"; }));
	app.call("event.crossfade", {{"events", {first, second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({first, second});
	run(app, "audio.crossfade", "#crossfade-editor");
	const std::string area = "#crossfade-area-display";
	const auto wave = [&app, &area](const char* kind) { return waveIn(app, area + " waveform." + kind); };
	REQUIRE(
		app.waitUntil([&wave] { return wave("unfaded.in") != nullptr && !wave("unfaded.in")->channels().empty(); }));

	// The dialog fits on the smallest window the app is tested in.
	{
		Rml::Element* dialog = rmlElement(app, "#crossfade-editor");
		REQUIRE(dialog != nullptr);
		CHECK(dialog->GetScrollHeight() <= 684.0F);
	}

	// The view is the area with half its length around it: the area is the middle half. The events show their parts
	// in view: the fade out event up to the area's end, the fade in event from its start.
	CHECK(checked(app, "#crossfade-auto-zoom"));
	CHECK(rangeAttr(app, area, "area").first == Catch::Approx(0.25));
	CHECK(rangeAttr(app, area, "area").second == Catch::Approx(0.75));
	CHECK(rangeAttr(app, area, "out-span").first == Catch::Approx(0.0));
	CHECK(rangeAttr(app, area, "out-span").second == Catch::Approx(0.75));
	CHECK(rangeAttr(app, area, "in-span").first == Catch::Approx(0.25));
	CHECK(rangeAttr(app, area, "in-span").second == Catch::Approx(1.0));
	// Their waveforms: the fade out event's frames 30000 to 48000, the fade in event's 0 to 18000.
	CHECK(columnPeak(wave("unfaded.out"), false) == Catch::Approx(30000.0 / 96000.0).margin(0.002));
	CHECK(columnPeak(wave("unfaded.out"), true) == Catch::Approx(0.5).margin(0.002));
	CHECK(columnPeak(wave("unfaded.in"), false) == Catch::Approx(0.0).margin(0.002));
	CHECK(columnPeak(wave("unfaded.in"), true) == Catch::Approx(18000.0 / 96000.0).margin(0.002));
	CHECK(wave("unfaded.out")->span().start == Catch::Approx(0.0));
	CHECK(wave("unfaded.out")->span().length == Catch::Approx(0.75));
	// The fades' curves over the whole area, and their splice points in the middle with a handle each.
	const ui::Curve* fadeOut = curveOf(app, area + " curve.line.out");
	const ui::Curve* fadeIn = curveOf(app, area + " curve.line.in");
	REQUIRE(fadeOut != nullptr);
	REQUIRE(fadeIn != nullptr);
	CHECK(fadeOut->points().front().position == Catch::Approx(0.25));
	CHECK(fadeOut->points().front().value == Catch::Approx(1.0));
	CHECK(fadeOut->points().back().position == Catch::Approx(0.75));
	CHECK(fadeOut->points().back().value == Catch::Approx(0.0));
	CHECK(fadeIn->points().front().value == Catch::Approx(0.0));
	CHECK(fadeIn->points().back().value == Catch::Approx(1.0));
	const ui::Waveform* fadedOut = wave("faded.out");
	REQUIRE(fadedOut != nullptr);
	CHECK(fadedOut->volume().gain * engine::curveGain(fadedOut->volume().points, 0.0) == Catch::Approx(1.0));
	for (const char* side : {"out", "in"})
	{
		const ui::Curve* handle = curveOf(app, area + " curve.handles." + side);
		REQUIRE(handle != nullptr);
		REQUIRE(handle->points().size() == 4);
		CHECK(handle->points()[0].position == Catch::Approx(0.5));
	}

	// Zoom In halves the view around its middle: the area fills it. Zoom Out twice shows it in the middle quarter; the
	// arrows scroll a quarter of the view; Zoom to Fade fits it again.
	click(app, "#crossfade-zoom-in");
	CHECK(rangeAttr(app, area, "area").first == Catch::Approx(0.0));
	CHECK(rangeAttr(app, area, "area").second == Catch::Approx(1.0));
	click(app, "#crossfade-zoom-out");
	click(app, "#crossfade-zoom-out");
	CHECK(rangeAttr(app, area, "area").first == Catch::Approx(0.375));
	CHECK(rangeAttr(app, area, "area").second == Catch::Approx(0.625));
	click(app, "#crossfade-scroll-right");
	CHECK(rangeAttr(app, area, "area").first == Catch::Approx(0.375 - 0.25));
	click(app, "#crossfade-zoom-fade");
	CHECK(rangeAttr(app, area, "area").first == Catch::Approx(0.25));
	CHECK(rangeAttr(app, area, "area").second == Catch::Approx(0.75));
	// The curve goes beyond the display when zoomed in; the waveform keeps its peaks for the part in view.
	click(app, "#crossfade-zoom-in");
	click(app, "#crossfade-zoom-in");
	CHECK(fadeOut->points().front().position < 0.0);
	CHECK(columnPeak(wave("unfaded.out"), false) > 30000.0 / 96000.0);
	click(app, "#crossfade-zoom-fade");

	// Auto Zoom fits the view after a nudge; without it the view stays where it is.
	choose(app, "#crossfade-nudge-range", 2);
	click(app, "#crossfade-nudge-out-left");
	REQUIRE(app.waitUntil([&app] { return commands(app, "crossfade.nudge").size() == 1; }));
	CHECK(app.waitUntil([&app, &area] { return rangeAttr(app, area, "area").second == Catch::Approx(0.75); }));
	click(app, "#crossfade-auto-zoom");
	CHECK_FALSE(checked(app, "#crossfade-auto-zoom"));
	click(app, "#crossfade-nudge-out-left");
	REQUIRE(app.waitUntil([&app] { return commands(app, "crossfade.nudge").size() == 2; }));
	CHECK(app.waitUntil([&app, &area] { return rangeAttr(app, area, "area").second < 0.7; }));
	click(app, "#crossfade-auto-zoom");
	CHECK(rangeAttr(app, area, "area").second == Catch::Approx(0.75));
}

TEST_CASE("a drag of a splice point's handle in the crossfade display edits its Overlap field", "[ui]")
{
	// Reference manual pp. 390-392: the Overlap controls move the splice points; equal gain and Symmetric Fades link
	// the fades', Custom lets each have its own, and the Splice Point Offset shows their distance.
	test::UiApp app({900, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const Events events(app);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {events.first, events.second}}});
	REQUIRE(
		app.waitUntil([&display] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	const std::string area = "#crossfade-area-display";
	const auto overlap = [&app](const char* side)
	{ return std::stod(element(app, std::string("#crossfade-") + side + "-overlap").at("value").get<std::string>()); };
	const auto splice = [&app, &area](const char* side)
	{ return std::stod(attributes(app, area).at(std::string(side) + "-splice").get<std::string>()); };
	const auto handleAt = [&app, &area](const char* side)
	{ return curveOf(app, area + " curve.handles." + side)->points().at(0).position; };

	// Equal gain: both fades' splice points move, at 0.5 in the middle of the area, which is the middle half.
	CHECK(handleAt("in") == Catch::Approx(0.5));
	app.ui().drag(std::nullopt, pointIn(app, area, 0.5, 0.95), pointIn(app, area, 0.6, 0.95));
	CHECK(overlap("in") == Catch::Approx(70.0).margin(1.0));
	CHECK(overlap("out") == Catch::Approx(overlap("in")));
	CHECK(splice("in") == Catch::Approx(0.7).margin(0.01));
	CHECK(splice("out") == Catch::Approx(splice("in")));
	CHECK(handleAt("in") == Catch::Approx(0.6).margin(0.005));
	CHECK(attributes(app, "#crossfade-in-display").at("splice").get<std::string>() ==
		attributes(app, area).at("in-splice").get<std::string>());

	// Custom: each fade's own, and the Splice Point Offset shows the distance. The handle nearer to the mouse is the
	// one grabbed.
	choose(app, "#crossfade-mode", 2);
	type(app, "#crossfade-out-overlap", "25");
	CHECK(handleAt("out") == Catch::Approx(0.375).margin(0.005));
	app.ui().drag(std::nullopt, pointIn(app, area, 0.375, 0.95), pointIn(app, area, 0.45, 0.95));
	CHECK(overlap("out") == Catch::Approx(40.0).margin(1.0));
	CHECK(overlap("in") == Catch::Approx(70.0).margin(1.0));
	CHECK(std::stod(attributes(app, "#crossfade-splice-offset").at("value").get<std::string>()) ==
		Catch::Approx(overlap("out") - overlap("in")));

	// OK sends the splice points the drags made.
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	const Json crossfade = eventOf(app, events.second).at("crossfade");
	CHECK(crossfade.at("splicePoint").get<double>() == Catch::Approx(0.7).margin(0.01));
	CHECK(crossfade.at("outSplicePoint").get<double>() == Catch::Approx(0.4).margin(0.01));
}

namespace
{
	// Where an event is, in project samples, as event.get tells.
	Json whereIs(test::UiApp& app, uint64_t id)
	{
		return app.call("event.get", {{"events", {id}}}).at("events").at(0);
	}

	// The crossfade display of an editor open on the two default events, and the helpers its tests share.
	struct CrossfadeEditor
	{
		explicit CrossfadeEditor(test::UiApp& app) : display(app.appUi().showProject()), events(app)
		{
			REQUIRE(app.waitUntil([this] { return display.project().at("audioEvents").size() == 2; }));
			app.call("event.crossfade", {{"events", {events.first, events.second}}});
			REQUIRE(app.waitUntil(
				[this] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
			display.select({events.first, events.second});
			run(app, "audio.crossfade", "#crossfade-editor");
		}

		ui::EventDisplay& display;
		Events events;
	};

	double fieldNumber(test::UiApp& app, const char* id)
	{
		return std::stod(element(app, id).at("value").get<std::string>());
	}
}

TEST_CASE("the length handles of the crossfade display resize the fades and keep their splice points", "[ui]")
{
	// Reference manual pp. 394-395: dragging a fade's length handle in the crossfade display is a change of its
	// Length field, with Symmetric Fades both, and the splice point stays where it is in the project. The events
	// overlap from 36000 to 48000, the middle half of the display.
	test::UiApp app({900, 700});
	const CrossfadeEditor editor(app);
	const std::string area = "#crossfade-area-display";
	const auto handle = [&app, &area](const char* side, size_t index)
	{ return curveOf(app, area + " curve.handles." + side)->points().at(index); };

	// Each fade has its splice point, length, resize and middle handle: a fade out's length handle at the top where
	// its stretch starts, its resize handle at the bottom where the area ends.
	CHECK(handle("out", 1).position == Catch::Approx(0.25));
	CHECK(handle("out", 1).value == Catch::Approx(1.0));
	CHECK(handle("out", 2).position == Catch::Approx(0.75));
	CHECK(handle("out", 2).value == Catch::Approx(0.0));
	CHECK(handle("in", 1).position == Catch::Approx(0.75));
	CHECK(handle("in", 2).position == Catch::Approx(0.25));
	CHECK(handle("in", 3).position == Catch::Approx(0.5));
	CHECK(handle("in", 3).value == Catch::Approx(0.5));

	// The middle handle is on the curve at the splice point: 0.71 of the full gain in equal power.
	choose(app, "#crossfade-mode", 1);
	CHECK(handle("in", 3).value == Catch::Approx(std::sqrt(0.5)).margin(0.01));
	CHECK(handle("out", 3).value == Catch::Approx(std::sqrt(0.5)).margin(0.01));
	choose(app, "#crossfade-mode", 2);
	CHECK(fieldNumber(app, "#crossfade-out-length") == Catch::Approx(250.0));
	// The fade out's length handle from 0.25 to 0.4 of the display: 39600, so the fade is 8400 samples, 175 ms, and
	// its splice point, at 42000, is 0.2857 of it. The other fade is as it was and the view stays.
	app.ui().drag(std::nullopt, pointIn(app, area, 0.25, 0.95), pointIn(app, area, 0.4, 0.95));
	CHECK(fieldNumber(app, "#crossfade-out-length") == Catch::Approx(175.0).margin(0.6));
	CHECK(fieldNumber(app, "#crossfade-out-overlap") == Catch::Approx(28.6).margin(0.3));
	CHECK(fieldNumber(app, "#crossfade-in-length") == Catch::Approx(250.0));
	CHECK(fieldNumber(app, "#crossfade-in-overlap") == Catch::Approx(50.0));
	CHECK(rangeAttr(app, area, "area").first == Catch::Approx(0.25));
	CHECK(rangeAttr(app, area, "out-fade").first == Catch::Approx(0.4).margin(0.002));
	CHECK(handle("out", 1).position == Catch::Approx(0.4).margin(0.002));

	// With Symmetric Fades the fade in's length handle sets both: 175 ms from 36000 to 44400, the splice points
	// equal.
	click(app, "#crossfade-symmetric");
	app.ui().drag(std::nullopt, pointIn(app, area, 0.75, 0.95), pointIn(app, area, 0.6, 0.95));
	CHECK(fieldNumber(app, "#crossfade-in-length") == Catch::Approx(175.0).margin(0.6));
	CHECK(fieldNumber(app, "#crossfade-out-length") == Catch::Approx(fieldNumber(app, "#crossfade-in-length")));
	CHECK(fieldNumber(app, "#crossfade-in-overlap") == Catch::Approx(71.4).margin(0.3));
	CHECK(fieldNumber(app, "#crossfade-out-overlap") == Catch::Approx(fieldNumber(app, "#crossfade-in-overlap")));

	// OK sends the lengths the handles made: 175 ms is 8400 frames for both fades, with the same splice points.
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	const Json crossfade = eventOf(app, editor.events.second).at("crossfade");
	CHECK(crossfade.at("length").get<int64_t>() == Catch::Approx(8400).margin(48));
	CHECK(crossfade.at("outLength").get<int64_t>() == Catch::Approx(8400).margin(48));
	CHECK(crossfade.at("outSplicePoint").get<double>() == Catch::Approx(0.7143).margin(0.01));
	CHECK(crossfade.at("splicePoint").get<double>() == Catch::Approx(0.7143).margin(0.01));

	// A fade is never longer than the overlap, nor shorter than a tenth of a millisecond.
	run(app, "audio.crossfade", "#crossfade-editor");
	click(app, "#crossfade-symmetric");
	app.ui().drag(std::nullopt, pointIn(app, area, 0.6, 0.95), pointIn(app, area, 0.99, 0.95));
	CHECK(fieldNumber(app, "#crossfade-in-length") == Catch::Approx(250.0));
	app.ui().drag(std::nullopt, pointIn(app, area, 0.75, 0.95), pointIn(app, area, 0.05, 0.95));
	CHECK(fieldNumber(app, "#crossfade-in-length") == Catch::Approx(0.1).margin(0.05));
	CHECK(fieldNumber(app, "#crossfade-out-length") == Catch::Approx(0.1).margin(0.05));
}

TEST_CASE("the resize and middle handles of the crossfade display resize the area and move the fade", "[ui]")
{
	// Reference manual pp. 393-395: the right handle of the fade out and the left handle of the fade in resize the
	// crossfade area, with Symmetric Fades both ends the same amount in; the middle handle moves the fade. Each is
	// a crossfade.nudge, applied when the mouse is released.
	test::UiApp app({900, 700});
	const CrossfadeEditor editor(app);
	const std::string area = "#crossfade-area-display";
	const auto& events = editor.events;
	const auto edge = [&app](uint64_t id, const char* which) { return whereIs(app, id).at(which).get<int64_t>(); };

	// The fade out's resize handle, 0.1 of the display (2400 samples) to the left: the fade out event ends there, to
	// within a pixel of the mouse (40 samples).
	app.ui().drag(std::nullopt, pointIn(app, area, 0.75, 0.05), pointIn(app, area, 0.65, 0.05));
	REQUIRE(app.waitUntil([&] { return edge(events.first, "end") != 48000; }));
	const int64_t end = edge(events.first, "end");
	CHECK(end == Catch::Approx(45600).margin(100));
	CHECK(edge(events.second, "start") == 36000);
	// The fields that showed the whole overlap show the new one, and the view fits the area again.
	CHECK(app.waitUntil([&app, end]
		{ return fieldNumber(app, "#crossfade-out-length") == Catch::Approx((end - 36000) / 48.0).margin(0.1); }));
	CHECK(rangeAttr(app, area, "area").first == Catch::Approx(0.25));

	// With Symmetric Fades the fade in's resize handle moves the start of the fade in event right and the end of the
	// fade out event left by as much, as one undo step: 0.1 of the view, which is twice the area wide (1920 samples).
	click(app, "#crossfade-symmetric");
	app.ui().drag(std::nullopt, pointIn(app, area, 0.25, 0.05), pointIn(app, area, 0.35, 0.05));
	REQUIRE(app.waitUntil([&] { return edge(events.second, "start") != 36000; }));
	const int64_t start = edge(events.second, "start");
	CHECK(start - 36000 == Catch::Approx(1920).margin(80));
	CHECK(end - edge(events.first, "end") == start - 36000);
	app.call("history.undo");
	CHECK(edge(events.second, "start") == 36000);
	CHECK(edge(events.first, "end") == end);
	app.call("history.redo");
	CHECK(edge(events.second, "start") == start);
	click(app, "#crossfade-symmetric");

	// The middle handle moves the fade, in equal gain both ends: the view is twice the area (5760 samples) wide, and
	// 0.1 of it 1152.
	const int64_t shortEnd = edge(events.first, "end");
	REQUIRE(app.waitUntil([&app, start, shortEnd]
		{ return fieldNumber(app, "#crossfade-out-length") == Catch::Approx((shortEnd - start) / 48.0).margin(0.1); }));
	app.ui().drag(std::nullopt, pointIn(app, area, 0.5, 0.5), pointIn(app, area, 0.6, 0.5));
	REQUIRE(app.waitUntil([&] { return edge(events.second, "start") != start; }));
	CHECK(edge(events.second, "start") - start == Catch::Approx(1152).margin(60));
	CHECK(edge(events.first, "end") - shortEnd == edge(events.second, "start") - start);

	// A move the events can't follow is refused with its reason.
	const int64_t moved = edge(events.second, "start");
	app.ui().drag(std::nullopt, pointIn(app, area, 0.25, 0.05), pointIn(app, area, 0.99, 0.05));
	CHECK(app.waitUntil([&app] { return !element(app, "#crossfade-message").value("text", std::string()).empty(); }));
	CHECK(edge(events.second, "start") == moved);
}

TEST_CASE("the crossfade editor's Select Crossfade buttons show the neighbouring crossfades", "[ui]")
{
	// Reference manual p. 392: Select Crossfade selects the previous or next crossfade area of the track, and Project
	// Selection Follows Fade selects its events in the project window.
	test::UiApp app({900, 700});
	const CrossfadeEditor editor(app);
	const auto& events = editor.events;
	const Json project = app.call("project.get");
	const uint64_t third = addEvent(app, events.track, project.at("clips").at(0).at("id"), 72000);
	app.call("event.crossfade", {{"events", {events.second, third}}});
	REQUIRE(app.waitUntil([&] { return eventOf(app, third).at("crossfade").is_object(); }));
	// The editor shows its crossfade's neighbours: nothing before the first one.
	click(app, "#crossfade-cancel");
	closes(app, "#crossfade-editor");
	editor.display.select({events.first, events.second});
	run(app, "audio.crossfade", "#crossfade-editor");
	CHECK(disabled(app, "#crossfade-select-previous"));
	CHECK_FALSE(disabled(app, "#crossfade-select-next"));

	// Next shows the crossfade of the second and third event: Remove then removes that one.
	click(app, "#crossfade-select-next");
	CHECK(app.waitUntil([&app] { return !disabled(app, "#crossfade-select-previous"); }));
	CHECK(disabled(app, "#crossfade-select-next"));
	// Without Project Selection Follows Fade the selection stays.
	CHECK(editor.display.selection() == std::vector<uint64_t>{events.first, events.second});
	click(app, "#crossfade-select-previous");
	CHECK(app.waitUntil([&app] { return disabled(app, "#crossfade-select-previous"); }));
	click(app, "#crossfade-follows");
	click(app, "#crossfade-select-next");
	REQUIRE(app.waitUntil([&] { return editor.display.selection() == std::vector<uint64_t>{events.second, third}; }));
	click(app, "#crossfade-remove");
	closes(app, "#crossfade-editor");
	CHECK(eventOf(app, third).at("crossfade").is_null());
	CHECK(eventOf(app, events.second).at("crossfade").is_object());
}

TEST_CASE("the crossfade editor's Volume fields set the events' volumes and its slider the audition level", "[ui]")
{
	// Reference manual pp. 390, 392: Volume changes the volume of the crossfaded events, as their volume handles do,
	// and the Volume next to the audition buttons sets the audition level.
	test::UiApp app({900, 700});
	const CrossfadeEditor editor(app);
	const auto& events = editor.events;
	CHECK(fieldNumber(app, "#crossfade-out-volume") == Catch::Approx(0.0));
	CHECK(fieldNumber(app, "#crossfade-in-volume") == Catch::Approx(0.0));

	// The audition plays at the level of the slider.
	app.ui().drag(std::nullopt, pointIn(app, "#crossfade-audition-level", 0.98, 0.5),
		pointIn(app, "#crossfade-audition-level", 0.5, 0.5));
	click(app, "#crossfade-play");
	REQUIRE(app.waitUntil([&app] { return !commands(app, "audition.start").empty(); }));
	CHECK(commands(app, "audition.start").back().at("level").get<double>() == Catch::Approx(0.5).margin(0.15));

	// Only a volume that was edited is sent, with the crossfade, as one undo step; a number out of range is refused.
	type(app, "#crossfade-in-volume", "-6.5");
	type(app, "#crossfade-out-volume", "9");
	click(app, "#crossfade-ok");
	CHECK(app.waitUntil([&app] { return !element(app, "#crossfade-message").value("text", std::string()).empty(); }));
	CHECK(open(app, "#crossfade-editor"));
	type(app, "#crossfade-out-volume", "0.0");
	click(app, "#crossfade-ok");
	closes(app, "#crossfade-editor");
	CHECK(eventOf(app, events.second).at("volume").get<double>() == Catch::Approx(-6.5));
	CHECK(eventOf(app, events.first).at("volume").get<double>() == Catch::Approx(0.0));
	app.call("history.undo");
	CHECK(eventOf(app, events.second).at("volume").get<double>() == Catch::Approx(0.0));
}
