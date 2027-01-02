// SPDX-License-Identifier: GPL-3.0-or-later
// The project rule editor in the app (#179, docs/features/project-rules.md), driven with ui::Automation as MCP's UI
// tools drive it. tests/projectrules_tests.cpp checks the rules themselves.
#include "engine/time/tempomap.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/markers.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;

	// A MIDI track with a part at the start and a muted one a bar later, in the project window.
	struct Fixture
	{
		Fixture() : display(app.appUi().showProject())
		{
			track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
			for (const int64_t bar : {int64_t{0}, int64_t{1}})
				parts.push_back(
					app.call("midiPart.add",
						   {{"track", track}, {"position", bar * 4 * g_quarter}, {"length", 4 * g_quarter}})
						.at("part")
						.at("id")
						.get<uint64_t>());
			app.call("event.set", {{"events", Json::array({parts[1]})}, {"mute", true}});
			REQUIRE(app.waitUntil([this] { return display.project().value("midiParts", Json::array()).size() == 2; }));
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		bool shown(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && found[0].at("visible").get<bool>();
		}

		void click(const std::string& selector)
		{
			INFO(selector);
			REQUIRE(app.waitUntil([&] { return shown(selector); }));
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void write(const std::string& selector, const std::string& value)
		{
			click(selector);
			app.ui().key(std::nullopt, "Ctrl+A");
			app.ui().text(std::nullopt, value);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void choose(const std::string& select, int down)
		{
			click(select);
			for (int i = 0; i < std::abs(down); ++i)
				app.ui().key(std::nullopt, down > 0 ? "Down" : "Up");
			click(select);
		}

		// Chooses the drop-down list's choice that has this value, whatever its place in the list, as the rule
		// editor's own test does (#3375).
		void chooseValue(const std::string& select, const std::string& value)
		{
			int from = 0;
			int to = -1;
			const Json list = test::selectOptions(app, select);
			for (size_t i = 0; i < list.size(); ++i)
			{
				if (list[i].at("selected").get<bool>())
					from = static_cast<int>(i);
				if (list[i].at("value") == value)
					to = static_cast<int>(i);
			}
			REQUIRE(to >= 0);
			choose(select, to - from);
		}

		void open()
		{
			click("#menu-bar button[menu=project-menu]");
			click("menuitem[command=\"project.ruleEditor\"]");
			REQUIRE(app.waitUntil([this] { return shown("#rule-editor"); }));
			app.shell().step(std::chrono::milliseconds(0)); // its Lua fills it when it shows
			const Json title = elements("#rule-editor-title");
			REQUIRE(!title.empty());
			CHECK(title[0].value("text", std::string()) == "Project Rule Editor");
		}

		void apply()
		{
			click("#rule-editor-apply");
			CHECK(app.waitUntil([this] { return elements("#rule-editor").empty(); }));
		}

		// Chooses a preset in the presets browser, which the Preset field opens (#3375): the search narrows its tree
		// to the preset, whose row the browser then shows.
		void preset(const std::string& name)
		{
			click("#rule-editor-preset");
			REQUIRE(app.waitUntil([this] { return shown("#preset-browser"); }));
			app.shell().step(std::chrono::milliseconds(0)); // its Lua fills it when it shows
			write("#preset-browser-search", name);
			app.ui().key(std::nullopt, "Return");
			app.shell().step(std::chrono::milliseconds(0));
			click("listitem[value=\"preset:" + name + "\"]");
			click("#preset-browser-ok");
			REQUIRE(app.waitUntil([this] { return elements("#preset-browser").empty(); }));
		}

		// The preset's place in the engine's library, numbered from one, so that zero means it isn't there.
		int presetIndex(const std::string& name)
		{
			const Json presets = app.call("projectRules.presets").at("presets");
			for (size_t i = 0; i < presets.size(); ++i)
				if (presets[i].at("name") == name)
					return static_cast<int>(i) + 1;
			return 0;
		}

		Json part(uint64_t id)
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == id)
					return each;
			return nullptr;
		}

		test::UiApp app{{1024, 720}};
		ui::EventDisplay& display;
		uint64_t track = 0;
		std::vector<uint64_t> parts;
	};
}

TEST_CASE("Project > Project Rule Editor selects, changes and deletes parts", "[ui]")
{
	Fixture f;

	// Select selects what the rules find in the project window.
	f.open();
	f.preset("Select/Muted parts and events");
	f.apply();
	CHECK(f.app.waitUntil([&] { return f.display.selection() == std::vector<uint64_t>{f.parts[1]}; }));

	// Lines put together in the dialog, on the selection: the selected part a quarter note later, then a post command
	// that undoes it.
	f.open();
	f.click("#rule-editor-insert-filter"); // container type is part
	f.click("#rule-editor-insert-filter");
	f.chooseValue("#rule-editor-filter-2-target", "property");
	// A property line has the two property conditions only, and starts at Property is Set.
	CHECK(test::selectedOption(f.app, "#rule-editor-filter-2-condition") == "Property is Set");
	f.chooseValue("#rule-editor-filter-2-p1", "isSelected");
	f.click("#rule-editor-insert-action"); // position, add
	f.write("#rule-editor-action-1-p1", "480");
	f.apply();
	CHECK(f.app.waitUntil([&] { return f.part(f.parts[1]).at("position") == (4 * g_quarter) + g_quarter; }));
	CHECK(f.part(f.parts[0]).at("position") == 0);

	f.open();
	f.click("#rule-editor-insert-action");
	f.write("#rule-editor-action-1-p1", "480");
	f.write("#rule-editor-post-1", "history.undo");
	f.write("#rule-editor-name", "Moved and back");
	f.click("#rule-editor-save");
	CHECK(f.app.waitUntil([&] { return f.presetIndex("Moved and back") > 0; }));
	f.apply();
	CHECK(f.part(f.parts[0]).at("position") == 0); // moved, then undone
	CHECK(f.app.call("history.get").value("position", size_t{0}) + 1 == f.app.call("history.get").at("steps").size());
	const Json presets = f.app.call("projectRules.presets").at("presets");
	CHECK(presets.back().at("rules").at("post").at(0).at("command") == "history.undo");

	// Delete, and deselect.
	f.open();
	f.preset("Delete/Muted parts and events");
	f.apply();
	CHECK(f.app.waitUntil([&] { return f.part(f.parts[1]).is_null(); }));
	f.display.select({f.parts[0]});
	f.open();
	f.preset("Deselect/All");
	f.apply();
	CHECK(f.app.waitUntil([&] { return f.display.selection().empty(); }));
}

TEST_CASE("Project > Project Rule Editor moves what it finds to the cursor and hides tracks", "[ui]")
{
	Fixture f;

	// Move to Cursor is a position's operation, and a line that has it shows no parameters of its own.
	f.open();
	f.click("#rule-editor-insert-action"); // position, add
	f.choose("#rule-editor-action-1-operation", 8);
	CHECK(f.elements("#rule-editor-action-1-p1").empty());
	CHECK(f.elements("#rule-editor-action-1-p2").empty());
	f.app.call("transport.locate", {{"position", 24000}}); // a quarter note in at 120 BPM
	f.apply();
	CHECK(f.app.waitUntil([&] { return f.part(f.parts[0]).at("position") == g_quarter; }));
	CHECK(f.part(f.parts[1]).at("position") == g_quarter);
	f.app.call("history.undo");

	// Hide Track is a track's operation: the track the rules find is hidden in the project window.
	f.open();
	f.click("#rule-editor-insert-action");
	f.choose("#rule-editor-action-1-target", 2);     // from position to track operation
	f.choose("#rule-editor-action-1-operation", 23); // from add to hide track
	f.apply();
	CHECK(f.app.waitUntil([&] { return f.app.call("trackVisibility.get").at("hidden") == Json::array({f.track}); }));
}

TEST_CASE("Project > Project Rule Editor selects the markers it finds", "[ui]")
{
	Fixture f;
	using Ids = std::vector<uint64_t>;
	const uint64_t track =
		f.app.call("track.add", {{"type", "marker"}, {"timeBase", "musical"}}).at("track").at("id").get<uint64_t>();
	const auto addMarker = [&](int64_t bar, const char* name)
	{
		return f.app
			.call("marker.add",
				{{"type", "position"}, {"track", track}, {"position", bar * 4 * g_quarter}, {"name", name}})
			.at("marker")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t verse = addMarker(1, "Verse");
	addMarker(2, "Chorus");
	const ui::MarkerLines& lines = *f.app.appUi().markerLines();
	REQUIRE(f.app.waitUntil([&] { return lines.markers().markers.size() == 2; }));

	const auto line = [](const char* target, const char* condition, const char* parameter)
	{ return Json{{"target", target}, {"condition", condition}, {"parameter1", parameter}}; };
	const auto save = [&](const char* name, const Json& rules)
	{
		f.app.call("projectRules.savePreset", {{"name", name}, {"rules", rules}});
		REQUIRE(f.presetIndex(name) > 0);
	};
	const auto use = [&](const char* preset)
	{
		f.open();
		f.preset(preset);
		f.apply();
	};
	save("The verse marker",
		{{"filters", Json::array({line("mediaType", "equal", "marker"), line("name", "contains", "Verse")})},
			{"function", "select"}});
	Json parts = line("containerType", "equal", "part");
	parts["join"] = "or";
	save("Parts and markers",
		{{"filters", Json::array({parts, line("containerType", "equal", "event")})}, {"function", "select"}});
	save("Mark the selected marker",
		{{"filters",
			 Json::array({line("containerType", "equal", "event"), line("property", "propertyIsSet", "isSelected")})},
			{"function", "transform"},
			{"actions", Json::array({{{"target", "name"}, {"operation", "append"}, {"parameter1", "!"}}})}});

	// Selects a found marker as a click does, and deselects the events: the project window selects events or markers.
	f.display.select({f.parts[0]});
	REQUIRE(f.app.waitUntil([&] { return f.display.selection() == Ids{f.parts[0]}; }));
	use("The verse marker");
	CHECK(f.app.waitUntil([&] { return lines.selection() == Ids{verse}; }));
	CHECK(f.display.selection().empty());

	// Is Selected sees the selected marker.
	use("Mark the selected marker");
	CHECK(f.app.waitUntil(
		[&]
		{
			const Json markers = f.app.call("marker.list", {{"track", track}}).at("markers");
			return markers.at(0).at("name") == "Verse!" && markers.at(1).at("name") == "Chorus";
		}));

	// Rules that find parts and markers select the parts. The selection is still the marker's until they run.
	CHECK(lines.selection() == Ids{verse});
	use("Parts and markers");
	CHECK(f.app.waitUntil([&] { return f.display.selection() == f.parts; }));
	CHECK(f.app.waitUntil([&] { return lines.selection().empty(); }));

	// Deselect deselects markers too.
	use("The verse marker");
	CHECK(f.app.waitUntil([&] { return lines.selection() == Ids{verse}; }));
	use("Deselect/All");
	CHECK(f.app.waitUntil([&] { return lines.selection().empty(); }));
}

// The project rule editor offers every target and operation this GNUbase has (#3375): the factory preset
// "Transform/Volume automation of the selected tracks 3 dB down" is a filter on the media type automation and Trim's
// decrement, which the editor must show as they are, or its lists would turn it into another rule (the media type
// audio's position add).
TEST_CASE("Project > Project Rule Editor offers automation, the last event and trim, and applies the trim preset", "[ui]")
{
	Fixture f;
	// An audio track with a volume lane, its points at 0 and -6 dB, and an audio event at the start: the preset trims
	// the points of the track the project window selects and moves no event.
	const uint64_t audio = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const uint64_t lane = f.app.call("automationLane.add", {{"track", audio}, {"target", {{"type", "volume"}}}})
		.at("lane").at("id").get<uint64_t>();
	f.app.call("automationPoint.add",
		{{"lane", lane},
			{"points", Json::array({{{"position", 0}, {"value", 0.0}}, {{"position", g_quarter}, {"value", -6.0}}})}});
	const Json media = f.app.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1},
		{"length", 480000}}).at("media");
	const uint64_t clip = f.app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<uint64_t>();
	const uint64_t event = f.app.call("audioEvent.add",
		{{"track", audio}, {"clip", clip}, {"position", 0}, {"length", 24000}}).at("event").at("id").get<uint64_t>();
	const auto lanePoints = [&f](uint64_t id)
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("automation"))
			if (each.at("id") == id)
				return each.at("points");
		return Json::array();
	};
	const auto eventPosition = [&f](uint64_t id)
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("audioEvents"))
			if (each.at("id") == id)
				return each.at("position").get<int64_t>();
		return int64_t{-1};
	};
	REQUIRE(f.app.waitUntil([&] { return lanePoints(lane).size() == 2; }));
	f.app.appUi().trackList()->select({audio});

	f.open();
	f.preset("Transform/Volume automation of the selected tracks 3 dB down");
	// The lines are the preset's: the automation media type, the event container, a point's selected parent, and Trim
	// with Decrement Volume, whose step is 3 dB.
	CHECK(test::selectedOption(f.app, "#rule-editor-filter-1-p1") == "Automation");
	CHECK(test::selectedOption(f.app, "#rule-editor-filter-2-p1") == "Event");
	CHECK(test::selectedOption(f.app, "#rule-editor-filter-3-p1") == "Parent Object Is Selected");
	CHECK(test::selectedOption(f.app, "#rule-editor-action-1-target") == "Trim");
	CHECK(test::selectedOption(f.app, "#rule-editor-action-1-operation") == "Decrement Volume");
	CHECK(test::controlValue(f.app, std::nullopt, "#rule-editor-action-1-p1") == 3.0);
	f.apply();
	// The points go 3 dB down, and no event moved.
	CHECK(f.app.waitUntil(
		[&]
		{
			const Json points = lanePoints(lane);
			return points.size() == 2 && points.at(0).at("value") == -3.0 && points.at(1).at("value") == -9.0;
		}));
	CHECK(eventPosition(event) == 0);
	CHECK(f.part(f.parts[0]).at("position") == 0);
	CHECK(f.part(f.parts[1]).at("position") == 4 * g_quarter);

	// The last event target is offered too, with the counter it reads and x, every x-th of the elements that reach it.
	f.open();
	f.click("#rule-editor-insert-filter");
	f.chooseValue("#rule-editor-filter-1-target", "lastEvent");
	CHECK(test::selectedOption(f.app, "#rule-editor-filter-1-p1") == "Event Counter");
	CHECK(test::controlValue(f.app, std::nullopt, "#rule-editor-filter-1-p2") == 2.0);
}

TEST_CASE("Project > Project Rule Editor selects the automation points it finds as the display's points", "[ui]")
{
	Fixture f;
	// A volume lane on an audio track, with two points the rules find as events of the media type automation.
	const uint64_t audio = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const uint64_t lane = f.app.call("automationLane.add", {{"track", audio}, {"target", {{"type", "volume"}}}})
		.at("lane").at("id").get<uint64_t>();
	f.app.call("automationPoint.add",
		{{"lane", lane},
			{"points", Json::array({{{"position", 0}, {"value", 0.0}}, {{"position", g_quarter}, {"value", -6.0}}})}});
	const Json rules = {{"filters",
							Json::array({{{"target", "mediaType"}, {"condition", "equal"}, {"parameter1", "automation"}},
								{{"target", "containerType"}, {"condition", "equal"}, {"parameter1", "event"}}})},
		{"function", "select"}};
	f.app.call("projectRules.savePreset", {{"name", "The points"}, {"rules", rules}});
	const auto pointCount = [&f]
	{
		const Json project = f.app.call("project.get");
		return project.at("automation").at(0).at("points").size();
	};
	REQUIRE(f.app.waitUntil([&] { return pointCount() == 2; }));
	f.open();
	f.preset("The points");
	f.apply();
	// The display selects the points as its points, not as events: the next Delete takes them, and no event id goes to
	// the event commands.
	CHECK(f.app.waitUntil([&] { return f.display.selectedPoints().count(lane) == 1; }));
	CHECK(f.display.selectedPoints().at(lane).size() == 2);
	CHECK(f.display.selection().empty());
	f.app.keys().run("edit.delete", Json::object(), f.app.main(), nullptr);
	CHECK(f.app.waitUntil([&] { return pointCount() == 0; }));
	CHECK(f.part(f.parts[0]).at("position") == 0);
	CHECK(!f.part(f.parts[0]).is_null());
	CHECK(f.display.selection().empty());
}
