// SPDX-License-Identifier: GPL-3.0-or-later
// The event display (#84) on the fake window system, following a real engine: events and the project cursor where
// the engine has them, zoom, its history and presets, scrolling with the wheel, the ruler and the overview line,
// auto-scroll and the cross-hair cursor. tests/uiapp_tests.cpp checks it in the app's own window through SDL_GPU.
#include "engine/audiofile/audiofile.h"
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
#include "ui/rmlui.h"
#include "ui/shell.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementUtilities.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using engine::Json;
using std::chrono::milliseconds;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;

	ui::Target point(double x, double y)
	{
		return {"", 0, ui::Point{static_cast<int>(x), static_cast<int>(y)}};
	}

	// The event display filling a 1000 by 400 window of the fake UI at a monitor scale of 1, so that a dp is a pixel,
	// following an engine on the dummy device.
	struct Fixture
	{
		Fixture()
		{
			ui.shell.eachStep([this] { return binding.update(); });
			step();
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

		// Runs an engine command from another client, as MCP or Lua would; it must succeed.
		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			const engine::Result result = engine::Client(engine).call(command, parameters);
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		void step() { ui.shell.step(milliseconds(0)); }

		// Steps the shell until done() holds; false after test::g_waitTimeout.
		bool waitUntil(const std::function<bool()>& done)
		{
			const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
			while (!done())
			{
				if (std::chrono::steady_clock::now() >= deadline)
					return false;
				ui.shell.step(milliseconds(5));
			}
			step(); // lays the changes out
			return true;
		}

		Rml::Element& element(const char* selector) const
		{
			Rml::Element* found = document.QuerySelector(selector);
			REQUIRE(found != nullptr);
			return *found;
		}

		const std::vector<ui::EventLanes::Lane>& lanes() const
		{
			auto* events = dynamic_cast<ui::EventLanes*>(&element("event-lanes.events"));
			REQUIRE(events != nullptr);
			return events->lanes();
		}

		// Where an element's left edge is, in dp from the event lanes' left edge.
		double left(const char* selector) const
		{
			return element(selector).GetAbsoluteLeft() - element("event-lanes.events").GetAbsoluteLeft();
		}

		// The middle of the ruler's lower half, at x dp from its left.
		ui::Target ruler(double x) const
		{
			Rml::Element& ruler = element("ruler");
			return point(ruler.GetAbsoluteLeft() + x, ruler.GetAbsoluteTop() + (ruler.GetClientHeight() * 0.75));
		}

		// A point over the event lanes, x dp from their left and y dp from their top.
		ui::Target lanesAt(double x, double y) const
		{
			Rml::Element& lanes = element("event-lanes.events");
			return point(lanes.GetAbsoluteLeft() + x, lanes.GetAbsoluteTop() + y);
		}

		// Adds an audio track with an event from 2 to 2.5 seconds and a MIDI track with a part from 1 to 3 seconds
		// (two quarters at 120 BPM, four long), and waits for the display to show them.
		void addEvents()
		{
			const Json audio = call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
			const Json midi = call("track.add", {{"type", "midi"}}).at("track");
			const Json media =
				call("media.add", {{"path", "take.wav"}, {"sampleRate", 44100}, {"channels", 1}, {"length", 441000}})
					.at("media");
			const Json clip = call("clip.add", {{"media", media.at("id")}}).at("clip");
			call("audioEvent.add",
				{{"track", audio.at("id")}, {"clip", clip.at("id")}, {"position", 96000}, {"length", 22050}});
			call("midiPart.add", {{"track", midi.at("id")}, {"position", 2 * g_quarter}, {"length", 4 * g_quarter}});
			REQUIRE(waitUntil([this] { return lanes().size() == 2 && !lanes()[1].events.empty(); }));
		}

		void locate(int64_t sample)
		{
			call("transport.locate", {{"position", sample}});
			REQUIRE(waitUntil([this, sample] { return display.cursor() == Approx(sample / 48000.0); }));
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
	};

	bool same(const ui::TimelineView& a, const ui::TimelineView& b)
	{
		return a.start == Approx(b.start).margin(1e-9) && a.scale == Approx(b.scale) && a.top == Approx(b.top) &&
			a.trackZoom == Approx(b.trackZoom);
	}
}

TEST_CASE(
	"a channel that comes while the display's read is out doesn't make its project newer than that read", "[unit]")
{
	test::CommandHolds holds; // declared before the fixture: its engine's command thread waits in hold()
	Fixture f;
	const test::ReleaseHolds releaseHolds{holds};
	f.engine.registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	f.call("track.add", {{"type", "audio"}, {"name", "Vox"}});
	REQUIRE(
		f.waitUntil([&f] { return f.display.project().is_object() && f.display.project().at("tracks").size() == 1; }));
	REQUIRE(f.waitUntil([&f] { return f.binding.waiting("project.get") == 0; }));
	const Json track = f.display.project().at("tracks").at(0);
	const auto volume = [&f, &track]
	{
		for (const Json& channel : f.display.project().at("channels"))
			if (channel.at("id") == track.at("channel"))
				return channel.at("volume").get<double>();
		return 0.0;
	};
	const uint64_t read = f.display.read();

	// Another client's track change and channel change, queued behind a hold, and a second hold after them: the read
	// that the display sends for the track change waits behind it, and the channel comes meanwhile (#1881).
	engine::Client holder(f.engine, "holder");
	engine::Client other(f.engine, "other");
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	other.send("track.set", {{"track", track.at("id")}, {"name", "Lead"}});
	other.send("channel.set", {{"channel", track.at("channel")}, {"volume", -6.0}});
	holder.send("test.hold");
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	REQUIRE(f.waitUntil([&volume] { return volume() == -6.0; }));
	// The project has the channel but not yet the track change, so it is no newer than before for the views that ask
	// whether it has their steps (EngineBinding::ahead).
	CHECK(f.binding.waiting("project.get") != 0);
	CHECK(f.display.project().at("tracks").at(0).at("name") == "Vox");
	CHECK(f.display.read() == read);

	holds.release(2);
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("tracks").at(0).at("name") == "Lead"; }));
	CHECK(f.display.read() > read);
	CHECK(volume() == -6.0);
}

TEST_CASE("the channels of a step that changed more than channels wait for the display's read", "[unit]")
{
	test::CommandHolds holds; // declared before the fixture: its engine's command thread waits in hold()
	Fixture f;
	const test::ReleaseHolds releaseHolds{holds};
	f.engine.registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	const Json vox = f.call("track.add", {{"type", "audio"}, {"name", "Vox"}}).at("track");
	REQUIRE(
		f.waitUntil([&f] { return f.display.project().is_object() && f.display.project().at("tracks").size() == 1; }));
	REQUIRE(f.waitUntil([&f] { return f.binding.waiting("project.get") == 0; }));
	const auto output = [&f, &vox]
	{
		for (const Json& channel : f.display.project().at("channels"))
			if (channel.at("id") == vox.at("channel"))
				return channel.at("output");
		return Json();
	};
	const Json before = output();
	size_t layouts = 0;
	f.display.onLayout([&layouts] { ++layouts; });

	// A group track that Vox plays into: its step changes Vox's channel and adds a channel, which only the display's
	// read brings. Vox's channel alone would play into a channel that the project doesn't have yet, which the
	// inspector's and the mixer's routing lists showed as none and sent back (#1881).
	engine::Client holder(f.engine, "holder");
	engine::Client other(f.engine, "other");
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	other.send("track.add", {{"type", "group"}, {"tracks", Json::array({vox.at("id")})}});
	holder.send("test.hold");
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	REQUIRE(f.waitUntil([&f] { return f.binding.waiting("project.get") != 0; }));
	CHECK(output() == before);
	CHECK(f.display.project().at("tracks").size() == 1);
	CHECK(layouts == 0);

	holds.release(2);
	REQUIRE(f.waitUntil([&f] { return f.display.project().at("tracks").size() == 2; }));
	const Json group = f.display.project().at("tracks").at(1);
	CHECK(group.at("type") == "group");
	CHECK(output() == group.at("channel"));
}

TEST_CASE("the event display shows events and the project cursor where the engine has them", "[unit]")
{
	Fixture fixture;
	fixture.addEvents();
	fixture.locate(72000);

	// One lane per track, in the project's order; events at their time in seconds.
	const std::vector<ui::EventLanes::Lane>& lanes = fixture.lanes();
	CHECK(lanes[0].height == Approx(ui::g_trackHeight));
	REQUIRE(lanes[0].events.size() == 1);
	CHECK(lanes[0].events[0].start == Approx(2.0));
	CHECK(lanes[0].events[0].length == Approx(0.5)); // the clip's frames at its own rate
	REQUIRE(lanes[1].events.size() == 1);
	CHECK(lanes[1].events[0].start == Approx(1.0));
	CHECK(lanes[1].events[0].length == Approx(2.0));

	// The ruler, the lanes and the overview share the timeline; the attributes show the view to the UI tools.
	const ui::TimelineView& view = fixture.display.view();
	CHECK(view.start == 0.0);
	CHECK(view.scale == Approx(0.01));
	for (const char* selector : {"ruler", "event-lanes.events"})
	{
		INFO(selector);
		CHECK(fixture.element(selector).GetAttribute<double>("start", -1.0) == view.start);
		CHECK(fixture.element(selector).GetAttribute<double>("scale", -1.0) == view.scale);
	}
	CHECK(fixture.element("ruler").GetAttribute<std::string>("format", "") == "barsBeats");

	// The project cursor at 1.5 seconds: 150 dp at 0.01 seconds per dp, over the ruler and the lanes.
	CHECK(fixture.display.cursor() == Approx(1.5));
	CHECK(fixture.left(".project-cursor") == Approx(150.0).margin(0.5));
	CHECK(fixture.element(".project-cursor").GetAbsoluteTop() <= fixture.element("ruler").GetAbsoluteTop());

	// Changes from any client follow, also undo.
	fixture.call("history.undo");
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.lanes()[1].events.empty(); }));
	fixture.call("transport.locate", {{"position", 480000}}); // 10 s: right of the view
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.cursor() == Approx(10.0); }));
	CHECK(fixture.left(".project-cursor") == Approx(1000.0).margin(0.5));
}

TEST_CASE("video events show as blocks named after their media file", "[unit]")
{
	Fixture fixture;
	const test::TempDir dir;
	const auto avi = dir.path() / std::filesystem::u8path(u8"Übung.avi");
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const Json media = fixture.call("media.add", {{"path", avi.u8string()}}).at("media");
	const Json track = fixture.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track");
	const Json event =
		fixture
			.call("videoEvent.add",
				{{"media", media.at("id")}, {"track", track.at("id")}, {"position", 48000}, {"end", 144000}})
			.at("event");
	REQUIRE(fixture.waitUntil([&] { return fixture.lanes().size() == 1 && fixture.lanes()[0].events.size() == 1; }));
	CHECK(fixture.lanes()[0].events[0].start == Approx(1.0));
	CHECK(fixture.lanes()[0].events[0].length == Approx(2.0));
	auto* names = dynamic_cast<ui::EventNames*>(&fixture.element(".event-area event-names"));
	REQUIRE(names != nullptr);
	REQUIRE(fixture.waitUntil([&] { return names->lanes().size() == 1 && names->lanes()[0].names.size() == 1; }));
	CHECK(names->lanes()[0].names[0].text == u8"Übung.avi");
	CHECK(names->lanes()[0].names[0].start == Approx(1.0));

	// Moving it follows.
	fixture.call("videoEvent.set", {{"event", event.at("id")}, {"position", 96000}, {"end", 192000}});
	REQUIRE(fixture.waitUntil(
		[&] { return fixture.lanes()[0].events.size() == 1 && fixture.lanes()[0].events[0].start == Approx(2.0); }));
}

TEST_CASE("a warped event ends where its warp ends it", "[unit]")
{
	Fixture fixture;
	fixture.addEvents();
	const Json project = fixture.call("project.get");
	const Json clip = project.at("clips").at(0).at("id");
	// In musical mode at 60 BPM the clip plays twice as fast at the project's 120: its half second takes a quarter.
	fixture.call("clip.setWarp", {{"clip", clip}, {"musical", true}});
	fixture.call("clip.setWarp", {{"clip", clip}, {"tempo", 60.0}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.lanes()[0].events[0].length == Approx(0.25); }));
	CHECK(fixture.lanes()[0].events[0].start == Approx(2.0));
	fixture.call("project.set", {{"tempo", 60.0}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.lanes()[0].events[0].length == Approx(0.5); }));
}

namespace
{
	// The <waveform> elements over the audio events (#83).
	std::vector<ui::Waveform*> waveforms(Rml::ElementDocument& document)
	{
		Rml::ElementList found;
		document.QuerySelectorAll(found, ".waveforms waveform");
		std::vector<ui::Waveform*> list;
		for (Rml::Element* element : found)
			list.push_back(dynamic_cast<ui::Waveform*>(element));
		return list;
	}

	// The columns of media.peaks, as a waveform takes them.
	std::vector<ui::PeakColumns> columnsOf(const Json& peaks)
	{
		std::vector<ui::PeakColumns> channels;
		for (const Json& channel : peaks.at("channels"))
			channels.push_back(
				{channel.at("min").get<std::vector<int16_t>>(), channel.at("max").get<std::vector<int16_t>>()});
		return channels;
	}

	bool same(const std::vector<ui::PeakColumns>& a, const std::vector<ui::PeakColumns>& b)
	{
		if (a.size() != b.size())
			return false;
		for (size_t i = 0; i < a.size(); ++i)
			if (a[i].low != b[i].low || a[i].high != b[i].high)
				return false;
		return true;
	}
}

TEST_CASE("audio events show their waveforms from the engine's waveform overviews", "[unit]")
{
	// Two seconds of stereo audio: a loud sine on the left in the first second, a quiet one on the right throughout.
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "take.wav";
	test::Audio audio;
	audio.channels = 2;
	for (int frame = 0; frame < 96000; ++frame)
	{
		const auto sine = static_cast<float>(std::sin(frame / 50.0));
		audio.samples.push_back(frame < 48000 ? 0.9F * sine : 0.0F);
		audio.samples.push_back(0.2F * sine);
	}
	test::writeWav(file, audio);

	Fixture fixture;
	const Json track = fixture.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json media = fixture.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = fixture.call("clip.add", {{"media", media.at("id")}}).at("clip");
	// From 1 to 2 seconds, playing the file from half a second: half of it loud on the left.
	fixture.call("audioEvent.add",
		{{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 48000}, {"offset", 24000},
			{"length", 48000}});

	// At 0.01 seconds per dp the event is 100 dp wide: a column per pixel, as media.peaks has them once they're ready.
	engine::Client client(fixture.engine);
	const auto peaks = [&](int64_t pixels)
	{
		Json result;
		REQUIRE(fixture.waitUntil(
			[&]
			{
				result = client
							 .call("media.peaks",
								 {{"media", media.at("id")}, {"start", 24000}, {"frames", 48000}, {"pixels", pixels}})
							 .value;
				return result.at("status") == "ready";
			}));
		return columnsOf(result);
	};
	const std::vector<ui::PeakColumns> expected = peaks(100);
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return waveforms(fixture.document).size() == 1 &&
				same(waveforms(fixture.document)[0]->channels(), expected);
		}));
	ui::Waveform& wave = *waveforms(fixture.document)[0];
	CHECK(wave.span().start == Approx(1.0));
	CHECK(wave.span().length == Approx(1.0));
	CHECK(wave.GetAttribute<int64_t>("media", 0) == media.at("id").get<int64_t>());
	// Over the event's lane, on the same timeline.
	for (const char* attribute : {"start", "scale"})
		CHECK(wave.GetAttribute<double>(attribute, -1.0) ==
			fixture.element("event-lanes.events").GetAttribute<double>(attribute, -2.0));
	CHECK(wave.GetAbsoluteTop() == Approx(fixture.element("event-lanes.events").GetAbsoluteTop()));
	CHECK(wave.GetBox().GetSize(Rml::BoxArea::Border).y == Approx(ui::g_trackHeight));
	CHECK(expected[0].high[10] > 20000); // loud
	CHECK(expected[0].high[90] == 0);    // silent
	CHECK(expected[1].high[90] > 5000);

	// Zooming in asks for more columns: 2000 pixels for the second the event lasts.
	fixture.display.zoomTo(1.0, 1.5);
	const std::vector<ui::PeakColumns> fine = peaks(2000);
	REQUIRE(fixture.waitUntil([&] { return same(wave.channels(), fine); }));
	CHECK(wave.span().start == Approx(1.0));
	CHECK(wave.GetAttribute<double>("scale", 0.0) == Approx(0.0005));

	// Scrolled far away, the event has no waveform element; scrolled back, it has one again.
	fixture.display.scrollTo(100.0);
	fixture.step();
	CHECK(waveforms(fixture.document).empty());
	fixture.display.scrollTo(1.0);
	REQUIRE(fixture.waitUntil([&]
		{ return waveforms(fixture.document).size() == 1 && same(waveforms(fixture.document)[0]->channels(), fine); }));
	// Scrolling within what it built draws it again without building it.
	const ui::Waveform& back = *waveforms(fixture.document)[0];
	for (int i = 0; i < 3; ++i)
		fixture.step();
	const uint64_t built = back.builds();
	fixture.display.scrollTo(1.0);
	fixture.step();
	CHECK(back.builds() == built);
	fixture.display.scrollTo(1.05);
	fixture.step();
	CHECK(back.builds() == built);
	fixture.display.scrollTo(1.0);
	fixture.step();

	// Waveform Brightness draws them brighter; lanes lower than Smallest Track Height to Show Data show none
	// (reference manual p. 1604, #1313).
	CHECK(waveforms(fixture.document)[0]->GetAttribute<double>("brightness", 0.0) == Approx(0.5));
	fixture.call("settings.set", {{"key", "ui.waveformBrightness"}, {"value", 80}});
	REQUIRE(fixture.waitUntil(
		[&] { return waveforms(fixture.document)[0]->GetAttribute<double>("brightness", 0.0) == Approx(0.8); }));
	fixture.call("settings.set", {{"key", "ui.smallestTrackHeightForData"}, {"value", 41}});
	REQUIRE(fixture.waitUntil([&] { return waveforms(fixture.document).empty(); }));
	fixture.call("settings.set", {{"values", {{"ui.waveformBrightness", 50}, {"ui.smallestTrackHeightForData", 20}}}});
	REQUIRE(fixture.waitUntil([&] { return waveforms(fixture.document).size() == 1; }));

	// Removing the event removes its waveform, through any client.
	fixture.call("history.undo");
	REQUIRE(fixture.waitUntil([&] { return waveforms(fixture.document).empty(); }));
}

TEST_CASE("the event display shows a growing take and its waveform while recording", "[unit]")
{
	const test::TempDir dir;
	Fixture fixture;
	fixture.call("settings.set", {{"key", "audio.autoMonitoring"}, {"value", "manual"}});
	fixture.call("audio.setDevice",
		{{"blockSize", 64},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 440.0}, {"Level", 0.5}}}}}});
	fixture.call("project.save", {{"path", (dir.path() / "take.dawproject").u8string()}});
	const Json added = fixture.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	fixture.call("channel.set", {{"channel", added.at("channel").at("id")}, {"recordEnable", true}});
	fixture.call("transport.record");
	fixture.call("audio.render", {{"frames", 4800}});
	REQUIRE(fixture.waitUntil(
		[&]
		{
			const std::vector<ui::EventLanes::Lane>& lanes = fixture.lanes();
			const std::vector<ui::Waveform*> waves = waveforms(fixture.document);
			return lanes.size() == 1 && !lanes[0].events.empty() && waves.size() == 1 && !waves[0]->channels().empty();
		}));
	const double first = fixture.lanes()[0].events[0].length;
	CHECK(first > 0.0);
	const auto media = waveforms(fixture.document)[0]->GetAttribute<int64_t>("media", 0);
	CHECK(media != 0);

	// The take and its waveform grow while the rest of the recording is written.
	fixture.call("audio.render", {{"frames", 4800}});
	REQUIRE(fixture.waitUntil(
		[&]
		{
			const std::vector<ui::EventLanes::Lane>& lanes = fixture.lanes();
			const std::vector<ui::Waveform*> waves = waveforms(fixture.document);
			return lanes.size() == 1 && lanes[0].events.size() == 1 && lanes[0].events[0].length > first &&
				waves.size() == 1 && waves[0]->GetAttribute<int64_t>("media", 0) == media;
		}));

	// Stopping adds the recording to the project: one event and one waveform, no leftover of the growing take.
	fixture.call("transport.stop");
	fixture.call("audio.render", {{"frames", 640}});
	REQUIRE(fixture.waitUntil(
		[&]
		{
			const std::vector<ui::EventLanes::Lane>& lanes = fixture.lanes();
			const std::vector<ui::Waveform*> waves = waveforms(fixture.document);
			return lanes.size() == 1 && lanes[0].events.size() == 1 && waves.size() == 1 &&
				waves[0]->GetAttribute<int64_t>("media", 0) != media;
		}));
	const Json project = fixture.call("project.get");
	const auto clip = project.at("audioEvents").at(0).at("clip").get<uint64_t>();
	uint64_t recorded = 0;
	for (const Json& item : project.at("clips"))
		if (item.at("id") == clip)
			recorded = item.at("media").get<uint64_t>();
	REQUIRE(recorded != 0);
	CHECK(waveforms(fixture.document)[0]->GetAttribute<int64_t>("media", 0) == static_cast<int64_t>(recorded));
	engine::Client client(fixture.engine);
	const Json peaks =
		client.call("media.peaks", {{"media", recorded}, {"start", 0}, {"frames", 9600}, {"pixels", 20}}).value;
	REQUIRE(peaks.at("status") == "ready");
	REQUIRE(fixture.waitUntil([&] { return same(waveforms(fixture.document)[0]->channels(), columnsOf(peaks)); }));
}

TEST_CASE("the event display shows a growing MIDI part with its notes while recording (#2884)", "[unit]")
{
	Fixture fixture;
	fixture.call("audio.setDevice", {{"blockSize", 64}});
	fixture.call("settings.set", {{"key", "midi.snapPartsToBars"}, {"value", false}});
	const Json added = fixture.call("track.add", {{"type", "instrument"}});
	const Json channel = added.at("channel").at("id");
	fixture.call("channel.set", {{"channel", channel}, {"recordEnable", true}});
	auto* contents = dynamic_cast<ui::PartContents*>(&fixture.element(".event-area part-contents"));
	REQUIRE(contents != nullptr);
	const auto shows = [&](size_t notes, double part, double lastNote)
	{
		if (contents->lanes().size() != 1 || contents->lanes()[0].parts.size() != 1 || fixture.lanes().size() != 1 ||
			fixture.lanes()[0].events.size() != 1)
			return false;
		const ui::PartContents::Part& shown = contents->lanes()[0].parts[0];
		return shown.notes.size() == notes && shown.start == Approx(0.0) && shown.length == Approx(part) &&
			fixture.lanes()[0].events[0].length == Approx(part) && shown.notes.back().length == Approx(lastNote);
	};
	const auto inject = [&](int position, std::vector<int> bytes)
	{
		const Json message = {{"position", position}, {"bytes", std::move(bytes)}};
		fixture.call("midi.inject", {{"channel", channel}, {"messages", Json::array({message})}});
	};
	fixture.call("transport.record");
	inject(4800, {0x90, 60, 100});
	inject(9600, {0x80, 60, 0});
	inject(14400, {0x90, 64, 100});
	fixture.call("audio.render", {{"frames", 24000}});
	// The part reaches to the project cursor, and so does the note that is held.
	REQUIRE(fixture.waitUntil([&] { return shows(2, 0.5, 0.2); }));
	CHECK(contents->lanes()[0].parts[0].notes[0].pitch == 60);
	CHECK(contents->lanes()[0].parts[0].notes[0].start == Approx(0.1));
	CHECK(contents->lanes()[0].parts[0].notes[0].length == Approx(0.1));
	CHECK(fixture.call("project.get").at("midiParts").empty());
	fixture.call("audio.render", {{"frames", 24000}});
	REQUIRE(fixture.waitUntil([&] { return shows(2, 1.0, 0.7); }));
	inject(48000 + 4800, {0x80, 64, 0});
	fixture.call("audio.render", {{"frames", 24000}});
	REQUIRE(fixture.waitUntil([&] { return shows(2, 1.5, 0.8); }));

	// After the stop only the project's part shows.
	fixture.call("transport.stop");
	fixture.call("audio.render", {{"frames", 640}});
	REQUIRE(fixture.waitUntil([&] { return !fixture.call("project.get").at("midiParts").empty(); }));
	const auto part = fixture.call("project.get").at("midiParts").at(0).at("id").get<uint64_t>();
	REQUIRE(fixture.waitUntil([&] { return shows(2, 1.5, 0.8) && contents->lanes()[0].parts[0].id == part; }));
}

TEST_CASE("audio events' waveforms are in their events' colors, or else their tracks'", "[unit]")
{
	// #1312: the event display gives each waveform the color its event shows in.
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "take.wav";
	test::Audio audio;
	audio.samples.assign(4800, 0.5F);
	test::writeWav(file, audio);

	Fixture fixture;
	const Json track =
		fixture.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"color", "#204060"}}).at("track");
	const Json media = fixture.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = fixture.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const Json event = fixture
						   .call("audioEvent.add",
							   {{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 0}, {"length", 4800}})
						   .at("event");
	const auto colored = [&](uint32_t color)
	{
		return fixture.waitUntil(
			[&]
			{
				const std::vector<ui::Waveform*> list = waveforms(fixture.document);
				return list.size() == 1 && list[0]->span().color == color;
			});
	};
	REQUIRE(colored(0x204060ffU));
	const ui::Waveform* wave = waveforms(fixture.document)[0];

	// A color of its own, on the same element; back to the track's, which follows the track.
	fixture.call("event.set", {{"events", {event.at("id")}}, {"color", "#a0c0e0"}});
	REQUIRE(colored(0xa0c0e0ffU));
	CHECK(waveforms(fixture.document)[0] == wave);
	fixture.call("event.set", {{"events", {event.at("id")}}, {"color", nullptr}});
	REQUIRE(colored(0x204060ffU));
	fixture.call("track.set", {{"track", track.at("id")}, {"color", "#ffffff"}});
	REQUIRE(colored(0xffffffffU));
}

namespace
{
	// A short sound, for events whose waveforms only need to show.
	std::filesystem::path shortTake(const test::TempDir& dir)
	{
		const std::filesystem::path file = dir.path() / "take.wav";
		test::Audio audio;
		audio.samples.assign(4800, 0.5F);
		test::writeWav(file, audio);
		return file;
	}

	// Whether there are count waveforms, all of them in color, within test::g_waitTimeout.
	bool waveformsIn(Fixture& fixture, size_t count, uint32_t color)
	{
		return fixture.waitUntil(
			[&]
			{
				const std::vector<ui::Waveform*> list = waveforms(fixture.document);
				return list.size() == count &&
					std::all_of(list.begin(), list.end(),
						[&](const ui::Waveform* wave) { return wave->span().color == color; });
			});
	}
}

TEST_CASE("an audio part's waveforms are in the part's color, its own or else its track's", "[unit]")
{
	// #1312: in the event display a part is what is selected and colored (reference manual p. 114), and its events
	// show in it as their waveforms, in the part's color.
	const test::TempDir dir;
	Fixture fixture;
	const Json track =
		fixture.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"color", "#204060"}}).at("track");
	const Json media = fixture.call("media.add", {{"path", shortTake(dir).u8string()}}).at("media");
	const Json clip = fixture.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const Json event = fixture
						   .call("audioEvent.add",
							   {{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 0}, {"length", 4800}})
						   .at("event");
	// The event's own color doesn't show: the part's does.
	fixture.call("event.set", {{"events", {event.at("id")}}, {"color", "#ff0000"}});
	const Json part = fixture.call("event.toPart", {{"events", {event.at("id")}}}).at("events").at(0);
	REQUIRE(waveformsIn(fixture, 1, 0x204060ffU));
	fixture.call("event.set", {{"events", {part}}, {"color", "#a0c0e0"}});
	REQUIRE(waveformsIn(fixture, 1, 0xa0c0e0ffU));
	fixture.call("event.set", {{"events", {part}}, {"color", "#c08040"}});
	REQUIRE(waveformsIn(fixture, 1, 0xc08040ffU));
	fixture.call("event.set", {{"events", {part}}, {"color", nullptr}});
	REQUIRE(waveformsIn(fixture, 1, 0x204060ffU));
}

TEST_CASE("an audio part's waveform shows only where no event is in front of the part (#2906)", "[unit]")
{
	// A second of audio: loud in the first half, silent in the second.
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "take.wav";
	test::Audio audio;
	audio.samples.assign(24000, 0.9F);
	audio.samples.resize(48000, 0.0F);
	test::writeWav(file, audio);

	Fixture fixture;
	const Json track = fixture.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json media = fixture.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const Json clip = fixture.call("clip.add", {{"media", media}}).at("clip").at("id");
	const auto add = [&](int64_t length)
	{
		return fixture.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", length}})
			.at("event")
			.at("id");
	};
	fixture.call("event.toPart", {{"events", {add(48000)}}});
	add(24000); // over the part's first half
	CHECK(fixture.waitUntil(
		[&fixture]
		{
			const std::vector<ui::Waveform*> list = waveforms(fixture.document);
			return list.size() == 2 &&
				std::any_of(list.begin(), list.end(),
					[](const ui::Waveform* wave)
					{
						const std::vector<ui::PeakColumns>& channels = wave->channels();
						return std::abs(wave->span().start - 0.5) < 1e-6 &&
							std::abs(wave->span().length - 0.5) < 1e-6 && channels.size() == 1 &&
							channels[0].high.size() == 50 && channels[0].high[25] == 0;
					});
		}));
}

TEST_CASE("with a track's lanes shown, an event's waveforms on the track and on its lane are in its color", "[unit]")
{
	const test::TempDir dir;
	Fixture fixture;
	const Json track =
		fixture.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"color", "#204060"}}).at("track");
	const Json media = fixture.call("media.add", {{"path", shortTake(dir).u8string()}}).at("media");
	const Json clip = fixture.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const Json event = fixture
						   .call("audioEvent.add",
							   {{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 0}, {"length", 4800}})
						   .at("event");
	fixture.call("event.set", {{"events", {event.at("id")}}, {"lane", 1}, {"color", "#e0c0a0"}});
	fixture.display.showLanes(track.at("id").get<uint64_t>(), true);
	// One on the track's lane, where the event is in front, and one on lane 1.
	REQUIRE(waveformsIn(fixture, 2, 0xe0c0a0ffU));
	fixture.call("event.set", {{"events", {event.at("id")}}, {"color", nullptr}});
	REQUIRE(waveformsIn(fixture, 2, 0x204060ffU));
}

TEST_CASE("waveforms of lanes scrolled out of view are clipped to the event area", "[unit]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "take.wav";
	test::Audio audio;
	audio.samples.assign(4800, 0.5F);
	test::writeWav(file, audio);

	// Sixteen audio tracks of 40 dp, more than the 356 dp the event area shows, each with an event.
	Fixture fixture;
	const Json media = fixture.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = fixture.call("clip.add", {{"media", media.at("id")}}).at("clip");
	constexpr size_t tracks = 16;
	for (size_t i = 0; i < tracks; ++i)
	{
		const Json track = fixture.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
		fixture.call(
			"audioEvent.add", {{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 0}, {"length", 4800}});
	}
	REQUIRE(fixture.waitUntil([&] { return fixture.lanes().size() == tracks; }));

	// Scrolled down by one and a half lanes: there are waveforms above the view and below it.
	fixture.display.scrollVertically(1.5 * ui::g_trackHeight);
	fixture.step();
	Rml::Element& area = fixture.element(".event-area");
	const Rml::Vector2f offset = area.GetAbsoluteOffset(Rml::BoxArea::Padding).Round();
	const Rml::Vector2f size = area.GetBox().GetSize(Rml::BoxArea::Padding);
	const std::vector<ui::Waveform*> list = waveforms(fixture.document);
	REQUIRE(list.size() > 10);
	bool above = false;
	bool below = false;
	for (ui::Waveform* wave : list)
	{
		above = above || wave->GetAbsoluteTop() < offset.y;
		below = below || wave->GetAbsoluteTop() + wave->GetClientHeight() > offset.y + size.y;
		Rml::Rectanglei region;
		REQUIRE(Rml::ElementUtilities::GetClippingRegion(wave, region));
		CHECK(region.Left() == static_cast<int>(offset.x));
		CHECK(region.Top() == static_cast<int>(offset.y));
		CHECK(region.Width() == static_cast<int>(std::round(size.x)));
		CHECK(region.Height() == static_cast<int>(std::round(size.y)));
	}
	CHECK(above);
	CHECK(below);
}

namespace
{
	// Whether there are count waveforms, each with a loud column per pixel of what it was asked for at the scale it
	// is drawn with, and no media.peaks waits for its answer.
	bool settled(Fixture& fixture, size_t count)
	{
		const std::vector<ui::Waveform*> list = waveforms(fixture.document);
		if (list.size() != count || fixture.binding.waiting("media.peaks") != 0)
			return false;
		const auto ratio = static_cast<double>(fixture.window.dpRatio());
		for (const ui::Waveform* wave : list)
		{
			if (wave->channels().empty())
				return false;
			const std::vector<int16_t>& high = wave->channels()[0].high;
			const int64_t columns =
				std::llround(wave->span().length / wave->GetAttribute<double>("scale", 0.0) * ratio);
			if (static_cast<int64_t>(high.size()) != columns ||
				!std::all_of(high.begin(), high.end(), [](int16_t peak) { return peak > 10000; }))
				return false;
		}
		return true;
	}

	// Writes frames of a constant 0.5 at 48 kHz to dir, adds count audio tracks with an event playing all of it from
	// the project start, and waits until their waveforms have settled.
	void addLoudEvents(Fixture& fixture, const std::filesystem::path& dir, int64_t frames, size_t count)
	{
		test::Audio audio;
		audio.samples.assign(static_cast<size_t>(frames), 0.5F);
		const std::filesystem::path file = dir / "loud.wav";
		test::writeWav(file, audio);
		const Json media = fixture.call("media.add", {{"path", file.u8string()}}).at("media");
		const Json clip = fixture.call("clip.add", {{"media", media.at("id")}}).at("clip");
		for (size_t i = 0; i < count; ++i)
		{
			const Json track = fixture.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
			fixture.call("audioEvent.add",
				{{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 0}, {"length", frames}});
		}
		REQUIRE(fixture.waitUntil([&] { return settled(fixture, count); }));
	}
}

TEST_CASE("a waveform asks media.peaks again only when the view needs other columns", "[unit]")
{
	// An event from 0 to 3.3007 seconds, which ends in view at 1.5 seconds per view. Where the part around the view
	// starts after 0, at from, and before half the event's end, from + (end - from) can round below the end.
	const test::TempDir dir;
	Fixture fixture;
	constexpr int64_t frames = 158432;
	addLoudEvents(fixture, dir.path(), frames, 1);
	fixture.display.zoomTo(0.0, 1.5);
	const double visible = fixture.display.visibleLength();
	const double end = static_cast<double>(frames) / 48000.0;
	std::optional<double> start;
	for (int i = 1; i < 10000 && !start; ++i)
	{
		const double x = std::max(visible, end - visible) + (i * 0.000731);
		const double from = x - visible; // as the waveforms compute it
		if (x > end || from >= end / 2.0)
			break;
		if (from + (end - from) < end)
			start = x;
	}
	REQUIRE(start.has_value());
	const double at = start.value_or(0.0);
	fixture.display.scrollTo(at);
	REQUIRE(fixture.waitUntil([&] { return settled(fixture, 1); }));

	// Views that show the same, as auto-scroll sets them while playing, ask nothing.
	for (int i = 0; i < 5; ++i)
	{
		fixture.display.scrollTo(at);
		CHECK(fixture.binding.waiting("media.peaks") == 0);
		REQUIRE(fixture.waitUntil([&] { return fixture.binding.waiting("media.peaks") == 0; }));
	}
}

TEST_CASE("a waveform asks again for a column per pixel when the monitor scale changes", "[unit]")
{
	// One second: 100 dp at 0.01 seconds per dp, 100 pixels at a monitor scale of 1 and 200 at 2.
	const test::TempDir dir;
	Fixture fixture;
	addLoudEvents(fixture, dir.path(), 48000, 1);
	CHECK(waveforms(fixture.document)[0]->channels()[0].high.size() == 100);
	fixture.ui.windows.setDisplays({{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 2.0F}});
	REQUIRE(fixture.waitUntil([&] { return fixture.window.dpRatio() == 2.0F && settled(fixture, 1); }));
	CHECK(waveforms(fixture.document)[0]->channels()[0].high.size() == 200);
}

TEST_CASE("a waveform asks again for a column per pixel when the UI scale changes", "[unit]")
{
	// The same second on a monitor of scale 1: the UI scale alone changes the dp ratio, not the window's pixel size.
	const test::TempDir dir;
	Fixture fixture;
	addLoudEvents(fixture, dir.path(), 48000, 1);
	CHECK(waveforms(fixture.document)[0]->channels()[0].high.size() == 100);
	fixture.ui.shell.setUiScale(2.0F);
	REQUIRE(fixture.waitUntil([&] { return fixture.window.dpRatio() == 2.0F && settled(fixture, 1); }));
	CHECK(waveforms(fixture.document)[0]->channels()[0].high.size() == 200);
}

TEST_CASE("zooming keeps at most one media.peaks in flight per waveform", "[unit]")
{
	const test::TempDir dir;
	Fixture fixture;
	constexpr size_t count = 4;
	addLoudEvents(fixture, dir.path(), 48000, count);

	// Many zoom steps before the answers come back, as a fast zoom drag on the ruler makes them: each waveform asks
	// once, and once more after its answer with the final scale, whose columns it then shows.
	for (int i = 0; i < 12; ++i)
	{
		fixture.display.zoomIn();
		CHECK(fixture.binding.waiting("media.peaks") <= count);
	}
	CHECK(fixture.binding.waiting("media.peaks") == count);
	REQUIRE(fixture.waitUntil(
		[&]
		{
			CHECK(fixture.binding.waiting("media.peaks") <= count);
			return settled(fixture, count);
		}));
}

TEST_CASE("the waveform of a one-hour file draws at once when its peak file exists", "[integration][slow]")
{
#ifdef GNUBASE_SANITIZED
	SKIP("sanitizer builds are too slow to generate an hour of peaks");
#endif
	// One hour of a mono 100 Hz sine at 48 kHz, 16 bits: 345 MB, never committed.
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "hour.wav";
	constexpr int64_t hour = 3600LL * 48000;
	{
		engine::WriteOptions options;
		options.channels = 1;
		options.sampleFormat = engine::SampleFormat::Int16;
		const auto writer = engine::AudioFileWriter::create(file.u8string(), options);
		std::vector<float> second(48000);
		for (size_t i = 0; i < second.size(); ++i)
			second[i] =
				static_cast<float>(0.5 * std::sin(2.0 * 3.14159265358979 * 100.0 * static_cast<double>(i) / 48000.0));
		for (int i = 0; i < 3600; ++i)
			writer->write(second.data(), second.size());
		writer->close();
	}
	Json peakFile;
	{
		// The first time, the engine generates the peaks and writes the peak file.
		engine::Engine engine;
		engine::Client client(engine);
		REQUIRE(client.call("media.add", {{"path", file.u8string()}}).ok());
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
		const auto ready = [&client]
		{ return client.call("media.peakStatus").value.at("media").at(0).at("status") == "ready"; };
		while (!ready() && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(milliseconds(100));
		REQUIRE(ready());
		const Json status = client.call("media.peakStatus").value.at("media").at(0);
		REQUIRE(status.at("generated") == true);
		peakFile = status.at("file");
		REQUIRE(!peakFile.get<std::string>().empty());
	}

	// The next time, the whole hour draws as soon as the event is added: the engine reads the peak file and generates
	// nothing (#2086). How long the waveform takes depends on the machine and its load, so that is only reported.
	Fixture fixture;
	const Json track = fixture.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const auto before = std::chrono::steady_clock::now();
	const Json media = fixture.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = fixture.call("clip.add", {{"media", media.at("id")}}).at("clip");
	fixture.call(
		"audioEvent.add", {{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 0}, {"length", hour}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.projectLength() == Approx(3600.0); }));
	fixture.display.zoomFull();
	const auto drawn = [&fixture]
	{
		const std::vector<ui::Waveform*> list = waveforms(fixture.document);
		if (list.size() != 1 || list[0]->channels().empty() || list[0]->span().length != Approx(3600.0))
			return false;
		const std::vector<int16_t>& high = list[0]->channels()[0].high;
		return !high.empty() && std::all_of(high.begin(), high.end(), [](int16_t peak) { return peak > 10000; });
	};
	REQUIRE(fixture.waitUntil(drawn));
	const auto took = std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - before);
	WARN("the waveform of a one-hour file drew after " << took.count() << " ms");
	const Json status = fixture.call("media.peakStatus").at("media").at(0);
	CHECK(status.at("status") == "ready");
	CHECK(status.at("generated") == false);
	CHECK(status.at("file") == peakFile);
	CHECK(waveforms(fixture.document)[0]->channels()[0].high.size() == 1000); // a column per pixel
}

TEST_CASE("zooming in and out keeps the project cursor in place, and zoom steps can be undone", "[unit]")
{
	Fixture fixture;
	fixture.addEvents();
	fixture.locate(72000); // 1.5 s, 150 dp from the left
	const ui::TimelineView start = fixture.display.view();
	CHECK(fixture.display.visibleLength() == Approx(10.0));

	fixture.display.zoomIn();
	ui::TimelineView in = start;
	in.scale = 0.005;
	in.start = 1.5 - (150.0 * 0.005);
	CHECK(same(fixture.display.view(), in));
	fixture.step();
	CHECK(fixture.left(".project-cursor") == Approx(150.0).margin(0.5));
	fixture.display.zoomOut();
	CHECK(same(fixture.display.view(), start));

	// A cursor outside the view goes to the middle.
	fixture.locate(int64_t{48000} * 60);
	fixture.display.zoomIn();
	CHECK(fixture.display.view().start == Approx(60.0 - (500.0 * 0.005)));

	// Zoom history.
	CHECK(fixture.display.undoZoom());
	CHECK(same(fixture.display.view(), start));
	CHECK(fixture.display.undoZoom());
	CHECK(same(fixture.display.view(), in));
	CHECK(fixture.display.undoZoom());
	CHECK(same(fixture.display.view(), start));
	CHECK(!fixture.display.undoZoom());
	CHECK(fixture.display.redoZoom());
	CHECK(same(fixture.display.view(), in));
	// A new zoom step drops what could be redone.
	fixture.display.zoomOut();
	CHECK(!fixture.display.redoZoom());

	// Zoom full: from the project start to the end of the project setup's length (#78), or of the last event.
	fixture.display.zoomFull();
	CHECK(fixture.display.view().start == 0.0);
	CHECK(fixture.display.visibleLength() == Approx(ui::g_defaultProjectLength));
	fixture.call("project.set", {{"length", 60.0}});
	fixture.call("transport.locate", {{"position", 0}});
	fixture.call("midiPart.set",
		{{"part", fixture.call("project.get").at("midiParts")[0].at("id")},
			{"position", 400 * g_quarter}}); // 200 s to 202 s
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.lanes()[1].events.at(0).start == Approx(200.0); }));
	fixture.display.zoomFull();
	CHECK(fixture.display.visibleLength() == Approx(202.0));

	// Zoom to a stretch, such as a cycle marker's.
	fixture.display.zoomTo(4.0, 6.0);
	CHECK(fixture.display.view().start == Approx(4.0));
	CHECK(fixture.display.visibleLength() == Approx(2.0));
}

TEST_CASE("vertical zoom changes the track heights and goes into the zoom history", "[unit]")
{
	Fixture fixture;
	fixture.addEvents();
	fixture.display.zoomInVertically();
	CHECK(fixture.display.view().trackZoom > 1.0);
	REQUIRE(fixture.waitUntil([&fixture]
		{ return fixture.lanes()[0].height == Approx(ui::g_trackHeight * fixture.display.view().trackZoom); }));
	fixture.display.zoomOutVertically();
	fixture.display.zoomOutVertically();
	CHECK(fixture.display.view().trackZoom < 1.0);
	CHECK(fixture.display.undoZoom());
	CHECK(fixture.display.undoZoom());
	CHECK(fixture.display.view().trackZoom > 1.0);
}

TEST_CASE("the mouse wheel scrolls the event display, and zooms it with Ctrl", "[unit]")
{
	Fixture fixture;
	fixture.addEvents();
	for (int i = 0; i < 10; ++i) // taller than the view, to scroll down
		fixture.call("track.add", {{"type", "audio"}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.lanes().size() == 12; }));

	// Down, then right with Shift.
	fixture.automation.wheel(std::nullopt, fixture.lanesAt(500, 50), 0.0F, 1.0F, {});
	CHECK(fixture.display.view().top > 0.0);
	CHECK(fixture.element("event-lanes.events").GetAttribute<double>("scroll-top", 0.0) == fixture.display.view().top);
	fixture.automation.wheel(std::nullopt, fixture.lanesAt(500, 50), 0.0F, -10.0F, {});
	CHECK(fixture.display.view().top == 0.0); // not above the first track
	fixture.automation.wheel(std::nullopt, fixture.lanesAt(500, 50), 0.0F, 2.0F, {"shift"});
	const double scrolled = fixture.display.view().start;
	CHECK(scrolled > 0.0);
	fixture.automation.wheel(std::nullopt, fixture.lanesAt(500, 50), 0.0F, -100.0F, {"shift"});
	CHECK(fixture.display.view().start == 0.0); // not before the project start

	// Ctrl zooms horizontally around the mouse: the time under it stays there.
	fixture.display.scrollTo(3.0);
	const double under = 3.0 + (250.0 * fixture.display.view().scale);
	fixture.automation.wheel(std::nullopt, fixture.lanesAt(250, 50), 0.0F, -1.0F, {"ctrl"});
	CHECK(fixture.display.view().scale < 0.01);
	CHECK(fixture.display.view().start + (250.0 * fixture.display.view().scale) == Approx(under));
	fixture.automation.wheel(std::nullopt, fixture.lanesAt(250, 50), 0.0F, 1.0F, {"ctrl"});
	CHECK(fixture.display.view().scale == Approx(0.01));
	// Ctrl and Shift zoom vertically.
	const double tracks = fixture.display.view().trackZoom;
	fixture.automation.wheel(std::nullopt, fixture.lanesAt(250, 50), 0.0F, -1.0F, {"ctrl", "shift"});
	CHECK(fixture.display.view().trackZoom > tracks);
}

TEST_CASE("a click in the ruler moves the project cursor, and dragging down or up zooms", "[unit]")
{
	Fixture fixture;
	fixture.addEvents();
	fixture.automation.click(std::nullopt, fixture.ruler(300), ui::MouseButton::Left, 1, {});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.cursor() == Approx(3.0); }));
	CHECK(fixture.call("transport.get").at("position") == 3 * 48000);

	// Dragging down zooms in around where the drag started, dragging up zooms out.
	const ui::Target from = fixture.ruler(300);
	const ui::Point start = from.point.value_or(ui::Point{});
	fixture.automation.drag(std::nullopt, from, point(start.x, start.y + 60));
	const ui::TimelineView in = fixture.display.view();
	CHECK(in.scale < 0.01);
	CHECK(in.start + (300.0 * in.scale) == Approx(3.0));
	fixture.automation.drag(std::nullopt, from, point(start.x, start.y - 60));
	CHECK(fixture.display.view().scale > in.scale);
	// One zoom step each in the history.
	CHECK(fixture.display.undoZoom());
	CHECK(same(fixture.display.view(), in));
}

TEST_CASE("the overview line shows the whole project and moves and resizes the view", "[unit]")
{
	Fixture fixture;
	fixture.addEvents();
	fixture.call("project.set", {{"length", 60.0}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.projectLength() == Approx(60.0); }));
	fixture.step();
	// The project is a minute long, the view shows its first 10 seconds: a sixth of the overview.
	Rml::Element& overview = fixture.element(".overview");
	Rml::Element& rectangle = fixture.element(".overview-view");
	const double width = overview.GetClientWidth();
	CHECK(rectangle.GetAbsoluteLeft() - overview.GetAbsoluteLeft() == Approx(0.0).margin(0.5));
	CHECK(rectangle.GetOffsetWidth() == Approx(width / 6.0).margin(1.0));
	auto* events = dynamic_cast<ui::EventLanes*>(&fixture.element(".overview event-lanes"));
	REQUIRE(events != nullptr);
	CHECK(events->lanes().size() == 1); // all tracks in one row
	CHECK(events->lanes()[0].events.size() == 2);

	// Dragging the rectangle scrolls.
	const double y = overview.GetAbsoluteTop() + (overview.GetClientHeight() / 2.0);
	const double middle = rectangle.GetAbsoluteLeft() + (rectangle.GetOffsetWidth() / 2.0);
	fixture.automation.drag(std::nullopt, point(middle, y), point(middle + (width / 12.0), y));
	CHECK(fixture.display.view().start == Approx(5.0).margin(0.2));
	CHECK(fixture.display.visibleLength() == Approx(10.0));
	fixture.step();

	// A click outside it centres the view there.
	fixture.automation.click(
		std::nullopt, point(overview.GetAbsoluteLeft() + (width / 2.0), y), ui::MouseButton::Left, 1, {});
	CHECK(fixture.display.view().start == Approx(25.0).margin(0.2));
	fixture.step();

	// Dragging its right edge zooms.
	const double right = rectangle.GetAbsoluteLeft() + rectangle.GetOffsetWidth() - 1.0;
	fixture.automation.drag(std::nullopt, point(right, y), point(right + (width / 6.0), y));
	CHECK(fixture.display.view().start == Approx(25.0).margin(0.2));
	CHECK(fixture.display.visibleLength() == Approx(20.0).margin(0.5));
	CHECK(fixture.display.undoZoom());
	CHECK(fixture.display.visibleLength() == Approx(10.0));
}

TEST_CASE("auto-scroll keeps the project cursor in view while playing", "[integration]")
{
	Fixture fixture;
	fixture.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
	fixture.call("audio.start");
	fixture.display.zoomTo(0.0, 4.0);
	fixture.display.setAutoScroll(true);
	CHECK(fixture.display.autoScrollMode() == ui::AutoScrollMode::Page);

	// Page: the view turns a page when the cursor leaves it.
	fixture.call("transport.play");
	fixture.call("transport.locate", {{"position", 48000 * 9}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.view().start >= 9.0; }));
	CHECK(fixture.display.view().start < 10.0);

	// Stationary: the cursor stays in the middle.
	fixture.display.setAutoScrollMode(ui::AutoScrollMode::Stationary);
	fixture.call("transport.locate", {{"position", 48000 * 30}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.view().start >= 28.0; }));
	CHECK(fixture.display.cursor() - fixture.display.view().start == Approx(2.0).margin(0.2));

	// Suspended while editing: a click in the event display during playback stops it until playback stops.
	fixture.display.setSuspendAutoScrollWhenEditing(true);
	fixture.automation.click(std::nullopt, fixture.lanesAt(100, 10), ui::MouseButton::Left, 1, {});
	CHECK(fixture.display.autoScrollSuspended());
	const double suspended = fixture.display.view().start;
	fixture.call("transport.locate", {{"position", 48000 * 50}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.cursor() >= 50.0; }));
	CHECK(fixture.display.view().start == suspended);
	fixture.call("transport.stop");
	REQUIRE(fixture.waitUntil([&fixture] { return !fixture.display.autoScrollSuspended(); }));

	// Off: the view stays.
	fixture.display.setAutoScroll(false);
	fixture.call("transport.play");
	fixture.call("transport.locate", {{"position", 48000 * 100}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.cursor() >= 100.0; }));
	CHECK(fixture.display.view().start < 100.0);
	fixture.call("transport.stop");
	fixture.call("audio.stop");
}

TEST_CASE("horizontal zoom presets are user settings for every project", "[unit]")
{
	Fixture fixture;
	fixture.display.zoomTo(0.0, 4.0);
	fixture.display.addZoomPreset("Detail");
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.zoomPresets().size() == 1; }));
	CHECK(fixture.call("settings.get", {{"key", "ui.zoomPresets"}}).at("value") ==
		Json::array({{{"name", "Detail"}, {"seconds", 4.0}}}));

	fixture.display.zoomOut();
	fixture.display.scrollTo(7.0);
	CHECK(fixture.display.applyZoomPreset("Detail"));
	CHECK(fixture.display.visibleLength() == Approx(4.0));
	CHECK(fixture.display.view().start == Approx(7.0)); // keeps the left edge
	CHECK(!fixture.display.applyZoomPreset("Nothing"));

	// Presets set from elsewhere, e.g. through MCP, apply as well.
	fixture.call("settings.set",
		{{"key", "ui.zoomPresets"},
			{"value",
				Json::array({{{"name", "Detail"}, {"seconds", 4.0}}, {{"name", "Overview"}, {"seconds", 120.0}}})}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.zoomPresets().size() == 2; }));
	CHECK(fixture.display.applyZoomPreset("Overview"));
	CHECK(fixture.display.visibleLength() == Approx(120.0));

	// The display shows each change at once, and then the settings echo of each: the rename's shows two presets
	// again until the removal's arrives. The engine has the removal once its echo is on its way (#893).
	fixture.display.renameZoomPreset("Overview", "Song");
	fixture.display.removeZoomPreset("Detail");
	const Json song = Json::array({{{"name", "Song"}, {"seconds", 120.0}}});
	REQUIRE(fixture.waitUntil(
		[&fixture, &song] { return fixture.call("settings.get", {{"key", "ui.zoomPresets"}}).at("value") == song; }));
	CHECK(fixture.display.zoomPresets() == song);
}

TEST_CASE("the cross-hair cursor follows the mouse over the event lanes", "[unit]")
{
	Fixture fixture;
	fixture.addEvents();
	fixture.automation.move(std::nullopt, fixture.lanesAt(321, 45));
	fixture.step();
	Rml::Element& lanes = fixture.element("event-lanes.events");
	Rml::Element& vertical = fixture.element(".cross-hair-vertical");
	Rml::Element& horizontal = fixture.element(".cross-hair-horizontal");
	CHECK(vertical.IsVisible());
	CHECK(vertical.GetAbsoluteLeft() - lanes.GetAbsoluteLeft() == Approx(321.0).margin(0.5));
	CHECK(horizontal.GetAbsoluteTop() - lanes.GetAbsoluteTop() == Approx(45.0).margin(0.5));

	// Gone outside the lanes, and when switched off.
	fixture.automation.move(std::nullopt, fixture.ruler(10));
	fixture.step();
	CHECK(!vertical.IsVisible());
	fixture.display.setCrossHair(false);
	fixture.automation.move(std::nullopt, fixture.lanesAt(321, 45));
	fixture.step();
	CHECK(!vertical.IsVisible());
}

TEST_CASE("an event display opens with the event display preferences stored before it", "[unit]")
{
	// #1313: a user who turned names off sees none at the next start. A second display opens in the same document
	// after the preferences changed.
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "take.wav";
	test::Audio audio;
	audio.channels = 1;
	for (int frame = 0; frame < 48000; ++frame)
		audio.samples.push_back(0.5F * static_cast<float>(std::sin(frame / 50.0)));
	test::writeWav(file, audio);
	Fixture fixture;
	const Json track = fixture.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json media = fixture.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = fixture.call("clip.add", {{"media", media.at("id")}}).at("clip");
	fixture.call(
		"audioEvent.add", {{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 48000}, {"length", 48000}});
	const Json midi = fixture.call("track.add", {{"type", "midi"}}).at("track");
	const Json part =
		fixture.call("midiPart.add", {{"track", midi.at("id")}, {"position", 0}, {"length", 4 * g_quarter}})
			.at("part")
			.at("id");
	fixture.call("note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}}}}});
	fixture.call("settings.set",
		{{"values",
			{{"ui.showEventNames", false}, {"ui.partDataMode", "off"}, {"ui.eventOpacity", 40},
				{"ui.waveformBrightness", 80}}}});
	// The change is announced before the second display opens: it reads what's stored.
	REQUIRE(fixture.waitUntil([&fixture]
		{ return fixture.element("event-lanes.events").GetAttribute<double>("body-opacity", 1.0) == Approx(0.4); }));
	for (int i = 0; i < 5; ++i)
		fixture.step();

	Rml::Element* root = fixture.document.AppendChild(fixture.document.CreateElement("div"));
	root->SetClass("event-display", true);
	root->SetAttribute("style", "position: absolute; left: 0; top: 0; right: 0; bottom: 0;");
	const ui::EventDisplay opened{fixture.engine, fixture.binding, fixture.reads, fixture.strings, *root};
	const auto* lanes = dynamic_cast<ui::EventLanes*>(root->QuerySelector("event-lanes.events"));
	const auto* names = dynamic_cast<ui::EventNames*>(root->QuerySelector(".event-area event-names"));
	const auto* contents = dynamic_cast<ui::PartContents*>(root->QuerySelector(".event-area part-contents"));
	REQUIRE(lanes != nullptr);
	REQUIRE(names != nullptr);
	REQUIRE(contents != nullptr);
	const auto wave = [root] { return dynamic_cast<ui::Waveform*>(root->QuerySelector(".waveforms waveform")); };
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return lanes->lanes().size() == 2 && !lanes->lanes()[1].events.empty() &&
				lanes->GetAttribute<double>("body-opacity", 1.0) == Approx(0.4) && wave() != nullptr &&
				wave()->GetAttribute<double>("brightness", 0.0) == Approx(0.8);
		}));
	// Lanes 40 dp high would show both names and notes with the defaults.
	REQUIRE(names->lanes().size() == 2);
	REQUIRE(contents->lanes().size() == 2);
	CHECK(names->lanes()[0].names.empty());
	CHECK(names->lanes()[1].names.empty());
	CHECK(contents->lanes()[1].parts.empty());

	fixture.call("settings.set",
		{{"values",
			{{"ui.showEventNames", true}, {"ui.partDataMode", "lines"}, {"ui.eventOpacity", 100},
				{"ui.waveformBrightness", 50}}}});
	REQUIRE(fixture.waitUntil([&] { return names->lanes()[1].names.size() == 1; }));
}

TEST_CASE("events show their names and MIDI parts their notes and controllers, as the preferences say", "[unit]")
{
	// Show Event Names, Smallest Track Height to Show Name and to Show Data, Part Data Mode and Show Controllers
	// (reference manual pp. 1603-1604, 1607; #1313).
	Fixture fixture;
	fixture.addEvents();
	const Json project = fixture.call("project.get");
	const Json part = project.at("midiParts").at(0).at("id");
	const auto midi = project.at("tracks").at(1).at("id").get<uint64_t>();
	const std::string clip = project.at("clips").at(0).at("name").get<std::string>();
	CHECK(!clip.empty());
	fixture.call("event.set", {{"events", {part}}, {"name", "Keys"}});
	fixture.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}}}});
	fixture.call("controller.add",
		{{"part", part}, {"controllers", {{{"position", g_quarter}, {"type", "pitchBend"}, {"value", 0.75}}}}});
	auto* names = dynamic_cast<ui::EventNames*>(&fixture.element(".event-area event-names"));
	auto* contents = dynamic_cast<ui::PartContents*>(&fixture.element(".event-area part-contents"));
	REQUIRE(names != nullptr);
	REQUIRE(contents != nullptr);
	const auto shown = [&]
	{
		return names->lanes().size() == 2 && names->lanes()[1].names.size() == 1 &&
			names->lanes()[1].names[0].text == "Keys" && contents->lanes().size() == 2 &&
			contents->lanes()[1].parts.size() == 1 && contents->lanes()[1].parts[0].notes.size() == 2 &&
			contents->lanes()[1].parts[0].controllers.size() == 1;
	};
	REQUIRE(fixture.waitUntil(shown));

	// An audio event shows its clip's name, a part its own; both where they are, on lanes as high as the events'.
	REQUIRE(names->lanes()[0].names.size() == 1);
	CHECK(names->lanes()[0].names[0].text == clip);
	CHECK(names->lanes()[0].names[0].start == Approx(2.0));
	CHECK(names->lanes()[0].names[0].length == Approx(0.5));
	CHECK(names->lanes()[1].names[0].start == Approx(1.0));
	CHECK(names->lanes()[1].names[0].length == Approx(2.0));
	CHECK(names->lanes()[0].height == Approx(ui::g_trackHeight));
	CHECK(contents->lanes()[1].height == Approx(ui::g_trackHeight));
	// The part's notes and controllers in seconds: a quarter is half a second at 120 BPM.
	CHECK(contents->lanes()[0].parts.empty());
	const ui::PartContents::Part& held = contents->lanes()[1].parts[0];
	CHECK(held.start == Approx(1.0));
	CHECK(held.length == Approx(2.0));
	CHECK(held.notes[0].start == Approx(1.0));
	CHECK(held.notes[0].length == Approx(0.5));
	CHECK(held.notes[0].pitch == 60);
	CHECK(held.notes[0].ticks == 2 * g_quarter);
	CHECK(held.notes[0].lengthTicks == g_quarter);
	CHECK(held.notes[1].start == Approx(1.5));
	CHECK(held.notes[1].pitch == 64);
	CHECK(held.notes[1].ticks == 3 * g_quarter);
	CHECK(held.notes[1].lengthTicks == g_quarter);
	CHECK(held.controllers[0].position == Approx(1.5));
	CHECK(held.controllers[0].value == Approx(0.75));
	// Notation reads the part's key and time signature for its spelling and beams (#2782).
	CHECK(held.keySignature == 0);
	CHECK(held.beats == 4);
	CHECK(held.beatType == 4);

	// Lanes lower than the smallest heights show no names, then no data; a higher track shows them again.
	fixture.call("settings.set", {{"key", "ui.smallestTrackHeightForName"}, {"value", 41}});
	REQUIRE(fixture.waitUntil([&] { return names->lanes()[1].names.empty(); }));
	CHECK(names->lanes()[0].names.empty());
	CHECK(contents->lanes()[1].parts.size() == 1);
	fixture.call("settings.set", {{"key", "ui.smallestTrackHeightForData"}, {"value", 41}});
	REQUIRE(fixture.waitUntil([&] { return contents->lanes()[1].parts.empty(); }));
	fixture.display.setTrackHeights({midi}, 60.0);
	REQUIRE(fixture.waitUntil(shown));
	CHECK(names->lanes()[0].names.empty()); // the audio track is still 40 dp high

	// Without Show Event Names no names, without Show Controllers no controllers, with Part Data Mode Off no data.
	fixture.call("settings.set", {{"values", {{"ui.showEventNames", false}, {"ui.showControllers", false}}}});
	REQUIRE(fixture.waitUntil([&] { return names->lanes()[1].names.empty(); }));
	REQUIRE(contents->lanes()[1].parts.size() == 1);
	CHECK(contents->lanes()[1].parts[0].controllers.empty());
	CHECK(contents->lanes()[1].parts[0].notes.size() == 2);
	fixture.call("settings.set", {{"key", "ui.partDataMode"}, {"value", "off"}});
	REQUIRE(fixture.waitUntil([&] { return contents->lanes()[1].parts.empty(); }));
	// Scores mode shows the part's notes as notation on a staff, with its controllers if Show Controllers is on.
	fixture.call("settings.set", {{"values", {{"ui.partDataMode", "scores"}, {"ui.showControllers", true}}}});
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return contents->lanes()[1].parts.size() == 1 && contents->lanes()[1].parts[0].scores &&
				contents->lanes()[1].parts[0].notes.size() == 2 &&
				contents->lanes()[1].parts[0].controllers.size() == 1;
		}));
	CHECK(!contents->lanes()[1].parts[0].drums);

	// The others reach the canvases' attributes and a state of the event display for the style sheets.
	fixture.call("settings.set",
		{{"values",
			{{"ui.eventOpacity", 40}, {"ui.noteBrightness", 80}, {"ui.hideTruncatedEventNames", true},
				{"ui.highlightSelectedEventBorders", true}}}});
	Rml::Element& lanes = fixture.element("event-lanes.events");
	REQUIRE(fixture.waitUntil([&] { return lanes.GetAttribute<double>("body-opacity", 1.0) == Approx(0.4); }));
	for (const char* overlay : {"event-lanes.selected-events", "event-lanes.muted-events", "event-lanes.folder-data"})
	{
		INFO(overlay);
		CHECK(fixture.element(overlay).GetAttribute<double>("body-opacity", 1.0) == Approx(0.4));
	}
	CHECK(contents->GetAttribute<double>("brightness", 0.0) == Approx(0.8));
	CHECK(names->HasAttribute("hide-truncated"));
	CHECK(fixture.element("#display").IsClassSet("highlight-selected-borders"));

	// Back to the defaults, which a newly opened event display starts with.
	fixture.call("settings.set",
		{{"values",
			{{"ui.showEventNames", true}, {"ui.showControllers", true}, {"ui.partDataMode", "lines"},
				{"ui.smallestTrackHeightForName", 28}, {"ui.smallestTrackHeightForData", 20}, {"ui.eventOpacity", 100},
				{"ui.noteBrightness", 50}, {"ui.hideTruncatedEventNames", false},
				{"ui.highlightSelectedEventBorders", false}}}});
	REQUIRE(fixture.waitUntil([&] { return !fixture.element("#display").IsClassSet("highlight-selected-borders"); }));
	CHECK(!names->HasAttribute("hide-truncated"));
	CHECK(lanes.GetAttribute<double>("body-opacity", 0.0) == Approx(1.0));
}

TEST_CASE("an audio event with a name of its own shows it, with Append Clip Name its clip's after it", "[unit]")
{
	// Append Clip Name to Event Name (reference manual p. 1604, #1313).
	Fixture fixture;
	fixture.addEvents();
	const Json project = fixture.call("project.get");
	const Json event = project.at("audioEvents").at(0).at("id");
	const std::string clip = project.at("clips").at(0).at("name").get<std::string>();
	auto* names = dynamic_cast<ui::EventNames*>(&fixture.element(".event-area event-names"));
	REQUIRE(names != nullptr);
	const auto shows = [names](const std::string& text)
	{
		return names->lanes().size() == 2 && names->lanes()[0].names.size() == 1 &&
			names->lanes()[0].names[0].text == text;
	};
	REQUIRE(fixture.waitUntil([&] { return shows(clip); }));
	fixture.call("event.set", {{"events", {event}}, {"name", "Lead"}});
	REQUIRE(fixture.waitUntil([&] { return shows("Lead"); }));
	fixture.call("settings.set", {{"key", "ui.appendClipName"}, {"value", true}});
	REQUIRE(fixture.waitUntil([&] { return shows("Lead (" + clip + ")"); }));
	// Without a name of its own it shows its clip's, once.
	fixture.call("event.set", {{"events", {event}}, {"name", ""}});
	REQUIRE(fixture.waitUntil([&] { return shows(clip); }));
	fixture.call("settings.set", {{"key", "ui.appendClipName"}, {"value", false}});
}

TEST_CASE("a MIDI part on a track with a drum map shows drum symbols while drum maps open the drum editor", "[unit]")
{
	// Use Drum Editor when Drum Map is assigned overrides Part Data Mode for such tracks (reference manual pp. 1603,
	// 1607); Controller Brightness reaches the part contents (#1313).
	Fixture fixture;
	fixture.addEvents();
	const Json project = fixture.call("project.get");
	const Json part = project.at("midiParts").at(0).at("id");
	const Json midi = project.at("tracks").at(1).at("id");
	fixture.call("note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 36}, {"velocity", 0.5}}}}});
	auto* contents = dynamic_cast<ui::PartContents*>(&fixture.element(".event-area part-contents"));
	REQUIRE(contents != nullptr);
	const auto drums = [contents](bool on)
	{
		return contents->lanes().size() == 2 && contents->lanes()[1].parts.size() == 1 &&
			contents->lanes()[1].parts[0].notes.size() == 1 && contents->lanes()[1].parts[0].drums == on;
	};
	REQUIRE(fixture.waitUntil([&] { return drums(false); }));

	const Json map = project.at("drumMaps").at(0).at("id");
	fixture.call("track.set", {{"track", midi}, {"drumMap", map}});
	REQUIRE(fixture.waitUntil([&] { return drums(true); }));
	// Its rows are the drum map's order, as the drum editor has them: the GM map's from pitch 0 at the top, so a
	// higher pitch is lower down, and a reversed order the other way round.
	const auto row = [contents]
	{
		const ui::PartContents::Part& held = contents->lanes()[1].parts[0];
		return held.row(held.notes[0]);
	};
	CHECK(row() == 127 - 36);
	Json reversed = Json::array();
	for (int pitch = 127; pitch >= 0; --pitch)
		reversed.push_back(pitch);
	fixture.call("drumMap.set", {{"map", map}, {"order", reversed}});
	REQUIRE(fixture.waitUntil([&] { return drums(true) && row() == 36; }));
	// Part Data Mode doesn't apply to it: Off leaves its drum symbols (the brightness shows the change arrived).
	fixture.call("settings.set", {{"values", {{"ui.partDataMode", "off"}, {"ui.noteBrightness", 80}}}});
	REQUIRE(fixture.waitUntil([&] { return contents->GetAttribute<double>("brightness", 0.0) == Approx(0.8); }));
	CHECK(drums(true));
	// Without Use Drum Editor it follows Part Data Mode like any other part, Scores included.
	fixture.call("settings.set", {{"key", "editing.useDrumEditor"}, {"value", false}});
	REQUIRE(fixture.waitUntil([&] { return contents->lanes().size() == 2 && contents->lanes()[1].parts.empty(); }));
	fixture.call("settings.set", {{"key", "ui.partDataMode"}, {"value", "scores"}});
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return contents->lanes().size() == 2 && contents->lanes()[1].parts.size() == 1 &&
				contents->lanes()[1].parts[0].scores && !contents->lanes()[1].parts[0].drums;
		}));
	// Its notation follows the map's score settings (p. 1237, #1838).
	using Notation = ui::PartContents::DrumNotation;
	const auto kick = [contents]() -> const Notation*
	{
		const std::vector<ui::PartContents::Part>& parts = contents->lanes()[1].parts;
		return parts.size() == 1 && !parts[0].notes.empty() ? parts[0].drum(parts[0].notes[0]) : nullptr;
	};
	REQUIRE(kick() != nullptr);
	CHECK(kick()->shown);
	CHECK(kick()->displayNote == 65);
	CHECK(kick()->voice == 1);
	fixture.call("drumMap.set",
		{{"map", map},
			{"sounds",
				{{{"pitch", 36}, {"displayNote", 60}, {"notehead", "rectangular"}, {"voice", "up2"},
					{"technique", "mute"}}}}});
	REQUIRE(fixture.waitUntil([&] { return kick() != nullptr && kick()->displayNote == 60; }));
	CHECK(kick()->notehead == ui::PartContents::Notehead::Rectangular);
	CHECK(kick()->voice == 2);
	CHECK(kick()->mark == ui::PartContents::TechniqueMark::Closed);
	fixture.call("drumMap.set", {{"map", map}, {"sounds", {{{"pitch", 36}, {"instrumentType", "none"}}}}});
	REQUIRE(fixture.waitUntil([&] { return kick() != nullptr && !kick()->shown; }));
	fixture.call("settings.set", {{"key", "ui.partDataMode"}, {"value", "lines"}});
	REQUIRE(fixture.waitUntil([&] { return drums(false); }));

	fixture.call("settings.set", {{"key", "ui.controllerBrightness"}, {"value", 70}});
	REQUIRE(
		fixture.waitUntil([&] { return contents->GetAttribute<double>("controller-brightness", 0.0) == Approx(0.7); }));
}

TEST_CASE("the ruler shows the chosen time format", "[unit]")
{
	Fixture fixture;
	CHECK(fixture.display.rulerFormat() == ui::TimeFormat::BarsBeats);
	fixture.display.setRulerFormat(ui::TimeFormat::Timecode);
	CHECK(fixture.display.rulerFormat() == ui::TimeFormat::Timecode);
	CHECK(fixture.element("ruler").GetAttribute<std::string>("format", "") == "timecode");

	// It follows the project's time format when that changes (#78), and keeps its own pick until then.
	fixture.call("project.set", {{"timeFormat", "seconds"}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.rulerFormat() == ui::TimeFormat::Seconds; }));
	CHECK(fixture.element("ruler").GetAttribute<std::string>("format", "") == "seconds");
	fixture.display.setRulerFormat(ui::TimeFormat::Samples);
	fixture.call("project.set", {{"length", 120.0}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.projectLength() == Approx(120.0); }));
	CHECK(fixture.display.rulerFormat() == ui::TimeFormat::Samples);
	// The ruler's format is the snap settings' (#413), so the project keeps it.
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.call("snap.get").at("format") == "samples"; }));

	// A project opens with the ruler format it was saved with, whatever its project setup's time format.
	const test::TempDir dir;
	const std::string file = (dir.path() / "ruler.dawproject").string();
	fixture.call("project.set", {{"timeFormat", "timecode"}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.rulerFormat() == ui::TimeFormat::Timecode; }));
	fixture.display.setRulerFormat(ui::TimeFormat::Seconds);
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.call("snap.get").at("format") == "seconds"; }));
	fixture.call("project.save", {{"path", file}});
	fixture.call("project.new");
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.rulerFormat() == ui::TimeFormat::BarsBeats; }));
	fixture.call("project.load", {{"path", file}});
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.display.rulerFormat() == ui::TimeFormat::Seconds; }));
	for (int i = 0; i < 10; ++i)
		fixture.step();
	CHECK(fixture.display.rulerFormat() == ui::TimeFormat::Seconds);
	CHECK(fixture.call("snap.get").at("format") == "seconds");
	CHECK(fixture.call("project.get").at("timeFormat") == "timecode");

	// Folding a folder track or another folder data mode shows the project again; the ruler keeps the snap
	// settings' format, which snap.set changed after the last project.get.
	fixture.display.setRulerFormat(ui::TimeFormat::Samples);
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.call("snap.get").at("format") == "samples"; }));
	fixture.step();
	fixture.display.setHiddenTracks({1});
	fixture.step();
	CHECK(fixture.display.rulerFormat() == ui::TimeFormat::Samples);
	CHECK(fixture.display.snap().format == engine::GridFormat::Samples);
	fixture.call("settings.set", {{"key", "ui.folderData"}, {"value", "hideWhenExpanded"}});
	for (int i = 0; i < 10; ++i)
		fixture.step();
	CHECK(fixture.display.rulerFormat() == ui::TimeFormat::Samples);
	CHECK(fixture.display.snap().format == engine::GridFormat::Samples);
	fixture.call("settings.set", {{"key", "ui.folderData"}, {"value", "always"}});
}

TEST_CASE("the event display's actions are commands by name, for key commands", "[unit]")
{
	Fixture fixture;
	const std::map<std::string, std::function<void()>>& actions = fixture.display.actions();
	for (const char* id : {"zoom.in", "zoom.out", "zoom.inVertically", "zoom.outVertically", "zoom.full", "zoom.undo",
			 "zoom.redo", "view.autoScroll"})
		CHECK(actions.count(id) == 1);
	actions.at("zoom.in")();
	CHECK(fixture.display.view().scale == Approx(0.005));
	actions.at("zoom.undo")();
	CHECK(fixture.display.view().scale == Approx(0.01));
	actions.at("view.autoScroll")();
	CHECK(fixture.display.autoScroll());
	fixture.step();
	CHECK(fixture.element("event-lanes.events").GetAttribute<double>("scale", 0.0) == Approx(0.01));
}

TEST_CASE("dragged events show their names and part contents where the drag moves them", "[unit]")
{
	Fixture fixture;
	fixture.addEvents();
	const Json project = fixture.call("project.get");
	const uint64_t audioId = project.at("audioEvents").at(0).at("id").get<uint64_t>();
	const uint64_t partId = project.at("midiParts").at(0).at("id").get<uint64_t>();
	fixture.call("event.set", {{"events", {audioId}}, {"name", "Lead"}});
	fixture.call("event.set", {{"events", {partId}}, {"name", "Keys"}});
	fixture.call("note.add",
		{{"part", partId}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}}}}});
	auto* names = dynamic_cast<ui::EventNames*>(&fixture.element(".event-area event-names"));
	auto* contents = dynamic_cast<ui::PartContents*>(&fixture.element(".event-area part-contents"));
	REQUIRE(names != nullptr);
	REQUIRE(contents != nullptr);
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return names->lanes().size() == 2 && names->lanes()[0].names.size() == 1 &&
				names->lanes()[0].names[0].text == "Lead" && names->lanes()[1].names.size() == 1 &&
				names->lanes()[1].names[0].text == "Keys" && contents->lanes().size() == 2 &&
				contents->lanes()[1].parts.size() == 1 && contents->lanes()[1].parts[0].notes.size() == 1;
		}));
	fixture.display.select({audioId, partId});
	fixture.step();
	Rml::Context& context = fixture.window.context();
	Rml::Element* lanes = &fixture.element("event-lanes.events");
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	const auto move = [&](double x, double y)
	{
		context.ProcessMouseMove(static_cast<int>(std::lround(lanes->GetAbsoluteLeft() + x)),
			static_cast<int>(std::lround(lanes->GetAbsoluteTop() + y)), 0);
	};
	clock->advance(1.0);
	move(210, 20); // the audio event, 2 to 2.5 seconds
	context.ProcessMouseButtonDown(0, 0);
	clock->advance(1.0);
	move(310, 20); // a second later
	fixture.step();
	// During the drag the names and contents follow the overlay; they do not stay where they were.
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return names->lanes().size() == 2 && names->lanes()[0].names.size() == 1 &&
				std::abs(names->lanes()[0].names[0].start - 3.0) < 1e-6 && names->lanes()[0].names[0].text == "Lead" &&
				names->lanes()[1].names.size() == 1 && std::abs(names->lanes()[1].names[0].start - 2.0) < 1e-6 &&
				names->lanes()[1].names[0].text == "Keys" && contents->lanes().size() == 2 &&
				contents->lanes()[1].parts.size() == 1 && std::abs(contents->lanes()[1].parts[0].start - 2.0) < 1e-6 &&
				!contents->lanes()[1].parts[0].notes.empty() &&
				std::abs(contents->lanes()[1].parts[0].notes[0].start - 2.0) < 1e-6 &&
				contents->lanes()[1].parts[0].notes[0].ticks == 4 * g_quarter;
		}));
	context.ProcessMouseButtonUp(0, 0);
	fixture.step();
}

TEST_CASE("muted events keep their names and notes in the theme's muted layer", "[unit]")
{
	Fixture fixture;
	fixture.addEvents();
	const Json project = fixture.call("project.get");
	const uint64_t audioId = project.at("audioEvents").at(0).at("id").get<uint64_t>();
	const uint64_t partId = project.at("midiParts").at(0).at("id").get<uint64_t>();
	fixture.call("event.set", {{"events", {audioId}}, {"name", "Lead"}});
	fixture.call("event.set", {{"events", {partId}}, {"name", "Keys"}});
	fixture.call("note.add",
		{{"part", partId}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}}}}});
	auto* names = dynamic_cast<ui::EventNames*>(&fixture.element(".event-area event-names"));
	auto* mutedNames = dynamic_cast<ui::EventNames*>(&fixture.element(".event-area event-names.muted-events"));
	auto* contents = dynamic_cast<ui::PartContents*>(&fixture.element(".event-area part-contents"));
	auto* mutedContents = dynamic_cast<ui::PartContents*>(&fixture.element(".event-area part-contents.muted-events"));
	REQUIRE(names != nullptr);
	REQUIRE(mutedNames != nullptr);
	REQUIRE(contents != nullptr);
	REQUIRE(mutedContents != nullptr);
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return names->lanes().size() == 2 && names->lanes()[0].names.size() == 1 && contents->lanes().size() == 2 &&
				contents->lanes()[1].parts.size() == 1;
		}));
	fixture.call("event.set", {{"events", {audioId, partId}}, {"mute", true}});
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return mutedNames->lanes().size() == 2 && mutedNames->lanes()[0].names.size() == 1 &&
				mutedNames->lanes()[1].names.size() == 1 && mutedNames->lanes()[0].names[0].text == "Lead" &&
				mutedNames->lanes()[1].names[0].text == "Keys" && mutedContents->lanes().size() == 2 &&
				mutedContents->lanes()[1].parts.size() == 1 && mutedContents->lanes()[1].parts[0].notes.size() == 1;
		}));
	CHECK(names->lanes()[0].names.empty());
	CHECK(names->lanes()[1].names.empty());
	CHECK(contents->lanes()[1].parts.empty());
	// Unmuted events show in the normal layer again.
	fixture.call("event.set", {{"events", {audioId}}, {"mute", false}});
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return names->lanes().size() == 2 && names->lanes()[0].names.size() == 1 &&
				mutedNames->lanes()[0].names.empty();
		}));
}

TEST_CASE("pattern events show the notes of the pattern they play", "[unit]")
{
	Fixture fixture;
	const Json track = fixture.call("track.add", {{"type", "midi"}}).at("track");
	const Json pattern =
		fixture.call("pattern.add", {{"track", track.at("id")}, {"mode", "poly"}, {"length", 4}}).at("pattern");
	fixture.call("pattern.set",
		{{"pattern", pattern.at("id")}, {"lanes", {{{"pitch", 60}, {"steps", {{{"index", 0}}, {{"index", 2}}}}}}}});
	fixture.call("midiPart.add",
		{{"track", track.at("id")}, {"position", 0}, {"length", g_quarter}, {"pattern", pattern.at("id")}});
	auto* contents = dynamic_cast<ui::PartContents*>(&fixture.element(".event-area part-contents"));
	REQUIRE(contents != nullptr);
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return contents->lanes().size() == 1 && contents->lanes()[0].parts.size() == 1 &&
				contents->lanes()[0].parts[0].notes.size() == 2;
		}));
	const ui::PartContents::Part& part = contents->lanes()[0].parts[0];
	CHECK(part.notes[0].start == Approx(0.0));
	CHECK(part.notes[0].pitch == 60);
	CHECK(part.notes[1].start == Approx(0.25));
	CHECK(part.notes[1].pitch == 60);
	// The pattern's notes carry their ticks too, for their note values and beams (#2782).
	CHECK(part.notes[0].lengthTicks > 0);
	CHECK(part.notes[1].ticks > part.notes[0].ticks);
	CHECK(part.notes[1].lengthTicks > 0);
}

TEST_CASE("notation takes the key and time signature from the project and the part", "[unit]")
{
	// #2782: notation spells notes by the project's root key, or the part's when it has one, and beams them by the
	// time signature at the part's start.
	Fixture fixture;
	fixture.addEvents();
	const Json project = fixture.call("project.get");
	const Json part = project.at("midiParts").at(0).at("id");
	fixture.call("note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}}}}});
	auto* contents = dynamic_cast<ui::PartContents*>(&fixture.element(".event-area part-contents"));
	REQUIRE(contents != nullptr);
	const auto partOf = [&]() -> const ui::PartContents::Part& { return contents->lanes()[1].parts[0]; };
	REQUIRE(fixture.waitUntil([&] { return contents->lanes().size() == 2 && contents->lanes()[1].parts.size() == 1; }));
	CHECK(partOf().keySignature == 0);
	CHECK(partOf().beats == 4);
	CHECK(partOf().beatType == 4);

	fixture.call("project.set", {{"rootKey", "F"}});
	REQUIRE(fixture.waitUntil([&] { return partOf().keySignature == -1; }));
	fixture.call("midiPart.set", {{"part", part}, {"rootKey", "G"}});
	REQUIRE(fixture.waitUntil([&] { return partOf().keySignature == 1; }));
	// The project's root key comes back when the part has none of its own.
	fixture.call("project.set", {{"rootKey", "F#"}});
	fixture.call("midiPart.set", {{"part", part}, {"rootKey", ""}});
	REQUIRE(fixture.waitUntil([&] { return partOf().keySignature == 6; }));
	fixture.call("signature.add", {{"bar", 0}, {"numerator", 3}, {"denominator", 4}});
	REQUIRE(fixture.waitUntil([&] { return partOf().beats == 3 && partOf().beatType == 4; }));
}

TEST_CASE("names and part contents show on a track's lanes while they are shown", "[unit]")
{
	Fixture fixture;
	const Json track = fixture.call("track.add", {{"type", "midi"}}).at("track");
	const Json part =
		fixture
			.call("midiPart.add", {{"track", track.at("id")}, {"position", 0}, {"length", 4 * g_quarter}, {"lane", 1}})
			.at("part");
	fixture.call("note.add",
		{{"part", part.at("id")},
			{"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}}}}});
	fixture.call("event.set", {{"events", {part.at("id")}}, {"name", "Keys"}});
	fixture.display.showLanes(track.at("id").get<uint64_t>(), true);
	auto* names = dynamic_cast<ui::EventNames*>(&fixture.element(".event-area event-names"));
	auto* contents = dynamic_cast<ui::PartContents*>(&fixture.element(".event-area part-contents"));
	REQUIRE(names != nullptr);
	REQUIRE(contents != nullptr);
	// The track's own lane, then the take lanes: the part on lane 1 shows on the track lane and its lane.
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return names->lanes().size() == 3 && contents->lanes().size() == 3 && names->lanes()[0].names.size() == 1 &&
				names->lanes()[1].names.empty() && names->lanes()[2].names.size() == 1 &&
				names->lanes()[0].names[0].text == "Keys" && contents->lanes()[0].parts.size() == 1 &&
				contents->lanes()[1].parts.empty() && contents->lanes()[2].parts.size() == 1 &&
				contents->lanes()[2].parts[0].notes.size() == 1;
		}));
	fixture.display.showLanes(track.at("id").get<uint64_t>(), false);
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return names->lanes().size() == 1 && contents->lanes().size() == 1 && names->lanes()[0].names.size() == 1 &&
				contents->lanes()[0].parts.size() == 1;
		}));
}

TEST_CASE("an audio event partly behind another shows its name at the start of each piece of it", "[unit]")
{
	Fixture fixture;
	const Json track = fixture.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json media =
		fixture.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = fixture.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const Json behind =
		fixture
			.call("audioEvent.add",
				{{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 96000}, {"length", 48000}})
			.at("event");
	const Json front =
		fixture
			.call("audioEvent.add",
				{{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 108000}, {"length", 12000}})
			.at("event");
	fixture.call("event.set", {{"events", {behind.at("id")}}, {"name", "Behind"}});
	fixture.call("event.set", {{"events", {front.at("id")}}, {"name", "Front"}});
	auto* names = dynamic_cast<ui::EventNames*>(&fixture.element(".event-area event-names"));
	REQUIRE(names != nullptr);
	REQUIRE(fixture.waitUntil([&] { return names->lanes().size() == 1 && names->lanes()[0].names.size() == 3; }));
	const std::vector<ui::EventNames::Name>& shown = names->lanes()[0].names; // sorted by start
	CHECK(shown[0].start == Approx(2.0));
	CHECK(shown[0].length == Approx(0.25));
	CHECK(shown[0].text == "Behind");
	CHECK(shown[1].start == Approx(2.25));
	CHECK(shown[1].length == Approx(0.25));
	CHECK(shown[1].text == "Front");
	CHECK(shown[2].start == Approx(2.5));
	CHECK(shown[2].length == Approx(0.5));
	CHECK(shown[2].text == "Behind");
}

TEST_CASE("a display keeps an event display preference changed before its settings.get answers", "[unit]")
{
	Fixture fixture;
	fixture.addEvents();
	REQUIRE(fixture.waitUntil(
		[&] { return fixture.binding.waiting("settings.get") == 0 && fixture.binding.waiting("project.get") == 0; }));
	bool sent = false;
	fixture.engine.setCommandRanHook(
		[&](const std::string& command)
		{
			if (command == "settings.get" && !sent)
			{
				sent = true;
				// A newer change reaches the UI before the older answers do.
				fixture.engine.broadcast("settings.changed",
					{{"values", {{"ui.showEventNames", false}, {"ui.partDataMode", "off"}, {"ui.eventOpacity", 40}}}});
			}
		});
	Rml::Element* root = fixture.document.AppendChild(fixture.document.CreateElement("div"));
	root->SetClass("event-display", true);
	root->SetAttribute("style", "position: absolute; left: 0; top: 0; right: 0; bottom: 0;");
	const ui::EventDisplay opened{fixture.engine, fixture.binding, fixture.reads, fixture.strings, *root};
	auto* lanes = dynamic_cast<ui::EventLanes*>(root->QuerySelector("event-lanes.events"));
	auto* names = dynamic_cast<ui::EventNames*>(root->QuerySelector(".event-area event-names"));
	auto* contents = dynamic_cast<ui::PartContents*>(root->QuerySelector(".event-area part-contents"));
	REQUIRE(lanes != nullptr);
	REQUIRE(names != nullptr);
	REQUIRE(contents != nullptr);
	REQUIRE(fixture.waitUntil(
		[&]
		{
			return lanes->lanes().size() == 2 && !lanes->lanes()[1].events.empty() &&
				lanes->GetAttribute<double>("body-opacity", 1.0) == Approx(0.4);
		}));
	for (int i = 0; i < 5; ++i)
		fixture.step();
	CHECK(lanes->GetAttribute<double>("body-opacity", 1.0) == Approx(0.4));
	REQUIRE(names->lanes().size() == 2);
	CHECK(names->lanes()[0].names.empty());
	CHECK(names->lanes()[1].names.empty());
	REQUIRE(contents->lanes().size() == 2);
	CHECK(contents->lanes()[1].parts.empty());
	fixture.engine.setCommandRanHook({});
}
