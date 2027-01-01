// SPDX-License-Identifier: GPL-3.0-or-later
// The sample editor's Hitpoints section in the app (#143, docs/features/hitpoints.md), driven with ui::Automation as
// MCP's UI tools drive it: Edit Hitpoints with the hitpoints in the display, the filters, editing them with the mouse,
// Remove All and the Create section. tests/hitpoints_tests.cpp checks the engine's side.
#include "testutils/heldjob.h"
#include "ui/enginebinding.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Input.h>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_second = 48000;
	constexpr std::array<int64_t, 4> g_bursts = {6000, 18000, 30000, 42000};

	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	// An audio track with an event at one second playing a second of four decaying tone bursts, open in the sample
	// editor.
	struct Fixture
	{
		Fixture() : display(app.appUi().showProject())
		{
			test::Audio bursts;
			bursts.samples.assign(g_second, 0.0F);
			for (const int64_t burst : g_bursts)
				for (int64_t i = 0; i < 6000; ++i)
					bursts.samples[static_cast<size_t>(burst + i)] = static_cast<float>(0.5 *
						std::sin(static_cast<double>(i) * 2.0 * 3.14159265358979323846 / 48.0) *
						std::exp(-static_cast<double>(i) / 960.0));
			test::writeWav(file, bursts);
			track =
				app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
			const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media");
			clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<uint64_t>();
			event =
				app.call("audioEvent.add",
					   {{"track", track}, {"clip", clip}, {"position", g_second}, {"offset", 0}, {"length", g_second}})
					.at("event")
					.at("id")
					.get<uint64_t>();
			REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 1; }));
			display.select({event});
			app.keys().run("editor.openClose", Json::object(), app.main(), nullptr);
			REQUIRE(app.waitUntil([&] { return app.appUi().sampleEditorWindow() != nullptr; }));
			window = app.appUi().sampleEditorWindowId();
			REQUIRE(app.waitUntil([&] { return !has(".sample-editor", "empty") && editor().scale() > 0.0; }));
		}

		ui::SampleEditor& editor() { return *app.appUi().sampleEditorWindow(); }

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		Json box(const std::string& selector) { return elements(selector).at(0).at("box"); }

		std::string text(const std::string& selector) { return elements(selector).at(0).value("text", ""); }

		bool has(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.empty())
				return false;
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		Json hitpoints()
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("clips"))
				if (each.at("id") == clip)
					return each.at("hitpoints");
			return Json::array();
		}

		// The hitpoints shown, once the editor shows count of them.
		Json shown(size_t count)
		{
			REQUIRE(app.waitUntil([&] { return elements(".se-hitpoint").size() == count; }));
			return elements(".se-hitpoint");
		}

		float dpRatio() { return app.shell().find(window)->context().GetDensityIndependentPixelRatio(); }

		double x(double frame)
		{
			return box(".se-display").at("x").get<double>() +
				((frame - editor().start()) / editor().scale() * dpRatio());
		}

		// A point in the waveform display at a clip frame, height from the top in the display's pixels (a hitpoint's
		// handle is at the top).
		ui::Target at(double frame, double height = -1.0)
		{
			const Json display = box(".se-display");
			const double y =
				display.at("y").get<double>() + (height < 0.0 ? display.at("height").get<double>() / 2.0 : height);
			return {"", 0, ui::Point{static_cast<int>(std::lround(x(frame))), static_cast<int>(std::lround(y))}};
		}

		void click(const ui::Target& target, const std::vector<std::string>& modifiers = {})
		{
			app.ui().click(window, target, ui::MouseButton::Left, 1, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void drag(const ui::Target& from, const ui::Target& to)
		{
			app.ui().drag(window, from, to);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Edit Hitpoints, on.
		void edit()
		{
			click(of("#se-edit-hitpoints"));
			REQUIRE(has("#se-edit-hitpoints", "checked"));
			REQUIRE(app.waitUntil([&] { return hitpoints().size() == g_bursts.size(); }));
		}

		test::UiApp app{{1200, 800}};
		ui::EventDisplay& display;
		test::TempDir dir;
		std::filesystem::path file = dir.path() / "bursts.wav";
		ui::WindowId window = 0;
		uint64_t track = 0;
		uint64_t clip = 0;
		uint64_t event = 0;
	};
}

TEST_CASE("Edit Hitpoints detects a clip's hitpoints, shows them and filters them", "[ui]")
{
	Fixture f;
	CHECK(f.elements(".se-hitpoint").empty());
	f.edit();
	CHECK(f.has(".sample-editor", "edit-hitpoints"));
	const Json shown = f.shown(g_bursts.size());
	for (size_t i = 0; i < g_bursts.size(); ++i)
	{
		CHECK(std::abs(f.hitpoints().at(i).at("position").get<int64_t>() - g_bursts[i]) < 48);
		// The line is in the middle of its element.
		const Json box = shown.at(i).at("box");
		const double middle = box.at("x").get<double>() + (box.at("width").get<double>() / 2.0);
		CHECK(std::abs(middle - f.x(static_cast<double>(g_bursts[i]))) < 6.0);
	}

	// The threshold slider at 0 dBFS leaves out every burst, which peak at -6 dBFS: one undo step for the drag. The
	// inspector scrolls the slider into view.
	f.app.ui().move(f.window, of("#se-threshold"));
	f.app.shell().step(std::chrono::milliseconds(0));
	const size_t steps = f.app.call("history.get").at("steps").size();
	const Json slider = f.box("#se-threshold");
	const auto y = static_cast<int>(slider.at("y").get<double>() + (slider.at("height").get<double>() / 2.0));
	f.drag({"", 0, ui::Point{static_cast<int>(slider.at("x").get<double>()) + 1, y}},
		{"", 0, ui::Point{static_cast<int>(slider.at("x").get<double>() + slider.at("width").get<double>()) + 20, y}});
	f.shown(0);
	REQUIRE(f.app.waitUntil([&] { return f.app.call("history.get").at("steps").size() == steps + 1; }));
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Filter hitpoints");
	f.app.call("history.undo");
	f.shown(g_bursts.size());

	// Remove All, and Edit Hitpoints again finds them again.
	f.click(of("#se-remove-hitpoints"));
	f.shown(0);
	f.click(of("#se-edit-hitpoints"));
	CHECK(!f.has(".sample-editor", "edit-hitpoints"));
	f.edit();
	f.shown(g_bursts.size());
}

TEST_CASE("the Beats filter's pop-up and tolerance slider filter the shown hitpoints", "[ui]")
{
	Fixture f;
	const auto filter = [&f]
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("clips"))
			if (each.at("id") == f.clip)
				return each.at("hitpointFilter");
		return Json::object();
	};
	// Off by default, shown on the pop-up, with the tolerance row hidden.
	CHECK(f.text("#se-beats") == "Off");
	CHECK(f.has("#se-beats-tolerance-row", "off"));
	CHECK(f.has("#se-beats-menu menuitem[beats=off]", "checked"));
	CHECK(filter().at("beats") == "off");
	CHECK(filter().at("beatsTolerance") == 25.0);
	// The pop-up offers Off, the straight note values from 1/1 to 1/32 and the quarter to sixteenth triplets.
	const Json items = f.elements("#se-beats-menu menuitem");
	REQUIRE(items.size() == 10);
	std::vector<std::string> values;
	std::vector<std::string> labels;
	for (const Json& item : items)
	{
		values.push_back(item.at("attributes").at("beats").get<std::string>());
		labels.push_back(item.value("text", ""));
	}
	CHECK(
		values == std::vector<std::string>{"off", "1/1", "1/2", "1/4", "1/8", "1/16", "1/32", "1/4T", "1/8T", "1/16T"});
	CHECK(labels.front() == "Off");
	CHECK(labels.back() == "1/16 Triplet");
	f.edit();
	f.shown(g_bursts.size());

	// A triplet is named as such on the pop-up. The bursts play at project frames 54000, 66000, 78000 and 90000; a
	// quarter triplet is 16000 frames, so the middle two are 2000 frames (12.5 %) off its lines at 64000 and 80000 and
	// the others 6000 (37.5 %).
	f.click(of("#se-beats"));
	f.click(of("#se-beats-menu menuitem[beats=\"1/4T\"]"));
	REQUIRE(f.app.waitUntil([&] { return filter().at("beats") == "1/4T"; }));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-beats") == "1/4 Triplet"; }));
	CHECK(!f.has("#se-beats-tolerance-row", "off"));
	const Json triplets = f.shown(2);
	for (size_t i = 0; i < 2; ++i)
	{
		const int64_t position = std::stoll(triplets.at(i).at("attributes").at("hitpoint").get<std::string>());
		CHECK(std::abs(position - g_bursts.at(i + 1)) < 48);
	}

	// The bursts are every eighth note; half notes keep the first and the last of them at 25 %.
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.click(of("#se-beats"));
	f.click(of("#se-beats-menu menuitem[beats=\"1/2\"]"));
	REQUIRE(f.app.waitUntil([&] { return filter().at("beats") == "1/2"; }));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-beats") == "1/2"; }));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Filter hitpoints");
	CHECK(!f.has("#se-beats-tolerance-row", "off"));
	REQUIRE(f.app.waitUntil([&] { return f.has("#se-beats-menu menuitem[beats=\"1/2\"]", "checked"); }));
	CHECK(!f.has("#se-beats-menu menuitem[beats=off]", "checked"));
	f.shown(2);

	// Dragging the tolerance to 50 % keeps all of them, as one undo step. The inspector scrolls the slider into view.
	f.app.ui().move(f.window, of("#se-beats-tolerance"));
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json slider = f.box("#se-beats-tolerance");
	const auto y = static_cast<int>(slider.at("y").get<double>() + (slider.at("height").get<double>() / 2.0));
	f.drag({"", 0, ui::Point{static_cast<int>(slider.at("x").get<double>()) + 1, y}},
		{"", 0, ui::Point{static_cast<int>(slider.at("x").get<double>() + slider.at("width").get<double>()) + 20, y}});
	REQUIRE(f.app.waitUntil([&] { return filter().at("beatsTolerance") == 50.0; }));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 2);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Filter hitpoints");
	f.shown(g_bursts.size());
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return filter().at("beatsTolerance") == 25.0; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.shown(2);

	// Off again shows every hitpoint, the pop-up says Off and the tolerance row hides.
	f.click(of("#se-beats"));
	f.click(of("#se-beats-menu menuitem[beats=\"off\"]"));
	REQUIRE(f.app.waitUntil([&] { return filter().at("beats") == "off"; }));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-beats") == "Off"; }));
	CHECK(f.has("#se-beats-tolerance-row", "off"));
	REQUIRE(f.app.waitUntil([&] { return f.has("#se-beats-menu menuitem[beats=off]", "checked"); }));
	f.shown(g_bursts.size());
}

TEST_CASE("Edit Hitpoints off and on while it detects starts one job, and a hitpoint inserted meanwhile stays", "[ui]")
{
	Fixture f;
	test::HeldJob held(f.app.engine(), "clip.detectHitpoints");
	f.click(of("#se-edit-hitpoints"));
	REQUIRE(f.app.waitUntil([&] { return held.held(); }));
	f.click(of("#se-edit-hitpoints"));
	REQUIRE(!f.has("#se-edit-hitpoints", "checked"));
	f.click(of("#se-edit-hitpoints"));
	REQUIRE(f.has("#se-edit-hitpoints", "checked"));
	f.click(f.at(24000), {"alt"});
	REQUIRE(f.app.waitUntil([&] { return f.hitpoints().size() == 1; }));
	Json detections = Json::array();
	const Json list = f.app.call("job.list");
	for (const Json& job : list.at("jobs"))
		if (job.at("kind") == "clip.detectHitpoints")
			detections.push_back(job);
	REQUIRE(detections.size() == 1);
	CHECK(detections.at(0).at("id") == held.job());
	const Json inserted = f.hitpoints();
	CHECK(held.release());
	Json ended;
	REQUIRE(f.app.waitUntil(
		[&]
		{
			ended = f.app.call("job.get", {{"job", held.job()}}).at("job");
			return ended.at("state") != "running";
		}));
	CHECK(ended.at("state") == "failed");
	CHECK(f.hitpoints() == inserted);
	// The sample editor says why, and how to detect them again (#2313).
	REQUIRE(f.app.waitUntil([&] { return !f.text("#se-process-message").empty(); }));
	const std::string message = f.text("#se-process-message");
	CHECK(message.find("Hitpoint detection failed") != std::string::npos);
	CHECK(message.find("edited meanwhile") != std::string::npos);
	CHECK(message.find("Remove All") != std::string::npos);

	// Doing so, the message goes once that detection succeeds. Edit Hitpoints detects for a clip the editor shows no
	// hitpoints of, so the clicks wait until it shows none: the engine has them removed before the editor's project
	// does. It shows the inserted one first, or showing none could still be its copy from before the insertion.
	f.shown(1);
	f.click(of("#se-remove-hitpoints"));
	f.shown(0);
	f.click(of("#se-edit-hitpoints"));
	f.edit();
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-process-message").empty(); }));
}

TEST_CASE("Edit Hitpoints' gestures lock, disable, reset, insert and move hitpoints and play slices", "[ui]")
{
	Fixture f;
	f.edit();
	f.shown(g_bursts.size());
	const auto position = [&f](size_t index) { return f.hitpoints().at(index).at("position").get<double>(); };
	const double second = position(1);

	// A click on the handle locks it, Shift and a click on the line disables it, Ctrl, Alt and a click resets it.
	f.click(f.at(second, 3.0));
	REQUIRE(f.app.waitUntil([&] { return f.hitpoints().at(1).at("locked") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-hitpoint:nth-child(2)", "locked"); }));
	f.click(f.at(second), {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.hitpoints().at(1).at("disabled") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-hitpoint:nth-child(2)", "disabled"); }));
	f.click(f.at(second), {"ctrl", "alt"});
	REQUIRE(f.app.waitUntil(
		[&] { return f.hitpoints().at(1).at("disabled") == false && f.hitpoints().at(1).at("locked") == false; }));

	// Alt and a click inserts one, locked; a drag moves one, which locks it.
	f.click(f.at(24000), {"alt"});
	REQUIRE(f.app.waitUntil([&] { return f.hitpoints().size() == g_bursts.size() + 1; }));
	CHECK(std::abs(position(2) - 24000) < f.editor().scale() * 2);
	CHECK(f.hitpoints().at(2).at("locked") == true);
	f.shown(g_bursts.size() + 1);
	const double third = position(3);
	f.drag(f.at(third), f.at(third + 3000));
	REQUIRE(f.app.waitUntil([&] { return std::abs(position(3) - (third + 3000)) < f.editor().scale() * 2; }));
	CHECK(f.hitpoints().at(3).at("locked") == true);

	// A click between two hitpoints plays that slice of the clip, as the play tool plays it, from its start to its
	// end (p. 639), also where the event is muted or another one plays in front of it: the engine's audition stops
	// at the end (tests/playback_tests.cpp), so releasing the mouse doesn't stop it. A disabled hitpoint doesn't end
	// it.
	f.click(f.at(second), {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-hitpoint:nth-child(2)", "disabled"); }));
	ui::EngineBinding binding(f.app.engine());
	std::vector<std::string> modes;
	const ui::Subscription subscription = binding.on("audition.changed",
		[&modes](const engine::Event& event) { modes.push_back(event.data.at("mode").get<std::string>()); });
	f.click(f.at(10000));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return !modes.empty();
		}));
	f.app.call("project.get"); // after whatever the click and the release sent
	binding.update();
	CHECK(modes == std::vector<std::string>{"play"});
	Json started;
	const Json log = f.app.call("engine.commandLog");
	for (const Json& command : log.at("commands"))
		if (command.at("command") == "audition.start")
			started = command.at("parameters");
	const Json hitpoints = f.hitpoints();
	CHECK(started ==
		Json{{"clip", f.clip}, {"position", hitpoints.at(0).at("position")}, {"end", hitpoints.at(2).at("position")}});
}

TEST_CASE("the Hitpoints section's Create section makes MIDI notes, warp markers and slices", "[ui]")
{
	Fixture f;
	f.edit();

	// MIDI Notes asks for its options, OK makes a MIDI track with a note at each hitpoint.
	CHECK(f.has(".se-midi-options", "off"));
	f.click(of(".se-create[create=midiNotes]"));
	CHECK(!f.has(".se-midi-options", "off"));
	f.click(of(".se-velocity-mode[velocity-mode=fixed]"));
	CHECK(f.has(".se-velocity-mode[velocity-mode=fixed]", "checked"));
	f.click(of("#se-midi-ok"));
	CHECK(f.has(".se-midi-options", "off"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("midiParts").size() == 1; }));
	const Json notes = f.app.call("project.get").at("midiParts").at(0).at("notes");
	REQUIRE(notes.size() == g_bursts.size());
	for (const Json& note : notes)
	{
		CHECK(note.at("pitch") == 36);
		CHECK(std::abs(note.at("velocity").get<double>() - (100.0 / 127.0)) < 1e-4); // as stored
	}

	// First Selected Track: the notes go to the selected MIDI track, in place of the part an earlier conversion made
	// there (p. 647, #753).
	// Without a MIDI or instrument track selected, it says so and makes nothing.
	const Json converted = f.app.call("project.get").at("midiParts").at(0);
	f.app.appUi().trackList()->select({f.track});
	f.click(of(".se-create[create=midiNotes]"));
	f.click(of(".se-destination[destination=track]"));
	CHECK(f.has(".se-destination[destination=track]", "checked"));
	f.click(of("#se-midi-ok"));
	CHECK(f.text("#se-process-message").find("Select a MIDI or instrument track") != std::string::npos);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.call("project.get").at("midiParts") == Json::array({converted}));
	f.app.appUi().trackList()->select({f.track, converted.at("track").get<uint64_t>()}); // the first MIDI one
	f.click(of(".se-create[create=midiNotes]"));
	CHECK(f.has(".se-destination[destination=track]", "checked"));
	f.click(of("#se-midi-ok"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json parts = f.app.call("project.get").at("midiParts");
			return parts.size() == 1 && parts.at(0).at("id") != converted.at("id");
		}));
	CHECK(f.app.call("project.get").at("midiParts").at(0).at("track") == converted.at("track"));
	CHECK(f.app.call("project.get").at("tracks").size() == 2); // no other MIDI track
	CHECK(f.text("#se-process-message").empty());              // the hint went

	// Project Clipboard: the part goes to the range clipboard and pastes onto the MIDI track (p. 647, #753).
	const Json parts = f.app.call("project.get").at("midiParts");
	f.click(of(".se-create[create=midiNotes]"));
	f.click(of(".se-destination[destination=clipboard]"));
	CHECK(f.has(".se-destination[destination=clipboard]", "checked"));
	CHECK(!f.has(".se-destination[destination=track]", "checked"));
	f.click(of("#se-midi-ok"));
	// The engine runs the commands in the order they come, so the paste finds the part on the clipboard.
	f.app.call("range.paste", {{"track", converted.at("track")}, {"origin", true}});
	const Json pasted = f.app.call("project.get").at("midiParts");
	REQUIRE(pasted.size() == 2);
	CHECK(pasted.at(0) == parts.at(0));
	CHECK(pasted.at(1).at("track") == converted.at("track"));
	CHECK(pasted.at(1).at("position") == parts.at(0).at("position"));
	CHECK(pasted.at(1).at("notes").size() == g_bursts.size());
	CHECK(f.text("#se-process-message").empty());

	// Warp Markers: one in the clip at each hitpoint (#753).
	f.click(of(".se-create[create=warpMarkers]"));
	const auto markers = [&f]
	{
		const Json project = f.app.call("project.get");
		for (const Json& clip : project.at("clips"))
			if (clip.at("id") == f.clip)
				return clip.at("warp").at("markers").size();
		return size_t{0};
	};
	REQUIRE(f.app.waitUntil([&] { return markers() == g_bursts.size(); }));
	// Again, it says that there is nothing to add.
	f.click(of(".se-create[create=warpMarkers]"));
	REQUIRE(f.app.waitUntil([&] { return !f.text("#se-process-message").empty(); }));
	CHECK(f.text("#se-process-message").find("has a warp marker at each hitpoint already") != std::string::npos);

	// Slices: the event in a part of its slices, from its start to the first hitpoint and on.
	f.click(of(".se-create[create=slices]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("audioParts").size() == 1; }));
	CHECK(f.app.call("project.get").at("audioEvents").size() == g_bursts.size() + 1);
}

TEST_CASE("Edit Hitpoints shows the pencil where Alt inserts a hitpoint and a cross where Shift disables one", "[ui]")
{
	Fixture f;
	f.edit();
	f.shown(g_bursts.size());
	const double second = f.hitpoints().at(1).at("position").get<double>();
	const auto pointer = [&f](const ui::Target& at, const std::vector<std::string>& modifiers = {})
	{
		f.app.ui().move(f.window, at, modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
		return f.app.ui().windows().at("cursor").get<std::string>();
	};
	// Elsewhere a click plays a slice, on a hitpoint's line a drag moves it (p. 640).
	CHECK(pointer(f.at(24000)) == "tool-play");
	CHECK(pointer(f.at(26000), {"alt"}) == "tool-draw");
	CHECK(pointer(f.at(24000)) == "tool-play");
	CHECK(pointer(f.at(second)) == "resize");
	CHECK(pointer(f.at(second, 20.0), {"shift"}) == "crosshair");
	CHECK(pointer(f.at(second, 30.0), {"alt"}) == "resize");
	// The handle locks it with or without Shift.
	CHECK(pointer(f.at(second, 3.0), {"shift"}) == "resize");

	// The keys going down and up while the mouse rests change it at once (#1857), also before the key event's
	// modifiers say so.
	CHECK(pointer(f.at(second, 20.0)) == "resize");
	Rml::Context& context = f.app.shell().find(f.window)->context();
	const auto shown = [&f]
	{
		f.app.shell().step(std::chrono::milliseconds(0));
		return f.app.ui().windows().at("cursor").get<std::string>();
	};
	context.ProcessKeyDown(Rml::Input::KI_LSHIFT, 0);
	CHECK(shown() == "crosshair");
	context.ProcessKeyUp(Rml::Input::KI_LSHIFT, Rml::Input::KM_SHIFT);
	CHECK(shown() == "resize");
	CHECK(pointer(f.at(26000)) == "tool-play");
	context.ProcessKeyDown(Rml::Input::KI_LMENU, Rml::Input::KM_ALT);
	CHECK(shown() == "tool-draw");
	context.ProcessKeyUp(Rml::Input::KI_LMENU, 0);
	CHECK(shown() == "tool-play");
}

TEST_CASE("Tab plays the next slice while Edit Hitpoints is on", "[ui]")
{
	Fixture f;
	f.edit();
	f.shown(g_bursts.size());
	// What each audition.start played, from the engine's command log.
	const auto played = [&f]
	{
		std::vector<Json> slices;
		const Json log = f.app.call("engine.commandLog");
		for (const Json& command : log.at("commands"))
			if (command.at("command") == "audition.start")
				slices.push_back(command.at("parameters"));
		return slices;
	};
	const auto slice = [&f](const Json& from, const Json& to)
	{ return Json{{"clip", f.clip}, {"position", from}, {"end", to}}; };
	const Json hitpoints = f.hitpoints();

	// Before any slice played, Tab plays the first one, from the event's start to the first hitpoint.
	const Json first = slice(0, hitpoints.at(0).at("position"));
	f.app.ui().key(f.window, "Tab");
	REQUIRE(f.app.waitUntil([&] { return played().size() == 1; }));
	CHECK(played().back() == first);

	// A click plays the slice between the first two hitpoints (p. 639); Tab then plays each next one (p. 640), the
	// last one to the event's end, and nothing after it.
	f.click(f.at(10000));
	REQUIRE(f.app.waitUntil([&] { return played().size() == 2; }));
	CHECK(played().back() == slice(hitpoints.at(0).at("position"), hitpoints.at(1).at("position")));
	for (size_t next = 1; next < g_bursts.size(); ++next)
	{
		f.app.ui().key(f.window, "Tab");
		REQUIRE(f.app.waitUntil([&] { return played().size() == next + 2; }));
		CHECK(played().back() ==
			slice(hitpoints.at(next).at("position"),
				next + 1 < g_bursts.size() ? hitpoints.at(next + 1).at("position") : Json(g_second)));
	}
	const size_t all = g_bursts.size() + 1;
	f.app.ui().key(f.window, "Tab");
	f.app.call("project.get"); // after whatever the key sent
	CHECK(played().size() == all);

	// With Edit Hitpoints off, Tab moves the focus as everywhere and plays nothing.
	f.click(of("#se-edit-hitpoints"));
	REQUIRE(!f.has("#se-edit-hitpoints", "checked"));
	f.app.ui().key(f.window, "Tab");
	f.app.call("project.get");
	CHECK(played().size() == all);

	// Turned on again, Tab starts at the first slice.
	f.click(of("#se-edit-hitpoints"));
	REQUIRE(f.has("#se-edit-hitpoints", "checked"));
	f.app.ui().key(f.window, "Tab");
	REQUIRE(f.app.waitUntil([&] { return played().size() == all + 1; }));
	CHECK(played().back() == first);
}

TEST_CASE("Alt+N and Alt+B locate to the hitpoints of the selected track's audio events", "[ui]")
{
	test::UiApp app{{1200, 800}};
	ui::EventDisplay& display = app.appUi().showProject();
	const auto track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto media =
		app.call("media.add", {{"path", "missing-loop.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media")
			.at("id");
	const auto clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	app.call("clip.setHitpoints",
		{{"clip", clip},
			{"hitpoints",
				Json::array({{{"position", 12000}, {"peak", -3}, {"intensity", 1}},
					{{"position", 30000}, {"peak", -3}, {"intensity", 1}}})}});
	app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", g_second}});
	REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 1; }));
	const auto cursor = [&app] { return app.call("transport.get").at("position").get<int64_t>(); };

	// Without a selected track they do nothing.
	app.appUi().trackList()->select({});
	app.ui().key(std::nullopt, "Alt+N");
	CHECK(cursor() == 0);
	app.appUi().trackList()->select({track.get<uint64_t>()});
	for (const int64_t position : {g_second + 12000, g_second + 30000})
	{
		app.ui().key(std::nullopt, "Alt+N");
		REQUIRE(app.waitUntil([&] { return cursor() == position; }));
	}
	app.ui().key(std::nullopt, "Alt+B");
	REQUIRE(app.waitUntil([&] { return cursor() == g_second + 12000; }));
}

TEST_CASE("the project window shows the selected audio event's hitpoints while the zoom is high enough", "[ui]")
{
	test::UiApp app{{1200, 800}};
	app.setDpRatio(0.5F); // window pixels per dp, as the arranger tests set
	ui::EventDisplay& display = app.appUi().showProject();
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "bursts.wav";
	test::Audio bursts;
	bursts.samples.assign(g_second, 0.0F);
	for (const int64_t burst : g_bursts)
		for (int64_t i = 0; i < 6000; ++i)
			bursts.samples[static_cast<size_t>(burst + i)] =
				static_cast<float>(0.5 * std::sin(static_cast<double>(i) * 2.0 * 3.14159265358979323846 / 48.0) *
					std::exp(-static_cast<double>(i) / 960.0));
	test::writeWav(file, bursts);
	const auto track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media");
	const auto clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<uint64_t>();
	const auto event =
		app.call("audioEvent.add",
			   {{"track", track}, {"clip", clip}, {"position", g_second}, {"offset", 0}, {"length", g_second}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 1; }));
	app.call("clip.detectHitpoints", {{"clip", clip}});
	REQUIRE(app.waitUntil(
		[&]
		{
			for (const Json& each : display.project().at("clips"))
				if (each.at("id") == clip)
					return each.at("hitpoints").size() == g_bursts.size();
			return false;
		}));

	const auto lines = [&] { return app.ui().dom(std::nullopt, ".event-display .hitpoint-line", 0).at("elements"); };
	const auto markers = [&] { return app.ui().dom(std::nullopt, ".event-display .hitpoint", 0).at("elements"); };
	// Without a selected event, none show.
	CHECK(lines().empty());

	// Selected and zoomed in onto the event, every hitpoint shows where it plays, in the event's lane.
	display.select({event});
	display.zoomTo(1.0, 2.0);
	REQUIRE(app.waitUntil([&] { return lines().size() == g_bursts.size(); }));
	REQUIRE(markers().size() == g_bursts.size());
	const Json area = app.ui().dom(std::nullopt, ".event-display .hitpoints", 0).at("elements").at(0).at("box");
	const ui::TimelineView& view = display.view();
	for (size_t i = 0; i < g_bursts.size(); ++i)
	{
		const double at = static_cast<double>(g_second + g_bursts[i]) / 48000.0; // seconds where the burst plays
		const double expected = area.at("x").get<double>() + (((at - view.start) / view.scale) * 0.5);
		CHECK(std::abs(lines().at(i).at("box").at("x").get<double>() - expected) < 2.0);
	}

	// A filter that leaves every hitpoint out (the bursts peak at -6 dBFS, a threshold of 0 dBFS leaves them all
	// out) shows none, and undoing it shows them again.
	app.call("clip.setHitpointFilter", {{"clip", clip}, {"threshold", 0.0}});
	REQUIRE(app.waitUntil([&] { return lines().empty(); }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return lines().size() == g_bursts.size(); }));

	// Zoomed out, the hitpoints come closer than 4 dp and only the first still shows.
	display.zoomTo(0.0, 1000.0);
	REQUIRE(app.waitUntil([&] { return lines().size() == 1; }));

	// Without a selection again, none show.
	display.select({});
	REQUIRE(app.waitUntil([&] { return lines().empty(); }));
}
