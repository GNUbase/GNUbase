// SPDX-License-Identifier: GPL-3.0-or-later
// The chord track in the project window (#173, #933, docs/features/chord-track.md), driven with ui::Automation as
// MCP's UI tools drive it: Add Track's Chord page, the chord events on the chord track's lane, drawn, typed, dragged
// and erased, the scale lane, the track list's chord track controls, the Inspector's chord settings and the Chord
// Track menu's dialogs.
#include "testutils/testutils.h"
#include "uiapp.h"

#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/eventdisplay.h"
#include "ui/rmlui.h"
#include "ui/transposetrack.h"

#include <RmlUi/Core/Core.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;

	// The project window at a dp ratio of 0.5.
	struct Window
	{
		Window() : display(app.appUi().showProject())
		{
			app.setDpRatio(0.5F);
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			return app.call(command, parameters);
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		Json element(const std::string& selector)
		{
			const Json found = elements(selector);
			REQUIRE(found.size() == 1);
			return found[0];
		}

		bool hasClass(const std::string& selector, const std::string& name)
		{
			const Json classes = element(selector).value("classes", Json::array());
			return std::find(classes.begin(), classes.end(), name) != classes.end();
		}

		void click(const std::string& selector, int count = 1)
		{
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void type(const std::string& text)
		{
			app.ui().key(std::nullopt, "Mod+A");
			app.ui().text(std::nullopt, text);
			app.ui().key(std::nullopt, "Enter");
		}

		Json events() { return call("chord.get").at("events"); }

		// Waits until an attribute of an element, such as what a field shows, has a value.
		bool shows(const std::string& selector, const std::string& value, const char* attribute = "value")
		{
			return app.waitUntil(
				[&] { return element(selector).at("attributes").value(attribute, std::string()) == value; });
		}

		// Chooses in a list with the arrow keys, from what it shows.
		void choose(const std::string& selector, const std::string& key, int times = 1)
		{
			click(selector);
			for (int i = 0; i < times; ++i)
				app.ui().key(std::nullopt, key);
			click(selector);
		}

		// The parameters of the commands that ran, oldest first (engine.commandLog), by name.
		Json ran(const std::string& command)
		{
			Json found = Json::array();
			const Json log = call("engine.commandLog");
			for (const Json& each : log.at("commands"))
				if (each.at("command") == command)
					found.push_back(each.at("parameters"));
			return found;
		}

		// Drags with the left button from an element, or a point of the window, to another; held are the modifiers.
		void drag(const ui::Target& from, const ui::Target& to, const std::vector<std::string>& held = {})
		{
			app.ui().press(std::nullopt, from, ui::MouseButton::Left);
			auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
			REQUIRE(clock != nullptr);
			clock->advance(1.0); // past the drag delay, as Automation::drag does
			app.ui().move(std::nullopt, to);
			app.shell().step(std::chrono::milliseconds(0));
			app.ui().release(std::nullopt, to, ui::MouseButton::Left, held);
			app.shell().step(std::chrono::milliseconds(0));
		}

		test::UiApp app{{1000, 600}};
		ui::EventDisplay& display;
	};
}

TEST_CASE("Add Track adds the chord track once", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const auto elements = [&app](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements"); };
	const auto click = [&app](const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	click("#add-track");
	REQUIRE(app.waitUntil([&] { return !elements("#add-track-dialog").empty(); }));
	// The list scrolls: Chord is below Signature, Arranger and Transpose.
	click("#type-signature");
	for (int i = 0; i < 3; ++i)
		app.ui().key(std::nullopt, "Down");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(elements("#track-types").at(0).at("attributes").at("value") == "chord");
	CHECK(elements("#track-name").empty());
	click("#add-track-confirm");
	REQUIRE(app.waitUntil([&] { return app.call("chord.get").at("track") != 0; }));

	// Once: a second chord track isn't added, and the dialog says why.
	const auto chordTracks = [&app]
	{
		const Json tracks = app.call("project.get").at("tracks");
		return std::count_if(
			tracks.begin(), tracks.end(), [](const Json& track) { return track.at("type") == "chord"; });
	};
	if (elements("#add-track-dialog").empty())
	{
		click("#add-track");
		REQUIRE(app.waitUntil([&] { return !elements("#add-track-dialog").empty(); }));
	}
	click("#type-signature");
	for (int i = 0; i < 3; ++i)
		app.ui().key(std::nullopt, "Down");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(elements("#track-types").at(0).at("attributes").at("value") == "chord");
	click("#add-track-confirm");
	CHECK(app.waitUntil([&] { return !elements("#add-track-message").at(0).value("text", std::string()).empty(); }));
	INFO(elements("#add-track-message").dump());
	CHECK(chordTracks() == 1);
}

TEST_CASE("the chord track's lane draws, types and erases chord events", "[ui]")
{
	Window window;
	window.call("track.add", {{"type", "chord"}});
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".chord-row", "hidden"); }));

	// The draw tool adds an undefined chord at the nearest bar and opens it: Enter takes the chord typed.
	window.display.setTool(ui::Tool::Draw);
	window.click(".chord-row");
	REQUIRE(window.app.waitUntil([&] { return window.events().size() == 1; }));
	CHECK(window.events()[0].at("chord") == "X");
	CHECK(window.events()[0].at("position").get<int64_t>() % (4 * g_quarter) == 0);
	REQUIRE(window.app.waitUntil([&] { return window.hasClass(".chord-field", "shown"); }));
	window.type("Am7");
	REQUIRE(window.app.waitUntil([&] { return window.events()[0].at("chord") == "Am7"; }));
	CHECK(window.app.waitUntil([&] { return window.element(".chord-event").value("text", std::string()) == "Am7"; }));

	// The erase tool removes the event clicked.
	window.display.setTool(ui::Tool::Erase);
	window.click(".chord-event");
	CHECK(window.app.waitUntil([&] { return window.events().empty(); }));
}

TEST_CASE("a chord event drags to the nearest bar and a double click opens it in the chord editor", "[ui]")
{
	Window window;
	window.call("track.add", {{"type", "chord"}});
	window.call("chord.add", {{"position", 0}, {"chord", "C"}});
	REQUIRE(window.app.waitUntil([&] { return window.elements(".chord-event").size() == 1; }));
	window.display.setTool(ui::Tool::ObjectSelection);
	// Three fifths of a bar (1.2 seconds at 120 BPM) to the right: onto the second bar's line.
	const Json box = window.element(".chord-event").at("box");
	const double x = box.at("x").get<double>() + (box.at("width").get<double>() / 2.0);
	const double y = box.at("y").get<double>() + (box.at("height").get<double>() / 2.0);
	const double across = 1.2 / window.display.view().scale * 0.5; // pixels, at a dp ratio of 0.5
	const double bar = 2.0 / window.display.view().scale * 0.5;    // pixels
	const ui::Point to{static_cast<int>(std::lround(x + across)), static_cast<int>(std::lround(y))};
	const auto followed = [&]
	{
		return std::abs(window.element(".chord-event").at("box").at("x").get<double>() -
				   (box.at("x").get<double>() + bar)) < 2.0;
	};
	// While the button is down, the event follows the mouse to the nearest bar; the release moves it (#1696).
	window.app.ui().press(std::nullopt, {".chord-event", 0, std::nullopt}, ui::MouseButton::Left);
	window.app.ui().move(std::nullopt, {"", 0, to});
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.app.waitUntil(followed));
	CHECK(window.events().at(0).at("position") == 0);
	window.app.ui().release(std::nullopt, {"", 0, to}, ui::MouseButton::Left);
	REQUIRE(window.app.waitUntil([&] { return window.events().at(0).at("position") == 4 * g_quarter; }));
	CHECK(followed());

	// Reference manual p. 1321.
	window.click(".chord-event", 2);
	REQUIRE(window.app.waitUntil([&] { return window.app.appUi().docking().showing("chordEditor"); }));
	CHECK(!window.hasClass(".chord-field", "shown"));
	REQUIRE(window.shows("#chord-editor-text", "C"));
	window.click("#chord-editor-text");
	window.type("G7/B");
	CHECK(window.app.waitUntil([&] { return window.events().at(0).at("chord") == "G7/B"; }));
}

TEST_CASE("a double click on a scale event opens the keyboard that edits it", "[ui]")
{
	// Reference manual p. 1331 (#3372).
	Window window;
	window.call("chord.add", {{"position", 0}, {"chord", "C"}});
	window.call("chord.add", {{"position", 0}, {"scale", "D dorian"}});
	window.call("chord.add", {{"position", 4 * g_quarter}, {"scale", "C major"}});
	window.call("chord.setTrack", {{"showScales", true}});
	REQUIRE(window.app.waitUntil([&] { return window.elements(".scale-event").size() == 2; }));
	window.display.setTool(ui::Tool::ObjectSelection);
	const Json scales = window.call("chord.get").at("scales");
	window.click(".scale-event[event=\"" + std::to_string(scales[0].at("id").get<uint64_t>()) + "\"]", 2);
	const auto lit = [&window](const std::string& part, const std::string& value)
	{
		const std::string button = "#chord-editor-content [part=" + part + "][value=\"" + value + "\"]";
		return window.app.waitUntil(
			[&] { return window.elements(button).size() == 1 && window.hasClass(button, "checked"); });
	};
	REQUIRE(lit("root", "2"));
	CHECK(lit("scale", "dorian"));
	// What only chords have is not there.
	for (const char* name : {"add", "list", "proximity", "circle", "detected", "midi"})
		CHECK(window.hasClass("#chord-editor-" + std::string(name), "hidden"));
	CHECK(!window.element("#chord-editor-text").value("visible", true));
	const auto played = [&window](int pitch)
	{
		return window.hasClass(
			"#chord-editor-keyboard .chord-pads-key[pitch=\"" + std::to_string(pitch) + "\"]", "played");
	};
	CHECK((played(60) && played(62) && played(64) && played(65) && played(67) && played(69) && played(71)));
	CHECK(!played(61));

	// A key is the root note, and the keyboard shows the scale's notes.
	const auto scale = [&window](size_t index) { return window.call("chord.get").at("scales")[index].at("scale"); };
	window.click("#chord-editor-keyboard .chord-pads-key[pitch=\"64\"]");
	REQUIRE(window.app.waitUntil([&] { return scale(0) == "E dorian"; }));
	REQUIRE(lit("root", "4"));
	CHECK(window.app.waitUntil([&] { return played(61) && !played(60); }));
	window.click("#chord-editor-content [part=scale][value=minorPentatonic]");
	REQUIRE(window.app.waitUntil([&] { return scale(0) == "E minorPentatonic"; }));
	CHECK(window.app.waitUntil([&] { return !played(61); }));
	window.click("#chord-editor-content [part=root][value=\"0\"]");
	REQUIRE(window.app.waitUntil([&] { return scale(0) == "C minorPentatonic"; }));
	// The next scale event, and back to chords.
	window.click("#chord-editor-next");
	REQUIRE(lit("scale", "major"));
	CHECK(scale(1) == "C major");
	window.click(".chord-event");
	REQUIRE(lit("type", "maj"));
	CHECK(!window.hasClass("#chord-editor-list", "hidden"));
}

TEST_CASE("chord events dropped on a chord generator's keys or on a chord pad are assigned there", "[ui]")
{
	// Reference manual pp. 1336-1337 (#3372).
	Window window;
	window.app.appUi().docking().open("inspector");
	for (const auto& [bar, name] : {std::pair{int64_t{0}, "C"}, std::pair{int64_t{1}, "F"}, std::pair{int64_t{2}, "G"}})
		window.call("chord.add", {{"position", bar * 4 * g_quarter}, {"chord", name}});
	const Json midi = window.call("track.add", {{"type", "midi"}});
	const auto track = midi.at("track").at("id").get<uint64_t>();
	window.call("channel.set",
		{{"channel", midi.at("channel").at("id")}, {"midiInserts", {{"slots", {{{"effect", "chordGenerator"}}}}}}});
	const std::string row = "#track-list listitem[value=\"" + std::to_string(track) + "\"] .track-name";
	REQUIRE(window.app.waitUntil(
		[&] { return window.elements(row).size() == 1 && window.elements(".chord-event").size() == 3; }));
	window.display.setTool(ui::Tool::ObjectSelection);
	window.click(row);
	const std::string slot = ".inspector [section=midiInserts] .midi-effect-slot[slot=\"0\"]";
	REQUIRE(window.app.waitUntil([&] { return window.elements(slot + " .midi-effect-keys").size() == 1; }));
	for (const char* section : {"basics", "routing", "modifiers"}) // so that the slot fits in the window
		window.click(".inspector [section=" + std::string(section) + "] .section-header");
	window.click(slot + " .midi-effect-edit");
	REQUIRE(window.hasClass(slot, "open"));
	const auto key = [&slot](int pitch) { return slot + " .chord-pads-key[pitch=\"" + std::to_string(pitch) + "\"]"; };
	REQUIRE(window.app.waitUntil([&] { return window.element(key(48)).value("visible", false); }));

	// Two of them, the first onto the key under the mouse.
	const auto on = [&window](size_t index)
	{ return ".chord-event[event=\"" + std::to_string(window.events()[index].at("id").get<uint64_t>()) + "\"]"; };
	window.click(on(0));
	window.app.ui().click(std::nullopt, {on(1), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	REQUIRE(window.app.waitUntil([&] { return window.elements(".chord-event.selected").size() == 2; }));
	window.drag({on(1), 0, std::nullopt}, {key(48), 0, std::nullopt});
	const auto chords = [&window]
	{
		std::vector<std::pair<int, std::string>> found;
		const Json project = window.call("project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.contains("midiInserts"))
				for (const Json& chord : channel.at("midiInserts").at("slots")[0].value("chords", Json::array()))
					found.emplace_back(chord.at("key").get<int>(), chord.at("chord").get<std::string>());
		return found;
	};
	using Chords = std::vector<std::pair<int, std::string>>;
	REQUIRE(window.app.waitUntil([&] { return chords() == Chords{{48, "C"}, {49, "F"}}; }));
	CHECK(
		window.app.waitUntil([&] { return window.hasClass(key(48), "played") && window.hasClass(key(49), "played"); }));
	CHECK(window.element(key(48)).at("attributes").at("title").get<std::string>().find("C") != std::string::npos);
	CHECK(!window.hasClass(key(50), "played"));
	// They stay where they are on the chord track, and make no part.
	CHECK(window.events()[1].at("position") == 4 * g_quarter);
	CHECK(window.call("project.get").at("midiParts").empty());
	// Remove Chords.
	window.click(slot + " .midi-effect-clear");
	CHECK(window.app.waitUntil([&] { return chords().empty() && !window.hasClass(key(48), "played"); }));

	// Onto the third chord pad: it and the next one get the chords.
	window.app.keys().run("window.chordPads", Json::object(), window.app.main(), nullptr);
	const auto pad = [](int index) { return ".chord-pad[pad=\"" + std::to_string(index) + "\"]"; };
	REQUIRE(window.app.waitUntil([&] { return window.elements(pad(2)).size() == 1; }));
	window.app.shell().step(std::chrono::milliseconds(0));
	const std::string first = window.call("chordPads.get").at("pads")[0].at("chord").get<std::string>();
	window.drag({on(0), 0, std::nullopt}, {pad(2), 0, std::nullopt});
	REQUIRE(window.app.waitUntil([&] { return window.ran("chordPads.fromChordTrack").size() == 1; }));
	const Json pads = window.call("chordPads.get").at("pads");
	CHECK(pads[0].at("chord") == first);
	CHECK(pads[2].at("chord") == "C");
	CHECK(pads[3].at("chord") == "F");
	CHECK(window.events()[0].at("position") == 0);
}

TEST_CASE("chord events drop on the chord pads and the Inspector in windows of their own", "[ui]")
{
	// Reference manual pp. 1336-1337 (#3372).
	Window window;
	for (const auto& [bar, name] : {std::pair{int64_t{0}, "C"}, std::pair{int64_t{1}, "F"}})
		window.call("chord.add", {{"position", bar * 4 * g_quarter}, {"chord", name}});
	const Json midi = window.call("track.add", {{"type", "midi"}});
	const Json chordGenerator = {
		{"effect", "chordGenerator"}, {"chords", {{{"key", 72}, {"chord", "G"}, {"pitches", {67, 71, 74}}}}}};
	window.call(
		"channel.set", {{"channel", midi.at("channel").at("id")}, {"midiInserts", {{"slots", {chordGenerator}}}}});
	const std::string row =
		"#track-list listitem[value=\"" + std::to_string(midi.at("track").at("id").get<uint64_t>()) + "\"] .track-name";
	REQUIRE(window.app.waitUntil(
		[&] { return window.elements(row).size() == 1 && window.elements(".chord-event").size() == 2; }));
	window.display.setTool(ui::Tool::ObjectSelection);
	window.click(row);
	const bool inspector = GENERATE(false, true);
	const bool wayland = GENERATE(false, true);
	CAPTURE(inspector, wayland);
	const std::string panel = inspector ? "inspector" : "chordPads";
	const std::string slot = ".inspector [section=midiInserts] .midi-effect-slot[slot=\"0\"]";
	const std::string target = inspector ? slot + " .chord-pads-key[pitch=\"48\"]" : ".chord-pad[pad=\"2\"]";
	ui::Docking& docking = window.app.appUi().docking();
	docking.open(panel);
	docking.setFloating(panel, true);
	const auto found = [&](const std::string& selector)
	{
		const ui::Window* floating = docking.windowOf(panel);
		return floating != nullptr ? window.app.ui().dom(floating->id(), selector, 0).at("elements") : Json::array();
	};
	// An empty slot hides its edit button, and a new inspector's slots are empty until it has read the channel.
	REQUIRE(window.app.waitUntil(
		[&] { return found(inspector ? slot + ":not(.empty) .midi-effect-edit" : target).size() == 1; }));
	const ui::WindowId floating = docking.windowOf(panel)->id();
	const ui::WindowId project = window.app.main().id();
	// The project window below, the panel above it, so that the drag leaves the window.
	docking.setVisible("project", "lower", false);
	const ui::Rect screen = window.app.shell().displays().front().usable;
	window.app.shell().setBounds(project, {screen.x, screen.y + (screen.height / 2), screen.width, screen.height / 2});
	window.app.shell().setBounds(floating, {screen.x, screen.y, screen.width, screen.height / 2});
	window.app.shell().step(std::chrono::milliseconds(0));
	if (inspector)
	{
		const auto click = [&](const std::string& selector)
		{
			window.app.ui().click(floating, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			window.app.shell().step(std::chrono::milliseconds(0));
		};
		for (const char* section : {"basics", "routing", "modifiers"}) // so that the slot fits in the window
			click(".inspector [section=" + std::string(section) + "] .section-header");
		click(slot + " .midi-effect-edit");
	}
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json shown = found(target);
			return shown.size() == 1 && shown[0].value("visible", false);
		}));
	const auto middle = [](const Json& box)
	{
		return ui::Point{static_cast<int>(box.at("x").get<double>() + (box.at("width").get<double>() / 2)),
			static_cast<int>(box.at("y").get<double>() + (box.at("height").get<double>() * 0.8))};
	};
	const Json before = window.events();
	const ui::Target from{".chord-event[event=\"" + before[1].at("id").dump() + "\"]", 0, std::nullopt};
	const ui::Point at = middle(found(target).at(0).at("box"));
	if (wayland)
	{
		window.app.dragAcross(project, from, floating, at);
	}
	else
	{
		// The point in the project window's pixels: captured mouse input stays in the window pressed. Alt puts the
		// chords in place of the generator's.
		const ui::Rect above = window.app.shell().bounds(floating);
		const ui::Rect below = window.app.shell().bounds(project);
		const ui::Size abovePixels = window.app.shell().find(floating)->pixelSize();
		const ui::Size belowPixels = window.app.main().pixelSize();
		const double x = above.x + (static_cast<double>(at.x) * above.width / abovePixels.width);
		const double y = above.y + (static_cast<double>(at.y) * above.height / abovePixels.height);
		const ui::Point to{static_cast<int>(std::lround((x - below.x) * belowPixels.width / below.width)),
			static_cast<int>(std::lround((y - below.y) * belowPixels.height / below.height))};
		window.drag(from, {"", 0, to}, {"alt"});
	}
	const char* const command = inspector ? "chord.toEffect" : "chordPads.fromChordTrack";
	REQUIRE(window.app.waitUntil([&] { return window.ran(command).size() == 1; }));
	const Json sent = window.ran(command)[0];
	CHECK(sent.at("events") == Json::array({before[1].at("id")}));
	CHECK(sent.at(inspector ? "key" : "pad") == (inspector ? 48 : 2));
	if (inspector)
		CHECK(sent.at("remap") == !wayland);
	// They stay where they are on the chord track.
	REQUIRE(window.app.waitUntil([&] { return window.app.appUi().binding().waiting() == 0; }));
	CHECK(window.events() == before);
}

TEST_CASE("MIDI parts and audio events dropped on the chord track make chord events", "[ui]")
{
	// Reference manual pp. 1342-1344 (#3372).
	const test::TempDir dir;
	Window window;
	window.call("chord.add", {{"position", 32 * g_quarter}, {"chord", "C"}});
	const auto midi = window.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto audio = window.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const auto part = window.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 8 * g_quarter}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	const auto file = dir.path() / "silence.wav";
	test::writeWav(file, {std::vector<float>(size_t{4} * 48000, 0.0F), 1, 48000});
	const Json media = window.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = window.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const auto event =
		window
			.call("audioEvent.add", {{"track", audio}, {"clip", clip.at("id")}, {"position", 0}, {"length", 4 * 48000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	const auto row = [](uint64_t track) { return "#track-list listitem[value=\"" + std::to_string(track) + "\"]"; };
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json& project = window.display.project();
			return window.elements(row(audio)).size() == 1 && project.is_object() &&
				project.at("audioEvents").size() == 1 && project.at("midiParts").size() == 1;
		}));
	window.display.setTool(ui::Tool::ObjectSelection);
	window.app.shell().step(std::chrono::milliseconds(0));
	// A second into the track at the height of an element.
	const auto at = [&](const std::string& selector, double seconds)
	{
		const Json lanes = window.element(".event-display .events").at("box");
		const Json box = window.element(selector).at("box");
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(
						  std::lround(lanes.at("x").get<double>() + (seconds / window.display.view().scale * 0.5))),
				static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() * 0.75)))}};
	};
	window.drag(at(row(midi), 1.0), at(".chord-row", 1.5));
	REQUIRE(window.app.waitUntil([&] { return window.elements("#create-chord-events-dialog").size() == 1; }));
	window.click("#create-chord-events");
	REQUIRE(window.app.waitUntil([&] { return window.ran("chord.fromMidi").size() == 1; }));
	CHECK(window.ran("chord.fromMidi")[0].at("parts") == Json{part});
	REQUIRE(window.app.waitUntil([&] { return window.elements("#create-chord-events-dialog").empty(); }));
	window.drag(at(row(audio), 1.0), at(".chord-row", 1.5));
	REQUIRE(window.app.waitUntil([&] { return window.ran("chord.fromAudio").size() == 1; }));
	CHECK(window.ran("chord.fromAudio")[0].at("events") == Json{event});
	// Neither moved.
	const Json project = window.call("project.get");
	CHECK(project.at("midiParts")[0].at("position") == 0);
	CHECK(project.at("audioEvents")[0].at("position") == 0);
	CHECK(window.ran("event.move").empty());
}

TEST_CASE("with Show Scales, a scale event follows the mouse to the nearest bar and moves on the release", "[ui]")
{
	Window window;
	window.call("track.add", {{"type", "chord"}});
	window.call("chord.add", {{"position", 0}, {"scale", "D dorian"}});
	window.call("chord.setTrack", {{"showScales", true}});
	REQUIRE(window.app.waitUntil([&] { return window.elements(".scale-event").size() == 1; }));
	window.display.setTool(ui::Tool::ObjectSelection);
	// Three fifths of a bar (1.2 seconds at 120 BPM) to the right: onto the second bar's line.
	const Json box = window.element(".scale-event").at("box");
	const double x = box.at("x").get<double>() + (box.at("width").get<double>() / 2.0);
	const double y = box.at("y").get<double>() + (box.at("height").get<double>() / 2.0);
	const double across = 1.2 / window.display.view().scale * 0.5; // pixels, at a dp ratio of 0.5
	const double bar = 2.0 / window.display.view().scale * 0.5;    // pixels
	const ui::Point to{static_cast<int>(std::lround(x + across)), static_cast<int>(std::lround(y))};
	const auto followed = [&]
	{
		return std::abs(window.element(".scale-event").at("box").at("x").get<double>() -
				   (box.at("x").get<double>() + bar)) < 2.0;
	};
	const auto position = [&window] { return window.call("chord.get").at("scales").at(0).at("position"); };
	// While the button is down, the event follows the mouse to the nearest bar, as chord events do; the release moves
	// it (#1757).
	window.app.ui().press(std::nullopt, {".scale-event", 0, std::nullopt}, ui::MouseButton::Left);
	window.app.ui().move(std::nullopt, {"", 0, to});
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.app.waitUntil(followed));
	CHECK(position() == 0);
	window.app.ui().release(std::nullopt, {"", 0, to}, ui::MouseButton::Left);
	REQUIRE(window.app.waitUntil([&] { return position() == 4 * g_quarter; }));
	CHECK(followed());
	CHECK(window.call("chord.get").at("scales").at(0).at("scale") == "D dorian");
}

TEST_CASE("Project > Chord Track converts chords to MIDI and back, the Inspector sets Follow Chord Track", "[ui]")
{
	Window window;
	window.app.appUi().docking().open("inspector");
	window.app.shell().step(std::chrono::milliseconds(0));
	const auto track = window.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	window.call("chord.add", {{"position", 0}, {"chord", "C"}});
	window.call("chord.add", {{"position", 4 * g_quarter}, {"chord", "Am"}});
	const std::string row = "#track-list listitem[value=\"" + std::to_string(track) + "\"] .track-name";
	REQUIRE(window.app.waitUntil([&] { return window.elements(row).size() == 1; }));
	window.click(row);
	const auto parts = [&]
	{
		Json found = Json::array();
		const Json project = window.call("project.get");
		for (const Json& part : project.at("midiParts"))
			if (part.at("track") == track)
				found.push_back(part);
		return found;
	};
	// The MIDI Inserts and MIDI Sends sections close, so that the Chords section fits in the window.
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".inspector [section=midiSends]", "unavailable"); }));
	window.click(".inspector [section=midiInserts] .section-header");
	window.click(".inspector [section=midiSends] .section-header");
	REQUIRE(window.hasClass(".inspector [section=midiInserts]", "collapsed"));
	REQUIRE(window.hasClass(".inspector [section=midiSends]", "collapsed"));

	// Chords to MIDI: the voicings on the selected track, which then follows the chord track with Voicings.
	window.app.keys().run("track.chordsToMidiSelected", Json::object(), window.app.main(), nullptr);
	REQUIRE(window.app.waitUntil([&] { return parts().size() == 1; }));
	CHECK(parts()[0].at("notes").size() == 8);
	const std::string follow = ".inspector select[control=followChords]";
	REQUIRE(
		window.app.waitUntil([&] { return window.element(follow).at("attributes").value("value", "") == "voicings"; }));

	// The Inspector's Follow Chord Track: Root Notes, just above Voicings.
	window.click(follow);
	window.app.ui().key(std::nullopt, "Up");
	window.click(follow);
	CHECK(window.app.waitUntil([&] { return window.call("chord.get").at("follow")[0].at("mode") == "rootNotes"; }));

	// The Inspector's Single Voice shows the voice, This Track's Voicings and the master; Live Input.
	window.call("chord.follow", {{"track", track}, {"mode", "singleVoice"}});
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".inspector [row=followVoice]", "unavailable"); }));
	window.click(".inspector select[control=followVoice]");
	window.app.ui().key(std::nullopt, "Down");
	window.click(".inspector select[control=followVoice]");
	CHECK(window.app.waitUntil([&] { return window.call("chord.get").at("follow")[0].at("voice") == "alto"; }));
	window.click(".inspector select[control=liveInput]");
	window.app.ui().key(std::nullopt, "Down");
	window.click(".inspector select[control=liveInput]");
	CHECK(window.app.waitUntil([&] { return window.call("chord.get").at("follow")[0].at("liveInput") == "chords"; }));

	// Create Chord Events: the dialog's options reach chord.fromMidi, then the chords of the selected track's notes
	// replace those in their range.
	window.call("chord.set", {{"events", {{{"event", window.events()[1].at("id")}, {"chord", "F"}}}}});
	window.app.keys().run("track.createChordEventsSelected", Json::object(), window.app.main(), nullptr);
	REQUIRE(window.app.waitUntil([&] { return window.elements("#create-chord-events-dialog").size() == 1; }));
	window.click("#chord-events-bass");
	window.click("#chord-events-arpeggios");
	window.click("#chord-events-sustain");
	window.click("#chord-events-min-length", 2);
	window.type("120");
	window.click("#create-chord-events");
	CHECK(window.app.waitUntil([&] { return window.events().size() == 2 && window.events()[1].at("chord") == "Am"; }));
	REQUIRE(window.ran("chord.fromMidi").size() == 1);
	CHECK(window.ran("chord.fromMidi")[0] ==
		Json{{"parts", {parts()[0].at("id")}}, {"includeBass", false}, {"includeTensions", true},
			{"detectArpeggios", true}, {"sustainPedal", true}, {"minLength", 120 * (g_quarter / 480)}});

	// Map to Chord Track: the notes move to the chord track's chords for good.
	window.call("chord.follow", {{"track", track}, {"mode", "off"}});
	window.call("chord.set", {{"events", {{{"event", window.events()[1].at("id")}, {"chord", "Dm"}}}}});
	window.app.keys().run("track.mapToChordTrackSelected", Json::object(), window.app.main(), nullptr);
	REQUIRE(window.app.waitUntil([&] { return window.elements("#map-to-chord-track-dialog").size() == 1; }));
	window.click("#map-to-chord-track");
	CHECK(window.app.waitUntil(
		[&]
		{
			const Json notes = parts()[0].at("notes");
			return std::any_of(notes.begin(), notes.end(), [](const Json& note) { return note.at("pitch") == 62; });
		}));
}

TEST_CASE("the Inspector sets an audio track's Single Voice follow", "[ui]")
{
	Window window;
	window.app.appUi().docking().open("inspector");
	window.app.shell().step(std::chrono::milliseconds(0));
	const auto audio = window.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	window.call("chord.add", {{"position", 0}, {"chord", "C"}});
	const std::string row = "#track-list listitem[value=\"" + std::to_string(audio) + "\"] .track-name";
	REQUIRE(window.app.waitUntil([&] { return window.elements(row).size() == 1; }));
	window.click(row);
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".inspector [section=chords]", "unavailable"); }));
	const std::string follow = ".inspector select[control=followChords]";
	const Json options = test::selectOptions(window.app, follow);
	REQUIRE(options.size() == 2);
	CHECK(options[0].at("value") == "off");
	CHECK(options[1].at("value") == "singleVoice");
	CHECK(window.hasClass(".inspector [row=liveInput]", "unavailable"));
	window.click(follow);
	window.app.ui().key(std::nullopt, "Down");
	window.click(follow);
	// The first time, the Follow Chord Track dialog asks, without Analyze Chords, which needs MIDI notes (p. 1341).
	REQUIRE(window.app.waitUntil([&] { return window.elements("#follow-chord-track-dialog").size() == 1; }));
	CHECK(window.elements("#follow-chord-analyze").empty());
	window.click("#follow-chord-track");
	CHECK(window.app.waitUntil(
		[&]
		{
			const Json tracks = window.call("chord.get").at("follow");
			return tracks.size() == 1 && tracks[0].at("mode") == "singleVoice";
		}));
	CHECK(window.call("chord.get").at("follow")[0].at("voice") == "soprano");
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".inspector [row=followVoice]", "unavailable"); }));
	window.click(".inspector select[control=followVoice]");
	window.app.ui().key(std::nullopt, "Down");
	window.click(".inspector select[control=followVoice]");
	CHECK(window.app.waitUntil([&] { return window.call("chord.get").at("follow")[0].at("voice") == "alto"; }));
}

TEST_CASE("the scale lane, the chord track's controls and its Inspector settings", "[ui]")
{
	Window window;
	window.app.appUi().docking().open("inspector");
	window.app.shell().step(std::chrono::milliseconds(0));
	const auto track = window.call("track.add", {{"type", "chord"}}).at("track").at("id").get<uint64_t>();
	const auto midi = window.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const std::string row = "#track-list listitem[value=\"" + std::to_string(track) + "\"]";
	REQUIRE(window.app.waitUntil([&] { return window.elements(row + " button[control=showScales]").size() == 1; }));
	CHECK(window.hasClass(".scale-row", "hidden"));

	// Show Scales: the scale lane, where the draw tool adds a scale event to type.
	window.click(row + " button[control=showScales]");
	REQUIRE(window.app.waitUntil([&] { return window.call("chord.get").at("showScales") == true; }));
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".scale-row", "hidden"); }));
	// The row loses its class before the next layout, so its box is only right a frame later.
	CHECK(window.app.waitUntil(
		[&]
		{
			const Json chordBox = window.element(".chord-row").at("box");
			const Json scaleBox = window.element(".scale-row").at("box");
			return scaleBox.at("y").get<double>() >=
				chordBox.at("y").get<double>() + chordBox.at("height").get<double>() - 1.0;
		}));
	window.display.setTool(ui::Tool::Draw);
	window.click(".scale-row");
	REQUIRE(window.app.waitUntil([&] { return window.call("chord.get").at("scales").size() == 1; }));
	CHECK(window.call("chord.get").at("events").empty());
	REQUIRE(window.app.waitUntil([&] { return window.hasClass(".scale-field", "shown"); }));
	window.type("D dorian");
	CHECK(window.app.waitUntil([&] { return window.call("chord.get").at("scales")[0].at("scale") == "D dorian"; }));
	CHECK(window.app.waitUntil(
		[&] { return window.element(".scale-event").value("text", std::string()) == "D dorian"; }));

	// Record Enable and Mute Chord Track; Select Track for Auditioning lists the MIDI track.
	for (const auto& [control, key] : {std::pair{"chordRecord", "recordEnable"}, std::pair{"chordMute", "mute"}})
	{
		window.click(row + " button[control=" + control + "]");
		CHECK(window.app.waitUntil([&window, key = key] { return window.call("chord.get").at(key) == true; }));
	}
	window.click(row + " select[control=chordAudition]");
	window.app.ui().key(std::nullopt, "Down");
	window.click(row + " select[control=chordAudition]");
	CHECK(window.app.waitUntil([&] { return window.call("chord.get").at("audition") == midi; }));

	// The Inspector: the voicing library and its subset, the piano's range, Shift Chords.
	window.display.setTool(ui::Tool::ObjectSelection);
	window.click(row + " .track-name");
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".inspector [section=chordTrack]", "unavailable"); }));
	CHECK(window.hasClass(".inspector [row=chordVoicingStyle]", "unavailable"));
	window.click(".inspector select[control=chordVoicingLibrary]");
	window.app.ui().key(std::nullopt, "Down");
	window.click(".inspector select[control=chordVoicingLibrary]");
	REQUIRE(window.app.waitUntil([&] { return window.call("chord.get").at("voicing").at("library") == "piano"; }));
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".inspector [row=chordLowest]", "unavailable"); }));
	window.click(".inspector select[control=chordVoicingStyle]");
	window.app.ui().key(std::nullopt, "Down");
	window.click(".inspector select[control=chordVoicingStyle]");
	CHECK(window.app.waitUntil([&] { return window.call("chord.get").at("voicing").at("style") == "triadsMaj9"; }));
	window.click(".inspector button[control=chordFattenUp]");
	CHECK(window.app.waitUntil([&] { return window.call("chord.get").at("voicing").at("fattenUp") == true; }));
	window.click(".inspector valuefield[control=chordShift]", 2);
	window.type("-10");
	CHECK(window.app.waitUntil([&] { return window.call("chord.get").at("shiftChords") == -10 * (g_quarter / 480); }));
}

TEST_CASE("the Follow Chord Track dialog asks once what the track's notes were played over", "[ui]")
{
	// Reference manual pp. 1339-1341 (#3372).
	Window window;
	window.app.appUi().docking().open("inspector");
	window.app.shell().step(std::chrono::milliseconds(0));
	const auto track = window.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	window.call("chord.add", {{"position", 0}, {"chord", "C"}});
	const std::string row = "#track-list listitem[value=\"" + std::to_string(track) + "\"] .track-name";
	REQUIRE(window.app.waitUntil([&] { return window.elements(row).size() == 1; }));
	window.click(row);
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".inspector [section=midiSends]", "unavailable"); }));
	window.click(".inspector [section=midiInserts] .section-header");
	window.click(".inspector [section=midiSends] .section-header");
	const std::string follow = ".inspector select[control=followChords]";
	const auto dialogs = [&window] { return window.elements("#follow-chord-track-dialog").size(); };

	// Cancelled, the track follows nothing, and the next choice asks again.
	window.choose(follow, "Down");
	REQUIRE(window.app.waitUntil([&] { return dialogs() == 1; }));
	window.click("#follow-chord-track-dialog button[result=cancel]");
	REQUIRE(window.app.waitUntil([&] { return dialogs() == 0; }));
	CHECK(window.shows(follow, "off"));
	CHECK(window.ran("chord.follow").empty());

	// Apply a Known Chord takes the root note and the chord type.
	window.choose(follow, "Down");
	REQUIRE(window.app.waitUntil([&] { return dialogs() == 1; }));
	CHECK(window.element("#follow-chord-root").at("attributes").contains("disabled"));
	window.click("#follow-chord-known");
	REQUIRE(window.app.waitUntil(
		[&] { return !window.element("#follow-chord-root").at("attributes").contains("disabled"); }));
	window.choose("#follow-chord-root", "Down", 2);
	window.choose("#follow-chord-type", "Down");
	window.click("#follow-chord-track");
	REQUIRE(window.app.waitUntil([&] { return window.ran("chord.follow").size() == 1; }));
	CHECK(window.ran("chord.follow")[0] ==
		Json{{"track", track}, {"mode", "chordsAndScales"}, {"sync", "known"}, {"chord", "Dm"}});
	REQUIRE(window.shows(follow, "chordsAndScales"));

	// From then on the list changes the mode at once.
	window.choose(follow, "Down");
	REQUIRE(window.app.waitUntil([&] { return window.ran("chord.follow").size() == 2; }));
	CHECK(window.ran("chord.follow")[1] == Json{{"track", track}, {"mode", "chords"}});
	CHECK(dialogs() == 0);
}

TEST_CASE("the info line edits the chord or scale event selected on its lane", "[ui]")
{
	// Reference manual pp. 1331, 1333 (#3372).
	Window window;
	window.app.appUi().docking().setVisible("project", "infoLine", true);
	const auto chord = window.call("chord.add", {{"position", 0}, {"chord", "C"}}).at("event").at("id");
	const auto second = window.call("chord.add", {{"position", 8 * g_quarter}, {"chord", "G"}}).at("event").at("id");
	const auto scale = window.call("chord.add", {{"position", 0}, {"scale", "D dorian"}}).at("event").at("id");
	window.call("chord.setTrack", {{"showScales", true}});
	const auto on = [](const std::string& kind, const Json& id)
	{ return "." + kind + "-event[event=\"" + std::to_string(id.get<uint64_t>()) + "\"]"; };
	REQUIRE(window.app.waitUntil(
		[&] { return window.elements(".chord-event").size() == 2 && !window.hasClass(".scale-row", "hidden"); }));
	window.display.setTool(ui::Tool::ObjectSelection);
	const auto available = [&window](const std::string& field)
	{ return !window.hasClass("#info-line [info-field=" + field + "]", "unavailable"); };

	window.click(on("chord", chord));
	REQUIRE(window.shows("#info-line textdisplay[field=chord]", "C"));
	CHECK(window.hasClass(on("chord", chord), "selected"));
	CHECK(window.hasClass("#info-line", "chords"));
	for (const char* field : {"start", "chord", "voicing"})
		CHECK(available(field));
	for (const char* field : {"name", "end", "length", "scaleRoot", "scaleType", "mute"})
		CHECK(!available(field));

	// The chord as the text input takes it, and a chord that is none, which stays as it was.
	window.click("#info-line textdisplay[field=chord]", 2);
	window.type("Dm7");
	CHECK(window.app.waitUntil([&] { return window.events()[0].at("chord") == "Dm7"; }));
	REQUIRE(window.shows("#info-line textdisplay[field=chord]", "Dm7"));
	window.click("#info-line textdisplay[field=chord]", 2);
	window.type("none");
	CHECK(window.shows("#info-line textdisplay[field=chord]", "Dm7"));

	// The event's own voicing, with Adaptive Voicings only the first chord's.
	window.click("#info-line valuefield[field=voicing]", 2);
	window.type("1");
	CHECK(window.app.waitUntil([&] { return window.events()[0].at("voicing") == 1; }));
	window.click(on("chord", second));
	REQUIRE(window.shows("#info-line textdisplay[field=chord]", "G"));
	const auto fixed = [&window]
	{ return window.element("#info-line valuefield[field=voicing]").at("attributes").contains("disabled"); };
	CHECK(fixed());
	window.call("chord.setTrack", {{"adaptiveVoicings", false}});
	CHECK(window.app.waitUntil([&] { return !fixed(); }));

	// Its position.
	window.click("#info-line textdisplay[field=start]", 2);
	window.type("2.1.1.0");
	CHECK(window.app.waitUntil([&] { return window.events()[1].at("position") == 4 * g_quarter; }));

	// A scale event has a root note and a type; its selection takes the chord event's place.
	window.click(on("scale", scale));
	REQUIRE(window.shows("#info-line select[field=scaleType]", "dorian"));
	CHECK(window.shows("#info-line select[field=scaleRoot]", "2"));
	CHECK(!window.hasClass(on("chord", second), "selected"));
	CHECK(!available("chord"));
	CHECK(!available("voicing"));
	const auto scales = [&window] { return window.call("chord.get").at("scales"); };
	window.choose("#info-line select[field=scaleRoot]", "Down", 2);
	CHECK(window.app.waitUntil([&] { return scales()[0].at("scale") == "E dorian"; }));
	// The info line fills its lists again when it hears of the change, which would close the next one.
	REQUIRE(window.app.waitUntil(
		[&] { return window.display.project().at("chords").at("scales")[0].at("scale") == "E dorian"; }));
	window.app.shell().step(std::chrono::milliseconds(0));
	window.choose("#info-line select[field=scaleType]", "Down");
	CHECK(window.app.waitUntil([&] { return scales()[0].at("scale") == "E phrygian"; }));

	// Delete removes the event selected, and an event selected in the display deselects it.
	window.app.keys().run("edit.delete", Json::object(), window.app.main(), nullptr);
	CHECK(window.app.waitUntil([&] { return scales().empty(); }));
	CHECK(window.events().size() == 2);
	const auto track = window.call("track.add", {{"type", "midi"}}).at("track").at("id");
	const auto part = window.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_quarter}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	window.click(on("chord", chord));
	REQUIRE(window.app.waitUntil([&] { return window.hasClass("#info-line", "chords"); }));
	window.display.select({part});
	CHECK(window.app.waitUntil(
		[&] { return !window.hasClass("#info-line", "chords") && !window.hasClass(on("chord", chord), "selected"); }));
}

TEST_CASE("Resolve Display Conflicts shows chord names that would overlap below each other", "[ui]")
{
	// Reference manual pp. 166, 1330 (#3372).
	Window window;
	const auto track = window.call("track.add", {{"type", "chord"}}).at("track").at("id").get<uint64_t>();
	for (int beat = 0; beat < 3; ++beat)
		window.call("chord.add", {{"position", beat * g_quarter / 8}, {"chord", "Cmaj7(9,#11)"}});
	window.call("chord.add", {{"position", 40 * g_quarter}, {"chord", "F"}});
	REQUIRE(window.app.waitUntil([&] { return window.elements(".chord-event").size() == 4; }));
	const auto tops = [&window]
	{
		std::vector<double> result;
		for (const Json& event : window.elements(".chord-event"))
			result.push_back(event.at("box").at("y").get<double>());
		return result;
	};
	const auto level = [&tops]
	{
		const std::vector<double> y = tops();
		return std::all_of(y.begin(), y.end(), [&y](double each) { return std::abs(each - y.front()) < 0.5; });
	};
	CHECK(window.app.waitUntil(level));

	const std::string button =
		"#track-list listitem[value=\"" + std::to_string(track) + "\"] button[control=resolveDisplayConflicts]";
	REQUIRE(window.app.waitUntil([&] { return window.elements(button).size() == 1; }));
	window.click(button);
	REQUIRE(window.app.waitUntil([&] { return window.call("chord.get").at("resolveDisplayConflicts") == true; }));
	// The second name goes below the first, and the one far away stays at the top.
	CHECK(window.app.waitUntil(
		[&]
		{
			const Json first = window.elements(".chord-event")[0].at("box");
			const std::vector<double> y = tops();
			return y[1] >= y[0] + first.at("height").get<double>() - 1.0 && std::abs(y[3] - y[0]) < 0.5;
		}));

	// Selecting the second name moves none, and its text field opens in its row.
	window.display.setTool(ui::Tool::ObjectSelection);
	const std::vector<double> stacked = tops();
	const auto second = window.events()[1].at("id").get<uint64_t>();
	const std::string name = ".chord-event[event=\"" + std::to_string(second) + "\"]";
	window.click(name);
	REQUIRE(window.app.waitUntil([&] { return window.hasClass(name, "selected"); }));
	CHECK(tops() == stacked);
	window.app.appUi().chordLane()->edit(second);
	REQUIRE(window.app.waitUntil([&] { return window.hasClass(".chord-field", "shown"); }));
	CHECK(tops() == stacked);
	CHECK(window.app.waitUntil(
		[&] { return std::abs(window.element(".chord-field").at("box").at("y").get<double>() - stacked[1]) < 1.0; }));
	window.type("F");
	REQUIRE(window.app.waitUntil([&] { return window.events()[1].at("chord") == "F"; }));
	window.click(button);
	CHECK(window.app.waitUntil(level));
}

TEST_CASE("the chord editor defines chords with its buttons and the Chord Assistant", "[ui]")
{
	// Reference manual pp. 1321-1327 (#3372).
	Window window;
	const auto first = window.call("chord.add", {{"position", 0}, {"chord", "C"}}).at("event").at("id");
	REQUIRE(window.app.waitUntil([&] { return window.elements(".chord-event").size() == 1; }));
	window.display.setTool(ui::Tool::ObjectSelection);
	window.app.keys().run("window.chordEditor", Json::object(), window.app.main(), nullptr);
	REQUIRE(
		window.app.waitUntil([&] { return window.elements("#chord-editor-content .chord-pads-hint").size() == 1; }));
	const auto disabled = [&window](const std::string& name)
	{ return window.element("#chord-editor-" + name).at("attributes").contains("disabled"); };
	CHECK(disabled("add"));

	// The buttons show the chord of the event selected, and a press on one changes it.
	window.click(".chord-event[event=\"" + std::to_string(first.get<uint64_t>()) + "\"]");
	const auto lit = [&window](const std::string& part, const std::string& value)
	{
		const std::string button = ".chord-editor-button[part=" + part + "][value=\"" + value + "\"]";
		return window.app.waitUntil(
			[&] { return window.elements(button).size() == 1 && window.hasClass(button, "checked"); });
	};
	REQUIRE(lit("root", "0"));
	CHECK(lit("type", "maj"));
	window.click(".chord-editor-button[part=type][value=min]");
	CHECK(window.app.waitUntil([&] { return window.events()[0].at("chord") == "Cm"; }));
	REQUIRE(lit("type", "min"));
	window.click(".chord-editor-button[part=tension][value=\"7\"]");
	REQUIRE(window.app.waitUntil([&] { return window.events()[0].at("chord") == "Cm7"; }));
	REQUIRE(lit("tension", "7"));

	// Add Chord, with the last event selected: an undefined one a bar later, which the List assistant's suggestions
	// after the chord before define.
	const auto text = [&window](const std::string& expected)
	{
		return window.app.waitUntil(
			[&] { return window.element("#chord-editor-chord").value("text", std::string()) == expected; });
	};
	window.click("#chord-editor-add");
	REQUIRE(window.app.waitUntil([&] { return window.events().size() == 2; }));
	CHECK(window.events()[1].at("position") == 4 * g_quarter);
	REQUIRE(text("X"));
	window.click("#chord-editor-list");
	const std::string f = "#chord-editor-content .chord-suggestion[chord=F]";
	REQUIRE(window.app.waitUntil([&] { return window.elements(f).size() == 1; }));
	// Its tooltip has the progressions that go on from it (p. 1325).
	CHECK(window.element(f).at("attributes").value("title", std::string()).find("F - ") != std::string::npos);
	CHECK(window.hasClass("#chord-editor-reference", "hidden"));
	window.click(f);
	CHECK(window.app.waitUntil([&] { return window.events()[1].at("chord") == "F"; }));
	CHECK(window.app.waitUntil([&] { return window.hasClass(f, "recent"); }));

	// Common Notes asks how many: Gm shares two notes with the Cm7 before the event, F one.
	const std::string gm = "#chord-editor-content .chord-suggestion[chord=Gm]";
	const std::string common = "#chord-editor-commonNotes";
	CHECK(window.hasClass(common, "hidden"));
	window.choose("#chord-editor-algorithm", "Down");
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(common, "hidden") && window.elements(f).empty(); }));
	CHECK(window.elements(gm).size() == 1);
	window.click(common, 2);
	window.type("1");
	CHECK(window.app.waitUntil([&] { return window.elements(f).size() == 1 && window.elements(gm).empty(); }));
	window.choose("#chord-editor-algorithm", "Up");
	REQUIRE(window.app.waitUntil([&] { return window.hasClass(common, "hidden") && window.elements(gm).size() == 1; }));

	// Between two chords, the List assistant can suggest what leads to the next one too.
	window.call("chord.set", {{"events", {{{"event", first}, {"chord", "C"}}}}});
	window.click("#chord-editor-add");
	REQUIRE(window.app.waitUntil([&] { return window.events().size() == 3; }));
	window.call("chord.set",
		{{"events",
			{{{"event", window.events()[1].at("id")}, {"chord", "X"}},
				{{"event", window.events()[2].at("id")}, {"chord", "F"}}}}});
	REQUIRE(text("F"));
	window.click("#chord-editor-previous");
	REQUIRE(text("X"));
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass("#chord-editor-reference", "hidden"); }));
	const auto suggested = [&window]
	{
		const Json found = window.elements("#chord-editor-content .chord-suggestion");
		return found.empty() ? std::string() : found[0].at("attributes").value("chord", std::string());
	};
	REQUIRE(window.app.waitUntil([&] { return suggested() == "F"; }));
	window.choose("#chord-editor-reference", "Down");
	CHECK(window.app.waitUntil([&] { return suggested() == "G"; }));

	// The Proximity assistant shows the chord before the event as its reference.
	window.click("#chord-editor-proximity");
	CHECK(window.app.waitUntil(
		[&]
		{
			const Json reference = window.elements(".chord-proximity-reference");
			return reference.size() == 1 && reference[0].value("text", std::string()) == "C";
		}));

	// The Circle of Fifths: a context click makes a chord the key, here A minor.
	window.click("#chord-editor-circle");
	const auto inner = [&window](const std::string& degree)
	{
		return window.app.waitUntil(
			[&]
			{
				const Json found = window.elements("#chord-editor-content .chord-circle-inner .chord-suggestion");
				return !found.empty() && found[0].at("attributes").value("chord", std::string()) == "Am" &&
					window.elements("#chord-editor-content .chord-circle-inner .chord-suggestion-degree")[0].value(
						"text", std::string()) == degree;
			});
	};
	REQUIRE(inner("vi"));
	window.app.ui().click(std::nullopt, {"#chord-editor-content .chord-suggestion[chord=Am]", 0, std::nullopt},
		ui::MouseButton::Right, 1, {});
	CHECK(inner("i"));
	CHECK(window.shows("#chord-editor-mode", "minor"));
	CHECK(window.call("chordPads.get").at("rootKey") == 0);

	// Detected is only for events made from audio.
	CHECK(disabled("detected"));
	window.app.keys().run("window.chordEditor", Json::object(), window.app.main(), nullptr);
	CHECK(window.app.waitUntil([&] { return !window.app.appUi().docking().showing("chordEditor"); }));
}

TEST_CASE("the chord editor shows the voicing on its keyboard and takes typed and played chords", "[ui]")
{
	// Reference manual pp. 1321-1322 (#3372).
	Window window;
	const auto first = window.call("chord.add", {{"position", 0}, {"chord", "C"}}).at("event").at("id");
	REQUIRE(window.app.waitUntil([&] { return window.elements(".chord-event").size() == 1; }));
	window.display.setTool(ui::Tool::ObjectSelection);
	window.app.keys().run("window.chordEditor", Json::object(), window.app.main(), nullptr);
	window.click(".chord-event[event=\"" + std::to_string(first.get<uint64_t>()) + "\"]");
	const auto keys = [&window](const std::vector<int>& pitches)
	{
		return window.app.waitUntil(
			[&]
			{
				std::vector<int> played;
				for (const Json& key : window.elements("#chord-editor-keyboard .chord-pads-key.played"))
					played.push_back(std::stoi(key.at("attributes").at("pitch").get<std::string>()));
				return played == pitches;
			});
	};
	CHECK(keys({48, 60, 64, 67}));
	CHECK(window.element("#chord-editor-keyboard").at("box").at("height").get<double>() > 0.0);
	CHECK(window.element("#chord-editor-keyboard .chord-pads-key.played[pitch=\"60\"]")
			  .at("box")
			  .at("width")
			  .get<double>() > 0.0);
	window.call("chord.set", {{"events", {{{"event", first}, {"voicing", 1}}}}});
	CHECK(keys({48, 64, 67, 72}));
	window.call("chord.set", {{"events", {{{"event", first}, {"voicing", 0}}}}});
	CHECK(keys({48, 60, 64, 67}));

	// The text field: Enter assigns the chord; text that is none changes nothing.
	const std::string field = "#chord-editor-text";
	REQUIRE(window.shows(field, "C"));
	window.click(field);
	window.type("Am7");
	REQUIRE(window.app.waitUntil([&] { return window.events()[0].at("chord") == "Am7"; }));
	CHECK(window.shows(field, "Am7"));
	window.type("nonsense");
	window.app.call("project.get");
	CHECK(window.events()[0].at("chord") == "Am7");
	// Tab adds the next chord event after the last one, which the field defines then.
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().text(std::nullopt, "F");
	window.app.ui().key(std::nullopt, "Tab");
	REQUIRE(window.app.waitUntil([&] { return window.events().size() == 2; }));
	CHECK(window.events()[0].at("chord") == "F");
	REQUIRE(window.shows(field, ""));
	window.type("G7");
	REQUIRE(window.app.waitUntil([&] { return window.events()[1].at("chord") == "G7"; }));
	// Tab to an event with a chord selects its text, so that what is typed replaces it.
	window.click("#chord-editor-previous");
	REQUIRE(window.shows(field, "F"));
	window.click(field);
	window.app.ui().key(std::nullopt, "Tab");
	REQUIRE(window.shows(field, "G7"));
	window.app.shell().step(std::chrono::milliseconds(0));
	window.app.ui().text(std::nullopt, "Am");
	window.app.ui().key(std::nullopt, "Enter");
	REQUIRE(window.app.waitUntil([&] { return window.events()[1].at("chord") == "Am"; }));

	// Activate MIDI Input: the chords played, for the event selected.
	const std::string midi = "#chord-editor-midi";
	const auto second = window.events()[1].at("id");
	const auto listens = [&window](const Json& to)
	{ return window.app.waitUntil([&] { return window.call("chordPads.get").at("listening") == to; }); };
	const auto play = [&window](const std::vector<int>& pitches)
	{
		Json notes = Json::array();
		for (const int velocity : {90, 0})
			for (const int pitch : pitches)
				notes.push_back({{"kind", "note"}, {"key", pitch}, {"velocity", velocity}});
		window.call("chordPads.remoteInput", {{"events", notes}});
	};
	window.click(midi);
	REQUIRE(listens({{"chordEvent", second}}));
	CHECK(window.app.waitUntil([&] { return window.hasClass(midi, "checked"); }));
	play({62, 65, 69});
	CHECK(window.events()[1].at("chord") == "Dm");
	CHECK(keys(window.events()[1].at("pitches").get<std::vector<int>>()));
	CHECK(window.shows(field, "Dm"));
	window.click("#chord-editor-previous");
	REQUIRE(listens({{"chordEvent", first}}));
	play({64, 68, 71});
	CHECK(window.events()[0].at("chord") == "E");
	window.click(midi);
	REQUIRE(listens(nullptr));
	CHECK(window.app.waitUntil([&] { return !window.hasClass(midi, "checked"); }));
	// It ends when the editor is hidden, too.
	window.click(midi);
	REQUIRE(listens({{"chordEvent", first}}));
	window.app.keys().run("window.chordEditor", Json::object(), window.app.main(), nullptr);
	CHECK(listens(nullptr));
}

TEST_CASE("several chord events are selected with Ctrl and move, change and go together", "[ui]")
{
	// #3372, reference manual p. 1336.
	Window window;
	window.app.appUi().docking().setVisible("project", "infoLine", true);
	for (const auto& [bar, name] : {std::pair{int64_t{0}, "C"}, std::pair{int64_t{1}, "F"}, std::pair{int64_t{2}, "G"}})
		window.call("chord.add", {{"position", bar * 4 * g_quarter}, {"chord", name}});
	const auto midi = window.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto on = [&window](size_t index)
	{ return ".chord-event[event=\"" + std::to_string(window.events()[index].at("id").get<uint64_t>()) + "\"]"; };
	const std::string row = "#track-list listitem[value=\"" + std::to_string(midi) + "\"]";
	REQUIRE(window.app.waitUntil(
		[&] { return window.elements(".chord-event").size() == 3 && window.elements(row).size() == 1; }));
	window.display.setTool(ui::Tool::ObjectSelection);
	const auto selected = [&window](size_t count)
	{ return window.app.waitUntil([&] { return window.elements(".chord-event.selected").size() == count; }); };
	const auto add = [&](size_t index)
	{
		window.app.ui().click(std::nullopt, {on(index), 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
		window.app.shell().step(std::chrono::milliseconds(0));
	};
	window.click(on(1));
	REQUIRE(selected(1));
	add(2);
	REQUIRE(selected(2));

	// A drag of one moves both by as many bars, in one undo step.
	const std::string dragged = on(1);
	const Json box = window.element(dragged).at("box");
	const double x = box.at("x").get<double>() + (box.at("width").get<double>() / 2.0);
	const double y = box.at("y").get<double>() + (box.at("height").get<double>() / 2.0);
	const auto drag = [&](double bars)
	{
		const double across = bars * 2.0 / window.display.view().scale * 0.5; // pixels, at a dp ratio of 0.5
		return ui::Point{static_cast<int>(std::lround(x + across)), static_cast<int>(std::lround(y))};
	};
	const auto steps = window.call("history.get").at("position").get<int64_t>();
	window.app.ui().press(std::nullopt, {dragged, 0, std::nullopt}, ui::MouseButton::Left);
	window.app.ui().move(std::nullopt, {"", 0, drag(2.1)});
	window.app.ui().release(std::nullopt, {"", 0, drag(2.1)}, ui::MouseButton::Left);
	REQUIRE(window.app.waitUntil([&] { return window.events()[1].at("position") == 12 * g_quarter; }));
	CHECK(window.events()[0].at("position") == 0);
	CHECK(window.events()[2].at("position") == 16 * g_quarter);
	CHECK(window.call("history.get").at("position").get<int64_t>() == steps + 1);
	CHECK(selected(2));

	// The info line changes both.
	REQUIRE(window.shows("#info-line textdisplay[field=chord]", "F"));
	window.click("#info-line textdisplay[field=chord]", 2);
	window.type("Dm");
	CHECK(window.app.waitUntil(
		[&] { return window.events()[1].at("chord") == "Dm" && window.events()[2].at("chord") == "Dm"; }));
	REQUIRE(window.shows("#info-line textdisplay[field=chord]", "Dm"));
	window.click("#info-line textdisplay[field=start]", 2);
	window.type("2.1.1.0");
	REQUIRE(window.app.waitUntil([&] { return window.events()[1].at("position") == 4 * g_quarter; }));
	CHECK(window.events()[2].at("position") == 8 * g_quarter);

	// Dragged onto the MIDI track, both make a part there and stay where they are.
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return std::abs(window.element(dragged).at("box").at("x").get<double>() - box.at("x").get<double>()) < 2.0;
		}));
	const Json lane = window.element(row).at("box");
	const ui::Point below{static_cast<int>(std::lround(x)),
		static_cast<int>(std::lround(lane.at("y").get<double>() + (lane.at("height").get<double>() / 2.0)))};
	window.app.ui().press(std::nullopt, {dragged, 0, std::nullopt}, ui::MouseButton::Left);
	window.app.ui().move(std::nullopt, {"", 0, below});
	window.app.ui().release(std::nullopt, {"", 0, below}, ui::MouseButton::Left);
	REQUIRE(window.app.waitUntil([&] { return window.call("project.get").at("midiParts").size() == 1; }));
	const Json part = window.call("project.get").at("midiParts")[0];
	CHECK(part.at("track") == midi);
	CHECK(part.at("position") == 4 * g_quarter);
	CHECK(part.at("length") == 8 * g_quarter);
	CHECK(window.events()[1].at("position") == 4 * g_quarter);

	// Ctrl takes one out again, and Delete removes what is selected.
	add(2);
	REQUIRE(selected(1));
	add(2);
	REQUIRE(selected(2));
	// A click on one of several leaves only that one selected.
	window.click(on(1));
	REQUIRE(selected(1));
	CHECK(window.hasClass(on(1), "selected"));
	add(2);
	REQUIRE(selected(2));
	window.app.keys().run("edit.delete", Json::object(), window.app.main(), nullptr);
	CHECK(window.app.waitUntil([&] { return window.events().size() == 1; }));
}

TEST_CASE("the Musical Scale Setup adds scales of the user's own, which the lists offer", "[ui]")
{
	// Reference manual pp. 1331-1332 (#3372).
	Window window;
	window.app.appUi().docking().setVisible("project", "infoLine", true);
	const auto track = window.call("track.add", {{"type", "instrument"}}).at("track");
	const auto id = track.at("id").get<uint64_t>();
	const auto scale =
		window.call("chord.add", {{"position", 0}, {"scale", "C wholeHalfDiminished"}}).at("event").at("id");
	window.call("chord.setTrack", {{"showScales", true}});
	const std::string name = "#track-list listitem[value=\"" + std::to_string(id) + "\"] .track-name";
	REQUIRE(window.app.waitUntil([&] { return window.elements(name).size() == 1; }));
	window.click(name);
	const auto open = [&window]
	{
		window.app.keys().run("window.musicalScales", Json::object(), window.app.main(), nullptr);
		return window.app.waitUntil([&] { return !window.elements("#musical-scales-rows tr").empty(); });
	};
	REQUIRE(open());
	const size_t factory = window.elements("#musical-scales-rows tr").size();
	CHECK(factory == window.call("midi.scales").at("scales").size());
	const auto own = [&window]
	{ return window.call("settings.get", {{"key", "midi.scales"}}).at("value").value("own", Json::array()); };

	// Add Scale, and its notes on the keyboard: C, D and G.
	window.click("#musical-scales-add");
	REQUIRE(window.app.waitUntil([&] { return window.elements("#musical-scales-rows tr").size() == factory + 1; }));
	const std::string last = "#musical-scales-rows tr[scale=\"New Scale 1\"] ";
	REQUIRE(window.elements(last).size() == 1);
	for (const char* pitch : {"2", "5", "7", "5"})
	{
		const std::string key = last + ".chord-pads-key[pitch=\"" + pitch + "\"]";
		const bool played = window.hasClass(key, "played");
		window.click(key);
		REQUIRE(window.app.waitUntil([&] { return window.hasClass(key, "played") != played; }));
	}
	REQUIRE(own().size() == 1);
	CHECK(own()[0].at("pitches") == Json{0, 2, 7});

	// A name that another scale has, and then one of its own.
	window.click(last + "input.scale-name");
	window.type("dorian");
	const std::string information = "#musical-scales-rows tr.own .information";
	CHECK(window.app.waitUntil([&] { return !window.element(information).value("text", std::string()).empty(); }));
	window.click("#musical-scales-rows tr.own input.scale-name");
	window.type("Fifths");
	REQUIRE(window.app.waitUntil([&] { return own()[0].at("name") == "Fifths"; }));
	CHECK(window.app.waitUntil([&] { return window.element(information).value("text", std::string()).empty(); }));

	// Preview plays it only on a record-enabled track; selecting the track record-enabled it.
	window.call("channel.set", {{"channel", track.at("channel")}, {"recordEnable", false}});
	const std::string preview = "#musical-scales-rows tr.own button.scale-preview";
	window.click(preview);
	CHECK(window.app.waitUntil(
		[&] { return !window.element("#musical-scales-message").value("text", std::string()).empty(); }));
	CHECK(window.ran("midi.inject").empty());
	window.call("channel.set", {{"channel", track.at("channel")}, {"recordEnable", true}});
	window.click(preview);
	REQUIRE(window.app.waitUntil([&] { return window.ran("midi.inject").size() == 1; }));
	const Json messages = window.ran("midi.inject")[0].at("messages");
	REQUIRE(messages.size() == 8);
	CHECK(messages[0].at("bytes") == Json{0x90, 60, 100});
	CHECK(messages[2].at("bytes") == Json{0x90, 62, 100});
	CHECK(messages[6].at("bytes") == Json{0x90, 72, 100});
	CHECK(messages[2].at("position").get<int64_t>() > messages[0].at("position").get<int64_t>());

	// Use takes a factory scale out of the lists.
	window.click("#musical-scales-rows tr[scale=minor] input.scale-use");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.call("settings.get", {{"key", "midi.scales"}}).at("value").value("unused", Json::array()) ==
				Json{"minor"};
		}));
	window.click("#musical-scales-close");
	REQUIRE(window.app.waitUntil([&] { return window.elements("#musical-scales-dialog").empty(); }));

	// The info line of a scale event offers the scale, and not the unused one.
	window.display.setTool(ui::Tool::ObjectSelection);
	window.click(".scale-event[event=\"" + std::to_string(scale.get<uint64_t>()) + "\"]");
	const std::string type = "#info-line select[field=scaleType]";
	REQUIRE(window.shows(type, "wholeHalfDiminished"));
	const Json options = test::selectOptions(window.app, type);
	CHECK(options.size() == factory);
	CHECK(options.back().at("value") == "Fifths");
	CHECK(options.back().at("text") == "Fifths");
	CHECK(options[1].at("value") == "harmonicMinor");
	window.choose(type, "Down");
	CHECK(window.app.waitUntil([&] { return window.call("chord.get").at("scales")[0].at("scale") == "C Fifths"; }));

	// Remove and Factory Defaults.
	REQUIRE(open());
	window.click("#musical-scales-rows tr[scale=Fifths] button.scale-remove");
	REQUIRE(window.app.waitUntil([&] { return window.elements("#musical-scales-rows tr").size() == factory; }));
	CHECK(own().empty());
	window.click("#musical-scales-defaults");
	CHECK(window.app.waitUntil(
		[&] { return window.call("settings.get", {{"key", "midi.scales"}}).at("value").at("unused").empty(); }));
}

TEST_CASE("the Musical Scale Setup renames, changes and removes factory scales", "[ui]")
{
	// Reference manual p. 1332 (#3372).
	Window window;
	window.app.appUi().docking().setVisible("project", "infoLine", true);
	const auto scale = window.call("chord.add", {{"position", 0}, {"scale", "C dorian"}}).at("event").at("id");
	window.call("chord.setTrack", {{"showScales", true}});
	// A scale of the user's own whose name a text of the string table has.
	window.call("settings.set",
		{{"key", "midi.scales"}, {"value", {{"own", {{{"name", "Correction"}, {"pitches", {0, 7}}}}}}}});
	window.app.keys().run("window.musicalScales", Json::object(), window.app.main(), nullptr);
	REQUIRE(window.app.waitUntil([&] { return !window.elements("#musical-scales-rows tr").empty(); }));
	const size_t count = window.elements("#musical-scales-rows tr").size();
	const auto setting = [&window](const char* part)
	{ return window.call("settings.get", {{"key", "midi.scales"}}).at("value").value(part, Json::array()); };

	// A click on a key right after typing a name takes both, the name and the key.
	const std::string dorian = "#musical-scales-rows tr[scale=dorian] ";
	window.click(dorian + "input.scale-name");
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().text(std::nullopt, "Irish");
	window.click(dorian + ".chord-pads-key[pitch=\"3\"]");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return setting("changed") ==
				Json{{{"scale", "dorian"}, {"name", "Irish"}, {"pitches", {0, 2, 5, 7, 9, 10}}}};
		}));
	CHECK(window.app.waitUntil([&] { return !window.hasClass(dorian + ".chord-pads-key[pitch=\"3\"]", "played"); }));
	// A cleared name gives the scale its own back.
	const std::string lydian = "#musical-scales-rows tr[scale=lydian] input.scale-name";
	window.click(lydian);
	window.type("Bright");
	REQUIRE(window.app.waitUntil([&] { return setting("changed").size() == 2; }));
	window.click(lydian);
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().key(std::nullopt, "Delete");
	window.app.ui().key(std::nullopt, "Enter");
	REQUIRE(window.app.waitUntil([&] { return setting("changed").size() == 1; }));
	CHECK(window.shows(lydian, "Lydian"));

	// Remove takes a factory scale out of the setup and the lists.
	window.click("#musical-scales-rows tr[scale=minor] button.scale-remove");
	REQUIRE(window.app.waitUntil([&] { return window.elements("#musical-scales-rows tr").size() == count - 1; }));
	CHECK(setting("removed") == Json{"minor"});
	window.click("#musical-scales-close");
	REQUIRE(window.app.waitUntil([&] { return window.elements("#musical-scales-dialog").empty(); }));

	// The scale lane and the info line show the names.
	REQUIRE(
		window.app.waitUntil([&] { return window.element(".scale-event").value("text", std::string()) == "C Irish"; }));
	window.display.setTool(ui::Tool::ObjectSelection);
	window.click(".scale-event[event=\"" + std::to_string(scale.get<uint64_t>()) + "\"]");
	const std::string type = "#info-line select[field=scaleType]";
	REQUIRE(window.shows(type, "dorian"));
	const Json options = test::selectOptions(window.app, type);
	CHECK(options.size() == count - 1);
	CHECK(options.back().at("text") == "Correction");
	for (const Json& option : options)
	{
		CHECK(option.at("value") != "minor");
		if (option.at("value") == "dorian")
			CHECK(option.at("text") == "Irish");
	}

	// Factory Defaults asks first, as it takes away what the user made.
	window.app.keys().run("window.musicalScales", Json::object(), window.app.main(), nullptr);
	REQUIRE(window.app.waitUntil([&] { return !window.elements("#musical-scales-rows tr").empty(); }));
	window.click("#musical-scales-defaults");
	REQUIRE(window.app.waitUntil([&] { return !window.elements("#confirm-ok").empty(); }));
	window.click("#confirm-cancel");
	REQUIRE(window.app.waitUntil([&] { return window.elements("#confirm-dialog").empty(); }));
	CHECK(setting("own").size() == 1);
	window.click("#musical-scales-defaults");
	REQUIRE(window.app.waitUntil([&] { return !window.elements("#confirm-ok").empty(); }));
	window.click("#confirm-ok");
	REQUIRE(window.app.waitUntil([&] { return window.elements("#musical-scales-rows tr[scale=minor]").size() == 1; }));
	CHECK(window.elements("#musical-scales-rows tr").size() == count - 1);
	CHECK(setting("own").empty());
	CHECK(setting("changed").empty());
	CHECK(setting("removed").empty());
}

TEST_CASE("the Inspector's Start Voicing inverts the first chord of a track that plays Voicings", "[ui]")
{
	// Reference manual p. 1335 (#3372).
	Window window;
	window.app.appUi().docking().open("inspector");
	window.app.shell().step(std::chrono::milliseconds(0));
	const auto midi = window.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	window.call("chord.add", {{"position", 0}, {"chord", "C"}});
	window.call("chord.follow", {{"track", midi}, {"mode", "chords"}});
	const std::string row = "#track-list listitem[value=\"" + std::to_string(midi) + "\"] .track-name";
	REQUIRE(window.app.waitUntil([&] { return window.elements(row).size() == 1; }));
	window.click(row);
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(".inspector [section=chords]", "unavailable"); }));
	const std::string start = ".inspector [row=followStartVoicing]";
	CHECK(window.hasClass(start, "unavailable"));
	window.call("chord.follow", {{"track", midi}, {"mode", "voicings"}});
	REQUIRE(window.app.waitUntil([&] { return !window.hasClass(start, "unavailable"); }));
	window.click(".inspector valuefield[control=followStartVoicing]", 2);
	window.type("-2");
	CHECK(window.app.waitUntil([&] { return window.call("chord.get").at("follow")[0].at("startVoicing") == -2; }));
	CHECK(window.shows(".inspector valuefield[control=followStartVoicing]", "-2"));
}

TEST_CASE("the chord editor's Detected tab lists the chords detected in the audio", "[ui]")
{
	// Reference manual pp. 1327-1329 (#3372).
	const test::TempDir dir;
	Window window;
	// A bar of C major, then one of A minor, at 120 BPM.
	test::Audio audio;
	audio.samples.resize(size_t{4} * 48000);
	for (size_t i = 0; i < audio.samples.size(); ++i)
		for (const double frequency :
			i < audio.samples.size() / 2 ? std::array{261.63, 329.63, 392.0} : std::array{220.0, 261.63, 329.63})
			audio.samples[i] +=
				static_cast<float>(0.2 * std::sin(2.0 * 3.14159265358979 * frequency * static_cast<double>(i) / 48000));
	const auto file = dir.path() / "Chords.wav";
	test::writeWav(file, audio);
	const auto track = window.call("track.add", {{"type", "audio"}}).at("track").at("id");
	const auto midi = window.call("track.add", {{"type", "midi"}}).at("track").at("id");
	const Json media = window.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = window.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const auto event =
		window
			.call("audioEvent.add",
				{{"track", track}, {"clip", clip.at("id")}, {"position", 0}, {"length", audio.samples.size()}})
			.at("event")
			.at("id");
	window.call("chord.fromAudio", {{"events", {event}}});
	window.call("chord.setTrack", {{"audition", midi}, {"acousticFeedback", true}});
	const Json events = window.events();
	REQUIRE(events.size() == 2);
	REQUIRE(events[1].at("detected").size() == 5);
	REQUIRE(window.app.waitUntil([&] { return window.elements(".chord-event").size() == 2; }));
	window.display.setTool(ui::Tool::ObjectSelection);
	window.app.keys().run("window.chordEditor", Json::object(), window.app.main(), nullptr);
	window.click(".chord-event[event=\"" + std::to_string(events[1].at("id").get<uint64_t>()) + "\"]");
	REQUIRE(window.app.waitUntil(
		[&] { return !window.element("#chord-editor-detected").at("attributes").contains("disabled"); }));
	window.click("#chord-editor-detected");
	const std::string suggestion = "#chord-editor-content .chord-suggestion";
	REQUIRE(window.app.waitUntil([&] { return window.elements(suggestion).size() == 5; }));
	for (size_t i = 0; i < 5; ++i)
		CHECK(window.elements(suggestion)[i].at("attributes").at("chord") == events[1].at("detected")[i]);
	CHECK(window.app.waitUntil(
		[&] { return !window.element("#chord-editor-audio-event").value("text", std::string()).empty(); }));

	// Highlight Suggestions from List Tab: Am after C is one of the common ones.
	CHECK(!window.hasClass(suggestion + "[chord=Am]", "level-0"));
	window.click("#chord-editor-highlight");
	CHECK(window.app.waitUntil([&] { return window.hasClass(suggestion + "[chord=Am]", "level-0"); }));

	// A press on a chord assigns it and plays it until the button goes up; the list stays.
	const auto other = events[1].at("detected")[1].get<std::string>();
	const std::string second = suggestion + "[chord=\"" + other + "\"]";
	window.app.ui().press(std::nullopt, {second, 0, std::nullopt}, ui::MouseButton::Left);
	REQUIRE(window.app.waitUntil([&] { return window.events()[1].at("chord") == other; }));
	REQUIRE(window.app.waitUntil([&] { return window.elements(second).size() == 1; }));
	window.app.ui().release(std::nullopt, {second, 0, std::nullopt}, ui::MouseButton::Left);
	REQUIRE(window.app.waitUntil([&] { return window.ran("chord.audition").size() == 4; }));
	// After the click on the lane: the event, which has the chord by then, so that its own voicing counts.
	CHECK(window.ran("chord.audition")[2] == Json{{"event", events[1].at("id")}});
	std::vector<std::string> order;
	const Json log = window.call("engine.commandLog");
	for (const Json& each : log.at("commands"))
		if (each.at("command") == "chord.audition" || each.at("command") == "chord.set")
			order.push_back(each.at("command").get<std::string>());
	CHECK(order ==
		std::vector<std::string>{"chord.audition", "chord.audition", "chord.set", "chord.audition", "chord.audition"});
	CHECK(window.ran("chord.audition")[3] == Json{{"on", false}});
	CHECK(window.elements(suggestion).size() == 5);
}

TEST_CASE(
	"Project > Chord Track takes the selected parts, else the selected tracks' parts and loose audio events", "[ui]")
{
	const test::TempDir dir;
	Window window;
	const auto midi = window.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto audio = window.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const auto part = [&](int64_t position)
	{
		return window.call("midiPart.add", {{"track", midi}, {"position", position}, {"length", 4 * g_quarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t first = part(0);
	const uint64_t second = part(8 * g_quarter);
	// Two audio events, the second inside an audio part (reference manual p. 1344: not from audio parts).
	const auto file = dir.path() / "silence.wav";
	test::writeWav(file, {std::vector<float>(48000, 0.0F), 1, 48000});
	const Json media = window.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = window.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const auto event = [&](int64_t position)
	{
		return window
			.call("audioEvent.add",
				{{"track", audio}, {"clip", clip.at("id")}, {"position", position}, {"length", 48000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t loose = event(0);
	const auto audioPart = window.call("event.toPart", {{"events", {event(96000)}}}).at("events").at(0).get<uint64_t>();
	const auto row = [](uint64_t track)
	{ return "#track-list listitem[value=\"" + std::to_string(track) + "\"] .track-name"; };
	REQUIRE(window.app.waitUntil([&] { return window.elements(row(audio)).size() == 1; }));
	const auto run = [&](const char* action)
	{ window.app.keys().run(action, Json::object(), window.app.main(), nullptr); };

	// The selected audio track: its loose audio events, not those in its parts.
	window.click(row(audio));
	window.display.select({});
	run("track.createChordEventsSelected");
	REQUIRE(window.app.waitUntil([&] { return window.ran("chord.fromAudio").size() == 1; }));
	CHECK(window.ran("chord.fromAudio")[0] == Json{{"events", {loose}}});
	// A selected audio part is a selection too, of nothing to make chord events from: not the track's loose events.
	window.display.select({audioPart});
	run("track.createChordEventsSelected");
	// Nor with the MIDI track selected: the three functions open no dialog and send no command.
	window.click(row(midi));
	window.display.select({audioPart});
	run("track.createChordEventsSelected");
	CHECK(window.elements("#create-chord-events-dialog").empty());
	run("track.mapToChordTrackSelected");
	CHECK(window.elements("#map-to-chord-track-dialog").empty());
	run("track.assignVoicesSelected");

	// The selected MIDI track: all its parts; with a part selected, only that one.
	window.click(row(midi));
	window.display.select({});
	run("track.mapToChordTrackSelected");
	REQUIRE(window.app.waitUntil([&] { return window.elements("#map-to-chord-track-dialog").size() == 1; }));
	window.click("#map-to-chord-track");
	REQUIRE(window.app.waitUntil([&] { return window.ran("chord.map").size() == 1; }));
	CHECK(window.ran("chord.map")[0].at("parts") == Json{first, second});
	window.display.select({second});
	run("track.createChordEventsSelected");
	REQUIRE(window.app.waitUntil([&] { return window.elements("#create-chord-events-dialog").size() == 1; }));
	window.click("#create-chord-events");
	REQUIRE(window.app.waitUntil([&] { return window.ran("chord.fromMidi").size() == 1; }));
	CHECK(window.ran("chord.fromMidi")[0].at("parts") == Json{second});
	CHECK(window.ran("chord.fromAudio").size() == 1); // neither with the audio part nor here
	run("track.mapToChordTrackSelected");
	REQUIRE(window.app.waitUntil([&] { return window.elements("#map-to-chord-track-dialog").size() == 1; }));
	window.click("#map-to-chord-track");
	REQUIRE(window.app.waitUntil([&] { return window.ran("chord.map").size() == 2; }));
	CHECK(window.ran("chord.map")[1].at("parts") == Json{second});
	// Assign Voices to Notes: the first it sent is this one, none with the audio part.
	run("track.assignVoicesSelected");
	REQUIRE(window.app.waitUntil([&] { return !window.ran("chord.assignVoices").empty(); }));
	CHECK(window.ran("chord.assignVoices").size() == 1);
	CHECK(window.ran("chord.assignVoices")[0].at("parts") == Json{second});
}

TEST_CASE("with Acoustic Feedback, pressing a chord or scale event auditions it until the button is let go", "[ui]")
{
	Window window;
	window.call("track.add", {{"type", "chord"}});
	const auto midi = window.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto chord = window.call("chord.add", {{"position", 0}, {"chord", "C"}}).at("event").at("id");
	const auto scale = window.call("chord.add", {{"position", 0}, {"scale", "D dorian"}}).at("event").at("id");
	window.call("chord.setTrack", {{"audition", midi}, {"acousticFeedback", true}, {"showScales", true}});
	REQUIRE(window.app.waitUntil(
		[&] { return window.elements(".chord-event").size() == 1 && window.elements(".scale-event").size() == 1; }));
	window.display.setTool(ui::Tool::ObjectSelection);
	size_t count = 0;
	for (const auto& [selector, id] : {std::pair{".chord-event", chord}, std::pair{".scale-event", scale}})
	{
		window.app.ui().press(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left);
		window.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(window.app.waitUntil([&] { return window.ran("chord.audition").size() == count + 1; }));
		CHECK(window.ran("chord.audition")[count] == Json{{"event", id}});
		window.app.ui().release(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left);
		window.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(window.app.waitUntil([&] { return window.ran("chord.audition").size() == count + 2; }));
		CHECK(window.ran("chord.audition")[count + 1] == Json{{"on", false}});
		count += 2;
	}
}
