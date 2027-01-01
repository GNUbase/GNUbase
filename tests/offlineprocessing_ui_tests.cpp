// SPDX-License-Identifier: GPL-3.0-or-later
// The offline processing window (#141, docs/features/offline-processing.md) in the app's UI, driven with
// ui::Automation as MCP's UI tools drive it, and the dialogs of the processes that change the length.
// tests/offlineprocessing_tests.cpp checks the commands themselves.
#include "testutils/heldjob.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"
#include "uiapp.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int g_frames = 9600;

	// The process list's item at index.
	std::string row(size_t index)
	{
		return "#offline-list listitem:nth-child(" + std::to_string(index + 1) + ")";
	}

	struct Fixture
	{
		Fixture() : display(app.appUi().showProject())
		{
			track =
				app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
			clip = addClip("take");
			event = addEvent(clip, 0);
		}

		uint64_t addClip(const std::string& name)
		{
			test::Audio ramp;
			for (int frame = 0; frame < g_frames; ++frame)
				ramp.samples.push_back(static_cast<float>(frame) / 20000.0F);
			const std::filesystem::path file = dir.path() / (name + ".wav");
			test::writeWav(file, ramp);
			const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media");
			return app.call("clip.add", {{"media", media.at("id")}, {"name", name}})
				.at("clip")
				.at("id")
				.get<uint64_t>();
		}

		uint64_t addEvent(uint64_t of, int64_t position)
		{
			const auto id =
				app.call("audioEvent.add",
					   {{"track", track}, {"clip", of}, {"position", position}, {"offset", 0}, {"length", g_frames}})
					.at("event")
					.at("id")
					.get<uint64_t>();
			REQUIRE(app.waitUntil([&] { return display.audioEventSpans().count(id) != 0; }));
			return id;
		}

		Json item(const std::string& list, uint64_t id)
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at(list))
				if (each.at("id") == id)
					return each;
			FAIL("no item " << id << " in " << list);
		}

		uint64_t clipOf(uint64_t id) { return item("audioEvents", id).at("clip").get<uint64_t>(); }
		Json stack(uint64_t id) { return item("clips", id).at("processes"); }
		std::vector<std::string> types(uint64_t id)
		{
			std::vector<std::string> names;
			for (const Json& process : stack(id))
				names.push_back(process.at("type").get<std::string>());
			return names;
		}

		// Opens the window for the event, with Auto Apply as given.
		void open(bool autoApply = true)
		{
			display.select({event});
			app.keys().run("window.offlineProcessing", Json::object(), app.main(), nullptr);
			REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().offlineProcessingWindow()) != nullptr; }));
			window = app.appUi().offlineProcessingWindow();
			REQUIRE(app.waitUntil([&] { return text("#offline-audio") == "take"; }));
			const Json toggle = elements("#offline-auto-apply.checked");
			if (toggle.empty() == autoApply)
				click("#offline-auto-apply");
		}

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		std::string text(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.empty() ? std::string() : found.at(0).value("text", std::string());
		}

		std::string value(const std::string& selector)
		{
			const Json found = elements(selector);
			if (found.empty())
				return {};
			const Json shown = found.at(0).at("attributes").value("value", Json(std::string()));
			return shown.is_string() ? shown.get<std::string>() : shown.dump();
		}

		double number(const std::string& selector) { return std::stod(value(selector)); }

		bool enabled(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && !found.at(0).at("attributes").contains("disabled");
		}

		bool visible(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && found.at(0).at("visible") == true;
		}

		// The names of the processes listed.
		std::vector<std::string> listed()
		{
			std::vector<std::string> names;
			for (const Json& each : elements("#offline-list .name"))
				names.push_back(each.value("text", std::string()));
			return names;
		}

		void click(const std::string& selector, ui::MouseButton button = ui::MouseButton::Left)
		{
			INFO(selector);
			app.ui().click(window, {selector, 0, std::nullopt}, button, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void key(const std::string& keys)
		{
			app.ui().key(window, keys);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// A point in a display, from 0 to 1 across it left to right and bottom to top.
		ui::Target pointIn(const std::string& selector, double x, double y)
		{
			const Json found = elements(selector);
			REQUIRE(found.size() == 1);
			const Json box = found.at(0).at("box");
			return ui::Target{"", 0,
				ui::Point{
					static_cast<int>(std::lround(box.at("x").get<double>() + (x * box.at("width").get<double>()))),
					static_cast<int>(
						std::lround(box.at("y").get<double>() + ((1.0 - y) * box.at("height").get<double>())))}};
		}

		// Opens a drop-down list, moves the selection that many options down (or up) with the arrow keys, and closes
		// it.
		void choose(const std::string& selector, int steps)
		{
			click(selector);
			for (int i = 0; i < std::abs(steps); ++i)
				key(steps > 0 ? "Down" : "Up");
			click(selector);
		}

		// Steps until no job runs and the queued changes are done.
		void settle()
		{
			for (int quiet = 0; quiet < 5;)
			{
				app.shell().step(std::chrono::milliseconds(10));
				bool running = false;
				const Json jobs = app.call("job.list");
				for (const Json& job : jobs.at("jobs"))
					running = running || job.at("state") == "running";
				quiet = running ? 0 : quiet + 1;
			}
		}

		// The parameters of every command of that name in the engine's command log, in order.
		Json commands(const std::string& name)
		{
			Json found = Json::array();
			const Json log = app.call("engine.commandLog");
			for (const Json& entry : log.at("commands"))
				if (entry.at("command") == name)
					found.push_back(entry.at("parameters"));
			return found;
		}

		// Types into a value field.
		void type(const std::string& selector, const std::string& typed)
		{
			app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
			app.ui().key(window, "Mod+A");
			app.ui().text(window, typed);
			app.ui().key(window, "Enter");
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Adds a process from the menu of Add Process, by its name there.
		void add(const std::string& id)
		{
			click("#offline-add");
			const std::string item = "#offline-add-menu #offline-add-" + id;
			REQUIRE(app.waitUntil([&] { return visible(item); }));
			click(item);
		}

		void menu(const std::string& id, size_t index = 0)
		{
			click(row(index) + " .name", ui::MouseButton::Right);
			REQUIRE(app.waitUntil([&] { return visible("#offline-menu-" + id); }));
			click("#offline-menu-" + id);
		}

		bool waitTypes(uint64_t id, const std::vector<std::string>& expected)
		{
			return app.waitUntil([&] { return types(id) == expected; });
		}

		// Whether the list shows as many processes as the clip has, and that one is selected.
		bool waitSelected(const std::string& name)
		{
			return app.waitUntil([&]
				{ return text("#offline-title") == name && text("#offline-list listitem.selected .name") == name; });
		}

		test::TempDir dir;
		test::UiApp app{{1000, 680}};
		ui::EventDisplay& display;
		std::optional<ui::WindowId> window;
		uint64_t track = 0;
		uint64_t clip = 0;
		uint64_t event = 0;
	};
}

TEST_CASE("the offline processing window adds, changes, bypasses and removes processes", "[ui]")
{
	Fixture f;
	f.open();
	CHECK(f.listed().empty());
	CHECK(!f.enabled("#offline-delete"));

	// With Auto Apply a process is there at once, and its settings change it.
	f.add("gain");
	REQUIRE(f.waitTypes(f.clip, {"gain"}));
	REQUIRE(f.waitSelected("Gain"));
	CHECK(!f.enabled("#offline-apply"));
	f.type("#offline-setting-gain", "-6");
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(0).at("settings").at("gain") == -6.0; }));
	CHECK(f.waitSelected("Gain"));

	f.add("reverse");
	REQUIRE(f.waitTypes(f.clip, {"gain", "reverse"}));
	REQUIRE(f.waitSelected("Reverse"));
	CHECK(!f.enabled("#offline-reset"));
	CHECK(f.listed() == std::vector<std::string>{"Gain", "Reverse"});

	f.click(row(0) + " .bypass");
	REQUIRE(f.app.waitUntil([&] { return !f.elements(row(0) + " .bypass.checked").empty(); }));
	CHECK(f.stack(f.clip).at(0).at("bypass") == true);
	CHECK(f.waitSelected("Reverse")); // the button is no click on the row

	// Reset to the default values.
	f.click(row(0) + " .name");
	REQUIRE(f.waitSelected("Gain"));
	f.click("#offline-reset");
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(0).at("settings").at("gain") == 0.0; }));

	f.click("#offline-delete");
	REQUIRE(f.waitTypes(f.clip, {"reverse"}));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.listed() == std::vector<std::string>{"Gain", "Reverse"}; }));
	f.menu("delete-all");
	REQUIRE(f.waitTypes(f.clip, {}));
	REQUIRE(f.app.waitUntil([&] { return f.listed().empty(); }));

	// The command closes it again.
	f.app.keys().run("window.offlineProcessing", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.app.shell().find(*f.window) == nullptr; }));
}

TEST_CASE("without Auto Apply, settings wait for Apply or Discard", "[ui]")
{
	Fixture f;
	f.open(false);
	f.add("gain");
	REQUIRE(f.app.waitUntil([&] { return f.enabled("#offline-apply"); }));
	f.type("#offline-setting-gain", "-12");
	CHECK(f.types(f.clip).empty());
	f.click("#offline-discard");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#offline-setting-gain").empty(); }));
	CHECK(f.types(f.clip).empty());

	// A process without settings is applied at once (p. 577).
	f.add("reverse");
	REQUIRE(f.waitTypes(f.clip, {"reverse"}));
	REQUIRE(f.waitSelected("Reverse"));

	f.add("gain");
	REQUIRE(f.app.waitUntil([&] { return f.enabled("#offline-apply"); }));
	f.type("#offline-setting-gain", "-12");
	f.click("#offline-apply");
	REQUIRE(f.waitTypes(f.clip, {"reverse", "gain"}));
	CHECK(f.stack(f.clip).at(1).at("settings").at("gain") == -12.0);
	REQUIRE(f.waitSelected("Gain"));
	f.type("#offline-setting-gain", "-3");
	REQUIRE(f.app.waitUntil([&] { return f.enabled("#offline-discard"); }));
	CHECK(f.stack(f.clip).at(1).at("settings").at("gain") == -12.0);
	f.click("#offline-discard");
	REQUIRE(f.app.waitUntil([&] { return !f.enabled("#offline-discard"); }));
	CHECK(f.number("#offline-setting-gain") == Approx(-12.0));
}

TEST_CASE("the offline processing window copies processes to other audio and reorders them by dragging", "[ui]")
{
	Fixture f;
	const uint64_t other = f.addClip("other");
	const uint64_t second = f.addEvent(other, 48000);
	f.app.call("clip.addProcess", {{"clip", f.clip}, {"type", "gain"}, {"settings", {{"gain", -6}}}});
	REQUIRE(f.waitTypes(f.clip, {"gain"}));
	f.app.call("clip.addProcess", {{"clip", f.clip}, {"type", "silence"}, {"start", 100}, {"end", 200}});
	REQUIRE(f.waitTypes(f.clip, {"gain", "silence"}));
	f.open();
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 2; }));
	// Only the process of a part of the event is marked as one.
	CHECK(f.elements(row(0) + " .range svg").empty());
	CHECK(!f.elements(row(1) + " .range svg").empty());

	f.app.ui().drag(f.window, {row(1) + " .name", 0, std::nullopt}, {row(0) + " .name", 0, std::nullopt});
	REQUIRE(f.waitTypes(f.clip, {"silence", "gain"}));
	REQUIRE(f.app.waitUntil([&] { return f.listed() == std::vector<std::string>{"Silence", "Gain"}; }));

	f.click(row(1) + " .name");
	REQUIRE(f.waitSelected("Gain"));
	f.key("Mod+C");
	f.display.select({second});
	REQUIRE(f.app.waitUntil([&] { return f.text("#offline-audio") == "other" && f.listed().empty(); }));
	f.click("#offline-list");
	f.key("Mod+V");
	REQUIRE(f.waitTypes(other, {"gain"}));
	CHECK(f.stack(other).at(0).at("settings").at("gain") == -6.0);

	// Several events: the processes by name, with how many there are of each (p. 581), change together.
	f.display.select({f.event, second});
	REQUIRE(f.app.waitUntil([&] { return f.listed() == std::vector<std::string>{"Gain", "Silence"}; }));
	CHECK(f.text(row(0) + " .count") == "2");
	CHECK(f.text(row(1) + " .count") == "1");
	f.click(row(0) + " .name");
	REQUIRE(f.waitSelected("Gain"));
	f.type("#offline-setting-gain", "-20");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.stack(f.clip).at(1).at("settings").at("gain") == -20.0 &&
				f.stack(other).at(0).at("settings").at("gain") == -20.0;
		}));
	f.key("Mod+A");
	f.click("#offline-list");
	f.menu("permanent");
	REQUIRE(f.app.waitUntil([&] { return f.types(f.clip).empty() && f.types(other).empty(); }));
	CHECK(f.item("clips", f.clip).at("sourceMedia") == 0);

	f.display.select({});
	REQUIRE(f.app.waitUntil([&] { return !f.enabled("#offline-add"); }));
	CHECK_THAT(f.text("#offline-audio"), ContainsSubstring("No audio selected"));
}

TEST_CASE("copied processes are forgotten when another project opens", "[ui]")
{
	Fixture f;
	f.app.call("clip.addProcess", {{"clip", f.clip}, {"type", "gain"}, {"settings", {{"gain", -6}}}});
	REQUIRE(f.waitTypes(f.clip, {"gain"}));
	f.open();
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 1; }));
	f.click(row(0) + " .name");
	f.key("Mod+C");

	f.app.call("project.new");
	REQUIRE(f.app.waitUntil([&] { return f.display.project().value("tracks", Json::array()).empty(); }));
	f.track = f.app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	f.addClip("other");
	const uint64_t fresh = f.addClip("fresh");
	const uint64_t freshEvent = f.addEvent(fresh, 0);
	f.display.select({freshEvent});
	REQUIRE(f.app.waitUntil([&] { return f.text("#offline-audio") == "fresh"; }));
	f.click("#offline-list");
	f.key("Mod+V");
	// Adding another process runs after anything Paste queued, and only the new one is there.
	f.add("reverse");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const std::vector<std::string> names = f.types(fresh);
			return std::find(names.begin(), names.end(), "reverse") != names.end();
		}));
	CHECK(f.types(fresh) == std::vector<std::string>{"reverse"});
}

TEST_CASE("the offline processing window asks once about shared copies", "[ui]")
{
	Fixture f;
	const uint64_t copy = f.addEvent(f.clip, 48000);
	f.open();
	f.add("gain");
	REQUIRE(f.app.waitUntil([&] { return f.visible("#offline-question"); }));
	f.click("#offline-cancel");
	REQUIRE(f.app.waitUntil([&] { return !f.visible("#offline-question"); }));
	CHECK(f.types(f.clip).empty());

	f.add("gain");
	REQUIRE(f.app.waitUntil([&] { return f.visible("#offline-question"); }));
	f.click("#offline-new-version");
	REQUIRE(f.app.waitUntil([&] { return f.clipOf(f.event) != f.clip; }));
	const uint64_t version = f.clipOf(f.event);
	REQUIRE(f.waitTypes(version, {"gain"}));
	CHECK(f.clipOf(copy) == f.clip);
	CHECK(f.types(f.clip).empty());
	REQUIRE(f.waitSelected("Gain"));
	f.type("#offline-setting-gain", "-6");
	REQUIRE(f.app.waitUntil([&] { return f.stack(version).at(0).at("settings").at("gain") == -6.0; }));
	CHECK(!f.visible("#offline-question"));
}

TEST_CASE("Time Stretch: a length, a tempo or a ratio, and the event follows", "[ui]")
{
	Fixture f;
	f.open(false);
	f.add("timeStretch");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-setting-ratio").empty(); }));
	CHECK(f.text("#offline-setting-originalSamples") == "9600");
	CHECK(f.number("#offline-setting-seconds") == Approx(0.2));
	CHECK(f.number("#offline-setting-tempo") == Approx(120.0));

	f.type("#offline-setting-samples", "14400");
	CHECK(f.number("#offline-setting-ratio") == Approx(150.0));
	CHECK(f.number("#offline-setting-tempo") == Approx(80.0));
	f.type("#offline-setting-tempo", "60");
	CHECK(f.number("#offline-setting-ratio") == Approx(200.0));
	CHECK(f.number("#offline-setting-samples") == Approx(19200.0));
	f.type("#offline-setting-samples", "9601"); // finer than the ratio shows
	f.click("#offline-apply");
	REQUIRE(f.waitTypes(f.clip, {"timeStretch"}));
	CHECK(f.item("audioEvents", f.event).at("length") == 9601);
	// The process's audio is what it was before it.
	REQUIRE(f.waitSelected("Time Stretch"));
	CHECK(f.text("#offline-setting-originalSamples") == "9600");
	CHECK(f.number("#offline-setting-samples") == Approx(9601.0));
}

TEST_CASE("a value dragged through many settings renders the last one", "[ui]")
{
	Fixture f;
	f.open();
	f.add("gain");
	REQUIRE(f.waitSelected("Gain"));
	{
		const test::HeldJob held(f.app.engine(), "clip.process");
		f.type("#offline-setting-gain", "-1");
		f.type("#offline-setting-gain", "-2");
		f.type("#offline-setting-gain", "-3");
	}
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(0).at("settings").at("gain") == -3.0; }));
	CHECK(f.app.waitUntil([&] { return f.number("#offline-setting-gain") == Approx(-3.0); }));
}

TEST_CASE("Audio > Processes > Resample and Time Stretch process several sections of a clip", "[ui]")
{
	Fixture f;
	f.app.call("audioEvent.set", {{"event", f.event}, {"length", 2000}});
	const uint64_t apart =
		f.app
			.call("audioEvent.add",
				{{"track", f.track}, {"clip", f.clip}, {"position", 48000}, {"offset", 4000}, {"length", 1000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.audioEventSpans().count(apart) != 0; }));
	f.display.select({f.event, apart});
	f.app.keys().run("audio.processResample", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#audio-process-newRate").empty(); }));
	CHECK(f.text("#audio-process-fileRate") == "48000");
	f.type("#audio-process-newRate", "96000");
	CHECK(f.number("#audio-process-difference") == Approx(100.0));
	f.click("#audio-process-ok");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#audio-process").empty() && f.stack(f.clip).size() == 2; }));
	CHECK(f.item("audioEvents", f.event).at("offset") == 0);
	CHECK(f.item("audioEvents", f.event).at("length") == 4000);
	CHECK(f.item("audioEvents", apart).at("offset") == 6000);
	CHECK(f.item("audioEvents", apart).at("length") == 2000);
}

TEST_CASE("two stretches of a clip each show the audio they get", "[ui]")
{
	Fixture f;
	f.app.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 120.0}});
	for (size_t count = 1; count <= 2; ++count)
	{
		f.app.call("clip.addProcess", {{"clip", f.clip}, {"type", "timeStretch"}, {"settings", {{"ratio", 200}}}});
		REQUIRE(f.waitTypes(f.clip, std::vector<std::string>(count, "timeStretch")));
	}
	f.open();
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 2; }));
	f.click(row(0) + " .name");
	REQUIRE(f.app.waitUntil([&] { return f.text("#offline-setting-originalSamples") == "9600"; }));
	CHECK(f.number("#offline-setting-samples") == Approx(19200.0));
	CHECK(f.number("#offline-setting-originalTempo") == Approx(120.0));
	CHECK(f.number("#offline-setting-tempo") == Approx(60.0));
	f.click(row(1) + " .name");
	REQUIRE(f.app.waitUntil([&] { return f.text("#offline-setting-originalSamples") == "19200"; }));
	CHECK(f.number("#offline-setting-samples") == Approx(38400.0));
	CHECK(f.number("#offline-setting-originalTempo") == Approx(60.0));
	CHECK(f.number("#offline-setting-tempo") == Approx(30.0));

	f.type("#offline-setting-samples", "28800");
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(1).at("settings").at("ratio") == 150.0; }));
	CHECK(f.item("audioEvents", f.event).at("length") == 28800);
	// Without the first one, the second gets the original audio.
	f.click(row(0) + " .bypass");
	REQUIRE(f.app.waitUntil([&] { return f.text("#offline-setting-originalSamples") == "9600"; }));
	CHECK(f.number("#offline-setting-samples") == Approx(14400.0));
	CHECK(f.number("#offline-setting-originalTempo") == Approx(120.0));
}

TEST_CASE("a plug-in tail does not stretch the tempo a process before it shows", "[ui]")
{
	Fixture f;
	f.app.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 120.0}});
	f.app.call("clip.addProcess", {{"clip", f.clip}, {"type", "timeStretch"}, {"settings", {{"ratio", 200}}}});
	REQUIRE(f.waitTypes(f.clip, {"timeStretch"}));
	f.app.call("clip.addProcess",
		{{"clip", f.clip}, {"type", "plugin"}, {"settings", {{"plugin", "builtin:gainPan"}, {"tail", 100.0}}}});
	REQUIRE(f.waitTypes(f.clip, {"timeStretch", "plugin"}));
	f.open();
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 2; }));
	f.click(row(0) + " .name");
	REQUIRE(f.app.waitUntil([&] { return f.text("#offline-setting-originalSamples") == "9600"; }));
	CHECK(f.number("#offline-setting-originalTempo") == Approx(120.0));
	CHECK(f.number("#offline-setting-tempo") == Approx(60.0));
}

TEST_CASE("a length out of range shows the one it can be", "[ui]")
{
	Fixture f;
	f.open(false);
	f.add("timeStretch");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-setting-ratio").empty(); }));
	f.type("#offline-setting-samples", "200000");
	CHECK(f.number("#offline-setting-ratio") == Approx(1000.0));
	CHECK(f.number("#offline-setting-samples") == Approx(96000.0));
}

TEST_CASE("Enter applies and Delete discards, in the panel and in the list", "[ui]")
{
	Fixture f;
	f.open(false);
	f.add("gain");
	REQUIRE(f.app.waitUntil([&] { return f.enabled("#offline-apply"); }));
	f.type("#offline-setting-gain", "-12"); // its Enter ends the typing
	CHECK(f.types(f.clip).empty());
	f.key("Enter");
	REQUIRE(f.waitTypes(f.clip, {"gain"}));
	CHECK(f.stack(f.clip).at(0).at("settings").at("gain") == -12.0);
	REQUIRE(f.waitSelected("Gain"));
	const auto gain = [&f] { return f.stack(f.clip).at(0).at("settings").at("gain").get<double>(); };

	f.type("#offline-setting-gain", "-3");
	REQUIRE(f.enabled("#offline-discard"));
	f.key("Delete");
	REQUIRE(f.app.waitUntil([&] { return !f.enabled("#offline-discard"); }));
	CHECK(f.number("#offline-setting-gain") == Approx(-12.0));
	CHECK(f.types(f.clip) == std::vector<std::string>{"gain"});

	// A value that was typed and discarded isn't the last used one.
	f.add("gain");
	REQUIRE(f.app.waitUntil([&] { return f.enabled("#offline-apply"); }));
	CHECK(f.number("#offline-setting-gain") == Approx(-12.0));
	f.key("Delete"); // with the focus wherever adding left it
	REQUIRE(f.app.waitUntil([&] { return !f.enabled("#offline-discard"); }));
	CHECK(f.types(f.clip) == std::vector<std::string>{"gain"});

	// In the list, with settings waiting and without.
	f.click(row(0) + " .name");
	REQUIRE(f.waitSelected("Gain"));
	f.type("#offline-setting-gain", "-6");
	f.click(row(0) + " .name");
	f.key("Enter");
	REQUIRE(f.app.waitUntil([&] { return gain() == -6.0; }));
	REQUIRE(f.app.waitUntil([&] { return !f.enabled("#offline-apply"); }));
	f.type("#offline-setting-gain", "-7");
	f.click(row(0) + " .name");
	f.key("Delete");
	REQUIRE(f.app.waitUntil([&] { return !f.enabled("#offline-discard"); }));
	CHECK(f.types(f.clip) == std::vector<std::string>{"gain"});
	CHECK(gain() == -6.0);

	f.click(row(0) + " .name");
	f.key("Mod+X");
	REQUIRE(f.waitTypes(f.clip, {}));
	REQUIRE(f.app.waitUntil([&] { return f.listed().empty(); }));
	f.click("#offline-list");
	f.key("Mod+V");
	REQUIRE(f.waitTypes(f.clip, {"gain"}));
	CHECK(gain() == -6.0);
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 1; }));
	f.click(row(0) + " .name");
	f.key("Delete");
	REQUIRE(f.waitTypes(f.clip, {}));
}

TEST_CASE("a setting typed while the process changes stays until it is applied or discarded", "[ui]")
{
	Fixture f;
	f.open(false);
	f.add("gain");
	f.click("#offline-apply");
	REQUIRE(f.waitTypes(f.clip, {"gain"}));
	REQUIRE(f.waitSelected("Gain"));
	const Json process = f.stack(f.clip).at(0).at("id");

	// As when the settings applied before are done only once the next ones are typed.
	const auto change = [&](double gain, bool bypass)
	{
		f.app.call("clip.setProcess",
			{{"clip", f.clip}, {"process", process}, {"settings", {{"gain", gain}}}, {"bypass", bypass}});
		REQUIRE(f.app.waitUntil([&] { return f.elements(row(0) + " .bypass.checked").empty() != bypass; }));
	};
	f.type("#offline-setting-gain", "-7");
	change(-5.0, true);
	CHECK(f.number("#offline-setting-gain") == Approx(-7.0));
	REQUIRE(f.enabled("#offline-discard"));

	f.click(row(0) + " .name");
	f.key("Delete");
	REQUIRE(f.app.waitUntil([&] { return !f.enabled("#offline-discard"); }));
	CHECK(f.types(f.clip) == std::vector<std::string>{"gain"});
	CHECK(f.number("#offline-setting-gain") == Approx(-5.0));

	f.type("#offline-setting-gain", "-8");
	change(-4.0, false);
	f.click("#offline-apply");
	CHECK(f.app.waitUntil([&] { return f.stack(f.clip).at(0).at("settings").at("gain") == -8.0; }));
}

TEST_CASE("an envelope copied to stretched audio starts with the section there", "[ui]")
{
	Fixture f;
	const uint64_t other = f.addClip("other");
	f.app.call("clip.addProcess", {{"clip", other}, {"type", "resample"}, {"settings", {{"difference", 100}}}});
	REQUIRE(f.waitTypes(other, {"resample"}));
	const uint64_t second = f.addEvent(other, 48000);
	f.app.call("audioEvent.set", {{"event", second}, {"offset", 2000}, {"length", 7000}});
	f.app.call("clip.addProcess",
		{{"clip", f.clip}, {"type", "envelope"}, {"start", 3000}, {"end", 7000},
			{"settings", {{"points", {{{"position", 3000}, {"volume", 0}}, {{"position", 7000}, {"volume", -6}}}}}}});
	REQUIRE(f.waitTypes(f.clip, {"envelope"}));
	f.open();
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 1; }));
	f.click(row(0) + " .name");
	f.key("Mod+C");
	f.display.select({second});
	REQUIRE(f.app.waitUntil([&] { return f.text("#offline-audio") == "other" && f.listed().size() == 1; }));
	f.click("#offline-list");
	f.key("Mod+V");
	REQUIRE(f.waitTypes(other, {"resample", "envelope"}));
	// Frames 2000 and 6000 of the clip are half as far in its source.
	const Json points = f.stack(other).at(1).at("settings").at("points");
	REQUIRE(points.size() == 2);
	CHECK(points.at(0).at("position") == 1000);
	CHECK(points.at(0).at("volume") == 0.0);
	CHECK(points.at(1).at("position") == 3000);
	CHECK(points.at(1).at("volume") == -6.0);
}

TEST_CASE("the offline processing window follows On Processing Shared Clips", "[ui]")
{
	const std::string preference = GENERATE("createNewVersion", "processExistingClip");
	CAPTURE(preference);
	Fixture f;
	const uint64_t copy = f.addEvent(f.clip, 48000);
	f.app.call("settings.set", {{"key", "editing.onProcessingSharedClips"}, {"value", preference}});
	f.open();
	f.add("reverse");
	REQUIRE(f.app.waitUntil([&] { return f.types(f.clip).size() == 1 || f.types(f.clipOf(f.event)).size() == 1; }));
	CHECK(!f.visible("#offline-question"));
	const uint64_t played = f.clipOf(f.event);
	if (preference == "createNewVersion")
	{
		CHECK(played != f.clip);
		CHECK(f.clipOf(copy) == f.clip);
		CHECK(f.types(played) == std::vector<std::string>{"reverse"});
		CHECK(f.types(f.clip).empty());
	}
	else
	{
		CHECK(played == f.clip);
		CHECK(f.clipOf(copy) == f.clip);
		CHECK(f.types(f.clip) == std::vector<std::string>{"reverse"});
	}
}

TEST_CASE("favorites save single processes and batches, apply them and are renamed and deleted", "[ui]")
{
	Fixture f;
	f.app.call("clip.addProcess", {{"clip", f.clip}, {"type", "gain"}, {"settings", {{"gain", -6.0}}}});
	REQUIRE(f.waitTypes(f.clip, {"gain"}));
	f.open(false);
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 1; }));

	// Dragging a process from the process list to the favorites saves it on the selected bank.
	f.click(row(0) + " .name");
	f.app.ui().drag(f.window, {row(0) + " .name", 0, std::nullopt}, {"#offline-favorites", 0, std::nullopt});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#offline-favorites-list listitem").size() == 1; }));
	CHECK(f.text("#offline-favorites-list listitem .name") == "Gain");
	CHECK(f.app.call("clip.favorites").at("favorites").size() == 1);

	// Clicking the favorite applies its process at once, even with Auto Apply off.
	f.click("#offline-favorites-list listitem .name");
	REQUIRE(f.waitTypes(f.clip, {"gain", "gain"}));
	CHECK(f.stack(f.clip).at(1).at("settings").at("gain") == -6.0);
	f.app.call("history.undo");
	REQUIRE(f.waitTypes(f.clip, {"gain"}));
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 1; }));

	// Several processes saved together are a batch with a name.
	f.app.call("clip.addProcess", {{"clip", f.clip}, {"type", "reverse"}});
	REQUIRE(f.waitTypes(f.clip, {"gain", "reverse"}));
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 2; }));
	f.click(row(0) + " .name");
	f.key("Mod+A");
	f.app.ui().drag(f.window, {row(0) + " .name", 0, std::nullopt}, {"#offline-favorites", 0, std::nullopt});
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-favorites.naming").empty(); }));
	f.app.ui().click(f.window, {"#offline-favorite-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.app.ui().text(f.window, "Loud");
	f.app.ui().key(f.window, "Enter");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("clip.favorites").at("favorites").size() == 2; }));
	const Json favorites = f.app.call("clip.favorites").at("favorites");
	CHECK(favorites.at(1).at("name") == "Loud");
	CHECK(favorites.at(1).at("processes").size() == 2);

	// Applying the batch adds its processes in order.
	f.app.call("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	REQUIRE(f.waitTypes(f.clip, {}));
	REQUIRE(f.app.waitUntil([&] { return f.listed().empty(); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#offline-favorites-list listitem").size() == 2; }));
	f.click("#offline-favorites-list listitem:nth-child(2) .name");
	REQUIRE(f.waitTypes(f.clip, {"gain", "reverse"}));
	CHECK(f.stack(f.clip).at(0).at("settings").at("gain") == -6.0);

	// A favorite with a plug-in that isn't installed is applied without it.
	const Json plugin = {{"type", "plugin"}, {"settings", {{"plugin", "missing:effect"}, {"name", "Missing"}}}};
	f.app.call("clip.addProcess", {{"clip", f.clip}, {"type", "silence"}, {"start", 0}, {"end", 100}});
	REQUIRE(f.waitTypes(f.clip, {"gain", "reverse", "silence"}));
	f.app.call("clip.saveFavorite",
		{{"name", "Plugin Batch"}, {"processes", {plugin, {{"type", "gain"}, {"settings", {{"gain", -3.0}}}}}}});
	f.app.call("clip.removeProcess", {{"clip", f.clip}, {"all", true}});
	REQUIRE(f.waitTypes(f.clip, {}));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("clip.favorites").at("favorites").size() == 3; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#offline-favorites-list listitem").size() == 3; }));
	f.click("#offline-favorites-list listitem:nth-child(3) .name");
	REQUIRE(f.waitTypes(f.clip, {"gain"}));
	CHECK(f.stack(f.clip).at(0).at("settings").at("gain") == -3.0);

	// A favorite is renamed and deleted from its context menu.
	f.click("#offline-favorites-list listitem:nth-child(2) .name", ui::MouseButton::Right);
	REQUIRE(f.app.waitUntil([&] { return f.visible("#offline-favorite-rename"); }));
	f.click("#offline-favorite-rename");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-favorites.naming").empty(); }));
	f.app.ui().click(f.window, {"#offline-favorite-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "Quiet");
	f.app.ui().key(f.window, "Enter");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("clip.favorites").at("favorites").at(1).at("name") == "Quiet"; }));
	f.click("#offline-favorites-list listitem:nth-child(2) .name", ui::MouseButton::Right);
	REQUIRE(f.app.waitUntil([&] { return f.visible("#offline-favorite-delete"); }));
	f.click("#offline-favorite-delete");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("clip.favorites").at("favorites").size() == 2; }));

	// Banks keep their own favorites.
	f.app.call("clip.saveFavorite",
		{{"name", "Banked"}, {"bank", 1}, {"processes", {{{"type", "reverse"}, {"settings", Json::object()}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.app.call("clip.favorites").at("favorites").size() == 3; }));
	CHECK(f.visible("#offline-favorites-list listitem .name"));
	f.click("#offline-bank");
	f.key("Down");
	f.click("#offline-bank");
	REQUIRE(f.app.waitUntil([&] { return f.text("#offline-favorites-list listitem .name") == "Banked"; }));
}

TEST_CASE("the offline processing window says why a sample editor edit cannot be a favorite", "[ui]")
{
	Fixture f;
	const auto job = f.app.call("clip.addProcess", {{"clip", f.clip}, {"type", "cut"}, {"start", 1000}, {"end", 2000}})
						 .at("job")
						 .at("id")
						 .get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.app.call("job.get", {{"job", job}}).at("job").at("state") == "done"; }));
	REQUIRE(f.waitTypes(f.clip, {"cut"}));
	f.open(false);
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 1; }));
	f.click(row(0) + " .name");
	f.app.ui().drag(f.window, {row(0) + " .name", 0, std::nullopt}, {"#offline-favorites", 0, std::nullopt});
	REQUIRE(f.app.waitUntil([&] { return f.text("#offline-message").find("sample editor") != std::string::npos; }));
	CHECK(f.app.call("clip.favorites").at("favorites").empty());
}

TEST_CASE("a change to several clips in the offline processing window is one undo step", "[ui]")
{
	Fixture f;
	const uint64_t other = f.addClip("other");
	const uint64_t second = f.addEvent(other, 48000);
	f.open();
	f.display.select({f.event, second});
	REQUIRE(f.app.waitUntil([&] { return f.text("#offline-audio") == "take, other"; }));
	REQUIRE(f.app.waitUntil([&] { return f.listed().empty(); }));
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.add("reverse");
	REQUIRE(f.app.waitUntil([&] { return f.types(f.clip) == std::vector<std::string>{"reverse"}; }));
	REQUIRE(f.app.waitUntil([&] { return f.types(other) == std::vector<std::string>{"reverse"}; }));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("history.get").at("steps").size() == steps + 1; }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.types(f.clip).empty(); }));
	REQUIRE(f.app.waitUntil([&] { return f.types(other).empty(); }));
}

TEST_CASE("fade curves are edited with points, curve types and presets in the offline processing window", "[ui]")
{
	Fixture f;
	f.open();
	f.add("fadeIn");
	REQUIRE(f.waitTypes(f.clip, {"fadeIn"}));
	REQUIRE(f.waitSelected("Fade In"));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-setting-curve-display").empty(); }));

	// A click adds a point; the curve gets its curve type and the audio is rendered again at once.
	f.app.ui().click(f.window, f.pointIn("#offline-setting-curve-display", 0.5, 0.8), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json settings = f.stack(f.clip).at(0).at("settings");
			return settings.contains("points") && settings.at("interpolation") == "spline";
		}));
	Json settings = f.stack(f.clip).at(0).at("settings");
	REQUIRE(settings.at("points").size() == 1);
	CHECK(settings.at("points").at(0).at("position").get<double>() == Approx(0.5).margin(0.03));
	CHECK(settings.at("points").at(0).at("gain").get<double>() == Approx(0.8).margin(0.03));

	// The Curve Type list chooses the interpolation.
	f.choose("#offline-setting-curve-interpolation", 2); // Linear
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(0).at("settings").at("interpolation") == "linear"; }));
	CHECK(f.stack(f.clip).at(0).at("settings").at("points").size() == 1);

	// Choosing a shape drops the points.
	f.choose("#offline-setting-curve-shape", 1); // Exponential
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json current = f.stack(f.clip).at(0).at("settings");
			return current.at("shape") == "exponential" && !current.contains("points");
		}));

	// Presets save the curve shown and apply it again.
	f.type("#offline-setting-curve-preset-name", "Soft");
	f.click("#offline-setting-curve-preset-save");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json presets = f.app.call("clip.processPresets").at("presets");
			return !presets.empty() && presets.at(0).at("name") == "Soft" && presets.at(0).at("type") == "fade";
		}));
	f.choose("#offline-setting-curve-shape", -1); // back to Linear
	CHECK(f.waitTypes(f.clip, {"fadeIn"}));
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(0).at("settings").at("shape") == "linear"; }));
	f.settle();
	REQUIRE(f.app.waitUntil([&] { return f.value("#offline-setting-curve-preset").empty(); }));
	f.choose("#offline-setting-curve-preset", 1); // Soft
	REQUIRE(f.app.waitUntil([&] { return f.value("#offline-setting-curve-preset") == "Soft"; }));
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(0).at("settings").at("shape") == "exponential"; }));
	f.settle();
	f.click("#offline-setting-curve-preset-remove");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("clip.processPresets").at("presets").empty(); }));
}

TEST_CASE("the curve type list keeps its place while the point's change is applied", "[ui]")
{
	Fixture f;
	f.open();
	f.add("fadeIn");
	REQUIRE(f.waitTypes(f.clip, {"fadeIn"}));
	REQUIRE(f.waitSelected("Fade In"));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-setting-curve-display").empty(); }));

	// A click adds a point, and the window starts applying it.
	uint64_t applied = 0;
	{
		test::HeldJob held(f.app.engine(), "clip.process");
		f.app.ui().click(f.window, f.pointIn("#offline-setting-curve-display", 0.5, 0.8), ui::MouseButton::Left, 1, {});
		REQUIRE(held.waitUntilHeld());
		applied = held.job();
		REQUIRE(applied != 0);
		REQUIRE(held.release());
	}
	engine::Client client(f.app.engine());
	REQUIRE(test::waitForJob(client, applied).at("state") == "done");
	REQUIRE(f.stack(f.clip).at(0).at("settings").at("points").size() == 1);

	// The engine has the point, but the window hasn't heard yet: Curve Type is opened and stepped down before the
	// shell steps, and the change it makes is held so that the window refreshes while the engine still has the old
	// curve.
	test::HeldJob next(f.app.engine(), "clip.process");
	f.app.ui().click(f.window, {"#offline-setting-curve-interpolation", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.app.ui().key(f.window, "Down");
	f.app.shell().step(std::chrono::milliseconds(0));

	// The list still has the selection it was given, so it is still open, and a second step reaches the clip.
	REQUIRE(f.value("#offline-setting-curve-interpolation") == "dampedSpline");
	REQUIRE(next.waitUntilHeld());
	REQUIRE(next.release());
	f.app.ui().key(f.window, "Down");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(0).at("settings").at("interpolation") == "linear"; }));
}

TEST_CASE("the Envelope process draws its curve in the offline processing window", "[ui]")
{
	Fixture f;
	f.open();
	f.add("envelope");
	REQUIRE(f.waitTypes(f.clip, {"envelope"}));
	REQUIRE(f.waitSelected("Envelope"));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-setting-curve-display").empty(); }));
	Json settings = f.stack(f.clip).at(0).at("settings");
	REQUIRE(settings.at("points").size() == 2);
	CHECK(settings.at("points").at(0).at("position") == 0);
	CHECK(settings.at("points").at(1).at("position") == g_frames);
	CHECK(settings.at("points").at(0).at("volume") == 0.0);
	CHECK(settings.at("interpolation") == "spline");

	// A click adds a point at that position and volume; the audio has the new curve.
	f.app.ui().click(f.window, f.pointIn("#offline-setting-curve-display", 0.5, 0.5), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(0).at("settings").at("points").size() == 3; }));
	settings = f.stack(f.clip).at(0).at("settings");
	CHECK(settings.at("points").at(1).at("position").get<double>() == Approx(4800).margin(150));
	// The volume is on the event volume line's scale, 0 dB in the middle.
	CHECK(settings.at("points").at(1).at("volume").get<double>() ==
		Approx(20.0 * std::log10(0.5 * ui::g_volumeLineTop)).margin(0.2));

	// A drag moves it, and the Curve Type chooses the interpolation.
	const Json at = settings.at("points").at(1);
	const double x = at.at("position").get<double>() / g_frames;
	const double y = std::pow(10.0, at.at("volume").get<double>() / 20.0) / ui::g_volumeLineTop;
	f.app.ui().drag(f.window, f.pointIn("#offline-setting-curve-display", x, y),
		f.pointIn("#offline-setting-curve-display", 0.4, 0.75));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json point = f.stack(f.clip).at(0).at("settings").at("points").at(1);
			return point.at("position").get<double>() < 4400;
		}));
	settings = f.stack(f.clip).at(0).at("settings");
	CHECK(settings.at("points").at(1).at("position").get<double>() == Approx(3840).margin(150));
	CHECK(settings.at("points").at(1).at("volume").get<double>() ==
		Approx(20.0 * std::log10(0.75 * ui::g_volumeLineTop)).margin(0.2));
	f.choose("#offline-setting-curve-interpolation", 2); // Linear
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(0).at("settings").at("interpolation") == "linear"; }));

	// Reset goes back to the default curve.
	f.click("#offline-reset");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json reset = f.stack(f.clip).at(0).at("settings");
			return reset.at("points").size() == 2 && reset.at("interpolation") == "spline";
		}));
}

TEST_CASE("an envelope added or changed on several events spans each section", "[ui]")
{
	Fixture f;
	const uint64_t other = f.addClip("other");
	const uint64_t second = f.addEvent(other, 48000);
	f.app.call("audioEvent.set", {{"event", f.event}, {"offset", 1000}, {"length", 4000}});
	f.app.call("audioEvent.set", {{"event", second}, {"offset", 2000}, {"length", 6000}});
	f.open();
	f.display.select({f.event, second});
	REQUIRE(f.app.waitUntil([&] { return f.text("#offline-audio") == "take, other"; }));
	f.add("envelope");
	REQUIRE(f.waitTypes(f.clip, {"envelope"}));
	REQUIRE(f.waitTypes(other, {"envelope"}));
	Json points = f.stack(f.clip).at(0).at("settings").at("points");
	REQUIRE(points.size() == 2);
	CHECK(points.at(0).at("position") == 1000);
	CHECK(points.at(1).at("position") == 5000);
	points = f.stack(other).at(0).at("settings").at("points");
	REQUIRE(points.size() == 2);
	CHECK(points.at(0).at("position") == 2000);
	CHECK(points.at(1).at("position") == 8000);

	// Changing the curve places its points in each section, not in frames of the first one.
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 1; }));
	f.click(row(0) + " .name");
	REQUIRE(f.waitSelected("Envelope"));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-setting-curve-display").empty(); }));
	f.app.ui().click(f.window, f.pointIn("#offline-setting-curve-display", 0.5, 0.5), ui::MouseButton::Left, 1, {});
	f.settle();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.stack(f.clip).at(0).at("settings").at("points").size() == 3 &&
				f.stack(other).at(0).at("settings").at("points").size() == 3;
		}));
	points = f.stack(f.clip).at(0).at("settings").at("points");
	CHECK(points.at(1).at("position").get<double>() == Approx(3000).margin(150));
	points = f.stack(other).at(0).at("settings").at("points");
	CHECK(points.at(1).at("position").get<double>() == Approx(5000).margin(150));
}

TEST_CASE("an envelope without an interpolation stays linear when edited in the window", "[ui]")
{
	Fixture f;
	f.app.call("clip.addProcess",
		{{"clip", f.clip}, {"type", "envelope"},
			{"settings",
				{{"points",
					{{{"position", 0}, {"volume", 0.0}}, {{"position", g_frames / 2}, {"volume", -6.0}},
						{{"position", g_frames}, {"volume", 0.0}}}}}}});
	REQUIRE(f.waitTypes(f.clip, {"envelope"}));
	f.app.call("clip.saveProcessPreset",
		{{"name", "Flat"}, {"type", "envelope"}, {"settings", {{"points", {{{"position", 0.25}, {"volume", -3.0}}}}}}});
	f.open();
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 1; }));
	f.click(row(0) + " .name");
	REQUIRE(f.waitSelected("Envelope"));
	REQUIRE(f.app.waitUntil([&] { return f.value("#offline-setting-curve-interpolation") == "linear"; }));

	// A change keeps it linear.
	f.app.ui().click(f.window, f.pointIn("#offline-setting-curve-display", 0.25, 0.5), ui::MouseButton::Left, 1, {});
	f.settle();
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(0).at("settings").at("points").size() == 4; }));
	CHECK(f.stack(f.clip).at(0).at("settings").at("interpolation") == "linear");

	// A preset without an interpolation is linear too.
	f.choose("#offline-setting-curve-preset", 1); // Flat
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json settings = f.stack(f.clip).at(0).at("settings");
			return settings.at("points").size() == 1 && settings.at("interpolation") == "linear";
		}));
}

TEST_CASE("a drag in a curve display renders the curve once when it ends", "[ui]")
{
	Fixture f;
	f.open();
	f.add("fadeIn");
	REQUIRE(f.waitTypes(f.clip, {"fadeIn"}));
	REQUIRE(f.waitSelected("Fade In"));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-setting-curve-display").empty(); }));
	f.app.ui().click(f.window, f.pointIn("#offline-setting-curve-display", 0.5, 0.8), ui::MouseButton::Left, 1, {});
	f.settle();
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(0).at("settings").at("points").size() == 1; }));
	const size_t steps = f.app.call("history.get").at("steps").size();
	const size_t renders = f.commands("clip.setProcess").size();

	// A drag with several movements renders once, when it ends, and is one undo step.
	f.app.ui().drag(f.window, f.pointIn("#offline-setting-curve-display", 0.5, 0.8),
		f.pointIn("#offline-setting-curve-display", 0.25, 0.6));
	f.settle();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json points = f.stack(f.clip).at(0).at("settings").at("points");
			return points.size() == 1 && points.at(0).at("position").get<double>() == Approx(0.25).margin(0.05);
		}));
	CHECK(f.commands("clip.setProcess").size() == renders + 1);
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);

	// A click on the point without moving it changes nothing.
	f.app.ui().click(f.window, f.pointIn("#offline-setting-curve-display", 0.25, 0.6), ui::MouseButton::Left, 1, {});
	f.settle();
	CHECK(f.commands("clip.setProcess").size() == renders + 1);
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
}

TEST_CASE("an envelope point in inserted silence keeps its silence when edited in the window", "[ui]")
{
	Fixture f;
	f.app.call("clip.addProcess",
		{{"clip", f.clip}, {"type", "insertSilence"}, {"settings", {{"length", 150}, {"sampleRate", 48000}}},
			{"start", 200}, {"end", 350}});
	REQUIRE(f.waitTypes(f.clip, {"insertSilence"}));
	f.app.call("clip.addProcess",
		{{"clip", f.clip}, {"type", "envelope"},
			{"settings", {{"points", {{{"position", 0}, {"volume", 0.0}}, {{"position", 275}, {"volume", -144.0}}}}}}});
	REQUIRE(f.waitTypes(f.clip, {"insertSilence", "envelope"}));
	const uint64_t silence = f.stack(f.clip).at(0).at("id").get<uint64_t>();
	const Json before = f.stack(f.clip).at(1).at("settings").at("points");
	REQUIRE(before.size() == 2);
	REQUIRE(before.at(1).at("positionSilence").at("process") == silence);
	REQUIRE(before.at(1).at("positionSilence").at("offset") == 75);

	f.open();
	REQUIRE(f.app.waitUntil([&] { return f.listed().size() == 2; }));
	f.click(row(1) + " .name");
	REQUIRE(f.waitSelected("Envelope"));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-setting-curve-display").empty(); }));
	f.app.ui().click(f.window, f.pointIn("#offline-setting-curve-display", 0.5, 0.5), ui::MouseButton::Left, 1, {});
	f.settle();
	REQUIRE(f.app.waitUntil([&] { return f.stack(f.clip).at(1).at("settings").at("points").size() == 3; }));
	const Json settings = f.stack(f.clip).at(1).at("settings");
	bool kept = false;
	for (const Json& point : settings.at("points"))
	{
		if (!point.contains("positionSilence"))
			continue;
		kept = true;
		CHECK(point.at("positionSilence").at("process") == silence);
		CHECK(point.at("positionSilence").at("offset") == 75);
	}
	CHECK(kept);
}

TEST_CASE("the offline processing window auditions the selected audio with loop and volume", "[ui]")
{
	Fixture f;
	f.open();
	f.app.call("clip.addProcess", {{"clip", f.clip}, {"type", "gain"}, {"settings", {{"gain", -6.0}}}});
	REQUIRE(f.waitTypes(f.clip, {"gain"}));

	// Audition plays the clip's section; Audition Loop keeps it playing until Audition is clicked again.
	f.click("#offline-audition-loop");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-audition-loop.checked").empty(); }));
	f.click("#offline-audition");
	REQUIRE(f.app.waitUntil([&] { return f.commands("audition.start").size() == 1; }));
	Json started = f.commands("audition.start").at(0);
	CHECK(started.at("clip") == f.clip);
	CHECK(started.at("position") == 0);
	CHECK(started.at("end") == g_frames);
	CHECK(started.at("loop") == true);
	CHECK(started.at("level") == 1.0);
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-audition.checked").empty(); }));

	// The volume changes what plays without restarting it.
	f.app.ui().drag(
		f.window, f.pointIn("#offline-audition-volume", 0.98, 0.5), f.pointIn("#offline-audition-volume", 0.5, 0.5));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.commands("audition.setLevel").empty(); }));
	const double level = f.commands("audition.setLevel").back().at("level").get<double>();
	CHECK(level == Approx(f.number("#offline-audition-volume")).margin(0.01));
	CHECK(level > 0.2);
	CHECK(level < 0.8);
	CHECK(f.commands("audition.start").size() == 1);

	// Clicking Audition again stops it.
	f.click("#offline-audition");
	REQUIRE(f.app.waitUntil([&] { return f.commands("audition.stop").size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#offline-audition.checked").empty(); }));

	// Another audition, of another clip, turns the button off; the next click starts the window's own again.
	const uint64_t other = f.addClip("other");
	f.click("#offline-audition");
	REQUIRE(f.app.waitUntil([&] { return f.commands("audition.start").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-audition.checked").empty(); }));
	f.app.call("audition.start", {{"clip", other}, {"position", 0}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#offline-audition.checked").empty(); }));
	const size_t starts = f.commands("audition.start").size();
	f.click("#offline-audition");
	REQUIRE(f.app.waitUntil([&] { return f.commands("audition.start").size() == starts + 1; }));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#offline-audition.checked").empty(); }));

	// Closing the window stops an audition that plays.
	f.app.keys().run("window.offlineProcessing", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.commands("audition.stop").size() == 2; }));
}
