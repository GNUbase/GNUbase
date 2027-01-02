// SPDX-License-Identifier: GPL-3.0-or-later
// Editing parts and events in the event display (#85) on the fake window system, following a real engine: selecting,
// moving, copying, resizing and splitting with the mouse, adding parts with a double click, and the edit commands on
// the selection; snapping them (#87). tests/eventedit_tests.cpp checks the event.* commands themselves.
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/commandholds.h"
#include "testutils/fakeui.h"
#include "testutils/moviefiles.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/fonts.h"
#include "ui/keycommands.h"
#include "ui/rmlui.h"
#include "ui/shell.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Input.h>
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
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;
using std::chrono::milliseconds;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;

	ui::Target point(double x, double y)
	{
		return {"", 0, ui::Point{static_cast<int>(x), static_cast<int>(y)}};
	}

	// The event display filling a 1000 by 400 window at a dp ratio of 1, at 0.01 seconds per dp, with an audio event
	// from 2 to 2.5 seconds on a linear audio track (lane 0, 0 to 40 dp down) and a part from 1 to 3 seconds on a
	// MIDI track (lane 1).
	struct Fixture
	{
		Fixture()
		{
			// GNUbase's mouse pointers, as the app has them: a name the window system shows is one of them.
			ui.rmlui.loadCursors(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "cursors");
			ui.shell.eachStep([this] { return binding.update(); });
			step();
			const Json audio = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
			const Json midi = call("track.add", {{"type", "midi"}}).at("track");
			const Json media =
				call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
					.at("media");
			const Json clip = call("clip.add", {{"media", media.at("id")}}).at("clip");
			event = call("audioEvent.add",
				{{"track", audio.at("id")}, {"clip", clip.at("id")}, {"position", 96000}, {"length", 24000}})
						.at("event")
						.at("id")
						.get<uint64_t>();
			part =
				call("midiPart.add", {{"track", midi.at("id")}, {"position", 2 * g_quarter}, {"length", 4 * g_quarter}})
					.at("part")
					.at("id")
					.get<uint64_t>();
			REQUIRE(waitUntil([this] { return lanes("events").size() == 2 && !lanes("events")[1].events.empty(); }));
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

		const std::vector<ui::EventLanes::Lane>& lanes(const std::string& kind) const
		{
			auto* found = dynamic_cast<ui::EventLanes*>(document.QuerySelector("event-lanes." + kind));
			REQUIRE(found != nullptr);
			return found->lanes();
		}

		// A point over the event lanes, x dp from their left and y dp from their top.
		ui::Target at(double x, double y) const
		{
			Rml::Element* lanes = document.QuerySelector("event-lanes.events");
			return point(lanes->GetAbsoluteLeft() + x, lanes->GetAbsoluteTop() + y);
		}

		void click(double x, double y, const std::vector<std::string>& modifiers = {}, int count = 1)
		{
			automation.click(std::nullopt, at(x, y), ui::MouseButton::Left, count, modifiers);
			step();
		}

		void drag(double x, double y, double toX, double toY, const std::vector<std::string>& modifiers = {})
		{
			automation.drag(std::nullopt, at(x, y), at(toX, toY), modifiers);
			step();
		}

		// A drag with Alt, which copies, that Ctrl, pressed once it started, restricts: held at the press too, the two
		// slip the content (#2905).
		void restrictedCopy(double x, double y, double toX, double toY)
		{
			auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
			REQUIRE(clock != nullptr);
			clock->freeze(true);
			automation.press(std::nullopt, at(x, y), ui::MouseButton::Left, {"alt"});
			clock->advance(1.0); // past the drag delay
			automation.move(std::nullopt, at((x + toX) / 2.0, (y + toY) / 2.0), {"ctrl", "alt"});
			automation.move(std::nullopt, at(toX, toY), {"ctrl", "alt"});
			automation.release(std::nullopt, at(toX, toY), ui::MouseButton::Left, {"ctrl", "alt"});
			clock->advance(1.0); // no double click with the next press
			clock->freeze(false);
			step();
		}

		Json parts() { return call("project.get").at("midiParts"); }
		Json audioEvents() { return call("project.get").at("audioEvents"); }
		Json audioParts() { return call("project.get").at("audioParts"); }

		void run(const char* action)
		{
			display.actions().at(action)();
			step();
		}

		engine::Engine engine;
		test::FakeUi ui{{{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 1.0F}}};
		ui::Window& window = ui.shell.open(spec());
		ui::EngineBinding binding{engine, [this] { ui.shell.wake(); }};
		Rml::ElementDocument& document = load();
		ui::ProjectReads reads{binding};
		const ui::StringTable strings{std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json"};
		ui::EventDisplay display{engine, binding, reads, strings, *document.GetElementById("display")};
		ui::Automation automation{ui.shell};
		uint64_t event = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("clicks select events, a drag moves them, Alt and a drag copies them", "[unit]")
{
	Fixture f;
	// A click selects; the selected event shows over the others, and the root names it.
	f.click(150, 60);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	REQUIRE(f.lanes("selected-events")[1].events.size() == 1);
	CHECK(f.lanes("selected-events")[0].events.empty());
	CHECK(f.document.GetElementById("display")->GetAttribute<std::string>("selection", "") == std::to_string(f.part));
	// Ctrl adds to it, a click elsewhere selects nothing.
	f.click(225, 20, {"ctrl"});
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event, f.part});
	f.click(225, 20, {"ctrl"});
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	f.click(700, 60);
	CHECK(f.display.selection().empty());

	// Dragging the part 100 dp to the right moves it a second later: two quarters.
	f.drag(150, 60, 250, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 4 * g_quarter; }));
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});

	// Alt and a drag copies it two seconds later, and selects the copy.
	f.drag(250, 60, 450, 60, {"alt"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 8 * g_quarter);
	CHECK(f.parts()[1].at("shared") == 0);
	REQUIRE(f.waitUntil([&f] { return f.display.selection().size() == 1 && f.display.selection()[0] != f.part; }));

	// With Shift too, a shared copy; a drag down a lane moves it onto the track there.
	f.drag(450, 60, 650, 60, {"alt", "shift"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	CHECK(f.parts()[2].at("shared") != 0);
	const Json midi = f.call("track.add", {{"type", "midi"}}).at("track");
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 3; }));
	f.drag(750, 60, 750, 100);
	REQUIRE(f.waitUntil([&f, &midi] { return f.parts()[2].at("track") == midi.at("id"); }));
	CHECK(f.parts()[2].at("position") == 12 * g_quarter);
}

TEST_CASE("video events are selected, and Select All and Delete edit them with the audio events and MIDI parts "
		  "(#198)",
	"[unit]")
{
	Fixture f;
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const Json media = f.call("media.add", {{"path", avi.u8string()}}).at("media");
	const Json track = f.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track");
	const uint64_t video =
		f.call("videoEvent.add",
			 {{"media", media.at("id")}, {"track", track.at("id")}, {"position", 48000}, {"end", 144000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 3 && f.lanes("events")[2].events.size() == 1; }));

	// A click on the video block selects it; Ctrl adds it to the selection.
	f.click(150, 100);
	CHECK(f.display.selection() == std::vector<uint64_t>{video});
	f.click(225, 20, {"ctrl"});
	CHECK(f.display.selection().size() == 2);
	CHECK(
		std::find(f.display.selection().begin(), f.display.selection().end(), f.event) != f.display.selection().end());
	f.click(700, 100); // an empty spot on the video lane
	CHECK(f.display.selection().empty());

	// Select All takes all three; Delete removes them.
	f.run("edit.selectAll");
	const std::vector<uint64_t> selection = f.display.selection();
	CHECK(selection.size() == 3);
	CHECK(std::find(selection.begin(), selection.end(), f.event) != selection.end());
	CHECK(std::find(selection.begin(), selection.end(), f.part) != selection.end());
	CHECK(std::find(selection.begin(), selection.end(), video) != selection.end());
	f.run("edit.delete");
	REQUIRE(f.waitUntil([&f]
		{ return f.audioEvents().empty() && f.parts().empty() && f.call("project.get").at("videoEvents").empty(); }));
}

TEST_CASE("Invert Phase edits the audio events of a selection that has a video event too (#198)", "[unit]")
{
	Fixture f;
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const Json media = f.call("media.add", {{"path", avi.u8string()}}).at("media");
	const Json track = f.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track");
	const uint64_t video =
		f.call("videoEvent.add",
			 {{"media", media.at("id")}, {"track", track.at("id")}, {"position", 48000}, {"end", 144000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("videoEvents").size() == 1; }));
	f.display.select({f.event, video});
	f.run("audio.invertPhase");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("invertPhase") == true; }));
	const Json project = f.call("project.get");
	REQUIRE(project.at("videoEvents").size() == 1);
	CHECK(project.at("videoEvents")[0].at("id") == video);
	CHECK(project.at("videoEvents")[0].at("offset") == 0);
	CHECK(project.at("videoEvents")[0].at("lock") == false);
}

TEST_CASE("video events move, copy, trim, split and lock in the project window (#198)", "[unit]")
{
	Fixture f;
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100)); // 25 fps: 1920 samples a frame
	const Json media = f.call("media.add", {{"path", avi.u8string()}}).at("media");
	const Json track = f.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track");
	const uint64_t video =
		f.call("videoEvent.add",
			 {{"media", media.at("id")}, {"track", track.at("id")}, {"position", 48000}, {"end", 144000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 3 && f.lanes("events")[2].events.size() == 1; }));
	const auto videoEvent = [&f](uint64_t id) -> Json
	{
		const Json project = f.call("project.get");
		for (const Json& event : project.at("videoEvents"))
			if (event.at("id") == id)
				return event;
		return {};
	};

	// Dragging the video event 100 dp right moves it a second later; Alt and a drag copies it.
	f.drag(150, 100, 250, 100);
	REQUIRE(f.waitUntil(
		[&]
		{
			return videoEvent(video).at("position") == 96000 &&
				f.display.project().at("videoEvents").at(0).at("position") == 96000;
		}));
	CHECK(videoEvent(video).at("end") == 192000);
	CHECK(videoEvent(video).at("offset") == 0);
	f.drag(250, 100, 350, 100, {"alt"});
	REQUIRE(f.waitUntil(
		[&f]
		{
			return f.call("project.get").at("videoEvents").size() == 2 &&
				f.display.project().at("videoEvents").size() == 2 && f.display.selection().size() == 1;
		}));
	const uint64_t copy = f.display.selection()[0];
	CHECK(copy != video);
	CHECK(videoEvent(copy).at("position") == 144000);
	CHECK(videoEvent(copy).at("end") == 240000);
	CHECK(videoEvent(copy).at("offset") == 0);

	// Trimming the copy's start at its lower left corner 0.4 s in hides 10 frames.
	f.drag(302, 112, 342, 112);
	REQUIRE(f.waitUntil(
		[&]
		{
			return videoEvent(copy).at("position") == 163200 &&
				f.display.project().at("videoEvents").at(1).at("position") == 163200;
		}));
	CHECK(videoEvent(copy).at("end") == 240000);
	CHECK(videoEvent(copy).at("offset") == 10);

	// Alt and a click splits the copy at 4.2 s; the right piece starts 20 frames further into the video.
	f.click(420, 110, {"alt"});
	REQUIRE(f.waitUntil(
		[&f]
		{
			return f.call("project.get").at("videoEvents").size() == 3 &&
				f.display.project().at("videoEvents").size() == 3;
		}));
	uint64_t right = 0;
	const Json splitProject = f.call("project.get");
	for (const Json& event : splitProject.at("videoEvents"))
		if (event.at("position") == 201600)
			right = event.at("id").get<uint64_t>();
	REQUIRE(right != 0);
	CHECK(videoEvent(right).at("end") == 240000);
	CHECK(videoEvent(right).at("offset") == 30);
	CHECK(videoEvent(copy).at("end") == 201600);

	// The left piece is still selected; Delete removes it. Locking and unlocking the right piece works.
	f.run("edit.delete");
	REQUIRE(f.waitUntil(
		[&f]
		{
			return f.call("project.get").at("videoEvents").size() == 2 &&
				f.display.project().at("videoEvents").size() == 2;
		}));
	CHECK(!videoEvent(copy).is_object());
	f.click(460, 110);
	CHECK(f.display.selection() == std::vector<uint64_t>{right});
	f.run("edit.lock");
	REQUIRE(f.waitUntil(
		[&] { return videoEvent(right).at("lock") == true && f.display.project().at("videoEvents").size() == 2; }));
	f.run("edit.unlock");
	REQUIRE(f.waitUntil([&] { return videoEvent(right).at("lock") == false; }));
}

TEST_CASE("the comp tool moves a split of video events, and video events don't come to the front (#3371)", "[unit]")
{
	Fixture f;
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100)); // 25 fps: 1920 samples a frame
	const Json media = f.call("media.add", {{"path", avi.u8string()}}).at("media");
	const Json track = f.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track");
	const Json video =
		f.call("videoEvent.add",
			 {{"media", media.at("id")}, {"track", track.at("id")}, {"position", 48000}, {"end", 144000}})
			.at("event");
	f.call("event.split", {{"events", {video.at("id")}}, {"positions", {96000}}});
	// The video events' start, end and offset, in order.
	using Spans = std::vector<std::array<int64_t, 3>>;
	const auto spans = [](const Json& project)
	{
		Spans found;
		for (const Json& event : project.at("videoEvents"))
			found.push_back({event.at("position").get<int64_t>(), event.at("end").get<int64_t>(),
				event.at("offset").get<int64_t>()});
		std::sort(found.begin(), found.end());
		return found;
	};
	const auto settled = [&](const Spans& expected)
	{
		return f.waitUntil(
			[&] { return spans(f.call("project.get")) == expected && spans(f.display.project()) == expected; });
	};
	REQUIRE(settled({{48000, 96000, 0}, {96000, 144000, 25}}));
	f.display.setTool(ui::Tool::Comp);

	// A click on one edits nothing; a drag of the split moves it, in the one undo step since.
	const size_t steps = f.call("history.get").at("steps").size();
	f.click(150, 100);
	f.drag(202, 100, 242, 100);
	REQUIRE(settled({{48000, 115200, 0}, {115200, 144000, 35}}));
	CHECK(f.call("history.get").at("steps").size() == steps + 1);
	f.call("history.undo");
	REQUIRE(settled({{48000, 96000, 0}, {96000, 144000, 25}}));

	// Overlapping ones have no handle that opens To Front.
	f.call(
		"videoEvent.add", {{"media", media.at("id")}, {"track", track.at("id")}, {"position", 48000}, {"end", 96000}});
	REQUIRE(settled({{48000, 96000, 0}, {48000, 96000, 0}, {96000, 144000, 25}}));
	f.display.setTool(ui::Tool::ObjectSelection);
	const Rml::Element* area = f.document.QuerySelector(".event-area");
	for (const double y : {114.0, 117.0, 119.0})
	{
		f.automation.move(std::nullopt, f.at(150, y), {});
		f.step();
		CHECK(area->GetAttribute<std::string>("pointer", "") != "repeat");
	}
}

TEST_CASE("range commands in the project window take video events along (#198)", "[unit]")
{
	Fixture f;
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const Json media = f.call("media.add", {{"path", avi.u8string()}}).at("media");
	const Json track = f.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track");
	const uint64_t videoTrack = track.at("id").get<uint64_t>();
	const uint64_t video =
		f.call("videoEvent.add",
			 {{"media", media.at("id")}, {"track", videoTrack}, {"position", 144000}, {"end", 192000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 3 && f.lanes("events")[2].events.size() == 1; }));
	const auto eventJson = [&f](uint64_t id) -> Json
	{
		const Json project = f.call("project.get");
		for (const Json& event : project.at("videoEvents"))
			if (event.at("id") == id)
				return event;
		return {};
	};

	// Insert Silence from 2 to 3 s moves the video event at 3 s later by a second.
	f.display.setRange(ui::RangeSelection{96000, 144000, {videoTrack}});
	f.run("edit.insertSilence");
	REQUIRE(f.waitUntil([&] { return eventJson(video).at("position") == 192000; }));
	CHECK(eventJson(video).at("end") == 240000);

	// Copy the video event and paste it from 2 to 3 s.
	f.display.setRange(ui::RangeSelection{192000, 240000, {videoTrack}});
	f.run("edit.copy");
	REQUIRE(f.waitUntil([&f] { return f.call("project.get").at("videoEvents").size() == 1; }));
	f.display.setRange(ui::RangeSelection{96000, 144000, {videoTrack}});
	f.run("edit.paste");
	REQUIRE(f.waitUntil([&f] { return f.call("project.get").at("videoEvents").size() == 2; }));
	uint64_t pasted = 0;
	const Json pastedProject = f.call("project.get");
	for (const Json& event : pastedProject.at("videoEvents"))
		if (event.at("position") == 96000)
			pasted = event.at("id").get<uint64_t>();
	REQUIRE(pasted != 0);
	CHECK(eventJson(pasted).at("end") == 144000);
	CHECK(eventJson(pasted).at("offset") == 0);

	// Delete Time over the pasted event removes it and moves the one after back by a second.
	f.display.setRange(ui::RangeSelection{96000, 144000, {videoTrack}});
	f.run("edit.deleteTime");
	REQUIRE(f.waitUntil([&f] { return f.call("project.get").at("videoEvents").size() == 1; }));
	CHECK(!eventJson(pasted).is_object());
	CHECK(eventJson(video).at("position") == 144000);
	CHECK(eventJson(video).at("end") == 192000);
}

TEST_CASE("nudging and moving to the cursor stop the selection at the project start", "[unit]")
{
	Fixture f;
	const auto steps = [&] { return f.call("history.get").at("steps").size(); };
	SECTION("a musical nudge is limited in ticks")
	{
		f.call("snap.set", {{"grid", "bar"}});
		REQUIRE(f.waitUntil([&] { return f.display.snap().grid() == engine::GridType::Bar; }));
		f.display.select({f.part});
		const size_t before = steps();
		f.run("edit.nudgeLeft");
		REQUIRE(f.waitUntil([&] { return f.parts()[0].at("position") == 0; }));
		CHECK(steps() == before + 1);
		f.call("history.undo");
		CHECK(f.parts()[0].at("position") == 2 * g_quarter);
	}
	SECTION("a linear nudge is limited in samples")
	{
		f.call("snap.set", {{"grid", "bar"}});
		f.call("audioEvent.set", {{"event", f.event}, {"position", 12000}});
		REQUIRE(f.waitUntil(
			[&]
			{
				return f.display.project().at("audioEvents")[0].at("position") == 12000 &&
					f.display.snap().grid() == engine::GridType::Bar;
			}));
		f.display.select({f.event});
		const size_t before = steps();
		f.run("edit.nudgeLeft");
		REQUIRE(f.waitUntil([&] { return f.audioEvents()[0].at("position") == 0; }));
		CHECK(steps() == before + 1);
	}
	SECTION("moving the end to an earlier cursor keeps the event at zero")
	{
		f.call("transport.locate", {{"position", 4800}});
		REQUIRE(f.waitUntil([&] { return f.display.cursor() == 0.1; }));
		f.display.select({f.event});
		const size_t before = steps();
		f.run("edit.moveEndToCursor");
		REQUIRE(f.waitUntil([&] { return f.audioEvents()[0].at("position") == 0; }));
		CHECK(f.audioEvents()[0].at("length") == 24000);
		CHECK(steps() == before + 1);
	}
}

// The nudge commands take the nudge grid's step, and the mouse keeps the snap grid's (#2206, reference manual pp. 62,
// 258, 267).
TEST_CASE("the nudge commands move and resize by the nudge grid, while the mouse keeps the snap grid", "[unit]")
{
	Fixture f;
	f.call("snap.set", {{"on", true}, {"grid", "bar"}});
	f.call("nudge.set", {{"linkToGrid", false}, {"format", "barsBeats"}, {"grid", "beat"}});
	REQUIRE(f.waitUntil(
		[&]
		{
			return f.display.nudge().source == engine::NudgeGridSource::Own && f.display.snap().on &&
				f.display.snap().grid() == engine::GridType::Bar;
		}));

	// The mouse keeps the snap grid: a drag of the part, which starts at 2 quarters, a tenth of a second to the right
	// lands on the bar after it, not on a beat.
	f.drag(150, 60, 160, 60);
	REQUIRE(f.waitUntil([&] { return f.parts()[0].at("position") == 4 * g_quarter; }));
	CHECK(f.parts()[0].at("length") == 4 * g_quarter);

	// The nudge commands take the nudge grid, a beat, moving and resizing alike.
	f.display.select({f.part});
	f.run("edit.nudgeRight");
	REQUIRE(f.waitUntil([&] { return f.parts()[0].at("position") == 5 * g_quarter; }));
	f.run("edit.nudgeEndRight");
	REQUIRE(f.waitUntil([&] { return f.parts()[0].at("length") == 5 * g_quarter; }));

	// Linked to the primary time format, the nudges take the step of the format that the project setup sets: a second.
	f.call("project.set", {{"timeFormat", "seconds"}});
	f.call("nudge.set", {{"linkToPrimaryTimeFormat", true}, {"format", "seconds"}, {"grid", "1000ms"}});
	REQUIRE(f.waitUntil([&] { return f.display.nudge().source == engine::NudgeGridSource::PrimaryTimeFormat; }));
	f.run("edit.nudgeRight");
	REQUIRE(f.waitUntil([&] { return f.parts()[0].at("position") == 7 * g_quarter; }));
}

TEST_CASE("mixed selections keep musical nudge steps across tempo changes", "[unit]")
{
	Fixture f;
	f.call("project.set", {{"tempoTrackActive", true}});
	f.call("tempo.add", {{"position", 4 * g_quarter}, {"bpm", 60.0}});
	f.call("audioEvent.set", {{"event", f.event}, {"position", 24000}});
	f.call("midiPart.set", {{"part", f.part}, {"position", 8 * g_quarter}});
	f.call("snap.set", {{"grid", "bar"}});
	REQUIRE(f.waitUntil(
		[&]
		{
			const Json& project = f.display.project();
			return project.at("tempo").size() == 2 && project.at("audioEvents")[0].at("position") == 24000 &&
				project.at("midiParts")[0].at("position") == 8 * g_quarter &&
				f.display.snap().grid() == engine::GridType::Bar;
		}));
	f.display.select({f.event, f.part});
	const Json before = f.call("project.get");
	const size_t steps = f.call("history.get").at("steps").size();
	SECTION("a right nudge moves every event by a full bar in ticks")
	{
		f.run("edit.nudgeRight");
		REQUIRE(f.waitUntil([&] { return f.parts()[0].at("position") != 8 * g_quarter; }));
		CHECK(f.parts()[0].at("position") == 12 * g_quarter);
		CHECK(f.audioEvents()[0].at("position") == 144000);
	}
	SECTION("a left nudge clamps the tick step at the earliest event")
	{
		f.run("edit.nudgeLeft");
		REQUIRE(f.waitUntil([&] { return f.parts()[0].at("position") != 8 * g_quarter; }));
		CHECK(f.parts()[0].at("position") == 7 * g_quarter);
		CHECK(f.audioEvents()[0].at("position") == 0);
	}
	CHECK(f.call("history.get").at("steps").size() == steps + 1);
	f.call("history.undo");
	CHECK(f.call("project.get") == before);
}

TEST_CASE("clamped musical previews apply the same tick offset across tempo changes", "[unit]")
{
	Fixture f;
	f.call("project.set", {{"tempoTrackActive", true}});
	f.call("tempo.add", {{"position", 4 * g_quarter}, {"bpm", 60.0}});
	const auto later =
		f.call("midiPart.add",
			 {{"track", f.parts()[0].at("track")}, {"position", 8 * g_quarter}, {"length", 4 * g_quarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	f.call("snap.set", {{"on", true}, {"type", "grid"}, {"grid", "bar"}});
	REQUIRE(f.waitUntil(
		[&]
		{
			return f.lanes("events")[1].events.size() == 2 && f.lanes("events")[1].events[1].start == 6.0 &&
				f.display.snap().on;
		}));
	f.display.select({f.part, later});
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	f.automation.press(std::nullopt, f.at(650, 60), ui::MouseButton::Left);
	clock->advance(1.0);
	f.automation.move(std::nullopt, f.at(50, 60));
	f.step();
	const auto& preview = f.lanes("selected-events")[1].events;
	REQUIRE(preview.size() == 2);
	CHECK(preview[0].start == 0.0);
	CHECK(preview[0].length == 2.0);
	CHECK(preview[1].start == 4.0);
	CHECK(preview[1].length == 4.0);
	f.automation.release(std::nullopt, f.at(50, 60), ui::MouseButton::Left);
	REQUIRE(
		f.waitUntil([&] { return f.parts()[0].at("position") == 0 && f.parts()[1].at("position") == 6 * g_quarter; }));
}

TEST_CASE("a drag at an edge resizes, Alt and a click splits, a double click adds a part", "[unit]")
{
	Fixture f;
	// The part's lower left corner half a second earlier: it starts a quarter sooner.
	f.drag(102, 75, 52, 75);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == g_quarter; }));
	CHECK(f.parts()[0].at("length") == 5 * g_quarter);
	// The audio event's lower right corner 20 dp further: a fifth of a second longer.
	f.drag(248, 35, 268, 35);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("length") == 24000 + 9600; }));

	// Alt and a click at 2 seconds splits the part there.
	f.click(200, 60, {"alt"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 4 * g_quarter);

	// A double click on an empty MIDI lane at 7 seconds adds the bar from 6 to 8 seconds, and selects it.
	f.click(700, 60, {}, 2);
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	CHECK(f.parts()[2].at("position") == 12 * g_quarter);
	CHECK(f.parts()[2].at("length") == 4 * g_quarter);
	REQUIRE(f.waitUntil(
		[&f] { return f.display.selection() == std::vector<uint64_t>{f.parts()[2].at("id").get<uint64_t>()}; }));
	// Between the locators, a part from one to the other; on an audio track only there, an audio part (#471).
	f.call("transport.set", {{"left", 408000}, {"right", 456000}}); // 8.5 to 9.5 seconds
	f.step();
	f.click(900, 60, {}, 2);
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 4; }));
	CHECK(f.parts()[3].at("position") == 17 * g_quarter);
	CHECK(f.parts()[3].at("length") == 2 * g_quarter);
	f.click(700, 20, {}, 2);
	f.step();
	CHECK(f.audioParts().empty());
	f.click(900, 20, {}, 2);
	REQUIRE(f.waitUntil([&f] { return f.audioParts().size() == 1; }));
	CHECK(f.audioParts()[0].at("position") == 408000);
	CHECK(f.audioParts()[0].at("length") == 48000);
	REQUIRE(f.waitUntil(
		[&f] { return f.display.selection() == std::vector<uint64_t>{f.audioParts()[0].at("id").get<uint64_t>()}; }));
	CHECK(f.audioEvents().size() == 1);
	CHECK(f.parts().size() == 4);
}

TEST_CASE(
	"the object selection tool resizes only at an event's lower corners, not the middle of its right edge", "[unit]")
{
	Fixture f;
	const Rml::Element* area = f.document.QuerySelector(".event-area");
	const auto pointerAt = [&f, area](double x, double y)
	{
		f.automation.move(std::nullopt, f.at(x, y));
		f.step();
		return area->GetAttribute<std::string>("pointer", "");
	};
	// The MIDI part from 1 to 3 seconds (100 to 300 dp) on its lane from 40 to 80 dp: the middle of its right border,
	// above the lower corner, isn't a resize edge; a press there acts on the part's middle.
	CHECK(pointerAt(298, 55) == "objectSelection");
	f.drag(298, 55, 348, 55);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 3 * g_quarter; }));
	CHECK(f.parts()[0].at("length") == 4 * g_quarter);
	// At its lower right corner the pointer resizes, and a drag makes it longer instead of moving it.
	CHECK(pointerAt(348, 75) == "resize");
	f.drag(348, 75, 398, 75);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("length") == 5 * g_quarter; }));
	CHECK(f.parts()[0].at("position") == 3 * g_quarter);
}

TEST_CASE("on a track whose Event Type is Pattern Event, a double click adds a pattern event", "[unit]")
{
	// Reference manual pp. 251, 934 (#1122): the track's first pattern, a new one when it has none.
	Fixture f;
	f.call("track.set", {{"track", f.parts()[0].at("track")}, {"eventType", "pattern"}});
	f.step();
	f.click(700, 60, {}, 2);
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 12 * g_quarter);
	CHECK(f.parts()[1].at("pattern") != 0);
	CHECK(f.parts()[0].at("pattern") == 0);
}

namespace
{
	// Whether the display draws the audio event (lane 0) from start to end seconds, playing its clip from offset: its
	// box among the events and the selected events, its waveform, its fade in from its start, its fade out up to its
	// end and its volume line.
	bool drawsAudioEvent(Fixture& f, double start, double end, int64_t offset)
	{
		const auto near = [](double a, double b) { return std::abs(a - b) < 1e-6; };
		const auto boxed = [&f, &near, start, end](const char* kind)
		{
			const std::vector<ui::EventLanes::Lane>& lanes = f.lanes(kind);
			return !lanes.empty() && lanes[0].events.size() == 1 && near(lanes[0].events[0].start, start) &&
				near(lanes[0].events[0].end(), end);
		};
		Rml::ElementList waves;
		f.document.QuerySelectorAll(waves, ".waveforms waveform");
		const auto* wave = waves.size() == 1 ? dynamic_cast<ui::Waveform*>(waves[0]) : nullptr;
		const auto* fadeLines = dynamic_cast<ui::FadeLines*>(f.document.QuerySelector("fade-lines"));
		if (!boxed("events") || !boxed("selected-events") || wave == nullptr || fadeLines == nullptr ||
			fadeLines->lanes().empty())
			return false;
		const ui::FadeLines::Lane& lane = fadeLines->lanes()[0];
		const bool fadesIn = std::any_of(lane.fades.begin(), lane.fades.end(),
			[&near, start](const ui::FadeLine& fade) { return fade.in && near(fade.start, start); });
		const bool fadesOut = std::any_of(lane.fades.begin(), lane.fades.end(),
			[&near, end](const ui::FadeLine& fade) { return !fade.in && near(fade.start + fade.length, end); });
		return near(wave->span().start, start) && near(wave->span().end(), end) && fadesIn && fadesOut &&
			lane.volumes.size() == 1 && near(lane.volumes[0].start, start) && near(lane.volumes[0].end, end) &&
			lane.volumes[0].offset == offset;
	}
}

TEST_CASE("a drag of an event's edge shows the size the release gives it at every step, Escape cancels it", "[unit]")
{
	Fixture f;
	Rml::Context& context = f.window.context();
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	REQUIRE(lanes != nullptr);
	const auto move = [&context, lanes](double x, double y)
	{
		context.ProcessMouseMove(
			static_cast<int>(lanes->GetAbsoluteLeft() + x), static_cast<int>(lanes->GetAbsoluteTop() + y), 0);
	};
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true); // RmlUi's time stands still but for advance()
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	const auto press = [&context, &move, clock](double x, double y)
	{
		clock->advance(1.0); // no double click with the press before
		move(x, y);
		context.ProcessMouseButtonDown(0, 0);
	};
	// The audio event (2 to 2.5 seconds) with fades and a volume, so that its fades and volume line show.
	f.call(
		"audioEvent.setFades", {{"event", f.event}, {"fadeIn", {{"length", 2400}}}, {"fadeOut", {{"length", 4800}}}});
	f.call("audioEvent.set", {{"event", f.event}, {"volume", -6.0}});
	f.display.select({f.event});
	REQUIRE(f.waitUntil([&f] { return drawsAudioEvent(f, 2.0, 2.5, 0); }));
	// After a release: the display has the project as the engine has it, and no preview is on its way.
	const auto settled = [&f]
	{
		return f.waitUntil(
			[&f]
			{
				return f.binding.waiting("event.previewResize") == 0 && f.binding.waiting("project.get") == 0 &&
					f.display.project().at("audioEvents") == f.audioEvents() &&
					f.display.project().at("midiParts") == f.parts();
			});
	};

	// Its end, low in the lane where no fade handle is, in steps without letting go: each one shows the new end at
	// once, its fade out and volume line with it.
	press(248, 35);
	for (const double x : {268.0, 300.0, 210.0, 278.0})
	{
		move(x, 35);
		f.step();
		INFO("end at " << x);
		REQUIRE(f.waitUntil([&f, x] { return drawsAudioEvent(f, 2.0, (x + 2.0) / 100.0, 0); }));
	}
	CHECK(f.audioEvents()[0].at("length") == 24000); // nothing changed yet
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("length") == 38400; })); // to 2.8 seconds
	CHECK(f.audioEvents()[0].at("position") == 96000);
	CHECK(drawsAudioEvent(f, 2.0, 2.8, 0));
	REQUIRE(settled());
	CHECK(drawsAudioEvent(f, 2.0, 2.8, 0));
	const auto steps = [&f] { return f.call("history.get").at("steps").size(); };
	const size_t resized = steps();

	// Its start: later reveals less of the clip, earlier stops at the clip's start, where the event starts already,
	// as the release would.
	press(202, 35);
	move(222, 35);
	f.step();
	REQUIRE(f.waitUntil([&f] { return drawsAudioEvent(f, 2.2, 2.8, 9600); }));
	move(150, 35);
	f.step();
	REQUIRE(f.waitUntil([&f] { return drawsAudioEvent(f, 2.0, 2.8, 0); }));
	move(212, 35);
	f.step();
	REQUIRE(f.waitUntil([&f] { return drawsAudioEvent(f, 2.1, 2.8, 4800); }));
	// Escape cancels the drag: the event shows its size again, and the release changes nothing.
	f.automation.key(std::nullopt, "Escape");
	REQUIRE(f.waitUntil([&f] { return drawsAudioEvent(f, 2.0, 2.8, 0); }));
	move(230, 35);
	REQUIRE(settled());
	CHECK(drawsAudioEvent(f, 2.0, 2.8, 0));
	context.ProcessMouseButtonUp(0, 0);
	REQUIRE(settled());
	CHECK(steps() == resized);
	CHECK(f.audioEvents()[0].at("position") == 96000);
	CHECK(f.audioEvents()[0].at("offset") == 0);

	// Sizing moves contents: the clip moves with the start, earlier as well.
	f.display.setSizing(ui::SizingMode::MoveContents);
	press(202, 35);
	move(232, 35);
	f.step();
	REQUIRE(f.waitUntil([&f] { return drawsAudioEvent(f, 2.3, 2.8, 0); }));
	move(152, 35);
	f.step();
	REQUIRE(f.waitUntil([&f] { return drawsAudioEvent(f, 1.5, 2.8, 0); }));
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("position") == 72000; }));
	CHECK(f.audioEvents()[0].at("length") == 62400);
	CHECK(f.audioEvents()[0].at("offset") == 0);
	CHECK(steps() == resized + 1);
	REQUIRE(settled());
	// Its end (2.8 seconds) with the contents: earlier, the clip moves with it; later, it stops where the clip's start
	// reaches the event's.
	struct Step
	{
		double x = 0.0;
		double end = 0.0;
		int64_t offset = 0;
	};
	press(278, 35);
	for (const Step& step :
		{Step{258.0, 2.6, 9600}, Step{298.0, 2.8, 0}, Step{238.0, 2.4, 19200}, Step{258.0, 2.6, 9600}})
	{
		move(step.x, 35);
		f.step();
		INFO("end at " << step.x);
		REQUIRE(f.waitUntil([&f, &step] { return drawsAudioEvent(f, 1.5, step.end, step.offset); }));
	}
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("length") == 52800; })); // 1.5 to 2.6 seconds
	CHECK(f.audioEvents()[0].at("position") == 72000);
	CHECK(f.audioEvents()[0].at("offset") == 9600);
	REQUIRE(settled());
	CHECK(drawsAudioEvent(f, 1.5, 2.6, 9600));
	f.call("history.undo");
	REQUIRE(settled());
	REQUIRE(drawsAudioEvent(f, 1.5, 2.8, 0));
	// With time stretch (#2872) the same section plays to the new end, also where normal sizing would stop.
	f.display.setSizing(ui::SizingMode::TimeStretch);
	press(278, 35);
	move(408, 35);
	f.step();
	REQUIRE(f.waitUntil([&f] { return drawsAudioEvent(f, 1.5, 4.1, 0); }));
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].value("playedLength", 0) == 124800; }));
	CHECK(f.audioEvents()[0].at("length") == 62400);
	REQUIRE(settled());
	CHECK(drawsAudioEvent(f, 1.5, 4.1, 0));
	f.call("history.undo");
	REQUIRE(settled());
	REQUIRE(drawsAudioEvent(f, 1.5, 2.8, 0));
	f.display.setSizing(ui::SizingMode::Normal);

	// Snapped to beats, the end (1.5 to 2.8 seconds) at 3.03 seconds goes to 3; Ctrl (Disable Snapping) pressed and
	// released without moving the mouse unsnaps and snaps it again.
	f.call("snap.set", {{"on", true}, {"grid", "beat"}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().on; }));
	press(278, 35);
	move(301, 35);
	f.step();
	REQUIRE(f.waitUntil([&f] { return drawsAudioEvent(f, 1.5, 3.0, 0); }));
	context.ProcessKeyDown(Rml::Input::KI_LCONTROL, Rml::Input::KM_CTRL);
	f.step();
	REQUIRE(f.waitUntil([&f] { return drawsAudioEvent(f, 1.5, 3.03, 0); }));
	// The event changes meanwhile (another client moves it half a second later): the preview follows, the edge as
	// far from where it was as the drag went.
	f.call("event.move", {{"events", {f.event}}, {"delta", 24000}});
	REQUIRE(f.waitUntil([&f] { return drawsAudioEvent(f, 2.0, 3.53, 0); }));
	context.ProcessKeyUp(Rml::Input::KI_LCONTROL, 0);
	f.step();
	REQUIRE(f.waitUntil([&f] { return drawsAudioEvent(f, 2.0, 3.5, 0); }));
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("length") == 72000; })); // 2 to 3.5 seconds
	CHECK(f.audioEvents()[0].at("position") == 96000);
	REQUIRE(settled());
	CHECK(drawsAudioEvent(f, 2.0, 3.5, 0));
	f.call("snap.set", {{"on", false}});
	REQUIRE(f.waitUntil([&f] { return !f.display.snap().on; }));

	// A locked event: the preview fails as the release does, and the event stays as it is.
	f.call("event.set", {{"events", {f.event}}, {"lock", true}});
	REQUIRE(settled());
	press(348, 35);
	move(368, 35);
	REQUIRE(settled());
	CHECK(drawsAudioEvent(f, 2.0, 3.5, 0));
	context.ProcessMouseButtonUp(0, 0);
	REQUIRE(settled());
	CHECK(f.audioEvents()[0].at("length") == 72000);
	CHECK(drawsAudioEvent(f, 2.0, 3.5, 0));

	// Two events selected, the audio event (2 to 3.5 seconds) and the MIDI part (1 to 3 seconds) on its musical track:
	// a drag of the part's end moves both ends as far, at every step.
	f.call("event.set", {{"events", {f.event}}, {"lock", false}});
	REQUIRE(settled());
	f.display.select({f.event, f.part});
	const auto partEnd = [&f](const char* kind) { return f.lanes(kind)[1].events.at(0).end(); };
	const auto bothEnds = [&f, &partEnd](double end, double audioEnd)
	{
		return std::abs(partEnd("selected-events") - end) < 1e-6 && std::abs(partEnd("events") - end) < 1e-6 &&
			drawsAudioEvent(f, 2.0, audioEnd, 0);
	};
	press(298, 75);
	for (const double x : {318.0, 368.0, 348.0})
	{
		move(x, 75);
		f.step();
		INFO("part's end at " << x);
		const double shift = (x - 298.0) / 100.0;
		REQUIRE(f.waitUntil([&bothEnds, shift] { return bothEnds(3.0 + shift, 3.5 + shift); }));
	}
	context.ProcessMouseButtonUp(0, 0);
	// Pressed again at once, before the display has the project with the resize: the drag starts from the ends the
	// release left, and the release's answer doesn't take the new drag's preview away.
	press(348, 75);
	CHECK(std::abs(partEnd("events") - 3.5) < 1e-6);
	move(368, 75);
	f.step();
	REQUIRE(f.waitUntil([&bothEnds] { return bothEnds(3.7, 4.2); }));
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("length") == 5 * g_quarter; })); // the first release's
	CHECK(f.audioEvents()[0].at("length") == 96000);
	REQUIRE(settled());
	CHECK(bothEnds(3.7, 4.2));
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("length") == (27 * g_quarter) / 5; })); // 1 to 3.7 seconds
	CHECK(f.audioEvents()[0].at("length") == 105600);                                         // 2 to 4.2 seconds
	REQUIRE(settled());
	CHECK(bothEnds(3.7, 4.2));
}

namespace
{
	// The end of the event drawn on the first lane from start seconds, or -1.
	double drawnEnd(Fixture& f, double start)
	{
		for (const auto& shown : f.lanes("events")[0].events)
			if (std::abs(shown.start - start) < 1e-6)
				return shown.end();
		return -1.0;
	}

	// Whether the display has the project as the engine has it, and no preview or project is on its way.
	bool resizeSettled(Fixture& f)
	{
		return f.binding.waiting("event.previewResize") == 0 && f.binding.waiting("project.get") == 0 &&
			f.display.project().at("audioEvents") == f.audioEvents();
	}
}

// Escape cancels a drag of edges and does nothing else then: the key commands don't get it, as they do otherwise
// (#799).
TEST_CASE("Escape during a drag of an event's edge doesn't reach the key commands", "[unit]")
{
	Fixture f;
	ui::KeyCommands keys(f.engine, f.binding);
	int escaped = 0;
	keys.add(
		{"test.escape", "Counts its runs.", [&escaped](ui::Window& /*window*/, Rml::Element* /*zone*/) { ++escaped; }});
	keys.bind({"Escape", "test.escape"});
	// As the app hands the keys that nothing in the window used to the key commands.
	f.ui.shell.onUnusedKey([&keys](ui::Window& window, const ui::KeyPress& pressed) { keys.press(window, pressed); });
	const std::shared_ptr<void> unhook(nullptr, [&f](void*) { f.ui.shell.onUnusedKey({}); });
	f.display.select({f.event});
	f.automation.press(std::nullopt, f.at(248, 35), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(268, 35));
	REQUIRE(f.waitUntil([&f] { return std::abs(drawnEnd(f, 2.0) - 2.7) < 1e-6; }));
	f.automation.key(std::nullopt, "Escape");
	CHECK(escaped == 0);
	REQUIRE(f.waitUntil([&f] { return std::abs(drawnEnd(f, 2.0) - 2.5) < 1e-6; }));
	f.automation.release(std::nullopt, f.at(268, 35), ui::MouseButton::Left);
	f.automation.key(std::nullopt, "Escape");
	CHECK(escaped == 1);
}

namespace
{
	// The text of the info tip's row of a kind ("start", "end" or "length"), empty while the tip doesn't show.
	std::string dragInfo(Fixture& f, const std::string& row)
	{
		Rml::Element* tip = f.document.QuerySelector(".event-display .drag-info");
		REQUIRE(tip != nullptr);
		const Rml::Element* element = tip->QuerySelector("." + row);
		if (!tip->IsClassSet("shown") || element == nullptr)
			return {};
		std::string text; // without the markup around the values
		bool markup = false;
		for (const char c : element->GetInnerRML())
		{
			if (c == '<' || c == '>')
				markup = c == '<';
			else if (!markup)
				text += c;
		}
		return text;
	}
}

// The info tip during drags of events (#799, reference manual pp. 69, 256, 265): the pressed event's new start, end and
// length in the ruler's time format while it is moved or resized, gone with the release or Escape.
TEST_CASE("an info tip shows a dragged event's new start, end and length until the drag ends", "[unit]")
{
	Fixture f;
	ui::KeyCommands keys(f.engine, f.binding);
	int escaped = 0;
	keys.add(
		{"test.escape", "Counts its runs.", [&escaped](ui::Window& /*window*/, Rml::Element* /*zone*/) { ++escaped; }});
	keys.bind({"Escape", "test.escape"});
	f.ui.shell.onUnusedKey([&keys](ui::Window& window, const ui::KeyPress& pressed) { keys.press(window, pressed); });
	const std::shared_ptr<void> unhook(nullptr, [&f](void*) { f.ui.shell.onUnusedKey({}); });
	Rml::Context& context = f.window.context();
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	REQUIRE(lanes != nullptr);
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true); // RmlUi's time stands still but for advance()
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	const auto move = [&context, lanes](double x, double y)
	{
		context.ProcessMouseMove(
			static_cast<int>(lanes->GetAbsoluteLeft() + x), static_cast<int>(lanes->GetAbsoluteTop() + y), 0);
	};
	const auto press = [&context, &move, clock](double x, double y)
	{
		clock->advance(1.0); // no double click with the press before, and past the drag delay
		move(x, y);
		context.ProcessMouseButtonDown(0, 0);
	};
	CHECK(dragInfo(f, "start").empty());

	SECTION("moving the part, in bars and beats")
	{
		f.display.select({f.part});
		// Pressed and held past the drag delay: no tip until the part moves.
		press(150, 60);
		f.step();
		CHECK(dragInfo(f, "start").empty());
		clock->advance(0.5);
		move(250, 60); // a second later: from 1 to 3 seconds to 2 to 4, bar 2 to bar 3
		f.step();
		CHECK(dragInfo(f, "start") == "Start: 0002.01.01.000");
		CHECK(dragInfo(f, "end") == "End: 0003.01.01.000");
		CHECK(dragInfo(f, "length") == "Length: 0001.00.00.000");
		// At the mouse, on the side of it with room: below and right of it in the upper left of the lanes, above and
		// left of it in the lower right.
		Rml::Element* tip = f.document.QuerySelector(".event-display .drag-info");
		REQUIRE(tip != nullptr);
		const auto left = [tip, lanes] { return tip->GetAbsoluteLeft() - lanes->GetAbsoluteLeft(); };
		const auto top = [tip, lanes] { return tip->GetAbsoluteTop() - lanes->GetAbsoluteTop(); };
		CHECK(left() > 250.0F);
		CHECK(top() > 60.0F);
		const float lanesBottom = lanes->GetBox().GetSize().y;
		REQUIRE(lanesBottom > 300.0F);
		move(750, 300);
		f.step();
		CHECK(left() + tip->GetOffsetWidth() < 750.0F);
		CHECK(left() > 0.0F);
		CHECK(top() + tip->GetOffsetHeight() < 300.0F);
		move(200, 60); // half a second later than it is: two beats
		f.step();
		CHECK(dragInfo(f, "start") == "Start: 0001.04.01.000");
		CHECK(dragInfo(f, "end") == "End: 0002.04.01.000");
		CHECK(dragInfo(f, "length") == "Length: 0001.00.00.000");

		SECTION("the release moves it, and the tip goes")
		{
			context.ProcessMouseButtonUp(0, 0);
			f.step();
			CHECK(dragInfo(f, "start").empty());
			REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 3 * g_quarter; }));
		}
		SECTION("Escape cancels the move, and the tip goes")
		{
			f.automation.key(std::nullopt, "Escape");
			CHECK(escaped == 0); // the key commands don't get it
			CHECK(dragInfo(f, "start").empty());
			CHECK(std::abs(f.lanes("selected-events")[1].events.at(0).start - 1.0) < 1e-9); // shown where it is
			context.ProcessMouseButtonUp(0, 0);
			f.step();
			f.run("edit.mute"); // after the move, if the release had sent one
			REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("mute") == true; }));
			CHECK(f.parts()[0].at("position") == 2 * g_quarter);
			f.automation.key(std::nullopt, "Escape"); // no drag: the key commands get it
			CHECK(escaped == 1);
		}
	}

	SECTION("resizing the audio event, in seconds")
	{
		f.display.setRulerFormat(ui::TimeFormat::Seconds);
		f.display.select({f.event});
		// Its end, from 2.5 to 2.8 seconds: the tip shows the size the preview shows.
		press(248, 35);
		move(278, 35);
		f.step();
		REQUIRE(f.waitUntil([&f] { return std::abs(drawnEnd(f, 2.0) - 2.8) < 1e-6; }));
		CHECK(dragInfo(f, "start") == "Start: 0:00:02.000");
		CHECK(dragInfo(f, "end") == "End: 0:00:02.800");
		CHECK(dragInfo(f, "length") == "Length: 0:00:00.800");
		// Moved down, the size stays and no new preview comes, but the tip follows the mouse.
		Rml::Element* tip = f.document.QuerySelector(".event-display .drag-info");
		REQUIRE(tip != nullptr);
		const auto top = [tip, lanes] { return tip->GetAbsoluteTop() - lanes->GetAbsoluteTop(); };
		CHECK(top() < 80.0F);
		move(278, 80);
		context.Update(); // the move came past the shell, which sees nothing new to draw
		CHECK(top() > 80.0F);
		CHECK(dragInfo(f, "end") == "End: 0:00:02.800");
		context.ProcessMouseButtonUp(0, 0);
		f.step();
		CHECK(dragInfo(f, "start").empty());
		REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("length") == 38400 && resizeSettled(f); }));

		// Its start, from 2 to 2.2 seconds; Escape cancels the drag and the tip goes.
		press(202, 35);
		move(222, 35);
		f.step();
		REQUIRE(f.waitUntil([&f] { return std::abs(drawnEnd(f, 2.2) - 2.8) < 1e-6; }));
		CHECK(dragInfo(f, "start") == "Start: 0:00:02.200");
		CHECK(dragInfo(f, "end") == "End: 0:00:02.800");
		CHECK(dragInfo(f, "length") == "Length: 0:00:00.600");
		f.automation.key(std::nullopt, "Escape");
		CHECK(escaped == 0);
		CHECK(dragInfo(f, "start").empty());
		REQUIRE(f.waitUntil([&f] { return std::abs(drawnEnd(f, 2.0) - 2.8) < 1e-6; }));
		context.ProcessMouseButtonUp(0, 0);
		f.step();
		CHECK(dragInfo(f, "start").empty());
		CHECK(f.audioEvents()[0].at("position") == 96000);
	}
}

// With Snap to Zero Crossing, the preview moves a dragged edge to the zero crossing that the release moves it to
// (#799).
TEST_CASE("a drag of an audio event's edge shows it at the zero crossing that the release gives it", "[unit]")
{
	// A sine that crosses zero every 100 frames, in an audio event from 6 to 7 seconds playing from frame 30.
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "sine.wav";
	test::Audio sine;
	for (int frame = 0; frame < 96000; ++frame)
		sine.samples.push_back(static_cast<float>(0.5 * std::sin(frame * 3.14159265358979323846 / 100.0)));
	test::writeWav(file, sine);
	Fixture f;
	const uint64_t audio = f.call("project.get").at("tracks")[0].at("id").get<uint64_t>();
	const Json media = f.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const auto event =
		f.call("audioEvent.add",
			 {{"track", audio}, {"clip", clip.at("id")}, {"position", 288000}, {"offset", 30}, {"length", 48000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	f.call("snap.set", {{"zeroCrossing", true}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().zeroCrossing && drawnEnd(f, 6.0) > 0.0; }));
	f.display.select({event});
	// The end dragged to 7.1 seconds, frame 52830 of the file: the crossing at frame 52800 puts it at 340770 samples.
	f.automation.press(std::nullopt, f.at(698, 35), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(708, 35));
	REQUIRE(f.waitUntil([&f] { return std::abs(drawnEnd(f, 6.0) - (340770.0 / 48000.0)) < 1e-6; }));
	f.automation.release(std::nullopt, f.at(708, 35), ui::MouseButton::Left);
	REQUIRE(f.waitUntil(
		[&f, event]
		{
			const Json events = f.audioEvents();
			return std::any_of(events.begin(), events.end(),
				[event](const Json& each) { return each.at("id") == event && each.at("length") == 52770; });
		}));
}

// A drag of edges ends without its effect when the display doesn't see its release, and when the pressed event goes
// during the drag: its preview goes, and no later project asks it again (#799).
TEST_CASE("a drag of an event's edge ends without its effect when its release is lost or its event goes", "[unit]")
{
	Fixture f;
	f.display.select({f.event});
	const size_t steps = f.call("history.get").at("steps").size();
	f.automation.press(std::nullopt, f.at(248, 35), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(268, 35));
	REQUIRE(f.waitUntil([&f] { return std::abs(drawnEnd(f, 2.0) - 2.7) < 1e-6; }));
	SECTION("a press whose release the display didn't see")
	{
		// The button went up outside the window: the next press, on an empty spot, comes without a release before it.
		f.click(700, 20);
		REQUIRE(f.waitUntil([&f] { return resizeSettled(f); }));
		CHECK(std::abs(drawnEnd(f, 2.0) - 2.5) < 1e-6);
		CHECK(f.call("history.get").at("steps").size() == steps);
	}
	SECTION("the pressed event removed during the drag")
	{
		f.call("event.remove", {{"events", {f.event}}});
		REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioEvents").empty(); }));
		f.automation.release(std::nullopt, f.at(268, 35), ui::MouseButton::Left);
		CHECK(f.binding.waiting("event.resize") == 0);
		// Undone, the event comes back as it was: no preview of the ended drag shows it at the dragged size.
		f.call("history.undo");
		REQUIRE(f.waitUntil([&f] { return resizeSettled(f) && !f.audioEvents().empty(); }));
		CHECK(std::abs(drawnEnd(f, 2.0) - 2.5) < 1e-6);
	}
	CHECK(f.audioEvents()[0].at("length") == 24000);
}

// The project window draws a MIDI part's notes (#1313): while its edge is dragged, as the release leaves them (#799).
TEST_CASE("a drag of a MIDI part's start shows its notes where the release puts them", "[unit]")
{
	// The start goes a quarter second later: with sizing that moves the contents, the note goes with it, with time
	// stretch (#2872) it keeps its place in proportion, with normal sizing it stays.
	const auto [sizing, note] = GENERATE(std::pair{ui::SizingMode::MoveContents, 1.75},
		std::pair{ui::SizingMode::TimeStretch, 1.6875}, std::pair{ui::SizingMode::Normal, 1.5});
	CAPTURE(note);
	Fixture f;
	f.call("note.add",
		{{"part", f.part},
			{"notes", {{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}}}}});
	const auto* contents = dynamic_cast<ui::PartContents*>(f.document.QuerySelector("part-contents"));
	REQUIRE(contents != nullptr);
	// The part's first and its note's start, in seconds, as drawn.
	const auto drawn = [contents](double start, double note)
	{
		return contents->lanes().size() == 2 && contents->lanes()[1].parts.size() == 1 &&
			std::abs(contents->lanes()[1].parts[0].start - start) < 1e-6 &&
			contents->lanes()[1].parts[0].notes.size() == 1 &&
			std::abs(contents->lanes()[1].parts[0].notes[0].start - note) < 1e-6;
	};
	REQUIRE(f.waitUntil([&drawn] { return drawn(1.0, 1.5); }));
	f.display.select({f.part});
	f.display.setSizing(sizing);
	f.automation.press(std::nullopt, f.at(102, 75), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(127, 75));
	REQUIRE(f.waitUntil([&drawn, note = note] { return drawn(1.25, note); }));
	CHECK(f.parts()[0].at("position") == 2 * g_quarter); // nothing changed yet
	f.automation.release(std::nullopt, f.at(127, 75), ui::MouseButton::Left);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == (5 * g_quarter) / 2; }));
	REQUIRE(f.waitUntil(
		[&f, &drawn, note = note]
		{
			return f.binding.waiting("project.get") == 0 && f.display.project().at("midiParts") == f.parts() &&
				drawn(1.25, note);
		}));
}

namespace
{
	// Registers test.hold, a command whose runs wait in holds.
	void registerHold(Fixture& f, test::CommandHolds& holds)
	{
		f.engine.registerCommand({"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters,
									 Json::object(), false},
			[&holds](engine::CommandContext&) { return holds.hold(); });
	}
}

TEST_CASE("a test that fails while a command is held ends at once", "[unit]")
{
	// A failing REQUIRE throws, as this does, while a run of test.hold holds the engine's command thread. hold() waits
	// for its release however long that takes, so if the holds went after the fixture's engine, this would never end.
	CHECK_THROWS_AS(
		[]
		{
			test::CommandHolds holds;
			Fixture f;
			const test::ReleaseHolds releaseHolds{holds};
			registerHold(f, holds);
			engine::Client holder(f.engine, "holder");
			holder.send("test.hold");
			REQUIRE(holds.waitEntered(1));
			throw std::runtime_error("a failing check");
		}(),
		std::runtime_error);
}

TEST_CASE("a second resize release can precede the first release's project", "[unit]")
{
	test::CommandHolds holds;
	Fixture f;
	const test::ReleaseHolds releaseHolds{holds};
	// The engine answers only when the test lets it: a command that holds its command thread until it is released,
	// so what queues behind it runs, and answers, in an order the test chooses, not one a busy machine chooses.
	registerHold(f, holds);
	engine::Client holder(f.engine, "holder");
	f.display.select({f.part});
	REQUIRE(f.waitUntil([&f] { return f.lanes("selected-events")[1].events.size() == 1; }));
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	const auto bothEnds = [&f](double end)
	{
		return std::abs(f.lanes("events")[1].events[0].end() - end) < 1e-6 &&
			std::abs(f.lanes("selected-events")[1].events[0].end() - end) < 1e-6;
	};
	clock->advance(1.0);
	f.automation.press(std::nullopt, f.at(298, 75), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(348, 75));
	REQUIRE(f.waitUntil([&bothEnds] { return bothEnds(3.5); }));
	// A project answer that reaches the display during the drag asks its preview again (resizeProjectChanged), so
	// wait until no preview and no project are on their way: a leftover preview would be what waiting() counts
	// below, not the second drag's, and the second drag's would queue behind the second hold.
	REQUIRE(f.waitUntil(
		[&f] { return f.binding.waiting("event.previewResize") == 0 && f.binding.waiting("project.get") == 0; }));
	// The first release's resize queues behind a hold: it can't run, and its project can't reach the display, until
	// the test lets the engine go on.
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	f.automation.release(std::nullopt, f.at(348, 75), ui::MouseButton::Left);
	// No shell step has handed the first release's project to the display yet.
	REQUIRE(f.display.project().at("midiParts")[0].at("length") == 4 * g_quarter);
	clock->advance(1.0);
	f.automation.press(std::nullopt, f.at(348, 75), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(368, 75));
	REQUIRE(f.binding.waiting("event.previewResize") == 1); // the second drag's preview queues behind the resize
	// A second hold queues behind the preview: once the first is released, the engine answers the resize and the
	// preview and waits again, so the project that the resize announces can't reach the display before the second
	// release went out, either.
	holder.send("test.hold");
	holds.release(1);
	REQUIRE(holds.waitEntered(2)); // both answers are in the binding's mailbox, and stay out of the display's reach
	const auto previewDeadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
	while (!bothEnds(3.7))
	{
		REQUIRE(std::chrono::steady_clock::now() < previewDeadline);
		f.ui.shell.step(milliseconds(5));
		// The first release's project stays out: the project.get its history.changed sends queues behind the hold.
		REQUIRE(f.display.project().at("midiParts")[0].at("length") == 4 * g_quarter);
	}
	f.automation.release(std::nullopt, f.at(368, 75), ui::MouseButton::Left);
	REQUIRE(f.display.project().at("midiParts")[0].at("length") == 4 * g_quarter);
	holds.release(2);
	const auto settled = [&f]
	{
		return f.binding.waiting("event.resize") == 0 && f.binding.waiting("project.get") == 0 &&
			f.display.project().at("midiParts")[0].at("length") == (27 * g_quarter) / 5;
	};
	const auto settleDeadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
	while (!settled())
	{
		REQUIRE(bothEnds(3.7)); // neither release's project may make the second preview disappear
		REQUIRE(std::chrono::steady_clock::now() < settleDeadline);
		f.ui.shell.step(milliseconds(5));
	}
	CHECK(bothEnds(3.7));
	CHECK(f.parts()[0].at("length") == (27 * g_quarter) / 5);
}

TEST_CASE("the project that lands a release during the next drag asks that drag's preview again", "[unit]")
{
	test::CommandHolds holds;
	Fixture f;
	const test::ReleaseHolds releaseHolds{holds};
	registerHold(f, holds);
	engine::Client holder(f.engine, "holder");
	f.display.select({f.part});
	REQUIRE(f.waitUntil([&f] { return f.lanes("selected-events")[1].events.size() == 1; }));
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	const auto bothEnds = [&f](double end)
	{
		return std::abs(f.lanes("events")[1].events[0].end() - end) < 1e-6 &&
			std::abs(f.lanes("selected-events")[1].events[0].end() - end) < 1e-6;
	};
	const auto stepUntil = [&f](const std::function<bool()>& done)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (!done())
		{
			REQUIRE(std::chrono::steady_clock::now() < deadline);
			f.ui.shell.step(milliseconds(5));
		}
	};
	// The first drag moves the part's end (3 seconds) to 3.5, its preview in before the release.
	clock->advance(1.0);
	f.automation.press(std::nullopt, f.at(298, 75), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(348, 75));
	REQUIRE(f.waitUntil([&bothEnds] { return bothEnds(3.5); }));
	REQUIRE(f.waitUntil(
		[&f] { return f.binding.waiting("event.previewResize") == 0 && f.binding.waiting("project.get") == 0; }));
	// Behind a hold: the release's resize, the second drag's preview (to 3.7 seconds), then another client moving the
	// part half a second later, which the preview doesn't have yet.
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	f.automation.release(std::nullopt, f.at(348, 75), ui::MouseButton::Left);
	clock->advance(1.0);
	f.automation.press(std::nullopt, f.at(348, 75), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(368, 75));
	REQUIRE(f.binding.waiting("event.previewResize") == 1);
	holder.send("event.move", {{"events", {f.part}}, {"delta", 24000}});
	holder.send("test.hold");
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	// The resize and the stale preview are in; the project they announce waits behind the second hold.
	stepUntil([&f, &bothEnds] { return bothEnds(3.7) && f.binding.waiting("project.get") == 1; });
	// A third hold keeps whatever that project's answer asks for from being answered.
	holder.send("test.hold");
	holds.release(2);
	REQUIRE(holds.waitEntered(3));
	stepUntil([&f] { return f.display.project().at("midiParts")[0].at("length") == 5 * g_quarter; });
	// The project that lands the release has the other client's move: it asks the drag's preview again.
	CHECK(f.binding.waiting("event.previewResize") == 1);
	holds.release(3);
	REQUIRE(f.waitUntil([&bothEnds] { return bothEnds(4.2); }));
	f.automation.release(std::nullopt, f.at(368, 75), ui::MouseButton::Left);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("length") == (27 * g_quarter) / 5; }));
	REQUIRE(f.waitUntil(
		[&f, &bothEnds]
		{
			return f.binding.waiting("project.get") == 0 && f.display.project().at("midiParts") == f.parts() &&
				bothEnds(4.2);
		}));
}

TEST_CASE("the object selection tool's modifiers act on events whatever keys they are set to", "[unit]")
{
	Fixture f;
	f.call("settings.set",
		{{"key", "ui.toolModifiers"}, {"value", {{"select.splitEvent", "shift"}, {"dragDrop.copy", "ctrl"}}}});
	f.step();
	// Shift and a click at 2 seconds splits the part there rather than adding it to the selection.
	f.click(200, 60, {"shift"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 4 * g_quarter);
	// Ctrl and a drag of the piece from 2 to 3 seconds copies it two seconds later.
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[1].events.size() == 2; }));
	f.drag(250, 60, 450, 60, {"ctrl"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	CHECK(f.parts()[2].at("position") == 8 * g_quarter);
	CHECK(f.parts()[2].at("shared") == 0);
	// Ctrl copying, it doesn't restrict the drag: the copy goes later and down onto a new track.
	const Json midi = f.call("track.add", {{"type", "midi"}}).at("track");
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 3 && f.lanes("events")[1].events.size() == 3; }));
	f.drag(450, 60, 650, 100, {"ctrl"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 4; }));
	CHECK(f.parts()[3].at("position") == 12 * g_quarter);
	CHECK(f.parts()[3].at("track") == midi.at("id"));
}

TEST_CASE("Ctrl and a click adds to the selection also where Ctrl is a drag's tool modifier", "[unit]")
{
	Fixture f;
	f.click(150, 60);
	REQUIRE(f.display.selection() == std::vector<uint64_t>{f.part});
	// At the audio event's lower right corner, where Ctrl is Disable Snapping: a click adds it, another takes it
	// out.
	f.click(248, 35, {"ctrl"});
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event, f.part});
	f.click(248, 35, {"ctrl"});
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	// With Ctrl as Copy, the same in the middle of it; a drag still copies only the event pressed.
	f.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"dragDrop.copy", "ctrl"}}}});
	f.step();
	f.click(225, 20, {"ctrl"});
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event, f.part});
	f.click(225, 20, {"ctrl"});
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	f.drag(225, 20, 425, 20, {"ctrl"});
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 2; }));
	CHECK(f.parts().size() == 1);
}

TEST_CASE("a Ctrl or Shift press that is also a drag's tool modifier leaves the selection alone until the drag starts",
	"[unit]")
{
	Fixture f;
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true); // RmlUi's time stands still but for advance()
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	const auto shown = [&f]
	{ return f.document.GetElementById("display")->GetAttribute<std::string>("selection", ""); };
	f.click(150, 60);
	REQUIRE(f.display.selection() == std::vector<uint64_t>{f.part});
	clock->advance(1.0); // no double click with the next press
	SECTION("Shift as Copy: held on the event that isn't selected, then a click and a drag")
	{
		f.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"dragDrop.copy", "shift"}}}});
		f.step();
		f.automation.press(std::nullopt, f.at(225, 20), ui::MouseButton::Left, {"shift"});
		f.step();
		CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
		CHECK(shown() == std::to_string(f.part));
		f.automation.release(std::nullopt, f.at(225, 20), ui::MouseButton::Left, {"shift"});
		f.step();
		CHECK(f.display.selection() == std::vector<uint64_t>{f.event, f.part});
		clock->advance(1.0);
		f.click(225, 20, {"shift"});
		CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
		// A drag copies only the event pressed.
		f.drag(225, 20, 425, 20, {"shift"});
		REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 2; }));
		CHECK(f.parts().size() == 1);
	}
	SECTION("Ctrl as Copy: moved past the drag threshold, released before the drag delay, is a click")
	{
		f.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"dragDrop.copy", "ctrl"}}}});
		f.step();
		f.automation.press(std::nullopt, f.at(225, 20), ui::MouseButton::Left, {"ctrl"});
		f.automation.move(std::nullopt, f.at(245, 20), {"ctrl"});
		f.step();
		CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
		f.automation.release(std::nullopt, f.at(245, 20), ui::MouseButton::Left, {"ctrl"});
		f.step();
		CHECK(f.display.selection() == std::vector<uint64_t>{f.event, f.part});
		f.run("edit.mute"); // after a copy, if the release had sent one
		REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("mute") == true; }));
		CHECK(f.audioEvents().size() == 1);
	}
	SECTION("Ctrl as Copy: moved past the drag threshold, released after the drag delay without a move since, copies")
	{
		f.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"dragDrop.copy", "ctrl"}}}});
		f.step();
		f.automation.press(std::nullopt, f.at(225, 20), ui::MouseButton::Left, {"ctrl"});
		f.automation.move(std::nullopt, f.at(425, 20), {"ctrl"});
		f.step();
		clock->advance(1.0);
		f.automation.release(std::nullopt, f.at(425, 20), ui::MouseButton::Left, {"ctrl"});
		f.step();
		// Only the event pressed is copied, not the part selected before.
		REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 2; }));
		CHECK(f.parts().size() == 1);
	}
	SECTION("Ctrl as Copy: the release selects no event that went while the button was held")
	{
		f.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"dragDrop.copy", "ctrl"}}}});
		f.step();
		f.automation.press(std::nullopt, f.at(225, 20), ui::MouseButton::Left, {"ctrl"});
		f.step();
		f.call("event.remove", {{"events", {f.part}}});
		REQUIRE(f.waitUntil([&f] { return f.lanes("events")[1].events.empty(); }));
		f.automation.release(std::nullopt, f.at(225, 20), ui::MouseButton::Left, {"ctrl"});
		f.step();
		CHECK(f.display.selection() == std::vector<uint64_t>{f.event});
		// The pressed event itself going: the release doesn't select it.
		clock->advance(1.0);
		f.click(150, 0); // nothing there
		f.automation.press(std::nullopt, f.at(225, 20), ui::MouseButton::Left, {"ctrl"});
		f.step();
		f.call("event.remove", {{"events", {f.event}}});
		REQUIRE(f.waitUntil([&f] { return f.lanes("events")[0].events.empty(); }));
		f.automation.release(std::nullopt, f.at(225, 20), ui::MouseButton::Left, {"ctrl"});
		f.step();
		CHECK(f.display.selection().empty());
	}
}

TEST_CASE("a double click on an audio event opens it in the sample editor, on a part in its editor", "[unit]")
{
	Fixture f;
	// A MIDI part opens in the editor window: without onOpenEditor's listener, which the app has (p. 87), there.
	f.click(150, 60, {}, 2);
	REQUIRE(f.waitUntil([&f] { return f.call("editor.get", {{"editor", "window"}}).at("open") == true; }));
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("parts") == Json::array({f.part}));
	CHECK(f.call("sampleEditor.get").at("open") == false);
	f.click(220, 20, {}, 2);
	REQUIRE(f.waitUntil([&f] { return f.call("sampleEditor.get").at("open") == true; }));
	CHECK(f.call("sampleEditor.get").at("event") == f.event);

	// An audio part opens in the audio part editor (p. 692).
	const Json part = f.call("event.toPart", {{"events", {f.event}}}).at("events").at(0);
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioParts").size() == 1; }));
	f.click(240, 20, {}, 2); // away from the last double click, so the clicks don't count with it
	// The window is still open for the MIDI part, so this waits for the audio part to show.
	REQUIRE(f.waitUntil(
		[&f, &part] { return f.call("editor.get", {{"editor", "window"}}).at("parts") == Json::array({part}); }));
	CHECK(f.call("editor.get", {{"editor", "window"}}).at("content") == "audioPart");
}

TEST_CASE("a double click below the tracks adds a MIDI track", "[unit]")
{
	Fixture f;
	const auto tracks = [&f] { return f.call("project.get").at("tracks"); };
	f.click(500, 200, {}, 2); // the lanes end 80 dp down
	REQUIRE(f.waitUntil([&tracks] { return tracks().size() == 3; }));
	CHECK(tracks()[2].at("type") == "midi");
	CHECK(tracks()[2].at("name") == "MIDI 02");
	CHECK(f.parts().size() == 1);
}

TEST_CASE("the edit commands act on the selection", "[unit]")
{
	Fixture f;
	const std::map<std::string, std::function<void()>>& actions = f.display.actions();
	for (const char* id : {"edit.delete", "edit.mute", "edit.unmute", "edit.lock", "edit.unlock", "edit.splitAtCursor",
			 "edit.splitLoop", "edit.glue", "edit.duplicate", "edit.repeat", "edit.fillLoop", "edit.toRealCopy",
			 "edit.nudgeLeft", "edit.nudgeRight", "edit.nudgeStartLeft", "edit.nudgeStartRight", "edit.nudgeEndLeft",
			 "edit.nudgeEndRight", "edit.moveStartToCursor", "edit.moveEndToCursor", "edit.selectAll",
			 "edit.selectNone", "edit.invertSelection", "edit.selectInLoop", "edit.selectFromStartToCursor",
			 "edit.selectFromCursorToEnd", "edit.selectUnderCursor"})
		CHECK(actions.count(id) == 1);

	// The select submenu, at the cursor at 2.25 seconds: under it both, from it on neither, before it neither.
	f.call("transport.locate", {{"position", 108000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 2.25; }));
	f.run("edit.selectUnderCursor");
	CHECK(f.display.selection().size() == 2);
	f.run("edit.selectFromCursorToEnd");
	CHECK(f.display.selection().empty());
	f.run("edit.selectAll");
	CHECK(f.display.selection().size() == 2);
	f.display.select({f.part});
	f.run("edit.invertSelection");
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});

	// Mute shows the event greyed out; lock keeps it from being deleted.
	f.run("edit.mute");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("mute") == true; }));
	REQUIRE(f.waitUntil([&f] { return f.lanes("muted-events")[0].events.size() == 1; }));
	f.run("edit.lock");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("lock") == true; }));
	f.run("edit.delete");
	f.call("project.get");
	f.step();
	CHECK(f.audioEvents().size() == 1);
	f.run("edit.unlock");
	f.run("edit.delete");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().empty(); }));

	// Nudging moves the part a grid step, here a beat; duplicating selects the copy right after it; moving its start
	// to the cursor.
	f.call("snap.set", {{"grid", "beat"}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().grid() == engine::GridType::Beat; }));
	f.display.select({f.part});
	f.run("edit.nudgeRight");
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 3 * g_quarter; }));
	f.run("edit.nudgeEndLeft");
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("length") == 3 * g_quarter; }));
	f.run("edit.duplicate");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 6 * g_quarter);
	REQUIRE(f.waitUntil(
		[&f] { return f.display.selection() == std::vector<uint64_t>{f.parts()[1].at("id").get<uint64_t>()}; }));
	f.run("edit.moveStartToCursor");
	REQUIRE(f.waitUntil([&f] { return f.parts()[1].at("position") == (9 * g_quarter) / 2; }));

	// Split at the cursor without a selection cuts what is there; glue puts it together again.
	f.run("edit.selectNone");
	f.call("transport.locate", {{"position", 84000}}); // 1.75 s, in the first part
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 1.75; }));
	f.run("edit.splitAtCursor");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	f.display.select({f.part, f.parts()[2].at("id").get<uint64_t>()});
	f.run("edit.glue");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[0].at("length") == 3 * g_quarter);
}

TEST_CASE("fill loop, convert to real copy and split loop act on the selection", "[unit]")
{
	Fixture f;
	// The locators from 1 to 7.5 seconds: copies of the part (1 to 3 seconds) at 3 and 5 seconds, and one at 7
	// seconds cut at the right locator.
	f.call("transport.set", {{"left", 48000}, {"right", 360000}});
	f.display.select({f.part});
	f.run("edit.fillLoop");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 4; }));
	for (size_t i = 1; i < 4; ++i)
	{
		CHECK(f.parts()[i].at("position") == static_cast<int64_t>(2 + (4 * i)) * g_quarter);
		CHECK(f.parts()[i].at("shared") == 0);
	}
	CHECK(f.parts()[1].at("length") == 4 * g_quarter);
	CHECK(f.parts()[3].at("length") == g_quarter);

	// Alt, Shift and a drag makes a shared copy of the last one, 1.5 seconds later; convert to real copy unshares it.
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[1].events.size() == 4; }));
	f.drag(725, 60, 875, 60, {"alt", "shift"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 5; }));
	const auto copy = f.parts()[4].at("id").get<uint64_t>();
	CHECK(f.parts()[4].at("position") == 17 * g_quarter);
	CHECK(f.parts()[4].at("shared") != 0);
	REQUIRE(f.waitUntil([&f, copy] { return f.display.selection() == std::vector<uint64_t>{copy}; }));
	f.run("edit.toRealCopy");
	REQUIRE(f.waitUntil([&f] { return f.parts()[4].at("shared") == 0; }));

	// Split loop without a selection cuts everything at the locators, here 2.25 and 4 seconds: the part, its first
	// copy and the audio event. Locating the cursor afterwards tells when the display knows the locators.
	f.run("edit.selectNone");
	f.call("transport.set", {{"left", 108000}, {"right", 192000}});
	f.call("transport.locate", {{"position", 24000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 0.5; }));
	f.run("edit.splitLoop");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 7; }));
	CHECK(f.audioEvents().size() == 2);
}

TEST_CASE("with snap on, moving, resizing, splitting and nudging follow the grid, events and the cursor", "[unit]")
{
	Fixture f;
	const auto audioPosition = [&f] { return f.audioEvents()[0].at("position").get<int64_t>(); };
	// Whether the display shows an event starting at seconds on the lane, before the next gesture.
	const auto shown = [&f](size_t lane, double seconds)
	{
		return f.waitUntil(
			[&f, lane, seconds]
			{
				const std::vector<ui::TimeSpan>& events = f.lanes("events")[lane].events;
				return std::any_of(events.begin(), events.end(),
					[seconds](const ui::TimeSpan& event) { return std::abs(event.start - seconds) < 1e-9; });
			});
	};
	f.call("snap.set", {{"on", true}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().on; }));

	// Grid, bars (two seconds at 120 BPM): the part dragged from 1 to 1.7 seconds starts on the bar at 2 seconds,
	// exactly, in ticks; its end dragged to 5.3 seconds ends on the bar at 6.
	f.drag(150, 60, 220, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 4 * g_quarter; }));
	REQUIRE(shown(1, 2.0));
	f.drag(398, 75, 528, 75);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("length") == 8 * g_quarter; }));
	// Alt and a click at 3.3 seconds splits it on the bar at 4 seconds.
	f.click(330, 60, {"alt"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 8 * g_quarter);

	// Shuffle: the first half dragged past the middle of the second trades places with it.
	f.call("snap.set", {{"type", "shuffle"}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().type == engine::SnapType::Shuffle; }));
	f.drag(300, 60, 450, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 8 * g_quarter; }));
	CHECK(f.parts()[1].at("position") == 4 * g_quarter);

	// Events: the audio event dragged to 3.95 seconds starts where the parts meet, at 4 seconds (8 dp attract).
	f.call("snap.set", {{"type", "events"}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().type == engine::SnapType::Events; }));
	f.drag(225, 20, 420, 20);
	REQUIRE(f.waitUntil([&audioPosition] { return audioPosition() == 192000; }));
	// Cursor: dragged to 6.96 seconds, it starts at the cursor at 7.
	f.call("transport.locate", {{"position", 336000}});
	f.call("snap.set", {{"type", "cursor"}});
	REQUIRE(
		f.waitUntil([&f] { return f.display.snap().type == engine::SnapType::Cursor && f.display.cursor() == 7.0; }));
	REQUIRE(shown(0, 4.0));
	f.drag(425, 20, 721, 20);
	REQUIRE(f.waitUntil([&audioPosition] { return audioPosition() == 336000; }));

	// Snap point to cursor at 7.25 seconds; then the snap point, not the start, snaps to the bar at 8 seconds.
	f.call("transport.locate", {{"position", 348000}});
	f.call("snap.set", {{"type", "grid"}});
	REQUIRE(
		f.waitUntil([&f] { return f.display.snap().type == engine::SnapType::Grid && f.display.cursor() == 7.25; }));
	f.display.select({f.event});
	f.run("edit.snapPointToCursor");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("snapPoint") == 12000; }));
	REQUIRE(shown(0, 7.0));
	f.step();
	f.call("project.get"); // the display has asked for the snap point
	f.step();
	f.drag(710, 20, 760, 20);
	REQUIRE(f.waitUntil([&audioPosition] { return audioPosition() == 372000; }));

	// Grid relative in beats: dragged 0.6 seconds, the part keeps its place on the beat and moves a beat.
	f.call("snap.set", {{"type", "gridRelative"}, {"grid", "beat"}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().grid() == engine::GridType::Beat; }));
	f.drag(500, 60, 560, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 9 * g_quarter; }));

	// Nudging moves a grid step, snap on or off: a beat, then a bar.
	f.display.select({f.part});
	f.run("edit.nudgeLeft");
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 8 * g_quarter; }));
	f.run("edit.snap");
	REQUIRE(f.waitUntil([&f] { return !f.display.snap().on; }));
	f.call("snap.set", {{"grid", "bar"}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().grid() == engine::GridType::Bar; }));
	f.run("edit.nudgeRight");
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 12 * g_quarter; }));
	// Off, a drag doesn't snap: 0.3 seconds is 0.6 quarters.
	REQUIRE(shown(1, 6.0));
	f.drag(650, 60, 680, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == (12 * g_quarter) + ((3 * g_quarter) / 5); }));
}

TEST_CASE("with snap to events, a position marker attracts a dragged event", "[unit]")
{
	Fixture f;
	// A position marker at 6 seconds has no end; the display reads the markers with the project after every change.
	f.call("marker.add", {{"position", 12 * g_quarter}});
	f.call("snap.set", {{"on", true}, {"type", "events"}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().on && f.display.snap().type == engine::SnapType::Events; }));
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("markers").size() == 1; }));
	// The audio event dragged from 2 to 5.95 seconds starts on the marker (8 dp attract).
	f.drag(225, 20, 620, 20);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("position") == 288000; }));
}

// #415: every marker track's markers attract, the active one's or not, in the display as in snap.position.
TEST_CASE("with snap to events, the markers of a marker track that isn't active attract as in snap.position", "[unit]")
{
	Fixture f;
	// On the first marker track, a linear one with positions in samples, a position marker at 6 seconds and a cycle
	// marker from 7 to 8.5; the second marker track, musical and without markers, is the active one. (The test above
	// has a musical marker track's marker.)
	const Json first = f.call("track.add", {{"type", "marker"}, {"timeBase", "linear"}}).at("track").at("id");
	f.call("marker.add", {{"track", first}, {"position", 288000}});
	f.call("marker.add", {{"track", first}, {"type", "cycle"}, {"position", 336000}, {"end", 408000}});
	REQUIRE(f.call("marker.list", {{"track", first}}).at("markers").at(0).at("positionSamples") == 288000);
	const Json second = f.call("track.add", {{"type", "marker"}}).at("track").at("id");
	f.call("marker.activateTrack", {{"track", second}});
	CHECK(f.call("marker.list").at("markers").empty());
	f.call("snap.set", {{"on", true}, {"type", "events"}});
	REQUIRE(f.waitUntil(
		[&f, &second]
		{
			return f.display.snap().type == engine::SnapType::Events &&
				f.display.project().at("activeMarkerTrack") == second;
		}));

	// 8 dp attract: 0.08 seconds. The audio event's start dragged from 2 to 5.95 seconds goes where snap.position
	// puts 5.95 seconds: on the position marker.
	const int64_t range = 3840;
	const Json onMarker = f.call("snap.position", {{"position", 285600}, {"range", range}, {"events", {f.event}}});
	CHECK(onMarker.at("position") == 288000);
	f.drag(225, 20, 620, 20);
	REQUIRE(f.waitUntil([&f, &onMarker] { return f.audioEvents()[0].at("position") == onMarker.at("position"); }));

	// Dragged on from 6 to 8.45 seconds, it starts at the cycle marker's end, as snap.position has it.
	const Json onEnd = f.call("snap.position", {{"position", 405600}, {"range", range}, {"events", {f.event}}});
	CHECK(onEnd.at("position") == 408000);
	REQUIRE(f.waitUntil(
		[&f]
		{
			const std::vector<ui::TimeSpan>& events = f.lanes("events")[0].events;
			return events.size() == 1 && std::abs(events[0].start - 6.0) < 1e-9;
		}));
	f.drag(625, 20, 870, 20);
	REQUIRE(f.waitUntil([&f, &onEnd] { return f.audioEvents()[0].at("position") == onEnd.at("position"); }));
}

// #790: events of tracks inside a folded folder are hidden, in a drag and in snap.position alike.
TEST_CASE("an event on a track in a folded folder attracts neither a drag nor snap.position", "[unit]")
{
	Fixture f;
	const uint64_t folder = f.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	const uint64_t hidden = f.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	f.call("track.move", {{"track", hidden}, {"parent", folder}, {"index", 0}});
	// A part inside the folder from 4 to 6 seconds.
	f.call("midiPart.add", {{"track", hidden}, {"position", 8 * g_quarter}, {"length", 4 * g_quarter}});
	f.call("trackLayout.set", {{"folded", {folder}}});
	f.display.setHiddenTracks({hidden});
	f.call("snap.set", {{"on", true}, {"type", "events"}});
	REQUIRE(f.waitUntil(
		[&f]
		{
			return f.display.snap().on && f.display.snap().type == engine::SnapType::Events &&
				f.display.project().at("trackLayout").at("folded").size() == 1;
		}));
	// Candidate 3.95 seconds: the audio event from 2 to 2.5 seconds dragged there, near the hidden part's start at 4.
	const Json onHidden = f.call("snap.position", {{"position", 189600}, {"range", 3840}, {"events", {f.event}}});
	CHECK(onHidden.at("position") == 189600);
	f.drag(225, 20, 420, 20);
	REQUIRE(f.waitUntil([&f, &onHidden] { return f.audioEvents()[0].at("position") == onHidden.at("position"); }));
	CHECK(f.audioEvents()[0].at("position") == 189600);
}

// #790: a musical marker after a tempo change attracts a drag where snap.position puts it.
TEST_CASE("a marker after a tempo change attracts a drag where snap.position puts it", "[unit]")
{
	Fixture f;
	f.call("project.set", {{"tempoTrackActive", true}});
	f.call("tempo.add", {{"position", g_quarter}, {"bpm", 60.0}, {"ramp", false}});
	// 6 quarters: the first at 120 BPM (0.5 s), the other five at 60 BPM (5 s): 5.5 seconds.
	f.call("marker.add", {{"position", 6 * g_quarter}});
	f.call("snap.set", {{"on", true}, {"type", "events"}});
	REQUIRE(f.waitUntil(
		[&f]
		{
			return f.display.snap().on && f.display.snap().type == engine::SnapType::Events &&
				f.display.project().at("markers").size() == 1;
		}));
	CHECK(f.call("project.get").at("markers").at(0).at("positionSamples") == 264000);
	// Candidate 5.45 seconds (261600 samples): within 8 dp of the marker at 5.5 seconds.
	const Json onMarker = f.call("snap.position", {{"position", 261600}, {"range", 3840}, {"events", {f.event}}});
	CHECK(onMarker.at("position") == 264000);
	f.drag(225, 20, 570, 20);
	REQUIRE(f.waitUntil([&f, &onMarker] { return f.audioEvents()[0].at("position") == onMarker.at("position"); }));
	CHECK(f.audioEvents()[0].at("position") == 264000);
}

// Reference manual pp. 107-109: the grid types depend on the ruler's time format.
TEST_CASE("the ruler's time format chooses the grid that moves snap to", "[unit]")
{
	Fixture f;
	f.call("snap.set", {{"on", true}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().on; }));

	// Seconds: 100 ms; the part dragged from 1 to 1.63 seconds starts at 1.6.
	f.display.setRulerFormat(ui::TimeFormat::Seconds);
	CHECK(f.display.snap().grid() == engine::GridType::Ms100);
	REQUIRE(f.waitUntil([&f] { return f.call("snap.get").at("format") == "seconds"; }));
	f.drag(150, 60, 213, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == (16 * g_quarter) / 5; }));

	// Bars and beats again: bars; dragged from 1.6 to 2.6 seconds it starts on the bar at 2.
	f.display.setRulerFormat(ui::TimeFormat::BarsBeats);
	REQUIRE(f.waitUntil([&f] { return f.call("snap.get").at("format") == "barsBeats"; }));
	f.drag(170, 60, 270, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 4 * g_quarter; }));

	// The ruler follows the project's snap settings.
	f.call("snap.set", {{"format", "samples"}});
	REQUIRE(f.waitUntil([&f] { return f.display.rulerFormat() == ui::TimeFormat::Samples; }));
	CHECK(f.display.snap().grid() == engine::GridType::Samples100);

	// A snap.changed sent before the display chose its format doesn't switch the ruler back.
	f.call("snap.set", {{"format", "seconds"}});
	f.display.setRulerFormat(ui::TimeFormat::Timecode);
	f.step();
	CHECK(f.display.rulerFormat() == ui::TimeFormat::Timecode);
	CHECK(f.display.snap().format == engine::GridFormat::Timecode);
	REQUIRE(f.waitUntil([&f] { return f.call("snap.get").at("format") == "timecode"; }));
	f.step();
	CHECK(f.display.rulerFormat() == ui::TimeFormat::Timecode);
}

// #668: fps (User) in the event display's ruler, grid and snapping uses the user frame rate setting.
TEST_CASE("the event display's user frames use the user frame rate setting", "[unit]")
{
	Fixture f;
	f.call("snap.set", {{"on", true}, {"format", "userFrames"}, {"grid", "frame"}});
	REQUIRE(f.waitUntil([&f] { return f.display.rulerFormat() == ui::TimeFormat::UserFrames; }));
	CHECK(f.display.time().userFramesPerSecond == 30);
	// At 30 fps a frame is 1/30 s: 0.045 snaps to 1/30. At 24 fps it snaps to 1/24.
	CHECK(f.display.snapped(0.045) == Catch::Approx(1.0 / 30.0));
	f.call("settings.set", {{"key", "transport.userFramesPerSecond"}, {"value", 24}});
	REQUIRE(f.waitUntil([&f] { return f.display.time().userFramesPerSecond == 24; }));
	CHECK(f.display.snapped(0.045) == Catch::Approx(1.0 / 24.0));
	f.call("settings.set", {{"key", "transport.userFramesPerSecond"}, {"value", 60}});
	REQUIRE(f.waitUntil([&f] { return f.display.time().userFramesPerSecond == 60; }));
	CHECK(f.display.snapped(0.045) == Catch::Approx(0.05)); // three 1/60 frames, nearer than two
}

// #565: settings the engine sent before it had the ruler's new format, in a snap.changed or a project.get answer,
// never switch the ruler, the snap grid or the grid type menu back, not even for a step.
TEST_CASE("the ruler keeps the format it chose until the engine has it", "[unit]")
{
	Fixture f;
	// The display's ruler and snap format right after it took each snap.changed and project.get answer (the
	// display's handlers run first), and after each step.
	std::vector<std::pair<ui::TimeFormat, std::string>> seen;
	const auto see = [&f, &seen]
	{ seen.emplace_back(f.display.rulerFormat(), engine::gridFormatName(f.display.snap().format)); };
	const ui::Subscription changed = f.binding.on("snap.changed", [&see](const engine::Event&) { see(); });
	const ui::Subscription answered = f.binding.onResult("project.get", [&see](const engine::Result&) { see(); });
	// Steps until the engine has the format and the display has taken everything sent before; whether the display
	// had the format all the while.
	const auto settle = [&f, &see, &seen](ui::TimeFormat format, const std::string& name)
	{
		seen.clear();
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		int confirmed = 0;
		for (; confirmed < 3 && std::chrono::steady_clock::now() < deadline;)
		{
			f.ui.shell.step(milliseconds(5));
			see();
			if (f.call("snap.get").at("format") == name)
				++confirmed;
		}
		return confirmed == 3 &&
			std::all_of(seen.begin(), seen.end(),
				[&format, &name](const auto& each) { return each.first == format && each.second == name; });
	};

	// A snap.changed of another setting, sent before the ruler switches.
	f.call("snap.set", {{"on", true}});
	f.display.setRulerFormat(ui::TimeFormat::Seconds);
	CHECK(settle(ui::TimeFormat::Seconds, "seconds"));
	CHECK(f.display.snap().on);
	CHECK(f.display.snap().grid() == engine::GridType::Ms100);

	// A project.get answer that the display asked for before the ruler switched.
	// The display asks for the project when history.changed comes in; this handler, after the display's, switches the
	// ruler before the answer can be handed on.
	const uint64_t loads = f.display.loads();
	bool asked = false;
	{
		const ui::Subscription history = f.binding.on("history.changed",
			[&f, &asked](const engine::Event&)
			{
				asked = f.binding.waiting("project.get") > 0;
				f.display.setRulerFormat(ui::TimeFormat::Samples);
			});
		f.call("track.add", {{"type", "audio"}});
		CHECK(settle(ui::TimeFormat::Samples, "samples"));
	}
	CHECK(asked);
	CHECK(f.display.loads() > loads);

	// Several switches in a row end on the last one.
	f.call("snap.set", {{"zeroCrossing", true}});
	f.display.setRulerFormat(ui::TimeFormat::Timecode);
	f.display.setRulerFormat(ui::TimeFormat::BarsBeats);
	CHECK(settle(ui::TimeFormat::BarsBeats, "barsBeats"));
	CHECK(f.display.snap().zeroCrossing);
}

// The project window's tools (#86, reference manual pp. 57-65): what a press in the event lanes does with each.
TEST_CASE("the tools are chosen by command, and the display names the one chosen", "[unit]")
{
	Fixture f;
	const Rml::Element* root = f.document.GetElementById("display");
	CHECK(f.display.tool() == ui::Tool::ObjectSelection);
	CHECK(root->GetAttribute<std::string>("tool", "") == "objectSelection");
	f.run("tool.split");
	CHECK(f.display.tool() == ui::Tool::Split);
	CHECK(root->GetAttribute<std::string>("tool", "") == "split");
	// Next and previous go along the toolbar: ... erase, split, glue ...
	f.run("tool.next");
	CHECK(f.display.tool() == ui::Tool::Glue);
	f.run("tool.previous");
	f.run("tool.previous");
	CHECK(f.display.tool() == ui::Tool::Erase);
	f.run("tool.objectSelection");
	f.run("tool.previous"); // around to the last
	CHECK(f.display.tool() == ui::Tool::Color);
	for (const char* id : {"tool.objectSelection", "tool.rangeSelection", "tool.split", "tool.glue", "tool.erase",
			 "tool.zoom", "tool.mute", "tool.draw", "tool.line", "tool.play", "tool.timeWarp", "tool.color",
			 "tool.next", "tool.previous", "tool.combineSelectionTools"})
		CHECK(f.display.actions().count(id) == 1);
	f.run("tool.combineSelectionTools");
	CHECK(f.display.combineSelectionTools());
	// Tools that don't use the cross-hair cursor hide it (reference manual p. 110).
	f.run("tool.mute");
	CHECK(!root->IsClassSet("cross-hair"));
	f.run("tool.split");
	CHECK(root->IsClassSet("cross-hair"));
}

TEST_CASE(
	"the mouse pointer shows the tool over the event lanes, the resize and range pointers where they apply", "[unit]")
{
	Fixture f;
	const Rml::Element* area = f.document.QuerySelector(".event-area");
	// The pointer the display names and the one the window system shows, as the style sheets name it.
	const auto pointer = [area] { return area->GetAttribute<std::string>("pointer", ""); };
	const auto shown = [&f]
	{
		f.window.context().Update();
		return f.ui.windows.cursor().name;
	};
	const auto moveTo = [&f](double x, double y)
	{
		f.automation.move(std::nullopt, f.at(x, y));
		f.step();
	};

	// The object selection tool has the OS's arrow; at an event's lower left or right corner, where a drag resizes
	// it, the resize pointer. The middle of its right border is no resize edge.
	moveTo(500, 20);
	CHECK(pointer() == "objectSelection");
	CHECK(shown().empty());
	moveTo(102, 75);
	CHECK(pointer() == "resize");
	CHECK(shown() == "resize");
	moveTo(298, 75);
	CHECK(pointer() == "resize");
	moveTo(298, 55);
	CHECK(pointer() == "objectSelection");
	moveTo(200, 75);
	CHECK(pointer() == "objectSelection");
	CHECK(shown().empty());
	// The view scrolls the event's end under the mouse, which stays where it is: the pointer follows.
	const double start = f.display.view().start;
	f.display.scrollTo(start + (98 * f.display.view().scale));
	f.step();
	CHECK(pointer() == "resize");
	CHECK(shown() == "resize");
	f.display.scrollTo(start);
	f.step();
	CHECK(pointer() == "objectSelection");

	// With the selection tools combined, the range selection tool's in a lane's upper half (reference manual p. 253).
	f.display.setCombineSelectionTools(true);
	moveTo(150, 45);
	CHECK(pointer() == "rangeSelection");
	CHECK(shown() == "tool-range");
	moveTo(150, 75);
	CHECK(pointer() == "objectSelection");
	f.display.setCombineSelectionTools(false);

	// Every other tool its own, at once when it is chosen while the mouse rests; no resize pointer at the edges.
	moveTo(102, 75);
	const std::vector<std::pair<ui::Tool, std::string>> tools = {{ui::Tool::RangeSelection, "tool-range"},
		{ui::Tool::Draw, "tool-draw"}, {ui::Tool::Erase, "tool-erase"}, {ui::Tool::Split, "tool-split"},
		{ui::Tool::Glue, "tool-glue"}, {ui::Tool::Mute, "tool-mute"}, {ui::Tool::Zoom, "tool-zoom"},
		{ui::Tool::Line, "tool-line"}, {ui::Tool::Play, "tool-play"}};
	for (const auto& [tool, cursor] : tools)
	{
		INFO(ui::toolName(tool));
		f.display.setTool(tool);
		CHECK(pointer() == ui::toolName(tool));
		CHECK(shown() == cursor);
	}
	// In scrub mode the play tool resizes an audio event at its lower left or right corner, scrubbing along (reference
	// manual p. 268): in the lower half of the edge, not the upper, where it scrubs the track; not a MIDI part, which
	// it doesn't scrub.
	f.display.setPlayMode(ui::PlayMode::Scrub);
	moveTo(248, 10);
	CHECK(pointer() == ui::toolName(ui::Tool::Play));
	moveTo(248, 30);
	CHECK(pointer() == "resize");
	CHECK(shown() == "resize");
	moveTo(102, 75);
	CHECK(pointer() == ui::toolName(ui::Tool::Play));
	f.display.setPlayMode(ui::PlayMode::Play);
	moveTo(249, 35);
	CHECK(pointer() == ui::toolName(ui::Tool::Play));
	moveTo(102, 75);

	// Over the ruler, the OS's arrow.
	f.display.setTool(ui::Tool::ObjectSelection);
	CHECK(pointer() == "resize");
	Rml::Element* ruler = f.document.QuerySelector("ruler");
	f.automation.move(
		std::nullopt, point(ruler->GetAbsoluteLeft() + 100, ruler->GetAbsoluteTop() + (ruler->GetClientHeight() / 2)));
	CHECK(shown().empty());
}

TEST_CASE("the mouse pointer shows what a press with the modifier keys held does", "[unit]")
{
	Fixture f;
	Rml::Context& context = f.window.context();
	const Rml::Element* area = f.document.QuerySelector(".event-area");
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	const auto pointer = [area] { return area->GetAttribute<std::string>("pointer", ""); };
	const auto shown = [&f]
	{
		f.window.context().Update();
		return f.ui.windows.cursor().name;
	};
	const auto moveTo = [&f, &context, lanes](double x, double y, int keys = 0)
	{
		context.ProcessMouseMove(
			static_cast<int>(lanes->GetAbsoluteLeft() + x), static_cast<int>(lanes->GetAbsoluteTop() + y), keys);
		f.step();
	};

	// The object selection tool with the tool modifier Split Event (Alt): over an event a click splits it, on an
	// empty spot of a lane a drag draws a part (reference manual pp. 250, 268). At a lower corner a drag still
	// resizes. Where Alt is also the copy modifier's, the copy pointer wins over the split one, as a press drags and
	// the drag copies the event (p. 270) (#1857).
	moveTo(200, 60, Rml::Input::KM_ALT);
	CHECK(pointer() == "copy");
	CHECK(shown() == "copy");
	moveTo(500, 60, Rml::Input::KM_ALT);
	CHECK(pointer() == "draw");
	moveTo(102, 75, Rml::Input::KM_ALT);
	CHECK(pointer() == "resize");
	// Shift adds the event to the selection, at its lower corner too; Ctrl there is Disable Snapping, which resizes.
	// (RmlUi sends a move only where the mouse moves.)
	moveTo(103, 75, Rml::Input::KM_SHIFT);
	CHECK(pointer() == "objectSelection");
	moveTo(102, 75, Rml::Input::KM_CTRL);
	CHECK(pointer() == "resize");
	moveTo(200, 60);
	CHECK(pointer() == "objectSelection");
	// Shared Copy's keys (Alt+Shift, also Set Cursor Position's) over an event show the copy pointer, as a press
	// drags it and the drag copies it.
	moveTo(201, 60, Rml::Input::KM_ALT | Rml::Input::KM_SHIFT);
	CHECK(pointer() == "copy");
	// With Shared Copy moved away, Alt+Shift is Set Cursor Position alone: a press locates, showing the arrow.
	f.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"dragDrop.sharedCopy", ""}}}});
	int cursorX = 200;
	REQUIRE(f.waitUntil(
		[&]
		{
			cursorX = cursorX == 200 ? 201 : 200;
			moveTo(cursorX, 60, Rml::Input::KM_ALT | Rml::Input::KM_SHIFT);
			return pointer() == "objectSelection";
		}));
	moveTo(cursorX == 200 ? 201 : 200, 60);
	CHECK(pointer() == "objectSelection");

	// Alt going down and up while the mouse rests changes it at once.
	f.automation.key(std::nullopt, "Alt", ui::KeyAction::Down);
	f.step();
	CHECK(pointer() == "copy");
	CHECK(shown() == "copy");
	f.automation.key(std::nullopt, "Alt", ui::KeyAction::Up);
	f.step();
	CHECK(pointer() == "objectSelection");
	CHECK(shown().empty());
	// Both Alt keys down, one up: the other still holds Alt, which the window system's modifiers say too.
	context.ProcessKeyDown(Rml::Input::KI_LMENU, Rml::Input::KM_ALT);
	context.ProcessKeyDown(Rml::Input::KI_RMENU, Rml::Input::KM_ALT);
	context.ProcessKeyUp(Rml::Input::KI_LMENU, Rml::Input::KM_ALT);
	f.step();
	CHECK(pointer() == "copy");
	context.ProcessKeyUp(Rml::Input::KI_RMENU, 0);
	f.step();
	CHECK(pointer() == "objectSelection");
	// So does Cmd, which is Ctrl for the tool modifiers on macOS, when Ctrl goes up; a move without them ends both.
	f.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"select.splitEvent", "ctrl"}}}});
	int x = 200;
	REQUIRE(f.waitUntil(
		[&]
		{
			x = x == 200 ? 201 : 200; // moves, without walking to the event's edge
			moveTo(x, 60, Rml::Input::KM_CTRL);
			return pointer() == "split";
		}));
	moveTo(x == 200 ? 201 : 200, 60);
	CHECK(pointer() == "objectSelection");
	context.ProcessKeyDown(Rml::Input::KI_LMETA, Rml::Input::KM_META);
	context.ProcessKeyDown(Rml::Input::KI_LCONTROL, Rml::Input::KM_META | Rml::Input::KM_CTRL);
	context.ProcessKeyUp(Rml::Input::KI_LCONTROL, Rml::Input::KM_META);
	f.step();
	CHECK(pointer() == "split");
	moveTo(x, 60);
	CHECK(pointer() == "objectSelection");
	context.ProcessKeyUp(Rml::Input::KI_LMETA, 0);

	// Ctrl and Alt, Slip Event Content's, over an event show where a drag moves its content (#2905).
	moveTo(x == 200 ? 201 : 200, 60, Rml::Input::KM_CTRL | Rml::Input::KM_ALT);
	CHECK(pointer() == "resize");

	// The tool modifiers are the user's: with Split Event on Ctrl and Alt, Alt alone splits nothing, and the drag
	// copies instead, Alt being the copy modifier's.
	f.call("settings.set",
		{{"key", "ui.toolModifiers"}, {"value", {{"select.splitEvent", "ctrl+alt"}, {"select.slipContent", ""}}}});
	REQUIRE(f.waitUntil(
		[&]
		{
			x = x == 200 ? 201 : 200;
			moveTo(x, 60, Rml::Input::KM_CTRL | Rml::Input::KM_ALT);
			return pointer() == "copy";
		}));
	moveTo(x == 200 ? 201 : 200, 60, Rml::Input::KM_ALT);
	CHECK(pointer() == "copy");
	// Other tools keep theirs.
	f.display.setTool(ui::Tool::Draw);
	moveTo(x, 60, Rml::Input::KM_CTRL | Rml::Input::KM_ALT);
	CHECK(pointer() == "draw");
}

TEST_CASE("the pointer stays the drag's while it leaves the lanes, and stops following once the mouse is out", "[unit]")
{
	Fixture f;
	Rml::Context& context = f.window.context();
	const Rml::Element* area = f.document.QuerySelector(".event-area");
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	Rml::Element* ruler = f.document.QuerySelector("ruler");
	const auto pointer = [area] { return area->GetAttribute<std::string>("pointer", ""); };
	const auto shown = [&f]
	{
		f.window.context().Update();
		return f.ui.windows.cursor().name;
	};
	const auto moveTo = [&f, &context](float x, float y)
	{
		context.ProcessMouseMove(static_cast<int>(x), static_cast<int>(y), 0);
		f.step();
	};
	const float rulerY = ruler->GetAbsoluteTop() + (ruler->GetClientHeight() / 2);

	// A drag of the draw tool from the lanes over the ruler shows the draw tool's pointer all the way.
	f.display.setTool(ui::Tool::Draw);
	moveTo(lanes->GetAbsoluteLeft() + 500, lanes->GetAbsoluteTop() + 60);
	CHECK(shown() == "tool-draw");
	context.ProcessMouseButtonDown(0, 0);
	f.step();
	moveTo(lanes->GetAbsoluteLeft() + 550, rulerY);
	CHECK(shown() == "tool-draw");
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	CHECK(shown().empty()); // up over the ruler: its own, the OS's arrow

	// Out of the lanes, changes to the view or the tool don't change the pointer for where the mouse was.
	f.display.setTool(ui::Tool::ObjectSelection);
	moveTo(lanes->GetAbsoluteLeft() + 298, lanes->GetAbsoluteTop() + 60);
	CHECK(pointer() == "resize");
	moveTo(lanes->GetAbsoluteLeft() + 298, rulerY);
	f.display.setTool(ui::Tool::Split);
	f.step();
	CHECK(pointer() == "resize");
	// Back over the lanes, it follows again.
	moveTo(lanes->GetAbsoluteLeft() + 298, lanes->GetAbsoluteTop() + 60);
	CHECK(pointer() == "split");
	CHECK(shown() == "tool-split");
}

TEST_CASE("a right click selects the event under the mouse only where a press selects events", "[unit]")
{
	Fixture f;
	const auto rightClick = [&f](double x, double y)
	{
		f.automation.click(std::nullopt, f.at(x, y), ui::MouseButton::Right, 1, {});
		f.step();
	};
	// The object selection tool selects it, for the context menu to act on.
	rightClick(200, 60);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	f.display.select({});
	// The range selection tool leaves events unselected, with a range or without.
	f.display.setTool(ui::Tool::RangeSelection);
	rightClick(200, 60);
	CHECK(f.display.selection().empty());
	f.drag(150, 60, 250, 60);
	REQUIRE(f.display.range().has_value());
	const ui::RangeSelection range = f.display.range().value_or(ui::RangeSelection{});
	rightClick(225, 20);
	CHECK(f.display.selection().empty());
	REQUIRE(f.display.range().has_value());
	CHECK(f.display.range().value_or(ui::RangeSelection{}).start == range.start);
	// Combined, so does a lane's upper half, where a press selects a range; its lower half selects events.
	f.display.setTool(ui::Tool::ObjectSelection);
	f.display.select({}); // the other tool took over the range's events
	f.display.setCombineSelectionTools(true);
	rightClick(200, 45);
	CHECK(f.display.selection().empty());
	rightClick(200, 75);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	// There, as a press would, it ends a range, which the context menu would act on instead of the event.
	f.display.select({});
	f.drag(150, 45, 250, 45);
	REQUIRE(f.display.range().has_value());
	rightClick(200, 75);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	CHECK(!f.display.range().has_value());
}

TEST_CASE("the object selection tool selects with a rectangle and sets the cursor with Alt and Shift", "[unit]")
{
	Fixture f;
	// A rectangle from an empty spot across both events selects them; another one replaces the selection, with Ctrl
	// it adds to it.
	f.drag(50, 5, 400, 75);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event, f.part});
	f.drag(50, 45, 120, 75);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	f.drag(50, 5, 230, 20, {"ctrl"});
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event, f.part});
	CHECK(!f.document.QuerySelector(".tool-rectangle")->IsClassSet("shown"));
	// Alt, Shift and a click moves the project cursor there (the tool modifier Set Cursor Position), on an event too.
	f.click(500, 60, {"alt", "shift"});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 5.0; }));
	f.click(150, 60, {"alt", "shift"});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 1.5; }));
	CHECK(f.parts().size() == 1);
	f.display.setSizing(ui::SizingMode::MoveContents);
	CHECK(f.display.sizing() == ui::SizingMode::MoveContents);
}

TEST_CASE("the split tool splits where it clicks, with Alt into equal pieces", "[unit]")
{
	Fixture f;
	f.display.setTool(ui::Tool::Split);
	f.click(150, 60); // the part from 1 to 3 seconds at 1.5
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 3 * g_quarter);
	// Alt at 2 seconds in the piece from 1.5 to 3: pieces of half a second, at 2 and 2.5.
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[1].events.size() == 2; }));
	f.click(200, 60, {"alt"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 4; }));
	std::vector<int64_t> starts;
	for (const Json& part : f.parts())
		starts.push_back(part.at("position").get<int64_t>());
	std::sort(starts.begin(), starts.end());
	CHECK(starts == std::vector<int64_t>{2 * g_quarter, 3 * g_quarter, 4 * g_quarter, 5 * g_quarter});
	// With snap on beats, a click at 2.2 seconds in the audio event (2 to 2.5) goes to its start: nothing to split.
	f.call("snap.set", {{"on", true}, {"grid", "beat"}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().on; }));
	f.click(220, 20);
	f.call("project.get");
	f.step();
	CHECK(f.audioEvents().size() == 1);
	// The tool modifiers are a user setting: here Ctrl splits repeatedly, into pieces of a tenth of a second.
	f.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"split.splitRepeated", "ctrl"}}}});
	f.call("snap.set", {{"on", false}});
	REQUIRE(f.waitUntil([&f] { return !f.display.snap().on; }));
	f.click(210, 20, {"ctrl"});
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 5; }));
}

TEST_CASE("the glue tool glues an event to the next one, with Alt to all that follow", "[unit]")
{
	Fixture f;
	f.call("event.split", {{"events", {f.part}}, {"positions", {60000, 72000, 96000}}}); // 1.25, 1.5 and 2 s
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[1].events.size() == 4; }));
	f.display.setTool(ui::Tool::Glue);
	f.click(110, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[1].events.size() == 3; }));
	f.click(110, 60, {"alt"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 1; }));
	CHECK(f.parts()[0].at("length") == 4 * g_quarter);
}

TEST_CASE("the erase tool deletes what it clicks, with Alt everything after it on the track", "[unit]")
{
	Fixture f;
	f.display.setTool(ui::Tool::Erase);
	f.click(225, 20);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().empty(); }));
	const Json midi = f.call("project.get").at("tracks")[1];
	f.call("midiPart.add", {{"track", midi.at("id")}, {"position", 8 * g_quarter}, {"length", g_quarter}});
	f.call("midiPart.add", {{"track", midi.at("id")}, {"position", 0}, {"length", g_quarter}});
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[1].events.size() == 3; }));
	f.click(150, 60, {"alt"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 1; }));
	CHECK(f.parts()[0].at("position") == 0);
}

TEST_CASE("the mute tool mutes and unmutes with a click and mutes with a rectangle", "[unit]")
{
	Fixture f;
	f.display.setTool(ui::Tool::Mute);
	f.click(150, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("mute") == true; }));
	REQUIRE(f.waitUntil([&f] { return f.lanes("muted-events")[1].events.size() == 1; }));
	f.click(150, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("mute") == false; }));
	REQUIRE(f.waitUntil([&f] { return f.lanes("muted-events")[1].events.empty(); }));
	f.drag(50, 5, 400, 75);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("mute") == true && f.audioEvents()[0].at("mute") == true; }));
}

TEST_CASE("the color tool colors events, takes a color with Alt and steps through the color set", "[unit]")
{
	Fixture f;
	f.call("project.set",
		{{"colors", {{{"name", "Warm"}, {"color", "#e04020"}}, {{"name", "Cold"}, {"color", "#2040e0"}}}}});
	f.call("track.set", {{"track", f.audioEvents()[0].at("track")}, {"color", "#30a060"}});
	// Alt takes colors from the display's project, which follows the engine's a step later: the waits below are for it.
	const auto shownColor = [&f](const char* list) { return f.display.project().at(list)[0].at("color"); };
	const Json audioTrack = f.audioEvents()[0].at("track");
	REQUIRE(f.waitUntil(
		[&f, &audioTrack]
		{
			const Json& tracks = f.display.project().at("tracks");
			return f.display.project().at("colors").size() == 2 &&
				std::any_of(tracks.begin(), tracks.end(), [&audioTrack](const Json& track)
					{ return track.at("id") == audioTrack && track.at("color") == "#30a060"; });
		}));
	int toolColors = 0;
	f.display.onToolColor([&toolColors] { ++toolColors; });
	std::vector<std::pair<float, float>> panes;
	f.display.onChooseColor([&panes](float x, float y) { panes.emplace_back(x, y); });
	const Rml::Element* root = f.document.GetElementById("display");
	f.run("tool.color");
	CHECK(f.display.tool() == ui::Tool::Color);

	// At first the color set's first color; a click gives it to the event (reference manual pp. 114-115).
	CHECK(f.display.toolColor() == "#e04020");

	// Alt on an event without a color of its own, on a track with the default color, has no color to take.
	f.display.stepToolColor(1);
	f.click(150, 60, {"alt"});
	CHECK(f.display.toolColor() == "#2040e0");
	CHECK(f.parts()[0].at("color").is_null());
	f.display.stepToolColor(-1);

	f.click(150, 60);
	REQUIRE(f.waitUntil([&shownColor] { return shownColor("midiParts") == "#e04020"; }));
	CHECK(f.parts()[0].at("color") == "#e04020");
	CHECK(f.audioEvents()[0].at("color").is_null());

	// Alt takes an event's own color (p. 114).
	f.display.stepToolColor(1);
	f.click(150, 60, {"alt"});
	CHECK(f.display.toolColor() == "#e04020");

	// Alt takes the track's color from an event that has none of its own.
	f.click(225, 20, {"alt"});
	CHECK(f.display.toolColor() == "#30a060");
	CHECK(root->GetAttribute<std::string>("tool-color", "") == "#30a060");
	CHECK(toolColors > 0);
	CHECK(f.audioEvents()[0].at("color").is_null());

	// A click on a selected event colors the selection.
	f.display.select({f.event, f.part});
	f.click(225, 20);
	REQUIRE(f.waitUntil(
		[&f] { return f.parts()[0].at("color") == "#30a060" && f.audioEvents()[0].at("color") == "#30a060"; }));

	// The wheel's steps: from a color outside the set to its first, then on through it and around its ends.
	f.display.stepToolColor(1);
	CHECK(f.display.toolColor() == "#e04020");
	f.display.stepToolColor(1);
	CHECK(f.display.toolColor() == "#2040e0");
	f.display.stepToolColor(1);
	CHECK(f.display.toolColor() == "#e04020");
	f.display.stepToolColor(-1);
	CHECK(f.display.toolColor() == "#2040e0");

	// Ctrl selects the event and asks for the Choose Event Color pane where it was clicked; nothing elsewhere.
	f.display.select({});
	f.click(150, 60, {"ctrl"});
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	REQUIRE(panes.size() == 1);
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	CHECK(std::abs(panes[0].first - (lanes->GetAbsoluteLeft() + 150)) < 1.0F);
	CHECK(std::abs(panes[0].second - (lanes->GetAbsoluteTop() + 60)) < 1.0F);
	f.click(700, 60, {"ctrl"});
	CHECK(panes.size() == 1);
	CHECK(f.parts()[0].at("color") == "#30a060");
}

TEST_CASE(
	"the zoom tool zooms in where it clicks, out with Alt, onto a rectangle, and back with a double click", "[unit]")
{
	Fixture f;
	f.display.setTool(ui::Tool::Zoom);
	const ui::TimelineView before = f.display.view();
	f.click(300, 60); // 3 seconds stay under the mouse
	CHECK(f.display.view().scale == before.scale / 2);
	CHECK(std::abs(f.display.view().start + (300 * f.display.view().scale) - 3.0) < 1e-9);
	f.click(300, 60, {"alt"});
	CHECK(f.display.view().scale == before.scale);
	CHECK(std::abs(f.display.view().start - before.start) < 1e-9);
	// A rectangle from 1 to 3 seconds shows them across.
	f.drag(100, 30, 300, 70);
	CHECK(std::abs(f.display.view().start - 1.0) < 1e-9);
	CHECK(std::abs(f.display.visibleLength() - 2.0) < 1e-9);
	// A double click undoes the last zoom; its first click's zoom in isn't left to redo.
	f.click(500, 60, {}, 2);
	CHECK(f.display.view().scale == before.scale);
	CHECK(std::abs(f.display.view().start - before.start) < 1e-9);
	// Alt and a double click redoes it (reference manual p. 104), and there is nothing more to redo.
	f.click(500, 60, {"alt"}, 2);
	CHECK(std::abs(f.display.view().start - 1.0) < 1e-9);
	CHECK(std::abs(f.display.visibleLength() - 2.0) < 1e-9);
	CHECK(!f.display.redoZoom());
}

TEST_CASE("with Horizontal Zooming Only off, the zoom tool's rectangle zooms the track heights too", "[unit]")
{
	Fixture f;
	f.call("track.add", {{"type", "midi"}});
	f.call("track.add", {{"type", "midi"}});
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 4; }));
	f.display.setTool(ui::Tool::Zoom);
	const ui::TimelineView before = f.display.view();
	// On by default: across only.
	f.drag(100, 40, 300, 120);
	CHECK(f.display.view().trackZoom == 1.0);
	CHECK(f.display.undoZoom());
	f.call("settings.set", {{"key", "ui.zoomToolHorizontalOnly"}, {"value", false}});
	f.step();
	// From 1 to 3 seconds, and from 40 to 120 dp down: those 80 dp fill the lanes' height, in one zoom step.
	f.drag(100, 40, 300, 120);
	const double height = f.document.QuerySelector("event-lanes.events")->GetClientHeight();
	CHECK(std::abs(f.display.view().start - 1.0) < 1e-9);
	CHECK(std::abs(f.display.visibleLength() - 2.0) < 1e-9);
	CHECK(std::abs(f.display.view().trackZoom - (height / 80.0)) < 1e-6);
	CHECK(std::abs(f.display.view().top - (40.0 * f.display.view().trackZoom)) < 1e-6);
	CHECK(f.display.undoZoom());
	CHECK(f.display.view().trackZoom == 1.0);
	CHECK(f.display.view().top == 0.0);
	CHECK(f.display.view().scale == before.scale);
}

TEST_CASE(
	"the draw tool draws parts on MIDI and audio tracks, snapped; the line tool waits for automation tracks", "[unit]")
{
	Fixture f;
	f.display.setTool(ui::Tool::Draw);
	// From 4 to 5.5 seconds: eight quarters on, three long.
	f.drag(400, 60, 550, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 8 * g_quarter);
	CHECK(f.parts()[1].at("length") == 3 * g_quarter);
	REQUIRE(f.waitUntil(
		[&f] { return f.display.selection() == std::vector<uint64_t>{f.parts()[1].at("id").get<uint64_t>()}; }));
	// With snap on bars, from 6.3 to 9.6 seconds: the bars from 6 to 10. A click draws the bar there.
	f.call("snap.set", {{"on", true}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().on; }));
	f.drag(630, 60, 960, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	CHECK(f.parts()[2].at("position") == 12 * g_quarter);
	CHECK(f.parts()[2].at("length") == 8 * g_quarter);
	f.click(50, 60);
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 4; }));
	CHECK(f.parts()[3].at("position") == 0);
	CHECK(f.parts()[3].at("length") == 4 * g_quarter);
	// Audio parts on audio tracks (#471): from 4 to 5.5 seconds snaps to the bars from 4 to 6.
	f.drag(400, 20, 550, 20);
	REQUIRE(f.waitUntil([&f] { return f.audioParts().size() == 1; }));
	CHECK(f.audioParts()[0].at("position") == 192000);
	CHECK(f.audioParts()[0].at("length") == 96000);
	// So does the object selection tool with Alt (reference manual p. 250): from 6.9 to 8.1 seconds, the bars 6 to 8.
	f.display.setTool(ui::Tool::ObjectSelection);
	f.drag(690, 20, 810, 20, {"alt"});
	REQUIRE(f.waitUntil([&f] { return f.audioParts().size() == 2; }));
	CHECK(f.audioParts()[1].at("position") == 288000);
	CHECK(f.audioParts()[1].at("length") == 96000);
	// The line tool draws on automation tracks (#121).
	f.display.setTool(ui::Tool::Line);
	f.display.setLineMode(ui::LineMode::Sine);
	CHECK(f.display.lineMode() == ui::LineMode::Sine);
	CHECK(f.document.GetElementById("display")->GetAttribute<std::string>("line-mode", "") == "sine");
	f.drag(630, 60, 960, 60);
	f.call("project.get");
	f.step();
	CHECK(f.parts().size() == 4);
	CHECK(f.audioEvents().size() == 1);
	CHECK(f.audioParts().size() == 2);
}

TEST_CASE("Events to Part and Dissolve Part act on the selected audio events and parts", "[unit]")
{
	Fixture f;
	f.click(225, 20);
	REQUIRE(f.display.selection() == std::vector<uint64_t>{f.event});
	f.run("audio.eventsToPart");
	REQUIRE(f.waitUntil([&f] { return f.audioParts().size() == 1; }));
	const auto part = f.audioParts()[0].at("id").get<uint64_t>();
	CHECK(f.audioEvents()[0].at("part") == part);
	// The part is shown and selected; its event isn't one of its own any more.
	REQUIRE(f.waitUntil([&f, part] { return f.display.selection() == std::vector<uint64_t>{part}; }));
	CHECK(f.lanes("events")[0].events.size() == 1);
	f.run("audio.dissolvePart");
	REQUIRE(f.waitUntil([&f] { return f.audioParts().empty(); }));
	CHECK(f.audioEvents()[0].at("part") == 0);
	REQUIRE(f.waitUntil([&f] { return f.display.selection() == std::vector<uint64_t>{f.event}; }));
	// Neither does anything to a MIDI part.
	f.click(150, 60);
	f.run("audio.eventsToPart");
	f.run("audio.dissolvePart");
	f.call("project.get");
	f.step();
	CHECK(f.audioParts().empty());
	CHECK(f.parts().size() == 1);
}

TEST_CASE("Snap Point to Cursor leaves out a selected audio part, which has no snap point", "[unit]")
{
	Fixture f;
	const Json track = f.audioEvents()[0].at("track");
	const auto part = f.call("audioPart.add", {{"track", track}, {"position", 100000}, {"length", 48000}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[0].events.size() == 2; }));
	f.call("transport.locate", {{"position", 108000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 2.25; }));
	f.display.select({f.event, part});
	f.run("edit.snapPointToCursor");
	CHECK(f.waitUntil([&f] { return f.audioEvents()[0].at("snapPoint") == 12000; }));
}

TEST_CASE("the play tool auditions the pressed audio track until it is released, or scrubs it", "[unit]")
{
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
	f.call("audio.start");
	const auto audio = f.call("project.get").at("tracks")[0].at("id").get<uint64_t>();
	std::vector<Json> auditions;
	const ui::Subscription subscription =
		f.binding.on("audition.changed", [&auditions](const engine::Event& event) { auditions.push_back(event.data); });
	const auto modes = [&auditions]
	{
		std::vector<std::string> result;
		result.reserve(auditions.size());
		for (const Json& audition : auditions)
			result.push_back(audition.at("mode").get<std::string>());
		return result;
	};
	f.display.setTool(ui::Tool::Play);
	CHECK(f.display.playMode() == ui::PlayMode::Play);
	CHECK(f.document.GetElementById("display")->GetAttribute<std::string>("play-mode", "") == "play");

	// A click on the audio lane at 3 seconds auditions its track from there until the release; the transport stays.
	f.click(300, 10);
	REQUIRE(f.waitUntil([&modes] { return modes() == std::vector<std::string>{"play", "off"}; }));
	CHECK(auditions[0].at("track") == audio);
	CHECK(f.call("transport.get").at("playing") == false);
	CHECK(f.call("transport.get").at("position") == 0);
	// On the MIDI lane it does nothing.
	f.click(300, 60);
	f.step();
	CHECK(auditions.size() == 2);

	// Scrubbing: a drag from 2.2 to 2.4 seconds scrubs the track and moves the cursor along.
	f.display.setPlayMode(ui::PlayMode::Scrub);
	CHECK(f.document.GetElementById("display")->GetAttribute<std::string>("play-mode", "") == "scrub");
	f.drag(220, 10, 240, 10);
	REQUIRE(f.waitUntil([&modes] { return modes().size() >= 4 && modes().back() == "off"; }));
	CHECK(modes()[2] == "scrub");
	CHECK(f.call("transport.get").at("position") == 115200);
	CHECK(f.call("transport.get").at("playing") == false);
	CHECK(f.parts().size() == 1); // nothing edited
	CHECK(f.audioEvents().size() == 1);

	// Only an audio event's lower corners resize it (reference manual p. 268): a drag from the upper part of its right
	// edge to 2.3 seconds scrubs the track and moves the cursor, as anywhere else, and leaves the event's length.
	auditions.clear();
	f.drag(248, 10, 230, 10);
	REQUIRE(f.waitUntil([&modes] { return modes().size() >= 2 && modes().back() == "off"; }));
	CHECK(modes()[0] == "scrub");
	CHECK(auditions[0].at("track") == audio);
	CHECK(f.call("transport.get").at("position") == 110400);
	CHECK(f.audioEvents()[0].at("length") == 24000);

	// At its lower right corner it resizes the event and scrubs along: the right edge 20 dp further makes it a fifth
	// of a second longer, and the event's clip is scrubbed, not the track, so the cursor stays.
	auditions.clear();
	f.drag(248, 30, 268, 30);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("length") == 24000 + 9600; }));
	REQUIRE(f.waitUntil([&modes] { return modes().size() >= 2 && modes().back() == "off"; }));
	CHECK(modes()[0] == "scrub");
	CHECK(auditions[0].at("track") == 0);
	CHECK(f.call("transport.get").at("position") == 110400);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});

	// A click there without a drag is no click of the object selection tool: with the tool modifier Split Event (Alt)
	// it doesn't split the event, with Set Cursor Position (Alt+Shift) it doesn't move the cursor.
	REQUIRE(f.waitUntil([&f] { return std::abs(f.lanes("events")[0].events[0].end() - 2.7) < 1e-6; }));
	f.click(268, 30, {"alt"});
	f.click(268, 30, {"alt", "shift"});
	REQUIRE(f.waitUntil([&modes] { return modes().size() >= 6 && modes().back() == "off"; }));
	CHECK(f.audioEvents().size() == 1);
	CHECK(f.audioEvents()[0].at("length") == 24000 + 9600);
	CHECK(f.call("transport.get").at("position") == 110400);
}

TEST_CASE("the play tool's resize in scrub mode plays the clip at the dragged edge", "[unit]")
{
	Fixture f;
	f.call("audio.setDevice", {{"captureSeconds", 1}}); // the dummy device, which keeps what it plays
	// A take silent for its first half second and a constant 0.5 after it, and an event of its first half second
	// at the project's start.
	const test::TempDir dir;
	test::Audio take;
	take.channels = 1;
	take.sampleRate = 48000;
	take.samples.assign(48000, 0.5f);
	std::fill(take.samples.begin(), take.samples.begin() + 24000, 0.0f);
	const std::filesystem::path file = dir.path() / "take.wav";
	test::writeWav(file, take);
	const Json media = f.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const auto track = f.call("project.get").at("tracks")[0].at("id").get<uint64_t>();
	const auto event =
		f.call("audioEvent.add", {{"track", track}, {"clip", clip.at("id")}, {"position", 0}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[0].events.size() == 2; }));
	f.display.setTool(ui::Tool::Play);
	f.display.setPlayMode(ui::PlayMode::Scrub);

	// Its end dragged out by a fifth of a second at its lower right corner, over the take's hidden audio, where the
	// track plays nothing yet: while the button is held, the device plays the take's 0.5.
	f.automation.press(std::nullopt, f.at(48, 30), ui::MouseButton::Left);
	f.step();
	f.automation.move(std::nullopt, f.at(68, 30));
	f.step();
	// The preview of the resize shows it 0.7 seconds long once the edge's scrub is on its way.
	REQUIRE(f.waitUntil(
		[&f]
		{
			const auto& events = f.lanes("events")[0].events;
			return std::any_of(events.begin(), events.end(),
				[](const ui::TimeSpan& shown) { return shown.start == 0.0 && std::abs(shown.end() - 0.7) < 1e-6; });
		}));
	// The scrub plays at most 0.1 seconds, a block of the render once the engine has it.
	int64_t rendered = 0;
	size_t heard = 0;
	while (heard < 480 && rendered < 48000) // at least 0.01 seconds, within the second captured
	{
		f.call("audio.render", {{"frames", 4800}});
		const auto played = f.call("audio.capture", {{"channel", 0}, {"start", rendered}, {"frames", 4800}})
								.at("samples")
								.get<std::vector<float>>();
		heard = static_cast<size_t>(std::count(played.begin(), played.end(), 0.5f));
		rendered += 4800;
		f.step();
	}
	CHECK(heard >= 480);
	f.automation.release(std::nullopt, f.at(68, 30), ui::MouseButton::Left);
	f.step();
	REQUIRE(f.waitUntil(
		[&f, event]
		{
			for (const Json& shown : f.audioEvents())
				if (shown.at("id") == event)
					return shown.at("length") == 24000 + 9600;
			return false;
		}));
	CHECK(f.call("transport.get").at("position") == 0);
}

TEST_CASE("the play tool in scrub mode resizes at an audio event's lower left corner, not on a narrow event", "[unit]")
{
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
	f.call("audio.start");
	const auto audio = f.call("project.get").at("tracks")[0].at("id").get<uint64_t>();
	const Json clip = f.audioEvents()[0].at("clip");
	f.call("audioEvent.set", {{"event", f.event}, {"offset", 4800}});
	std::vector<Json> auditions;
	const ui::Subscription subscription =
		f.binding.on("audition.changed", [&auditions](const engine::Event& event) { auditions.push_back(event.data); });
	const Rml::Element* area = f.document.QuerySelector(".event-area");
	const auto pointer = [area] { return area->GetAttribute<std::string>("pointer", ""); };
	const auto moveTo = [&f](double x, double y)
	{
		f.automation.move(std::nullopt, f.at(x, y));
		f.step();
	};
	const auto scrubs = [&f]
	{
		Json found = Json::array();
		const Json log = f.call("engine.commandLog").at("commands");
		for (const Json& each : log)
			if (each.at("command") == "audition.scrub")
				found.push_back(each.at("parameters"));
		return found;
	};
	f.display.setTool(ui::Tool::Play);
	f.display.setPlayMode(ui::PlayMode::Scrub);
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioEvents")[0].at("offset") == 4800; }));

	// The lower left corner shows the resize pointer, the upper part of the left edge the play tool's.
	moveTo(202, 30);
	CHECK(pointer() == "resize");
	moveTo(202, 10);
	CHECK(pointer() == ui::toolName(ui::Tool::Play));

	// A drag from the lower left corner 20 dp to the right starts the event a fifth of a second later, and scrubs the
	// event's clip at its start, not the track: the first scrub is at the clip frame the event started at, its
	// offset, and the cursor stays.
	f.drag(202, 30, 222, 30);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("position") == 96000 + 9600; }));
	CHECK(f.audioEvents()[0].at("offset") == 4800 + 9600);
	CHECK(f.audioEvents()[0].at("length") == 24000 - 9600);
	REQUIRE(f.waitUntil([&auditions] { return auditions.size() >= 2 && auditions.back().at("mode") == "off"; }));
	CHECK(auditions[0].at("mode") == "scrub");
	CHECK(auditions[0].at("track") == 0);
	CHECK(auditions[0].at("clip") == clip);
	const Json first = scrubs();
	REQUIRE(first.size() == 1); // the log keeps the first of a run of scrubs
	CHECK(first[0].at("clip") == clip);
	CHECK(first[0].at("position") == 4800);
	CHECK(f.call("transport.get").at("position") == 0);

	// An event of 18 dp has no edges: its lower corners scrub the track, and move the cursor, as anywhere else.
	const auto narrow =
		f.call("audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", 288000}, {"length", 8640}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[0].events.size() == 2; }));
	moveTo(601, 30);
	CHECK(pointer() == ui::toolName(ui::Tool::Play));
	moveTo(617, 30);
	CHECK(pointer() == ui::toolName(ui::Tool::Play));
	auditions.clear();
	f.drag(617, 30, 627, 30);
	REQUIRE(f.waitUntil([&auditions] { return auditions.size() >= 2 && auditions.back().at("mode") == "off"; }));
	CHECK(auditions[0].at("mode") == "scrub");
	CHECK(auditions[0].at("track") == audio);
	CHECK(f.call("transport.get").at("position") == 627 * 480);
	for (const Json& shown : f.audioEvents())
		if (shown.at("id") == narrow)
			CHECK(shown.at("length") == 8640);
}

TEST_CASE("an event display that goes away while the play tool auditions ends the audition", "[unit]")
{
	// As when the project window closes during a press of the play tool, by a key command (#1136): the track mustn't
	// play on, neither what the play tool plays nor the scrub of a resize at an audio event's lower corner.
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
	f.call("audio.start");
	std::vector<std::string> modes;
	const ui::Subscription subscription = f.binding.on("audition.changed",
		[&modes](const engine::Event& event) { modes.push_back(event.data.at("mode").get<std::string>()); });
	const auto goesAway = [&f, &modes](ui::PlayMode mode, double x, double y, double toX)
	{
		// A display of its own, in front of the fixture's, in the same place.
		Rml::ElementDocument& document = f.load();
		document.PullToFront();
		auto display = std::make_unique<ui::EventDisplay>(
			f.engine, f.binding, f.reads, f.strings, *document.GetElementById("display"));
		REQUIRE(f.waitUntil(
			[&document]
			{
				const auto* lanes = dynamic_cast<ui::EventLanes*>(document.QuerySelector("event-lanes.events"));
				return lanes != nullptr && lanes->lanes().size() == 2 && !lanes->lanes()[0].events.empty();
			}));
		display->setTool(ui::Tool::Play);
		display->setPlayMode(mode);
		modes.clear();
		f.automation.press(std::nullopt, f.at(x, y), ui::MouseButton::Left);
		f.step();
		f.automation.move(std::nullopt, f.at(toX, y));
		f.step();
		REQUIRE(f.waitUntil([&modes] { return !modes.empty(); }));
		CHECK(modes.back() != "off");
		display.reset();
		CHECK(f.waitUntil([&modes] { return modes.back() == "off"; }));
		document.Close();
		f.automation.release(std::nullopt, f.at(toX, y), ui::MouseButton::Left);
		f.step();
	};
	goesAway(ui::PlayMode::Play, 300, 10, 300);
	goesAway(ui::PlayMode::Scrub, 220, 10, 240);
	goesAway(ui::PlayMode::Scrub, 248, 30, 268); // the resize at the event's lower right corner
}

TEST_CASE("the range selection tool selects ranges, snapped, by dragging and double clicking", "[unit]")
{
	Fixture f;
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto midi = tracks[1].at("id").get<uint64_t>();
	const Rml::Element* root = f.document.GetElementById("display");
	const auto range = [&f]
	{
		REQUIRE(f.display.range().has_value());
		return f.display.range().value_or(ui::RangeSelection{});
	};
	f.display.select({f.part});
	f.display.setTool(ui::Tool::RangeSelection);
	CHECK(f.display.selection().empty()); // the range tool selects ranges, not events
	// A drag from 1.5 seconds on the audio lane to 3.5 on the MIDI lane.
	f.drag(150, 10, 350, 70);
	REQUIRE(f.display.range().has_value());
	CHECK(range().start == 72000);
	CHECK(range().end == 168000);
	CHECK(range().tracks == std::vector<uint64_t>{audio, midi});
	CHECK(root->GetAttribute<std::string>("range", "") == "72000 168000");
	CHECK(root->GetAttribute<std::string>("range-tracks", "") == std::to_string(audio) + " " + std::to_string(midi));
	CHECK(f.document.QuerySelector(".range-selection")->IsClassSet("shown"));
	// A click is a range of no length there.
	f.click(500, 60);
	CHECK(range().start == 240000);
	CHECK(range().end == 240000);
	CHECK(range().tracks == std::vector<uint64_t>{midi});
	// A double click on an event selects its range; with Shift, one on another adds its range.
	f.click(150, 60, {}, 2);
	CHECK(range().start == 48000);
	CHECK(range().end == 144000);
	f.click(225, 20, {"shift"}, 2);
	CHECK(range().start == 48000);
	CHECK(range().end == 144000);
	CHECK(range().tracks == std::vector<uint64_t>{audio, midi});
	// Between events, the gap: on the audio lane from the start to the event at 2 seconds.
	f.click(100, 20, {}, 2);
	CHECK(range().start == 0);
	CHECK(range().end == 96000);
	CHECK(range().tracks == std::vector<uint64_t>{audio});
	// Snapped to bars: 0.7 to 3.3 seconds is 0 to 4. Alt and Shift take every track.
	f.call("snap.set", {{"on", true}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().on; }));
	f.drag(70, 60, 330, 60, {"alt", "shift"});
	CHECK(range().start == 0);
	CHECK(range().end == 192000);
	CHECK(range().tracks == std::vector<uint64_t>{audio, midi});
	// Another tool selects the events in the range instead.
	f.display.setTool(ui::Tool::ObjectSelection);
	CHECK(!f.display.range().has_value());
	CHECK(!f.document.QuerySelector(".range-selection")->IsClassSet("shown"));
	CHECK(root->GetAttribute<std::string>("range", "").empty());
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event, f.part});
}

TEST_CASE("with the selection tools combined, a lane's upper half selects ranges and its lower half events", "[unit]")
{
	Fixture f;
	const auto range = [&f]
	{
		REQUIRE(f.display.range().has_value());
		return f.display.range().value_or(ui::RangeSelection{});
	};
	f.display.setCombineSelectionTools(true);
	f.drag(150, 45, 250, 50);
	REQUIRE(f.display.range().has_value());
	CHECK(range().start == 72000);
	CHECK(range().end == 120000);
	f.click(150, 75);
	CHECK(!f.display.range().has_value());
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	f.drag(150, 75, 250, 75);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 4 * g_quarter; }));
	// The pointer shows which: the range selection tool's over the upper half.
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	const auto pointerAt = [&f, lanes](double x, double y)
	{
		f.window.context().ProcessMouseMove(
			static_cast<int>(lanes->GetAbsoluteLeft() + x), static_cast<int>(lanes->GetAbsoluteTop() + y), 0);
		f.step();
		return f.document.QuerySelector(".event-area")->GetAttribute<std::string>("pointer", "");
	};
	CHECK(pointerAt(150, 5) == "rangeSelection");
	CHECK(pointerAt(150, 35) == "objectSelection");
	// A lane less than two rows high has no upper half for ranges: a drag there is a rectangle (p. 253), and the
	// pointer the object selection tool's.
	f.display.setTrackHeight(f.call("project.get").at("tracks")[0].at("id").get<uint64_t>(), 30.0);
	CHECK(pointerAt(150, 6) == "objectSelection");
	f.drag(150, 5, 250, 10);
	CHECK(!f.display.range().has_value());
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});
}

TEST_CASE("with Snap to Zero Crossing, a range's edges move to zero crossings of the audio", "[unit]")
{
	// A sine that crosses zero every 100 frames, in an audio event from 6 to 7 seconds playing from frame 30.
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "sine.wav";
	test::Audio sine;
	for (int frame = 0; frame < 96000; ++frame)
		sine.samples.push_back(static_cast<float>(0.5 * std::sin(frame * 3.14159265358979323846 / 100.0)));
	test::writeWav(file, sine);
	Fixture f;
	const uint64_t audio = f.call("project.get").at("tracks")[0].at("id").get<uint64_t>();
	const Json media =
		f.call("media.add", {{"path", file.u8string()}, {"sampleRate", 48000}, {"channels", 1}, {"length", 96000}})
			.at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip");
	f.call("audioEvent.add",
		{{"track", audio}, {"clip", clip.at("id")}, {"position", 288000}, {"offset", 30}, {"length", 48000}});
	f.call("snap.set", {{"zeroCrossing", true}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().zeroCrossing && f.lanes("events")[0].events.size() == 2; }));
	f.display.setTool(ui::Tool::RangeSelection);
	// From 6.1 to 6.5 seconds, frames 4830 and 24030 of the file: the crossings at 4800 and 24000.
	const auto range = [&f] { return f.display.range().value_or(ui::RangeSelection{}); };
	f.drag(610, 20, 650, 20);
	REQUIRE(f.waitUntil([&range] { return range().start == 292770; }));
	CHECK(range().end == 311970);
	// Where no audio plays, the range stays as dragged.
	const auto answered = [&f] { return f.binding.waiting("snap.zeroCrossings") == 0; };
	f.drag(750, 20, 800, 20);
	REQUIRE(f.waitUntil(answered));
	CHECK(range().start == 360000);
	CHECK(range().end == 384000);
	// A click's empty range too: 6.2 seconds is frame 9630, the crossing at 9600.
	f.click(620, 20);
	REQUIRE(f.waitUntil([&range] { return range().start == 297570; }));
	CHECK(range().end == 297570);
	// A double click's range of an event keeps the event's edges; of a gap, those of the events around it.
	f.click(650, 20, {}, 2);
	REQUIRE(f.waitUntil(answered));
	CHECK(range().start == 288000);
	CHECK(range().end == 336000);
	f.click(500, 20, {}, 2);
	REQUIRE(f.waitUntil(answered));
	CHECK(range().start == 120000);
	CHECK(range().end == 288000);
	// An edit right after the release waits for the answer, and edits the range where its edges went: Crop Range
	// keeps frames 4800 to 24000 of the event.
	f.automation.drag(std::nullopt, f.at(610, 20), f.at(650, 20), {});
	REQUIRE(f.binding.waiting("snap.zeroCrossings") == 1);
	f.display.actions().at("edit.cropRange")();
	const auto cropped = [&f]
	{
		for (const Json& event : f.audioEvents())
			if (event.at("id") != f.event)
				return event;
		return Json::object();
	};
	REQUIRE(f.waitUntil([&cropped] { return cropped().value("offset", 0) != 30; }));
	CHECK(cropped().at("offset") == 4800);
	CHECK(cropped().at("length") == 19200);
}

TEST_CASE(
	"an edit that waits for a range's zero crossings edits that range, also when a press starts another", "[unit]")
{
	// As above: a sine crossing zero every 100 frames, in an audio event from 6 to 7 seconds playing from frame 30.
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "sine.wav";
	test::Audio sine;
	for (int frame = 0; frame < 96000; ++frame)
		sine.samples.push_back(static_cast<float>(0.5 * std::sin(frame * 3.14159265358979323846 / 100.0)));
	test::writeWav(file, sine);
	Fixture f;
	const uint64_t audio = f.call("project.get").at("tracks")[0].at("id").get<uint64_t>();
	const Json media =
		f.call("media.add", {{"path", file.u8string()}, {"sampleRate", 48000}, {"channels", 1}, {"length", 96000}})
			.at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip");
	f.call("audioEvent.add",
		{{"track", audio}, {"clip", clip.at("id")}, {"position", 288000}, {"offset", 30}, {"length", 48000}});
	f.call("snap.set", {{"zeroCrossing", true}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().zeroCrossing && f.lanes("events")[0].events.size() == 2; }));
	f.display.setTool(ui::Tool::RangeSelection);

	// Crop Range right after the release of a drag from 6.1 to 6.5 seconds, and a drag from 6.2 to 6.4 seconds before
	// the answer: the crop keeps frames 4800 to 24000 of the event, where the first range's edges went, not 9600 to
	// 19200.
	f.automation.drag(std::nullopt, f.at(610, 20), f.at(650, 20), {});
	REQUIRE(f.binding.waiting("snap.zeroCrossings") == 1);
	f.display.actions().at("edit.cropRange")();
	f.click(900, 60); // a press that starts a range elsewhere, as a drag in this one would drag its contents
	f.automation.drag(std::nullopt, f.at(620, 20), f.at(640, 20), {});
	const auto cropped = [&f]
	{
		for (const Json& event : f.audioEvents())
			if (event.at("id") != f.event)
				return event;
		return Json::object();
	};
	REQUIRE(f.waitUntil([&cropped] { return cropped().value("offset", 0) != 30; }));
	CHECK(cropped().at("offset") == 4800);
	CHECK(cropped().at("length") == 19200);
	// The second range is the one shown, at its zero crossings: 6.2 and 6.4 seconds are frames 9630 and 19230.
	const auto range = [&f] { return f.display.range().value_or(ui::RangeSelection{}); };
	REQUIRE(f.waitUntil([&range] { return range().start == 297570; }));
	CHECK(range().end == 307170);
}

TEST_CASE("with the Audio Segment Editing modifier, the range tool encompasses audio segments", "[unit]")
{
	// Reference manual pp. 248, 285: Ctrl+Shift with the Range Selection tool, a click on an audio event selects the
	// automatically detected segment under the mouse, and a drag from one segment to another encompasses them whole.
	Fixture f;
	const uint64_t audio = f.call("project.get").at("tracks")[0].at("id").get<uint64_t>();
	const uint64_t clip = f.call("project.get").at("clips")[0].at("id").get<uint64_t>();
	// The event plays from 2 to 2.5 seconds; hitpoints at clip frames 4800 and 14400 play at 2.1 and 2.3 seconds.
	f.call("clip.setHitpoints",
		{{"clip", clip},
			{"hitpoints",
				{{{"position", 4800}, {"peak", -6.0}, {"intensity", 1.0}},
					{{"position", 14400}, {"peak", -6.0}, {"intensity", 1.0}}}}});
	REQUIRE(f.waitUntil(
		[&f]
		{
			const Json hitpoints = f.display.project().at("clips")[0].at("hitpoints");
			return hitpoints.size() == 2 && hitpoints[0].at("active").get<bool>() &&
				hitpoints[1].at("active").get<bool>();
		}));
	f.display.setTool(ui::Tool::RangeSelection);
	const auto range = [&f] { return f.display.range().value_or(ui::RangeSelection{}); };
	// A click at 2.2 seconds, inside the segment from 2.1 to 2.3: that segment.
	f.click(220, 20, {"ctrl", "shift"});
	REQUIRE(f.display.range().has_value());
	CHECK(range().start == 100800);
	CHECK(range().end == 110400);
	CHECK(range().tracks == std::vector<uint64_t>{audio});
	// At 2.05 seconds, the segment from the event's start to the first hitpoint.
	f.click(205, 20, {"ctrl", "shift"});
	CHECK(range().start == 96000);
	CHECK(range().end == 100800);
	// At 2.45 seconds, the last segment.
	f.click(245, 20, {"ctrl", "shift"});
	CHECK(range().start == 110400);
	CHECK(range().end == 120000);
	// A drag from 2.2 to 2.4 seconds encompasses the segments it passes whole.
	f.drag(220, 20, 240, 20, {"ctrl", "shift"});
	CHECK(range().start == 100800);
	CHECK(range().end == 120000);
	// Without the modifier, a click there is a range of no length, as before.
	f.click(220, 20);
	CHECK(range().start == 105600);
	CHECK(range().end == 105600);
}

TEST_CASE(
	"with the Audio Segment Editing modifier, dragging a range's start or end moves it to a segment's edge", "[unit]")
{
	// Reference manual p. 288: hold the modifier and drag the start or end of the selection range to extend or reduce
	// it to the start or end of an audio segment.
	Fixture f;
	const uint64_t clip = f.call("project.get").at("clips")[0].at("id").get<uint64_t>();
	f.call("clip.setHitpoints",
		{{"clip", clip},
			{"hitpoints",
				{{{"position", 4800}, {"peak", -6.0}, {"intensity", 1.0}},
					{{"position", 14400}, {"peak", -6.0}, {"intensity", 1.0}}}}});
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("clips")[0].at("hitpoints").size() == 2; }));
	f.display.setTool(ui::Tool::RangeSelection);
	const auto range = [&f] { return f.display.range().value_or(ui::RangeSelection{}); };
	// A plain range from 2.1 to 2.4 seconds.
	f.drag(210, 20, 240, 20);
	REQUIRE(f.display.range().has_value());
	CHECK(range().start == 100800);
	CHECK(range().end == 115200);
	// Drag its end from 2.4 to 2.5 seconds with the modifier: to the segment's end at 2.5.
	f.drag(240, 20, 250, 20, {"ctrl", "shift"});
	CHECK(range().start == 100800);
	CHECK(range().end == 120000);
	// Drag its start from 2.1 towards 2.02 seconds with the modifier: to the nearest segment's start, at 2.0.
	f.drag(210, 20, 202, 20, {"ctrl", "shift"});
	CHECK(range().start == 96000);
	CHECK(range().end == 120000);
}

TEST_CASE("the volume handle at the top of a selection range drags the volume of the audio in it", "[unit]")
{
	// Reference manual p. 402: drag the event volume handle at the top of the selection range to change the volume
	// of the audio segments in it; range.volumeCurve is the engine command for it.
	Fixture f;
	const uint64_t audio = f.call("project.get").at("tracks")[0].at("id").get<uint64_t>();
	f.display.setTool(ui::Tool::RangeSelection);
	Rml::Element* handle = f.document.QuerySelector(".range-selection .range-volume");
	REQUIRE(handle != nullptr);
	CHECK_FALSE(handle->IsClassSet("shown"));
	// A range over the audio event, from 2.05 to 2.45 seconds, on the audio track only.
	f.drag(205, 20, 245, 20);
	const auto range = [&f] { return f.display.range().value_or(ui::RangeSelection{}); };
	REQUIRE(f.display.range().has_value());
	CHECK(range().start == 98400);
	CHECK(range().end == 117600);
	CHECK(range().tracks == std::vector<uint64_t>{audio});
	CHECK(handle->IsClassSet("shown"));
	// The handle at the top middle, at 2.25 seconds: a press there drags the volume, not the range's edge.
	Rml::Element* readout = f.document.QuerySelector(".volume-readout");
	REQUIRE(readout != nullptr);
	f.automation.press(std::nullopt, f.at(225, 2), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(225, 12));
	f.step();
	CHECK(readout->IsClassSet("shown"));
	CHECK(readout->GetInnerRML() == "-6.0 dB (-6.0)"); // 10 dp down the 40 dp range, from 0 dB half way up
	CHECK(range().start == 98400);                     // the range didn't move
	CHECK(range().end == 117600);
	f.automation.release(std::nullopt, f.at(225, 12), ui::MouseButton::Left);
	f.step();
	CHECK_FALSE(readout->IsClassSet("shown"));
	// The audio in the range plays at -6 dB there: a curve from clip frame 2400 to 21600.
	REQUIRE(f.waitUntil([&f] { return !f.audioEvents()[0].at("volumeCurve").empty(); }));
	bool atStart = false;
	bool atEnd = false;
	const Json curve = f.audioEvents()[0].at("volumeCurve");
	for (const Json& point : curve)
	{
		if (point.at("position") == 2400 && std::abs(point.at("volume").get<double>() + 6.0) < 0.1)
			atStart = true;
		if (point.at("position") == 21600 && std::abs(point.at("volume").get<double>() + 6.0) < 0.1)
			atEnd = true;
	}
	CHECK(atStart);
	CHECK(atEnd);
	// One undo step.
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").empty(); }));
	// A range over the MIDI track only crosses no audio, so it shows no handle.
	f.drag(205, 60, 245, 60);
	REQUIRE(f.display.range().has_value());
	CHECK(range().tracks == std::vector<uint64_t>{f.call("project.get").at("tracks")[1].at("id").get<uint64_t>()});
	CHECK_FALSE(handle->IsClassSet("shown"));
}

TEST_CASE("a press runs the edits still waiting for a range's zero crossings after two seconds on the range as it is",
	"[unit][slow]")
{
	// As above: a sine crossing zero every 100 frames, in an audio event from 6 to 7 seconds playing from frame 30.
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "sine.wav";
	test::Audio sine;
	for (int frame = 0; frame < 96000; ++frame)
		sine.samples.push_back(static_cast<float>(0.5 * std::sin(frame * 3.14159265358979323846 / 100.0)));
	test::writeWav(file, sine);
	// The flag that lets the busy command below go outlives the fixture, whose engine reads it until the command
	// returns: also when a REQUIRE fails before the press.
	std::atomic<bool> pressed{false};
	Fixture f;
	const uint64_t audio = f.call("project.get").at("tracks")[0].at("id").get<uint64_t>();
	const Json media =
		f.call("media.add", {{"path", file.u8string()}, {"sampleRate", 48000}, {"channels", 1}, {"length", 96000}})
			.at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip");
	f.call("audioEvent.add",
		{{"track", audio}, {"clip", clip.at("id")}, {"position", 288000}, {"offset", 30}, {"length", 48000}});
	f.call("snap.set", {{"zeroCrossing", true}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().zeroCrossing && f.lanes("events")[0].events.size() == 2; }));
	f.display.setTool(ui::Tool::RangeSelection);
	// A command that keeps the engine busy until the test lets it go after the press, so that the zero crossings
	// answer only after the press gave up on them, however slow the machine.
	f.engine.registerCommand(
		{"test.busy", 1, "Waits for the press.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&pressed](engine::CommandContext&)
		{
			const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (!pressed && std::chrono::steady_clock::now() < until)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			return Json::object();
		});
	f.engine.post("test.busy");

	// Crop Range right after the release of a drag from 6.1 to 6.5 seconds, then a press: the crop keeps frames 4830
	// to 24030 of the event, the range as dragged.
	f.automation.drag(std::nullopt, f.at(610, 20), f.at(650, 20), {});
	REQUIRE(f.binding.waiting("snap.zeroCrossings") == 1);
	f.display.actions().at("edit.cropRange")();
	REQUIRE(f.binding.holding());
	f.click(620, 20);
	CHECK(!f.binding.holding());
	pressed = true;
	const auto cropped = [&f]
	{
		for (const Json& event : f.audioEvents())
			if (event.at("id") != f.event)
				return event;
		return Json::object();
	};
	REQUIRE(f.waitUntil([&cropped] { return cropped().value("offset", 0) != 30; }));
	CHECK(cropped().at("offset") == 4830);
	CHECK(cropped().at("length") == 19200);
}

TEST_CASE("an action that waits for zero crossings does nothing once its event display is gone", "[unit]")
{
	Fixture f;
	// A second event display, whose action waits for an awaited query that the binding hasn't handed on yet.
	Rml::Element* element = f.document.AppendChild(f.document.CreateElement("div"));
	auto other = std::make_unique<ui::EventDisplay>(f.engine, f.binding, f.reads, f.strings, *element);
	// Its action toggles Snap, a command that would show in the command log.
	bool answered = false;
	const Json snap = f.call("snap.get").at("on");
	f.binding.sendAwaited(
		"snap.get", Json::object(), [&answered](const engine::Result& /*result*/) { answered = true; });
	other->actions().at("edit.snap")();
	REQUIRE(f.binding.holding());
	other.reset();
	CHECK(f.binding.settle(std::chrono::seconds(10)));
	CHECK(answered);
	CHECK(!f.binding.holding());
	CHECK(f.call("snap.get").at("on") == snap);
	const Json log = f.call("engine.commandLog").at("commands");
	CHECK(std::none_of(log.begin(), log.end(), [](const Json& entry) { return entry.at("command") == "snap.set"; }));
}

TEST_CASE("the object selection tool with Alt draws an empty MIDI part on an empty spot", "[unit]")
{
	Fixture f;
	// From 4 to 5.5 seconds on the MIDI lane (reference manual pp. 250-251), rather than a rectangle.
	f.drag(400, 60, 550, 60, {"alt"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 8 * g_quarter);
	CHECK(f.parts()[1].at("length") == 3 * g_quarter);
	REQUIRE(f.waitUntil(
		[&f] { return f.display.selection() == std::vector<uint64_t>{f.parts()[1].at("id").get<uint64_t>()}; }));
}

TEST_CASE("Ctrl and a drag moves or copies events only across or only up and down", "[unit]")
{
	Fixture f;
	const Json from = f.parts()[0].at("track");
	const Json midi = f.call("track.add", {{"type", "midi"}}).at("track");
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 3; }));
	// Mostly across: the part moves a second later and stays on its track, though the mouse ends a lane lower.
	f.drag(150, 60, 250, 100, {"ctrl"});
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 4 * g_quarter; }));
	CHECK(f.parts()[0].at("track") == from);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	// Mostly down: onto the track below, at the same time, though the mouse ends 20 dp later.
	f.drag(250, 60, 270, 100, {"ctrl"});
	REQUIRE(f.waitUntil([&f, &midi] { return f.parts()[0].at("track") == midi.at("id"); }));
	CHECK(f.parts()[0].at("position") == 4 * g_quarter);
	// With Alt too, a copy two seconds later on the same track, though the mouse ends lower.
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[2].events.size() == 1; })); // once the display shows it
	f.restrictedCopy(250, 100, 450, 130);
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 8 * g_quarter);
	CHECK(f.parts()[1].at("track") == midi.at("id"));
	// Ctrl and a click still takes a selected event out of the selection.
	REQUIRE(f.waitUntil([&f] { return f.display.selection().size() == 1 && f.display.selection()[0] != f.part; }));
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[2].events.size() == 2; }));
	f.click(450, 100, {"ctrl"});
	CHECK(f.display.selection().empty());
	// On an event that isn't selected, it copies that one alone.
	f.display.select({f.event});
	f.restrictedCopy(300, 100, 500, 105);
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	CHECK(f.parts()[2].at("position") == 8 * g_quarter);
	CHECK(f.audioEvents().size() == 1);
}

TEST_CASE("an Alt drag restricted with Ctrl mostly up or down copies only onto a track it can land on", "[unit]")
{
	Fixture f;
	const Json below = f.call("track.add", {{"type", "midi"}}).at("track");
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 3; }));
	const auto steps = [&f] { return f.call("history.get").at("steps").size(); };
	const size_t before = steps();

	// Mostly down onto the MIDI track below: a copy at the same time, selected.
	f.display.select({f.part});
	f.step();
	f.restrictedCopy(150, 60, 160, 100);
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("track") == below.at("id"));
	CHECK(f.parts()[1].at("position") == 2 * g_quarter);
	REQUIRE(f.waitUntil([&f] { return f.display.selection().size() == 1 && f.display.selection()[0] != f.part; }));
	CHECK(steps() == before + 1);

	// Mostly down but staying on its own track: nothing, not a copy on top of the original.
	f.display.select({f.part});
	f.step();
	f.restrictedCopy(150, 60, 152, 65);
	f.step();
	CHECK(f.parts().size() == 2);
	CHECK(steps() == before + 1);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});

	// Mostly up onto the audio track: its type doesn't fit, so nothing.
	f.restrictedCopy(150, 60, 152, 20);
	f.step();
	CHECK(f.parts().size() == 2);
	CHECK(steps() == before + 1);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
}

TEST_CASE("a press becomes a move of events only after the drag delay", "[unit]")
{
	Fixture f;
	Rml::Context& context = f.window.context();
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	REQUIRE(lanes != nullptr);
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true); // RmlUi's time stands still but for advance()
	const auto move = [&context, lanes](double x, double y, int keys = 0)
	{
		context.ProcessMouseMove(
			static_cast<int>(lanes->GetAbsoluteLeft() + x), static_cast<int>(lanes->GetAbsoluteTop() + y), keys);
	};
	const auto previewStart = [&f] { return f.lanes("selected-events")[1].events.at(0).start; };

	// Pressed, dragged and released at once: a click, which selects the part and leaves it where it is.
	move(150, 60);
	context.ProcessMouseButtonDown(0, 0);
	move(250, 60);
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	f.run("edit.mute"); // after the move, if the click had sent one
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("mute") == true; }));
	CHECK(f.parts()[0].at("position") == 2 * g_quarter);
	clock->advance(1.0); // no double click with the next press

	// The same with Ctrl, though the mouse moved a little: a click, which takes the part out of the selection.
	move(150, 60, Rml::Input::KM_CTRL);
	context.ProcessMouseButtonDown(0, Rml::Input::KM_CTRL);
	move(155, 60, Rml::Input::KM_CTRL);
	context.ProcessMouseButtonUp(0, Rml::Input::KM_CTRL);
	f.step();
	CHECK(f.display.selection().empty());
	clock->advance(1.0);
	// Resizing doesn't wait: the audio event's right edge 20 dp further at once.
	move(248, 20);
	context.ProcessMouseButtonDown(0, 0);
	move(268, 20);
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("length") == 24000 + 9600; }));
	clock->advance(1.0);
	f.display.select({f.part});

	// Held past the delay, the drag shows where the part goes and moves it there.
	move(150, 60);
	context.ProcessMouseButtonDown(0, 0);
	move(250, 60);
	f.step();
	CHECK(std::abs(previewStart() - 1.0) < 1e-9);
	clock->advance(0.5);
	move(252, 60);
	f.step();
	CHECK(previewStart() > 1.5);
	move(250, 60);
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 4 * g_quarter; }));
	clock->freeze(false);
}

TEST_CASE("a selection on several tracks moves and copies onto other tracks of their types", "[unit]")
{
	Fixture f;
	const Json from = f.parts()[0].at("track");
	const Json firstAudio = f.audioEvents()[0].at("track");
	const Json audio = f.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json midi = f.call("track.add", {{"type", "midi"}}).at("track");
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 4; }));
	const auto undo = [&f] { return f.call("history.get").at("steps").size(); };
	const size_t before = undo();
	f.display.select({f.event, f.part});

	// A lane down would put the audio event on a MIDI track and the part on an audio track: they only move later.
	f.drag(150, 60, 250, 100);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 4 * g_quarter; }));
	CHECK(f.parts()[0].at("track") == from);
	CHECK(f.audioEvents()[0].at("position") == 96000 + 48000);

	// Two lanes down, each onto the track of its type there, in one undo step.
	f.drag(250, 60, 250, 140);
	REQUIRE(f.waitUntil([&f, &midi] { return f.parts()[0].at("track") == midi.at("id"); }));
	CHECK(f.audioEvents()[0].at("track") == audio.at("id"));
	CHECK(f.parts()[0].at("position") == 4 * g_quarter);
	CHECK(f.audioEvents()[0].at("position") == 96000 + 48000);
	CHECK(undo() == before + 2);

	// Alt and a drag two lanes up copies both back onto the first two tracks, and selects the copies.
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[3].events.size() == 1; })); // once the display shows it
	f.drag(250, 140, 250, 60, {"alt"});
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2 && f.audioEvents().size() == 2; }));
	CHECK(f.parts()[1].at("track") == from);
	CHECK(f.audioEvents()[1].at("track") == firstAudio);
	std::vector<uint64_t> copies{f.audioEvents()[1].at("id").get<uint64_t>(), f.parts()[1].at("id").get<uint64_t>()};
	std::sort(copies.begin(), copies.end());
	REQUIRE(f.waitUntil([&f, &copies] { return f.display.selection() == copies; }));
	CHECK(undo() == before + 3);
}

TEST_CASE("the drag delay is the editing.dragDelay setting", "[unit]")
{
	Fixture f;
	Rml::Context& context = f.window.context();
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	REQUIRE(lanes != nullptr);
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	const auto move = [&context, lanes](double x, double y)
	{
		context.ProcessMouseMove(
			static_cast<int>(lanes->GetAbsoluteLeft() + x), static_cast<int>(lanes->GetAbsoluteTop() + y), 0);
	};
	const auto previewStart = [&f]
	{
		const auto& events = f.lanes("selected-events")[1].events;
		return events.empty() ? 0.0 : events.at(0).start;
	};
	const auto reset = [&f]
	{
		f.display.select({f.part});
		f.step();
	};

	// 0 ms: the drag starts at once, without RmlUi's clock advancing.
	f.call("settings.set", {{"key", "editing.dragDelay"}, {"value", 0}});
	f.step();
	reset();
	move(150, 60);
	context.ProcessMouseButtonDown(0, 0);
	move(250, 60);
	f.step();
	CHECK(previewStart() > 1.5);
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") != 2 * g_quarter; }));
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 2 * g_quarter; }));

	// 400 ms: the drag waits for that long on RmlUi's clock.
	f.call("settings.set", {{"key", "editing.dragDelay"}, {"value", 400}});
	f.step();
	reset();
	move(150, 60);
	context.ProcessMouseButtonDown(0, 0);
	move(250, 60);
	f.step();
	CHECK(std::abs(previewStart() - 1.0) < 1e-9);
	clock->advance(0.3);
	move(251, 60);
	f.step();
	CHECK(std::abs(previewStart() - 1.0) < 1e-9);
	clock->advance(0.15);
	move(250, 60);
	f.step();
	CHECK(previewStart() > 1.5);
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") != 2 * g_quarter; }));
}

TEST_CASE("a click on an event right after a scripted drag is a single click", "[unit]")
{
	Fixture f;
	uint64_t opened = 0;
	f.display.onOpenEditor([&opened](const std::vector<uint64_t>& parts) { opened = parts.at(0); });
	// The drag starts on the part, so RmlUi's clock moves on for the drag delay and stays there: the click at the
	// same point is a click of its own, not a double click that opens the part's editor.
	f.drag(150, 60, 150, 60);
	f.click(150, 60);
	CHECK(opened == 0);
	CHECK(f.parts().size() == 1);
}

TEST_CASE("the Constraint Direction tool modifier restricts drags", "[unit]")
{
	Fixture f;
	const Json from = f.parts()[0].at("track");
	const Json below = f.call("track.add", {{"type", "midi"}}).at("track");
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 3; }));

	// With the setting changed to Shift, Ctrl no longer restricts: the drag goes across and down to the track below.
	f.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"dragDrop.constraintDirection", "shift"}}}});
	f.step();
	f.display.select({f.part});
	f.step();
	f.drag(150, 60, 250, 100, {"ctrl"});
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 4 * g_quarter; }));
	CHECK(f.parts()[0].at("track") == below.at("id"));

	// Shift now restricts: mostly across, the drag stays on its track even though the mouse ends a track higher.
	f.display.select({f.part});
	f.step();
	f.drag(250, 100, 350, 60, {"shift"});
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 6 * g_quarter; }));
	CHECK(f.parts()[0].at("track") == below.at("id"));

	// Empty turns the restriction off: Ctrl and mostly across moves onto the other track too.
	f.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"dragDrop.constraintDirection", ""}}}});
	f.step();
	f.display.select({f.part});
	f.step();
	f.drag(350, 100, 450, 60, {"ctrl"});
	REQUIRE(f.waitUntil([&f, &from] { return f.parts()[0].at("track") == from; }));
	CHECK(f.parts()[0].at("position") == 8 * g_quarter);
}

TEST_CASE("the arrow keys' commands select the event before or after on its track", "[unit]")
{
	Fixture f;
	const Json midi = f.parts()[0].at("track");
	const uint64_t later =
		f.call("midiPart.add", {{"track", midi}, {"position", 8 * g_quarter}, {"length", 2 * g_quarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[1].events.size() == 2; }));
	using Ids = std::vector<uint64_t>;

	// Without a selection, nothing.
	f.run("edit.selectNext");
	CHECK(f.display.selection().empty());
	// Along the track, and no further than its ends.
	f.display.select({f.part});
	f.run("edit.selectNext");
	CHECK(f.display.selection() == Ids{later});
	CHECK(f.document.GetElementById("display")->GetAttribute<std::string>("selection", "") == std::to_string(later));
	f.run("edit.selectNext");
	CHECK(f.display.selection() == Ids{later});
	f.run("edit.selectPrevious");
	CHECK(f.display.selection() == Ids{f.part});
	f.run("edit.selectPrevious");
	CHECK(f.display.selection() == Ids{f.part});
}

TEST_CASE("the arrow keys scroll the event they select into view", "[unit]")
{
	Fixture f;
	const Json midi = f.parts()[0].at("track");
	const uint64_t later =
		f.call("midiPart.add", {{"track", midi}, {"position", 12 * g_quarter}, {"length", 2 * g_quarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[1].events.size() == 2; }));

	// Selecting the later event while it is to the left of the view scrolls to its start.
	f.display.select({f.part});
	f.display.scrollTo(20.0);
	f.run("edit.selectNext");
	CHECK(f.display.selection() == std::vector<uint64_t>{later});
	CHECK(std::abs(f.display.view().start - 6.0) < 1e-9);
	// Selecting an earlier event to the right of the view scrolls so that its end shows.
	f.display.zoomTo(0.0, 2.0);
	f.display.select({later});
	f.run("edit.selectPrevious");
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	CHECK(std::abs(f.display.view().start - 1.0) < 1e-9);

	// Its lane scrolls into view vertically too.
	for (int i = 0; i < 20; ++i)
		f.call("track.add", {{"type", "midi"}});
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 22; }));
	const double laneTop = f.display.laneTops()[1];
	f.display.scrollVertically(laneTop + 1.0);
	REQUIRE(f.display.view().top > laneTop);
	f.display.select({f.part});
	f.run("edit.selectNext");
	CHECK(f.display.selection() == std::vector<uint64_t>{later});
	CHECK(std::abs(f.display.view().top - laneTop) < 1e-9);

	// Up and Down's first event on a track scrolls into view too.
	f.display.select({});
	f.display.zoomTo(0.0, 2.0);
	f.display.scrollTo(20.0);
	f.display.selectFirstOn(midi.get<uint64_t>());
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	CHECK(std::abs(f.display.view().start - 1.0) < 1e-9);
}

namespace
{
	// The fixture's audio track, in a folder of its own, and its MIDI track in a folder, unfolded or folded: the
	// folder's lane, the first one, 0 to 40 dp down, has a folder part from 1 to 3 seconds with the event and the part,
	// and one from 5 to 6 seconds with a later part. A part from 1 to 3 seconds on a MIDI track below isn't in the
	// folder.
	struct FolderFixture : Fixture
	{
		explicit FolderFixture(bool folded)
		{
			const Json tracks = call("project.get").at("tracks");
			const auto audio = tracks[0].at("id").get<uint64_t>();
			const auto midi = tracks[1].at("id").get<uint64_t>();
			later = add(midi, 10 * g_quarter, 2 * g_quarter);
			outside = add(call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>(), 2 * g_quarter,
				4 * g_quarter);
			const Json inner = call("track.add", {{"type", "folder"}, {"tracks", {audio}}}).at("track").at("id");
			folder = call("track.add", {{"type", "folder"}, {"tracks", {inner, midi}}, {"index", 0}})
						 .at("track")
						 .at("id")
						 .get<uint64_t>();
			REQUIRE(waitUntil([this] { return display.laneTracks().size() == 5; }));
			if (folded)
				display.setHiddenTracks({inner.get<uint64_t>(), audio, midi});
			REQUIRE(waitUntil(
				[this, folded] { return display.laneTracks().size() == (folded ? 2U : 5U) && !parts(0).empty(); }));
			REQUIRE(display.laneTracks().front() == folder);
		}

		uint64_t add(uint64_t track, int64_t position, int64_t length)
		{
			return call("midiPart.add", {{"track", track}, {"position", position}, {"length", length}})
				.at("part")
				.at("id")
				.get<uint64_t>();
		}

		// The folder parts on a lane.
		std::vector<ui::EventDisplay::FolderPart> parts(size_t lane) const
		{
			std::vector<ui::EventDisplay::FolderPart> found;
			for (const ui::EventDisplay::FolderPart& each : display.folderParts())
				if (each.lane == lane)
					found.push_back(each);
			return found;
		}

		Json object(const char* kind, uint64_t id)
		{
			const Json project = call("project.get");
			for (const Json& item : project.at(kind))
				if (item.at("id") == id)
					return item;
			return {};
		}

		size_t steps() { return call("history.get").at("steps").size(); }

		uint64_t folder = 0;
		uint64_t later = 0;
		uint64_t outside = 0;
	};
}

TEST_CASE("a folder part is selected, moved, copied, resized and deleted as one", "[unit]")
{
	FolderFixture f(GENERATE(false, true));
	const std::vector<uint64_t> contents = {f.event, f.part};
	REQUIRE(f.parts(0).size() == 2);
	CHECK(f.parts(0)[0].events == contents);
	CHECK(f.parts(0)[1].events == std::vector<uint64_t>{f.later});
	// The engine says the same.
	const Json engine = f.call("track.folderParts", {{"track", f.folder}}).at("parts");
	REQUIRE(engine.size() == 2);
	CHECK(engine[0] == Json({{"start", 48000}, {"end", 144000}, {"events", contents}}));

	// A click selects what it contains and shows the part selected; Ctrl adds the other one and takes it out.
	f.click(110, 20);
	CHECK(f.display.selection() == contents);
	REQUIRE(f.lanes("selected-events")[0].events.size() == 1);
	CHECK(f.lanes("selected-events")[0].events[0].start == 1.0);
	CHECK(f.lanes("selected-events")[0].events[0].length == 2.0);
	f.click(550, 20, {"ctrl"});
	CHECK(f.display.selection().size() == 3);
	f.click(550, 20, {"ctrl"});
	CHECK(f.display.selection() == contents);
	f.click(450, 20); // between the two
	CHECK(f.display.selection().empty());

	// A drag moves all of it, a second later here, in one undo step, and onto no other track.
	const size_t before = f.steps();
	f.drag(150, 20, 250, 60);
	REQUIRE(f.waitUntil([&f] { return f.object("midiParts", f.part).at("position") == 4 * g_quarter; }));
	CHECK(f.object("audioEvents", f.event).at("position") == 144000);
	CHECK(f.object("midiParts", f.later).at("position") == 10 * g_quarter);
	CHECK(f.object("midiParts", f.outside).at("position") == 2 * g_quarter);
	CHECK(f.steps() == before + 1);
	CHECK(f.display.selection() == contents);
	// The display shows each edit before it is undone, so that the next press finds the folder part where it was.
	REQUIRE(f.waitUntil([&f] { return f.parts(0)[0].start == 2.0; }));
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return f.parts(0).size() == 2 && f.parts(0)[0].start == 1.0; }));

	// With Alt a copy of all of it.
	f.drag(150, 20, 750, 20, {"alt"});
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 2 && f.Fixture::parts().size() == 4; }));
	CHECK(f.steps() == before + 1);
	CHECK(f.audioEvents()[1].at("position") == 96000 + (6 * 48000));
	CHECK(f.Fixture::parts()[3].at("position") == 14 * g_quarter);
	REQUIRE(f.waitUntil([&f] { return f.parts(0).size() == 3; }));
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return f.parts(0).size() == 2; }));

	// The lower right corner resizes them, each end as far.
	f.drag(297, 35, 347, 35);
	REQUIRE(f.waitUntil([&f] { return f.object("midiParts", f.part).at("length") == 5 * g_quarter; }));
	CHECK(f.object("audioEvents", f.event).at("length") == 48000);
	CHECK(f.steps() == before + 1);
	REQUIRE(f.waitUntil([&f] { return f.parts(0)[0].end == 3.5; }));
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return f.parts(0)[0].end == 3.0; }));

	// Delete.
	f.click(110, 20);
	f.run("edit.delete");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().empty(); }));
	CHECK(f.object("midiParts", f.part).is_null());
	CHECK(f.object("midiParts", f.later).is_object());
	CHECK(f.object("midiParts", f.outside).is_object());
	CHECK(f.steps() == before + 1);
}

TEST_CASE("the tools split, mute and erase a folder part, and a double click opens its contents", "[unit]")
{
	FolderFixture f(GENERATE(false, true));
	const size_t before = f.steps();
	// Alt and a click splits what it contains there, at 2.25 seconds; so does the split tool, at 1.5 only the part.
	f.click(225, 20, {"alt"});
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 2 && f.Fixture::parts().size() == 4; }));
	CHECK(f.object("midiParts", f.outside).at("length") == 4 * g_quarter);
	CHECK(f.steps() == before + 1);
	REQUIRE(f.waitUntil([&f] { return f.parts(0)[0].events.size() == 4; }));
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return f.parts(0)[0].events.size() == 2; }));
	f.display.setTool(ui::Tool::Split);
	f.click(150, 20);
	REQUIRE(f.waitUntil([&f] { return f.Fixture::parts().size() == 4; }));
	CHECK(f.audioEvents().size() == 1);
	REQUIRE(f.waitUntil([&f] { return f.parts(0)[0].events.size() == 3; }));
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return f.parts(0)[0].events.size() == 2; }));

	// The mute tool mutes all of it, and unmutes it when all of it is muted.
	f.display.setTool(ui::Tool::Mute);
	const auto muted = [&f](bool event, bool part)
	{
		return f.object("audioEvents", f.event).at("mute") == event &&
			f.object("midiParts", f.part).at("mute") == part && f.object("midiParts", f.outside).at("mute") == false;
	};
	f.call("event.set", {{"events", {f.event}}, {"mute", true}});
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioEvents")[0].at("mute") == true; }));
	f.click(130, 20);
	REQUIRE(f.waitUntil([&muted] { return muted(true, true); }));
	REQUIRE(f.waitUntil([&f, steps = f.steps()]
		{ return f.display.project().at("midiParts")[0].at("mute") == true && f.steps() == steps; }));
	f.click(170, 20);
	REQUIRE(f.waitUntil([&muted] { return muted(false, false); }));

	// A double click opens the MIDI parts in their editor and the audio event in the sample editor.
	f.display.setTool(ui::Tool::ObjectSelection);
	std::vector<uint64_t> parts;
	uint64_t sample = 0;
	f.display.onOpenEditor([&parts](const std::vector<uint64_t>& opened) { parts = opened; });
	f.display.onOpenSampleEditor([&sample](uint64_t opened) { sample = opened; });
	f.click(200, 20, {}, 2);
	CHECK(parts == std::vector<uint64_t>{f.part});
	CHECK(sample == f.event);

	// The eraser.
	f.display.setTool(ui::Tool::Erase);
	f.click(280, 20);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().empty(); }));
	CHECK(f.Fixture::parts().size() == 2);
}

TEST_CASE("the color tool, the eraser with Delete Later Events, a right click and the range selection tool take a "
		  "folder part whole",
	"[unit]")
{
	FolderFixture f(GENERATE(false, true));
	const std::vector<uint64_t> contents = {f.event, f.part};
	// A right click selects what it contains, for the context menu; one on a selected part leaves the selection.
	const auto rightClick = [&f](double x, double y)
	{
		f.automation.click(std::nullopt, f.at(x, y), ui::MouseButton::Right, 1, {});
		f.step();
	};
	rightClick(110, 20);
	CHECK(f.display.selection() == contents);
	f.run("edit.selectAll");
	rightClick(110, 20);
	CHECK(f.display.selection().size() == 4);
	f.display.select({});

	// The color tool colors all of it, and with Ctrl selects it and asks for a color.
	f.call("project.set", {{"colors", {{{"name", "Warm"}, {"color", "#e04020"}}}}});
	REQUIRE(f.waitUntil([&f] { return f.display.toolColor() == "#e04020"; }));
	int panes = 0;
	f.display.onChooseColor([&panes](float, float) { ++panes; });
	f.display.setTool(ui::Tool::Color);
	f.click(130, 20, {"ctrl"});
	CHECK(panes == 1);
	CHECK(f.display.selection() == contents);
	f.display.select({});
	const size_t before = f.steps();
	f.click(130, 20);
	REQUIRE(f.waitUntil([&f] { return f.object("audioEvents", f.event).at("color") == "#e04020"; }));
	CHECK(f.object("midiParts", f.part).at("color") == "#e04020");
	CHECK(f.object("midiParts", f.later).at("color").is_null());
	CHECK(f.object("midiParts", f.outside).at("color").is_null());
	CHECK(f.steps() == before + 1);

	// A double click of the range selection tool selects its range on the folder.
	f.display.setTool(ui::Tool::RangeSelection);
	f.click(110, 20, {}, 2);
	REQUIRE(f.display.range().has_value());
	const ui::RangeSelection range = f.display.range().value_or(ui::RangeSelection{});
	CHECK(range.start == 48000);
	CHECK(range.end == 144000);
	CHECK(range.tracks == std::vector<uint64_t>{f.folder});

	// The eraser with Delete Later Events takes the folder part after it too, and nothing outside the folder.
	f.display.setTool(ui::Tool::Erase);
	f.click(110, 20, {"alt"});
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().empty(); }));
	REQUIRE(f.Fixture::parts().size() == 1);
	CHECK(f.Fixture::parts()[0].at("id") == f.outside);
	CHECK(f.steps() == before + 2);
}

TEST_CASE("Invert Phase, Snap Point to Cursor and Dissolve Part edit what a folder part contains", "[unit]")
{
	FolderFixture f(GENERATE(false, true));
	// An audio event at the same place on a track outside the folder, selected along with the folder part.
	const Json track = f.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto other =
		f.call("audioEvent.add",
			 {{"track", track}, {"clip", f.audioEvents()[0].at("clip")}, {"position", 96000}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioEvents").size() == 2; }));
	const bool both = GENERATE(false, true);
	CAPTURE(both);
	f.click(110, 20);
	if (both)
	{
		std::vector<uint64_t> selection = f.display.selection();
		selection.push_back(other);
		f.display.select(selection);
	}
	REQUIRE(f.display.selection().size() == (both ? 3 : 2));

	const auto inverted = [&f](uint64_t id) { return f.object("audioEvents", id).at("invertPhase") == true; };
	f.run("audio.invertPhase");
	REQUIRE(f.waitUntil([&] { return inverted(f.event); }));
	CHECK(inverted(other) == both);

	f.call("transport.locate", {{"position", 108000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 2.25; }));
	f.run("edit.snapPointToCursor");
	REQUIRE(f.waitUntil([&f] { return f.object("audioEvents", f.event).at("snapPoint") == 12000; }));
	CHECK(f.object("audioEvents", other).at("snapPoint").is_null() != both);

	// The audio events as audio parts, beside the MIDI part, which Dissolve Part leaves alone.
	const Json parts = {f.call("event.toPart", {{"events", {f.event}}}).at("events").at(0),
		f.call("event.toPart", {{"events", {other}}}).at("events").at(0)};
	const auto inside = parts.at(0).get<uint64_t>();
	REQUIRE(f.waitUntil(
		[&f, inside]
		{
			return f.display.project().at("audioParts").size() == 2 &&
				f.parts(0)[0].events == std::vector<uint64_t>{f.part, inside};
		}));
	f.click(700, 20);
	f.click(110, 20);
	if (both)
		f.display.select({f.part, inside, parts.at(1).get<uint64_t>()});
	f.run("audio.dissolvePart");
	REQUIRE(f.waitUntil([&f] { return f.object("audioEvents", f.event).at("part") == 0; }));
	CHECK(f.audioParts().size() == (both ? 0 : 1));
	CHECK(f.object("midiParts", f.part).is_object());
}

TEST_CASE("selected events that a folded folder hides show on its lane", "[unit]")
{
	FolderFixture f(false);
	const std::vector<uint64_t> tracks = f.display.laneTracks(); // the folder, the one in it, audio, MIDI, outside
	f.display.select({f.event});
	CHECK(f.lanes("selected-events")[0].events.empty()); // it shows on its own lane
	CHECK(f.lanes("selected-events")[2].events.size() == 1);

	// Folded with it selected, and with a command that selects only a part of the folder part.
	f.display.setHiddenTracks({tracks.at(1), tracks.at(2), tracks.at(3)});
	REQUIRE(f.waitUntil([&f] { return f.display.laneTracks().size() == 2; }));
	const auto shown = [&f](double start, double length)
	{
		const std::vector<ui::TimeSpan>& events = f.lanes("selected-events")[0].events;
		REQUIRE(events.size() == 1);
		CHECK(events[0].start == start);
		CHECK(events[0].length == length);
	};
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});
	shown(2.0, 0.5);
	f.call("transport.locate", {{"position", 72000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 1.5; }));
	f.run("edit.selectUnderCursor");
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part, f.outside});
	shown(1.0, 2.0);
	f.call("transport.set", {{"left", 96000}, {"right", 120000}});
	f.display.select({f.event, f.part}); // all of it: the folder part, once
	shown(1.0, 2.0);

	// With only the inner folder folded, on its lane and not on the outer one's.
	f.display.setHiddenTracks({tracks.at(2)});
	REQUIRE(f.waitUntil([&f] { return f.display.laneTracks().size() == 4; }));
	f.display.select({f.event});
	CHECK(f.lanes("selected-events")[0].events.empty());
	CHECK(f.lanes("selected-events")[1].events.size() == 1);
}

TEST_CASE("Group Editing takes the events that a folded folder in the group hides", "[unit]")
{
	FolderFixture f(false);
	const uint64_t audio = f.display.laneTracks().at(2);
	// A second audio track in the outer folder, with an event at the same place.
	const Json track =
		f.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"parent", f.folder}}).at("track").at("id");
	const auto twin =
		f.call("audioEvent.add",
			 {{"track", track}, {"clip", f.audioEvents()[0].at("clip")}, {"position", 96000}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	f.call("track.set", {{"track", f.folder}, {"groupEditing", true}});
	f.display.setHiddenTracks({audio});
	REQUIRE(f.waitUntil(
		[&f, twin]
		{
			const Json& tracks = f.display.project().at("tracks");
			const std::vector<ui::EventDisplay::FolderPart> parts = f.parts(0);
			return f.display.laneTracks().size() == 5 && !parts.empty() && parts[0].events.size() == 3 &&
				parts[0].events.back() == twin &&
				std::any_of(
					tracks.begin(), tracks.end(), [](const Json& each) { return each.value("groupEditing", false); });
		}));

	// A press on the folded folder's folder part, on the second lane, takes the twin along, and so does its drag.
	const std::vector<uint64_t> group = {f.event, twin};
	f.click(225, 60);
	CHECK(f.display.selection() == group);
	f.display.select({twin});
	CHECK(f.display.selection() == group);
	f.display.select({});
	f.drag(225, 60, 325, 60);
	REQUIRE(f.waitUntil([&f] { return f.object("audioEvents", f.event).at("position") == 144000; }));
	CHECK(f.object("audioEvents", twin).at("position") == 144000);
}

TEST_CASE("a folder part brings the groups of the events it contains, and slips its contents (#2905, #2908)", "[unit]")
{
	FolderFixture f(true);
	f.call("audioEvent.set", {{"event", f.event}, {"offset", 48000}});
	f.call("snap.set", {{"on", false}});
	f.call("event.group", {{"events", {f.part, f.outside}}});
	REQUIRE(f.waitUntil(
		[&f]
		{
			const Json& project = f.display.project();
			return project.at("audioEvents")[0].at("offset") == 48000 && !f.display.snap().on &&
				project.at("midiParts")[0].at("group") != 0;
		}));

	// The part below, on the second lane, is grouped with one in the folder part: they are selected and taken out
	// together, although a folded folder hides the other.
	const std::vector<uint64_t> all = {f.event, f.part, f.outside};
	f.click(110, 20);
	CHECK(f.display.selection() == all);
	f.click(150, 60, {"ctrl"});
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});
	f.click(110, 20);
	CHECK(f.display.selection() == all);

	// Ctrl, Alt and a drag slips what it contains, in one undo step.
	const size_t before = f.steps();
	f.drag(150, 20, 170, 20, {"ctrl", "alt"});
	REQUIRE(f.waitUntil([&f] { return f.object("audioEvents", f.event).at("offset") == 38400; }));
	CHECK(f.object("audioEvents", f.event).at("position") == 96000);
	CHECK(f.object("midiParts", f.part).at("position") == 2 * g_quarter);
	CHECK(f.steps() == before + 1);
}

TEST_CASE("folder parts follow the folder data setting, nested folders and Select All", "[unit]")
{
	FolderFixture f(true);
	// Everything the folder parts stand for is selected with the rest, and a rectangle over the lane takes it too.
	f.run("edit.selectAll");
	CHECK(f.display.selection().size() == 4);
	f.drag(50, 10, 320, 30);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event, f.part});
	// Unfolded, the selection stays, and the inner folder has a part of its own with the audio event.
	f.display.setHiddenTracks({});
	REQUIRE(f.waitUntil([&f] { return f.display.laneTracks().size() == 5; }));
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event, f.part});
	REQUIRE(f.parts(1).size() == 1);
	CHECK(f.parts(1)[0].events == std::vector<uint64_t>{f.event});
	f.click(700, 60);
	f.click(225, 60);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});
	// Folders that show no data have no parts to edit.
	f.call("settings.set", {{"key", "ui.folderData"}, {"value", "never"}});
	REQUIRE(f.waitUntil([&f] { return f.display.folderParts().empty(); }));
	f.click(110, 20);
	CHECK(f.display.selection().empty());
	CHECK(!engine::Client(f.engine).call("track.folderParts", {{"track", 12345}}).ok());
}

TEST_CASE("Cut Head and Cut Tail cut at the range, or at the cursor the selected events or everything", "[unit]")
{
	Fixture f;
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto steps = [&f] { return f.call("history.get").at("steps").size(); };
	f.call("transport.locate", {{"position", 108000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 2.25; }));

	// The selected event only, whose piece stays selected.
	f.display.select({f.event});
	const size_t before = steps();
	f.run("edit.cutHead");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("position") == 108000; }));
	CHECK(steps() == before + 1);
	CHECK(f.parts()[0].at("position") == 2 * g_quarter);
	const auto piece = f.audioEvents()[0].at("id").get<uint64_t>();
	REQUIRE(f.waitUntil([&f, piece] { return f.display.selection() == std::vector<uint64_t>{piece}; }));
	f.call("history.undo");

	// Without a selection, on every track: the part from 1 to 3 seconds and the event from 2 to 2.5 end at 2.25.
	f.display.select({});
	f.run("edit.cutTail");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("length") == 12000; }));
	CHECK(f.parts()[0].at("length") == (5 * g_quarter) / 2);
	f.call("history.undo");

	// With a range, what is left or right of it on its tracks.
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{100800, 115200, {audio}});
	f.run("edit.cutHead");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("position") == 100800; }));
	f.run("edit.cutTail");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("length") == 14400; }));
	CHECK(f.parts()[0].at("length") == 4 * g_quarter);
	CHECK(f.display.range().value_or(ui::RangeSelection{}).start == 100800); // ranges stay after edits
}

TEST_CASE("Fill Range from Clipboard fills the range, whose sides go to the cursor", "[unit]")
{
	Fixture f;
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	for (const char* id : {"edit.fillRange", "edit.leftSelectionSideToCursor", "edit.rightSelectionSideToCursor"})
		CHECK(!f.display.canRun(id));
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{96000, 120000, {audio}});
	CHECK(!f.display.canRun("edit.fillRange")); // nothing copied
	f.run("edit.copy");
	REQUIRE(f.waitUntil([&f] { return f.display.canRun("edit.fillRange"); }));

	// The cursor at 4 seconds: the right side goes there, then the left side past it, which makes it the right one.
	f.call("transport.locate", {{"position", 192000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 4.0; }));
	const auto range = [&f] { return f.display.range().value_or(ui::RangeSelection{}); };
	f.run("edit.rightSelectionSideToCursor");
	CHECK(range().start == 96000);
	CHECK(range().end == 192000);
	f.display.setRange(ui::RangeSelection{132000, 144000, {audio}});
	f.run("edit.leftSelectionSideToCursor");
	CHECK(range().start == 144000);
	CHECK(range().end == 192000);

	// Copies of 24000 samples, the last one of three cut.
	f.display.setRange(ui::RangeSelection{144000, 204000, {audio}});
	f.run("edit.fillRange");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 4; }));
	CHECK(f.audioEvents()[3].at("position") == 192000);
	CHECK(f.audioEvents()[3].at("length") == 12000);
}

TEST_CASE("All on Selected Tracks and Events under Cursor select on the selected tracks", "[unit]")
{
	Fixture f;
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto midi = tracks[1].at("id").get<uint64_t>();
	const auto later = f.call("midiPart.add", {{"track", midi}, {"position", 8 * g_quarter}, {"length", g_quarter}})
						   .at("part")
						   .at("id");
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[1].events.size() == 2; }));
	std::vector<uint64_t> selected;
	f.display.useTrackSelection([&selected] { return selected; });
	f.call("transport.locate", {{"position", 108000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 2.25; }));

	f.run("edit.selectOnSelectedTracks");
	CHECK(f.display.selection().empty());
	f.run("edit.selectUnderCursor"); // without a selected track on every track
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event, f.part});
	selected = {midi};
	f.run("edit.selectOnSelectedTracks");
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part, later.get<uint64_t>()});
	f.run("edit.selectUnderCursor");
	CHECK(f.display.selection() == std::vector<uint64_t>{f.part});

	// A selected folder brings the tracks inside it.
	const auto folder =
		f.call("track.add", {{"type", "folder"}, {"tracks", {audio}}}).at("track").at("id").get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.display.laneTracks().size() == 3; }));
	selected = {folder};
	f.run("edit.selectOnSelectedTracks");
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});
}

TEST_CASE("the edit commands edit the selection range, and paste pastes at its start", "[unit]")
{
	Fixture f;
	const std::map<std::string, std::function<void()>>& actions = f.display.actions();
	for (const char* id : {"edit.cut", "edit.copy", "edit.paste", "edit.cutTime", "edit.deleteTime", "edit.pasteTime",
			 "edit.insertSilence", "edit.splitRange", "edit.cropRange", "edit.globalCopy"})
		CHECK(actions.count(id) == 1);
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto midi = tracks[1].at("id").get<uint64_t>();

	// Without a range the range commands can't run, and paste can't before something is copied.
	for (const char* id : {"edit.cut", "edit.copy", "edit.cutTime", "edit.deleteTime", "edit.insertSilence",
			 "edit.splitRange", "edit.cropRange", "edit.paste", "edit.pasteTime", "edit.pasteAtOrigin"})
	{
		INFO(id);
		CHECK(!f.display.canRun(id));
	}
	CHECK(f.display.canRun("edit.globalCopy"));
	// A range with no length: everything but Split Range and the range's track nudges needs a length.
	f.display.setRange(ui::RangeSelection{96000, 96000, {audio, midi}});
	CHECK(f.display.canRun("edit.splitRange"));
	CHECK(f.display.canRun("edit.nudgeTopUp"));
	for (const char* id :
		{"edit.cut", "edit.copy", "edit.cutTime", "edit.deleteTime", "edit.insertSilence", "edit.cropRange"})
	{
		INFO(id);
		CHECK(!f.display.canRun(id));
	}

	// From 1.5 to 2.25 seconds on both tracks: split cuts the event at 2.25 and the part at both edges.
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{72000, 108000, {audio, midi}});
	CHECK(f.display.canRun("edit.cut"));
	CHECK(!f.display.canRun("edit.paste"));
	f.run("edit.splitRange");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	CHECK(f.audioEvents().size() == 2);
	f.call("history.undo");

	// Delete Time removes what is in the range and moves what follows back by 0.75 seconds.
	f.run("edit.deleteTime");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 3 * g_quarter);
	REQUIRE(f.audioEvents().size() == 1);
	CHECK(f.audioEvents()[0].at("position") == 72000);
	f.call("history.undo");

	// Cut leaves the gap; paste puts the range back at its start, on its first track and the one below.
	f.run("edit.cut");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.audioEvents().size() == 1);
	REQUIRE(f.waitUntil([&f] { return f.display.canRun("edit.paste"); }));
	CHECK(f.display.canRun("edit.pasteTime"));
	f.run("edit.paste");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	CHECK(f.audioEvents().size() == 2);
	CHECK(f.display.range().has_value()); // the range stays (reference manual p. 287)

	// Without a range, paste goes to the project cursor and selects what it pasted.
	f.display.setTool(ui::Tool::ObjectSelection);
	f.call("transport.locate", {{"position", 240000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 5.0; }));
	f.run("edit.paste");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 4; }));
	CHECK(f.parts()[3].at("position") == 10 * g_quarter);
	REQUIRE(f.waitUntil([&f] { return f.display.selection().size() == 2; }));
	// Paste at Origin goes where the range was copied from, not to the cursor, and selects what it pasted too.
	f.call("history.undo");
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.display.canRun("edit.pasteAtOrigin"));
	f.run("edit.pasteAtOrigin");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	CHECK(f.parts()[2].at("position") == 3 * g_quarter);
	REQUIRE(f.waitUntil([&f] { return f.display.selection().size() == 2; }));

	// A new project empties the clipboard: nothing to paste.
	f.call("project.new");
	REQUIRE(f.waitUntil([&f] { return !f.display.canRun("edit.paste"); }));
}

TEST_CASE("with Range Tool Splits Partly Selected Events, mute, unmute and Range Start and End to Cursor cut the "
		  "events at the range's edges",
	"[unit]")
{
	// Reference manual pp. 259, 277, 293, 1595.
	Fixture f;
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto midi = tracks[1].at("id").get<uint64_t>();
	const auto mutes = [](const Json& items)
	{
		std::vector<bool> result;
		for (const Json& item : items)
			result.push_back(item.value("mute", false));
		return result;
	};
	const auto range = [&f] { return f.display.range().value_or(ui::RangeSelection{}); };
	// From 1.5 to 2.25 seconds on both tracks: the event reaches out of its end, the part out of both edges.
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{72000, 108000, {audio, midi}});
	const size_t before = f.call("history.get").at("steps").size();
	// Off by default: mute works on the selected events, here none.
	f.run("edit.mute");
	f.call("settings.set", {{"key", "editing.rangeToolSplitsPartlySelectedEvents"}, {"value", true}});
	f.step();
	CHECK(f.call("history.get").at("steps").size() == before);

	// On, what lies in the range is cut out and muted, in one undo step, and unmute unmutes it.
	f.run("edit.mute");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	CHECK(mutes(f.parts()) == std::vector<bool>{false, true, false});
	CHECK(mutes(f.audioEvents()) == std::vector<bool>{true, false});
	CHECK(f.call("history.get").at("steps").size() == before + 1);
	f.run("edit.unmute");
	REQUIRE(f.waitUntil([&f, mutes] { return mutes(f.parts()) == std::vector<bool>{false, false, false}; }));
	f.call("history.undo");
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 1; }));

	// Range Start to Cursor moves what lies in the range to the cursor at 5 seconds, and the range with it.
	f.call("transport.locate", {{"position", 240000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 5.0; }));
	f.run("edit.moveStartToCursor");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	CHECK(range().start == 240000);
	CHECK(range().end == 276000);
	REQUIRE(f.waitUntil(
		[&f]
		{
			const Json events = f.audioEvents();
			return events.size() == 2 && (events[0].at("position") == 264000 || events[1].at("position") == 264000);
		}));
	// Range End to Cursor puts the range's end there, and moves the audio event's piece from 264000 to 228000.
	f.run("edit.moveEndToCursor");
	CHECK(range().start == 204000);
	CHECK(range().end == 240000);
	REQUIRE(f.waitUntil(
		[&f]
		{
			const Json events = f.audioEvents();
			return events.size() == 2 && (events[0].at("position") == 228000 || events[1].at("position") == 228000);
		}));
}

TEST_CASE(
	"Invert Phase On/Off toggles the selected audio events, cutting a range's partly selected ones out first", "[unit]")
{
	// Invert Phase (reference manual pp. 276-277, 1595) and the preference (#2178).
	Fixture f;
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto midi = tracks[1].at("id").get<uint64_t>();
	// The audio events as start and whether their phase is inverted, by start.
	const auto phases = [&f]
	{
		std::vector<std::pair<int64_t, bool>> result;
		for (const Json& event : f.audioEvents())
			result.emplace_back(event.at("position").get<int64_t>(), event.value("invertPhase", false));
		std::sort(result.begin(), result.end());
		return result;
	};
	// The project window reads the phase from the project it shows, which follows each edit: wait for it before the
	// toggle that comes next.
	const auto shown = [&f]
	{
		std::vector<std::pair<int64_t, bool>> result;
		for (const Json& event : f.display.project().value("audioEvents", Json::array()))
			result.emplace_back(event.at("position").get<int64_t>(), event.value("invertPhase", false));
		std::sort(result.begin(), result.end());
		return result;
	};
	const size_t before = f.call("history.get").at("steps").size();

	// Off by default: the one toggle inverts the selected audio events, taking the phase from the first of them, and
	// gives it back when it runs again, each in one undo step.
	f.display.select({f.event});
	f.run("audio.invertPhase");
	REQUIRE(f.waitUntil([&phases] { return phases() == std::vector<std::pair<int64_t, bool>>{{96000, true}}; }));
	CHECK(f.call("history.get").at("steps").size() == before + 1);
	REQUIRE(f.waitUntil([&shown] { return shown() == std::vector<std::pair<int64_t, bool>>{{96000, true}}; }));
	f.run("audio.invertPhase");
	REQUIRE(f.waitUntil([&phases] { return phases() == std::vector<std::pair<int64_t, bool>>{{96000, false}}; }));
	REQUIRE(f.waitUntil([&shown] { return shown() == std::vector<std::pair<int64_t, bool>>{{96000, false}}; }));

	// On, the range from 1.5 to 2.25 seconds cuts the event at its edges first, and only the piece in it is
	// inverted; the part is cut too, in the same undo step.
	f.call("settings.set", {{"key", "editing.rangeToolSplitsPartlySelectedEvents"}, {"value", true}});
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{72000, 108000, {audio, midi}});
	f.step();
	f.run("audio.invertPhase");
	REQUIRE(f.waitUntil(
		[&phases] { return phases() == std::vector<std::pair<int64_t, bool>>{{96000, true}, {108000, false}}; }));
	CHECK(f.parts().size() == 3);
	REQUIRE(f.waitUntil(
		[&shown] { return shown() == std::vector<std::pair<int64_t, bool>>{{96000, true}, {108000, false}}; }));

	// The toggle takes the phase from the first audio event in the range, the piece the range cut there, and gives it
	// back to that piece.
	f.run("audio.invertPhase");
	REQUIRE(f.waitUntil(
		[&phases] { return phases() == std::vector<std::pair<int64_t, bool>>{{96000, false}, {108000, false}}; }));
	CHECK(f.parts().size() == 3);

	// One undo step each, which takes the cuts back too.
	f.call("history.undo");
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f, &phases]
		{ return f.parts().size() == 1 && phases() == std::vector<std::pair<int64_t, bool>>{{96000, false}}; }));
}

TEST_CASE("Event/Range to Selected Track moves the selected events, or with Range Tool Splits Partly Selected Events "
		  "what lies in the range, onto the tracks from the selected track on",
	"[unit]")
{
	// Reference manual pp. 259-260, 1595 (#2178).
	std::vector<uint64_t> selected;
	Fixture f;
	f.display.useTrackSelection([&selected] { return selected; });
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto midi = tracks[1].at("id").get<uint64_t>();
	const auto audio2 =
		f.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const auto midi2 = f.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.display.laneTracks().size() == 4; }));
	const auto on = [](const Json& items, uint64_t track)
	{
		return std::count_if(
			items.begin(), items.end(), [track](const Json& item) { return item.at("track") == track; });
	};

	// The event and the part go down two tracks, where they are, in one undo step.
	const size_t before = f.call("history.get").at("steps").size();
	selected = {audio2};
	f.display.select({f.event, f.part});
	f.run("edit.toSelectedTrack");
	REQUIRE(f.waitUntil([&] { return on(f.audioEvents(), audio2) == 1 && on(f.parts(), midi2) == 1; }));
	CHECK(f.audioEvents()[0].at("position") == 96000);
	CHECK(f.parts()[0].at("position") == 2 * g_quarter);
	CHECK(f.call("history.get").at("steps").size() == before + 1);
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return on(f.audioEvents(), audio) == 1 && on(f.parts(), midi) == 1; }));

	// With the preference, what lies in the range from 1.5 to 2.25 seconds goes, and the range with it.
	f.display.select({});
	f.call("settings.set", {{"key", "editing.rangeToolSplitsPartlySelectedEvents"}, {"value", true}});
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{72000, 108000, {audio, midi}});
	f.step();
	f.run("edit.toSelectedTrack");
	REQUIRE(f.waitUntil([&] { return f.parts().size() == 3 && on(f.parts(), midi2) == 1; }));
	REQUIRE(f.waitUntil([&] { return on(f.audioEvents(), audio2) == 1; }));
	for (const Json& part : f.parts())
		if (part.at("track") == midi2)
			CHECK(part.at("position") == 3 * g_quarter);
	for (const Json& event : f.audioEvents())
		if (event.at("track") == audio2)
			CHECK(event.at("position") == 96000);
	const ui::RangeSelection range = f.display.range().value_or(ui::RangeSelection{});
	CHECK(range.start == 72000);
	CHECK(range.end == 108000);
	CHECK(range.tracks == std::vector<uint64_t>{audio2, midi2});
}

TEST_CASE("Range to Selected Track sends the top track's destination, and a refused one puts the range back", "[unit]")
{
	// Reference manual pp. 259-260 (#2178).
	std::vector<uint64_t> selected;
	Fixture f;
	f.display.useTrackSelection([&selected] { return selected; });
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto midi = tracks[1].at("id").get<uint64_t>();
	const auto audio2 =
		f.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const auto midi2 = f.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.display.laneTracks().size() == 4; }));
	f.call("settings.set", {{"key", "editing.rangeToolSplitsPartlySelectedEvents"}, {"value", true}});
	f.display.setTool(ui::Tool::RangeSelection);
	const size_t before = f.call("history.get").at("steps").size();

	// A range on the audio track with the MIDI track selected: refused, nothing changes and the range goes back.
	selected = {midi};
	f.display.setRange(ui::RangeSelection{72000, 108000, {audio}});
	f.step();
	// Without a step, so that the engine's refusal can't come back before the check.
	f.display.actions().at("edit.toSelectedTrack")();
	CHECK(f.display.range().value_or(ui::RangeSelection{}).tracks == std::vector<uint64_t>{midi});
	REQUIRE(f.waitUntil(
		[&] { return f.display.range().value_or(ui::RangeSelection{}).tracks == std::vector<uint64_t>{audio}; }));
	CHECK(f.audioEvents().size() == 1);
	CHECK(f.audioEvents()[0].at("track") == audio);
	CHECK(f.call("history.get").at("steps").size() == before);

	// The range's tracks out of the project's order: its top track, the audio track, lands on the selected one.
	selected = {audio2};
	f.display.setRange(ui::RangeSelection{72000, 108000, {midi, audio}});
	f.step();
	f.run("edit.toSelectedTrack");
	const auto on = [](const Json& items, uint64_t track)
	{
		return std::count_if(
			items.begin(), items.end(), [track](const Json& item) { return item.at("track") == track; });
	};
	REQUIRE(f.waitUntil([&] { return on(f.audioEvents(), audio2) == 1 && on(f.parts(), midi2) == 1; }));
}

TEST_CASE("moving a range's contents where they are changes nothing", "[unit]")
{
	// Range to Selected Track onto the range's own top track, Mod and Move Left at the project start and Range Start
	// to Cursor with the cursor at its start send no range.move: no cut at the range's edges, no undo step (#2178).
	std::vector<uint64_t> selected;
	Fixture f;
	f.display.useTrackSelection([&selected] { return selected; });
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto midi = tracks[1].at("id").get<uint64_t>();
	f.call("settings.set", {{"key", "editing.rangeToolSplitsPartlySelectedEvents"}, {"value", true}});
	f.display.setTool(ui::Tool::RangeSelection);
	const size_t before = f.call("history.get").at("steps").size();

	selected = {audio};
	f.display.setRange(ui::RangeSelection{72000, 108000, {audio, midi}});
	f.step();
	f.run("edit.toSelectedTrack");
	f.call("transport.locate", {{"position", 72000}});
	REQUIRE(f.waitUntil([&] { return f.display.cursor() == 1.5; }));
	f.run("edit.moveStartToCursor");
	f.display.setRange(ui::RangeSelection{0, 108000, {audio, midi}});
	f.step();
	f.run("edit.nudgeContentsLeft");
	CHECK(f.display.range().value_or(ui::RangeSelection{}).start == 0);

	// A move that does change something comes after them: only its undo step is there.
	f.run("edit.nudgeContentsRight");
	REQUIRE(f.waitUntil([&] { return f.call("history.get").at("steps").size() > before; }));
	CHECK(f.call("history.get").at("steps").size() == before + 1);
}

TEST_CASE("nudging a range's contents moves what lies in it with Range Tool Splits Partly Selected Events, else the "
		  "selected events",
	"[unit]")
{
	// Mod+clicking the toolbar's Move Left and Move Right (reference manual pp. 257, 1595, #2178).
	Fixture f;
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto midi = tracks[1].at("id").get<uint64_t>();
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{72000, 108000, {audio, midi}});
	f.display.select({f.event});
	f.step();
	const auto position = [&f](uint64_t id) -> Json
	{
		for (const Json& event : f.audioEvents())
			if (event.at("id") == id)
				return event.at("position");
		return nullptr;
	};

	// Off by default: the selected event moves a grid step, and the range stays.
	f.run("edit.nudgeContentsRight");
	REQUIRE(f.waitUntil([&] { return position(f.event) != 96000; }));
	const int64_t step = position(f.event).get<int64_t>() - 96000;
	CHECK(step > 0);
	CHECK(f.display.range().value_or(ui::RangeSelection{}).start == 72000);
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return position(f.event) == 96000; }));

	// On, what lies in the range is cut out and moves a grid step, and the range with it.
	f.display.select({});
	f.call("settings.set", {{"key", "editing.rangeToolSplitsPartlySelectedEvents"}, {"value", true}});
	f.step();
	f.run("edit.nudgeContentsRight");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3 && f.audioEvents().size() == 2; }));
	const ui::RangeSelection range = f.display.range().value_or(ui::RangeSelection{});
	CHECK(range.start == 72000 + step);
	CHECK(range.end == 108000 + step);
	CHECK(position(f.event) == 96000 + step);
	f.run("edit.nudgeContentsLeft");
	REQUIRE(f.waitUntil([&] { return position(f.event) == 96000; }));
	CHECK(f.display.range().value_or(ui::RangeSelection{}).start == 72000);
}

TEST_CASE("without a range, cut and copy take the selected events, and Paste Relative to Cursor keeps their distance",
	"[unit]")
{
	// Cut, Copy and Paste of events (#1910), Paste Relative to Cursor (reference manual p. 270).
	Fixture f;
	CHECK(f.display.actions().count("edit.pasteRelative") == 1);
	CHECK(!f.display.canRun("edit.copy"));
	CHECK(!f.display.canRun("edit.pasteRelative"));
	f.display.select({f.part});
	CHECK(f.display.canRun("edit.cut"));
	CHECK(f.display.canRun("edit.copy"));

	// Copied with the cursor at 5 seconds, 4 seconds after the part; paste puts the part alone at the cursor.
	f.call("transport.locate", {{"position", 240000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 5.0; }));
	f.run("edit.copy");
	REQUIRE(f.waitUntil([&f] { return f.display.canRun("edit.pasteRelative"); }));
	f.run("edit.paste");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.audioEvents().size() == 1);
	CHECK(f.parts()[1].at("position") == 10 * g_quarter);
	f.call("history.undo");

	// Relative to the cursor at 6 seconds, 4 seconds before it, and selected.
	f.call("transport.locate", {{"position", 288000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 6.0; }));
	f.run("edit.pasteRelative");
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 4 * g_quarter);
	const auto pasted = f.parts()[1].at("id").get<uint64_t>();
	REQUIRE(f.waitUntil([&f, pasted] { return f.display.selection() == std::vector<uint64_t>{pasted}; }));

	// Cut takes the selected audio event away, and paste brings it back at the cursor.
	f.display.select({f.event});
	f.run("edit.cut");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().empty(); }));
	CHECK(f.parts().size() == 2);
	f.run("edit.paste");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 1; }));
	CHECK(f.audioEvents()[0].at("position") == 288000);
}

TEST_CASE(
	"paste without a range goes onto the selected track, an audio event with its snap point at the cursor", "[unit]")
{
	// Reference manual p. 270 (#1910). The track list's selection, which the app gives the display.
	std::vector<uint64_t> selected;
	Fixture f;
	f.display.useTrackSelection([&selected] { return selected; });
	const Json tracks = f.call("project.get").at("tracks");
	const auto midi = tracks[1].at("id").get<uint64_t>();
	const auto other =
		f.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	// The event from 2 to 2.5 seconds snaps a quarter second in.
	f.call("event.setSnapPoint", {{"events", {f.event}}, {"position", 108000}});
	f.display.select({f.event});
	f.run("edit.copy");
	REQUIRE(f.waitUntil([&f] { return f.display.canRun("edit.paste"); }));
	f.call("transport.locate", {{"position", 240000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 5.0; }));
	selected = {other};
	f.run("edit.paste");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 2; }));
	CHECK(f.audioEvents()[1].at("track") == other);
	CHECK(f.audioEvents()[1].at("position") == 228000);

	// The MIDI track can't take it: it goes onto the track it came from.
	selected = {midi, other};
	f.run("edit.paste");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 3; }));
	CHECK(f.audioEvents()[2].at("track") == tracks[0].at("id"));

	// Paste Relative to Cursor goes onto the selected track as well, 2 seconds after the cursor at 6 seconds as the
	// event was after it at the copy, without the snap point.
	f.call("transport.locate", {{"position", 288000}});
	REQUIRE(f.waitUntil([&f] { return f.display.cursor() == 6.0; }));
	selected = {other};
	f.run("edit.pasteRelative");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 4; }));
	CHECK(f.audioEvents()[3].at("track") == other);
	CHECK(f.audioEvents()[3].at("position") == 384000);
}

TEST_CASE(
	"a drag in the selection range moves its contents on any track, Alt copies them, Duplicate copies them after it",
	"[unit]")
{
	Fixture f;
	const auto midi = f.call("project.get").at("tracks")[1].at("id").get<uint64_t>();
	const auto positions = [&f]
	{
		std::vector<int64_t> result;
		for (const Json& part : f.parts())
			result.push_back(part.at("position").get<int64_t>());
		std::sort(result.begin(), result.end());
		return result;
	};
	const auto range = [&f] { return f.display.range().value_or(ui::RangeSelection{-1, -1, {}}); };
	f.display.setTool(ui::Tool::RangeSelection);
	const ui::RangeSelection part{48000, 144000, {midi}}; // the part's, 1 to 3 seconds

	// Dragged 2 seconds later: the part moves, in one undo step, and the range with it (reference manual p. 291).
	f.display.setRange(part);
	const size_t steps = f.call("history.get").at("steps").size();
	f.drag(150, 60, 350, 60);
	REQUIRE(f.waitUntil([&] { return positions() == std::vector<int64_t>{6 * g_quarter}; }));
	CHECK(f.call("history.get").at("steps").size() == steps + 1);
	CHECK(range().start == 144000);
	CHECK(range().end == 240000);
	CHECK(range().tracks == std::vector<uint64_t>{midi});
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return positions() == std::vector<int64_t>{2 * g_quarter}; }));

	// With Alt a copy goes there and the part stays. (A click elsewhere first: two presses there would be a double
	// click.)
	f.click(900, 20);
	f.display.setRange(part);
	f.drag(150, 60, 650, 60, {"alt"});
	REQUIRE(f.waitUntil([&] { return positions() == std::vector<int64_t>{2 * g_quarter, 12 * g_quarter}; }));
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return positions().size() == 1; }));

	// A drag that went across and came back to the press leaves the range where it was, and nothing moves.
	f.click(900, 20);
	f.display.setRange(part);
	const size_t undone = f.call("history.get").at("steps").size();
	f.automation.press(std::nullopt, f.at(150, 60), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(250, 60));
	f.step();
	CHECK(range().start == 96000);
	f.automation.move(std::nullopt, f.at(151, 60));
	f.automation.release(std::nullopt, f.at(151, 60), ui::MouseButton::Left);
	f.step();
	CHECK(range().start == 48000);
	CHECK(range().end == 144000);
	CHECK(range().tracks == std::vector<uint64_t>{midi});
	CHECK(f.call("history.get").at("steps").size() == undone);
	CHECK(positions() == std::vector<int64_t>{2 * g_quarter});

	// With Shift a drag in the range selects a new range, just the stretch dragged over, and moves nothing; outside
	// the range it adds to it (p. 288).
	f.click(900, 20);
	f.display.setRange(part);
	f.drag(200, 60, 250, 60, {"shift"});
	CHECK(range().start == 96000);
	CHECK(range().end == 120000);
	CHECK(range().tracks == std::vector<uint64_t>{midi});
	f.drag(400, 60, 450, 60, {"shift"});
	CHECK(range().start == 96000);
	CHECK(range().end == 216000);
	CHECK(f.call("history.get").at("steps").size() == undone);
	CHECK(positions() == std::vector<int64_t>{2 * g_quarter});

	// A click in the range without a drag selects a range of no length there, as anywhere.
	f.click(900, 20);
	f.display.setRange(part);
	f.click(200, 60);
	CHECK(range().start == 96000);
	CHECK(range().end == 96000);
	CHECK(positions() == std::vector<int64_t>{2 * g_quarter});

	// Duplicate copies the range's contents to its end, and the range goes to the copy, so that the next one follows
	// (p. 291).
	f.display.setRange(part);
	f.run("edit.duplicate");
	REQUIRE(f.waitUntil([&] { return positions() == std::vector<int64_t>{2 * g_quarter, 6 * g_quarter}; }));
	CHECK(range().start == 144000);
	CHECK(range().end == 240000);
	f.run("edit.duplicate");
	REQUIRE(f.waitUntil([&] { return positions().size() == 3; }));
	CHECK(positions()[2] == 10 * g_quarter);
}

TEST_CASE("a drag in the selection range snapped to a bar lands a part on a bar on that bar's own tick", "[unit]")
{
	// At tempos whose bars lie between samples a bar's tick can lie up to half a sample from the sample the range
	// shows, and a part on a bar moved to that sample can land off the bar's tick. Snapped to the bar, the drag moves
	// it to the bar's tick (range.move's positionTicks, #1785).
	Fixture f;
	const auto midi = f.call("project.get").at("tracks")[1].at("id").get<uint64_t>();
	f.call("event.remove", {{"events", {f.part}}});
	f.call("project.set", {{"tempoTrackActive", true}});
	const auto startOf = [&f](uint64_t id)
	{ return f.call("event.get", {{"events", {id}}}).at("events").at(0).at("start").get<int64_t>(); };
	const auto positionOf = [&f](uint64_t id)
	{
		for (const Json& part : f.parts())
			if (part.at("id") == id)
				return part.at("position").get<int64_t>();
		return int64_t{-1};
	};
	const auto add = [&f, midi](int64_t position, int64_t length)
	{
		return f.call("midiPart.add", {{"track", midi}, {"position", position}, {"length", length}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	};
	// A tempo and a bar where moving the part on it by a range from its start sample to the next bar's sample puts it
	// off the next bar's tick.
	double bpm = 0.0;
	int64_t bar = 0;
	uint64_t part = 0;
	for (const double candidate : {97.3, 133.7, 101.3, 89.9, 111.1, 93.7, 127.9, 104.9, 117.3, 86.3})
	{
		f.call("tempo.add", {{"position", 0}, {"bpm", candidate}, {"ramp", false}});
		for (int64_t each = 1; each <= 2 && bar == 0; ++each)
		{
			const uint64_t id = add(each * g_bar, g_bar);
			const uint64_t probe = add((each + 1) * g_bar, g_quarter);
			const int64_t at = startOf(probe);
			f.call("event.remove", {{"events", {probe}}});
			const int64_t start = startOf(id);
			const Json range = {{"start", start}, {"end", start + 48000}, {"tracks", {midi}}};
			Json move = range;
			move["position"] = at;
			f.call("range.move", move);
			const bool off = positionOf(id) != (each + 1) * g_bar;
			f.call("history.undo");
			if (off)
			{
				bpm = candidate;
				bar = each;
				part = id;
			}
			else
			{
				f.call("event.remove", {{"events", {id}}});
			}
		}
		if (bar != 0)
			break;
	}
	REQUIRE(bar != 0);
	INFO(bpm << " BPM, bar " << bar);

	f.call("snap.set", {{"on", true}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().on; }));
	const int64_t start = startOf(part);
	const double seconds = static_cast<double>(start) / 48000.0;
	REQUIRE(f.waitUntil(
		[&f, seconds]
		{
			const std::vector<ui::TimeSpan>& events = f.lanes("events")[1].events;
			return events.size() == 1 && std::abs(events[0].start - seconds) < 1.0 / 48000.0;
		}));
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{start, start + 48000, {midi}});
	// 100 dp a second: pressed in the range and dragged by a bar.
	const double x = (seconds * 100.0) + 20.0;
	f.drag(x, 60, x + (4.0 * 60.0 / bpm * 100.0), 60);
	REQUIRE(f.waitUntil([&] { return positionOf(part) == (bar + 1) * g_bar; }));
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return positionOf(part) == bar * g_bar; }));

	// Grid Relative keeps the range start's distance from its bar line, but from the bar's own sample there is none:
	// the distance in ticks, less than a sample, is the rounding of that sample to ticks (#2005). The drag by a bar
	// lands the part on the next bar's tick too, and the range on that bar's sample.
	f.call("snap.set", {{"type", "gridRelative"}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().type == engine::SnapType::GridRelative; }));
	f.click(900, 20);
	f.display.setRange(ui::RangeSelection{start, start + 48000, {midi}});
	f.drag(x, 60, x + (4.0 * 60.0 / bpm * 100.0), 60);
	REQUIRE(f.waitUntil([&] { return positionOf(part) != bar * g_bar; }));
	CHECK(positionOf(part) == (bar + 1) * g_bar);
	CHECK(f.display.range().value_or(ui::RangeSelection{-1, -1, {}}).start == startOf(part));
}

TEST_CASE("a drag in the selection range takes its contents onto other tracks too, Alt a copy of them", "[unit]")
{
	Fixture f;
	const auto midi = f.call("project.get").at("tracks")[1].at("id").get<uint64_t>();
	const auto below = f.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 3; }));
	const auto placed = [&f]
	{
		std::vector<std::pair<uint64_t, int64_t>> result; // track, position
		for (const Json& part : f.parts())
			result.emplace_back(part.at("track").get<uint64_t>(), part.at("position").get<int64_t>());
		std::sort(result.begin(), result.end());
		return result;
	};
	const auto range = [&f] { return f.display.range().value_or(ui::RangeSelection{-1, -1, {}}); };
	f.display.setTool(ui::Tool::RangeSelection);
	const ui::RangeSelection part{48000, 144000, {midi}}; // the part's, 1 to 3 seconds

	// Down a lane and 2 seconds later: the part goes onto the track below, and the range with it (p. 291).
	f.display.setRange(part);
	f.drag(150, 60, 350, 100);
	REQUIRE(f.waitUntil([&] { return placed() == decltype(placed()){{below, 6 * g_quarter}}; }));
	CHECK(range().start == 144000);
	CHECK(range().tracks == std::vector<uint64_t>{below});
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return placed() == decltype(placed()){{midi, 2 * g_quarter}}; }));

	// Straight down it keeps its position. (A click elsewhere first: two presses there would be a double click.)
	f.click(900, 20);
	f.display.setRange(part);
	f.drag(150, 60, 150, 100);
	REQUIRE(f.waitUntil([&] { return placed() == decltype(placed()){{below, 2 * g_quarter}}; }));
	CHECK(range().start == 48000);
	CHECK(range().tracks == std::vector<uint64_t>{below});
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return placed() == decltype(placed()){{midi, 2 * g_quarter}}; }));

	// With Alt a copy goes there and the part stays.
	f.click(900, 20);
	f.display.setRange(part);
	f.drag(150, 60, 150, 100, {"alt"});
	REQUIRE(f.waitUntil([&] { return placed() == decltype(placed()){{midi, 2 * g_quarter}, {below, 2 * g_quarter}}; }));
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return placed().size() == 1; }));

	// Below the last lane it stops at the last track.
	f.click(900, 20);
	f.display.setRange(part);
	f.drag(150, 60, 150, f.display.laneTops().back() + 20.0);
	REQUIRE(f.waitUntil([&] { return placed() == decltype(placed()){{below, 2 * g_quarter}}; }));

	// Audio dragged down onto the MIDI track is refused: nothing moves, and the range goes back to the audio track.
	const auto audio = f.call("project.get").at("tracks")[0].at("id").get<uint64_t>();
	const size_t steps = f.call("history.get").at("steps").size();
	f.click(900, 60);
	f.display.setRange(ui::RangeSelection{96000, 120000, {audio}}); // the audio event's, 2 to 2.5 seconds
	f.drag(220, 20, 220, 60);
	REQUIRE(f.waitUntil([&] { return range().tracks == std::vector<uint64_t>{audio}; }));
	CHECK(range().start == 96000);
	CHECK(range().end == 120000);
	CHECK(f.audioEvents()[0].at("track") == audio);
	CHECK(f.audioEvents()[0].at("position") == 96000);
	CHECK(f.call("history.get").at("steps").size() == steps);
}

TEST_CASE(
	"a drag in the selection range and paste count a folded folder's lane once, as the display shows it", "[unit]")
{
	// The range's top track dragged onto a folded folder's lane: its second track's contents land on the lane after
	// the folder's, where the range shows them, not on the first track inside the folder (#1978).
	Fixture f;
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto midi = tracks[1].at("id").get<uint64_t>();
	const auto add = [&f](const char* type)
	{ return f.call("track.add", {{"type", type}}).at("track").at("id").get<uint64_t>(); };
	const uint64_t folder = add("folder");
	const uint64_t inside = add("midi");
	f.call("track.move", {{"track", inside}, {"parent", folder}, {"index", 0}});
	const uint64_t below = add("midi");
	// Folded, as the track list folds it: the engine keeps it in the track layout, the display hides the folder's
	// tracks.
	f.call("trackLayout.set", {{"folded", {folder}}});
	f.display.setHiddenTracks({inside});
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 4; }));
	const auto onBelow = [&f, below]
	{
		for (const Json& part : f.parts())
			if (part.at("track") == below)
				return part.at("position").get<int64_t>() == 2 * g_quarter;
		return false;
	};
	const auto inFolder = [&f, inside]
	{
		const Json parts = f.parts();
		return std::any_of(
			parts.begin(), parts.end(), [inside](const Json& part) { return part.at("track") == inside; });
	};
	f.display.setTool(ui::Tool::RangeSelection);
	// From 1 to 1.875 seconds, where the audio track has nothing and the part starts.
	const ui::RangeSelection range{48000, 90000, {audio, midi}};
	const std::vector<double> tops = f.display.laneTops();

	// Down two lanes: the audio track onto the folder's lane, the MIDI track onto the one after it.
	f.display.setRange(range);
	f.drag(160, tops[1] + 10.0, 160, tops[3] + 10.0);
	REQUIRE(f.waitUntil(onBelow));
	CHECK(!inFolder());
	CHECK(f.display.range().value_or(ui::RangeSelection{-1, -1, {}}).tracks == std::vector<uint64_t>{folder, below});
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return !onBelow(); }));

	// Copied and pasted at a range on the folder's lane, it lands there too.
	f.click(900, 20);
	f.display.setRange(range);
	f.run("edit.copy");
	REQUIRE(f.waitUntil([&f] { return f.display.canRun("edit.paste"); }));
	f.display.setRange(ui::RangeSelection{48000, 90000, {folder}});
	f.run("edit.paste");
	REQUIRE(f.waitUntil(onBelow));
	CHECK(!inFolder());
}

TEST_CASE("the selection range's edges drag across and up or down, snapped, and show the resize pointers", "[unit]")
{
	Fixture f;
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto midi = tracks[1].at("id").get<uint64_t>();
	const auto below = f.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 3; }));
	const Rml::Element* area = f.document.QuerySelector(".event-area");
	const auto pointerAt = [&f, area](double x, double y)
	{
		f.automation.move(std::nullopt, f.at(x, y));
		f.step();
		return area->GetAttribute<std::string>("pointer", "");
	};
	const auto range = [&f] { return f.display.range().value_or(ui::RangeSelection{-1, -1, {}}); };
	const std::vector<double> tops = f.display.laneTops();
	REQUIRE(tops.size() >= 4);
	const double top = tops[1] + 1.0; // just inside the MIDI lane's top
	const double bottom = tops[2] - 1.0;
	const double middle = (tops[1] + tops[2]) / 2.0;
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{48000, 144000, {midi}}); // 1 to 3 seconds

	// Just inside its edges the pointers resize, inside it the range tool's (#1857).
	CHECK(pointerAt(101, middle) == "resize");
	CHECK(pointerAt(299, middle) == "resize");
	CHECK(pointerAt(200, top) == "resizeVertical");
	CHECK(pointerAt(200, bottom) == "resizeVertical");
	CHECK(pointerAt(200, middle) == "rangeSelection");

	// Across: the start and the end follow the mouse, and nothing moves (reference manual p. 288).
	f.drag(101, middle, 51, middle);
	CHECK(range().start == 24000);
	CHECK(range().end == 144000);
	f.drag(299, middle, 499, middle);
	CHECK(range().start == 24000);
	CHECK(range().end == 240000);
	CHECK(range().tracks == std::vector<uint64_t>{midi});
	// Snapped to bars: 3.3 seconds is bar 3, 4 seconds.
	f.call("snap.set", {{"on", true}});
	REQUIRE(f.waitUntil([&f] { return f.display.snap().on; }));
	f.drag(499, middle, 330, middle);
	CHECK(range().end == 192000);
	// Dragged past the other edge, it becomes the other edge.
	f.drag(52, middle, 610, middle);
	CHECK(range().start == 192000);
	CHECK(range().end == 288000);

	// Up or down: the bottom takes the track below in, the top the one above; past the other edge it stops there.
	f.drag(500, bottom, 500, (tops[2] + tops[3]) / 2.0);
	CHECK(range().tracks == std::vector<uint64_t>{midi, below});
	f.drag(500, top, 500, tops[0] + 5.0);
	CHECK(range().tracks == std::vector<uint64_t>{audio, midi, below});
	f.drag(500, tops[0] + 1.0, 500, tops.back() + 20.0);
	CHECK(range().tracks == std::vector<uint64_t>{below});
	CHECK(range().start == 192000);
	CHECK(range().end == 288000);
	CHECK(f.parts()[0].at("position") == 2 * g_quarter);
	CHECK(f.audioEvents()[0].at("position") == 96000);

	// An edge drag released outside the window, where RmlUi has no element to send the mouseup to: the next press
	// puts the range back where it was, before it does what it does: in the range it starts a drag of its contents.
	const ui::RangeSelection before = range();
	const double lane = (tops[2] + tops[3]) / 2.0; // the track below's
	f.automation.press(std::nullopt, f.at(598, lane), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(800, lane));
	f.step();
	CHECK(range().end != before.end);
	f.automation.release(std::nullopt, point(1100, 300), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(450, lane));
	f.step();
	f.automation.press(std::nullopt, f.at(450, lane), ui::MouseButton::Left);
	f.step();
	CHECK(range().start == before.start);
	CHECK(range().end == before.end);
	CHECK(range().tracks == before.tracks);
	f.automation.release(std::nullopt, f.at(450, lane), ui::MouseButton::Left);
	f.step();
}

TEST_CASE("with a selection range, the nudge commands move the range or its edges, and its contents stay", "[unit]")
{
	Fixture f;
	const Json tracks = f.call("project.get").at("tracks");
	const auto audio = tracks[0].at("id").get<uint64_t>();
	const auto midi = tracks[1].at("id").get<uint64_t>();
	const auto range = [&f] { return f.display.range().value_or(ui::RangeSelection{-1, -1, {}}); };
	for (const char* id : {"edit.nudgeTopUp", "edit.nudgeTopDown", "edit.nudgeBottomUp", "edit.nudgeBottomDown"})
	{
		INFO(id);
		CHECK(!f.display.canRun(id)); // only with a range
	}
	// A beat is half a second, 24000 samples.
	f.call("snap.set", {{"grid", "beat"}});
	REQUIRE(f.waitUntil([&] { return f.display.snap().grid() == engine::GridType::Beat; }));
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{48000, 144000, {midi}});
	const size_t steps = f.call("history.get").at("steps").size();

	// Move Left and Right move the range itself (reference manual p. 290), never before the project start.
	f.run("edit.nudgeRight");
	CHECK(range().start == 72000);
	CHECK(range().end == 168000);
	for (int i = 0; i < 4; ++i)
		f.run("edit.nudgeLeft");
	CHECK(range().start == 0);
	CHECK(range().end == 96000);

	// The start and end nudges move its edges (p. 289), the start never past the end.
	f.run("edit.nudgeStartRight");
	CHECK(range().start == 24000);
	f.run("edit.nudgeEndRight");
	CHECK(range().end == 120000);
	f.run("edit.nudgeEndLeft");
	f.run("edit.nudgeEndLeft");
	CHECK(range().end == 72000);
	for (int i = 0; i < 3; ++i)
		f.run("edit.nudgeStartRight");
	CHECK(range().start == 72000);
	f.run("edit.nudgeStartLeft");
	CHECK(range().start == 48000);

	// The top and bottom nudges take a track in or out at the range's top or bottom, never the last one.
	CHECK(f.display.canRun("edit.nudgeTopUp"));
	f.run("edit.nudgeTopUp");
	CHECK(range().tracks == std::vector<uint64_t>{audio, midi});
	f.run("edit.nudgeTopUp"); // no track above
	CHECK(range().tracks == std::vector<uint64_t>{audio, midi});
	f.run("edit.nudgeBottomUp");
	CHECK(range().tracks == std::vector<uint64_t>{audio});
	f.run("edit.nudgeBottomUp");
	CHECK(range().tracks == std::vector<uint64_t>{audio});
	f.run("edit.nudgeBottomDown");
	CHECK(range().tracks == std::vector<uint64_t>{audio, midi});
	f.run("edit.nudgeTopDown");
	CHECK(range().tracks == std::vector<uint64_t>{midi});
	f.run("edit.nudgeTopDown");
	CHECK(range().tracks == std::vector<uint64_t>{midi});

	// Nothing in the project moved.
	CHECK(f.call("history.get").at("steps").size() == steps);
	CHECK(f.parts()[0].at("position") == 2 * g_quarter);
	CHECK(f.audioEvents()[0].at("position") == 96000);
}

TEST_CASE("copying the selection range lets paste run", "[unit]")
{
	Fixture f;
	const auto audio = f.call("project.get").at("tracks")[0].at("id").get<uint64_t>();
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{72000, 108000, {audio}});
	CHECK(!f.display.canRun("edit.paste"));
	f.run("edit.copy");
	REQUIRE(f.waitUntil([&f] { return f.display.canRun("edit.paste"); }));
	CHECK(f.display.canRun("edit.pasteTime"));
}

namespace
{
	const ui::FadeLines& fadeLines(const Fixture& f)
	{
		auto* found = dynamic_cast<ui::FadeLines*>(f.document.QuerySelector("fade-lines"));
		REQUIRE(found != nullptr);
		return *found;
	}

	int64_t fadeLength(const Json& event, const char* fade)
	{
		return event.at(fade).at("length").get<int64_t>();
	}
}

TEST_CASE("fade handles at the top corners of audio events drag the selected events' fades", "[unit]")
{
	Fixture f;
	// A second event on the audio track, from 4 to 4.5 seconds.
	const Json first = f.audioEvents()[0];
	const auto second =
		f.call("audioEvent.add",
			 {{"track", first.at("track")}, {"clip", first.at("clip")}, {"position", 192000}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[0].events.size() == 2; }));

	// An unselected event shows no handles, so its top corners have none to grab either: a press there acts on the
	// event's middle, the upper part of the edge not resizing it.
	const Rml::Element* area = f.document.QuerySelector(".event-area");
	f.automation.move(std::nullopt, f.at(200, 3));
	f.step();
	CHECK(area->GetAttribute<std::string>("pointer", "") == "objectSelection");
	// Over a selected event's handle the mouse pointer isn't the resize one, as a press there drags the fade; at the
	// lower corner it is.
	f.display.select({f.event});
	f.automation.move(std::nullopt, f.at(201, 3));
	f.automation.move(std::nullopt, f.at(200, 3));
	f.step();
	CHECK(area->GetAttribute<std::string>("pointer", "") == "objectSelection");
	// With Ctrl held at the handle, a press adds the event to the selection rather than resizing it.
	f.automation.move(std::nullopt, f.at(201, 3), {"ctrl"});
	f.step();
	CHECK(area->GetAttribute<std::string>("pointer", "") == "objectSelection");
	// With a tool modifier held there (Alt, the copy modifier), a press drags a copy of the event rather than the fade
	// (#709); the handles are at the top corners, so it doesn't resize either.
	f.automation.move(std::nullopt, f.at(200, 3), {"alt"});
	f.step();
	CHECK(area->GetAttribute<std::string>("pointer", "") == "copy");
	f.automation.move(std::nullopt, f.at(201, 3));
	f.step();
	CHECK(area->GetAttribute<std::string>("pointer", "") == "objectSelection");
	f.automation.move(std::nullopt, f.at(200, 35));
	f.step();
	CHECK(area->GetAttribute<std::string>("pointer", "") == "resize");

	// The fade in handle at the event's top left corner, dragged 10 dp right: a tenth of a second.
	f.drag(200, 3, 210, 3);
	REQUIRE(f.waitUntil([&f] { return fadeLength(f.audioEvents()[0], "fadeIn") == 4800; }));
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});
	REQUIRE(f.waitUntil([&f] { return !fadeLines(f).lanes().empty() && fadeLines(f).lanes()[0].fades.size() == 1; }));
	const ui::FadeLine line = fadeLines(f).lanes()[0].fades[0];
	CHECK(line.in);
	CHECK(line.start == 2.0);
	CHECK(std::abs(line.length - 0.1) < 1e-9);
	// A fade drawn with points has a line with that curve, and dragging its handle keeps them.
	f.call("audioEvent.setFades",
		{{"event", f.event},
			{"fadeIn", {{"points", {{{"position", 0.5}, {"gain", 0.9}}}}, {"interpolation", "linear"}}}});
	REQUIRE(f.waitUntil(
		[&f]
		{
			const std::vector<ui::FadeLine>& fades = fadeLines(f).lanes()[0].fades;
			return fades.size() == 1 && fades[0].curve.points.size() == 1;
		}));
	CHECK(fadeLines(f).lanes()[0].fades[0].curve.points[0].gain == 0.9);
	CHECK(fadeLines(f).lanes()[0].fades[0].curve.interpolation == engine::FadeInterpolation::Linear);
	// The selected event shows its handles, where its fade in ends and its fade out starts, and its event volume
	// control at the bottom left, 16 dp in (#139, reference manual p. 401).
	REQUIRE(fadeLines(f).lanes()[0].handles.size() == 2);
	REQUIRE(fadeLines(f).lanes()[0].faders.size() == 1);
	CHECK(std::abs(fadeLines(f).lanes()[0].faders[0] - 2.16) < 1e-9);

	// The fade out handle at the top right corner, 20 dp left: a fifth of a second.
	f.drag(249, 3, 229, 3);
	REQUIRE(f.waitUntil([&f] { return fadeLength(f.audioEvents()[0], "fadeOut") == 9600; }));

	// With both events selected, a drag gives both the fade the pressed one gets, as one undo step.
	f.display.select({f.event, second});
	f.drag(210, 3, 220, 3);
	REQUIRE(f.waitUntil([&f] { return fadeLength(f.audioEvents()[1], "fadeIn") == 9600; }));
	CHECK(fadeLength(f.audioEvents()[0], "fadeIn") == 9600);
	CHECK(f.audioEvents()[0].at("fadeIn").at("points").size() == 1);
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return fadeLength(f.audioEvents()[1], "fadeIn") == 0; }));
	CHECK(fadeLength(f.audioEvents()[0], "fadeIn") == 4800);

	// At its lower right corner, the event's edge resizes it.
	f.drag(248, 35, 268, 35);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("length") == 24000 + 9600; }));

	// A stretched warped event's fades fit into what it plays for (#965): at 240 BPM in musical mode the clip plays
	// at half speed at the project's 120, so the event plays from 2 to 3.4 seconds. Its fade in goes to a second,
	// longer than its 33600 clip frames.
	const Json clip = f.audioEvents()[0].at("clip");
	f.call("clip.setWarp", {{"clip", clip}, {"musical", true}});
	f.call("clip.setWarp", {{"clip", clip}, {"tempo", 240.0}});
	REQUIRE(f.waitUntil([&f] { return std::abs(f.lanes("events")[0].events[0].length - 1.4) < 1e-6; }));
	f.display.select({f.event});
	f.drag(210, 3, 300, 3);
	REQUIRE(f.waitUntil([&f] { return fadeLength(f.audioEvents()[0], "fadeIn") == 48000; }));
}

TEST_CASE("a fade handle drag ends without changes when the pressed event goes during it", "[unit]")
{
	Fixture f;
	const Json first = f.audioEvents()[0];
	const auto second =
		f.call("audioEvent.add",
			 {{"track", first.at("track")}, {"clip", first.at("clip")}, {"position", 192000}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[0].events.size() == 2; }));
	f.display.select({f.event, second});
	Rml::Context& context = f.window.context();
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	REQUIRE(lanes != nullptr);
	const auto move = [&context, lanes](double x, double y)
	{
		context.ProcessMouseMove(
			static_cast<int>(lanes->GetAbsoluteLeft() + x), static_cast<int>(lanes->GetAbsoluteTop() + y), 0);
	};

	// The first event's fade in handle pressed and dragged, then the event removed through the engine.
	move(200, 3);
	context.ProcessMouseButtonDown(0, 0);
	move(210, 3);
	f.step();
	f.call("event.remove", {{"events", {f.event}}});
	REQUIRE(f.waitUntil([&f, second] { return f.display.selection() == std::vector<uint64_t>{second}; }));
	move(220, 3);
	f.step();
	context.ProcessMouseButtonUp(0, 0);
	f.step();
	REQUIRE(f.audioEvents().size() == 1);
	CHECK(fadeLength(f.audioEvents()[0], "fadeIn") == 0);
	CHECK(fadeLength(f.audioEvents()[0], "fadeOut") == 0);
}

TEST_CASE(
	"Apply Standard Fade In and Out give the selected audio events the default fades, as far as they fit", "[unit]")
{
	// Reference manual p. 385: editing.defaultFadeIn and editing.defaultFadeOut, 10 ms linear ones until the fade
	// dialog's As Default sets others. The event is half a second long, at 48 kHz.
	Fixture f;
	f.display.select({f.event, f.part});
	f.run("audio.applyStandardFadeIn");
	REQUIRE(f.waitUntil([&f] { return fadeLength(f.audioEvents()[0], "fadeIn") == 480; }));
	CHECK(f.audioEvents()[0].at("fadeIn").at("shape") == "linear");
	f.call("settings.set", {{"key", "editing.defaultFadeOut"}, {"value", {{"shape", "exponential"}, {"length", 0.2}}}});
	f.run("audio.applyStandardFadeOut");
	REQUIRE(f.waitUntil([&f] { return fadeLength(f.audioEvents()[0], "fadeOut") == 9600; }));
	CHECK(f.audioEvents()[0].at("fadeOut").at("shape") == "exponential");
	CHECK(fadeLength(f.audioEvents()[0], "fadeIn") == 480);
	// One longer than the room the other fade leaves gets that room.
	f.call("settings.set", {{"key", "editing.defaultFadeIn"}, {"value", {{"shape", "sCurve"}, {"length", 2.0}}}});
	const size_t steps = f.call("history.get").at("steps").size();
	f.run("audio.applyStandardFadeIn");
	REQUIRE(f.waitUntil([&f] { return fadeLength(f.audioEvents()[0], "fadeIn") == 14400; }));
	CHECK(f.call("history.get").at("steps").size() == steps + 1);
	// Without selected audio events, nothing.
	f.display.select({f.part});
	f.call("settings.set", {{"key", "editing.defaultFadeIn"}, {"value", {{"shape", "linear"}, {"length", 0.1}}}});
	f.run("audio.applyStandardFadeIn");
	f.step();
	CHECK(f.call("history.get").at("steps").size() == steps + 1);
}

TEST_CASE("the Fades menu's commands fade to the range, crossfade and remove fades", "[unit]")
{
	Fixture f;
	const std::map<std::string, std::function<void()>>& actions = f.display.actions();
	for (const char* id : {"audio.fadeInToRange", "audio.fadeOutFromRange", "audio.adjustFadesToRange",
			 "audio.crossfade", "audio.removeFadeIn", "audio.removeFadeOut", "audio.removeFades", "audio.fadeEditor",
			 "audio.applyStandardFadeIn", "audio.applyStandardFadeOut"})
		CHECK(actions.count(id) == 1);
	const Json first = f.audioEvents()[0];
	const auto track = first.at("track").get<uint64_t>();

	// Fade In to Range Start: the event from 2 seconds, the range from 2.1 to 2.3.
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{100800, 110400, {track}});
	f.run("audio.fadeInToRange");
	REQUIRE(f.waitUntil([&f] { return fadeLength(f.audioEvents()[0], "fadeIn") == 4800; }));
	f.run("audio.fadeOutFromRange");
	REQUIRE(f.waitUntil([&f] { return fadeLength(f.audioEvents()[0], "fadeOut") == 9600; }));

	// Crossfade: the selected event and one that starts inside it.
	f.display.setTool(ui::Tool::ObjectSelection);
	const auto second = f.call("audioEvent.add",
							 {{"track", track}, {"clip", first.at("clip")}, {"position", 115200}, {"length", 24000}})
							.at("event")
							.at("id")
							.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[0].events.size() == 2; }));
	f.display.select({f.event, second});
	f.run("audio.crossfade");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[1].at("crossfade").is_object(); }));
	// The crossfade replaces the first event's fade out and the second's fade in, over the overlap.
	REQUIRE(f.waitUntil(
		[&f]
		{
			const std::vector<ui::FadeLine>& fades = fadeLines(f).lanes()[0].fades;
			return fades.size() == 3 &&
				std::count_if(fades.begin(), fades.end(),
					[](const ui::FadeLine& fade) { return std::abs(fade.start - 2.4) < 1e-9; }) == 2;
		}));
	// The crossfade's lines draw its points: an equal gain fade out the fade in's mirrored, a custom one its own.
	const auto crossfadeLine = [&f](bool in)
	{
		for (const ui::FadeLine& fade : fadeLines(f).lanes()[0].fades)
			if (std::abs(fade.start - 2.4) < 1e-9 && fade.in == in)
				return fade.curve;
		return engine::Fade{};
	};
	const auto gains = [](const engine::Fade& curve)
	{
		std::vector<std::pair<double, double>> points;
		points.reserve(curve.points.size());
		for (const engine::FadePoint& point : curve.points)
			points.emplace_back(point.position, point.gain);
		return points;
	};
	using Points = std::vector<std::pair<double, double>>;
	const Json points = {{{"position", 0.25}, {"gain", 0.5}}};
	f.call("crossfade.set", {{"from", f.event}, {"to", second}, {"points", points}, {"interpolation", "dampedSpline"}});
	REQUIRE(f.waitUntil([&] { return gains(crossfadeLine(true)) == Points{{0.25, 0.5}}; }));
	CHECK(crossfadeLine(true).interpolation == engine::FadeInterpolation::DampedSpline);
	CHECK(gains(crossfadeLine(false)) == Points{{0.75, 0.5}});
	CHECK(crossfadeLine(false).interpolation == engine::FadeInterpolation::DampedSpline);
	f.call("crossfade.set",
		{{"from", f.event}, {"to", second}, {"mode", "custom"}, {"outPoints", {{{"position", 0.5}, {"gain", 0.2}}}},
			{"outInterpolation", "linear"}});
	REQUIRE(f.waitUntil([&] { return gains(crossfadeLine(false)) == Points{{0.5, 0.2}}; }));
	CHECK(crossfadeLine(false).interpolation == engine::FadeInterpolation::Linear);
	CHECK(gains(crossfadeLine(true)) == Points{{0.25, 0.5}});

	// Remove Fade In takes the crossfade into the second event; Remove Fades the first event's fade in too.
	f.display.select({second});
	f.run("audio.removeFadeIn");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[1].at("crossfade").is_null(); }));
	f.display.select({f.event});
	f.run("audio.removeFades");
	REQUIRE(f.waitUntil([&f] { return fadeLength(f.audioEvents()[0], "fadeIn") == 0; }));
	CHECK(fadeLength(f.audioEvents()[0], "fadeOut") == 0);

	// With a selection range, Crossfade crossfades the events it crosses and Remove Fades removes the crossfades in it
	// (reference manual pp. 388, 396).
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{115200, 120000, {track}});
	f.run("audio.crossfade");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[1].at("crossfade").is_object(); }));
	f.run("audio.removeFades");
	CHECK(f.waitUntil([&f] { return f.audioEvents()[1].at("crossfade").is_null(); }));
}

TEST_CASE("dragging a crossfade out of its event removes it", "[unit]")
{
	// Reference manual p. 396: a crossfade is also removed by clicking and dragging it outside the event. The
	// second event from 2.25 to 2.75 seconds overlaps the first (2 to 2.5) from 2.25 to 2.5 seconds.
	Fixture f;
	f.call("snap.set", {{"on", false}});
	const Json first = f.audioEvents()[0];
	const auto second =
		f.call("audioEvent.add",
			 {{"track", first.at("track")}, {"clip", first.at("clip")}, {"position", 108000}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[0].events.size() == 2; }));
	f.call("event.crossfade", {{"events", {f.event, second}}});
	// Wait until the display shows the crossfade, not just the engine has it: a press before the display's fades
	// have it would not find the crossfade's zone and would move the event instead of removing the crossfade.
	const auto shownEvent = [&f](uint64_t id)
	{
		for (const Json& each : f.display.project().at("audioEvents"))
			if (each.at("id") == id)
				return each;
		return Json{};
	};
	REQUIRE(f.waitUntil([&shownEvent, second] { return shownEvent(second).at("crossfade").is_object(); }));
	const auto crossfadeOf = [&f](uint64_t id)
	{
		for (const Json& each : f.audioEvents())
			if (each.at("id") == id)
				return each.at("crossfade");
		return Json{};
	};
	f.display.select({f.event, second});

	// Where the lanes show the crossfade's zone and the events' lanes: from the view and the lanes, not fixed
	// coordinates, so the test holds whatever the window's layout is.
	const auto view = f.display.view();
	const double rate = f.call("project.get").at("sampleRate").get<double>();
	const double zone = (((108000.0 + 120000.0) / 2.0 / rate) - view.start) / view.scale;  // the overlap's centre
	const double inY = f.lanes("events")[0].height / 2.0;                                  // in the event's lane
	const double outY = f.lanes("events")[0].height + (f.lanes("events")[1].height / 2.0); // the lane below

	// A click in the crossfade's zone, where the events overlap, selects and removes nothing.
	f.click(zone, inY);
	CHECK(crossfadeOf(second).is_object());

	// A drag that stays inside the event's lane does nothing either.
	f.drag(zone, inY, zone + 8, inY + 10);
	CHECK(crossfadeOf(second).is_object());

	// Dragged out of the lane, the crossfade is removed, as one undo step.
	f.drag(zone, inY, zone, outY);
	REQUIRE(f.waitUntil([&crossfadeOf, second] { return crossfadeOf(second).is_null(); }));
	CHECK(f.call("history.get").at("steps").back().at("action") == "Remove crossfades");
	f.call("history.undo");
	REQUIRE(f.waitUntil([&crossfadeOf, second] { return crossfadeOf(second).is_object(); }));

	// A drag across the zone moves the event, as a press outside the zone does.
	f.drag(zone, inY, zone + 23, inY);
	REQUIRE(f.waitUntil(
		[&f, second]
		{
			for (const Json& each : f.audioEvents())
				if (each.at("id") == second)
					return each.at("position") != 108000;
			return false;
		}));
	CHECK(crossfadeOf(second).is_object());
}

TEST_CASE("fade lines move with the events a drag moves", "[unit]")
{
	Fixture f;
	f.call("audioEvent.setFades", {{"event", f.event}, {"fadeIn", {{"length", 4800}}}});
	f.call("snap.set", {{"on", false}});
	REQUIRE(f.waitUntil([&f] { return !f.display.snap().on && fadeLines(f).lanes()[0].fades.size() == 1; }));
	f.display.select({f.event});
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true); // RmlUi's time stands still but for advance()
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	// The event from 2 seconds pressed low in its lane, held past the drag delay and 50 dp, half a second, further
	// right.
	f.automation.press(std::nullopt, f.at(225, 20), ui::MouseButton::Left);
	clock->advance(1.0);
	f.automation.move(std::nullopt, f.at(275, 20));
	f.step();
	CHECK(std::abs(fadeLines(f).lanes()[0].fades[0].start - 2.5) < 1e-6);
	f.automation.release(std::nullopt, f.at(275, 20), ui::MouseButton::Left);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("position") == 120000; }));
	CHECK(f.waitUntil([&f] { return std::abs(fadeLines(f).lanes()[0].fades[0].start - 2.5) < 1e-6; }));
}

namespace
{
	double eventVolume(const Json& event)
	{
		return event.at("volume").get<double>();
	}

	// The audio event as the display has it, which a press or the wheel edits from.
	Json shown(Fixture& f)
	{
		return f.display.project().at("audioEvents")[0];
	}
}

TEST_CASE(
	"the event volume control at the bottom left of a selected audio event drags the selected events' volume", "[unit]")
{
	// Reference manual p. 401: a fader at the bottom left of the event, here 16 dp in from its start.
	Fixture f;
	// An unselected event shows no volume control: a drag from there moves the event, as with the fade handles, and
	// selects it. From 2 to 3 seconds.
	f.drag(216, 36, 316, 36);
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioEvents")[0].at("position") == 144000; }));
	CHECK(eventVolume(f.audioEvents()[0]) == 0.0);
	// Selected, 10 dp down a 40 dp lane, from 0 dB half way up (+6 dB at the top): -6 dB.
	f.drag(316, 36, 316, 46);
	REQUIRE(f.waitUntil([&f] { return std::abs(eventVolume(f.audioEvents()[0]) + 6.0) < 0.1; }));
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});
	// The event shows its volume as a line, and the selected one its fade handles and its volume control.
	REQUIRE(f.waitUntil([&f] { return !fadeLines(f).lanes().empty() && fadeLines(f).lanes()[0].volumes.size() == 1; }));
	CHECK(fadeLines(f).lanes()[0].handles.size() == 2);
	CHECK(fadeLines(f).lanes()[0].faders.size() == 1);
	CHECK(std::abs(fadeLines(f).lanes()[0].volumes[0].gain - 0.5) < 0.01);
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return eventVolume(f.audioEvents()[0]) == 0.0; }));
	// Elsewhere, at the top middle too, a drag moves the event.
	f.drag(325, 3, 425, 3);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("position") == 192000; }));
	CHECK(eventVolume(f.audioEvents()[0]) == 0.0);
}

TEST_CASE(
	"an audio event's waveform is drawn with its volume and volume curve, also while the volume is dragged", "[unit]")
{
	// Reference manual pp. 399, 402: the waveform image changes with the volume.
	Fixture f;
	const auto waveVolume = [&f]() -> const ui::VolumeLine*
	{
		Rml::ElementList waves;
		f.document.QuerySelectorAll(waves, ".waveforms waveform");
		const auto* wave = waves.size() == 1 ? dynamic_cast<ui::Waveform*>(waves[0]) : nullptr;
		return wave != nullptr ? &wave->volume() : nullptr;
	};
	f.call("audioEvent.set", {{"event", f.event}, {"volume", -6.0}});
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event}, {"points", {{{"position", 100}, {"volume", -6.0}, {"curve", 0.0}}}}});
	REQUIRE(f.waitUntil(
		[&]
		{
			const ui::VolumeLine* volume = waveVolume();
			return volume != nullptr && volume->points.size() == 1 && std::abs(volume->gain - 0.5) < 0.01;
		}));
	CHECK(std::abs(waveVolume()->points[0].gain - 0.5) < 0.01);
	CHECK(waveVolume()->rate > 0.0);
	// At 0 dB without a curve, it is drawn as the peaks are.
	f.call("history.undo");
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return waveVolume() != nullptr && waveVolume()->rate == 0.0; }));

	// While the event volume control is dragged 10 dp down the 40 dp lane, it follows: -6 dB.
	f.display.select({f.event});
	f.step();
	f.automation.press(std::nullopt, f.at(216, 36), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(216, 46));
	f.step();
	CHECK(std::abs(waveVolume()->gain - 0.5) < 0.01);
	f.automation.release(std::nullopt, f.at(216, 46), ui::MouseButton::Left);
	REQUIRE(f.waitUntil([&f] { return std::abs(eventVolume(f.audioEvents()[0]) + 6.0) < 0.1; }));
	CHECK(f.waitUntil([&] { return std::abs(waveVolume()->gain - 0.5) < 0.01; }));

	// And while the draw tool drags a curve point: one at 0 dB, a quarter up, 5 dp up is 0.75 in all, the point 1.5.
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event}, {"points", {{{"position", 9600}, {"volume", 0.0}, {"curve", 0.0}}}}});
	REQUIRE(f.waitUntil([&] { return waveVolume()->points.size() == 1; }));
	f.display.setTool(ui::Tool::Draw);
	f.automation.press(std::nullopt, f.at(220, 30), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(220, 25));
	f.step();
	CHECK(std::abs(waveVolume()->points[0].gain - 1.5) < 0.01);
	f.automation.release(std::nullopt, f.at(220, 25), ui::MouseButton::Left);
	REQUIRE(f.waitUntil(
		[&f] { return std::abs(f.audioEvents()[0].at("volumeCurve")[0].at("volume").get<double>() - 3.52) < 0.05; }));
}

TEST_CASE("a selected audio event too narrow for its volume control shows none", "[unit]")
{
	// The control sits 16 dp in from the start, so an event under 32 dp has no room for it beside its edges: 30 dp
	// here, 2 to 2.3 seconds.
	Fixture f;
	f.call("event.resize", {{"events", {f.event}}, {"edge", "end"}, {"delta", -9600}});
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("length") == 14400; }));
	f.display.select({f.event});
	// Its fade handles show at its edges, once the display has the shorter event.
	REQUIRE(f.waitUntil(
		[&f]
		{
			return !fadeLines(f).lanes().empty() && fadeLines(f).lanes()[0].handles.size() == 2 &&
				std::abs(fadeLines(f).lanes()[0].handles[1] - 2.3) < 1e-6;
		}));
	CHECK(fadeLines(f).lanes()[0].faders.empty());
	// A drag from its bottom left, where the control would be, moves the event and leaves its volume alone.
	f.drag(216, 36, 316, 39);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("position") == 144000; }));
	CHECK(eventVolume(f.audioEvents()[0]) == 0.0);
}

TEST_CASE("the event volume control works with the draw tool too, instead of adding a curve point", "[unit]")
{
	// Reference manual p. 401: the object selection and the draw tool both drag the event volume.
	Fixture f;
	f.display.setTool(ui::Tool::Draw);
	f.display.select({f.event});
	f.drag(216, 36, 216, 46);
	REQUIRE(f.waitUntil([&f] { return std::abs(eventVolume(f.audioEvents()[0]) + 6.0) < 0.1; }));
	CHECK(f.audioEvents()[0].at("volumeCurve").empty());
}

TEST_CASE("dragging the event volume shows the volume and its change, and Shift drags it in finer steps", "[unit]")
{
	// Reference manual p. 402: the change from the volume before the drag shows in brackets.
	Fixture f;
	f.display.select({f.event});
	f.step();
	Rml::Element* readout = f.document.QuerySelector(".volume-readout");
	REQUIRE(readout != nullptr);
	CHECK_FALSE(readout->IsClassSet("shown"));
	// 10 dp down the 40 dp lane, from 0 dB half way up: -6 dB.
	f.automation.press(std::nullopt, f.at(216, 36), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(216, 46));
	f.step();
	CHECK(readout->IsClassSet("shown"));
	CHECK(readout->GetInnerRML() == "-6.0 dB (-6.0)");
	// With Shift, 20 dp further move it as 2 dp would: 12 dp in all, -7.9 dB.
	f.automation.move(std::nullopt, f.at(216, 66), {"shift"});
	f.step();
	CHECK(readout->GetInnerRML() == "-7.9 dB (-7.9)");
	f.automation.release(std::nullopt, f.at(216, 66), ui::MouseButton::Left, {"shift"});
	f.step();
	REQUIRE(f.waitUntil([&f] { return std::abs(eventVolume(shown(f)) + 7.9) < 0.05; }));
	CHECK_FALSE(readout->IsClassSet("shown"));
	// The next drag measures its change from there: 4 dp up, +3.5 dB.
	f.automation.press(std::nullopt, f.at(216, 36), ui::MouseButton::Left);
	f.automation.move(std::nullopt, f.at(216, 32));
	f.step();
	CHECK(readout->GetInnerRML() == "-4.4 dB (+3.5)");
	f.automation.release(std::nullopt, f.at(216, 32), ui::MouseButton::Left);
	REQUIRE(f.waitUntil([&f] { return std::abs(eventVolume(shown(f)) + 4.42) < 0.05; }));
}

TEST_CASE("with editing.wheelEventVolumeAndFades, the mouse wheel over an audio event changes its volume, with Shift "
		  "its fades",
	"[unit]")
{
	// Reference manual pp. 382, 1597. The event goes from 200 to 250 dp, at 0.01 seconds per dp.
	Fixture f;
	const auto wheel = [&f](double x, float lines, const std::vector<std::string>& modifiers = {})
	{
		f.automation.wheel(std::nullopt, f.at(x, 20), 0.0F, lines, modifiers);
		f.step();
	};
	const auto steps = [&f] { return f.call("history.get").at("steps").size(); };
	// Off by default: the wheel scrolls, as without an event under it.
	const size_t before = steps();
	wheel(210, -1.0F);
	wheel(210, -1.0F, {"shift"});
	CHECK(steps() == before);
	f.call("settings.set", {{"key", "editing.wheelEventVolumeAndFades"}, {"value", true}});
	f.step();
	// Up is 1 dB louder a line, down quieter, each line an undo step.
	wheel(210, -2.0F);
	REQUIRE(f.waitUntil([&f] { return eventVolume(shown(f)) == 2.0; }));
	wheel(240, 3.0F);
	REQUIRE(f.waitUntil([&f] { return eventVolume(shown(f)) == -1.0; }));
	CHECK(steps() == before + 2);
	// No louder than +6 dB.
	wheel(225, -20.0F);
	REQUIRE(f.waitUntil([&f] { return eventVolume(shown(f)) == 6.0; }));
	// With Shift, the left half moves the end of the fade in, the right half the start of the fade out: up lengthens
	// them by 10 dp a line, here 0.1 seconds.
	wheel(210, -1.0F, {"shift"});
	REQUIRE(f.waitUntil([&f] { return shown(f).at("fadeIn").at("length") == 4800; }));
	wheel(240, -2.0F, {"shift"});
	REQUIRE(f.waitUntil([&f] { return shown(f).at("fadeOut").at("length") == 9600; }));
	// Some systems turn the wheel with Shift into one across: that moves the fade as the wheel's lines do.
	f.automation.wheel(std::nullopt, f.at(240, 20), -1.0F, 0.0F, {"shift"});
	f.step();
	REQUIRE(f.waitUntil([&f] { return shown(f).at("fadeOut").at("length") == 14400; }));
	// Down shortens them, to none at the least; and they don't cross.
	wheel(240, 5.0F, {"shift"});
	REQUIRE(f.waitUntil([&f] { return shown(f).at("fadeOut").at("length") == 0; }));
	wheel(210, -10.0F, {"shift"});
	REQUIRE(f.waitUntil([&f] { return shown(f).at("fadeIn").at("length") == 24000; }));
	// Over no event, the wheel scrolls.
	const size_t now = steps();
	wheel(500, -1.0F);
	wheel(500, -1.0F, {"shift"});
	CHECK(steps() == now);
	CHECK(eventVolume(shown(f)) == 6.0);
}

TEST_CASE("quick mouse wheel lines over an audio event add up before the display has the first", "[unit]")
{
	// A quick turn brings several lines in one frame, before the project read after the first is in.
	Fixture f;
	f.call("settings.set", {{"key", "editing.wheelEventVolumeAndFades"}, {"value", true}});
	f.step();
	const size_t before = f.call("history.get").at("steps").size();
	f.automation.wheel(std::nullopt, f.at(210, 20), 0.0F, -1.0F);
	f.automation.wheel(std::nullopt, f.at(210, 20), 0.0F, -1.0F);
	REQUIRE(f.waitUntil([&f] { return eventVolume(shown(f)) == 2.0; }));
	CHECK(f.call("history.get").at("steps").size() == before + 2);
	// With Shift, twice the length of one line for the fade in: 0.2 seconds.
	f.automation.wheel(std::nullopt, f.at(210, 20), 0.0F, -1.0F, {"shift"});
	f.automation.wheel(std::nullopt, f.at(210, 20), 0.0F, -1.0F, {"shift"});
	REQUIRE(f.waitUntil([&f] { return shown(f).at("fadeIn").at("length") == 9600; }));
	CHECK(eventVolume(shown(f)) == 2.0);
}

TEST_CASE("the draw tool adds and drags volume curve points, the erase tool removes them", "[unit]")
{
	Fixture f;
	f.display.setTool(ui::Tool::Draw);
	// A click on the event adds a point there: 0.15 seconds in, a quarter up the lane (-6 dB).
	f.click(215, 30);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").size() == 1; }));
	Json point = f.audioEvents()[0].at("volumeCurve")[0];
	CHECK(point.at("position") == 7200);
	CHECK(std::abs(point.at("volume").get<double>() + 6.0) < 0.1);
	REQUIRE(f.waitUntil([&f] { return !fadeLines(f).lanes().empty() && fadeLines(f).lanes()[0].volumes.size() == 1; }));
	CHECK(fadeLines(f).lanes()[0].volumes[0].points.size() == 1);
	// What the display shows: the point at a clip frame.
	const auto shows = [&f](size_t points, int64_t first)
	{
		return f.waitUntil(
			[&f, points, first]
			{
				const std::vector<ui::VolumeLine>& lines = fadeLines(f).lanes()[0].volumes;
				return lines.size() == 1 && lines[0].points.size() == points && lines[0].points[0].position == first;
			});
	};

	// Dragging it moves it: 0.3 seconds in, three quarters up (+3.5 dB).
	f.drag(215, 30, 230, 10);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve")[0].at("position") == 14400; }));
	point = f.audioEvents()[0].at("volumeCurve")[0];
	CHECK(std::abs(point.at("volume").get<double>() - 3.5) < 0.1);
	CHECK(f.audioEvents()[0].at("volumeCurve").size() == 1);
	REQUIRE(shows(1, 14400));
	f.click(240, 20);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").size() == 2; }));
	REQUIRE(shows(2, 14400));

	// The erase tool on a point removes the point, not the event.
	f.display.setTool(ui::Tool::Erase);
	f.click(230, 10);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").size() == 1; }));
	CHECK(f.audioEvents()[0].at("volumeCurve")[0].at("position") == 19200);

	// An unselected event shows no points, so the erase tool there removes the event, not a point (#670).
	f.display.select({});
	f.click(240, 20);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().empty(); }));
}

TEST_CASE("the draw tool selects curve points, with Shift several, and Delete removes them", "[unit]")
{
	// Reference manual p. 400: a click on a point selects it, Shift and a click adds one, Delete removes them.
	Fixture f;
	f.display.setTool(ui::Tool::Draw);
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event},
			{"points",
				{{{"position", 4800}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 9600}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 14400}, {"volume", -6.0}, {"curve", 0.0}}}}});
	f.display.select({f.event});
	// Which points the volume line draws as selected.
	const auto selected = [&f](std::vector<size_t> points, size_t of = 3)
	{
		return f.waitUntil(
			[&f, &points, of]
			{
				const std::vector<ui::VolumeLine>& lines = fadeLines(f).lanes()[0].volumes;
				return lines.size() == 1 && lines[0].points.size() == of && lines[0].selected == points;
			});
	};
	REQUIRE(selected({}));
	// The points at 0.1, 0.2 and 0.3 seconds into the event from 2 seconds, a quarter up the 40 dp lane.
	f.click(210, 30);
	CHECK(selected({0}));
	f.click(230, 30);
	CHECK(selected({2}));
	f.click(210, 30, {"shift"});
	CHECK(selected({0, 2}));
	f.click(230, 30, {"shift"}); // again: no longer
	CHECK(selected({0}));
	f.click(230, 30, {"shift"});
	CHECK(f.audioEvents()[0].at("volumeCurve").size() == 3); // selecting changes nothing

	// Delete removes the selected points rather than the event, as one undo step.
	f.run("edit.delete");
	REQUIRE(
		f.waitUntil([&f] { return f.audioEvents().size() == 1 && f.audioEvents()[0].at("volumeCurve").size() == 1; }));
	CHECK(f.audioEvents()[0].at("volumeCurve")[0].at("position") == 9600);
	CHECK(f.waitUntil(
		[&f]
		{
			const std::vector<ui::VolumeLine>& lines = fadeLines(f).lanes()[0].volumes;
			return lines.size() == 1 && lines[0].points.size() == 1 && lines[0].selected.empty();
		}));
	// The selected points go when their event leaves the selection: selected again, Delete removes the event.
	f.click(220, 30);
	CHECK(selected({0}, 1));
	f.display.setTool(ui::Tool::ObjectSelection);
	f.click(150, 60); // the MIDI part
	f.click(240, 20);
	CHECK(selected({}, 1));
	f.run("edit.delete");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().empty(); }));
}

TEST_CASE("a draw tool drag off the curve points selects those in its rectangle, with Shift adds them", "[unit]")
{
	// Reference manual p. 400: click and draw a rectangle to select several points; a click still adds one.
	Fixture f;
	f.display.setTool(ui::Tool::Draw);
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event},
			{"points",
				{{{"position", 4800}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 9600}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 14400}, {"volume", -6.0}, {"curve", 0.0}}}}});
	f.display.select({f.event});
	const auto selected = [&f](std::vector<size_t> points)
	{
		return f.waitUntil(
			[&f, &points]
			{
				const std::vector<ui::VolumeLine>& lines = fadeLines(f).lanes()[0].volumes;
				return lines.size() == 1 && lines[0].points.size() == 3 && lines[0].selected == points;
			});
	};
	REQUIRE(selected({}));
	const size_t before = f.call("history.get").at("steps").size();
	// Around the points at 0.1 and 0.2 seconds into the event, a quarter up the 40 dp lane.
	f.drag(202, 38, 225, 22);
	CHECK(selected({0, 1}));
	f.drag(226, 38, 238, 22, {"shift"});
	CHECK(selected({0, 1, 2}));
	f.drag(202, 38, 215, 22); // without Shift in place of them
	CHECK(selected({0}));
	CHECK(f.audioEvents()[0].at("volumeCurve").size() == 3);
	CHECK(f.call("history.get").at("steps").size() == before); // selecting changes nothing
	f.run("edit.delete");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").size() == 2; }));
}

// Reference manual pp. 258, 400 (#2206): the Nudge buttons move curve points by the nudge grid's step, here 10 ms,
// while the snap grid's is 100 ms.
TEST_CASE("Nudge Left and Right move the selected curve points by the nudge grid's step", "[unit]")
{
	Fixture f;
	f.call("snap.set", {{"grid", "100ms"}});
	f.call("nudge.set", {{"linkToGrid", false}, {"format", "seconds"}, {"grid", "10ms"}});
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event},
			{"points",
				{{{"position", 4800}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 14400}, {"volume", -6.0}, {"curve", 0.0}}}}});
	f.display.setTool(ui::Tool::Draw);
	f.display.select({f.event});
	REQUIRE(f.waitUntil(
		[&f]
		{
			return f.display.snap().grid() == engine::GridType::Ms100 &&
				f.display.nudge().grids.at(static_cast<size_t>(engine::GridFormat::Seconds)) ==
				engine::GridType::Ms10 &&
				!fadeLines(f).lanes().empty() && fadeLines(f).lanes()[0].volumes.size() == 1 &&
				fadeLines(f).lanes()[0].volumes[0].points.size() == 2;
		}));
	const auto first = [&f] { return f.audioEvents()[0].at("volumeCurve")[0].at("position").get<int64_t>(); };
	f.click(210, 30); // selects the first point
	f.run("edit.nudgeRight");
	REQUIRE(f.waitUntil([&first] { return first() == 5280; })); // 4800 and 10 ms, not the snap grid's 100 ms
	f.run("edit.nudgeLeft");
	REQUIRE(f.waitUntil([&first] { return first() == 4800; }));
	CHECK(f.audioEvents()[0].at("position") == 96000);
}

TEST_CASE("opening another project deselects the volume curve points of an event with the same id", "[unit]")
{
	// #2960: the project loaded has the same ids and curve; with its event selected, Delete removes the event, not
	// the point selected before.
	const test::TempDir dir;
	Fixture f;
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event},
			{"points",
				{{{"position", 4800}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 14400}, {"volume", -6.0}, {"curve", 0.0}}}}});
	const std::string path = (dir.path() / "song.dawproject").u8string();
	f.call("project.save", {{"path", path}, {"embedMedia", false}});
	f.display.setTool(ui::Tool::Draw);
	f.display.select({f.event});
	REQUIRE(f.waitUntil(
		[&f]
		{
			return !fadeLines(f).lanes().empty() && fadeLines(f).lanes()[0].volumes.size() == 1 &&
				fadeLines(f).lanes()[0].volumes[0].points.size() == 2;
		}));
	f.click(210, 30); // selects the first point
	REQUIRE(fadeLines(f).lanes()[0].volumes[0].selected == std::vector<size_t>{0});
	const uint64_t answers = f.display.answers();
	f.call("project.load", {{"path", path}});
	REQUIRE(f.waitUntil([&f, answers] { return f.display.answers() > answers; }));
	CHECK(f.display.selection().empty());
	f.display.select({f.event});
	f.run("edit.delete");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().empty(); }));
}

TEST_CASE("Nudge Left and Right move the selected curve points by a grid step instead of the event", "[unit]")
{
	// Reference manual p. 400: select curve points and use the Nudge buttons.
	Fixture f;
	f.call("snap.set", {{"grid", "100ms"}});
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event},
			{"points",
				{{{"position", 4800}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 14400}, {"volume", -6.0}, {"curve", 0.0}}}}});
	f.display.setTool(ui::Tool::Draw);
	f.display.select({f.event});
	REQUIRE(f.waitUntil(
		[&f]
		{
			return f.display.snap().grid() == engine::GridType::Ms100 && !fadeLines(f).lanes().empty() &&
				fadeLines(f).lanes()[0].volumes.size() == 1 && fadeLines(f).lanes()[0].volumes[0].points.size() == 2;
		}));
	const auto steps = [&f] { return f.call("history.get").at("steps").size(); };
	// Where the first point is, once the display shows it there too, so that the next nudge goes on from there.
	const auto first = [&f]
	{
		const int64_t position = f.audioEvents()[0].at("volumeCurve")[0].at("position").get<int64_t>();
		const std::vector<ui::VolumeLine>& lines = fadeLines(f).lanes()[0].volumes;
		return lines.size() == 1 && !lines[0].points.empty() && lines[0].points[0].position == position ? position
																										: int64_t{-1};
	};
	f.click(210, 30); // selects the first point
	const size_t before = steps();
	f.run("edit.nudgeRight");
	REQUIRE(f.waitUntil([&first] { return first() == 9600; }));
	CHECK(f.audioEvents()[0].at("volumeCurve")[1].at("position") == 14400);
	CHECK(f.audioEvents()[0].at("position") == 96000);
	CHECK(steps() == before + 1);
	// The point stays selected, so the next nudges move it on, as far as the event's start.
	f.run("edit.nudgeLeft");
	REQUIRE(f.waitUntil([&first] { return first() == 4800; }));
	f.run("edit.nudgeLeft");
	REQUIRE(f.waitUntil([&first] { return first() == 0; }));
	f.run("edit.nudgeLeft");
	f.step();
	CHECK(first() == 0);
	CHECK(steps() == before + 3); // the last nudge changed nothing
	// Without selected points the event moves.
	f.display.select({});
	f.display.select({f.event});
	f.run("edit.nudgeRight");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("position") == 100800; }));
	CHECK(first() == 0);
}

TEST_CASE("Nudges in a row move the selected curve points on before the project has them, together inside the event",
	"[unit]")
{
	// Reference manual p. 400: a held Nudge key, or nudges from a script, repeat faster than the project reads.
	Fixture f;
	f.call("snap.set", {{"grid", "100ms"}});
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event},
			{"points",
				{{{"position", 4800}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 9600}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 21600}, {"volume", -6.0}, {"curve", 0.0}}}}});
	f.display.setTool(ui::Tool::Draw);
	f.display.select({f.event});
	REQUIRE(f.waitUntil(
		[&f]
		{
			return f.display.snap().grid() == engine::GridType::Ms100 && !fadeLines(f).lanes().empty() &&
				fadeLines(f).lanes()[0].volumes.size() == 1 && fadeLines(f).lanes()[0].volumes[0].points.size() == 3;
		}));
	f.drag(202, 38, 225, 22); // selects the first two points
	REQUIRE(f.waitUntil([&f] { return fadeLines(f).lanes()[0].volumes[0].selected == std::vector<size_t>{0, 1}; }));
	const auto positions = [&f]
	{
		std::vector<int64_t> at;
		const Json curve = f.audioEvents()[0].at("volumeCurve");
		for (const Json& point : curve)
			at.push_back(point.at("position").get<int64_t>());
		return at;
	};
	const size_t before = f.call("history.get").at("steps").size();
	f.run("edit.nudgeRight");
	f.run("edit.nudgeRight");
	REQUIRE(f.waitUntil([&positions] { return positions() == std::vector<int64_t>{14400, 19200, 21600}; }));
	CHECK(f.audioEvents()[0].at("position") == 96000);
	// Past the event's start the points stop together, keeping the shape between them.
	for (int i = 0; i < 4; ++i)
		f.run("edit.nudgeLeft");
	// Delete before the project read removes the points where the nudges left them, not the event.
	f.run("edit.delete");
	REQUIRE(f.waitUntil([&positions] { return positions() == std::vector<int64_t>{21600}; }));
	CHECK(f.audioEvents().size() == 1);
	CHECK(f.audioEvents()[0].at("position") == 96000);
	CHECK(f.call("history.get").at("steps").size() == before + 6);
	f.call("history.undo");
	REQUIRE(f.waitUntil([&positions] { return positions() == std::vector<int64_t>{0, 4800, 21600}; }));
}

TEST_CASE("the draw tool shows a handle between two curve points, which bends the curve between them", "[unit]")
{
	// Reference manual p. 400: move the mouse between two points and drag the handle that appears.
	Fixture f;
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event},
			{"points",
				{{{"position", 4800}, {"volume", -12.0}, {"curve", 0.0}},
					{{"position", 19200}, {"volume", 0.0}, {"curve", 0.0}}}}});
	f.display.setTool(ui::Tool::Draw);
	f.display.select({f.event});
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	const auto moveTo = [&f, lanes](double x, double y)
	{
		f.window.context().ProcessMouseMove(
			static_cast<int>(lanes->GetAbsoluteLeft() + x), static_cast<int>(lanes->GetAbsoluteTop() + y), 0);
		f.step();
	};
	const auto bend = [&f](std::optional<size_t> wanted)
	{
		return f.waitUntil(
			[&f, wanted]
			{
				const std::vector<ui::VolumeLine>& lines = fadeLines(f).lanes()[0].volumes;
				return lines.size() == 1 && lines[0].points.size() == 2 && lines[0].bend == wanted;
			});
	};
	REQUIRE(bend(std::nullopt));
	// Between the points at 0.1 and 0.4 seconds into the event the handle shows, before the first one none.
	moveTo(225, 10);
	CHECK(bend(0));
	moveTo(205, 10);
	CHECK(bend(std::nullopt));

	// The handle sits half way, where the straight line has 0.63 of the gain: 27.5 dp down the 40 dp lane. A drag up
	// by a quarter of the lane bends the rising curve upwards by half, as one undo step.
	const size_t before = f.call("history.get").at("steps").size();
	f.drag(225, 27, 225, 17);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve")[0].at("curve") != 0.0; }));
	const Json curve = f.audioEvents()[0].at("volumeCurve");
	CHECK(curve.size() == 2);
	CHECK(std::abs(curve[0].at("curve").get<double>() - 0.5) < 0.01);
	CHECK(curve[0].at("position") == 4800);
	CHECK(f.call("history.get").at("steps").size() == before + 1);
	// A falling curve bends the other way: a drag up lowers its bend.
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event},
			{"points",
				{{{"position", 4800}, {"volume", 0.0}, {"curve", 0.0}},
					{{"position", 19200}, {"volume", -12.0}, {"curve", 0.0}}}}});
	REQUIRE(f.waitUntil(
		[&f]
		{
			const std::vector<ui::VolumeLine>& lines = fadeLines(f).lanes()[0].volumes;
			return lines.size() == 1 && lines[0].points.size() == 2 && lines[0].points[0].gain == 1.0;
		}));
	f.drag(225, 27, 225, 17);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve")[0].at("curve") != 0.0; }));
	CHECK(std::abs(f.audioEvents()[0].at("volumeCurve")[0].at("curve").get<double>() + 0.5) < 0.01);
	// A level line has nothing to bend: no handle, and a drag there changes no curve.
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event},
			{"points",
				{{{"position", 4800}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 19200}, {"volume", -6.0}, {"curve", 0.0}}}}});
	REQUIRE(f.waitUntil(
		[&f]
		{
			const std::vector<ui::VolumeLine>& lines = fadeLines(f).lanes()[0].volumes;
			return lines.size() == 1 && lines[0].points.size() == 2 && lines[0].points[0].gain < 1.0 &&
				lines[0].points[0].gain == lines[0].points[1].gain;
		}));
	moveTo(225, 30);
	CHECK(bend(std::nullopt));
	const size_t level = f.call("history.get").at("steps").size();
	f.drag(225, 30, 225, 20);
	f.step();
	CHECK(f.audioEvents()[0].at("volumeCurve")[0].at("curve") == 0.0);
	CHECK(f.call("history.get").at("steps").size() == level);
}

TEST_CASE("Ctrl and the draw tool draw a volume curve in place of the points the drawing passes", "[unit]")
{
	// Reference manual p. 400: a point where the press was and one at each move, as one undo step.
	Fixture f;
	f.display.setTool(ui::Tool::Draw);
	f.click(225, 20);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").size() == 1; }));
	f.automation.press(std::nullopt, f.at(210, 20), ui::MouseButton::Left, {"ctrl"});
	f.automation.move(std::nullopt, f.at(220, 10), {"ctrl"});
	f.automation.move(std::nullopt, f.at(230, 30), {"ctrl"});
	f.automation.release(std::nullopt, f.at(240, 20), ui::MouseButton::Left, {"ctrl"});
	f.step();
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").size() == 4; }));
	const Json curve = f.audioEvents()[0].at("volumeCurve");
	const std::vector<std::pair<int64_t, double>> drawn = {{4800, 0.0}, {9600, 3.5}, {14400, -6.0}, {19200, 0.0}};
	for (size_t i = 0; i < drawn.size(); ++i)
	{
		CHECK(curve[i].at("position") == drawn[i].first);
		CHECK(std::abs(curve[i].at("volume").get<double>() - drawn[i].second) < 0.1);
	}
	f.call("history.undo");
	CHECK(f.audioEvents()[0].at("volumeCurve").size() == 1);
}

TEST_CASE(
	"a drawn volume curve stays inside the event, ends where it is let go and redraws where it goes back", "[unit]")
{
	// Reference manual p. 400. The event is 200 to 250 dp, 480 frames a dp; the drawing has a point every 4 dp.
	Fixture f;
	f.display.setTool(ui::Tool::Draw);
	const auto draw = [&f](const std::vector<std::pair<double, double>>& path)
	{
		f.automation.press(
			std::nullopt, f.at(path.front().first, path.front().second), ui::MouseButton::Left, {"ctrl"});
		for (size_t i = 1; i + 1 < path.size(); ++i)
			f.automation.move(std::nullopt, f.at(path[i].first, path[i].second), {"ctrl"});
		f.automation.release(
			std::nullopt, f.at(path.back().first, path.back().second), ui::MouseButton::Left, {"ctrl"});
		f.step();
	};
	const auto positions = [&f]
	{
		std::vector<int64_t> result;
		const Json curve = f.audioEvents()[0].at("volumeCurve");
		for (const Json& point : curve)
			result.push_back(point.at("position").get<int64_t>());
		return result;
	};
	SECTION("past the end, one point at the edge")
	{
		draw({{240, 20}, {248, 20}, {256, 20}, {264, 20}, {272, 20}, {280, 20}});
		REQUIRE(f.waitUntil([&f] { return !f.audioEvents()[0].at("volumeCurve").empty(); }));
		CHECK(positions() == std::vector<int64_t>{19200, 23040, 24000});
	}
	SECTION("a point where it is let go, also less than 4 dp from the last")
	{
		draw({{210, 20}, {220, 20}, {222, 20}});
		REQUIRE(f.waitUntil([&f] { return !f.audioEvents()[0].at("volumeCurve").empty(); }));
		CHECK(positions() == std::vector<int64_t>{4800, 9600, 10560});
	}
	SECTION("going back over the drawing replaces its points there")
	{
		draw({{210, 20}, {220, 20}, {230, 10}, {240, 20}, {225, 30}, {225, 30}});
		REQUIRE(f.waitUntil([&f] { return !f.audioEvents()[0].at("volumeCurve").empty(); }));
		CHECK(positions() == std::vector<int64_t>{4800, 9600, 12000, 19200});
		CHECK(std::abs(f.audioEvents()[0].at("volumeCurve")[2].at("volume").get<double>() + 6.0) < 0.1);
	}
}

TEST_CASE("the draw and erase tools pass over curve points outside the event, which it doesn't show", "[unit]")
{
	// A split keeps the whole curve in both halves: the point 0.1 seconds in lies before the right half's start.
	Fixture f;
	f.display.setTool(ui::Tool::Draw);
	f.click(210, 30);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").size() == 1; }));
	const uint64_t right = f.call("event.split", {{"events", {f.event}}, {"positions", {96000 + 5280}}})
							   .at("events")
							   .at(0)
							   .get<uint64_t>();
	const auto curve = [&f, right]
	{
		for (const Json& each : f.audioEvents())
			if (each.at("id") == right)
				return each.at("volumeCurve");
		return Json();
	};
	REQUIRE(f.waitUntil([&f] { return !fadeLines(f).lanes().empty() && fadeLines(f).lanes()[0].volumes.size() == 2; }));
	REQUIRE(curve().size() == 1);
	f.display.select({right});

	// The draw tool within the hidden point's reach adds a point and leaves the hidden one where it is.
	f.click(216, 36);
	REQUIRE(f.waitUntil([&curve] { return curve().size() == 2; }));
	CHECK(curve()[0].at("position") == 4800);

	// The erase tool 2 dp inside the right half, within the hidden point's reach and out of the new one's, removes the
	// event, not a point.
	f.display.setTool(ui::Tool::Erase);
	f.click(212, 24);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 1; }));
	CHECK(f.audioEvents()[0].at("id") == f.event);
}

TEST_CASE("volume curve points on a warped event go where its waveform shows their clip frames", "[unit]")
{
	Fixture f;
	// At 240 BPM in musical mode the clip plays at half speed at the project's 120: the event's 24000 clip frames
	// play from 2 to 3 seconds, at 24000 clip frames a second (#965).
	const Json clip = f.audioEvents()[0].at("clip");
	f.call("clip.setWarp", {{"clip", clip}, {"musical", true}});
	f.call("clip.setWarp", {{"clip", clip}, {"tempo", 240.0}});
	REQUIRE(f.waitUntil([&f] { return std::abs(f.lanes("events")[0].events[0].length - 1.0) < 1e-6; }));
	f.display.setTool(ui::Tool::Draw);
	// A click half way through the event adds a point at its middle clip frame, drawn there.
	f.click(250, 30);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").size() == 1; }));
	CHECK(f.audioEvents()[0].at("volumeCurve")[0].at("position") == 12000);
	REQUIRE(f.waitUntil([&f] { return !fadeLines(f).lanes().empty() && fadeLines(f).lanes()[0].volumes.size() == 1; }));
	const ui::VolumeLine line = fadeLines(f).lanes()[0].volumes[0];
	CHECK(std::abs(line.rate - 24000.0) < 1e-6);
	CHECK(std::abs(line.start + (static_cast<double>(12000 - line.offset) / line.rate) - 2.5) < 1e-6);
	// Dragged a quarter of a second on, it is three quarters through; dragged past the event's end, at its end.
	f.drag(250, 30, 275, 30);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve")[0].at("position") == 18000; }));
	REQUIRE(f.waitUntil(
		[&f] { return f.display.project().at("audioEvents")[0].at("volumeCurve")[0].at("position") == 18000; }));
	f.drag(275, 30, 400, 30);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve")[0].at("position") == 24000; }));
	CHECK(f.audioEvents()[0].at("volumeCurve").size() == 1);
}

TEST_CASE("the time warp tool's Free Warp on a warped event puts the marker at the clip frames it drags", "[unit]")
{
	Fixture f;
	// At 240 BPM in musical mode the event's 24000 clip frames play from 2 to 3 seconds, at 24000 a second (#1184).
	const Json clip = f.audioEvents()[0].at("clip");
	f.call("clip.setWarp", {{"clip", clip}, {"musical", true}});
	f.call("clip.setWarp", {{"clip", clip}, {"tempo", 240.0}});
	REQUIRE(f.waitUntil([&f] { return std::abs(f.lanes("events")[0].events[0].length - 1.0) < 1e-6; }));
	f.display.setTool(ui::Tool::TimeWarp);
	f.display.setWarpMode(ui::WarpMode::Free);
	const auto markers = [&f, &clip]
	{
		const Json project = f.call("project.get");
		for (const Json& each : project.at("clips"))
			if (each.at("id") == clip)
				return each.at("warp").at("markers");
		return Json::array();
	};
	// A drag from a quarter through the event to half way: clip frame 6000 plays where 12000 did.
	f.drag(225, 30, 250, 30);
	REQUIRE(f.waitUntil([&markers] { return markers().size() == 1; }));
	CHECK(markers()[0] == Json{{"position", 6000}, {"target", 12000}});
}

TEST_CASE("the draw tool's click near a curve point leaves it, a drag moves it by the drag's distance", "[unit]")
{
	Fixture f;
	// A point at 0 dB (half way up the lane), 0.2 seconds into the event.
	f.call("audioEvent.setVolumeCurve", {{"event", f.event}, {"points", {{{"position", 9600}, {"volume", 0.0}}}}});
	REQUIRE(f.waitUntil(
		[&f]
		{
			return !fadeLines(f).lanes().empty() && fadeLines(f).lanes()[0].volumes.size() == 1 &&
				fadeLines(f).lanes()[0].volumes[0].points.size() == 1;
		}));
	f.display.setTool(ui::Tool::Draw);
	// A click 5 dp below the point only presses it.
	f.click(220, 25);
	// A drag that starts 2 dp right of and 4 dp below the point moves it 10 dp right and up: 0.1 seconds later and
	// a quarter of the lane higher (+3.5 dB), not to where the mouse is.
	f.drag(222, 24, 232, 14);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve")[0].at("position") == 14400; }));
	const Json point = f.audioEvents()[0].at("volumeCurve")[0];
	CHECK(std::abs(point.at("volume").get<double>() - 3.5) < 0.1);
	CHECK(f.audioEvents()[0].at("volumeCurve").size() == 1);
	// One undo goes back to the point as it was: the click made no undo step.
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve")[0].at("position") == 9600; }));
	CHECK(f.audioEvents()[0].at("volumeCurve")[0].at("volume") == 0.0);
}

TEST_CASE("the draw tool moves a curve point drawn clipped at the lane's top from its own volume", "[unit]")
{
	Fixture f;
	// Waits until the display shows the event at +3 dB with one point at volume dB, 0.2 seconds in.
	const auto shows = [&f](double volume)
	{
		return f.waitUntil(
			[&f, volume]
			{
				const std::vector<ui::FadeLines::Lane>& lanes = fadeLines(f).lanes();
				if (lanes.empty() || lanes[0].volumes.size() != 1)
					return false;
				const ui::VolumeLine& line = lanes[0].volumes[0];
				return std::abs(line.gain - std::pow(10.0, 3.0 / 20.0)) < 1e-9 && line.points.size() == 1 &&
					line.points[0].position == 9600 &&
					std::abs(line.points[0].gain - std::pow(10.0, volume / 20.0)) < 1e-6;
			});
	};
	const auto pointVolume = [&f] { return f.audioEvents()[0].at("volumeCurve")[0].at("volume").get<double>(); };
	// Event volume +3 dB and a point at +6 dB: +9 dB, above the line's top (+6 dB), so the point is drawn at the top
	// of the lane, though the line would reach it 1.41 times the lane's height up.
	f.call("audioEvent.set", {{"event", f.event}, {"volume", 3.0}});
	f.call("audioEvent.setVolumeCurve", {{"event", f.event}, {"points", {{{"position", 9600}, {"volume", 6.0}}}}});
	REQUIRE(shows(6.0));
	f.display.setTool(ui::Tool::Draw);
	// A drag up leaves the point as it is and sends no edit: the project's revision stays, and it stays modified as it
	// was.
	const Json before = f.call("project.revision");
	f.drag(220, 4, 220, 0);
	CHECK(f.call("project.revision") == before);
	// 4 dp down a 40 dp lane takes a tenth of the lane off its real height: +8.36 dB in all, the point +5.36 dB, not
	// a tenth below the top (+2.1 dB).
	f.drag(220, 1, 220, 5);
	REQUIRE(f.waitUntil([&] { return pointVolume() != 6.0; }));
	CHECK(std::abs(pointVolume() - 5.36) < 0.05);
	CHECK(f.audioEvents()[0].at("volumeCurve")[0].at("position") == 9600);
	// The display has the change before the undo, so the next drag starts from the point as the undo leaves it.
	REQUIRE(shows(pointVolume()));
	f.call("history.undo");
	REQUIRE(shows(6.0));
	CHECK(pointVolume() == 6.0);
	// The next undo step is the curve the test set: the drag up made none.
	f.call("history.undo");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").empty(); }));
	REQUIRE(f.waitUntil(
		[&f]
		{
			const std::vector<ui::FadeLines::Lane>& lanes = fadeLines(f).lanes();
			return !lanes.empty() && lanes[0].volumes.size() == 1 && lanes[0].volumes[0].points.empty();
		}));
	f.call("history.redo");
	REQUIRE(shows(6.0));
	// 20 dp down: half the lane off 1.41, +5.2 dB in all, the point +2.2 dB.
	f.drag(220, 1, 220, 21);
	REQUIRE(f.waitUntil([&] { return pointVolume() != 6.0; }));
	CHECK(std::abs(pointVolume() - 2.2) < 0.05);

	// A point drawn below the top still goes no higher than the top: a press 5 dp below one at -3 dB (0 dB in all,
	// half way up) dragged 25 dp up to the top takes it to +6 dB in all, the point to +3 dB.
	f.call("audioEvent.setVolumeCurve", {{"event", f.event}, {"points", {{{"position", 9600}, {"volume", -3.0}}}}});
	REQUIRE(shows(-3.0));
	f.drag(220, 25, 220, 0);
	REQUIRE(f.waitUntil([&] { return pointVolume() != -3.0; }));
	CHECK(std::abs(pointVolume() - 3.0) < 0.05);
	CHECK(f.audioEvents()[0].at("volumeCurve").size() == 1);
}

TEST_CASE("below 0 dB of event volume, the draw tool takes a curve point no higher than +6 dB", "[unit]")
{
	// #829: a point goes up to +6 dB, so with the event at -12 dB the line reaches -6 dB at most, a quarter up the
	// 40 dp lane, whose top stays +6 dB for every event. A click or drag above that puts the point at +6 dB.
	Fixture f;
	const auto pointVolume = [&f] { return f.audioEvents()[0].at("volumeCurve")[0].at("volume").get<double>(); };
	// Waits until the display shows the event's line with points, at most at gain in all.
	const auto shows = [&f](size_t points, double gain)
	{
		return f.waitUntil(
			[&f, points, gain]
			{
				const std::vector<ui::FadeLines::Lane>& lanes = fadeLines(f).lanes();
				if (lanes.empty() || lanes[0].volumes.size() != 1 || lanes[0].volumes[0].points.size() != points)
					return false;
				const ui::VolumeLine& line = lanes[0].volumes[0];
				return std::abs((line.gain * (points != 0 ? line.points[0].gain : 1.0)) - gain) < 0.01;
			});
	};
	f.call("audioEvent.set", {{"event", f.event}, {"volume", -12.0}});
	REQUIRE(shows(0, 0.25));
	f.display.setTool(ui::Tool::Draw);
	f.click(220, 2);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").size() == 1; }));
	CHECK(pointVolume() == 6.0);
	REQUIRE(shows(1, 0.5));
	// Dragged up to the top, it stays as it is and sends no edit.
	const Json before = f.call("project.revision");
	f.drag(220, 30, 220, 0);
	CHECK(f.call("project.revision") == before);
	CHECK(pointVolume() == 6.0);
	// 5 dp down from there: an eighth of the lane, -12 dB in all, the point 0 dB.
	f.drag(220, 30, 220, 35);
	REQUIRE(f.waitUntil([&] { return pointVolume() != 6.0; }));
	CHECK(std::abs(pointVolume()) < 0.1);
}

TEST_CASE("Remove Volume Curve removes the selected events' curves, or resets them in the selection range", "[unit]")
{
	Fixture f;
	CHECK(f.display.actions().count("audio.removeVolumeCurve") == 1);
	const auto track = f.audioEvents()[0].at("track").get<uint64_t>();
	const auto setCurve = [&f]
	{ f.call("audioEvent.setVolumeCurve", {{"event", f.event}, {"points", {{{"position", 0}, {"volume", -12.0}}}}}); };
	setCurve();
	f.display.select({f.event});
	f.run("audio.removeVolumeCurve");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").empty(); }));

	// In the range from 2.1 to 2.3 seconds the original level, -12 dB outside it.
	setCurve();
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{100800, 110400, {track}});
	f.run("audio.removeVolumeCurve");
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("volumeCurve").size() == 5; }));
	const Json curve = f.audioEvents()[0].at("volumeCurve");
	CHECK(curve[2] == Json{{"position", 4800}, {"volume", 0.0}, {"curve", 0.0}});
	CHECK(curve[3] == Json{{"position", 14400}, {"volume", 0.0}, {"curve", 0.0}});
}

// Reference manual p. 400: the object selection tool's rectangle onto the event volume curve selects the curve points
// in it, with Shift adds them, and two or more selected points open the volume curve editor around them.
TEST_CASE("the object selection tool's rectangle on the volume curve selects the points in it, with Shift adds them",
	"[unit]")
{
	Fixture f;
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event},
			{"points",
				{{{"position", 4800}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 9600}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 14400}, {"volume", -6.0}, {"curve", 0.0}}}}});
	f.display.select({f.event});
	const auto selected = [&f](std::vector<size_t> points)
	{
		return f.waitUntil(
			[&f, &points]
			{
				const std::vector<ui::VolumeLine>& lines = fadeLines(f).lanes()[0].volumes;
				return lines.size() == 1 && lines[0].points.size() == 3 && lines[0].selected == points;
			});
	};
	REQUIRE(selected({}));
	Rml::Element* editor = f.document.QuerySelector(".volume-curve-editor");
	REQUIRE(editor != nullptr);
	CHECK_FALSE(editor->IsClassSet("shown"));
	const size_t before = f.call("history.get").at("steps").size();
	// The points at 0.1, 0.2 and 0.3 seconds into the event from 2 seconds, a quarter up the 40 dp lane, where the line
	// is at 30 dp. A press near the line starts the rectangle there, not a move of the event.
	f.drag(205, 28, 225, 34);
	CHECK(selected({0, 1}));
	f.drag(240, 30, 225, 20, {"shift"}); // from past the last point back over it: Shift adds it
	CHECK(selected({0, 1, 2}));
	f.drag(205, 28, 215, 34); // without Shift in place of them
	CHECK(selected({0}));
	CHECK(f.audioEvents()[0].at("volumeCurve").size() == 3);
	CHECK(f.call("history.get").at("steps").size() == before); // selecting changes nothing
	CHECK(f.audioEvents()[0].at("position") == 96000);         // the event didn't move
	// One selected point shows no editor; two or more do, around them (p. 400): from the first to the last selected
	// point across, 10 dp beyond the highest and the lowest of them up and down, within the lane.
	f.drag(205, 28, 225, 34);
	REQUIRE(selected({0, 1}));
	REQUIRE(f.waitUntil([&] { return editor->IsClassSet("shown"); }));
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	REQUIRE(lanes != nullptr);
	const Rml::Vector2f origin = editor->GetAbsoluteOffset(Rml::BoxArea::Border);
	const Rml::Vector2f size = editor->GetBox().GetSize(Rml::BoxArea::Content);
	CHECK(std::abs(origin.x - (lanes->GetAbsoluteLeft() + 210.0F)) < 1.0F);
	CHECK(std::abs(origin.x + size.x - (lanes->GetAbsoluteLeft() + 220.0F)) < 1.0F);
	CHECK(std::abs(origin.y - (lanes->GetAbsoluteTop() + 20.0F)) < 1.0F);
	CHECK(std::abs(origin.y + size.y - (lanes->GetAbsoluteTop() + 40.0F)) < 1.0F);
	// A click near the line without a drag selects no point and adds none, as a click on the event does.
	f.click(212, 27);
	CHECK(selected({0, 1}));
	CHECK(f.audioEvents()[0].at("volumeCurve").size() == 3);
	CHECK(f.call("history.get").at("steps").size() == before);
}

// Reference manual pp. 400-401: the volume curve editor's smart controls edit the selected curve points: the corners
// tilt and with Alt compress, the middle of the top scales, the top moves, the center of the right border scales around
// a center, and the bottom stretches.
TEST_CASE("the volume curve editor's smart controls edit the selected curve points in one undo step each", "[unit]")
{
	Fixture f;
	// Three points across the event: a tenth in at -12 dB, the middle at 0 dB, and near its end at -12 dB.
	const Json points = {{{"position", 4800}, {"volume", -12.0}, {"curve", 0.0}},
		{{"position", 12000}, {"volume", 0.0}, {"curve", 0.0}},
		{{"position", 21600}, {"volume", -12.0}, {"curve", 0.0}}};
	f.call("audioEvent.setVolumeCurve", {{"event", f.event}, {"points", points}});
	f.display.select({f.event});
	// Zoom onto the event, so that the editor's box is wide enough for its controls apart.
	f.display.zoomTo(2.0, 2.5);
	f.step();
	const ui::TimelineView view = f.display.view();
	const auto xOf = [&view](int64_t clip)
	{ return (2.0 + (static_cast<double>(clip) / 48000.0) - view.start) / view.scale; };
	const auto yOf = [](double db) { return 40.0 - ((std::pow(10.0, db / 20.0) / ui::g_volumeLineTop) * 40.0); };
	const auto fraction = [](double db) { return std::pow(10.0, db / 20.0) / ui::g_volumeLineTop; };
	const auto dbAt = [](double at) { return engine::volumeDb(at * ui::g_volumeLineTop); };
	const double low = fraction(-12.0);
	const double high = fraction(0.0);
	const auto volumes = [&f] { return f.audioEvents()[0].at("volumeCurve"); };
	const auto positions = [&f]
	{
		std::vector<int64_t> at;
		const Json curve = f.audioEvents()[0].at("volumeCurve");
		for (const Json& point : curve)
			at.push_back(point.at("position").get<int64_t>());
		return at;
	};
	const auto selected = [&f](std::vector<size_t> wanted)
	{
		return f.waitUntil(
			[&f, &wanted]
			{
				const std::vector<ui::VolumeLine>& lines = fadeLines(f).lanes()[0].volumes;
				return lines.size() == 1 && lines[0].points.size() == 3 && lines[0].selected == wanted;
			});
	};
	Rml::Element* editor = f.document.QuerySelector(".volume-curve-editor");
	REQUIRE(editor != nullptr);
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	REQUIRE(lanes != nullptr);
	// Select all three points with the object selection tool's rectangle: a press on the line before the first point,
	// level with it at -12 dB, dragged over them all. The editor's box around them comes back in dp in the event lanes.
	const auto selectAll = [&]
	{
		f.drag(xOf(4800) / 2.0, yOf(-12.0) + 2.0, xOf(21600) + 20.0, yOf(0.0) - 5.0);
		REQUIRE(selected({0, 1, 2}));
		REQUIRE(f.waitUntil([&] { return editor->IsClassSet("shown"); }));
		const Rml::Vector2f origin = editor->GetAbsoluteOffset(Rml::BoxArea::Border);
		const Rml::Vector2f size = editor->GetBox().GetSize(Rml::BoxArea::Content);
		return std::array<double, 4>{
			origin.x - lanes->GetAbsoluteLeft(), origin.y - lanes->GetAbsoluteTop(), size.x, size.y};
	};
	const auto setup = [&]
	{
		f.call("audioEvent.setVolumeCurve", {{"event", f.event}, {"points", points}});
		REQUIRE(f.waitUntil([&f, &points] { return f.audioEvents()[0].at("volumeCurve") == points; }));
		// The display reads the restored curve before the rectangle goes on.
		REQUIRE(f.waitUntil(
			[&f]
			{
				const std::vector<ui::VolumeLine>& lines = fadeLines(f).lanes()[0].volumes;
				return lines.size() == 1 && lines[0].points.size() == 3 && lines[0].points[0].position == 4800 &&
					lines[0].points[2].position == 21600 &&
					std::abs(lines[0].points[0].gain - std::pow(10.0, -12.0 / 20.0)) < 0.01 &&
					std::abs(lines[0].points[1].gain - 1.0) < 0.01;
			}));
		return selectAll();
	};
	const std::array<double, 4> box = setup();
	CHECK(std::abs(box[0] - xOf(4800)) < 1.0);
	CHECK(std::abs(box[0] + box[2] - xOf(21600)) < 1.0);
	const double left = box[0];
	const double top = box[1];
	const double right = box[0] + box[2];
	const double bottom = box[1] + box[3];
	const double middle = (left + right) / 2.0;
	const double vMiddle = (top + bottom) / 2.0;
	const auto steps = [&f] { return f.call("history.get").at("steps").size(); };
	const auto reset = [&] { return setup(), steps(); };

	// The upper left corner tilts the left part of the curve: the left point goes down by the drag's fraction, the
	// middle half as much, the right point stays.
	{
		const size_t before = reset();
		f.drag(left + 2.0, top + 1.0, left + 2.0, top + 5.0);
		REQUIRE(f.waitUntil([&] { return volumes().size() == 3 && volumes()[0].at("volume") != -12.0; }));
		CHECK(std::abs(volumes()[0].at("volume").get<double>() - dbAt(low - 0.1)) < 0.05);
		CHECK(std::abs(volumes()[1].at("volume").get<double>() - dbAt(high - ((0.1 * 9600.0) / 16800.0))) < 0.05);
		CHECK(std::abs(volumes()[2].at("volume").get<double>() + 12.0) < 0.05);
		CHECK(selected({0, 1, 2}));   // the points stay selected
		CHECK(steps() == before + 1); // one undo step
	}
	// The middle of the upper border scales the curve vertically from its lowest point: the middle point rises, the
	// lowest stay.
	{
		const size_t before = reset();
		const double scale = (high + 0.1 - low) / (high - low);
		f.drag(middle, top + 1.0, middle, top - 3.0);
		REQUIRE(f.waitUntil([&] { return volumes()[1].at("volume").get<double>() != 0.0; }));
		CHECK(std::abs(volumes()[1].at("volume").get<double>() - dbAt(low + ((high - low) * scale))) < 0.05);
		CHECK(std::abs(volumes()[0].at("volume").get<double>() + 12.0) < 0.05);
		CHECK(std::abs(volumes()[2].at("volume").get<double>() + 12.0) < 0.05);
		CHECK(steps() == before + 1);
	}
	// The upper border elsewhere moves the entire curve vertically.
	{
		const size_t before = reset();
		f.drag(left + ((right - left) / 4.0), top + 1.0, left + ((right - left) / 4.0), top + 5.0);
		REQUIRE(f.waitUntil([&] { return std::abs(volumes()[1].at("volume").get<double>()) > 0.05; }));
		CHECK(std::abs(volumes()[1].at("volume").get<double>() - dbAt(high - 0.1)) < 0.05);
		CHECK(std::abs(volumes()[0].at("volume").get<double>() - dbAt(low - 0.1)) < 0.05);
		CHECK(steps() == before + 1);
	}
	// The upper right corner tilts the right part: the right point goes down, the left stays.
	{
		const size_t before = reset();
		f.drag(right - 2.0, top + 1.0, right - 2.0, top + 5.0);
		REQUIRE(f.waitUntil([&] { return volumes()[2].at("volume").get<double>() != -12.0; }));
		CHECK(std::abs(volumes()[2].at("volume").get<double>() - dbAt(low - 0.1)) < 0.05);
		CHECK(std::abs(volumes()[0].at("volume").get<double>() + 12.0) < 0.05);
		CHECK(steps() == before + 1);
	}
	// Alt and the upper left corner compresses the left part of the curve towards its middle: the two left points move
	// right by the drag, the right one stays.
	{
		const size_t before = reset();
		const double dt = 50.0 * view.scale * 48000.0; // the drag's 50 dp across, in clip frames
		const double center = (4800.0 + 21600.0) / 2.0;
		f.drag(left + 2.0, top + 1.0, left + 52.0, top + 1.0, {"alt"});
		REQUIRE(f.waitUntil([&] { return positions().size() == 3 && positions()[0] != 4800; }));
		CHECK(positions()[0] ==
			std::llround(center + ((4800.0 - center) * ((center - 4800.0 - dt) / (center - 4800.0)))));
		CHECK(positions()[2] == 21600);
		CHECK(steps() == before + 1);
	}
	// The center of the right border scales the curve around 0 dB, its absolute center: the point at 0 dB stays, the
	// others move away from it.
	{
		const size_t before = reset();
		const double scale = (high + 0.1 - low) / (high - low);
		const double absolute = 1.0 / ui::g_volumeLineTop;
		f.drag(right - 1.0, vMiddle, right - 1.0, vMiddle - 4.0);
		REQUIRE(f.waitUntil([&] { return volumes()[0].at("volume").get<double>() != -12.0; }));
		CHECK(std::abs(volumes()[1].at("volume").get<double>()) < 0.05);
		CHECK(std::abs(volumes()[0].at("volume").get<double>() - dbAt(absolute + ((low - absolute) * scale))) < 0.05);
		CHECK(steps() == before + 1);
	}
	// Alt and the center of the right border scales around the selection's own center.
	{
		const size_t before = reset();
		const double scale = (high + 0.1 - low) / (high - low);
		const double relative = (low + high) / 2.0;
		f.drag(right - 1.0, vMiddle, right - 1.0, vMiddle - 4.0, {"alt"});
		REQUIRE(f.waitUntil([&] { return volumes()[1].at("volume").get<double>() != 0.0; }));
		CHECK(std::abs(volumes()[1].at("volume").get<double>() - dbAt(relative + ((high - relative) * scale))) < 0.05);
		CHECK(steps() == before + 1);
	}
	// The lower border stretches the curve horizontally from the box's left: the points spread out, the left one stays.
	{
		const size_t before = reset();
		f.drag(middle, bottom - 1.0, middle + 50.0, bottom - 1.0);
		REQUIRE(f.waitUntil([&] { return positions()[2] > 21600; }));
		CHECK(positions()[0] == 4800);
		CHECK(std::abs(volumes()[2].at("volume").get<double>() + 12.0) < 0.05);
		CHECK(steps() == before + 1);
	}
	// The event's volume and position are untouched.
	CHECK(eventVolume(f.audioEvents()[0]) == 0.0);
	CHECK(f.audioEvents()[0].at("position") == 96000);
}
// Reference manual p. 400: selecting multiple curve points by Shift-clicking them with the draw tool opens the volume
// curve editor too.
TEST_CASE("Shift-clicking curve points with the draw tool opens the volume curve editor", "[unit]")
{
	Fixture f;
	f.call("audioEvent.setVolumeCurve",
		{{"event", f.event},
			{"points",
				{{{"position", 4800}, {"volume", -6.0}, {"curve", 0.0}},
					{{"position", 9600}, {"volume", -6.0}, {"curve", 0.0}}}}});
	f.display.setTool(ui::Tool::Draw);
	f.display.select({f.event});
	REQUIRE(f.waitUntil(
		[&f]
		{
			const std::vector<ui::VolumeLine>& lines = fadeLines(f).lanes()[0].volumes;
			return lines.size() == 1 && lines[0].points.size() == 2;
		}));
	Rml::Element* editor = f.document.QuerySelector(".volume-curve-editor");
	REQUIRE(editor != nullptr);
	CHECK_FALSE(editor->IsClassSet("shown"));
	f.click(210, 30);
	CHECK_FALSE(editor->IsClassSet("shown")); // one point: no editor
	f.click(220, 30, {"shift"});
	REQUIRE(f.waitUntil([&] { return editor->IsClassSet("shown"); }));
	CHECK(f.audioEvents()[0].at("volumeCurve").size() == 2); // selecting changes nothing
}

TEST_CASE("lanes show below their track, which shows the take in front; the comp tool brings takes to the front and "
		  "comps a range dragged on a lane",
	"[unit]")
{
	Fixture f;
	const auto audioTrack = f.call("project.get").at("tracks").at(0).at("id").get<uint64_t>();
	// A second take over the first, on lane 1: in front, it covers the first on the track's lane.
	const Json clip = f.audioEvents()[0].at("clip");
	const auto second =
		f.call("audioEvent.add", {{"track", audioTrack}, {"clip", clip}, {"position", 96000}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	f.call("event.set", {{"events", {second}}, {"lane", 1}});
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioEvents").size() == 2; }));
	CHECK(f.lanes("events")[0].events.size() == 1);

	// Show Lanes: a lane each below the track's, as high as the track.
	f.display.showLanes(audioTrack, true);
	f.step();
	CHECK(f.display.laneTakes() == std::vector<int>{-1, 0, 1, -1});
	CHECK(f.display.laneTracks()[2] == audioTrack);
	REQUIRE(f.lanes("events").size() == 4);
	CHECK(f.lanes("events")[1].events.size() == 1);
	CHECK(f.lanes("events")[2].events.size() == 1);

	// A click with the comp tool on the first take, on its lane (40 to 80 dp), brings it to the front.
	f.display.setTool(ui::Tool::Comp);
	CHECK(f.document.GetElementById("display")->GetAttribute<std::string>("tool", "") == "comp");
	f.click(225, 60);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("front") != 0; }));
	// A drag on the second take's lane from 2.1 to 2.3 seconds comps it in: both takes split there, and the track's
	// lane shows the first take, the second, the first.
	f.drag(210, 100, 230, 100);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents().size() == 6; }));
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[0].events.size() == 3; }));
	const std::vector<ui::TimeSpan>& shown = f.lanes("events")[0].events;
	CHECK(std::abs(shown[1].start - 2.1) < 1e-6);
	CHECK(std::abs(shown[1].end() - 2.3) < 1e-6);
	uint64_t front = 0;
	int64_t frontOrder = 0;
	for (const Json& event : f.audioEvents())
	{
		const auto order =
			event.at("front").get<int64_t>() != 0 ? event.at("front").get<int64_t>() : event.at("id").get<int64_t>();
		if (order > frontOrder)
		{
			frontOrder = order;
			front = event.at("id").get<uint64_t>();
		}
	}
	for (const Json& event : f.audioEvents())
		if (event.at("id") == front)
		{
			CHECK(event.at("lane") == 1);
			CHECK(event.at("position") == 100800);
		}

	// Shift and a click selects a take; hiding the lanes leaves the track's own lane.
	f.click(205, 100, {"shift"});
	CHECK(f.display.selection().size() == 1);
	f.display.showLanes(audioTrack, false);
	f.step();
	CHECK(f.display.laneTakes() == std::vector<int>{-1, -1});
}

// The comp tool on the track's own lane (#3371, reference manual pp. 228-229), over two takes of the same time on two
// lanes, split at 2.2 seconds: lane 0 plays before it, lane 1 after it.
TEST_CASE("the comp tool on the track's lane sizes, moves, splits and slips the takes of every lane together", "[unit]")
{
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const auto audioTrack = f.call("project.get").at("tracks").at(0).at("id").get<uint64_t>();
	const Json clip = f.audioEvents()[0].at("clip");
	f.call("audioEvent.set", {{"event", f.event}, {"offset", 96000}});
	f.call("audioEvent.add",
		{{"track", audioTrack}, {"clip", clip}, {"position", 96000}, {"offset", 96000}, {"length", 24000},
			{"lane", 1}});
	f.call("event.comp", {{"track", audioTrack}, {"lane", 0}, {"start", 96000}, {"end", 105600}});
	// The takes from their start to their end, on both lanes alike.
	using Spans = std::vector<std::pair<int64_t, int64_t>>;
	const auto takes = [&f]
	{
		std::map<int, Spans> lanes;
		for (const Json& event : f.audioEvents())
			lanes[event.at("lane").get<int>()].emplace_back(event.at("position").get<int64_t>(),
				event.at("position").get<int64_t>() + event.at("length").get<int64_t>());
		for (auto& [lane, spans] : lanes)
			std::sort(spans.begin(), spans.end());
		return lanes.size() == 2 && lanes[0] == lanes[1] ? lanes[0] : Spans();
	};
	const auto shows = [&f](size_t events)
	{ return f.waitUntil([&f, events] { return f.display.project().at("audioEvents").size() == events; }); };
	// The display has what the engine has, which the next press needs.
	const auto settled = [&f]
	{ return f.waitUntil([&f] { return f.display.project().at("audioEvents") == f.audioEvents(); }); };
	REQUIRE(takes() == Spans{{96000, 105600}, {105600, 120000}});
	REQUIRE(shows(4));
	f.display.setTool(ui::Tool::Comp);
	const Rml::Element* area = f.document.QuerySelector(".event-area");
	const auto pointerAt = [&f, area](double x, double y, const std::vector<std::string>& modifiers = {})
	{
		f.automation.move(std::nullopt, f.at(x, y), modifiers);
		f.step();
		return area->GetAttribute<std::string>("pointer", "");
	};
	CHECK(pointerAt(210, 20) == "comp");
	CHECK(pointerAt(222, 20) == "resize");
	CHECK(pointerAt(210, 20, {"alt"}) == "split");
	CHECK(pointerAt(211, 20, {"ctrl"}) == "play");
	pointerAt(500, 20);

	// A drag of the split moves it on both lanes, in one undo step.
	const size_t steps = f.call("history.get").at("steps").size();
	f.drag(222, 20, 232, 20);
	REQUIRE(f.waitUntil([&] { return takes() == Spans{{96000, 110400}, {110400, 120000}}; }));
	CHECK(f.call("history.get").at("steps").size() == steps + 1);
	REQUIRE(settled());
	// So does one of the takes' end, which nothing is beside.
	f.drag(248, 20, 268, 20);
	REQUIRE(f.waitUntil([&] { return takes() == Spans{{96000, 110400}, {110400, 129600}}; }));
	REQUIRE(settled());
	// A drag in the middle of a take moves it with the one behind it, and across only.
	f.drag(250, 20, 350, 60);
	REQUIRE(f.waitUntil([&] { return takes() == Spans{{96000, 110400}, {158400, 177600}}; }));
	CHECK(f.display.selection().size() == 2);
	REQUIRE(settled());
	// Alt and a click splits both.
	f.click(340, 20, {"alt"});
	REQUIRE(f.waitUntil([&] { return takes() == Spans{{96000, 110400}, {158400, 163200}, {163200, 177600}}; }));
	REQUIRE(settled());

	// Alt, Shift and a drag slips their content, and only theirs.
	const auto offsets = [&f]
	{
		std::map<int64_t, std::set<int64_t>> found; // by position
		for (const Json& event : f.audioEvents())
			found[event.at("position").get<int64_t>()].insert(event.at("offset").get<int64_t>());
		return found;
	};
	auto slipped = offsets();
	REQUIRE(slipped.at(96000) == std::set<int64_t>{96000});
	f.drag(210, 20, 220, 20, {"alt", "shift"});
	slipped[96000] = {91200};
	REQUIRE(f.waitUntil([&] { return offsets() == slipped; }));
	REQUIRE(settled());

	// Ctrl auditions while the button is held: the comp, or on a lane the take there.
	std::vector<Json> auditions;
	const ui::Subscription subscription =
		f.binding.on("audition.changed", [&auditions](const engine::Event& event) { auditions.push_back(event.data); });
	f.display.showLanes(audioTrack, true);
	REQUIRE(f.waitUntil([&f] { return f.display.laneTakes() == std::vector<int>{-1, 0, 1, -1}; }));
	for (const double y : {20.0, 100.0})
	{
		auditions.clear();
		f.automation.press(std::nullopt, f.at(210, y), ui::MouseButton::Left, {"ctrl"});
		REQUIRE(f.waitUntil([&auditions] { return !auditions.empty() && auditions.back().at("mode") == "play"; }));
		CHECK(auditions.back().at("track") == audioTrack);
		f.automation.release(std::nullopt, f.at(210, y), ui::MouseButton::Left, {"ctrl"});
		REQUIRE(f.waitUntil([&auditions] { return auditions.back().at("mode") == "off"; }));
	}
	CHECK(offsets() == slipped);
}

TEST_CASE(
	"a second click on a take in front sends it back, with the comp tool or on the take's handle (#3371)", "[unit]")
{
	Fixture f;
	const Json tracks = f.call("project.get").at("tracks");
	const auto audioTrack = tracks.at(0).at("id").get<uint64_t>();
	const auto midiTrack = tracks.at(1).at("id").get<uint64_t>();
	f.call("audioEvent.add",
		{{"track", audioTrack}, {"clip", f.audioEvents()[0].at("clip")}, {"position", 96000}, {"length", 24000},
			{"lane", 1}});
	const Json over = f.call(
		"midiPart.add", {{"track", midiTrack}, {"position", 2 * g_quarter}, {"length", 4 * g_quarter}, {"lane", 1}});
	f.call("event.set", {{"events", {over.at("part").at("id")}}, {"mute", true}});
	f.display.showLanes(audioTrack, true);
	f.display.showLanes(midiTrack, true);
	REQUIRE(f.waitUntil([&f] { return f.display.laneTakes() == std::vector<int>{-1, 0, 1, -1, 0, 1}; }));
	// The lane of the audio take in front, as the display has it.
	const auto front = [&f]
	{
		std::tuple<int64_t, int64_t, int64_t> highest;
		int lane = -1;
		for (const Json& event : f.display.project().at("audioEvents"))
		{
			const auto id = event.at("id").get<int64_t>();
			const auto place = event.at("front").get<int64_t>();
			if (const auto key = std::make_tuple(place != 0 ? place : id, event.at("rank").get<int64_t>(), id);
				key > highest)
			{
				highest = key;
				lane = event.at("lane").get<int>();
			}
		}
		return lane;
	};
	const auto muted = [&f]
	{
		std::vector<bool> parts;
		for (const Json& part : f.display.project().at("midiParts"))
			parts.push_back(part.at("mute").get<bool>());
		return parts;
	};
	REQUIRE(f.waitUntil([&] { return front() == 1 && muted() == std::vector<bool>{false, true}; }));

	SECTION("the comp tool")
	{
		f.display.setTool(ui::Tool::Comp);
	}
	SECTION("the handle in the middle of the lower border with the object selection tool")
	{
		f.automation.move(std::nullopt, f.at(225, 77));
		f.step();
		CHECK(f.document.QuerySelector(".event-area")->GetAttribute<std::string>("pointer", "") == "repeat");
	}
	f.click(225, 77); // lane 0 of the audio track, from 40 to 80 dp
	REQUIRE(f.waitUntil([&] { return front() == 0; }));
	f.click(225, 77);
	REQUIRE(f.waitUntil([&] { return front() == 1; }));
	f.click(225, 117);
	REQUIRE(f.waitUntil([&] { return front() == 0; }));
	// A lane's Solo changes what plays, not which take is in front: neither for a click on its take nor on another.
	f.call("track.set", {{"track", audioTrack}, {"soloLanes", {1}}});
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("tracks").at(0).at("soloLanes") == Json{1}; }));
	f.click(225, 117);
	REQUIRE(f.waitUntil([&] { return front() == 1; }));
	f.click(225, 117);
	REQUIRE(f.waitUntil([&] { return front() == 0; }));
	f.click(225, 77);
	REQUIRE(f.waitUntil([&] { return front() == 1; }));
	f.click(225, 77);
	REQUIRE(f.waitUntil([&] { return front() == 0; }));
	// MIDI takes: lanes 0 and 1 from 160 to 240 dp.
	f.click(200, 237);
	REQUIRE(f.waitUntil([&] { return muted() == std::vector<bool>{true, false}; }));
	f.click(200, 237);
	REQUIRE(f.waitUntil([&] { return muted() == std::vector<bool>{true, true}; }));
}

TEST_CASE("two quick clicks on a take's handle toggle it and open no editor (#3371)", "[unit]")
{
	Fixture f;
	const auto audioTrack = f.call("project.get").at("tracks").at(0).at("id").get<uint64_t>();
	const Json over = f.call("audioEvent.add",
		{{"track", audioTrack}, {"clip", f.audioEvents()[0].at("clip")}, {"position", 96000}, {"length", 24000},
			{"lane", 1}});
	f.display.showLanes(audioTrack, true);
	REQUIRE(f.waitUntil([&f] { return f.display.laneTakes() == std::vector<int>{-1, 0, 1, -1}; }));
	int opened = 0;
	f.display.onOpenSampleEditor([&opened](uint64_t) { ++opened; });
	// The event's place in the stack, as the display has it.
	const auto place = [&f](const Json& id)
	{
		for (const Json& event : f.display.project().at("audioEvents"))
			if (event.at("id") == id)
				return event.at("front").get<int64_t>() != 0 ? event.at("front").get<int64_t>() : id.get<int64_t>();
		return int64_t{0};
	};
	const auto inFront = [&] { return place(f.event) > place(over.at("event").at("id")); };
	REQUIRE(!inFront());

	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true); // the second press is a double click however long the first takes to show
	f.click(225, 77);
	const bool toFront = f.waitUntil(inFront);
	f.click(225, 77);
	const bool toBack = f.waitUntil([&] { return !inFront(); });
	CHECK(opened == 0);
	clock->advance(1.0); // no double click with the last press
	// Beside the handle it is one.
	f.click(210, 60);
	f.click(210, 60);
	clock->advance(1.0);
	clock->freeze(false);
	CHECK(toFront);
	CHECK(toBack);
	CHECK(opened == 1);
}

TEST_CASE("a muted take covers nothing on its track's lane, which shows what plays", "[unit]")
{
	Fixture f;
	const auto audioTrack = f.call("project.get").at("tracks").at(0).at("id").get<uint64_t>();
	// A second take from 2.1 to 2.3 seconds on lane 1, in front of the first but muted: the first plays all through.
	const auto second = f.call("audioEvent.add",
							 {{"track", audioTrack}, {"clip", f.audioEvents()[0].at("clip")}, {"position", 100800},
								 {"length", 9600}, {"lane", 1}, {"mute", true}})
							.at("event")
							.at("id")
							.get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioEvents").size() == 2; }));
	REQUIRE(f.lanes("events")[0].events.size() == 1);
	CHECK(std::abs(f.lanes("events")[0].events[0].start - 2.0) < 1e-6);
	CHECK(std::abs(f.lanes("events")[0].events[0].end() - 2.5) < 1e-6);
	CHECK(f.lanes("muted-events")[0].events.empty());
	// A click there finds the take that plays.
	f.click(220, 20);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});

	// The first take muted, the second unmuted: the track's lane shows the second where it plays, and the muted one
	// around it, muted only there.
	f.call("event.set", {{"events", {f.event}}, {"mute", true}});
	f.call("event.set", {{"events", {second}}, {"mute", false}});
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[0].events.size() == 3; }));
	const std::vector<ui::TimeSpan>& muted = f.lanes("muted-events")[0].events;
	REQUIRE(muted.size() == 2);
	CHECK(std::abs(muted[0].end() - 2.1) < 1e-6);
	CHECK(std::abs(muted[1].start - 2.3) < 1e-6);
	f.click(220, 20);
	CHECK(f.display.selection() == std::vector<uint64_t>{second});
	f.click(205, 20);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});
}

TEST_CASE("with editing.treatMutedAudioLikeDeleted off, a muted take in front covers what lies behind it", "[unit]")
{
	Fixture f;
	const auto audioTrack = f.call("project.get").at("tracks").at(0).at("id").get<uint64_t>();
	// A second take from 2.1 to 2.3 seconds on lane 1, in front of the first but muted.
	f.call("audioEvent.add",
		{{"track", audioTrack}, {"clip", f.audioEvents()[0].at("clip")}, {"position", 100800}, {"length", 9600},
			{"lane", 1}, {"mute", true}});
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioEvents").size() == 2; }));

	// The default treats the muted take as deleted: the first plays all through and the muted one covers nothing.
	REQUIRE(f.lanes("events")[0].events.size() == 1);
	CHECK(std::abs(f.lanes("events")[0].events[0].start - 2.0) < 1e-6);
	CHECK(std::abs(f.lanes("events")[0].events[0].end() - 2.5) < 1e-6);
	CHECK(f.lanes("muted-events")[0].events.empty());

	// With the preference off (reference manual p. 228), the muted take keeps its place: it covers the first from 2.1
	// to 2.3 and shows muted there, so the track's lane shows the first take only around it.
	f.call("settings.set", {{"key", "editing.treatMutedAudioLikeDeleted"}, {"value", false}});
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[0].events.size() == 3; }));
	const std::vector<ui::TimeSpan>& shown = f.lanes("events")[0].events;
	CHECK(std::abs(shown[0].start - 2.0) < 1e-6);
	CHECK(std::abs(shown[0].end() - 2.1) < 1e-6);
	CHECK(std::abs(shown[1].start - 2.1) < 1e-6);
	CHECK(std::abs(shown[1].end() - 2.3) < 1e-6);
	CHECK(std::abs(shown[2].start - 2.3) < 1e-6);
	CHECK(std::abs(shown[2].end() - 2.5) < 1e-6);
	const std::vector<ui::TimeSpan>& muted = f.lanes("muted-events")[0].events;
	REQUIRE(muted.size() == 1);
	CHECK(std::abs(muted[0].start - 2.1) < 1e-6);
	CHECK(std::abs(muted[0].end() - 2.3) < 1e-6);

	// Back on, the muted take hides nothing again.
	f.call("settings.set", {{"key", "editing.treatMutedAudioLikeDeleted"}, {"value", true}});
	REQUIRE(f.waitUntil([&f] { return f.lanes("events")[0].events.size() == 1; }));
	CHECK(f.lanes("muted-events")[0].events.empty());
}

TEST_CASE("the track's lane shows the pieces of a split in front by their ranks where these disagree with their ids",
	"[unit]")
{
	Fixture f;
	// The event from 2 to 2.5 seconds split at 2.2, then its first piece at 2.1: the newest piece, from 2.1 to 2.2, has
	// the higher id but is behind the piece from 2.2 on (#1281). That one moved left to 2.15 covers it from there.
	const auto later =
		f.call("event.split", {{"events", {f.event}}, {"positions", {105600}}}).at("events").at(0).get<uint64_t>();
	const auto newest =
		f.call("event.split", {{"events", {f.event}}, {"positions", {100800}}}).at("events").at(0).get<uint64_t>();
	REQUIRE(newest > later);
	f.call("event.move", {{"events", {later}}, {"delta", -2400}});
	REQUIRE(f.waitUntil(
		[&f]
		{
			const std::vector<ui::TimeSpan>& shown = f.lanes("events")[0].events;
			return shown.size() == 3 && std::abs(shown[2].end() - 2.45) < 1e-6;
		}));
	const std::vector<ui::TimeSpan>& shown = f.lanes("events")[0].events;
	CHECK(std::abs(shown[1].start - 2.1) < 1e-6);
	CHECK(std::abs(shown[1].end() - 2.15) < 1e-6);
	CHECK(std::abs(shown[2].start - 2.15) < 1e-6);
	// A click in the overlap finds the piece in front.
	f.click(217, 20);
	CHECK(f.display.selection() == std::vector<uint64_t>{later});
}

TEST_CASE("of two events at one place in the stack, as a file from before #1189 has them, the track's lane shows the "
		  "one with the higher id in front",
	"[unit]")
{
	const test::TempDir dir;
	Fixture f;
	// A second event from 2.2 to 2.7 seconds, added after the first; the file gives it the first's place, without a
	// rank.
	const auto audioTrack = f.call("project.get").at("tracks").at(0).at("id").get<uint64_t>();
	const auto second =
		f.call("audioEvent.add",
			 {{"track", audioTrack}, {"clip", f.audioEvents()[0].at("clip")}, {"position", 105600}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	const std::string path = (dir.path() / "tie.dawproject").u8string();
	f.call("project.save", {{"path", path}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = test::readZip(path);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& event : extension.at("project").at("audioEvents"))
	{
		event.erase("rank");
		if (event.at("id") == second)
			event["front"] = f.event;
	}
	entries["gnubase.json"] = extension.dump();
	test::writeZip(path, entries);
	f.call("project.new");
	f.call("project.load", {{"path", path}});
	REQUIRE(f.waitUntil(
		[&f, second]
		{
			for (const Json& event : f.display.project().at("audioEvents"))
				if (event.at("id") == second)
					return event.at("front") == f.event && f.lanes("events")[0].events.size() == 2;
			return false;
		}));

	// The second event covers the first from 2.2 seconds on, and a click there finds it.
	const std::vector<ui::TimeSpan>& shown = f.lanes("events")[0].events;
	CHECK(std::abs(shown[0].end() - 2.2) < 1e-6);
	CHECK(std::abs(shown[1].start - 2.2) < 1e-6);
	CHECK(std::abs(shown[1].end() - 2.7) < 1e-6);
	f.click(230, 20);
	CHECK(f.display.selection() == std::vector<uint64_t>{second});
	f.click(210, 20);
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});
}

TEST_CASE("the draw tool draws parts on the lane it draws on", "[unit]")
{
	Fixture f;
	const Json tracks = f.call("project.get").at("tracks");
	const auto audioTrack = tracks.at(0).at("id").get<uint64_t>();
	const auto midiTrack = tracks.at(1).at("id").get<uint64_t>();
	// Both tracks with something on lane 1 show lanes 0 and 1 below them: the audio track's from 40 to 120 dp, the
	// MIDI track's from 160 to 240 dp.
	f.call("event.set", {{"events", {f.event, f.part}}, {"lane", 1}});
	f.display.showLanes(audioTrack, true);
	f.display.showLanes(midiTrack, true);
	REQUIRE(f.waitUntil([&f] { return f.display.laneTakes() == std::vector<int>{-1, 0, 1, -1, 0, 1}; }));

	f.display.setTool(ui::Tool::Draw);
	// A click on the MIDI track's lane 1 at 5 seconds draws the bar there on lane 1, one on its lane 0 on lane 0.
	f.click(500, 220);
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
	CHECK(f.parts()[1].at("position") == 8 * g_quarter);
	CHECK(f.parts()[1].at("lane") == 1);
	f.click(700, 180);
	REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
	CHECK(f.parts()[2].at("lane") == 0);
	// A drag on the audio track's lane 1 draws an audio part there.
	f.drag(400, 100, 550, 100);
	REQUIRE(f.waitUntil([&f] { return f.audioParts().size() == 1; }));
	CHECK(f.audioParts()[0].at("lane") == 1);
	CHECK(f.audioParts()[0].at("track") == audioTrack);
}

TEST_CASE("Group Editing selects parts too, on the same lane only, by the outermost folder, and Ctrl and a click takes "
		  "the whole group out",
	"[unit]")
{
	Fixture f;
	const auto idOf = [](const Json& result, const char* kind) { return result.at(kind).at("id").get<uint64_t>(); };
	const Json first = f.call("project.get").at("tracks");
	const auto audio = first.at(0).at("id").get<uint64_t>();
	const auto midi = first.at(1).at("id").get<uint64_t>();
	const uint64_t audio2 = idOf(f.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track");
	const uint64_t midi2 = idOf(f.call("track.add", {{"type", "midi"}}), "track");
	const uint64_t event2 =
		idOf(f.call("audioEvent.add",
				 {{"track", audio2}, {"clip", f.audioEvents()[0].at("clip")}, {"position", 96000}, {"length", 24000}}),
			"event");
	const uint64_t part2 = idOf(
		f.call("midiPart.add", {{"track", midi2}, {"position", 2 * g_quarter}, {"length", 4 * g_quarter}}), "part");
	// At the same place on the track's second lane: not a counterpart of the part (#1668).
	f.call("midiPart.add", {{"track", midi2}, {"position", 2 * g_quarter}, {"length", 4 * g_quarter}, {"lane", 1}});
	// The audio tracks in a folder with Group Editing. The MIDI track in a folder with Group Editing in another one
	// with it, which midi2 is in: the outermost decides, so the part and part2 are one group.
	const uint64_t audioFolder = idOf(f.call("track.add", {{"type", "folder"}, {"tracks", {audio, audio2}}}), "track");
	const uint64_t inner = idOf(f.call("track.add", {{"type", "folder"}, {"tracks", {midi}}}), "track");
	const uint64_t outer = idOf(f.call("track.add", {{"type", "folder"}, {"tracks", {inner, midi2}}}), "track");
	for (const uint64_t folder : {audioFolder, inner, outer})
		f.call("track.set", {{"track", folder}, {"groupEditing", true}});
	REQUIRE(f.waitUntil(
		[&f]
		{
			const Json& tracks = f.display.project().at("tracks");
			return std::count_if(tracks.begin(), tracks.end(),
					   [](const Json& track) { return track.value("groupEditing", false); }) == 3;
		}));
	const auto sorted = [](std::vector<uint64_t> ids)
	{
		std::sort(ids.begin(), ids.end());
		return ids;
	};

	f.display.select({f.part});
	CHECK(f.display.selection() == sorted({f.part, part2}));
	f.display.select({f.event});
	CHECK(f.display.selection() == sorted({f.event, event2}));

	// The middle of a track's lane, in the project's track order.
	const auto middleOf = [&f](uint64_t track)
	{
		const Json& tracks = f.display.project().at("tracks");
		const std::vector<ui::EventLanes::Lane>& lanes = f.lanes("events");
		double y = 0.0;
		for (size_t i = 0; i < tracks.size() && i < lanes.size(); ++i)
		{
			if (tracks[i].at("id") == track)
				return y + (lanes[i].height / 2.0);
			y += lanes[i].height;
		}
		return -1.0;
	};
	REQUIRE(middleOf(audio) > 0.0);
	f.click(225, middleOf(audio), {"ctrl"});
	CHECK(f.display.selection().empty());
	f.click(225, middleOf(audio2), {"ctrl"});
	CHECK(f.display.selection() == sorted({f.event, event2}));

	// Audio parts of the same place are a group as well.
	const std::vector<uint64_t> parts =
		f.call("event.toPart", {{"events", {f.event, event2}}}).at("events").get<std::vector<uint64_t>>();
	REQUIRE(parts.size() == 2);
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioParts").size() == 2; }));
	f.display.select({parts[0]});
	CHECK(f.display.selection() == sorted(parts));
}

TEST_CASE("locked events and shared copies show an icon in their upper right corner", "[unit]")
{
	Fixture f;
	const auto mark = [&f](uint64_t id, const std::string& kind)
	{ return f.document.QuerySelector(".part-mark." + kind + "[part=" + std::to_string(id) + "]"); };
	CHECK(mark(f.event, "locked") == nullptr);

	// A lock icon on a locked event (reference manual p. 276), inside it at its right end: 2 to 2.5 seconds.
	f.call("event.set", {{"events", {f.event}}, {"lock", true}});
	REQUIRE(f.waitUntil([&] { return mark(f.event, "locked") != nullptr; }));
	Rml::Element* lanes = f.document.QuerySelector("event-lanes.events");
	Rml::Element* lock = mark(f.event, "locked");
	CHECK(lock->GetAbsoluteLeft() >= lanes->GetAbsoluteLeft() + 200.0F);
	CHECK(lock->GetAbsoluteLeft() + lock->GetOffsetWidth() <= lanes->GetAbsoluteLeft() + 250.0F);
	CHECK(lock->GetAbsoluteTop() >= lanes->GetAbsoluteTop());
	CHECK(lock->GetAbsoluteTop() + lock->GetOffsetHeight() <= lanes->GetAbsoluteTop() + 40.0F);
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return mark(f.event, "locked") == nullptr; }));
	f.call("history.redo");
	REQUIRE(f.waitUntil([&] { return mark(f.event, "locked") != nullptr; }));
	f.call("event.set", {{"events", {f.event}}, {"lock", false}});
	REQUIRE(f.waitUntil([&] { return mark(f.event, "locked") == nullptr; }));

	// Shared copies show the shared icon (p. 272), both of them, until one is a real copy again.
	const auto copy = f.call("event.copy", {{"events", {f.part}}, {"ticks", 2 * g_bar}, {"shared", true}})
						  .at("events")[0]
						  .get<uint64_t>();
	REQUIRE(f.waitUntil([&] { return mark(f.part, "shared") != nullptr && mark(copy, "shared") != nullptr; }));
	f.call("event.toRealCopy", {{"events", {copy}}});
	REQUIRE(f.waitUntil([&] { return mark(f.part, "shared") == nullptr && mark(copy, "shared") == nullptr; }));
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return mark(f.part, "shared") != nullptr && mark(copy, "shared") != nullptr; }));

	// A locked shared copy shows both.
	f.call("event.set", {{"events", {copy}}, {"lock", true}});
	REQUIRE(f.waitUntil([&] { return mark(copy, "locked") != nullptr; }));
	REQUIRE(mark(copy, "shared") != nullptr);
	const auto right = [](Rml::Element* element) { return element->GetAbsoluteLeft() + element->GetOffsetWidth(); };
	CHECK((right(mark(copy, "locked")) <= mark(copy, "shared")->GetAbsoluteLeft() ||
		right(mark(copy, "shared")) <= mark(copy, "locked")->GetAbsoluteLeft()));

	// Shared copies of an audio part show it too.
	const auto audioPart = f.call("event.toPart", {{"events", {f.event}}}).at("events")[0].get<uint64_t>();
	REQUIRE(f.waitUntil([&] { return f.display.project().at("audioParts").size() == 1; }));
	CHECK(mark(audioPart, "shared") == nullptr);
	const auto audioCopy = f.call("event.copy", {{"events", {audioPart}}, {"delta", 48000}, {"shared", true}})
							   .at("events")[0]
							   .get<uint64_t>();
	REQUIRE(f.waitUntil([&] { return mark(audioPart, "shared") != nullptr && mark(audioCopy, "shared") != nullptr; }));
	f.call("event.toRealCopy", {{"events", {audioCopy}}});
	REQUIRE(f.waitUntil([&] { return mark(audioPart, "shared") == nullptr && mark(audioCopy, "shared") == nullptr; }));
}

TEST_CASE("Events to Front and to Back restack the selected events, and the display draws what plays (#2906)", "[unit]")
{
	Fixture f;
	// A second event over the last half of the first: from 2.25 to 2.75 seconds, in front as added last.
	const auto second = f.call("event.copy", {{"events", {f.event}}, {"delta", 12000}}).at("events")[0].get<uint64_t>();
	const auto drawn = [&f](const char* lanes)
	{
		std::vector<std::pair<double, double>> spans;
		for (const ui::TimeSpan& span : f.lanes(lanes)[0].events)
			spans.emplace_back(span.start, span.end());
		return spans;
	};
	using Spans = std::vector<std::pair<double, double>>;
	REQUIRE(f.waitUntil([&] { return drawn("events") == Spans{{2.0, 2.25}, {2.25, 2.75}}; }));

	// The first one selected shows only where it plays, on top of nothing.
	f.display.select({f.event});
	CHECK(drawn("selected-events") == Spans{{2.0, 2.25}});
	f.run("edit.toFront");
	REQUIRE(f.waitUntil([&] { return drawn("events") == Spans{{2.0, 2.5}, {2.5, 2.75}}; }));
	CHECK(drawn("selected-events") == Spans{{2.0, 2.5}});
	f.click(240, 20); // where they overlap, a click takes the one in front
	CHECK(f.display.selection() == std::vector<uint64_t>{f.event});
	f.run("edit.toBack");
	REQUIRE(f.waitUntil([&] { return drawn("events") == Spans{{2.0, 2.25}, {2.25, 2.75}}; }));
	f.click(240, 20);
	CHECK(f.display.selection() == std::vector<uint64_t>{second});
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return drawn("events") == Spans{{2.0, 2.5}, {2.5, 2.75}}; }));
}

TEST_CASE("audio parts are drawn and picked where their events are stacked (#2906)", "[unit]")
{
	Fixture f;
	using Spans = std::vector<std::pair<double, double>>;
	const auto drawn = [&f](const char* lanes)
	{
		Spans spans;
		for (const ui::TimeSpan& span : f.lanes(lanes)[0].events)
			spans.emplace_back(span.start, span.end());
		return spans;
	};
	// The second one from 2.25 to 2.75 seconds, in front as added last; the first from 2 to 2.5.
	const auto second = f.call("event.copy", {{"events", {f.event}}, {"delta", 12000}}).at("events")[0].get<uint64_t>();
	const auto toPart = [&f](uint64_t event)
	{ return f.call("event.toPart", {{"events", {event}}}).at("events")[0].get<uint64_t>(); };
	const Spans secondInFront = {{2.0, 2.25}, {2.25, 2.75}};
	const Spans firstInFront = {{2.0, 2.5}, {2.5, 2.75}};
	// The first one's id, the second one's.
	const auto restack = [&](uint64_t a, uint64_t b)
	{
		REQUIRE(f.waitUntil([&] { return drawn("events") == secondInFront; }));
		f.click(240, 20); // where they overlap, a click takes the one in front
		CHECK(f.display.selection() == std::vector<uint64_t>{b});
		f.display.select({a});
		CHECK(drawn("selected-events") == Spans{{2.0, 2.25}});
		f.run("edit.toFront");
		REQUIRE(f.waitUntil([&] { return drawn("events") == firstInFront; }));
		CHECK(drawn("selected-events") == Spans{{2.0, 2.5}});
		f.click(240, 20);
		CHECK(f.display.selection() == std::vector<uint64_t>{a});
		f.run("edit.toBack");
		REQUIRE(f.waitUntil([&] { return drawn("events") == secondInFront; }));
		f.click(240, 20);
		CHECK(f.display.selection() == std::vector<uint64_t>{b});
		f.call("history.undo");
		REQUIRE(f.waitUntil([&] { return drawn("events") == firstInFront; }));
		f.click(240, 20);
		CHECK(f.display.selection() == std::vector<uint64_t>{a});
	};
	SECTION("two parts")
	{
		const uint64_t a = toPart(f.event);
		const uint64_t b = toPart(second);
		REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioParts").size() == 2; }));
		restack(a, b);
	}
	SECTION("a part over an event")
	{
		const uint64_t b = toPart(second);
		REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioParts").size() == 1; }));
		restack(f.event, b);
	}
	SECTION("an event over a part")
	{
		const uint64_t a = toPart(f.event);
		REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioParts").size() == 1; }));
		restack(a, second);
	}
	SECTION("a muted part plays nothing and hides nothing")
	{
		const uint64_t b = toPart(second);
		f.call("event.set", {{"events", {b}}, {"mute", true}});
		REQUIRE(f.waitUntil([&] { return drawn("events") == firstInFront; }));
		CHECK(drawn("muted-events") == Spans{{2.5, 2.75}});
	}
}

TEST_CASE("fades of a grouped event change those of its group, on hidden tracks too (#2908)", "[unit]")
{
	Fixture f;
	const Json first = f.audioEvents()[0];
	const Json track = f.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto add = [&](int64_t position, int64_t length)
	{
		return f
			.call("audioEvent.add",
				{{"track", track}, {"clip", first.at("clip")}, {"position", position}, {"length", length}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t mate = add(96000, 48000);
	const uint64_t brief = add(192000, 2400);
	const uint64_t alone = add(240000, 48000);
	f.call("event.group", {{"events", {f.event, mate, brief}}});
	const auto length = [&f](uint64_t id, const char* fade)
	{
		for (const Json& event : f.audioEvents())
			if (event.at("id") == id)
				return fadeLength(event, fade);
		return int64_t{-1};
	};
	const auto steps = [&f] { return f.call("history.get").at("steps").size(); };
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 3 && f.lanes("events")[2].events.size() == 3; }));

	SECTION("the mouse wheel")
	{
		f.call("settings.set", {{"key", "editing.wheelEventVolumeAndFades"}, {"value", true}});
		f.step();
		const size_t before = steps();
		f.automation.wheel(std::nullopt, f.at(210, 20), 0.0F, -1.0F, {"shift"});
		REQUIRE(f.waitUntil([&] { return length(f.event, "fadeIn") == 4800; }));
		CHECK(length(mate, "fadeIn") == 4800);
		CHECK(length(brief, "fadeIn") == 2400); // as far as it fits
		CHECK(length(alone, "fadeIn") == 0);
		CHECK(steps() == before + 1);
	}
	SECTION("with the track hidden")
	{
		f.display.setHiddenTracks({track.get<uint64_t>()});
		REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 2; }));
		f.display.select({f.event});
		CHECK(f.display.selection() == std::vector<uint64_t>{f.event});
		const size_t before = steps();
		f.drag(200, 3, 210, 3); // the fade in's handle, a tenth of a second
		REQUIRE(f.waitUntil([&] { return length(f.event, "fadeIn") == 4800; }));
		CHECK(length(mate, "fadeIn") == 4800);
		CHECK(length(brief, "fadeIn") == 2400);
		CHECK(length(alone, "fadeIn") == 0);
		CHECK(steps() == before + 1);

		f.call("audioEvent.setFades", {{"event", brief}, {"fadeIn", {{"length", 0}}}});
		f.run("audio.applyStandardFadeOut"); // 10 ms
		REQUIRE(f.waitUntil([&] { return length(f.event, "fadeOut") == 480; }));
		CHECK(length(mate, "fadeOut") == 480);
		CHECK(length(alone, "fadeOut") == 0);
		f.run("audio.removeFades");
		REQUIRE(f.waitUntil([&] { return length(f.event, "fadeIn") == 0; }));
		CHECK(length(mate, "fadeIn") == 0);
		CHECK(length(mate, "fadeOut") == 0);
	}
	SECTION("not where Group Editing overrides the group")
	{
		const Json folder = f.call("track.add", {{"type", "folder"}, {"tracks", {track}}}).at("track").at("id");
		f.call("track.set", {{"track", folder}, {"groupEditing", true}});
		f.display.setHiddenTracks({track.get<uint64_t>()});
		REQUIRE(f.waitUntil(
			[&f]
			{
				const Json& tracks = f.display.project().at("tracks");
				return std::any_of(
					tracks.begin(), tracks.end(), [](const Json& each) { return each.value("groupEditing", false); });
			}));
		f.display.select({f.event});
		f.run("audio.applyStandardFadeIn");
		REQUIRE(f.waitUntil([&] { return length(f.event, "fadeIn") == 480; }));
		CHECK(length(mate, "fadeIn") == 0);
	}
}

TEST_CASE("grouped events are selected and edited together and show an icon (#2908)", "[unit]")
{
	Fixture f;
	const auto mark = [&f](uint64_t id)
	{ return f.document.QuerySelector(".part-mark.grouped[part=" + std::to_string(id) + "]"); };
	const std::vector<uint64_t> both = {f.event, f.part};
	CHECK(!f.display.canRun("edit.group"));
	f.display.select({f.event});
	CHECK(!f.display.canRun("edit.group")); // one event is no group
	f.display.select(both);
	CHECK(f.display.canRun("edit.group"));
	CHECK(!f.display.canRun("edit.ungroup"));
	f.run("edit.group");
	REQUIRE(f.waitUntil([&] { return mark(f.event) != nullptr && mark(f.part) != nullptr; }));
	const auto steps = [&f] { return f.call("history.get").at("steps").size(); };
	const size_t before = steps();

	// A click on one selects both, Ctrl and a click takes both out and adds both.
	f.click(700, 60);
	CHECK(f.display.selection().empty());
	f.click(150, 60);
	CHECK(f.display.selection() == both);
	f.click(225, 20, {"ctrl"});
	CHECK(f.display.selection().empty());
	f.click(225, 20, {"ctrl"});
	CHECK(f.display.selection() == both);

	SECTION("a drag moves both, in one undo step")
	{
		f.click(700, 60);
		f.drag(150, 60, 250, 60);
		REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("position") == 4 * g_quarter; }));
		CHECK(f.audioEvents()[0].at("position") == 144000);
		CHECK(steps() == before + 1);
	}
	SECTION("Alt and a drag copies both, onto other tracks too, as a group of their own")
	{
		f.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}});
		f.call("track.add", {{"type", "midi"}});
		REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 4; }));
		const size_t tracks = steps();
		f.drag(150, 60, 450, 140, {"alt"});
		REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2 && f.audioEvents().size() == 2; }));
		CHECK(steps() == tracks + 1);
		const Json project = f.call("project.get");
		CHECK(f.parts()[1].at("track") == project.at("tracks")[3].at("id"));
		CHECK(f.audioEvents()[1].at("track") == project.at("tracks")[2].at("id"));
		CHECK(f.parts()[1].at("group") != 0);
		CHECK(f.parts()[1].at("group") == f.audioEvents()[1].at("group"));
		CHECK(f.parts()[1].at("group") != f.parts()[0].at("group"));
	}
	SECTION("Alt and a click splits both, the erase and mute tools edit both")
	{
		f.click(700, 60);
		f.click(225, 60, {"alt"});
		REQUIRE(f.waitUntil([&f] { return f.display.project().at("midiParts").size() == 2; }));
		CHECK(f.audioEvents().size() == 2);
		CHECK(f.parts()[1].at("group") == f.audioEvents()[1].at("group"));
		f.call("history.undo");
		REQUIRE(f.waitUntil([&f] { return f.display.project().at("midiParts").size() == 1; }));
		f.display.setTool(ui::Tool::Mute);
		f.click(225, 20);
		REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("mute") == true; }));
		CHECK(f.audioEvents()[0].at("mute") == true);
		f.display.setTool(ui::Tool::Erase);
		f.click(225, 20);
		REQUIRE(f.waitUntil([&f] { return f.parts().empty(); }));
		CHECK(f.audioEvents().empty());
	}
	SECTION("a drag of an edge sizes both, and the preview shows it")
	{
		f.automation.press(std::nullopt, f.at(248, 35), ui::MouseButton::Left);
		f.automation.move(std::nullopt, f.at(268, 35));
		REQUIRE(f.waitUntil(
			[&f]
			{
				const auto& part = f.lanes("selected-events")[1].events;
				return part.size() == 1 && std::abs(part[0].end() - 3.2) < 1e-3;
			}));
		f.automation.release(std::nullopt, f.at(268, 35), ui::MouseButton::Left);
		REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("length") == 33600; }));
		CHECK(f.parts()[0].at("length") > 4 * g_quarter);
		CHECK(steps() == before + 1);
	}
	SECTION("one on a hidden track moves too")
	{
		f.display.setHiddenTracks({f.parts()[0].at("track").get<uint64_t>()});
		REQUIRE(f.waitUntil([&f] { return f.lanes("events").size() == 1; }));
		f.drag(225, 20, 325, 20);
		REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("position") == 144000; }));
		CHECK(f.parts()[0].at("position") == 4 * g_quarter);
	}
	SECTION("ungrouped, each is on its own again")
	{
		CHECK(f.display.canRun("edit.ungroup"));
		f.run("edit.ungroup");
		REQUIRE(f.waitUntil([&] { return mark(f.event) == nullptr && mark(f.part) == nullptr; }));
		f.click(700, 60);
		f.click(150, 60);
		CHECK(f.display.selection() == std::vector<uint64_t>{f.part});
	}
}

TEST_CASE("Ctrl, Alt and a drag slips the content of the selected events under their borders (#2905)", "[unit]")
{
	Fixture f;
	f.call("snap.set", {{"on", false}});
	f.call("audioEvent.set", {{"event", f.event}, {"offset", 48000}});
	f.call("note.add",
		{{"part", f.part},
			{"notes", {{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 1.0}}}}});
	REQUIRE(f.waitUntil(
		[&f]
		{
			const Json& project = f.display.project();
			return project.at("audioEvents")[0].at("offset") == 48000 &&
				!project.at("midiParts")[0].at("notes").empty() && !f.display.snap().on;
		}));
	const auto steps = [&f] { return f.call("history.get").at("steps").size(); };
	const size_t before = steps();
	const std::vector<std::string> keys = {"ctrl", "alt"};
	const auto* contents = dynamic_cast<ui::PartContents*>(f.document.QuerySelector("part-contents.part-contents"));
	REQUIRE(contents != nullptr);
	const auto drawnNote = [contents] { return contents->lanes()[1].parts.at(0).notes.at(0).start; };
	REQUIRE(std::abs(drawnNote() - 1.5) < 1e-6);

	// The part from 1 to 3 seconds, half a second to the right: its note shows where it goes while the mouse is down.
	f.automation.press(std::nullopt, f.at(150, 60), ui::MouseButton::Left, keys);
	f.automation.move(std::nullopt, f.at(200, 60), keys);
	CHECK(f.waitUntil([&] { return std::abs(drawnNote() - 2.0) < 1e-6; }));
	CHECK(f.lanes("selected-events")[1].events.at(0).start == 1.0);
	CHECK(steps() == before);
	f.automation.release(std::nullopt, f.at(200, 60), ui::MouseButton::Left, keys);
	REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("notes")[0].at("position") == 2 * g_quarter; }));
	CHECK(f.parts()[0].at("position") == 2 * g_quarter);
	CHECK(f.parts().size() == 1); // no copy
	CHECK(steps() == before + 1);

	// The audio event, as far as its clip goes: a second before it.
	f.drag(225, 20, 245, 20, keys);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("offset") == 38400; }));
	CHECK(f.audioEvents()[0].at("position") == 96000);
	f.drag(225, 20, 625, 20, keys);
	REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("offset") == 0; }));

	SECTION("with snap on, by whole grid steps")
	{
		f.call("snap.set", {{"on", true}, {"grid", "beat"}});
		REQUIRE(f.waitUntil([&f] { return f.display.snap().on && f.display.snap().grid() == engine::GridType::Beat; }));
		f.drag(225, 20, 155, 20, keys); // 0.7 seconds to the left, a beat
		REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("offset") == 24000; }));
		// A snap type without the grid leaves the distance as it is.
		f.call("snap.set", {{"type", "events"}});
		REQUIRE(f.waitUntil([&f] { return f.display.snap().type == engine::SnapType::Events; }));
		f.drag(225, 20, 215, 20, keys);
		REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("offset") == 28800; }));
	}
	SECTION("Escape cancels it, and a click only toggles the selection")
	{
		const size_t slipped = steps();
		f.automation.press(std::nullopt, f.at(150, 60), ui::MouseButton::Left, keys);
		f.automation.move(std::nullopt, f.at(100, 60), keys);
		REQUIRE(f.waitUntil([&] { return std::abs(drawnNote() - 1.5) < 1e-6; }));
		f.automation.key(std::nullopt, "Escape");
		CHECK(f.waitUntil([&] { return std::abs(drawnNote() - 2.0) < 1e-6; }));
		f.automation.release(std::nullopt, f.at(100, 60), ui::MouseButton::Left, keys);
		f.display.select({f.part});
		f.click(120, 60, keys);
		CHECK(f.display.selection().empty());
		CHECK(steps() == slipped);
	}
	SECTION("a locked event doesn't change")
	{
		f.call("event.set", {{"events", {f.event}}, {"lock", true}});
		REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioEvents")[0].at("lock") == true; }));
		f.drag(225, 20, 205, 20, keys);
		f.step();
		CHECK(f.audioEvents()[0].at("offset") == 0);
	}
	SECTION("the commands slip by a step of the nudge grid")
	{
		f.call("snap.set", {{"grid", "beat"}});
		REQUIRE(f.waitUntil([&f] { return f.display.snap().grid() == engine::GridType::Beat; }));
		f.display.select({f.event, f.part});
		f.run("edit.slipContentLeft");
		REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("offset") == 24000; }));
		CHECK(f.parts()[0].at("notes")[0].at("position") == g_quarter);
		f.run("edit.slipContentRight");
		REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("offset") == 0; }));
	}
	SECTION("with other keys from the settings")
	{
		f.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"select.slipContent", "ctrl+shift"}}}});
		f.step();
		f.drag(225, 20, 205, 20, {"ctrl", "shift"});
		REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("offset") == 9600; }));
	}
}

TEST_CASE("time-stretched audio events and parts show the waveform icon until they are unstretched (#2904)", "[unit]")
{
	Fixture f;
	const auto mark = [&f](uint64_t id)
	{ return f.document.QuerySelector(".part-mark.stretched[part=" + std::to_string(id) + "]"); };
	const auto other = f.call("event.copy", {{"events", {f.event}}, {"delta", 96000}}).at("events")[0].get<uint64_t>();
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("audioEvents").size() == 2; }));
	CHECK(mark(f.event) == nullptr);
	f.call("event.resize", {{"events", {f.event}}, {"edge", "end"}, {"delta", 12000}, {"mode", "timeStretch"}});
	REQUIRE(f.waitUntil([&] { return mark(f.event) != nullptr; }));
	CHECK(mark(other) == nullptr); // it plays a clip of its own, unstretched

	// An audio part with a stretched event (reference manual p. 266).
	const auto part = f.call("event.toPart", {{"events", {f.event}}}).at("events")[0].get<uint64_t>();
	REQUIRE(f.waitUntil([&] { return mark(part) != nullptr; }));
	f.call("event.unstretch", {{"events", {f.event}}});
	REQUIRE(f.waitUntil([&] { return mark(part) == nullptr; }));
	f.call("history.undo");
	REQUIRE(f.waitUntil([&] { return mark(part) != nullptr; }));
}

TEST_CASE("grid lines show the grid behind the events, and a line at an audio event's snap point while it is inside it",
	"[unit]")
{
	Fixture f;
	const auto has = [&f](double seconds)
	{
		const std::vector<ui::EventLanes::Lane>& grid = f.lanes("grid-lines");
		return !grid.empty() &&
			std::any_of(grid[0].events.begin(), grid[0].events.end(),
				[seconds](const ui::TimeSpan& line) { return std::abs(line.start - seconds) < 1e-6; });
	};
	// Bars at 120 BPM in 4/4, every 2 seconds, with snap off too (reference manual p. 109), behind everything
	// but the locator range.
	REQUIRE(f.waitUntil([&] { return has(0.0) && has(2.0) && has(4.0); }));
	CHECK_FALSE(has(1.0));
	CHECK(f.document.QuerySelector(".event-area")->GetChild(1) == f.document.QuerySelector("event-lanes.grid-lines"));
	f.call("snap.set", {{"grid", "beat"}});
	REQUIRE(f.waitUntil([&] { return has(0.5) && has(1.5); }));
	// The quantize grid, and its lines move with quantize's settings.
	f.call("quantize.set", {{"preset", "1/8"}});
	f.call("snap.set", {{"grid", "quantize"}});
	REQUIRE(f.waitUntil([&] { return has(0.25) && has(1.75); }));
	f.call("quantize.set", {{"preset", "1/2"}});
	REQUIRE(f.waitUntil([&] { return has(1.0) && !has(0.25); }));
	// Bars follow signature changes: in 3/4 from bar 2, bars at 2, 3.5 and 5 seconds.
	f.call("snap.set", {{"grid", "bar"}});
	REQUIRE(f.waitUntil([&] { return has(2.0) && has(4.0) && !has(3.5); }));
	f.call("signature.add", {{"bar", 1}, {"numerator", 3}, {"denominator", 4}});
	REQUIRE(f.waitUntil([&] { return has(3.5) && has(5.0) && !has(4.0); }));
	f.call("snap.set", {{"grid", "beat"}});
	REQUIRE(f.waitUntil([&] { return has(0.5) && has(1.5); }));
	// They follow tempo changes: at 60 BPM from 2 seconds, a beat a second.
	f.call("project.set", {{"tempoTrackActive", true}});
	f.call("tempo.add", {{"position", 4 * g_quarter}, {"bpm", 60.0}});
	REQUIRE(f.waitUntil([&] { return has(3.0) && !has(2.5); }));
	CHECK(has(1.5));
	// A linear grid, and none where its lines would be too close to see apart.
	f.call("snap.set", {{"format", "seconds"}, {"grid", "100ms"}});
	REQUIRE(f.waitUntil([&] { return has(0.1) && has(2.3); }));
	f.call("snap.set", {{"format", "samples"}, {"grid", "1sample"}});
	REQUIRE(f.waitUntil([&] { return !has(0.0); }));
	CHECK(f.lanes("grid-lines").at(0).events.empty());

	// The snap point (p. 105) shows as a line on the event's lane while it is inside the event, 2 to 2.5 seconds.
	const auto points = [&f]
	{
		const std::vector<ui::EventLanes::Lane>& lanes = f.lanes("snap-points");
		return lanes.empty() ? std::vector<ui::TimeSpan>() : lanes[0].events;
	};
	CHECK(points().empty());
	f.call("event.setSnapPoint", {{"events", {f.event}}, {"position", 108000}});
	REQUIRE(f.waitUntil([&] { return points().size() == 1; }));
	CHECK(std::abs(points()[0].start - 2.25) < 1e-6);
	f.call("event.resize", {{"events", {f.event}}, {"edge", "start"}, {"delta", 18000}});
	REQUIRE(f.waitUntil([&] { return points().empty(); }));
}

TEST_CASE(
	"grid lines on metronome clicks show the level of the click pattern's accent there, while that is on", "[unit]")
{
	// Reference manual p. 320: Use Metronome Click Pattern Level for Grid Line Emphasis. At 120 BPM in 4/4, a beat
	// every half second.
	Fixture f;
	const auto lines = [&f](const std::string& kind)
	{
		std::vector<double> at;
		const std::vector<ui::EventLanes::Lane>& lanes = f.lanes(kind);
		if (!lanes.empty())
			for (const ui::TimeSpan& line : lanes[0].events)
				if (line.start < 4.25)
					at.push_back(std::round(line.start * 4.0) / 4.0);
		return at;
	};
	const auto accent = [&lines](int level) { return lines("grid-accents.accent-" + std::to_string(level)); };
	using Seconds = std::vector<double>;
	f.call("snap.set", {{"grid", "beat"}});
	REQUIRE(f.waitUntil([&] { return lines("grid-lines").size() == 9; }));
	for (int level = 1; level <= 4; ++level)
		CHECK(accent(level).empty()); // off by default

	// The default pattern: accent 1 on the bar, accent 2 on the other beats; no line stays plain.
	f.call("snap.set", {{"clickPatternEmphasis", true}});
	REQUIRE(f.waitUntil([&] { return accent(1) == Seconds{0.0, 2.0, 4.0}; }));
	CHECK(accent(2) == Seconds{0.5, 1.0, 1.5, 2.5, 3.0, 3.5});
	CHECK(lines("grid-lines").empty());

	// The signature's pattern: a muted click's line stays plain, lines between clicks too.
	f.call("metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 0, 3, 4}}});
	REQUIRE(f.waitUntil([&] { return accent(3) == Seconds{1.0, 3.0}; }));
	CHECK(accent(4) == Seconds{1.5, 3.5});
	CHECK(accent(2).empty());
	CHECK(lines("grid-lines") == Seconds{0.5, 2.5});
	f.call("snap.set", {{"grid", "quantize"}});
	f.call("quantize.set", {{"preset", "1/8"}});
	REQUIRE(f.waitUntil([&] { return lines("grid-lines").size() == 10; }));
	CHECK(accent(1) == Seconds{0.0, 2.0, 4.0});
	f.call("snap.set", {{"grid", "beat"}});

	// A signature event's own pattern, from bar 2 in 3/4: bars at 2 and 3.5 seconds.
	f.call("signature.add", {{"bar", 1}, {"numerator", 3}, {"denominator", 4}, {"clickPattern", {4, 1, 2}}});
	REQUIRE(f.waitUntil([&] { return accent(4) == Seconds{1.5, 2.0, 3.5}; }));
	CHECK(accent(1) == Seconds{0.0, 2.5, 4.0});
	CHECK(accent(2) == Seconds{3.0});
	CHECK(accent(3) == Seconds{1.0});

	// Off again, every line is plain.
	f.call("snap.set", {{"clickPatternEmphasis", false}});
	REQUIRE(f.waitUntil([&] { return accent(1).empty() && accent(4).empty(); }));
	CHECK(lines("grid-lines").size() == 9);
}

TEST_CASE("a drag of the handle in the middle of an event's right border repeats it, Alt at its lower right corner too",
	"[unit]")
{
	// #2009 (reference manual p. 271): the part from 1 to 3 seconds, 100 to 300 dp across, on the MIDI track two rows
	// high, its lane from 40 to 120 dp down: the handle from 60 to 80 dp, the lower corner from 80 dp.
	Fixture f;
	const auto track = f.parts()[0].at("track").get<uint64_t>();
	f.display.setTrackHeights({track}, 80.0);
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").at(1).height == 80.0F; }));
	const Rml::Element* area = f.document.QuerySelector(".event-area");
	const auto pointerAt = [&f, area](double x, double y)
	{
		f.automation.move(std::nullopt, f.at(x, y));
		f.step();
		return area->GetAttribute<std::string>("pointer", "");
	};
	CHECK(pointerAt(297, 70) == "repeat");
	CHECK(pointerAt(297, 100) == "resize");
	const size_t steps = f.call("history.get").at("steps").size();

	SECTION("a drag over two lengths shows and makes two real copies after it, in one undo step")
	{
		f.automation.press(std::nullopt, f.at(297, 70), ui::MouseButton::Left);
		f.automation.move(std::nullopt, f.at(697, 70));
		f.step();
		const auto& preview = f.lanes("selected-events")[1].events;
		REQUIRE(preview.size() == 3);
		CHECK(preview[1].start == 3.0);
		CHECK(preview[2].start == 5.0);
		CHECK(preview[2].length == 2.0);
		f.automation.release(std::nullopt, f.at(697, 70), ui::MouseButton::Left);
		REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
		CHECK(f.parts()[1].at("position") == 6 * g_quarter);
		CHECK(f.parts()[2].at("position") == 10 * g_quarter);
		CHECK(f.parts()[1].at("shared") == 0);
		CHECK(f.call("history.get").at("steps").size() == steps + 1);
	}
	SECTION("with Shift, shared copies")
	{
		f.drag(297, 70, 697, 70, {"shift"});
		REQUIRE(f.waitUntil([&f] { return f.parts().size() == 3; }));
		CHECK(f.parts()[1].at("shared") != 0);
		CHECK(f.parts()[2].at("shared") == f.parts()[1].at("shared"));
	}
	SECTION("a drag less than half a length makes none")
	{
		f.drag(297, 70, 380, 70);
		f.call("history.get"); // the engine has what a release would have sent by now
		f.step();
		CHECK(f.parts().size() == 1);
		CHECK(f.parts()[0].at("length") == 4 * g_quarter);
	}
	SECTION("with Alt, the lower right corner of the last selected event repeats instead of resizing or splitting")
	{
		f.display.select({f.part});
		CHECK(pointerAt(297, 100) == "resize");
		f.automation.move(std::nullopt, f.at(296, 100), {"alt"}); // RmlUi sends a move only where the mouse moves
		f.step();
		CHECK(area->GetAttribute<std::string>("pointer", "") == "repeat");
		f.drag(297, 100, 497, 100, {"alt"});
		REQUIRE(f.waitUntil([&f] { return f.parts().size() == 2; }));
		CHECK(f.parts()[1].at("position") == 6 * g_quarter);
		CHECK(f.parts()[0].at("length") == 4 * g_quarter);
	}
	SECTION("a track lower than two rows has no handle: the lower corner resizes")
	{
		f.display.setTrackHeights({track}, 40.0);
		REQUIRE(f.waitUntil([&f] { return f.lanes("events").at(1).height == 40.0F; }));
		CHECK(pointerAt(297, 50) == "objectSelection");
		CHECK(pointerAt(297, 70) == "resize");
		f.drag(297, 70, 397, 70);
		REQUIRE(f.waitUntil([&f] { return f.parts()[0].at("length") != 4 * g_quarter; }));
		CHECK(f.parts().size() == 1);
	}
}

TEST_CASE("on a vertically zoomed-out lane a lower-corner press over a fade handle agrees with the pointer", "[unit]")
{
	Fixture f;
	const auto track = f.audioEvents()[0].at("track").get<uint64_t>();
	f.display.setTrackHeights({track}, 20.0);
	REQUIRE(f.waitUntil([&f] { return f.lanes("events").at(0).height == 20.0F; }));
	f.run("zoom.outVertically");
	f.run("zoom.outVertically");
	// 20 dp zoomed out twice is 12.8 dp: its lower half starts at 6.4 dp, under the 8 dp fade handle at the top.
	REQUIRE(f.waitUntil([&f] { return std::abs(f.lanes("events").at(0).height - 12.8F) < 1e-3F; }));
	f.display.select({f.event});
	f.step();
	const Rml::Element* area = f.document.QuerySelector(".event-area");
	const auto pointerAt = [&f, area](double x, double y, const std::vector<std::string>& modifiers = {})
	{
		f.automation.move(std::nullopt, f.at(x, y), modifiers);
		f.step();
		return area->GetAttribute<std::string>("pointer", "");
	};
	CHECK(pointerAt(201, 7) == "objectSelection");
	CHECK(pointerAt(200, 7) == "objectSelection");
	SECTION("without a modifier the press drags the fade in, not the edge")
	{
		f.drag(200, 7, 210, 7);
		REQUIRE(f.waitUntil([&f] { return fadeLength(f.audioEvents()[0], "fadeIn") == 4800; }));
		CHECK(f.audioEvents()[0].at("position") == 96000);
		CHECK(f.audioEvents()[0].at("length") == 24000);
	}
	SECTION("with Alt the press resizes the start")
	{
		CHECK(pointerAt(201, 7, {"alt"}) == "resize");
		f.drag(200, 7, 210, 7, {"alt"});
		REQUIRE(f.waitUntil([&f] { return f.audioEvents()[0].at("position") == 100800; }));
		CHECK(f.audioEvents()[0].at("length") == 19200);
		CHECK(fadeLength(f.audioEvents()[0], "fadeIn") == 0);
	}
}
