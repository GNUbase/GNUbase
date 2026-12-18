// SPDX-License-Identifier: GPL-3.0-or-later
// Editing markers on the marker track (#376): dragging, resizing, adding and renaming markers with the mouse, the
// erase tool and range selections by markers in the event display on the fake window system, following a real engine;
// and in the app's UI the marker track's controls in the track list, Delete and the Show Marker Lines menu.
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/fakeui.h"
#include "testutils/slowframe.h"
#include "ui/automation.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/fonts.h"
#include "ui/markers.h"
#include "ui/rmlui.h"
#include "ui/shell.h"
#include "ui/stringtable.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using engine::Json;
using std::chrono::milliseconds;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter; // half a second at the default 120 BPM
	constexpr int64_t g_quarterSamples = 24000;

	ui::Target point(double x, double y)
	{
		return {"", 0, ui::Point{static_cast<int>(x), static_cast<int>(y)}};
	}

	// The event display with its markers, filling a 1000 by 400 window of the fake UI at a monitor scale of 1, so
	// that a dp is a pixel and, at the default zoom, 0.01 seconds; tracks are 40 dp high.
	struct Fixture
	{
		Fixture()
		{
			ui.shell.eachStep([this] { return binding.update(); });
			step();
			// An audio track, then marker track 1 with a position marker at 1 s and a cycle marker "Verse" from 2 to
			// 4 s, then marker track 2, active, with a position marker at 5 s.
			audio = call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
			first = call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
			position = call("marker.add", {{"position", 2 * g_quarter}}).at("marker").at("id").get<uint64_t>();
			cycle = call("marker.add",
				{{"type", "cycle"}, {"position", 4 * g_quarter}, {"end", 8 * g_quarter}, {"name", "Verse"}})
						.at("marker")
						.at("id")
						.get<uint64_t>();
			second = call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
			call("marker.add", {{"position", 10 * g_quarter}});
			REQUIRE(waitUntil([this] { return markers.markers().markers.size() == 3; }));
		}

		static ui::WindowSpec spec()
		{
			ui::Fonts(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "fonts").load();
			ui::WindowSpec spec;
			spec.bounds = ui::Rect{0, 0, 1000, 400};
			return spec;
		}

		Rml::ElementDocument& load() const
		{
			const std::string base = std::string(GNUBASE_RESOURCES_DIR) + "/styles/base.rcss";
			Rml::ElementDocument* document =
				window.context().LoadDocumentFromMemory(R"(<rml><head><link type="text/rcss" href=")" + base +
					R"("/><style>body { position: absolute; left: 0; top: 0; right: 0; bottom: 0; font-family: Inter; }
				#display { position: absolute; left: 0; top: 0; right: 0; bottom: 0; }</style></head>
				<body><div id="display" class="event-display"/></body></rml>)");
			REQUIRE(document != nullptr);
			document->Show();
			return *document;
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			const engine::Result result = engine::Client(engine).call(command, parameters);
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		void step() { ui.shell.step(milliseconds(0)); }

		bool waitUntil(const std::function<bool()>& done)
		{
			const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
			while (!done())
			{
				if (std::chrono::steady_clock::now() >= deadline)
					return false;
				ui.shell.step(milliseconds(5));
			}
			step();
			return true;
		}

		// A point over the event lanes, x dp from their left and y dp from their top.
		ui::Target lanesAt(double x, double y) const
		{
			Rml::Element* lanes = document.QuerySelector("event-lanes.events");
			REQUIRE(lanes != nullptr);
			return point(lanes->GetAbsoluteLeft() + x, lanes->GetAbsoluteTop() + y);
		}

		void drag(double fromX, double fromY, double toX, double toY, const std::vector<std::string>& keys = {})
		{
			automation.drag(std::nullopt, lanesAt(fromX, fromY), lanesAt(toX, toY), keys);
			step();
		}

		// Waits until the binding has the answers to what was sent before, e.g. a marker.range that a double click
		// sent.
		bool settled()
		{
			bool answered = false;
			binding.send("project.get", Json::object(), [&answered](const engine::Result&) { answered = true; });
			return waitUntil([&answered] { return answered; });
		}

		Json list(uint64_t track) { return call("marker.list", {{"track", track}}).at("markers"); }

		// A marker as marker.list has it, or null if it is gone.
		Json marker(uint64_t id)
		{
			for (const uint64_t track : {first, second})
				for (const Json& each : list(track))
					if (each.at("id") == id)
						return each;
			return nullptr;
		}

		// Whether the markers the event display shows are the project's, as the next press finds them.
		bool synced()
		{
			const std::vector<ui::MarkerItem> project = ui::readMarkers(call("project.get")).markers;
			const std::vector<ui::MarkerItem>& shown = markers.markers().markers;
			return !markers.loading() && project.size() == shown.size() &&
				std::equal(project.begin(), project.end(), shown.begin(),
					[](const ui::MarkerItem& a, const ui::MarkerItem& b)
					{ return a.id == b.id && a.track == b.track && a.start == b.start && a.end == b.end; });
		}

		// Waits until the marker's field is the value, in the project and in the event display.
		bool waitFor(uint64_t id, const std::string& field, const Json& value)
		{
			return waitUntil(
				[&]
				{
					const Json found = marker(id);
					return found.is_object() && found.at(field) == value && synced();
				});
		}

		engine::Engine engine;
		test::FakeUi ui{{{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 1.0F}}};
		ui::Window& window = ui.shell.open(spec());
		ui::EngineBinding binding{engine, [this] { ui.shell.wake(); }};
		Rml::ElementDocument& document = load();
		ui::ProjectReads reads{binding};
		const ui::StringTable strings{std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json"};
		ui::EventDisplay display{engine, binding, reads, strings, *document.GetElementById("display")};
		ui::MarkerLines markers{display, binding, reads};
		ui::Automation automation{ui.shell};
		uint64_t audio = 0;
		uint64_t first = 0;
		uint64_t second = 0;
		uint64_t position = 0;
		uint64_t cycle = 0;
	};
}

TEST_CASE(
	"on the marker track, markers drag, cycle markers move by their upper border and resize by their handles", "[unit]")
{
	Fixture fixture;

	// A position marker by its line, from 1 s to 1.5 s, and selected.
	fixture.drag(100, 70, 150, 70);
	REQUIRE(fixture.waitFor(fixture.position, "position", 3 * g_quarter));
	CHECK(fixture.markers.selection() == std::vector<uint64_t>{fixture.position});

	// A cycle marker by its upper border, half a second on, keeping its length.
	fixture.drag(300, 42, 350, 42);
	REQUIRE(fixture.waitFor(fixture.cycle, "position", 5 * g_quarter));
	CHECK(fixture.marker(fixture.cycle).at("end") == 9 * g_quarter);

	// Its start handle and its end handle resize it.
	fixture.drag(250, 70, 200, 70);
	REQUIRE(fixture.waitFor(fixture.cycle, "position", 4 * g_quarter));
	CHECK(fixture.marker(fixture.cycle).at("end") == 9 * g_quarter);
	fixture.drag(450, 70, 500, 70);
	REQUIRE(fixture.waitFor(fixture.cycle, "end", 10 * g_quarter));
	CHECK(fixture.marker(fixture.cycle).at("position") == 4 * g_quarter);

	// A press inside a cycle marker, below its border, only selects it.
	fixture.drag(300, 70, 350, 70);
	CHECK(fixture.markers.selection() == std::vector<uint64_t>{fixture.cycle});
	CHECK(fixture.marker(fixture.cycle).at("position") == 4 * g_quarter);

	// Several selected markers move together, in one undo step.
	// (On its label: a press where a click just was would be a double click.)
	fixture.automation.click(std::nullopt, fixture.lanesAt(152, 47), ui::MouseButton::Left, 1, {"ctrl"});
	fixture.step();
	REQUIRE(fixture.markers.selection().size() == 2);
	fixture.drag(150, 70, 250, 70);
	REQUIRE(fixture.waitFor(fixture.position, "position", 5 * g_quarter));
	REQUIRE(fixture.waitFor(fixture.cycle, "position", 6 * g_quarter));
	CHECK(fixture.marker(fixture.cycle).at("end") == 12 * g_quarter);
	fixture.call("history.undo");
	CHECK(fixture.marker(fixture.position).at("position") == 3 * g_quarter);
	CHECK(fixture.marker(fixture.cycle).at("position") == 4 * g_quarter);
	REQUIRE(fixture.waitUntil([&] { return fixture.synced(); }));

	// Snapping to the grid: bars, two seconds at 120 BPM.
	fixture.call("snap.set", {{"on", true}});
	REQUIRE(fixture.waitUntil([&] { return fixture.display.snap().on; }));
	fixture.automation.click(std::nullopt, fixture.lanesAt(700, 70), ui::MouseButton::Left, 1, {}); // selects none
	fixture.step();
	CHECK(fixture.markers.selection().empty());
	fixture.drag(150, 70, 230, 70);
	REQUIRE(fixture.waitFor(fixture.position, "position", 4 * g_quarter));
	fixture.call("snap.set", {{"on", false}});
	REQUIRE(fixture.waitUntil([&] { return !fixture.display.snap().on; }));

	// Dropped on another marker track, a marker goes there with the first free number.
	fixture.drag(200, 70, 300, 110);
	REQUIRE(fixture.waitFor(fixture.position, "track", fixture.second));
	CHECK(fixture.marker(fixture.position).at("position") == 6 * g_quarter);
	CHECK(fixture.marker(fixture.position).at("number") == 2);
}

TEST_CASE("on the marker track, a marker dragged straight onto another marker track keeps its position", "[unit]")
{
	Fixture fixture;
	fixture.drag(100, 70, 100, 110);
	REQUIRE(fixture.waitFor(fixture.position, "track", fixture.second));
	CHECK(fixture.marker(fixture.position).at("position") == 2 * g_quarter);
}

TEST_CASE("on the marker track, Ctrl-drag adds a cycle marker and Shift adds and renames at once", "[unit]")
{
	Fixture fixture;
	const auto count = [&fixture] { return fixture.list(fixture.first).size(); };

	// Ctrl and a drag on an empty spot adds a cycle marker over the stretch dragged.
	fixture.drag(600, 60, 700, 60, {"ctrl"});
	REQUIRE(fixture.waitUntil([&] { return count() == 3; }));
	const Json added = fixture.list(fixture.first).back();
	CHECK(added.at("type") == "cycle");
	CHECK(added.at("position") == 12 * g_quarter);
	CHECK(added.at("end") == 14 * g_quarter);
	CHECK_FALSE(fixture.document.QuerySelector(".marker-name-field")->IsClassSet("shown"));

	// Shift+Alt and a click adds a position marker and opens its name to type.
	fixture.automation.click(std::nullopt, fixture.lanesAt(800, 60), ui::MouseButton::Left, 1, {"shift", "alt"});
	REQUIRE(fixture.waitUntil([&] { return count() == 4; }));
	REQUIRE(fixture.waitUntil([&] { return fixture.document.QuerySelector(".marker-name-field.shown") != nullptr; }));
	fixture.automation.text(std::nullopt, "Bridge");
	fixture.automation.key(std::nullopt, "Enter");
	REQUIRE(fixture.waitUntil([&] { return fixture.list(fixture.first).back().at("name") == "Bridge"; }));
	CHECK(fixture.list(fixture.first).back().at("position") == 16 * g_quarter);
	CHECK_FALSE(fixture.document.QuerySelector(".marker-name-field")->IsClassSet("shown"));

	// Shift+Ctrl and a drag adds a cycle marker to rename.
	fixture.drag(850, 60, 950, 60, {"shift", "ctrl"});
	REQUIRE(fixture.waitUntil([&] { return count() == 5; }));
	REQUIRE(fixture.waitUntil([&] { return fixture.document.QuerySelector(".marker-name-field.shown") != nullptr; }));
	fixture.automation.text(std::nullopt, "Outro");
	fixture.automation.key(std::nullopt, "Enter");
	REQUIRE(fixture.waitUntil([&] { return fixture.list(fixture.first).back().at("name") == "Outro"; }));
	CHECK(fixture.list(fixture.first).back().at("type") == "cycle");

	// With snap on, bars of two seconds, the new cycle marker ends at the bar nearest the mouse, also from a press
	// off the grid: from 1.1 s to 4.9 s it spans 2 to 4 s.
	fixture.call("snap.set", {{"on", true}});
	REQUIRE(fixture.waitUntil([&] { return fixture.display.snap().on; }));
	fixture.drag(110, 100, 490, 100, {"ctrl"});
	REQUIRE(fixture.waitUntil([&] { return fixture.list(fixture.second).size() == 2; }));
	for (const Json& marker : fixture.list(fixture.second))
		if (marker.at("type") == "cycle")
		{
			CHECK(marker.at("position") == 4 * g_quarter);
			CHECK(marker.at("end") == 8 * g_quarter);
		}
}

TEST_CASE("the erase tool deletes a marker, with Alt every later one on its track", "[unit]")
{
	Fixture fixture;
	fixture.call("marker.add", {{"track", fixture.first}, {"position", 12 * g_quarter}});
	fixture.display.setTool(ui::Tool::Erase);

	REQUIRE(fixture.waitUntil([&] { return fixture.synced(); }));
	fixture.automation.click(std::nullopt, fixture.lanesAt(100, 70), ui::MouseButton::Left, 1, {});
	REQUIRE(fixture.waitUntil([&] { return fixture.marker(fixture.position).is_null() && fixture.synced(); }));
	CHECK(fixture.list(fixture.first).size() == 2);

	// Alt-click on the cycle marker: it and the marker after it go, the other track's stay.
	fixture.automation.click(std::nullopt, fixture.lanesAt(300, 70), ui::MouseButton::Left, 1, {"alt"});
	INFO(fixture.list(fixture.first).dump());
	REQUIRE(fixture.waitUntil([&] { return fixture.list(fixture.first).empty(); }));
	CHECK(fixture.list(fixture.second).size() == 1);
}

TEST_CASE("the erase tool's Alt is the tool modifier Delete Later Events", "[unit]")
{
	Fixture fixture;
	fixture.call("marker.add", {{"track", fixture.first}, {"position", 12 * g_quarter}});
	fixture.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"erase.deleteLaterEvents", "shift"}}}});
	fixture.display.setTool(ui::Tool::Erase);
	REQUIRE(fixture.waitUntil([&] { return fixture.synced(); }));

	// Alt is no longer the modifier: Alt-click deletes the cycle marker clicked only.
	fixture.automation.click(std::nullopt, fixture.lanesAt(300, 70), ui::MouseButton::Left, 1, {"alt"});
	REQUIRE(fixture.waitUntil([&] { return fixture.marker(fixture.cycle).is_null() && fixture.synced(); }));
	CHECK(fixture.list(fixture.first).size() == 2);

	// Shift is: a Shift-click on the position marker deletes it and the later one.
	fixture.automation.click(std::nullopt, fixture.lanesAt(100, 70), ui::MouseButton::Left, 1, {"shift"});
	REQUIRE(fixture.waitUntil([&] { return fixture.list(fixture.first).empty(); }));
	CHECK(fixture.list(fixture.second).size() == 1);
}

TEST_CASE("a marker drag released outside the window ends at the next press, without moving the markers", "[unit]")
{
	Fixture fixture;
	Rml::Element* label =
		fixture.document.QuerySelector(".marker-label[marker=\"" + std::to_string(fixture.position) + "\"]");
	REQUIRE(label != nullptr);
	const float left = label->GetAbsoluteLeft();

	// The position marker dragged from 1 s to 1.5 s and released right of the window, where RmlUi has no element to
	// send the mouseup to; the mouse comes back in.
	fixture.automation.press(std::nullopt, fixture.lanesAt(100, 70), ui::MouseButton::Left);
	fixture.automation.move(std::nullopt, fixture.lanesAt(150, 70));
	fixture.automation.release(std::nullopt, point(1100, 70), ui::MouseButton::Left);
	fixture.automation.move(std::nullopt, fixture.lanesAt(500, 70));
	fixture.step();

	// The next press ends the drag where it started, and does what it does: Alt-click adds a marker at 6 s.
	fixture.automation.click(std::nullopt, fixture.lanesAt(600, 60), ui::MouseButton::Left, 1, {"alt"});
	REQUIRE(fixture.waitUntil([&] { return fixture.list(fixture.first).size() == 3 && fixture.synced(); }));
	CHECK(fixture.marker(fixture.position).at("position") == 2 * g_quarter);
	label = fixture.document.QuerySelector(".marker-label[marker=\"" + std::to_string(fixture.position) + "\"]");
	REQUIRE(label != nullptr);
	fixture.document.UpdateDocument();
	CHECK(label->GetAbsoluteLeft() == Approx(left));
	// The mouse moving on and going up changes nothing more.
	fixture.automation.move(std::nullopt, fixture.lanesAt(700, 70));
	fixture.automation.release(std::nullopt, fixture.lanesAt(700, 70), ui::MouseButton::Left);
	fixture.step();
	REQUIRE(fixture.waitUntil([&] { return fixture.synced(); }));
	CHECK(fixture.marker(fixture.position).at("position") == 2 * g_quarter);
}

TEST_CASE("with the range tool, a drag on the marker track in a range selected by markers moves its contents, Alt "
		  "copies them",
	"[unit]")
{
	Fixture fixture;
	// A MIDI track at the bottom with a part from 1 to 2 s, between the position marker and the cycle marker.
	const auto midi = fixture.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	fixture.call("midiPart.add", {{"track", midi}, {"position", 2 * g_quarter}, {"length", 2 * g_quarter}});
	const auto parts = [&fixture]
	{
		std::vector<int64_t> positions;
		const Json project = fixture.call("project.get");
		for (const Json& part : project.at("midiParts"))
			positions.push_back(part.at("position").get<int64_t>());
		std::sort(positions.begin(), positions.end());
		return positions;
	};
	REQUIRE(fixture.waitUntil([&] { return fixture.display.laneTracks().size() == 4; }));
	fixture.display.setTool(ui::Tool::RangeSelection);
	const auto selectBetween = [&fixture](double x, int64_t start)
	{
		fixture.automation.click(std::nullopt, fixture.lanesAt(x, 70), ui::MouseButton::Left, 2, {});
		REQUIRE(fixture.waitUntil(
			[&] { return fixture.display.range() && fixture.display.range()->start == start * g_quarterSamples; }));
	};

	// Selected between the markers at 1 and 2 s and dragged by the marker track 2 s later: the part moves, in one undo
	// step, and the range with it.
	selectBetween(150, 2);
	const size_t steps = fixture.call("history.get").at("steps").size();
	// (From beside the double click: a press where it was would make RmlUi's next double click, as the marker track
	// stops the second press.)
	fixture.drag(155, 70, 355, 70);
	REQUIRE(fixture.waitUntil([&] { return parts() == std::vector<int64_t>{6 * g_quarter}; }));
	CHECK(fixture.call("history.get").at("steps").size() == steps + 1);
	const ui::RangeSelection moved =
		fixture.display.range().value_or(ui::RangeSelection{0, 0, std::vector<uint64_t>()});
	CHECK(moved.start == 6 * g_quarterSamples);
	CHECK(moved.end == 8 * g_quarterSamples);
	// The markers stay.
	CHECK(fixture.marker(fixture.position).at("position") == 2 * g_quarter);

	// With Alt, a copy goes there and the part stays: back to 1 s by a range selected there.
	fixture.call("history.undo");
	REQUIRE(fixture.waitUntil([&] { return parts() == std::vector<int64_t>{2 * g_quarter}; }));
	// (A click elsewhere first: the drag's press and the next one there would be a double click.)
	fixture.automation.click(std::nullopt, fixture.lanesAt(900, 70), ui::MouseButton::Left, 1, {});
	selectBetween(150, 2);
	fixture.drag(155, 70, 655, 70, {"alt"});
	REQUIRE(fixture.waitUntil([&] { return parts() == std::vector<int64_t>{2 * g_quarter, 12 * g_quarter}; }));

	// A drag on the marker track outside the range selects a range as before.
	fixture.drag(720, 70, 820, 70);
	REQUIRE(fixture.waitUntil(
		[&] { return fixture.display.range() && fixture.display.range()->start > 12 * g_quarterSamples; }));
	CHECK(parts().size() == 2);
}

TEST_CASE("with the range tool, a click on the marker track in the selection range selects a range as on any lane, "
		  "and so does Shift and a drag",
	"[unit]")
{
	Fixture fixture;
	fixture.display.setTool(ui::Tool::RangeSelection);
	const auto range = [&fixture]
	{ return fixture.display.range().value_or(ui::RangeSelection{-1, -1, std::vector<uint64_t>()}); };
	const auto selectBetween = [&fixture, &range]
	{
		fixture.automation.click(std::nullopt, fixture.lanesAt(150, 70), ui::MouseButton::Left, 2, {});
		REQUIRE(fixture.waitUntil([&] { return range().start == 2 * g_quarterSamples; }));
		REQUIRE(range().end == 4 * g_quarterSamples);
	};
	selectBetween();
	const size_t steps = fixture.call("history.get").at("steps").size();

	// A click in it without a drag selects a range of no length there on the marker track, as a click at that time
	// on the audio track does on the audio track.
	fixture.automation.click(std::nullopt, fixture.lanesAt(160, 70), ui::MouseButton::Left, 1, {});
	fixture.step();
	const ui::RangeSelection clicked = range();
	CHECK(clicked.end == clicked.start);
	CHECK(clicked.tracks == std::vector<uint64_t>{fixture.first});
	fixture.automation.click(std::nullopt, fixture.lanesAt(160, 20), ui::MouseButton::Left, 1, {});
	fixture.step();
	CHECK(range().start == clicked.start);
	CHECK(range().tracks == std::vector<uint64_t>{fixture.audio});

	// A drag in it straight up, without moving in time, selects a range of no length there over the lanes between
	// press and release, as on any lane.
	selectBetween();
	fixture.drag(160, 70, 160, 20);
	CHECK(range().start == clicked.start);
	CHECK(range().end == clicked.start);
	CHECK(range().tracks == std::vector<uint64_t>{fixture.audio, fixture.first});

	// Shift and a drag from in it to 4.5 seconds selects a new range from the press, as on any lane (reference manual
	// p. 288), and moves nothing.
	selectBetween();
	fixture.drag(170, 70, 450, 70, {"shift"});
	CHECK(range().start > 2 * g_quarterSamples);
	CHECK(range().start < 4 * g_quarterSamples);
	CHECK(range().end > 8 * g_quarterSamples);
	CHECK(range().tracks == std::vector<uint64_t>{fixture.first});
	REQUIRE(fixture.settled());
	CHECK(fixture.call("history.get").at("steps").size() == steps);
}

TEST_CASE("a range drag on the marker track released outside the window ends at the next press, without moving "
		  "anything",
	"[unit]")
{
	Fixture fixture;
	// A MIDI track at the bottom with a part from 1 to 2 s, between the position marker and the cycle marker.
	const auto midi = fixture.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	fixture.call("midiPart.add", {{"track", midi}, {"position", 2 * g_quarter}, {"length", 2 * g_quarter}});
	REQUIRE(fixture.waitUntil([&] { return fixture.display.laneTracks().size() == 4; }));
	fixture.display.setTool(ui::Tool::RangeSelection);
	fixture.automation.click(std::nullopt, fixture.lanesAt(150, 70), ui::MouseButton::Left, 2, {});
	REQUIRE(fixture.waitUntil(
		[&] { return fixture.display.range() && fixture.display.range()->start == 2 * g_quarterSamples; }));
	const ui::RangeSelection selected =
		fixture.display.range().value_or(ui::RangeSelection{0, 0, std::vector<uint64_t>()});
	const size_t steps = fixture.call("history.get").at("steps").size();

	// Dragged by the marker track a second later, the range follows the mouse; released right of the window, where
	// RmlUi has no element to send the mouseup to, and the mouse comes back in. (From beside the double click, as it
	// would make RmlUi's next one there.)
	fixture.automation.press(std::nullopt, fixture.lanesAt(155, 70), ui::MouseButton::Left);
	fixture.automation.move(std::nullopt, fixture.lanesAt(255, 70));
	fixture.step();
	CHECK(fixture.display.range().value_or(selected).start != selected.start);
	fixture.automation.release(std::nullopt, point(1100, 70), ui::MouseButton::Left);
	fixture.automation.move(std::nullopt, fixture.lanesAt(500, 70));
	fixture.step();

	// The next press ends the drag with the range back where it was, before it does what it does: in the range on
	// the marker track it starts a drag of its own.
	fixture.automation.press(std::nullopt, fixture.lanesAt(170, 70), ui::MouseButton::Left);
	fixture.step();
	const ui::RangeSelection back = fixture.display.range().value_or(ui::RangeSelection{0, 0, std::vector<uint64_t>()});
	CHECK(back.start == selected.start);
	CHECK(back.end == selected.end);
	CHECK(back.tracks == selected.tracks);
	fixture.automation.release(std::nullopt, fixture.lanesAt(170, 70), ui::MouseButton::Left);
	fixture.step();
	REQUIRE(fixture.settled());
	CHECK(fixture.call("history.get").at("steps").size() == steps);
	CHECK(fixture.call("project.get").at("midiParts").at(0).at("position") == 2 * g_quarter);
}

TEST_CASE("the marker track's double click is two presses less than half a second and 3 dp apart", "[unit]")
{
	Fixture fixture;
	fixture.display.setTool(ui::Tool::RangeSelection);
	// RmlUi's clock, which times the presses, stands still but for advance().
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	const auto press = [&fixture](double x)
	{
		fixture.automation.click(std::nullopt, fixture.lanesAt(x, 70), ui::MouseButton::Left, 1, {});
		fixture.step();
	};
	// Whether the range between the markers at 1 and 2 s is selected, once the binding has every answer.
	const auto between = [&fixture]
	{
		REQUIRE(fixture.settled());
		const std::optional<ui::RangeSelection>& range = fixture.display.range();
		return range && range->start == 2 * g_quarterSamples && range->end == 4 * g_quarterSamples;
	};

	// 0.6 seconds apart, two presses at one point are two clicks; 0.4 seconds apart, a double click.
	clock->advance(1.0);
	press(150);
	clock->advance(0.6);
	press(150);
	CHECK(!between());
	clock->advance(1.0);
	press(150);
	clock->advance(0.4);
	press(150);
	CHECK(between());

	// At one time, 4 dp apart they are two clicks; 2 dp apart, a double click.
	clock->advance(1.0);
	press(150);
	press(154);
	CHECK(!between());
	clock->advance(1.0);
	press(150);
	press(152);
	CHECK(between());
}

TEST_CASE("with the range tool, a double click on the marker track selects the range between markers", "[unit]")
{
	Fixture fixture;
	fixture.display.setTool(ui::Tool::RangeSelection);

	// Between the position marker at 1 s and the cycle marker's start at 2 s, across every track.
	fixture.automation.click(std::nullopt, fixture.lanesAt(150, 70), ui::MouseButton::Left, 2, {});
	REQUIRE(fixture.waitUntil(
		[&] { return fixture.display.range() && fixture.display.range()->start == 2 * g_quarterSamples; }));
	const ui::RangeSelection range =
		fixture.display.range().value_or(ui::RangeSelection{0, 0, std::vector<uint64_t>()});
	CHECK(range.end == 4 * g_quarterSamples);
	CHECK(range.tracks == std::vector<uint64_t>{fixture.audio, fixture.first, fixture.second});
	CHECK(fixture.markers.selection().empty());

	// What the user does right after the double click waits for its range (#1179): an action that waits finds the
	// range between the markers, not the one a click at 9 s drew before.
	fixture.automation.click(std::nullopt, fixture.lanesAt(900, 70), ui::MouseButton::Left, 1, {});
	REQUIRE(fixture.waitUntil(
		[&] { return fixture.display.range() && fixture.display.range()->start > 4 * g_quarterSamples; }));
	fixture.automation.click(std::nullopt, fixture.lanesAt(150, 70), ui::MouseButton::Left, 2, {});
	REQUIRE(fixture.binding.waiting("marker.range") == 1);
	std::optional<ui::RangeSelection> found;
	fixture.binding.afterAwaited([&] { found = fixture.display.range(); });
	REQUIRE(fixture.waitUntil([&] { return found.has_value(); }));
	CHECK(found.value_or(ui::RangeSelection{0, 0, std::vector<uint64_t>()}).start == 2 * g_quarterSamples);
}

TEST_CASE(
	"an injected double click on the marker track is one however long the frames between the presses take", "[unit]")
{
	Fixture fixture;
	fixture.display.setTool(ui::Tool::RangeSelection);
	// The first press's frame takes longer than the double click time, as in a slow build on a busy machine.
	const test::SlowFrame frame(fixture.document);

	fixture.automation.click(std::nullopt, fixture.lanesAt(150, 70), ui::MouseButton::Left, 2, {});
	CHECK(!frame.pending());
	REQUIRE(fixture.waitUntil(
		[&] { return fixture.display.range() && fixture.display.range()->start == 2 * g_quarterSamples; }));
	CHECK(fixture.display.range().value_or(ui::RangeSelection{0, 0, std::vector<uint64_t>()}).end ==
		4 * g_quarterSamples);
}

namespace
{
	ui::Target at(const std::string& selector, int index = 0)
	{
		return {selector, index, std::nullopt};
	}

	// The marker track's control in the track list.
	std::string control(uint64_t track, const std::string& name)
	{
		return "#track-list listitem[value=\"" + std::to_string(track) + "\"] [control=" + name + "]";
	}

	void click(test::UiApp& app, const std::string& selector, const std::vector<std::string>& keys = {})
	{
		app.ui().click(std::nullopt, at(selector), ui::MouseButton::Left, 1, keys);
		app.shell().step(milliseconds(0));
	}

	// Chooses the drop-down list's index-th item after the first, which only names it.
	void choose(test::UiApp& app, const std::string& selector, int index)
	{
		click(app, selector);
		for (int i = 0; i < index; ++i)
			app.ui().key(std::nullopt, "Down");
		click(app, selector);
	}

	bool exists(test::UiApp& app, const std::string& selector)
	{
		return !app.ui().dom(std::nullopt, selector, 0).at("elements").empty();
	}

	// How many items a drop-down list has, its name among them.
	size_t options(test::UiApp& app, const std::string& selector)
	{
		return test::selectOptions(app, selector).size();
	}
}

TEST_CASE("the marker track's controls add markers, activate it and locate, cycle and zoom to markers", "[ui]")
{
	test::UiApp app({900, 560});
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	const auto first = app.call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
	const auto second = app.call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
	const auto list = [&app](uint64_t track) { return app.call("marker.list", {{"track", track}}).at("markers"); };
	REQUIRE(app.waitUntil([&] { return exists(app, control(first, "markerZoom")); }));

	// Add Position Marker at the cursor, Add Cycle Marker at the locators.
	app.call("transport.locate", {{"position", 2 * g_quarterSamples}});
	click(app, control(first, "addPositionMarker"));
	REQUIRE(app.waitUntil([&] { return list(first).size() == 1; }));
	CHECK(list(first)[0].at("position") == 2 * g_quarter);
	app.call("transport.set", {{"left", 4 * g_quarterSamples}, {"right", 8 * g_quarterSamples}});
	click(app, control(first, "addCycleMarker"));
	REQUIRE(app.waitUntil([&] { return list(first).size() == 2; }));
	CHECK(list(first)[1].at("type") == "cycle");
	CHECK(list(first)[1].at("end") == 8 * g_quarter);

	// Shift-click adds one and opens its name.
	app.call("transport.set", {{"left", 12 * g_quarterSamples}, {"right", 16 * g_quarterSamples}});
	click(app, control(first, "addCycleMarker"), {"shift"});
	REQUIRE(app.waitUntil([&] { return list(first).size() == 3; }));
	REQUIRE(app.waitUntil([&] { return exists(app, ".marker-name-field.shown"); }));
	app.ui().text(std::nullopt, "Chorus");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&] { return list(first)[2].at("name") == "Chorus"; }));

	// Activate Track: the second one is active, as the newest marker track.
	CHECK(app.call("project.get").at("activeMarkerTrack") == second);
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.ui()
					   .dom(std::nullopt, control(second, "activateMarkerTrack"), 0)
					   .at("elements")
					   .at(0)
					   .at("classes")
					   .dump()
					   .find("checked") != std::string::npos;
		}));
	click(app, control(first, "activateMarkerTrack"));
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("activeMarkerTrack") == first; }));
	// The Zoom lists have the active marker track's cycle markers (p. 424): the second track's lists the first's two.
	REQUIRE(app.waitUntil([&] { return options(app, control(second, "markerZoom")) == 3; }));
	CHECK(options(app, control(second, "markerCycle")) == 1);

	// Locate: the cursor goes to the marker, which is selected.
	choose(app, control(first, "markerLocate"), 2); // the cycle marker from 2 s
	REQUIRE(app.waitUntil([&] { return app.call("transport.get").at("position") == 4 * g_quarterSamples; }));
	const uint64_t verse = list(first)[1].at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return app.appUi().markerLines()->selection() == std::vector<uint64_t>{verse}; }));

	// Cycle: the locators go to the cycle marker; Zoom: the view shows it.
	app.call("transport.set", {{"left", 0}, {"right", 0}});
	choose(app, control(first, "markerCycle"), 1);
	REQUIRE(app.waitUntil([&] { return app.call("transport.get").at("right") == 8 * g_quarterSamples; }));
	CHECK(app.call("transport.get").at("left") == 4 * g_quarterSamples);
	choose(app, control(first, "markerZoom"), 2);
	REQUIRE(app.waitUntil([&] { return display.view().start == Approx(6.0); }));
	CHECK(display.visibleLength() == Approx(2.0));

	// Delete removes the selected markers.
	app.appUi().markerLines()->setSelection({verse});
	app.ui().key(std::nullopt, "Delete");
	REQUIRE(app.waitUntil([&] { return list(first).size() == 2; }));
}

TEST_CASE("Delete deletes a range selected between markers after a marker was selected, not the marker", "[ui]")
{
	test::UiApp app({900, 560});
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	// A MIDI track with a part from 1.5 to 2 s, and a marker track below it with markers at 1 and 3 s.
	const auto midi = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	app.call("midiPart.add", {{"track", midi}, {"position", 3 * g_quarter}, {"length", g_quarter}});
	const auto track = app.call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
	const auto marker = app.call("marker.add", {{"position", 2 * g_quarter}}).at("marker").at("id").get<uint64_t>();
	app.call("marker.add", {{"position", 6 * g_quarter}});
	const auto list = [&app, track] { return app.call("marker.list", {{"track", track}}).at("markers"); };
	REQUIRE(app.waitUntil(
		[&] { return app.appUi().markerLines()->markers().markers.size() == 2 && display.laneTops().size() == 3; }));
	// A point on the marker track's lane, below the cycle markers' upper border, at seconds.
	const auto on = [&app, &display](double seconds)
	{
		const Json lanes = app.ui().dom(std::nullopt, "event-lanes.events", 0).at("elements").at(0).at("box");
		const ui::TimelineView& view = display.view();
		const std::vector<double>& tops = display.laneTops();
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(lanes.at("x").get<double>() + ((seconds - view.start) / view.scale)),
				static_cast<int>(lanes.at("y").get<double>() + tops[1] + ((tops[2] - tops[1]) * 0.75) - view.top)}};
	};

	// The marker clicked is selected; then a double click with the range tool selects the range between the markers.
	app.ui().click(std::nullopt, on(1.0), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return app.appUi().markerLines()->selection() == std::vector<uint64_t>{marker}; }));
	display.setTool(ui::Tool::RangeSelection);
	app.ui().click(std::nullopt, on(2.0), ui::MouseButton::Left, 2, {});
	REQUIRE(app.waitUntil([&] { return display.range() && display.range()->end == 6 * g_quarterSamples; }));
	REQUIRE(app.waitUntil([&] { return app.appUi().markerLines()->selection().empty(); }));

	// Delete deletes the range with its part: the marker at its start goes too (#1190), the one at its end stays.
	app.ui().key(std::nullopt, "Delete");
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("midiParts").empty(); }));
	const Json left = list();
	REQUIRE(left.size() == 1);
	CHECK(left.at(0).at("positionSamples") == 6 * g_quarterSamples);
}

TEST_CASE("a range dragged in a cycle marker on the marker track's lane and Mod+X leave two cycle markers", "[ui]")
{
	// Reference manual p. 425: select a range in the cycle marker and press Ctrl/Cmd+X.
	test::UiApp app({900, 560});
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	// A marker track with the cycle marker Verse from 1 to 4 s.
	const auto track = app.call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
	app.call("marker.add", {{"type", "cycle"}, {"position", 2 * g_quarter}, {"end", 8 * g_quarter}, {"name", "Verse"}});
	const auto cycles = [&app, track]
	{
		std::vector<std::pair<int64_t, int64_t>> found;
		const Json markers = app.call("marker.list", {{"track", track}}).at("markers");
		for (const Json& marker : markers)
			found.emplace_back(marker.at("position").get<int64_t>(), marker.at("end").get<int64_t>());
		std::sort(found.begin(), found.end());
		return found;
	};
	REQUIRE(app.waitUntil(
		[&] { return app.appUi().markerLines()->markers().markers.size() == 1 && display.laneTops().size() == 2; }));
	// A point on the marker track's lane, below the cycle marker's upper border, at seconds.
	const auto on = [&app, &display](double seconds)
	{
		const Json lanes = app.ui().dom(std::nullopt, "event-lanes.events", 0).at("elements").at(0).at("box");
		const ui::TimelineView& view = display.view();
		const std::vector<double>& tops = display.laneTops();
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(lanes.at("x").get<double>() + ((seconds - view.start) / view.scale)),
				static_cast<int>(lanes.at("y").get<double>() + tops[0] + ((tops[1] - tops[0]) * 0.75) - view.top)}};
	};

	// The range tool's drag from 2 to 3 s in the cycle marker selects that range on the marker track.
	display.setTool(ui::Tool::RangeSelection);
	app.ui().drag(std::nullopt, on(2.0), on(3.0), {});
	REQUIRE(app.waitUntil(
		[&]
		{
			return display.range() && display.range()->start == 4 * g_quarterSamples &&
				display.range()->end == 6 * g_quarterSamples;
		}));
	CHECK(display.range().value_or(ui::RangeSelection{0, 0, std::vector<uint64_t>()}).tracks ==
		std::vector<uint64_t>{track});

	// Mod+X cuts it out of the cycle marker: Verse from 1 to 2 s and a second Verse from 3 to 4 s.
	app.ui().key(std::nullopt, "Mod+X");
	REQUIRE(app.waitUntil([&] { return cycles().size() == 2; }));
	CHECK(cycles() ==
		std::vector<std::pair<int64_t, int64_t>>{{2 * g_quarter, 4 * g_quarter}, {6 * g_quarter, 8 * g_quarter}});
	const Json markers = app.call("marker.list", {{"track", track}}).at("markers");
	CHECK(markers[0].at("name") == "Verse");
	CHECK(markers[1].at("name") == "Verse");
	REQUIRE(app.waitUntil([&] { return app.appUi().markerLines()->markers().markers.size() == 2; }));
}

TEST_CASE("the track list's context menu shows the marker lines of the active marker track, all or none", "[ui]")
{
	test::UiApp app({900, 560});
	app.appUi().showProject();
	const auto track = app.call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return exists(app, control(track, "addPositionMarker")); }));
	const auto setting = [&app] { return app.call("settings.get", {{"key", "ui.markerLines"}}).at("value"); };
	for (const char* mode : {"all", "off", "active"})
	{
		app.ui().click(std::nullopt, at("#track-list listitem[value=\"" + std::to_string(track) + "\"] .track-name"),
			ui::MouseButton::Right, 1, {});
		app.shell().step(milliseconds(0));
		app.ui().move(std::nullopt, at("#marker-lines-submenu"));
		app.shell().step(milliseconds(0));
		click(app, std::string("#marker-lines-") + mode);
		REQUIRE(app.waitUntil([&] { return setting() == mode; }));
	}
}
