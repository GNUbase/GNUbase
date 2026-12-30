// SPDX-License-Identifier: GPL-3.0-or-later
// The drum editor in the app (#129, docs/features/drum-editor.md), driven with ui::Automation as MCP's UI tools drive
// it: the drum sound list of the track's drum map, its notes as diamonds on the sounds' rows, the drumstick, the Map
// menu and Drum-Map Link, Pitch Visibility, Show Note Length, auditioning sounds and the Drum Map Setup.
// tests/drummaps_tests.cpp checks the engine's side.
#include "engine/time/tempomap.h"
#include "platform/midi/dummyport.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/keyeditor.h"
#include "ui/rmlui.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Input.h>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_sixteenth = g_quarter / 4;
	constexpr int64_t g_bar = 4 * g_quarter;

	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	std::string sound(int pitch)
	{
		return ".drum-sound[pitch=\"" + std::to_string(pitch) + "\"]";
	}

	// A MIDI track using a copy of the GM Map, with a one-bar part at the project start: Open/Close Editor opens it
	// in the drum editor. The engine takes MIDI from the dummy backend's loopback "Synth", whose output port the
	// Output choosers list and whose input a test can open to hear what was sent to the port.
	struct Fixture
	{
		static std::vector<std::unique_ptr<midi::Backend>> loopback(midi::DummyBackend*& ports)
		{
			auto dummy = std::make_unique<midi::DummyBackend>();
			dummy->addLoopback("Synth");
			ports = dummy.get();
			std::vector<std::unique_ptr<midi::Backend>> backends;
			backends.push_back(std::move(dummy));
			return backends;
		}

		explicit Fixture(const std::string& type = "midi", bool pseudo = false)
			: app({1200, 800}, loopback(ports), pseudo)
		{
			setUp(type);
		}

		void setUp(const std::string& type)
		{
			track = app.call("track.add", {{"type", type}}).at("track").at("id").get<uint64_t>();
			const Json project = app.call("project.get");
			map = app.call("drumMap.add", {{"copy", project.at("drumMaps").at(0).at("id")}, {"name", "Kit"}})
					  .at("map")
					  .at("id")
					  .get<uint64_t>();
			app.call("track.set", {{"track", track}, {"drumMap", map}});
			part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}, {"name", "Beat"}})
					   .at("part")
					   .at("id")
					   .get<uint64_t>();
			for (const char* editor : {"window", "lower"}) // the note display then spans just the parts
				app.call("editor.set", {{"editor", editor}, {"showPartBorders", false}});
			app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
			REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
			window = app.appUi().editorWindowId();
			REQUIRE(app.waitUntil([&] { return elements(".drum-editor .drum-sound").size() == 128; }));
		}

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		Json box(const std::string& selector) { return elements(selector).at(0).at("box"); }

		bool has(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.empty())
				return false;
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		Json partNotes()
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == part)
				{
					std::vector<Json> sorted(each.at("notes").begin(), each.at("notes").end());
					std::sort(sorted.begin(), sorted.end(), [](const Json& a, const Json& b)
						{ return a.at("position").get<int64_t>() < b.at("position").get<int64_t>(); });
					return sorted;
				}
			return Json::array();
		}

		Json drumMap()
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("drumMaps"))
				if (each.at("id") == map)
					return each;
			return nullptr;
		}

		void scroll(int pitch)
		{
			REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow()->keyEditor()->scrollToPitch(pitch); }));
			app.shell().step(std::chrono::milliseconds(0));
		}

		// A point of the note display: at sixteenths from the project start, on the sound's row.
		ui::Target at(double sixteenths, int pitch)
		{
			const Json grid = box(".key-editor-grid");
			const Json row = box(sound(pitch));
			const double x = grid.at("x").get<double>() + (sixteenths / 16.0 * grid.at("width").get<double>());
			const double y = row.at("y").get<double>() + (row.at("height").get<double>() / 2.0);
			return {"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
		}

		// A point inside an element's box, dx from its left edge, in the middle of its height.
		ui::Target inside(const std::string& selector, double dx)
		{
			const Json found = box(selector);
			return {"", 0,
				ui::Point{static_cast<int>(std::lround(found.at("x").get<double>() + dx)),
					static_cast<int>(
						std::lround(found.at("y").get<double>() + (found.at("height").get<double>() / 2.0)))}};
		}

		std::string noteSelector(size_t index)
		{
			return "[note=\"" + std::to_string(partNotes()[index].at("id").get<uint64_t>()) + "\"]";
		}

		// Answers the OS's file dialog that is open with a file.
		void answer(const std::filesystem::path& file)
		{
			REQUIRE(app.waitUntil([this] { return app.shell().fileDialogs().size() == 1; }));
			app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file});
		}

		// A double click at from whose second press drags to to, through via.
		void doubleClickDrag(const ui::Target& from, const ui::Target& via, const ui::Target& to)
		{
			auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
			REQUIRE(clock != nullptr);
			clock->freeze(true); // the two presses are within the double click time however long a frame takes
			const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
			app.ui().click(window, from, ui::MouseButton::Left, 1, {});
			app.ui().press(window, from, ui::MouseButton::Left);
			app.ui().move(window, via);
			app.ui().release(window, to, ui::MouseButton::Left);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Drags a note's end, then waits until the editor shows the new length in its info line.
		void resize(const ui::Target& from, const ui::Target& to)
		{
			const std::string before = value("textdisplay[field=length]");
			app.ui().drag(window, from, to);
			app.shell().step(std::chrono::milliseconds(0));
			REQUIRE(app.waitUntil([&] { return value("textdisplay[field=length]") != before; }));
		}

		void click(const ui::Target& target, int count = 1)
		{
			app.ui().click(window, target, ui::MouseButton::Left, count, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Types into a field of the drum sound list, then waits until the list shows what the engine made of it.
		void type(const std::string& selector, const std::string& text, const std::string& shown)
		{
			click(of(selector), 2);
			app.ui().key(window, "Mod+A");
			app.ui().text(window, text);
			app.ui().key(window, "Enter");
			app.shell().step(std::chrono::milliseconds(0));
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json found = elements(selector);
					return !found.empty() && found.at(0).at("attributes").value("value", "") == shown;
				}));
		}

		// Chooses an option of a drop-down list in the editor window by its value, as the inspector tests do.
		void choose(const std::string& selector, const std::string& value)
		{
			const Json options = test::selectOptions(app, selector, window);
			const auto found = std::find_if(
				options.begin(), options.end(), [&](const Json& option) { return option.at("value") == value; });
			REQUIRE(found != options.end());
			const int index = static_cast<int>(std::distance(options.begin(), found));
			click(of(selector));
			// A drop-down's popup is laid out when its window renders (RmlUi does it in OnRender), which a
			// headless run doesn't do between the clicks: render the window once, so the option has its box
			// where the popup shows it, and the click lands on the option chosen.
			app.ui().screenshot(window, {});
			Rml::Element* option = nullptr;
			ui::Window* foundWindow = nullptr;
			if (window.has_value())
				foundWindow = app.shell().find(*window);
			REQUIRE(foundWindow != nullptr);
			Rml::Context& context = foundWindow->context();
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				if (Rml::ElementDocument* document = context.GetDocument(i))
					if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(document->QuerySelector(selector)))
						option = select->GetOption(index);
			REQUIRE(option != nullptr);
			const Rml::Vector2f at = option->GetAbsoluteOffset(Rml::BoxArea::Border) +
				(option->GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
			app.ui().click(window,
				{"", 0, ui::Point{static_cast<int>(std::lround(at.x)), static_cast<int>(std::lround(at.y))}},
				ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// The options of a drop-down list in the editor window, as the UI tools' DOM has them.
		Json options(const std::string& selector) { return test::selectOptions(app, selector, window); }

		// Types into a text field of the Drum Map Setup and presses Enter.
		void write(const std::string& selector, const std::string& text)
		{
			INFO(selector);
			REQUIRE(app.waitUntil([&] { return !elements(selector).empty(); }));
			click(of(selector));
			app.ui().key(window, "Mod+A");
			app.ui().text(window, text);
			app.ui().key(window, "Enter");
			app.shell().step(std::chrono::milliseconds(0));
		}

		std::string value(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.empty() ? std::string() : found.at(0).at("attributes").value("value", std::string());
		}

		// Waits until the editor shows the grid type with this label and the sound with this snap. The engine has a
		// change at once, the editor some steps later: the view with editor.changed, the drum map with the project it
		// reads after history.changed. A drumstick gesture before that goes by the old grid (#1791).
		void shows(const std::string& gridType, int pitch, const std::string& snap)
		{
			REQUIRE(app.waitUntil(
				[&]
				{
					return elements("#drum-grid-type").at(0).value("text", "") == gridType &&
						value(sound(pitch) + " .drum-sound-snap") == snap;
				}));
		}

		midi::DummyBackend* ports = nullptr; // the app's MIDI backend, with the loopback "Synth"
		test::UiApp app;
		std::optional<ui::WindowId> window;
		uint64_t track = 0;
		uint64_t map = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("the drum editor lists the drum map's sounds and shows notes as diamonds on their rows", "[ui]")
{
	Fixture f;
	CHECK(f.app.call("editor.get", {{"editor", "window"}}).at("content") == "drum");
	CHECK(f.elements(sound(36) + " .drum-sound-name").at(0).at("attributes").at("value") == "Bass Drum 1");
	CHECK(f.elements(sound(36) + " .drum-sound-pitch").at(0).at("text") == "C1");
	CHECK(f.elements("#drum-map").at(0).value("text", "") == "Kit");
	f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", g_quarter}, {"length", g_sixteenth}, {"pitch", 38}, {"velocity", 0.5}},
					{{"position", 0}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 2; }));
	f.scroll(37);
	// Each diamond is on its sound's row, centered on its start.
	const Json grid = f.box(".key-editor-grid");
	const Json snare = f.box(".drum-note[note=\"" + std::to_string(f.partNotes()[1].at("id").get<uint64_t>()) + "\"]");
	const Json row = f.box(sound(38));
	const double center = snare.at("x").get<double>() + (snare.at("width").get<double>() / 2.0);
	CHECK(std::abs(center - grid.at("x").get<double>() - (grid.at("width").get<double>() / 4.0)) <= 2.0);
	CHECK(snare.at("y").get<double>() >= row.at("y").get<double>() - 4.0);
	CHECK(snare.at("y").get<double>() + snare.at("height").get<double>() <=
		row.at("y").get<double>() + row.at("height").get<double>() + 4.0);

	// The drum sound list changes the map: the mute button and the O-note typed.
	f.click(of(sound(38) + " .drum-sound-mute"));
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(38).at("mute") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(sound(38) + " .drum-sound-mute", "checked"); }));
	f.type(sound(36) + " textdisplay[sound-field=oNote]", "C2", "C2");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(36).at("oNote") == 48; }));
	f.type(sound(36) + " textdisplay[sound-field=channel]", "Any", "Any");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(36).at("channel").is_null(); }));
	f.type(sound(36) + " textdisplay[sound-field=name]", "Kick", "Kick");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(36).at("name") == "Kick"; }));
}

TEST_CASE("the drumstick inserts notes of the sound's snap with Drum-Map Link and deletes them", "[ui]")
{
	Fixture f;
	f.app.call("drumMap.set", {{"map", f.map}, {"sounds", {{{"pitch", 42}, {"snap", "1/8"}}}}});
	f.scroll(42);
	f.click(of(".key-tool[key-tool=draw]"));
	REQUIRE(f.has(".key-tool[key-tool=draw]", "checked"));
	CHECK(f.elements(".key-tool[key-tool=draw]").at(0).value("text", "") == "Drumstick");
	f.click(of("#key-length-quantize"));
	f.click(of("#key-length-menu menuitem[length=\"drumMap\"]"));
	REQUIRE(
		f.app.waitUntil([&] { return f.elements("#key-length-quantize").at(0).value("text", "") == "Drum-Map Link"; }));
	CHECK(f.app.call("editor.get", {{"editor", "window"}}).at("lengthQuantize") == "drumMap");
	// A click inserts a note at the snapped position, as long as the hi-hat's snap.
	f.click(f.at(4.2, 42));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	CHECK(f.partNotes()[0].at("pitch") == 42);
	CHECK(f.partNotes()[0].at("position") == g_quarter);
	CHECK(f.partNotes()[0].at("length") == g_quarter / 2);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 1; }));
	// A click on a note deletes it (p. 1242).
	f.click(of(".drum-note"));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().empty(); }));
	// A drag to the right inserts notes at every step of the grid (p. 1241).
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").empty(); }));
	f.app.ui().drag(f.window, f.at(0.2, 36), f.at(3.5, 36));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 4; }));
	CHECK(f.partNotes()[3].at("position") == 3 * g_sixteenth);
}

TEST_CASE("the Map menu assigns, adds, copies and removes drum maps", "[ui]")
{
	Fixture f;
	f.click(of("#drum-map"));
	CHECK(f.elements("#drum-map-menu menuitem[drum-map]").size() == 3); // No Drum Map, GM Map, Kit
	CHECK(f.elements("#drum-map-menu menuitem[checked]").at(0).value("text", "") == "Kit");
	f.click(of("#drum-map-menu menuitem[drum-map-action=new]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("drumMaps").size() == 3; }));
	// The new map is the track's.
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-map").at(0).value("text", "") == "Empty Map"; }));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements(sound(0) + " .drum-sound-name").at(0).at("attributes").at("value") == "Sound 1"; }));
	f.click(of("#drum-map"));
	f.click(of("#drum-map-menu menuitem[drum-map-action=remove]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("drumMaps").size() == 2; }));
	// Without a map, the list names the pitches.
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-map").at(0).value("text", "") == "No Drum Map"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(sound(36) + " .drum-sound-name").empty(); }));
	f.click(of("#drum-map"));
	f.click(of("#drum-map-menu menuitem[drum-map=\"" + std::to_string(f.map) + "\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-map").at(0).value("text", "") == "Kit"; }));
}

TEST_CASE("Open Drum Editor opens the selected MIDI parts in the drum editor window", "[ui]")
{
	test::UiApp app{{1200, 800}};
	ui::EventDisplay& display = app.appUi().showProject();
	const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return display.project().at("midiParts").size() == 1; }));
	display.select({part});
	app.shell().step(std::chrono::milliseconds(0));
	for (const char* command : {"drumMap.load", "drumMap.save"})
		CHECK(app.ui()
				  .dom(std::nullopt, std::string("#edit-menu menuitem[command=\"") + command + "\"]", 0)
				  .at("elements")
				  .size() == 1);
	// The MIDI menu's Open Drum Editor, Drum Map Setup and O-Note Conversion (pp. 1221, 1235, 1240).
	for (const char* command : {"editor.openDrum", "drumMap.setup", "midi.convertONotes"})
		CHECK(app.ui()
				  .dom(std::nullopt, std::string("#midi-menu menuitem[command=\"") + command + "\"]", 0)
				  .at("elements")
				  .size() == 1);
	const Json gm = app.call("project.get").at("drumMaps").at(0).at("id");
	app.call("drumMap.set", {{"map", gm}, {"sounds", {{{"pitch", 36}, {"oNote", 24}}}}});
	app.call("track.set", {{"track", track}, {"drumMap", gm}});
	app.call("note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}}}}});
	app.keys().run("midi.convertONotes", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(
		[&] { return app.call("project.get").at("midiParts").at(0).at("notes").at(0).at("pitch") == 24; }));
	app.call("track.set", {{"track", track}, {"drumMap", 0}});
	app.keys().run("editor.openDrum", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
	CHECK(app.call("editor.get", {{"editor", "window"}}).at("content") == "drum");
	const ui::WindowId window = app.appUi().editorWindowId();
	// Without a drum map the list names the pitches only.
	REQUIRE(app.waitUntil([&] { return app.ui().dom(window, ".drum-sound", 0).at("elements").size() == 128; }));
	CHECK(app.ui().dom(window, ".drum-sound-name", 0).at("elements").empty());
}

TEST_CASE(
	"the drum sound list's Output is a pop-up of the MIDI output ports, and the list reverses with Pitch Visibility "
	"and auditions sounds",
	"[ui]")
{
	Fixture f("instrument");
	f.scroll(36);
	// The Output chooser (p. 1238): Default first, then the instrument tracks and the ports, with the sound's own
	// choice selected. The fixture's instrument track is the only one.
	const Json project = f.app.call("project.get");
	const Json instrument = project.at("tracks").at(0);
	const std::string instrumentChannel = std::to_string(instrument.at("channel").get<uint64_t>());
	const std::string output = sound(36) + " select[sound-field=output]";
	REQUIRE(f.app.waitUntil([&] { return f.options(output).size() == 3; })); // Default, the instrument track, Synth
	CHECK(f.options(output).at(0).at("value") == "");
	CHECK(f.options(output).at(0).at("text") == "Default");
	CHECK(f.options(output).at(0).at("selected") == true);
	CHECK(f.options(output).at(1).at("value") == instrumentChannel);
	CHECK(f.options(output).at(1).at("text") == instrument.at("name").get<std::string>());
	CHECK(f.options(output).at(2).at("value") == "dummy/out/Synth");
	CHECK(f.options(output).at(2).at("text") == "Synth");
	// An instrument as the sound's output.
	f.choose(output, instrumentChannel);
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(36).at("output") == instrumentChannel; }));
	REQUIRE(f.app.waitUntil([&] { return f.options(output).at(1).at("selected") == true; }));
	f.choose(output, "dummy/out/Synth");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(36).at("output") == "dummy/out/Synth"; }));
	REQUIRE(f.app.waitUntil([&] { return f.options(output).at(2).at("selected") == true; }));
	f.choose(output, "");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(36).at("output").get<std::string>().empty(); }));
	REQUIRE(f.app.waitUntil([&] { return f.options(output).at(0).at("selected") == true; }));
	// A port that isn't there now stays in the list, as unavailable, and stays the sound's output.
	f.app.call("drumMap.set", {{"map", f.map}, {"sounds", {{{"pitch", 36}, {"output", "dummy/out/Gone"}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.options(output).size() == 4; }, std::chrono::seconds(30)));
	CHECK(f.options(output).at(3).at("value") == "dummy/out/Gone");
	CHECK(f.options(output).at(3).at("selected") == true);

	// Pitch Visibility's Reverse Drum Sound List (pp. 1223-1224, 1234): the list from the bottom.
	CHECK(f.elements(".drum-sound").at(0).at("attributes").at("pitch") == "0");
	f.click(of("#drum-pitch-options"));
	f.click(of("#drum-pitch-menu menuitem[setting=reverseSounds]"));
	REQUIRE(
		f.app.waitUntil([&] { return f.app.call("editor.get", {{"editor", "window"}}).at("reverseSounds") == true; }));
	CHECK(f.elements(".drum-sound").at(0).at("attributes").at("pitch") == "0"); // Pitch Visibility is off
	f.click(of(".key-input[setting=pitchVisibility]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-sound").at(0).at("attributes").at("pitch") == "127"; }));

	// A click on a sound's pitch plays it as its I-note comes in: the O-note on the sound's channel (p. 1236). The
	// sound's output goes back to Default, so the note plays on the track's own instrument, not on the gone port.
	f.app.call("drumMap.set",
		{{"map", f.map},
			{"sounds",
				{{{"pitch", 36}, {"iNote", 45}, {"oNote", 35}, {"channel", 3}, {"output", ""}},
					{{"pitch", 45}, {"iNote", 100}}}}});
	test::NoteProbe heard(f.app, f.track);
	f.scroll(36);
	f.click(of(sound(36) + " .drum-sound-pitch"));
	CHECK(heard.plays({{0x93, 35, 100}, {0x83, 35, 0}}));
	// A sound whose I-note an earlier sound has too plays itself, not the earlier one.
	f.app.call("drumMap.set", {{"map", f.map}, {"sounds", Json::array({{{"pitch", 47}, {"iNote", 45}}})}});
	heard.clear();
	f.scroll(47);
	f.click(of(sound(47) + " .drum-sound-pitch"));
	CHECK(heard.plays({{0x99, 47, 100}, {0x89, 47, 0}}));
}

TEST_CASE("Show Note Length shows boxes, and the drumstick deletes a sound's notes with a drag", "[ui]")
{
	Fixture f;
	f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", g_sixteenth}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 2 * g_sixteenth}, {"length", g_sixteenth}, {"pitch", 38}, {"velocity", 0.5}},
					{{"position", 3 * g_sixteenth}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 8 * g_sixteenth}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 5; }));
	f.click(of(".key-input[setting=showNoteLength]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").empty() && f.elements(".key-note").size() == 5; }));
	f.click(of(".key-input[setting=showNoteLength]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 5; }));

	// From the first note to the fourth sixteenth: the bass drum's notes there go, the snare's and the later one stay.
	f.scroll(37);
	f.click(of(".key-tool[key-tool=draw]"));
	f.app.ui().drag(f.window, f.at(0.0, 36), f.at(3.5, 36));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));
	CHECK(f.partNotes()[0].at("pitch") == 38);
	CHECK(f.partNotes()[1].at("position") == 8 * g_sixteenth);
	f.app.call("history.undo"); // one undo step
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 5; }));
}

TEST_CASE("the Drum Map Setup lists the maps, renames them and changes their sounds", "[ui]")
{
	Fixture f;
	f.click(of("#drum-map"));
	f.click(of("#drum-map-menu menuitem[drum-map-action=setup]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-maps listitem").size() == 2; })); // GM Map, Kit
	// The editor's track's map shows.
	REQUIRE(f.app.waitUntil([&] { return f.value("#drum-map-name") == "Kit"; }));
	f.write("#drum-map-name", "Rock Kit");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("name") == "Rock Kit"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-maps listitem").at(1).value("text", "") == "Rock Kit"; }));

	// A sound at the top of the list, where it shows without scrolling.
	const std::string kick = ".sound-row[pitch=\"2\"] ";
	f.write(kick + "input[key=oNote]", "C2");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(2).at("oNote") == 48; }));
	f.write(kick + "input[key=iNote]", "40");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(2).at("iNote") == 40; }));
	f.write(kick + "input[key=channel]", "Any");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(2).at("channel").is_null(); }));
	f.write(kick + "input[key=channel]", "3");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(2).at("channel") == 2; }));
	// The output as a pop-up of the MIDI output ports (p. 1238), not a typed key.
	f.choose(kick + "select[key=output]", "dummy/out/Synth");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(2).at("output") == "dummy/out/Synth"; }));
	f.choose(kick + "select[key=output]", "");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(2).at("output").get<std::string>().empty(); }));
	f.write(kick + "input[key=name]", "Kick");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(2).at("name") == "Kick"; }));
	f.write(kick + "input[key=snap]", "1/8");
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(2).at("snap") == "1/8"; }));
	f.click(of(kick + "input[key=mute]"));
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("sounds").at(2).at("mute") == true; }));
	// Wait until the list shows the muted sound again, so that the next write goes into its field.
	REQUIRE(
		f.app.waitUntil([&] { return f.elements(kick + "input[key=mute]").at(0).at("attributes").contains("checked"); },
			std::chrono::seconds(30)));
	// A snap that isn't a note value: the engine's message, and the field as it was.
	f.write(kick + "input[key=snap]", "1/7");
	REQUIRE(f.app.waitUntil(
		[&] { return !f.elements("#drum-maps-message").at(0).value("text", "").empty(); }, std::chrono::seconds(30)));
	CHECK(f.value(kick + "input[key=snap]") == "1/8");

	// New Map adds a map and shows it; Remove removes it.
	f.click(of("#drum-map-new"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("drumMaps").size() == 3; }));
	REQUIRE(f.app.waitUntil([&] { return f.value("#drum-map-name") == "Empty Map"; }));
	f.click(of("#drum-map-remove"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("drumMaps").size() == 2; }));
	// A map added elsewhere shows.
	f.app.call("drumMap.add", {{"name", "From Lua"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-maps listitem").size() == 3; }));
}

TEST_CASE("the Drum Map Setup's Score tab changes the sounds' score settings", "[ui]")
{
	// Display Note, Noteheads, Voice, Instrument Type and Technique (reference manual p. 1237, #1838).
	Fixture f;
	f.click(of("#drum-map"));
	f.click(of("#drum-map-menu menuitem[drum-map-action=setup]"));
	REQUIRE(f.app.waitUntil([&] { return f.value("#drum-map-name") == "Kit"; }));
	f.click(of("#drum-map-score-tab"));
	const std::string row = "#drum-map-score .sound-row[pitch=\"2\"] ";
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-map-score .sound-row").size() == 128; }));
	CHECK(f.elements("#drum-map-sounds .sound-row").empty());
	const auto sound = [&f] { return f.drumMap().at("sounds").at(2); };

	f.write(row + "input[key=displayNote]", "C3");
	REQUIRE(f.app.waitUntil([&] { return sound().at("displayNote") == 60; }));
	REQUIRE(f.app.waitUntil([&] { return f.value(row + "input[key=displayNote]") == "C3"; }));
	f.write(row + "input[key=displayNote]", "H9");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#drum-maps-message").at(0).value("text", "").empty(); }));
	CHECK(f.value(row + "input[key=displayNote]") == "C3");

	// Each pop-up offers what drumMap.set takes, once it has the focus.
	Json properties;
	const Json commands = f.app.call("engine.commands").at("commands");
	for (const Json& command : commands)
		if (command.at("name") == "drumMap.set")
			properties = command.at("parameters").at("properties").at("sounds").at("items").at("properties");
	for (const auto& choice : {std::pair<std::string, std::string>{"notehead", "triangleUp"}, {"voice", "down2"},
			 {"instrumentType", "snareDrum"}, {"technique", "mute"}})
	{
		const std::string& key = choice.first;
		const std::string& value = choice.second;
		INFO(key);
		std::string select = row;
		select.append("select[key=").append(key).append("]");
		REQUIRE(f.app.waitUntil([&] { return f.options(select).size() == 1; }));
		f.click(of(select)); // opens it, with its options
		REQUIRE(f.app.waitUntil([&] { return f.options(select).size() > 1; }));
		std::set<std::string> offered;
		for (const Json& option : f.options(select))
			offered.insert(option.at("value").get<std::string>());
		CHECK(offered == properties.at(key).at("enum").get<std::set<std::string>>());
		CHECK(f.options(select).size() == offered.size()); // each once
		f.click(of(select));                               // and closes it
		f.choose(select, value);
		REQUIRE(f.app.waitUntil([&] { return sound().at(key) == value; }));
		REQUIRE(f.app.waitUntil([&] { return f.value(select) == value; }));
	}

	f.click(of("#drum-map-sounds-tab"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-map-sounds .sound-row").size() == 128; }));
	CHECK(f.elements("#drum-map-score .sound-row").empty());
	CHECK(f.options("#drum-map-output").size() == 1); // shown three times, its port is there once
}

TEST_CASE("the Drum Map Setup's Output pop-up and auditioning a sound in the setup", "[ui]")
{
	Fixture f;
	// An instrument track, which the sounds' Output choosers list beside the MIDI output ports (p. 1238).
	const Json instrument = f.app.call("track.add", {{"type", "instrument"}}).at("track");
	// A sound with its own output, its O-note on its channel, and a Default one.
	f.app.call("drumMap.set",
		{{"map", f.map},
			{"sounds",
				{{{"pitch", 2}, {"oNote", 50}, {"channel", 5}, {"output", "dummy/out/Synth"}},
					{{"pitch", 3}, {"oNote", 52}, {"channel", nullptr}, {"output", ""}}}}});
	f.click(of("#drum-map"));
	f.click(of("#drum-map-menu menuitem[drum-map-action=setup]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-maps listitem").size() == 2; })); // GM Map, Kit
	// The Output pop-up in the lower left corner lists the MIDI output ports (p. 1236), here Synth.
	const std::string popUp = "#drum-map-output";
	REQUIRE(f.app.waitUntil([&] { return f.options(popUp).size() == 1; }));
	CHECK(f.options(popUp).at(0).at("value") == "dummy/out/Synth");
	CHECK(f.options(popUp).at(0).at("selected") == true);
	// Each sound's Output chooser: Default first, the instrument track, the port, the sound's own choice selected.
	const std::string kick = ".sound-row[pitch=\"2\"] ";
	const std::string snare = ".sound-row[pitch=\"3\"] ";
	const std::string instrumentChannel = std::to_string(instrument.at("channel").get<uint64_t>());
	REQUIRE(f.app.waitUntil([&] { return f.options(kick + "select[key=output]").size() == 3; }));
	CHECK(f.options(kick + "select[key=output]").at(0).at("text") == "Default");
	CHECK(f.options(kick + "select[key=output]").at(1).at("value") == instrumentChannel);
	CHECK(f.options(kick + "select[key=output]").at(2).at("value") == "dummy/out/Synth");
	CHECK(f.options(kick + "select[key=output]").at(2).at("selected") == true);  // its own output
	CHECK(f.options(snare + "select[key=output]").at(0).at("selected") == true); // Default

	// What arrives at the loopback's input when the port is played.
	std::vector<std::vector<int>> heard;
	auto input = f.ports->openInput("Synth", [&heard](const audio::MidiMessage& message, HostTime)
		{ heard.push_back({message.bytes[0], message.bytes[1]}); });
	// A click on a sound's pitch auditions it in the setup (p. 1236): on its own output, with its O-note and channel.
	f.click(of(kick + ".pitch"));
	REQUIRE(f.app.waitUntil([&] { return heard.size() == 1; }));
	CHECK(heard.at(0) == std::vector<int>({0x95, 50}));
	// A Default sound plays on the Output pop-up's port.
	f.click(of(snare + ".pitch"));
	REQUIRE(f.app.waitUntil([&] { return heard.size() == 3; }));
	CHECK(heard.at(1) == std::vector<int>({0x85, 50})); // the first sound's note-off
	CHECK(heard.at(2) == std::vector<int>({0x90, 52})); // channel Any: 1
	// Closing the setup ends the sounding note there.
	f.click(of("#drum-maps-close"));
	REQUIRE(f.app.waitUntil([&] { return heard.size() == 4; }));
	CHECK(heard.at(3) == std::vector<int>({0x80, 52}));
}

TEST_CASE("the Drum Map Setup keeps the chosen Output port when New Map ends typing a map's name", "[ui]")
{
	Fixture f;
	f.ports->addLoopback("Drums");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("midi.ports").at("ports").size() == 4; }));
	f.click(of("#drum-map"));
	f.click(of("#drum-map-menu menuitem[drum-map-action=setup]"));
	const std::string popUp = "#drum-map-output";
	REQUIRE(f.app.waitUntil([&] { return f.options(popUp).size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.value("#drum-map-name") == "Kit"; }));
	const auto second = f.options(popUp).at(1).at("value").get<std::string>();
	f.choose(popUp, second);
	REQUIRE(f.app.waitUntil([&] { return f.options(popUp).at(1).at("selected") == true; }));

	// Without Enter: the press on New Map renames the map and the release adds one, before the next update.
	f.click(of("#drum-map-name"));
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "Rock Kit");
	f.click(of("#drum-map-new"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-maps listitem").size() == 3; }));
	REQUIRE(f.app.waitUntil([&] { return f.value("#drum-map-name") == "Empty Map"; }));
	CHECK(f.drumMap().at("name") == "Rock Kit");
	REQUIRE(f.options(popUp).size() == 2);
	CHECK(f.options(popUp).at(1).at("value") == second);
	CHECK(f.options(popUp).at(1).at("selected") == true);
	CHECK(f.value(popUp) == second);

	// A Default sound is auditioned on it.
	size_t heard = 0;
	const std::string id = second.substr(second.rfind('/') + 1);
	auto input = f.ports->openInput(id, [&heard](const audio::MidiMessage&, HostTime) { ++heard; });
	f.click(of(".sound-row[pitch=\"2\"] .pitch"));
	CHECK(f.app.waitUntil([&] { return heard == 1; }));
}

TEST_CASE("the setup's audition ends the note as it started when its sound changes meanwhile", "[ui]")
{
	Fixture f;
	f.app.call("drumMap.set",
		{{"map", f.map}, {"sounds", {{{"pitch", 2}, {"oNote", 50}, {"channel", 5}, {"output", "dummy/out/Synth"}}}}});
	f.click(of("#drum-map"));
	f.click(of("#drum-map-menu menuitem[drum-map-action=setup]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-maps listitem").size() == 2; })); // GM Map, Kit
	const std::string kick = ".sound-row[pitch=\"2\"] ";
	// What arrives at the loopback's input when the port is played.
	std::vector<std::vector<int>> heard;
	auto input = f.ports->openInput("Synth", [&heard](const audio::MidiMessage& message, HostTime)
		{ heard.push_back({message.bytes[0], message.bytes[1]}); });
	f.click(of(kick + ".pitch"));
	REQUIRE(f.app.waitUntil([&] { return heard.size() == 1; }));
	CHECK(heard.at(0) == std::vector<int>({0x95, 50}));
	// The sound's O-note changes and it is muted; closing the setup still ends the original note, on the
	// original port and channel.
	f.app.call("drumMap.set", {{"map", f.map}, {"sounds", {{{"pitch", 2}, {"oNote", 60}, {"mute", true}}}}});
	f.click(of("#drum-maps-close"));
	REQUIRE(f.app.waitUntil([&] { return heard.size() == 2; }));
	CHECK(heard.at(1) == std::vector<int>({0x85, 50}));
}

TEST_CASE("with Show Note Length the object selection tool and the drumstick resize notes at their ends", "[ui]")
{
	Fixture f;
	f.app.call("note.add",
		{{"part", f.part}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 36}, {"velocity", 0.5}}}}});
	f.click(of(".key-input[setting=showNoteLength]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").empty() && f.elements(".key-note").size() == 1; }));
	f.scroll(36);
	const auto end = [&] { return f.inside(".key-note", f.box(".key-note").at("width").get<double>() - 2.0); };
	// The object selection tool drags the end to the sixth sixteenth (p. 1242).
	f.click(of(".key-note"));
	f.resize(end(), f.at(6.0, 36));
	CHECK(f.partNotes()[0].at("length") == 6 * g_sixteenth);
	// The drumstick changes the length at the note's ends too, and still deletes the note in its middle.
	f.click(of(".key-tool[key-tool=draw]"));
	f.resize(end(), f.at(8.0, 36));
	CHECK(f.partNotes()[0].at("length") == 8 * g_sixteenth);
	CHECK(f.partNotes()[0].at("position") == 0);
	f.resize(f.inside(".key-note", 2.0), f.at(2.0, 36));
	CHECK(f.partNotes()[0].at("position") == 2 * g_sixteenth);
	CHECK(f.partNotes()[0].at("length") == 6 * g_sixteenth);
	f.click(f.at(4.0, 36));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().empty(); }));
}

TEST_CASE("with Sizing Applies Time Stretch the drumstick still resizes each selected note", "[ui]")
{
	// Time stretch is the object selection tool's sizing (pp. 266, 1214, #1856); the drumstick resizes the selected
	// notes at their ends with Show Note Length (p. 1242), each by as much, and moves none.
	Fixture f;
	const Json added = f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 2 * g_quarter}, {"length", g_quarter}, {"pitch", 36}, {"velocity", 0.5}}}}});
	f.click(of(".key-input[setting=showNoteLength]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").empty() && f.elements(".key-note").size() == 2; }));
	f.scroll(36);
	f.click(of(".key-tool[key-tool=objectSelection]"));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements("#key-select-menu menuitem[sizing=timeStretch]").at(0).at("visible") == true; }));
	f.click(of("#key-select-menu menuitem[sizing=timeStretch]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor[sizing=timeStretch]").size() == 1; }));
	Json selection = Json::array();
	for (const Json& note : added.at("notes"))
		selection.push_back({{"part", f.part}, {"note", note.at("id")}});
	f.app.call("editor.set", {{"editor", "window"}, {"selection", selection}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").size() == 2; }));
	f.click(of(".key-tool[key-tool=draw]"));

	// The first note's end from 4 to 6 sixteenths.
	f.resize(f.at(3.95, 36), f.at(6.0, 36));
	const Json notes = f.partNotes();
	CHECK(notes[0].at("position") == 0);
	CHECK(notes[0].at("length") == 6 * g_sixteenth);
	CHECK(notes[1].at("position") == 2 * g_quarter);
	CHECK(notes[1].at("length") == 6 * g_sixteenth);
}

TEST_CASE("the drumstick's delete drag over notes of two parts has the undo step's name of one part's", "[ui]")
{
	// #2014: one part's notes go as a lone note.remove, two parts' in a history.transaction of the same name.
	Fixture f;
	const auto track = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	f.app.call("track.set", {{"track", track}, {"drumMap", f.map}});
	const auto part = f.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	const auto note = [](int64_t position)
	{ return Json{{"position", position}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}}; };
	f.app.call("note.add", {{"part", f.part}, {"notes", {note(0), note(g_sixteenth)}}});
	f.app.call("note.add", {{"part", part}, {"notes", {note(2 * g_sixteenth)}}});
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, part}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 3; }));
	f.scroll(37);
	f.click(of(".key-tool[key-tool=draw]"));
	// Drags from the first note to the sixteenths given; returns the undo step's name, after undoing it.
	const auto drag = [&f](double to, size_t left)
	{
		const auto position = f.app.call("history.get").at("position").get<size_t>();
		f.app.ui().drag(f.window, f.at(0.0, 36), f.at(to, 36));
		f.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == left; }));
		const Json history = f.app.call("history.get");
		REQUIRE(history.at("position") == position + 1);
		const std::string action = history.at("steps").at(position).at("action").get<std::string>();
		f.app.call("history.undo");
		REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 3; }));
		return action;
	};
	CHECK(drag(1.5, 1) == "Remove notes"); // the first part's two notes
	CHECK(drag(3.5, 0) == "Remove notes"); // and the other part's
}

TEST_CASE("the drumstick's click deletes only the note clicked, and a drag also when released outside", "[ui]")
{
	Fixture f;
	// A double and a close flam of the bass drum, and two more notes.
	f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 0}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 10}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 4 * g_sixteenth}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 8 * g_sixteenth}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 5; }));
	f.scroll(36);
	f.click(of(".key-tool[key-tool=draw]"));
	// A click without a drag, right of the note's start, deletes only that note (p. 1242).
	const double width = f.box(".drum-note" + f.noteSelector(0)).at("width").get<double>();
	f.click(f.inside(".drum-note" + f.noteSelector(0), (width / 2.0) + 4.0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 4; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 4; }));
	// A drag from a note to the right that ends above the editor deletes the sound's notes up to there.
	const ui::Point later = f.at(9.0, 36).point.value_or(ui::Point{});
	const ui::Target outside{"", 0, ui::Point{later.x, f.box(".key-editor").at("y").get<int>() - 4}};
	f.app.ui().drag(f.window, f.at(0.0, 36), outside);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().empty(); }));
}

TEST_CASE("the drumstick's drag to the left deletes only the note clicked, not its doubles", "[ui]")
{
	Fixture f;
	f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 4 * g_sixteenth}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 4 * g_sixteenth}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 3; }));
	f.scroll(36);
	f.click(of(".key-tool[key-tool=draw]"));
	// Only a drag to the right deletes the sound's later notes (p. 1242); to the left it is a click.
	f.app.ui().drag(f.window, f.at(4.0, 36), f.at(1.0, 36));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));
	CHECK(f.partNotes()[0].at("position") == 0);
	CHECK(f.partNotes()[1].at("position") == 4 * g_sixteenth);
}

TEST_CASE("the drumstick's drag changes the velocity, with Alt the pitch, with Shift the position", "[ui]")
{
	// Modifying note values while inserting notes (p. 1241).
	Fixture f;
	f.scroll(36);
	f.click(of(".key-tool[key-tool=draw]"));
	const double velocity = f.app.call("editor.get", {{"editor", "window"}}).at("insertVelocity").get<double>();
	const auto up = [&](const ui::Target& target, int dp)
	{
		ui::Target moved = target;
		moved.point->y -= dp;
		return moved;
	};
	// Up: a louder note, one step of 127 per dp counted from the drag threshold of 4 dp, still one note of its sound.
	f.app.ui().drag(f.window, f.at(0.3, 36), up(f.at(0.3, 36), 20));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	CHECK(f.partNotes()[0].at("pitch") == 36);
	CHECK(std::lround(f.partNotes()[0].at("velocity").get<double>() * 127) == std::lround(velocity * 127) + 16);
	// The velocity shows while dragging, and a slip of less than 4 dp keeps the insert velocity. Past it every value
	// is reached, also the ones next to the insert velocity.
	const auto shown = [&] { return f.elements(".key-editor-velocity").at(0).value("text", std::string()); };
	CHECK(f.has(".key-editor-velocity", "off"));
	f.app.ui().press(f.window, f.at(2.3, 36), ui::MouseButton::Left);
	f.app.ui().move(f.window, up(f.at(2.3, 36), 3));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-editor-velocity", "off"); }));
	CHECK(shown() == std::to_string(std::lround(velocity * 127)));
	f.app.ui().move(f.window, up(f.at(2.3, 36), 5));
	CHECK(f.app.waitUntil([&] { return shown() == std::to_string(std::lround(velocity * 127) + 1); }));
	f.app.ui().move(f.window, up(f.at(2.3, 36), -5));
	CHECK(f.app.waitUntil([&] { return shown() == std::to_string(std::lround(velocity * 127) - 1); }));
	f.app.ui().move(f.window, up(f.at(2.3, 36), 12));
	CHECK(f.app.waitUntil([&] { return shown() == std::to_string(std::lround(velocity * 127) + 8); }));
	f.app.ui().move(f.window, up(f.at(2.3, 36), 3));
	f.app.ui().release(f.window, up(f.at(2.3, 36), 3), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));
	CHECK(f.has(".key-editor-velocity", "off"));
	CHECK(f.partNotes()[1].at("position") == 2 * g_sixteenth);
	CHECK(std::lround(f.partNotes()[1].at("velocity").get<double>() * 127) == std::lround(velocity * 127));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	// With Alt down a row: the next sound in the list, at the insert velocity.
	f.app.ui().drag(f.window, f.at(4.3, 36), f.at(4.3, 37), {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));
	CHECK(f.partNotes()[1].at("pitch") == 37);
	CHECK(f.partNotes()[1].at("position") == 4 * g_sixteenth);
	CHECK(std::lround(f.partNotes()[1].at("velocity").get<double>() * 127) == std::lround(velocity * 127));
	// With Shift to the right: one note, where the mouse is let go, not a row of them.
	f.app.ui().drag(f.window, f.at(8.3, 36), f.at(11.3, 36), {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 3; }));
	CHECK(f.partNotes()[2].at("position") == 11 * g_sixteenth);
	CHECK(f.partNotes()[2].at("pitch") == 36);
	// With Snap off (Ctrl/Cmd) and Show Note Length to the right: one longer note.
	f.click(of(".key-input[setting=showNoteLength]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").empty() && f.elements(".key-note").size() == 3; }));
	f.app.ui().drag(f.window, f.at(12.3, 36), f.at(15.3, 36), {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 4; }));
	CHECK(f.partNotes()[3].at("length").get<int64_t>() > 2 * g_sixteenth);
}

TEST_CASE("with the grid type Use Snap from Drum Map the drumstick snaps to the sound's snap", "[ui]")
{
	// p. 1227: the bass drum's snap is 1/8, the snare's stays 1/16.
	Fixture f;
	f.app.call("drumMap.set", {{"map", f.map}, {"sounds", Json::array({{{"pitch", 36}, {"snap", "1/8"}}})}});
	f.scroll(36);
	f.click(of("#drum-grid-type"));
	f.click(of("#drum-grid-menu menuitem[grid-type=drumMap]"));
	REQUIRE(
		f.app.waitUntil([&] { return f.app.call("editor.get", {{"editor", "window"}}).at("gridType") == "drumMap"; }));
	f.shows("Drum Map Snap", 36, "1/8");
	f.click(of(".key-tool[key-tool=draw]"));
	// A drag over 3.5 sixteenths: a note at every eighth, the first where the click falls in its eighth.
	f.app.ui().drag(f.window, f.at(0.3, 36), f.at(3.5, 36));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 2; }));
	CHECK(f.partNotes()[0].at("position") == 0);
	CHECK(f.partNotes()[1].at("position") == 2 * g_sixteenth);
	f.click(f.at(7.5, 36));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 3; }));
	CHECK(f.partNotes()[2].at("position") == 6 * g_sixteenth);
	f.click(f.at(7.5, 38)); // the snare's sixteenths
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 4; }));
	CHECK(f.partNotes()[3].at("position") == 7 * g_sixteenth);
	CHECK(f.partNotes()[3].at("pitch") == 38);
}

TEST_CASE("with Alt the drumstick inserts with the length and the snap of the sound under the mouse", "[ui]")
{
	// p. 1241: the note goes to the sound under the mouse, so it takes that sound's length and grid (pp. 1227, 1240).
	Fixture f;
	f.app.call("drumMap.set", {{"map", f.map}, {"sounds", Json::array({{{"pitch", 37}, {"snap", "1/8"}}})}});
	f.app.call("editor.set", {{"editor", "window"}, {"lengthQuantize", "drumMap"}, {"gridType", "drumMap"}});
	f.shows("Drum Map Snap", 37, "1/8");
	f.scroll(36);
	f.click(of(".key-tool[key-tool=draw]"));
	// From the bass drum's sixteenths down to the side stick's eighths, over 3.5 sixteenths: two eighths.
	f.app.ui().drag(f.window, f.at(0.3, 36), f.at(3.5, 37), {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.partNotes().empty(); }));
	REQUIRE(f.partNotes().size() == 2);
	for (size_t i = 0; i < 2; ++i)
	{
		CHECK(f.partNotes()[i].at("pitch") == 37);
		CHECK(f.partNotes()[i].at("position") == static_cast<int64_t>(i) * 2 * g_sixteenth);
		CHECK(f.partNotes()[i].at("length") == 2 * g_sixteenth);
	}
}

TEST_CASE("with Use Snap from Drum Map a note moves and resizes to its sound's snap", "[ui]")
{
	// p. 1227: the bass drum's snap is 1/8, the quantize grid's 1/16.
	Fixture f;
	f.app.call("drumMap.set", {{"map", f.map}, {"sounds", Json::array({{{"pitch", 36}, {"snap", "1/8"}}})}});
	f.app.call("editor.set", {{"editor", "window"}, {"gridType", "drumMap"}});
	f.app.call("note.add",
		{{"part", f.part},
			{"notes", {{{"position", 0}, {"length", 2 * g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 1; }));
	REQUIRE(
		f.app.waitUntil([&] { return f.app.call("editor.get", {{"editor", "window"}}).at("gridType") == "drumMap"; }));
	f.scroll(36);
	// Moved by 3.2 sixteenths: to the nearest eighth, the fourth sixteenth.
	f.click(of(".drum-note"));
	// A second later: the drag's press must not make a double click with the click, whose drag would delete the note.
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->advance(1.0);
	f.app.ui().drag(f.window, f.at(0.0, 36), f.at(3.2, 36));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes()[0].at("position") != 0; }));
	CHECK(f.partNotes()[0].at("position") == 4 * g_sixteenth);
	// Its end dragged on by 3.2 sixteenths with Show Note Length: also to an eighth.
	f.click(of(".key-input[setting=showNoteLength]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").empty() && f.elements(".key-note").size() == 1; }));
	const double width = f.box(".key-note").at("width").get<double>();
	const double x = f.box(".key-note").at("x").get<double>() + width - 2.0;
	const double sixteenth = f.box(".key-editor-grid").at("width").get<double>() / 16.0;
	const int y = f.at(6.0, 36).point.value_or(ui::Point{}).y;
	f.resize({"", 0, ui::Point{static_cast<int>(std::lround(x)), y}},
		{"", 0, ui::Point{static_cast<int>(std::lround(x + (3.2 * sixteenth))), y}});
	CHECK(f.partNotes()[0].at("length") == 6 * g_sixteenth);
}

TEST_CASE("a drumstick drag released outside the editor still inserts its notes", "[ui]")
{
	Fixture f;
	f.scroll(36);
	f.click(of(".key-tool[key-tool=draw]"));
	// To the right over 3.5 sixteenths, released above the editor: a note at every sixteenth, none left drawn.
	const ui::Point later = f.at(3.5, 36).point.value_or(ui::Point{});
	const ui::Target outside{"", 0, ui::Point{later.x, f.box(".key-editor").at("y").get<int>() - 4}};
	f.app.ui().drag(f.window, f.at(0.3, 36), outside);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 4; }));
	CHECK(f.partNotes()[3].at("position") == 3 * g_sixteenth);
	CHECK(f.partNotes()[3].at("pitch") == 36);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.drawing").empty(); }));
	CHECK(f.has(".key-editor-velocity", "off"));
}

TEST_CASE(
	"a drumstick drag follows the mouse outside the editor and out of the window until the button goes up", "[ui]")
{
	Fixture f;
	f.scroll(36);
	f.click(of(".key-tool[key-tool=draw]"));
	const double velocity = f.app.call("editor.get", {{"editor", "window"}}).at("insertVelocity").get<double>();
	const auto shown = [&] { return f.elements(".key-editor-velocity").at(0).value("text", std::string()); };
	// To the right over 3.5 sixteenths, then above the editor: the velocity the note will have follows the mouse
	// there, as the release there takes it.
	f.app.ui().press(f.window, f.at(0.3, 36), ui::MouseButton::Left);
	f.app.ui().move(f.window, f.at(3.5, 36));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-editor-velocity", "off"); }));
	CHECK(shown() == std::to_string(std::lround(velocity * 127)));
	const ui::Point later = f.at(3.5, 36).point.value_or(ui::Point{});
	f.app.ui().move(f.window, {"", 0, ui::Point{later.x, f.box(".key-editor").at("y").get<int>() - 4}});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return shown() != std::to_string(std::lround(velocity * 127)); }));
	const long outside = std::stol(shown());
	CHECK(outside > std::lround(velocity * 127));
	// Out of the window, where no element hears the mouseup, the draw ends where the button goes up: the notes drawn
	// so far go in, with that velocity.
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Context& context = window->context();
	context.ProcessMouseLeave();
	context.ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 4; }));
	for (const Json& note : f.partNotes())
		CHECK(std::lround(note.at("velocity").get<double>() * 127) == outside);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.drawing").empty(); }));
	CHECK(f.has(".key-editor-velocity", "off"));
	// Back in the editor the mouse draws nothing more.
	f.app.ui().move(f.window, f.at(8.5, 36));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements(".key-note.drawing").empty());
	CHECK(f.has(".key-editor-velocity", "off"));
	CHECK(f.partNotes().size() == 4);
}

TEST_CASE("a drumstick drag goes on past the window's edge until the button goes up", "[ui]")
{
	Fixture f;
	f.scroll(36);
	f.click(of(".key-tool[key-tool=draw]"));
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Context& context = window->context();
	// To the right over 3.5 sixteenths, then past the window's right edge: the platform captures the mouse while the
	// button is held, so the moves go on out there, where nothing is hovered. Released there, the draw inserts a note
	// at every sixteenth up to the part's end, not only those it showed at the window's edge.
	f.app.ui().press(f.window, f.at(0.3, 36), ui::MouseButton::Left);
	f.app.ui().move(f.window, f.at(3.5, 36));
	f.app.shell().step(std::chrono::milliseconds(0));
	const int y = f.at(3.5, 36).point.value_or(ui::Point{}).y;
	context.ProcessMouseMove(context.GetDimensions().x + 40, y, 0);
	context.ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 16; }));
	CHECK(f.partNotes()[15].at("position") == 15 * g_sixteenth);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.drawing").empty(); }));
	CHECK(f.has(".key-editor-velocity", "off"));
}

TEST_CASE("a drumstick drag with Shift released out of the window inserts its one moved note", "[ui]")
{
	// p. 1241: with Shift the note moves along instead of repeating. Out of the window the release takes the
	// modifier keys held when the button goes up, as in it.
	Fixture f;
	f.scroll(36);
	f.click(of(".key-tool[key-tool=draw]"));
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Context& context = window->context();
	f.app.ui().press(f.window, f.at(0.3, 36), ui::MouseButton::Left, {"shift"});
	f.app.ui().move(f.window, f.at(3.5, 36), {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	context.ProcessMouseLeave();
	context.ProcessMouseButtonUp(0, Rml::Input::KM_SHIFT);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.partNotes().empty(); }));
	REQUIRE(f.partNotes().size() == 1);
	CHECK(f.partNotes()[0].at("position") == 3 * g_sixteenth);
	CHECK(f.partNotes()[0].at("pitch") == 36);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.drawing").empty(); }));
}

TEST_CASE(
	"a drumstick delete drag ends where the button goes up out of the window, and a lost one with no effect", "[ui]")
{
	// p. 1242: a drag from a note to the right deletes the notes of its sound up to the release.
	Fixture f;
	f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 2 * g_sixteenth}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", 6 * g_sixteenth}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 3; }));
	f.scroll(36);
	f.click(of(".key-tool[key-tool=draw]"));
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Context& context = window->context();
	// From the first note to 3 sixteenths, then out of the window, where no element hears the mouseup: the button
	// going up there deletes the first two.
	f.app.ui().press(f.window, f.at(0.0, 36), ui::MouseButton::Left);
	f.app.ui().move(f.window, f.at(3.0, 36));
	f.app.shell().step(std::chrono::milliseconds(0));
	context.ProcessMouseLeave();
	context.ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	CHECK(f.partNotes()[0].at("position") == 6 * g_sixteenth);
	// A press on the last note that loses the mouse before it moves, as when the window loses the focus, gets no
	// release at all. It ends with the next press, also one outside the grid: a click on a sound's pitch deletes
	// nothing.
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 1; }));
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->advance(1.0); // no double click with the press before
	f.app.ui().press(f.window, f.at(6.0, 36), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	context.ProcessMouseLeave();
	context.ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(of(sound(38) + " .drum-sound-pitch"));
	CHECK_FALSE(f.app.waitUntil([&] { return f.partNotes().empty(); }, std::chrono::milliseconds(300)));
}

TEST_CASE("a drumstick draw whose release was lost ends without its effect as the mouse leaves the window or at the "
		  "next press",
	"[ui]")
{
	Fixture f;
	f.scroll(36);
	f.click(of(".key-tool[key-tool=draw]"));
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Context& context = window->context();
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	// The mouse leaves the window before it moves, as when the window loses the focus: no drag starts, so no dragend
	// comes, and the draw ends at the leave, without its effect (#1756).
	f.app.ui().press(f.window, f.at(4.0, 36), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.elements(".key-note.drawing").size() == 1);
	context.ProcessMouseLeave();
	context.ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements(".key-note.drawing").empty());
	CHECK_FALSE(f.app.waitUntil([&] { return !f.partNotes().empty(); }, std::chrono::milliseconds(300)));

	// A draw whose mouseup never comes at all ends at the next press, here on the drawn note: the end takes the note
	// out while the press still has it as its target, and the press inserts nothing either.
	clock->advance(1.0); // no double click with the press before
	f.app.ui().press(f.window, f.at(4.0, 36), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.elements(".key-note.drawing").size() == 1);
	const Json drawn = f.box(".key-note.drawing");
	// Left of its middle, as the velocity shown beside it covers its right half.
	const ui::Point on{
		static_cast<int>(std::lround(drawn.at("x").get<double>() + (drawn.at("width").get<double>() / 4))),
		static_cast<int>(std::lround(drawn.at("y").get<double>() + (drawn.at("height").get<double>() / 2)))};
	const Rml::Element* hit = context.GetElementAtPoint({static_cast<float>(on.x), static_cast<float>(on.y)});
	REQUIRE(hit != nullptr);
	REQUIRE(hit->IsClassSet("drawing"));
	clock->advance(1.0);
	f.app.ui().press(f.window, {"", 0, on}, ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements(".key-note.drawing").empty());
	f.app.ui().release(f.window, {"", 0, on}, ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(f.app.waitUntil([&] { return !f.partNotes().empty(); }, std::chrono::milliseconds(300)));
	CHECK(f.elements(".key-note.drawing").empty());
}

TEST_CASE("with Use Snap from Drum Map a note moved to another sound snaps to that sound's snap", "[ui]")
{
	// p. 1227: events snap to the snap of their sound, so a note moved to another sound to that one's. The bass
	// drum's snap is 1/8, the snare's and the quantize grid's 1/16.
	Fixture f;
	f.app.call("drumMap.set", {{"map", f.map}, {"sounds", Json::array({{{"pitch", 36}, {"snap", "1/8"}}})}});
	f.app.call("editor.set", {{"editor", "window"}, {"gridType", "drumMap"}});
	f.app.call("note.add",
		{{"part", f.part}, {"notes", {{{"position", 0}, {"length", g_sixteenth}, {"pitch", 38}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 1; }));
	REQUIRE(
		f.app.waitUntil([&] { return f.app.call("editor.get", {{"editor", "window"}}).at("gridType") == "drumMap"; }));
	f.scroll(36);
	// From the snare to the bass drum by 3.2 sixteenths: to the nearest eighth, the fourth sixteenth, not the third.
	f.click(of(".drum-note"));
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->advance(1.0); // no double click with the click, whose drag would delete the note
	f.app.ui().drag(f.window, f.at(0.0, 38), f.at(3.2, 36));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes()[0].at("pitch") == 36; }));
	CHECK(f.partNotes()[0].at("position") == 4 * g_sixteenth);
	// The step input cursor belongs to no sound, as the notes played there can be any: a click on the bass drum's
	// row puts it on the quantize grid.
	f.app.call("editor.set", {{"editor", "window"}, {"stepInput", true}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-editor-step-cursor", "off"); }));
	clock->advance(1.0);
	f.click(f.at(9.2, 36));
	CHECK(f.app.waitUntil(
		[&] { return f.app.call("editor.get", {{"editor", "window"}}).at("stepPosition") == 9 * g_sixteenth; }));
}

TEST_CASE("the object selection tool's double click and drag inserts and deletes several notes of a sound", "[ui]")
{
	Fixture f;
	f.scroll(36);
	// Double click in the empty grid and drag to the right: a note at every step of the grid (p. 1241).
	f.doubleClickDrag(f.at(0.2, 36), f.at(2.0, 36), f.at(3.5, 36));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 4; }));
	CHECK(f.partNotes()[3].at("position") == 3 * g_sixteenth);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 4; }));
	// Double click the second note and drag to the right: it and the later ones go, in one undo step (p. 1242).
	f.doubleClickDrag(f.at(1.0, 36), f.at(2.0, 36), f.at(3.2, 36));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	CHECK(f.partNotes()[0].at("position") == 0);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 4; }));
	// A double click without a drag deletes the note alone.
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 4; }));
	f.click(f.at(2.0, 36), 2);
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 3; }));
}

TEST_CASE("the Drum Map Setup saves a map to a file and loads it", "[ui]")
{
	Fixture f;
	f.click(of("#drum-map"));
	f.click(of("#drum-map-menu menuitem[drum-map-action=setup]"));
	REQUIRE(f.app.waitUntil([&] { return f.value("#drum-map-name") == "Kit"; }));
	f.app.call("drumMap.set", {{"map", f.map}, {"sounds", {{{"pitch", 36}, {"oNote", 24}}}}});
	// Save... writes the map shown, with the extension the user left out.
	const test::TempDir dir;
	f.click(of("#drum-map-save"));
	f.answer(dir.path() / "Kit");
	const std::filesystem::path file = dir.path() / "Kit.drm";
	REQUIRE(f.app.waitUntil([&file] { return std::filesystem::exists(file); }));
	// Load... adds it to the project as a new map, which the setup lists.
	f.click(of("#drum-map-load"));
	f.answer(file);
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("drumMaps").size() == 3; }));
	const Json loaded = f.app.call("project.get").at("drumMaps").at(2);
	CHECK(loaded.at("name") == "Kit");
	CHECK(loaded.at("sounds").at(36).at("oNote") == 24);
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-maps listitem").size() == 3; }));
}

TEST_CASE("Pitch Visibility shows the drum sounds with events, Solo Instrument and the Names menu", "[ui]")
{
	Fixture f;
	f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", g_sixteenth}, {"pitch", 42}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));

	// Show Drum Sounds with Events (pp. 1223-1224, 1234): only the sounds of the notes, with a grid row each.
	f.click(of(".key-input[setting=pitchVisibility]"));
	f.click(of("#drum-pitch-options"));
	f.click(of("#drum-pitch-menu menuitem[visible-sounds=withEvents]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-sound").size() == 2; }));
	CHECK(f.app.call("editor.get", {{"editor", "window"}}).at("visibleSounds") == "withEvents");
	CHECK(f.elements(".drum-sound").at(0).at("attributes").at("pitch") == "36");
	CHECK(f.elements(".key-editor-row").size() == 2);
	const auto on = [&](const std::string& note, int pitch)
	{
		const Json box = f.box(".key-note" + note);
		const double y = box.at("y").get<double>() + (box.at("height").get<double>() / 2.0);
		const Json row = f.box(sound(pitch));
		return y >= row.at("y").get<double>() && y < row.at("y").get<double>() + row.at("height").get<double>();
	};
	CHECK(f.app.waitUntil([&] { return on(f.noteSelector(0), 42) && on(f.noteSelector(1), 36); }));
	// The drumstick inserts on the row under the mouse.
	f.click(of("button.key-tool[key-tool=draw]"));
	f.click(f.at(8, 42));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 3; }));
	CHECK(f.partNotes()[2].at("pitch") == 42);
	CHECK(f.partNotes()[2].at("position") == 8 * g_sixteenth);
	f.click(of("#drum-pitch-options"));
	f.click(of("#drum-pitch-menu menuitem[visible-sounds=withEvents]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-sound").size() == 128; }));
	CHECK(f.elements(".key-editor-row").size() == 128);

	// Solo Instrument (p. 1223).
	f.click(of(".key-input[setting=soloInstrument]"));
	REQUIRE(
		f.app.waitUntil([&] { return f.app.call("editor.get", {{"editor", "window"}}).at("soloInstrument") == true; }));
	CHECK(f.app.waitUntil([&] { return f.has(".key-input[setting=soloInstrument]", "checked"); }));

	// Without a drum map the Names menu's GM Default names the sounds (p. 1239), and the key editor's keys. Solo
	// Instrument requires a map (p. 1223): its button is disabled and unlit then.
	f.app.call("track.set", {{"track", f.track}, {"drumMap", 0}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-sound-name").empty(); }));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements(".key-input[setting=soloInstrument]").at(0).at("attributes").contains("disabled"); }));
	CHECK_FALSE(f.has(".key-input[setting=soloInstrument]", "checked"));
	f.click(of("#drum-names"));
	f.click(of("#drum-names-menu menuitem[name-list=gm]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("tracks").at(0).at("nameList") == "gm"; }));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(sound(36) + " .drum-sound-name").empty(); }));
	CHECK(f.elements(sound(36) + " .drum-sound-name").at(0).at("text") == "Bass Drum 1");
	CHECK(f.elements("#drum-names").at(0).at("text") == "GM Default");
	f.app.call("editor.set", {{"editor", "window"}, {"content", "key"}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements(".key-editor-key.black").empty(); }));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor", "named-keys"); }));
	CHECK(f.elements(".key-editor-key[pitch=\"36\"]").at(0).at("attributes").at("title") == "Bass Drum 1");
	f.app.call("track.set", {{"track", f.track}, {"nameList", "none"}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-editor", "named-keys"); }));
	CHECK(f.elements(".key-editor-key[pitch=\"36\"]").at(0).at("attributes").value("title", "x").empty());

	// The menu's third name list, the pads' names of the drum machine the track plays (#1838): none here.
	f.app.call("editor.set", {{"editor", "window"}, {"content", "drum"}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#drum-names").empty(); }));
	f.click(of("#drum-names"));
	f.click(of("#drum-names-menu menuitem[name-list=pads]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("tracks").at(0).at("nameList") == "pads"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-names").at(0).at("text") == "Pad Names"; }));
	CHECK(f.elements(".drum-sound-name").empty());

	// A MIDI device's patch names for the device the track plays (p. 1239), following changes of the device.
	const Json banks = Json::array({Json{{"name", "Kit"},
		{"patches",
			Json::array(
				{Json{{"name", "Deep Kick"}, {"program", 36}}, Json{{"name", "Tight Snare"}, {"program", 38}}})}}});
	f.app.call("midiDevice.install", {{"name", "Drum Module"}});
	f.app.call("midiDevice.set", {{"name", "Drum Module"}, {"banks", banks}});
	uint64_t channel = 0;
	const Json project = f.app.call("project.get");
	for (const Json& track : project.at("tracks"))
		if (track.at("id") == f.track)
			channel = track.at("channel").get<uint64_t>();
	f.app.call("channel.set", {{"channel", channel}, {"device", "Drum Module"}});
	f.click(of("#drum-names"));
	f.click(of("#drum-names-menu menuitem[name-list=device]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("tracks").at(0).at("nameList") == "device"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-names").at(0).at("text") == "Device Names"; }));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(sound(36) + " .drum-sound-name").empty(); }));
	CHECK(f.elements(sound(36) + " .drum-sound-name").at(0).at("text") == "Deep Kick");
	CHECK(f.elements(sound(38) + " .drum-sound-name").at(0).at("text") == "Tight Snare");
	CHECK(f.elements(sound(37) + " .drum-sound-name").empty());
	const Json renamed = Json::array({Json{{"name", "Kit"},
		{"patches",
			Json::array({Json{{"name", "Boom"}, {"program", 36}}, Json{{"name", "Tight Snare"}, {"program", 38}}})}}});
	f.app.call("midiDevice.set", {{"name", "Drum Module"}, {"banks", renamed}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json names = f.elements(sound(36) + " .drum-sound-name");
			return !names.empty() && names.at(0).at("text") == "Boom";
		}));
}

TEST_CASE("with the grid type Adapt to Zoom the drumstick snaps to a note value the zoom chooses", "[ui]")
{
	// p. 1227: the finest note value from a half note down to a 64th that is at least 12 dp wide.
	Fixture f;
	f.scroll(36);
	f.click(of("#drum-grid-type"));
	f.click(of("#drum-grid-menu menuitem[grid-type=zoom]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("editor.get", {{"editor", "window"}}).at("gridType") == "zoom"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-grid-type").at(0).value("text", "") == "Adapt to Zoom"; }));
	const double width = f.box(".key-editor-grid").at("width").get<double>(); // a bar, at a dp ratio of 1
	double step = 8.0;                                                        // sixteenths
	for (int halvings = 0; halvings <= 5; ++halvings)
		if (const double each = std::ldexp(8.0, -halvings); width * each / 16.0 >= 12.0)
			step = each;
	const auto expected = static_cast<int64_t>(std::floor(7.6 / step) * step * static_cast<double>(g_sixteenth));
	REQUIRE(expected != 7 * g_sixteenth); // not the quantize grid's sixteenths
	f.click(of(".key-tool[key-tool=draw]"));
	f.click(f.at(7.6, 36));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	CHECK(f.partNotes()[0].at("position") == expected);
}

TEST_CASE("Show Drum Sounds in Use by Instrument shows the sounds of a drum track's kit", "[ui]")
{
	// p. 1234: only for an instrument that can tell, here the drum machine's pads that play something.
	Fixture f;
	f.click(of(".key-input[setting=pitchVisibility]"));
	f.click(of("#drum-pitch-options"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.elements("#drum-pitch-menu menuitem[visible-sounds=inUse]")
				.at(0)
				.at("attributes")
				.contains("disabled");
		}));
	f.click(of("#drum-pitch-options")); // closes the menu

	const Json drums = f.app.call("drum.create");
	f.app.call("track.set", {{"track", drums.at("track").at("id")}, {"drumMap", f.map}});
	const auto part =
		f.app.call("midiPart.add", {{"track", drums.at("track").at("id")}, {"position", 0}, {"length", g_bar}})
			.at("part")
			.at("id");
	// A note of a pad and one of a pitch without a pad, both selected.
	const Json added = f.app.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_sixteenth}, {"pitch", 100}, {"velocity", 0.5}}}}});
	const std::string padId = std::to_string(added.at("notes").at(0).at("id").get<uint64_t>());
	const std::string padlessId = std::to_string(added.at("notes").at(1).at("id").get<uint64_t>());
	const std::string padless = ".key-note[note=\"" + padlessId + "\"]";
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
	f.app.call("editor.set",
		{{"editor", "window"},
			{"selection",
				{{{"part", part}, {"note", added.at("notes").at(0).at("id")}},
					{{"part", part}, {"note", added.at("notes").at(1).at("id")}}}}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements(".controller-bar[note=\"" + padlessId + "\"]").empty(); }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return !f.elements("#drum-pitch-menu menuitem[visible-sounds=inUse]")
						.at(0)
						.at("attributes")
						.contains("disabled");
		}));
	f.click(of("#drum-pitch-options"));
	f.click(of("#drum-pitch-menu menuitem[visible-sounds=inUse]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-sound").size() == 11; })); // the kit's pads
	CHECK(f.elements(".drum-sound").at(0).at("attributes").at("pitch") == "36");
	CHECK(f.elements(".key-editor-row").size() == 11);
	// The note of the sound the list hides isn't shown on any row, until the option is off again.
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 1; }));
	CHECK(f.elements(padless).empty());
	// Nor in the controller lanes, and it leaves the selection: the palette transposes only the shown note.
	CHECK(f.app.waitUntil([&] { return f.elements(".controller-bar[note=\"" + padlessId + "\"]").empty(); }));
	CHECK(f.elements(".controller-bar[note=\"" + padId + "\"]").size() == 1);
	CHECK(f.app.call("editor.get", {{"editor", "window"}}).at("selection").size() == 1);
	f.click(of(".key-transpose[semitones=\"12\"]"));
	const auto pitchOf = [&](const Json& id)
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == part)
				for (const Json& note : each.at("notes"))
					if (note.at("id") == id)
						return note.at("pitch").get<int>();
		return -1;
	};
	REQUIRE(f.app.waitUntil([&] { return pitchOf(added.at("notes").at(0).at("id")) == 48; }));
	CHECK(pitchOf(added.at("notes").at(1).at("id")) == 100);
	f.click(of("#drum-pitch-options"));
	f.click(of("#drum-pitch-menu menuitem[visible-sounds=inUse]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-sound").size() == 128; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 2; }));
	CHECK(f.elements(padless).size() == 1);
}

TEST_CASE("Show Drum Sounds in Use by Instrument follows a pad that the drum machine resets", "[ui]")
{
	// Reset Pad changes only the drum track's channel: the editor reads no project after it (#1881), but asks for
	// its view again, whose sounds in use come from the pads.
	Fixture f;
	const Json drums = f.app.call("drum.create");
	const Json track = drums.at("track").at("id");
	f.app.call("track.set", {{"track", track}, {"drumMap", f.map}});
	const auto part =
		f.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}}).at("part").at("id");
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
	f.app.call("editor.set", {{"editor", "window"}, {"pitchVisibility", true}, {"visibleSounds", "inUse"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-sound").size() == 11; })); // the kit's pads
	CHECK(f.elements(".drum-sound").at(0).at("attributes").at("pitch") == "36");

	f.app.call("drum.resetPad", {{"track", track}, {"pad", 36}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-sound").size() == 10; }));
	CHECK(f.elements(".drum-sound").at(0).at("attributes").at("pitch") != "36");
}

TEST_CASE("with Show Drum Sounds in Use by Instrument the drum editor opens scrolled to the listed notes", "[ui]")
{
	// The first scroll goes to the middle of the rows of the notes the list shows, not to a note of a sound it hides.
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"pitchVisibility", true}, {"visibleSounds", "inUse"}});
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));

	// A drum track whose map plays the sounds 28-127 on the kick's pad: 100 rows, more than the window shows, the
	// first of them at the top before it scrolls. The sounds below have no pad.
	const Json drums = f.app.call("drum.create");
	f.app.call("track.set", {{"track", drums.at("track").at("id")}, {"drumMap", f.map}});
	Json sounds = Json::array();
	for (int pitch = 28; pitch < 128; ++pitch)
		sounds.push_back({{"pitch", pitch}, {"oNote", 36}});
	f.app.call("drumMap.set", {{"map", f.map}, {"sounds", sounds}});
	const auto part =
		f.app.call("midiPart.add", {{"track", drums.at("track").at("id")}, {"position", 0}, {"length", g_bar}})
			.at("part")
			.at("id");
	const Json added = f.app.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_sixteenth}, {"pitch", 127}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_sixteenth}, {"pitch", 0}, {"velocity", 0.5}}}}});
	const std::string listed =
		".key-note[note=\"" + std::to_string(added.at("notes").at(0).at("id").get<uint64_t>()) + "\"]";
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}, {"content", "drum"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() != nullptr; }));
	f.window = f.app.appUi().editorWindowId();
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-sound").size() == 100; }));
	// Without scrollToPitch: the listed note is inside the note display's visible box.
	CHECK(f.app.waitUntil(
		[&]
		{
			const Json bodies = f.elements(".key-editor-body");
			const Json found = f.elements(listed);
			if (bodies.empty() || found.empty())
				return false;
			const Json body = bodies.at(0).at("box");
			const double top = body.at("y").get<double>();
			const double y = found.at(0).at("box").at("y").get<double>();
			return y >= top &&
				y + found.at(0).at("box").at("height").get<double>() <= top + body.at("height").get<double>();
		}));
	CHECK(f.elements(".key-note").size() == 1);
}

TEST_CASE("with drum sound names the key editor's notes line up with their velocity bars and parts", "[ui]")
{
	// p. 1239: the wider keyboard of named keys, and the parts' row and the controller lanes' header as wide.
	Fixture f;
	const Json added = f.app.call("note.add",
		{{"part", f.part}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 36}, {"velocity", 0.5}}}}});
	const std::string id = std::to_string(added.at("notes").at(0).at("id").get<uint64_t>());
	f.app.call("editor.set", {{"editor", "window"}, {"content", "key"}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-editor", "named-keys"); }));
	const auto left = [&](const std::string& selector) { return f.box(selector).at("x").get<double>(); };
	const std::string note = ".key-note[note=\"" + id + "\"]";
	const std::string bar = ".controller-bar[note=\"" + id + "\"]";
	const std::string part = ".editor-part[part=\"" + std::to_string(f.part) + "\"]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(note).empty() && !f.elements(bar).empty(); }));
	CHECK(f.app.waitUntil([&] { return std::abs(left(note) - left(part)) <= 1.0; }));
	CHECK(std::abs(left(bar) - left(note)) <= 1.0);
	CHECK(left(note) > left(".key-editor-keys") + 100.0); // past the named keyboard
}

TEST_CASE("the drum editor's notes line up with their velocity bars and parts", "[ui]")
{
	// The drum sound list, the parts' row and the controller lanes' header are as wide.
	Fixture f;
	const Json added = f.app.call("note.add",
		{{"part", f.part}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 36}, {"velocity", 0.5}}}}});
	const std::string id = std::to_string(added.at("notes").at(0).at("id").get<uint64_t>());
	const std::string note = ".key-note[note=\"" + id + "\"]";
	const std::string bar = ".controller-bar[note=\"" + id + "\"]";
	const std::string part = ".editor-part[part=\"" + std::to_string(f.part) + "\"]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(note).empty() && !f.elements(bar).empty(); }));
	const auto left = [&](const std::string& selector) { return f.box(selector).at("x").get<double>(); };
	const double start = left(".key-editor-grid"); // the note's start, which its diamond is centered on
	CHECK(f.app.waitUntil([&] { return std::abs(left(part) - start) <= 1.0; }));
	CHECK(std::abs(left(bar) - start) <= 1.0);
}

TEST_CASE("with Adapt to Zoom and Insert Length linked the drumstick's notes are as long as the quantize grid's value",
	"[ui]")
{
	// p. 1227: the zoom chooses the grid; Insert Length's link stays the quantize grid's value, as step input's.
	Fixture f;
	f.scroll(36);
	f.app.call("quantize.set", {{"settings", {{"grid", "1/4"}}}});
	f.app.call("editor.set", {{"editor", "window"}, {"lengthQuantize", "link"}});
	// A bar at least 96 dp wide: the zoom's note value is an eighth or finer, not the quantize grid's quarter.
	REQUIRE(f.box(".key-editor-grid").at("width").get<double>() >= 96.0);
	f.click(of("#drum-grid-type"));
	f.click(of("#drum-grid-menu menuitem[grid-type=zoom]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("editor.get", {{"editor", "window"}}).at("gridType") == "zoom"; }));
	f.click(of(".key-tool[key-tool=draw]"));
	f.click(f.at(0.2, 36));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
	CHECK(f.partNotes()[0].at("length") == g_quarter);
}

TEST_CASE("the drum editor has neither the note expression buttons, the overlay nor the expression editor", "[ui]")
{
	// The key editor's Show Note Expression Data and its expression editor (#1512) are not the drum editor's: with
	// both settings on in the view, and Show Note Length drawing the notes as boxes, no note shows its expression.
	Fixture f;
	f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter}, {"pitch", 36}, {"velocity", 0.5},
					{"expressions", {{{"type", "tuning"}, {"position", 0}, {"value", 12.0}}}}}}}});
	f.app.call("editor.set",
		{{"editor", "window"}, {"showNoteLength", true}, {"showExpression", true}, {"expressionDoubleClick", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note").size() == 1; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements(".key-expression-step").empty());
	CHECK(f.elements(".key-input[setting=showExpression]").empty());
	CHECK(f.elements(".key-input[setting=expressionDoubleClick]").empty());
	CHECK(f.elements(".key-expression-editor").empty());
}

TEST_CASE("the drumstick shows its pointer, and a note's ends the resize pointer where a press resizes it", "[ui]")
{
	Fixture f;
	f.app.call("note.add",
		{{"part", f.part}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 36}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 1; }));
	f.scroll(36);
	const auto pointer = [&f](const ui::Target& at)
	{
		f.app.ui().move(f.window, at);
		f.app.shell().step(std::chrono::milliseconds(0));
		return f.app.ui().windows().at("cursor").get<std::string>();
	};
	f.click(of(".key-tool[key-tool=draw]"));
	CHECK(pointer(f.at(8.0, 36)) == "tool-drumstick");
	// Diamonds have no ends; with Show Note Length a note's ends resize (p. 1242), with either tool.
	CHECK(pointer(of(".drum-note")) == "tool-drumstick");
	f.click(of(".key-input[setting=showNoteLength]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").empty() && f.elements(".key-note").size() == 1; }));
	const auto end = [&] { return f.inside(".key-note", f.box(".key-note").at("width").get<double>() - 2.0); };
	CHECK(pointer(end()) == "resize");
	CHECK(pointer(f.inside(".key-note", f.box(".key-note").at("width").get<double>() / 2.0)) == "tool-drumstick");
	f.click(of(".key-tool[key-tool=objectSelection]"));
	CHECK(pointer(f.inside(".key-note", 2.0)) == "resize");
	CHECK(pointer(end()) == "resize");
	CHECK(pointer(f.at(8.0, 36)).empty());
}

TEST_CASE("a right click in the drum editor's note display opens the toolbox, by the setting and modifiers", "[ui]")
{
	Fixture f;
	f.scroll(38);
	const auto toolbox = [&f] { return f.elements("#key-editor-toolbox").at(0).at("visible").get<bool>(); };
	const auto tool = [&f] { return f.app.appUi().editorWindow()->keyEditor()->tool(); };
	const auto rightClick = [&f](const ui::Target& target, const std::vector<std::string>& modifiers)
	{
		f.app.ui().click(f.window, target, ui::MouseButton::Right, 1, modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
	};

	const auto noteMenu = [&f] { return f.elements("#key-note-menu").at(0).at("visible").get<bool>(); };
	// Off, as by default: plain right click opens the note context menu; with a modifier the toolbox opens at the mouse
	// with the drum editor's tools, the draw tool the Drumstick.
	rightClick(f.at(8, 38), {});
	CHECK(!toolbox());
	CHECK(noteMenu());
	f.app.ui().key(f.window, "Escape"); // the open menu covers the point
	f.app.shell().step(std::chrono::milliseconds(0));
	rightClick(f.at(8, 38), {"shift"});
	REQUIRE(toolbox());
	CHECK(!noteMenu());
	CHECK(f.elements("#key-editor-toolbox > menuitem").size() == 8);
	CHECK(f.elements("#key-editor-toolbox > menuitem[key-tool=draw]").at(0).value("text", "") == "Drumstick");
	CHECK(f.elements("#key-editor-toolbox > menuitem[checked]").at(0).at("attributes").at("key-tool") ==
		"objectSelection");
	f.click(of("#key-editor-toolbox > menuitem[key-tool=draw]"));
	CHECK(tool() == ui::KeyTool::Draw);
	CHECK(f.has(".key-tool[key-tool=draw]", "checked"));
	CHECK(!toolbox());

	// On: a right click without a modifier opens the toolbox; with one the note context menu.
	f.app.call("settings.set", {{"key", "ui.toolboxOnRightClick"}, {"value", true}});
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			return f.elements(".key-editor-grid").at(0).at("attributes").value("contextmenu", "") ==
				"key-editor-toolbox";
		}));
	rightClick(f.at(8, 38), {});
	REQUIRE(toolbox());
	CHECK(!noteMenu());
	f.click(of("#key-editor-toolbox > menuitem[key-tool=mute]"));
	CHECK(tool() == ui::KeyTool::Mute);
	CHECK(f.has(".key-tool[key-tool=mute]", "checked"));
	rightClick(f.at(8, 38), {"ctrl"});
	CHECK(!toolbox());
	CHECK(noteMenu());
	f.app.call("settings.set", {{"key", "ui.toolboxOnRightClick"}, {"value", false}});
}

TEST_CASE("Create Drum Map from Instrument in the Map menu makes the drum track's map and uses it", "[ui]")
{
	// p. 1238: only for an instrument that can tell, here the drum machine's pads that play something.
	Fixture f;
	f.click(of("#drum-map"));
	CHECK(
		f.elements("#drum-map-menu menuitem[drum-map-action=instrument]").at(0).at("attributes").contains("disabled"));
	f.click(of("#drum-map"));

	const Json drums = f.app.call("drum.create", {{"name", "Kit Box"}});
	const auto drumTrack = drums.at("track").at("id").get<uint64_t>();
	const auto part =
		f.app.call("midiPart.add", {{"track", drumTrack}, {"position", 0}, {"length", g_bar}}).at("part").at("id");
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-map").at(0).value("text", "") == "No Drum Map"; }));
	f.click(of("#drum-map"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return !f.elements("#drum-map-menu menuitem[drum-map-action=instrument]")
						.at(0)
						.at("attributes")
						.contains("disabled");
		}));
	f.click(of("#drum-map-menu menuitem[drum-map-action=instrument]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#drum-map").at(0).value("text", "") == "Kit Box"; }));
	const Json maps = f.app.call("project.get").at("drumMaps");
	REQUIRE(maps.size() == 3);
	const Json& created = maps.at(2);
	CHECK(created.at("name") == "Kit Box");
	CHECK(created.at("order").at(0) == 36); // the pads' sounds at the top
	// The list shows the pads' names, the pitches without a pad as Sound N.
	REQUIRE(f.app.waitUntil([&]
		{ return f.elements(sound(36) + " .drum-sound-name").at(0).at("attributes").at("value") == "Bass Drum 1"; }));
	CHECK(f.elements(sound(37) + " .drum-sound-name").at(0).at("attributes").at("value") == "Sound 38");
}

TEST_CASE("a drag on a drum sound's pitch moves the sound in the list's order, with all sounds shown", "[ui]")
{
	Fixture f;
	const auto order = [&] { return f.drumMap().at("order").get<std::vector<int>>(); };
	const auto expected = [](std::vector<int> moved)
	{
		std::vector<int> all = std::move(moved);
		for (int pitch = static_cast<int>(all.size()); pitch < 128; ++pitch)
			all.push_back(pitch);
		return all;
	};
	REQUIRE(order() == expected({}));

	// A click that stays only auditions the sound.
	f.click(of(sound(3) + " .drum-sound-pitch"));
	CHECK(order() == expected({}));

	// Sound 3 dropped on the row of sound 1: the sounds in between move down by one, and the list follows.
	f.app.ui().drag(f.window, of(sound(3) + " .drum-sound-pitch"), of(sound(1) + " .drum-sound-pitch"));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return order() == expected({0, 3, 1, 2}); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-sound").at(1).at("attributes").at("pitch") == "3"; }));
	CHECK(f.elements(".drum-sound.drop-target").empty());

	// And back down, below sound 4.
	f.app.ui().drag(f.window, of(sound(3) + " .drum-sound-pitch"), of(sound(4) + " .drum-sound-pitch"));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return order() == expected({0, 1, 2, 4, 3}); }));

	// Undo takes the move back as one step.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return order() == expected({0, 3, 1, 2}); }));

	// With Pitch Visibility on, the list isn't edited by hand (p. 1234).
	f.click(of(".key-input[setting=pitchVisibility]"));
	f.app.ui().drag(f.window, of(sound(2) + " .drum-sound-pitch"), of(sound(0) + " .drum-sound-pitch"));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(order() == expected({0, 3, 1, 2}));
}

TEST_CASE("a drag of a drum sound dropped above the list takes the first visible row, not one scrolled out", "[ui]")
{
	Fixture f;
	f.scroll(60);
	const Json body = f.box(".key-editor-body");
	// The first row the list's body shows, at least partly.
	int first = -1;
	const Json rows = f.elements(".drum-sound");
	for (size_t row = 0; row < rows.size() && first < 0; ++row)
	{
		const Json& box = rows[row].at("box");
		if (box.at("y").get<double>() + box.at("height").get<double>() > body.at("y").get<double>())
			first = static_cast<int>(row);
	}
	REQUIRE(first > 0); // the list is scrolled: rows lie above the body
	std::vector<int> expected(128);
	std::iota(expected.begin(), expected.end(), 0);
	expected.erase(expected.begin() + 60);
	expected.insert(expected.begin() + first, 60);

	// Sound 60, over the editor window's toolbar above the list, where only the clamped row can be the target.
	const ui::Point from = f.at(0, 60).point.value_or(ui::Point{});
	f.app.ui().press(f.window, of(sound(60) + " .drum-sound-pitch"), ui::MouseButton::Left);
	f.app.ui().move(f.window, {"", 0, ui::Point{from.x, static_cast<int>(body.at("y").get<double>()) - 8}});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-sound.drop-target").size() == 1; }));
	CHECK(f.elements(".drum-sound.drop-target").at(0).at("attributes").at("pitch") == std::to_string(first));
	f.app.ui().release(
		f.window, {"", 0, ui::Point{from.x, static_cast<int>(body.at("y").get<double>()) - 8}}, ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.drumMap().at("order").get<std::vector<int>>() == expected; }));
}

TEST_CASE("a drag of a drum sound released outside the editor leaves no drop row", "[ui]")
{
	Fixture f;
	f.scroll(36);
	f.app.ui().press(f.window, of(sound(36) + " .drum-sound-pitch"), ui::MouseButton::Left);
	f.app.ui().move(f.window, of(sound(35) + " .drum-sound-pitch"));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, of(sound(34) + " .drum-sound-pitch"));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(".drum-sound.drop-target").empty(); }));
	// Released over the editor window's toolbar, outside the key editor: the drag ends there.
	f.app.ui().release(f.window, of("#editor-keep-contents"), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-sound.drop-target").empty(); }));
	// Back over the list with no button held, the mouse lights no row.
	f.app.ui().move(f.window, of(sound(38) + " .drum-sound-pitch"));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements(".drum-sound.drop-target").empty());
}

TEST_CASE("the drum editor's note context menu edits its clicked notes without changing the selection", "[ui]")
{
	Fixture f;
	f.scroll(36);
	f.app.call("note.add",
		{{"part", f.part},
			{"notes", {{{"position", g_quarter}, {"length", g_sixteenth}, {"pitch", 36}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".drum-note").size() == 1; }));
	const ui::Target hit = of(".drum-note");
	const auto selection = [&] { return f.app.call("editor.get", {{"editor", "window"}}).at("selection"); };
	const auto rightClick = [&](const ui::Target& target)
	{
		f.app.ui().click(f.window, target, ui::MouseButton::Right, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto visible = [&](const std::string& which)
	{
		const Json found = f.elements(which);
		return !found.empty() && found.at(0).at("visible").get<bool>();
	};
	const auto disabled = [&](const std::string& which)
	{
		const Json found = f.elements("#key-note-menu " + which);
		return found.empty() || found.at(0).at("attributes").contains("disabled");
	};
	const auto stepName = [&]
	{
		const Json history = f.app.call("history.get");
		return history.at("steps").at(history.at("steps").size() - 1).at("action").get<std::string>();
	};

	f.click(hit);
	REQUIRE(f.app.waitUntil([&] { return selection().size() == 1; }));
	rightClick(hit);
	REQUIRE(visible("#key-note-menu"));
	CHECK(f.elements("#key-note-menu menuitem[note-action=editExpression]").empty());
	CHECK(!disabled("menuitem[note-action=mute]"));
	CHECK(disabled("menuitem[note-action=unmute]"));
	f.click(of("#key-note-menu menuitem[note-action=mute]"));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().at(0).value("mute", false); }));
	CHECK(selection().size() == 1);
	CHECK(stepName() == "Change notes");
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return !f.partNotes().at(0).value("mute", false); }));

	// Transpose the selected note up by a semitone.
	rightClick(hit);
	REQUIRE(visible("#key-note-menu"));
	f.app.ui().move(f.window, of("#key-note-transpose-submenu"));
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::string transposeUp = "#key-note-menu menuitem[note-action=transpose][semitones=\"1\"]";
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements(transposeUp);
			return !found.empty() && found.at(0).at("visible").get<bool>();
		}));
	f.click(of(transposeUp));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().at(0).at("pitch") == 37; }));
	CHECK(selection().size() == 1);
	CHECK(stepName() == "Change notes");
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().at(0).at("pitch") == 36; }));

	// With nothing selected, Delete removes the clicked note and leaves the selection empty.
	f.app.call("editor.set", {{"editor", "window"}, {"selection", Json::array()}});
	REQUIRE(f.app.waitUntil([&] { return selection().empty(); }));
	rightClick(hit);
	REQUIRE(visible("#key-note-menu"));
	f.click(of("#key-note-menu menuitem[note-action=delete]"));
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().empty(); }));
	CHECK(selection().empty());
	CHECK(stepName() == "Remove notes");
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.partNotes().size() == 1; }));
}

TEST_CASE("the drum editor's toolbar, info line, sounds and menus have no untranslated text in pseudo mode", "[ui]")
{
	Fixture f("midi", true);
	const auto reveal = [](Json& node, auto&& self) -> void
	{
		if (!node.is_object())
			return;
		if (node.contains("visible"))
			node["visible"] = true;
		const Json classes = node.value("classes", Json::array());
		if (std::find(classes.begin(), classes.end(), "menu-keys") != classes.end())
			node["attributes"]["data-i18n-user"] = "";
		if (const auto children = node.find("children"); children != node.end())
			for (Json& child : *children)
				self(child, self);
	};
	const auto audit = [&](const std::string& selector)
	{
		const Json found = f.app.ui().dom(f.window, selector, 16).at("elements");
		REQUIRE(found.size() == 1);
		Json shown = found.at(0);
		reveal(shown, reveal);
		INFO(selector << ": " << shown.dump());
		CHECK(test::translatedTree(shown));
	};
	audit(".key-editor-toolbar");
	audit(".key-editor-info");
	audit(".key-editor-ruler");
	audit(".drum-editor .drum-sound[pitch=\"36\"]");
	// The fields' value displays are user data; their tooltips are translated.
	const Json fields = f.elements(".drum-editor .drum-sound[pitch=\"36\"] .drum-sound-field");
	CHECK(fields.size() == 5);
	for (const Json& field : fields)
		CHECK(test::translated(field.at("attributes").value("title", std::string())));
	for (const char* menu : {"#key-length-menu", "#key-line-menu", "#key-editor-toolbox", "#drum-map-menu",
			 "#drum-pitch-menu", "#drum-grid-menu", "#drum-names-menu", "#key-event-colors-menu", "#key-toolbar-setup",
			 "#key-info-setup", "#key-select-menu", "#key-solo-menu", "#key-note-menu", "#key-auto-scroll-menu",
			 "#key-ruler-format-menu", "#key-articulations-menu"})
	{
		INFO(menu);
		audit(menu);
	}
}
