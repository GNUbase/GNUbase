// SPDX-License-Identifier: GPL-3.0-or-later
// The audio part editor in the app (#146, docs/features/audio-part-editor.md), driven with ui::Automation as MCP's UI
// tools drive it: opening it, the part display with its lanes, events and waveforms, every tool, the info line and
// opening an event in the sample editor. tests/audioparteditor_tests.cpp checks the engine's side.
#include "engine/time/tempomap.h"
#include "testutils/commandholds.h"
#include "testutils/pseudoaudit.h"
#include "ui/audioparteditor.h"
#include "ui/canvas.h"
#include "ui/enginebinding.h"
#include "ui/keycommands.h"
#include "ui/midieditor.h"
#include "ui/pseudolocale.h"
#include "ui/timeformat.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ID.h>
#include <RmlUi/Core/Input.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_second = 48000;

	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	ui::Point pointOf(const ui::Target& target)
	{
		return target.point.value_or(ui::Point{});
	}

	std::string eventSelector(uint64_t id)
	{
		return ".ape-event[event=\"" + std::to_string(id) + "\"]";
	}

	// An audio part from 0 to 2 seconds on a linear audio track, with the events first (0 to 0.5 seconds) and second
	// (1 to 1.5 seconds) of a sine, selected in the project window. Snap is on, on the quantize grid: at 120 BPM its
	// sixteenths are an eighth of a second.
	struct Fixture
	{
		explicit Fixture(ui::Size size = {1200, 800}, bool pseudoLocalized = false)
			: app(size, pseudoLocalized), display(app.appUi().showProject())
		{
			app.engine().setCommandRanHook(
				[this](const std::string& command)
				{
					if (command == "event.previewResize")
						++resizePreviews;
				});
			app.call("snap.set", {{"on", true}, {"grid", "quantize"}});
			test::Audio sine;
			for (int64_t frame = 0; frame < 2 * g_second; ++frame)
				sine.samples.push_back(static_cast<float>(0.5 * std::sin(static_cast<double>(frame) * 0.01)));
			test::writeWav(file, sine);
			track =
				app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
			const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media");
			clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<uint64_t>();
			first = addEvent(0, 0);
			second = addEvent(g_second, g_second);
			part = app.call("event.toPart", {{"events", {first, second}}}).at("events").at(0).get<uint64_t>();
			app.call("event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", g_second / 2}});
			// Two steps of the shell: the project window's first frames, which take a quarter second each in a Debug
			// build and several seconds on a machine busy compiling.
			REQUIRE(app.waitUntil(
				[&] { return display.project().at("audioParts").size() == 1; }, std::chrono::seconds(30)));
		}

		// Half a second of the clip from offset on.
		uint64_t addEvent(int64_t position, int64_t offset)
		{
			return app
				.call("audioEvent.add",
					{{"track", track}, {"clip", clip}, {"position", position}, {"offset", offset},
						{"length", g_second / 2}})
				.at("event")
				.at("id")
				.get<uint64_t>();
		}

		// A second audio part, from 3 to 3.5 seconds, with the event third.
		void addOtherPart()
		{
			third = addEvent(3 * g_second, 0);
			other = app.call("event.toPart", {{"events", {third}}}).at("events").at(0).get<uint64_t>();
			REQUIRE(app.waitUntil([&] { return display.project().at("audioParts").size() == 2; }));
		}

		void open()
		{
			openParts({part});
			settle();
		}

		// The Audio menu's Open Audio Part Editor with the parts selected (p. 692).
		void openParts(const std::vector<uint64_t>& parts)
		{
			display.select(parts);
			app.keys().run("audio.openPartEditor", Json::object(), app.main(), nullptr);
			// Opening a window takes several seconds in a Debug build on a busy machine.
			REQUIRE(app.waitUntil([&]
				{ return app.appUi().editorWindow() != nullptr && app.appUi().editorWindow()->audioPartEditor(); },
				std::chrono::seconds(30)));
			window = app.appUi().editorWindowId();
		}

		// Only the other part in the part editing mode; waits until the part's events show that.
		void editOtherPartOnly()
		{
			app.call("editor.set", {{"editor", "window"}, {"activePart", other}, {"editingMode", "activePart"}});
			REQUIRE(app.waitUntil([&] { return has(eventSelector(first), "inactive"); }));
		}

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		std::string text(const std::string& selector) { return elements(selector).at(0).value("text", ""); }

		std::string attribute(const std::string& selector, const std::string& name)
		{
			return elements(selector).at(0).at("attributes").value(name, "");
		}

		// The element and everything below it come from the string table (#52): no plain English words and no unknown
		// ids, in visible text, tooltips and drop-down options, except what is marked data-i18n-user. The keys that key
		// commands show beside a menu item stay as they are.
		void audit(const std::string& selector)
		{
			const Json found = app.ui().dom(window, selector, 32).at("elements");
			REQUIRE(found.size() == 1);
			Json shown = found.at(0);
			reveal(shown);
			INFO(selector << ": " << shown.dump());
			CHECK(test::translatedTree(shown));
		}

	private:
		static void reveal(Json& node)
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
					reveal(child);
		}

	public:
		Json box(const std::string& selector) { return elements(selector).at(0).at("box"); }

		std::string value(const std::string& field)
		{
			return elements(".ape-info textdisplay[field=" + field + "]").at(0).at("attributes").value("value", "");
		}

		bool has(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.empty())
				return false;
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		Json view() { return app.call("editor.get", {{"editor", "window"}}); }

		std::vector<uint64_t> selection() { return view().at("eventSelection").get<std::vector<uint64_t>>(); }

		// Waits until the engine has these events selected and the editor shows them selected. A click with Shift or
		// Ctrl starts from the selection the editor shows, which follows the engine's a step or more later: an
		// answer to an earlier editor.get can show the older selection until then (#951).
		void selects(std::vector<uint64_t> events)
		{
			std::sort(events.begin(), events.end());
			REQUIRE(app.waitUntil(
				[&]
				{
					std::vector<uint64_t> engine = selection();
					std::sort(engine.begin(), engine.end());
					return engine == events;
				}));
			REQUIRE(app.waitUntil(
				[&]
				{
					std::vector<uint64_t> shown;
					for (const Json& each : elements(".ape-event.selected"))
						shown.push_back(std::stoull(each.at("attributes").at("event").get<std::string>()));
					std::sort(shown.begin(), shown.end());
					return shown == events;
				}));
		}

		Json events()
		{
			Json found = Json::array();
			const Json project = app.call("project.get");
			for (const Json& each : project.at("audioEvents"))
				if (each.at("part") == part)
					found.push_back(each);
			return found;
		}

		Json event(uint64_t id)
		{
			for (const Json& each : events())
				if (each.at("id") == id)
					return each;
			return nullptr;
		}

		const ui::AudioPartEditor* audioPartEditor()
		{
			ui::MidiEditor* shown = app.appUi().editorWindow();
			return shown != nullptr ? shown->audioPartEditor() : nullptr;
		}

		// Waits until the editor has the part's events as the engine has them and the display shows them so, each at
		// its time and lane, and one lane more than they are on. A drag already shows the events where it moves them
		// before the editor has the engine's project, and any render until then puts them back. The display shows the
		// part, and events after its end that it hides entirely up to theirs.
		void settle()
		{
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json shown = box(".ape-display");
					const Json all = events();
					const ui::AudioPartEditor* editor = audioPartEditor();
					if (editor == nullptr || !editor->project().contains("audioEvents"))
						return false;
					const Json& known = editor->project().at("audioEvents");
					if (!std::all_of(all.begin(), all.end(), [&](const Json& each)
							{ return std::find(known.begin(), known.end(), each) != known.end(); }))
						return false;
					if (elements(".ape-event").size() != all.size())
						return false;
					int lanes = 1;
					double range = 2.0;
					for (const Json& each : all)
					{
						lanes = std::max(lanes, each.at("lane").get<int>() + 1);
						if (each.at("position").get<double>() >= 2.0 * g_second)
							range = std::max(range,
								(each.at("position").get<double>() + each.at("length").get<double>()) / g_second);
					}
					if (elements(".ape-lane").size() != static_cast<size_t>(lanes) + 1)
						return false;
					return std::all_of(all.begin(), all.end(),
						[&](const Json& each)
						{
							const Json found = elements(eventSelector(each.at("id").get<uint64_t>()));
							const Json lane = elements(".ape-lane[lane=\"" + each.at("lane").dump() + "\"]");
							if (found.empty() || lane.empty())
								return false;
							const double x = shown.at("x").get<double>() +
								(each.at("position").get<double>() / (range * g_second) *
									shown.at("width").get<double>());
							return std::abs(found.at(0).at("box").at("x").get<double>() - x) <= 1.5 &&
								std::abs(found.at(0).at("box").at("y").get<double>() -
									lane.at(0).at("box").at("y").get<double>()) <= 1.5;
						});
				}));
		}

		// A point of the part display: seconds from the part's start, at fraction down the lane, with the display
		// showing range seconds.
		ui::Target atFraction(double seconds, int lane, double fraction, double range = 2.0)
		{
			const Json shown = box(".ape-display");
			const Json row = box(".ape-lane[lane=\"" + std::to_string(lane) + "\"]");
			const double x = shown.at("x").get<double>() + (seconds / range * shown.at("width").get<double>());
			const double y = row.at("y").get<double>() + (row.at("height").get<double>() * fraction);
			return {"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
		}

		// A point of the part display: seconds from the part's start, in the middle of the lane, with the display
		// showing range seconds.
		ui::Target at(double seconds, int lane, double range = 2.0) { return atFraction(seconds, lane, 0.5, range); }

		void click(const ui::Target& target, int count = 1, const std::vector<std::string>& modifiers = {})
		{
			app.ui().click(window, target, ui::MouseButton::Left, count, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void drag(const ui::Target& from, const ui::Target& to, const std::vector<std::string>& modifiers = {})
		{
			app.ui().drag(window, from, to, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void tool(const std::string& name)
		{
			click(of(".ape-tool[ape-tool=" + name + "]"));
			REQUIRE(has(".ape-tool[ape-tool=" + name + "]", "checked"));
			// An already active selection tool opens its sizing menu.
			if (name == "objectSelection")
				app.ui().key(window, "Escape");
		}

		// The editor window's context: through it a test presses a button and keeps it down, as a mouseup lost
		// outside the window leaves it, where RmlUi has no element to send the mouseup to.
		Rml::Context& context()
		{
			const ui::Window* shown = app.shell().find(window);
			if (shown == nullptr)
				throw std::logic_error("the editor window doesn't show");
			return shown->context();
		}

		void press(const ui::Target& target, int modifiers = 0)
		{
			context().ProcessMouseMove(pointOf(target).x, pointOf(target).y, modifiers);
			context().ProcessMouseButtonDown(0, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void moveTo(const ui::Target& target, int modifiers = 0)
		{
			context().ProcessMouseMove(pointOf(target).x, pointOf(target).y, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void release(int modifiers = 0)
		{
			context().ProcessMouseButtonUp(0, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Turns snap off and waits until the audio part editor has shown the project that says so.
		void snapOff()
		{
			app.call("snap.set", {{"on", false}});
			REQUIRE(app.waitUntil(
				[&]
				{
					const ui::AudioPartEditor* editor = audioPartEditor();
					return editor != nullptr && editor->project().contains("snap") &&
						editor->project().at("snap").at("on") == false;
				}));
		}

		// Past the window's right edge, level with the first lane.
		ui::Target outside()
		{
			return {"", 0,
				ui::Point{static_cast<int>(std::lround(context().GetDimensions().x + 40.0)), pointOf(at(0.25, 0)).y}};
		}

		double shownX(uint64_t id) { return box(eventSelector(id)).at("x").get<double>(); }

		// Whether the event shows on the lane.
		bool onLane(uint64_t id, int lane)
		{
			return std::abs(box(eventSelector(id)).at("y").get<double>() -
					   box(".ape-lane[lane=\"" + std::to_string(lane) + "\"]").at("y").get<double>()) <= 1.5;
		}

		// The lane under a point of the display, of the first count, or -1.
		int laneUnder(const ui::Target& target, int count)
		{
			for (int lane = 0; lane < count; ++lane)
			{
				const Json row = box(".ape-lane[lane=\"" + std::to_string(lane) + "\"]");
				if (row.at("y").get<double>() <= pointOf(target).y &&
					pointOf(target).y < row.at("y").get<double>() + row.at("height").get<double>())
					return lane;
			}
			return -1;
		}

		// Waits until the audio part editor has a project in which the event is as found says.
		void knows(uint64_t id, const std::function<bool(const Json&)>& found)
		{
			REQUIRE(app.waitUntil(
				[&]
				{
					const ui::AudioPartEditor* editor = audioPartEditor();
					if (editor == nullptr)
						return false;
					const Json known = editor->project().value("audioEvents", Json::array());
					return std::any_of(known.begin(), known.end(),
						[&](const Json& each) { return each.at("id") == id && found(each); });
				}));
		}

		// The middle of what the selector finds.
		ui::Point middle(const std::string& selector)
		{
			const Json found = box(selector);
			return {
				static_cast<int>(std::lround(found.at("x").get<double>() + (found.at("width").get<double>() / 2.0))),
				static_cast<int>(std::lround(found.at("y").get<double>() + (found.at("height").get<double>() / 2.0)))};
		}

		// A finger from start up by 80 px, in steps, and off the screen.
		void pan(ui::Point start)
		{
			const auto touch = [&](int up)
			{
				return Rml::TouchList{
					Rml::Touch{1, Rml::Vector2f(static_cast<float>(start.x), static_cast<float>(start.y - up))}};
			};
			context().ProcessTouchStart(touch(0), 0);
			for (int up = 20; up <= 80; up += 20)
				context().ProcessTouchMove(touch(up), 0);
			context().ProcessTouchEnd(touch(80), 0);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// A point on the editor window's toolbar, above the audio part editor, at the x of a point of the display.
		ui::Target toolbar(const ui::Target& below)
		{
			const Json shown = box(".midi-editor-toolbar");
			const auto y =
				static_cast<int>(std::lround(shown.at("y").get<double>() + (shown.at("height").get<double>() / 2.0)));
			return {"", 0, ui::Point{pointOf(below).x, y}};
		}

		// The toolbar's empty space, where a click does nothing.
		ui::Target spare()
		{
			const Json shown = box(".midi-editor-toolbar .spacer");
			return {"", 0,
				ui::Point{
					static_cast<int>(std::lround(shown.at("x").get<double>() + shown.at("width").get<double>() - 5)),
					pointOf(toolbar(at(0.0, 0))).y}};
		}

		std::string color(uint64_t id)
		{
			return elements(eventSelector(id)).at(0).at("attributes").value("color", std::string{});
		}

		bool ownBackground(uint64_t id)
		{
			return context()
				.GetDocument(0)
				->QuerySelector(eventSelector(id))
				->GetLocalStyleProperties()
				.contains(Rml::PropertyId::BackgroundColor);
		}

		void chooseColor(const std::string& value)
		{
			click(of(".ape-colors"));
			const std::string item = "#ape-color-menu-window menuitem[color=\"" + value + "\"]";
			REQUIRE(app.waitUntil([&] { return elements(item).at(0).value("visible", false); }));
			click(of(item));
		}

		void play()
		{
			app.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
			app.call("audio.start");
			app.call("transport.play");
		}

		void stop()
		{
			app.call("transport.stop");
			app.call("audio.stop");
		}

		size_t steps() { return app.call("history.get").at("steps").size(); }

		// The commands that ran, oldest first (engine.commandLog), by name.
		Json ran(const std::string& command)
		{
			Json found = Json::array();
			const Json log = app.call("engine.commandLog");
			for (const Json& each : log.at("commands"))
				if (each.at("command") == command)
					found.push_back(each);
			return found;
		}

		std::atomic<size_t> resizePreviews{0}; // outlives the engine and its command hook
		test::UiApp app;
		ui::EventDisplay& display;
		test::TempDir dir;
		std::filesystem::path file = dir.path() / "sine.wav";
		ui::WindowId window = 0;
		uint64_t track = 0;
		uint64_t clip = 0;
		uint64_t first = 0;
		uint64_t second = 0;
		uint64_t third = 0; // addOtherPart()'s
		uint64_t part = 0;
		uint64_t other = 0; // addOtherPart()'s
	};
}

TEST_CASE("audio part colors toolbar applies the palette to its selected event", "[ui]")
{
	const int height = GENERATE(600, 684);
	CAPTURE(height);
	Fixture f({1024, height});
	f.open();
	REQUIRE(f.elements(".ape-colors").size() == 1);
	CHECK(f.elements(".ape-colors[disabled]").size() == 1);
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	REQUIRE(f.elements(".ape-colors[disabled]").empty());
	const std::string chosen = f.app.call("project.get").at("colors").at(0).at("color").get<std::string>();
	const size_t before = f.steps();
	f.chooseColor(chosen);
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("color") == chosen; }));
	CHECK(f.event(f.second).at("color").is_null());
	CHECK(f.app.call("project.get").at("tracks").at(0).at("color").is_null());
	CHECK(f.app.call("project.get").at("audioParts").at(0).at("color").is_null());
	CHECK(f.steps() == before + 1);
	f.selects({f.first});
}

TEST_CASE("audio part colors apply to several selected events including locked ones with undo", "[ui]")
{
	Fixture f({1024, 600});
	f.app.call("event.set", {{"events", {f.first}}, {"lock", true}});
	f.open();
	f.click(of(eventSelector(f.first)));
	f.click(of(eventSelector(f.second)), 1, {"shift"});
	f.selects({f.first, f.second});
	const std::string chosen = f.app.call("project.get").at("colors").at(1).at("color").get<std::string>();
	const size_t before = f.steps();
	f.chooseColor(chosen);
	REQUIRE(f.app.waitUntil([&] { return f.color(f.first) == chosen && f.color(f.second) == chosen; }));
	CHECK(f.event(f.first).at("color") == chosen);
	CHECK(f.event(f.second).at("color") == chosen);
	CHECK(f.steps() == before + 1);
	f.selects({f.first, f.second});
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil(
		[&] { return f.event(f.first).at("color").is_null() && f.event(f.second).at("color").is_null(); }));
	f.app.call("history.redo");
	REQUIRE(f.app.waitUntil([&] { return f.color(f.first) == chosen && f.color(f.second) == chosen; }));
}

TEST_CASE("audio part colors follow their track until overridden and reset follows it again", "[ui]")
{
	Fixture f({1024, 600});
	f.app.call("track.set", {{"track", f.track}, {"color", "#112233"}});
	f.app.call("event.set", {{"events", {f.second}}, {"color", "#445566"}});
	f.open();
	CHECK(f.color(f.first) == "#112233");
	CHECK(f.color(f.second) == "#445566");
	f.app.call("track.set", {{"track", f.track}, {"color", "#778899"}});
	REQUIRE(f.app.waitUntil([&] { return f.color(f.first) == "#778899"; }));
	CHECK(f.color(f.second) == "#445566");
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	f.chooseColor("");
	REQUIRE(f.app.waitUntil([&] { return f.color(f.second) == "#778899"; }));
	CHECK(f.event(f.second).at("color").is_null());
	f.click(f.at(0.75, 1));
	f.selects({});
	CHECK(f.ownBackground(f.second));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.color(f.second) == "#445566"; }));
	f.app.call("history.redo");
	REQUIRE(f.app.waitUntil([&] { return f.color(f.second) == "#778899"; }));
	f.app.call("track.set", {{"track", f.track}, {"color", nullptr}});
	REQUIRE(f.app.waitUntil([&] { return f.color(f.first).empty() && f.color(f.second).empty(); }));
	CHECK(!f.ownBackground(f.first));
	CHECK(!f.ownBackground(f.second));
}

TEST_CASE("audio part colors keep theme selection mute and inactive looks", "[ui]")
{
	Fixture f({1024, 600});
	f.app.call("track.set", {{"track", f.track}, {"color", "#112233"}});
	f.app.call("event.set", {{"events", {f.first}}, {"color", "#445566"}});
	f.app.call("event.set", {{"events", {f.second}}, {"mute", true}});
	f.open();
	CHECK(f.ownBackground(f.first));
	CHECK(!f.ownBackground(f.second));
	CHECK(f.color(f.second) == "#112233");
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	CHECK(f.color(f.first) == "#445566");
	CHECK(!f.ownBackground(f.first));
	f.click(f.at(0.75, 1));
	f.selects({});
	CHECK(f.ownBackground(f.first));
	f.addOtherPart();
	f.openParts({f.part, f.other});
	f.editOtherPartOnly();
	CHECK(!f.ownBackground(f.first));
	CHECK(f.color(f.first) == "#445566");
	CHECK(f.elements(".ape-colors[disabled]").size() == 1);
}

TEST_CASE("audio part colors switch between named colors and swatches without undo steps", "[ui]")
{
	Fixture f({1024, 600});
	f.app.call("project.set",
		{{"colors",
			{{{"name", "Warm <tone>"}, {"color", "#d04020"}}, {{"name", "Cool & blue"}, {"color", "#2050b0"}}}}});
	f.open();
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	const size_t before = f.steps();
	f.click(of(".ape-colors"));
	const std::string menu = "#ape-color-menu-window";
	const std::string item = menu + " menuitem[color=\"#d04020\"]";
	REQUIRE(f.app.waitUntil([&] { return f.elements(item).at(0).value("visible", false); }));
	CHECK(f.has(menu, "swatches"));
	CHECK(f.elements(item).at(0).at("attributes").at("title") == "Warm <tone>");
	f.app.call("settings.set", {{"key", "ui.selectColorsByName"}, {"value", true}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(menu, "swatches"); }));
	CHECK(f.elements(item).at(0).at("text") == "Warm <tone>");
	CHECK(!f.elements(item).at(0).at("attributes").contains("title"));
	f.app.call("settings.set", {{"key", "ui.selectColorsByName"}, {"value", false}});
	REQUIRE(f.app.waitUntil([&] { return f.has(menu, "swatches"); }));
	CHECK(f.steps() == before);
}

TEST_CASE("audio part colors refresh the open palette from the project's color set", "[ui]")
{
	Fixture f({1024, 600});
	f.open();
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	f.click(of(".ape-colors"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#ape-color-menu-window menuitem[color]").size() == 17; }));
	f.app.call("project.set",
		{{"colors", {{{"name", "One"}, {"color", "#123456"}}, {{"name", "Two"}, {"color", "#abcdef"}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#ape-color-menu-window menuitem[color]").size() == 3; }));
	f.click(of("#ape-color-menu-window menuitem[color=\"#abcdef\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.color(f.first) == "#abcdef"; }));
}

TEST_CASE("audio part colors use the current editable selection when an open palette is clicked", "[ui]")
{
	Fixture f({1024, 600});
	f.addOtherPart();
	f.openParts({f.part, f.other});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 3; }));
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	f.click(of(".ape-colors"));
	const std::string chosen = f.app.call("project.get").at("colors").at(0).at("color").get<std::string>();
	const std::string item = "#ape-color-menu-window menuitem[color=\"" + chosen + "\"]";
	REQUIRE(f.app.waitUntil([&] { return f.elements(item).at(0).value("visible", false); }));
	f.editOtherPartOnly();
	const size_t before = f.steps();
	f.click(of(item));
	f.app.call("engine.version");
	CHECK(f.event(f.first).at("color").is_null());
	CHECK(f.app.call("project.get").at("tracks").at(0).at("color").is_null());
	CHECK(f.steps() == before);
	f.app.call("editor.set", {{"editor", "window"}, {"eventSelection", {f.third}}});
	f.selects({f.third});
	f.chooseColor(chosen);
	f.knows(f.third, [&](const Json& event) { return event.at("color") == chosen; });
	CHECK(f.event(f.first).at("color").is_null());
}

TEST_CASE("audio part colors palettes in the lower zone and editor window keep their selections", "[ui]")
{
	Fixture f({1024, 600});
	f.open();
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	f.app.keys().run("window.lowerZoneEditor", Json::object(), f.app.main(), nullptr);
	f.app.call("editor.set", {{"editor", "lower"}, {"eventSelection", {f.second}}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.app.ui().dom(std::nullopt, "#lower-zone .ape-colors", 0).at("elements");
			return found.size() == 1 && !found.at(0).at("attributes").contains("disabled");
		}));
	const std::string chosen = f.app.call("project.get").at("colors").at(0).at("color").get<std::string>();
	f.app.ui().click(std::nullopt, of("#lower-zone .ape-colors"), ui::MouseButton::Left, 1, {});
	const std::string item = "#ape-color-menu-lower menuitem[color=\"" + chosen + "\"]";
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.ui().dom(std::nullopt, item, 0).at("elements").at(0).value("visible", false); }));
	f.app.ui().click(std::nullopt, of(item), ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("color") == chosen; }));
	CHECK(f.event(f.first).at("color").is_null());
	f.selects({f.first});
	CHECK(f.app.call("editor.get", {{"editor", "lower"}}).at("eventSelection") == Json::array({f.second}));
	CHECK(f.app.ui().dom(std::nullopt, "#color-menu", 0).at("elements").size() == 1);
}

TEST_CASE("audio part colors remove their palette when the lower zone changes content", "[ui]")
{
	Fixture f({1024, 600});
	f.open();
	const uint64_t midi = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t part =
		f.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", time::g_ticksPerQuarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", {f.part}}});
	const auto count = [&] { return f.app.ui().dom(std::nullopt, "#ape-color-menu-lower", 0).at("elements").size(); };
	REQUIRE(f.app.waitUntil([&] { return count() == 1; }));
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", {part}}});
	REQUIRE(f.app.waitUntil([&] { return count() == 0; }));
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", {f.part}}});
	REQUIRE(f.app.waitUntil([&] { return count() == 1; }));
}

TEST_CASE("audio part rectangle selects touched events on release in both directions", "[ui]")
{
	const bool reverse = GENERATE(false, true);
	const int height = GENERATE(600, 684);
	CAPTURE(reverse, height);
	Fixture f({1024, height});
	f.open();
	REQUIRE(f.elements(".ape-rectangle").size() == 1);
	const Json original = f.events();
	const size_t before = f.steps();
	const ui::Target from = reverse ? f.at(1.75, 0) : f.at(0.75, 1);
	const ui::Target to = reverse ? f.at(1.25, 1) : f.at(1.25, 0);
	f.press(from);
	f.moveTo(to);
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	CHECK(f.selection().empty());
	CHECK(f.events() == original);
	const Json rectangle = f.box(".ape-rectangle");
	CHECK(rectangle.at("width").get<double>() > 10.0);
	CHECK(rectangle.at("height").get<double>() > 10.0);
	f.release();
	f.selects({f.second});
	CHECK(!f.has(".ape-rectangle", "shown"));
	CHECK(f.events() == original);
	CHECK(f.steps() == before);
}

TEST_CASE("audio part rectangle modifiers add touched events without toggling existing ones", "[ui]")
{
	const std::string modifier = GENERATE("shift", "ctrl", "meta");
	CAPTURE(modifier);
	Fixture f({1024, 600});
	f.open();
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	f.drag(f.at(0.75, 1), f.at(1.25, 0), {modifier});
	f.selects({f.first, f.second});
	f.drag(f.at(0.75, 1), f.at(0.25, 0), {modifier});
	f.selects({f.first, f.second});
}

TEST_CASE("audio part rectangle keeps empty clicks and subthreshold movement as clicks", "[ui]")
{
	Fixture f({1024, 600});
	f.open();
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	f.click(f.at(0.75, 1), 1, {"shift"});
	f.selects({f.second});
	const ui::Target from = f.at(0.75, 1);
	const ui::Point point = pointOf(from);
	f.press(from);
	f.moveTo({"", 0, ui::Point{point.x + 1, point.y + 1}});
	CHECK(!f.has(".ape-rectangle", "shown"));
	f.release();
	f.selects({});
}

TEST_CASE("audio part rectangle only selects events in editable parts", "[ui]")
{
	const bool activeOnly = GENERATE(false, true);
	Fixture f({1024, 600});
	f.addOtherPart();
	f.openParts({f.part, f.other});
	if (activeOnly)
		f.editOtherPartOnly();
	else
		REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 3; }));
	f.drag(f.at(0.1, 1, 3.5), f.at(3.4, 0, 3.5));
	f.selects(activeOnly ? std::vector<uint64_t>{f.third} : std::vector<uint64_t>{f.first, f.second, f.third});
}

TEST_CASE("audio part rectangle cancellation drops the unfinished selection", "[ui]")
{
	const std::string how = GENERATE("escape", "replacement", "leave");
	CAPTURE(how);
	Fixture f({1024, 600});
	f.open();
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	const size_t before = f.steps();
	f.press(f.at(0.75, 1), Rml::Input::KM_SHIFT);
	f.moveTo(f.at(1.25, 0), Rml::Input::KM_SHIFT);
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	if (how == "escape")
		f.app.ui().key(f.window, "Escape");
	else if (how == "replacement")
		f.press(f.spare()); // the earlier mouseup was lost
	else
		f.moveTo(f.outside());
	f.release();
	f.selects({f.first});
	CHECK(!f.has(".ape-rectangle", "shown"));
	CHECK(f.steps() == before);
}

TEST_CASE("audio part rectangle follows current event geometry after external changes", "[ui]")
{
	Fixture f({1024, 600});
	f.open();
	f.press(f.at(0.75, 1));
	f.moveTo(f.at(1.25, 0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	f.app.call("event.split", {{"events", {f.second}}, {"positions", {9 * g_second / 8}}});
	uint64_t added = 0;
	for (const Json& event : f.events())
		if (event.at("id") != f.first && event.at("id") != f.second)
			added = event.at("id").get<uint64_t>();
	REQUIRE(added != 0);
	f.app.call("event.move", {{"events", {f.second}}, {"delta", 3 * g_second / 5}});
	f.knows(f.second, [](const Json& event) { return event.at("position") == 8 * g_second / 5; });
	REQUIRE(f.app.waitUntil([&] { return f.elements(eventSelector(added)).size() == 1; }));
	const size_t before = f.steps();
	f.release();
	f.selects({added});
	CHECK(f.steps() == before);
}

TEST_CASE("audio part rectangle mute commits once and preserves already muted events and selection", "[ui]")
{
	Fixture f({1024, 600});
	f.app.call("event.set", {{"events", {f.second}}, {"mute", true}});
	f.open();
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	f.tool("mute");
	const size_t before = f.steps();
	f.press(f.at(1.75, 1));
	f.moveTo(f.at(0.25, 0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	CHECK(!f.event(f.first).at("mute").get<bool>());
	CHECK(f.steps() == before);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("mute") == true; }));
	CHECK(f.event(f.second).at("mute") == true);
	f.selects({f.first});
	CHECK(f.steps() == before + 1);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("mute") == false; }));
	CHECK(f.event(f.second).at("mute") == true);
}

TEST_CASE("audio part rectangle mute starts on an event and defers its click toggle until release", "[ui]")
{
	Fixture f({1024, 600});
	f.open();
	f.tool("mute");
	const size_t before = f.steps();
	f.press(f.at(0.25, 0));
	CHECK(f.event(f.first).at("mute") == false);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("mute") == true; }));
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(1.75, 1));
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("mute") == true; }));
	CHECK(f.event(f.first).at("mute") == true);
	CHECK(f.steps() == before + 2);
}

TEST_CASE("audio part rectangle mute skips inactive parts and empty rectangles add no undo step", "[ui]")
{
	Fixture f({1024, 600});
	f.addOtherPart();
	f.openParts({f.part, f.other});
	f.editOtherPartOnly();
	f.tool("mute");
	const size_t before = f.steps();
	f.drag(f.at(0.1, 1, 3.5), f.at(3.4, 0, 3.5));
	f.knows(f.third, [](const Json& event) { return event.at("mute") == true; });
	CHECK(f.event(f.first).at("mute") == false);
	CHECK(f.event(f.second).at("mute") == false);
	CHECK(f.steps() == before + 1);
	f.drag(f.at(0.1, 1, 3.5), f.at(3.4, 1, 3.5));
	CHECK(f.steps() == before + 1);
}

TEST_CASE("audio part rectangle selection is independent in the lower zone", "[ui]")
{
	Fixture f({1024, 600});
	f.open();
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	f.app.keys().run("window.lowerZoneEditor", Json::object(), f.app.main(), nullptr);
	const auto elements = [&](const std::string& selector)
	{ return f.app.ui().dom(std::nullopt, "#lower-zone " + selector, 0).at("elements"); };
	REQUIRE(f.app.waitUntil([&] { return elements(".ape-event").size() == 2; }));
	const Json display = elements(".ape-display").at(0).at("box");
	// Near a lane's top: the toolbar takes two rows in the lower zone, which leaves the body so low that the second
	// lane's middle is scrolled out of it.
	const auto at = [&](double seconds, int lane)
	{
		const Json row = elements(".ape-lane[lane=\"" + std::to_string(lane) + "\"]").at(0).at("box");
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(
						  display.at("x").get<double>() + (seconds / 2.0 * display.at("width").get<double>()))),
				static_cast<int>(std::lround(row.at("y").get<double>() + (row.at("height").get<double>() / 6.0)))}};
	};
	f.app.ui().drag(std::nullopt, at(0.75, 1), at(1.25, 0), {});
	REQUIRE(f.app.waitUntil([&]
		{ return f.app.call("editor.get", {{"editor", "lower"}}).at("eventSelection") == Json::array({f.second}); }));
	f.selects({f.first});
}

TEST_CASE("audio part rectangle uses visible part-clipped boxes and selects locked and muted events", "[ui]")
{
	Fixture f({1024, 600});
	f.addOtherPart();
	f.openParts({f.part, f.other});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 3; }));
	f.app.call("event.resize", {{"events", {f.part}}, {"edge", "end"}, {"delta", -3 * g_second / 4}});
	f.app.call("event.set", {{"events", {f.second}}, {"lock", true}, {"mute", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has(eventSelector(f.second), "clipped-end"); }));
	f.drag(f.at(1.4, 1, 3.5), f.at(1.3, 0, 3.5));
	f.selects({}); // the hidden end of the source event is not a selectable box
	f.drag(f.at(0.9, 1, 3.5), f.at(1.1, 0, 3.5));
	f.selects({f.second});
}

TEST_CASE("audio part rectangle clamps to the lanes when released over the toolbar", "[ui]")
{
	Fixture f({1024, 600});
	f.open();
	f.press(f.at(0.75, 1));
	f.moveTo(f.toolbar(f.at(1.25, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	CHECK(f.box(".ape-rectangle").at("y").get<double>() >= f.box(".ape-body").at("y").get<double>());
	f.release();
	f.selects({f.second});
}

TEST_CASE("audio part rectangle survives wheel scrolling but touch panning cancels it", "[ui]")
{
	const bool touch = GENERATE(false, true);
	Fixture f({1024, 600});
	f.app.call("event.set", {{"events", {f.second}}, {"lane", 30}});
	f.open();
	const size_t before = f.steps();
	const double top = f.box(".ape-lane[lane=\"0\"]").at("y").get<double>();
	f.context().SetDefaultScrollBehavior(Rml::ScrollBehavior::Instant, 1.0F);
	if (touch)
	{
		const ui::Point point = pointOf(f.at(0.75, 3));
		f.context().ProcessTouchStart(
			Rml::TouchList{Rml::Touch{1, {static_cast<float>(point.x), static_cast<float>(point.y)}}}, 0);
		f.context().ProcessTouchMove(
			Rml::TouchList{Rml::Touch{1, {static_cast<float>(point.x), static_cast<float>(point.y - 80)}}}, 0);
		CHECK(!f.has(".ape-rectangle", "shown"));
		f.context().ProcessTouchEnd(
			Rml::TouchList{Rml::Touch{1, {static_cast<float>(point.x), static_cast<float>(point.y - 80)}}}, 0);
	}
	else
	{
		f.press(f.at(0.75, 3));
		f.moveTo(f.at(0.25, 2));
		REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
		f.context().ProcessMouseWheel(Rml::Vector2f(0.0F, 3.0F), 0);
		CHECK(f.has(".ape-rectangle", "shown"));
		f.release();
	}
	REQUIRE(f.app.waitUntil([&] { return f.box(".ape-lane[lane=\"0\"]").at("y").get<double>() <= top - 60.0; }));
	f.selects({});
	CHECK(f.steps() == before);
}

TEST_CASE("audio part rectangle keeps its content anchor when the window changes size", "[ui]")
{
	Fixture f({1024, 600});
	f.open();
	f.press(f.at(0.75, 1));
	f.moveTo(f.at(1.25, 0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	const double left = f.box(".ape-rectangle").at("x").get<double>();
	const Rml::Vector2i dimensions = f.context().GetDimensions();
	f.context().SetDimensions({dimensions.x - 160, dimensions.y});
	f.app.shell().step(std::chrono::milliseconds(0));
	const double resized = f.box(".ape-rectangle").at("x").get<double>();
	CHECK(resized < left - 30.0);
	CHECK(std::abs(resized - pointOf(f.at(0.75, 1)).x) < 2.5);
	f.release();
	f.selects({f.second});
}

TEST_CASE("audio part resize corners preview both edges without editing until release", "[ui]")
{
	const std::string edge = GENERATE("start", "end");
	const int height = GENERATE(600, 684);
	CAPTURE(edge, height);
	Fixture f({1024, height});
	f.open();
	f.app.shell().step(std::chrono::milliseconds(0));
	f.settle();
	const std::string handle = eventSelector(f.second) + " .ape-resize-handle[edge=" + edge + "]";
	REQUIRE(f.elements(handle).size() == 1);
	REQUIRE(f.elements(handle).at(0).value("visible", false));
	const size_t before = f.steps();
	const Json original = f.event(f.second);
	const Json bounds = f.box(eventSelector(f.second));
	f.press({"", 0, f.middle(handle)});
	const ui::Target to = f.at(edge == "start" ? 0.75 : 1.75, 0);
	f.moveTo(to);
	REQUIRE(f.app.waitUntil([&] { return f.resizePreviews.load() > 0; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json now = f.box(eventSelector(f.second));
			return edge == "start" ? now.at("x").get<double>() < bounds.at("x").get<double>() - 10.0
								   : now.at("width").get<double>() > bounds.at("width").get<double>() + 10.0;
		}));
	CHECK(f.event(f.second) == original);
	CHECK(f.steps() == before);
	CHECK(f.resizePreviews.load() > 0);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("length") == 3 * g_second / 4; }));
	CHECK(f.event(f.second).at("position") == (edge == "start" ? 3 * g_second / 4 : g_second));
	CHECK(f.event(f.second).at("offset") == (edge == "start" ? 3 * g_second / 4 : g_second));
	CHECK(f.steps() == before + 1);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second) == original; }));
}

TEST_CASE("audio part resize corners support sizing that moves contents and off grid sizing", "[ui]")
{
	const std::string edge = GENERATE("start", "end");
	Fixture f({1024, 600});
	f.open();
	f.click(of(".ape-tool[ape-tool=objectSelection]"));
	REQUIRE(f.elements("menuitem[ape-sizing=moveContents]").size() == 1);
	f.click(of("menuitem[ape-sizing=moveContents]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".audio-part-editor[sizing=moveContents]").size() == 1; }));
	f.snapOff();
	const std::string handle = eventSelector(f.second) + " .ape-resize-handle[edge=" + edge + "]";
	const ui::Point from = f.middle(handle);
	const double desired = edge == "start" ? 1.19 : 1.69;
	const ui::Target to = f.at(desired, 0);
	f.drag({"", 0, from}, to);
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("length") != g_second / 2; }));
	const Json result = f.event(f.second);
	const bool start = edge == "start";
	const int64_t delta =
		start ? result.at("position").get<int64_t>() - g_second : result.at("length").get<int64_t>() - (g_second / 2);
	CHECK(std::abs(delta - std::llround(0.19 * g_second)) < 600);
	CHECK(result.at("position") == g_second + (start ? delta : 0));
	CHECK(result.at("length") == (g_second / 2) + (start ? -delta : delta));
	CHECK(result.at("offset") == g_second - (start ? 0 : delta));
}

TEST_CASE("audio part resize nudge buttons use the chosen sizing mode", "[ui]")
{
	const std::string action = GENERATE("startRight", "endRight");
	CAPTURE(action);
	Fixture f({1024, 600});
	f.app.call("snap.set", {{"format", "seconds"}, {"grid", "100ms"}, {"on", false}});
	f.open();
	f.click(of(".ape-tool[ape-tool=objectSelection]"));
	f.click(of("menuitem[ape-sizing=moveContents]"));
	f.click(of(".ape-nudge-toggle"));
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	f.click(of(".ape-nudge[ape-nudge=" + action + "]"));
	const bool start = action == "startRight";
	const int64_t length = (g_second / 2) + (start ? -4800 : 4800);
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("length") == length; }));
	CHECK(f.event(f.second).at("position") == g_second + (start ? 4800 : 0));
	CHECK(f.event(f.second).at("offset") == g_second - (start ? 0 : 4800));
}

TEST_CASE("audio part resize applies to the selected editable events and clamps to the clip", "[ui]")
{
	Fixture f({1024, 600});
	f.open();
	f.click(of(eventSelector(f.first)));
	f.click(of(eventSelector(f.second)), 1, {"shift"});
	f.selects({f.first, f.second});
	const size_t before = f.steps();
	const std::string handle = eventSelector(f.second) + " .ape-resize-handle[edge=end]";
	REQUIRE(f.elements(handle).at(0).value("visible", false));
	f.drag({"", 0, f.middle(handle)}, f.at(1.75, 0));
	const bool resized = f.app.waitUntil([&] { return f.event(f.first).at("length") == 3 * g_second / 4; });
	INFO(f.events().dump());
	INFO(f.ran("event.resize").dump());
	REQUIRE(resized);
	CHECK(f.event(f.second).at("length") == 3 * g_second / 4);
	CHECK(f.steps() == before + 1);
	f.settle();
	f.click(f.spare());
	f.click(f.at(1.9, 1));
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	f.drag({"", 0, f.middle(handle)}, f.outside());
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("length") == g_second; }));
	CHECK(f.event(f.second).at("offset") == g_second);
}

TEST_CASE("audio part resize cancels with Escape and when a later press replaces a lost release", "[ui]")
{
	const bool escape = GENERATE(false, true);
	Fixture f({1024, 600});
	f.open();
	const size_t resizedBefore = f.ran("event.resize").size();
	const Json original = f.event(f.second);
	const size_t before = f.steps();
	const std::string handle = eventSelector(f.second) + " .ape-resize-handle[edge=end]";
	REQUIRE(f.elements(handle).size() == 1);
	f.press({"", 0, f.middle(handle)});
	f.moveTo(f.at(1.75, 0));
	REQUIRE(f.app.waitUntil([&] { return f.resizePreviews.load() > 0; }));
	if (escape)
	{
		f.app.ui().key(f.window, "Escape");
		f.release();
	}
	else
	{
		f.moveTo(f.outside());
		// A later press has to cancel an unfinished gesture even if no mouseup was delivered.
		f.press(f.spare());
		f.release();
	}
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().binding().waiting("event.previewResize") == 0; }));
	CHECK(f.event(f.second) == original);
	CHECK(f.steps() == before);
	CHECK(f.ran("event.resize").size() == resizedBefore);
}

TEST_CASE("audio part resize follows external edits and stops when the pressed event is removed", "[ui]")
{
	const bool remove = GENERATE(false, true);
	Fixture f({1024, 600});
	f.open();
	const size_t resizedBefore = f.ran("event.resize").size();
	const std::string handle = eventSelector(f.second) + " .ape-resize-handle[edge=end]";
	REQUIRE(f.elements(handle).size() == 1);
	f.press({"", 0, f.middle(handle)});
	f.moveTo(f.at(1.75, 0));
	if (remove)
	{
		f.app.call("event.remove", {{"events", {f.second}}});
		REQUIRE(f.app.waitUntil([&] { return f.elements(eventSelector(f.second)).empty(); }));
	}
	else
	{
		f.app.call("event.move", {{"events", {f.second}}, {"delta", g_second / 8}});
		f.knows(f.second, [](const Json& event) { return event.at("position") == 9 * g_second / 8; });
	}
	f.release();
	if (remove)
	{
		CHECK(f.ran("event.resize").size() == resizedBefore);
	}
	else
	{
		REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("length") == 5 * g_second / 8; }));
		CHECK(f.event(f.second).at("position") == 9 * g_second / 8);
	}
}

TEST_CASE("audio part resize coalesces previews and rejects answers to cancelled gestures", "[ui]")
{
	const bool cancel = GENERATE(false, true);
	test::CommandHolds holds;
	Fixture f({1024, 600});
	const test::ReleaseHolds releaseHolds{holds};
	f.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(f.app.engine(), "holder");
	f.open();
	const size_t resizedBefore = f.ran("event.resize").size();
	const ui::EngineBinding& binding = f.app.appUi().binding();
	REQUIRE(f.app.waitUntil([&] { return binding.waiting("project.get") == 0 && binding.waiting("editor.get") == 0; }));
	const std::string handle = eventSelector(f.second) + " .ape-resize-handle[edge=end]";
	REQUIRE(f.elements(handle).size() == 1);
	f.press({"", 0, f.middle(handle)});
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	for (const double seconds : {1.7, 1.8, 1.9})
		f.moveTo(f.at(seconds, 0));
	CHECK(binding.waiting("event.previewResize") == 1);
	if (cancel)
		f.app.ui().key(f.window, "Escape");
	holds.release(1);
	REQUIRE(f.app.waitUntil([&] { return binding.waiting("event.previewResize") == 0; }));
	f.release();
	if (cancel)
	{
		CHECK(f.event(f.second).at("length") == g_second / 2);
		CHECK(f.ran("event.resize").size() == resizedBefore);
	}
	else
	{
		REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("length") == 7 * g_second / 8; }));
		CHECK(f.resizePreviews.load() == 2);
	}
}

TEST_CASE("audio part resize previews draw the new waveform span and restore it on cancellation", "[ui]")
{
	Fixture f({1024, 600});
	f.open();
	const size_t resizedBefore = f.ran("event.resize").size();
	const std::string handle = eventSelector(f.second) + " .ape-resize-handle[edge=end]";
	REQUIRE(f.elements(handle).size() == 1);
	f.press({"", 0, f.middle(handle)});
	f.moveTo(f.at(1.75, 0));
	const auto waveEndsAt = [&](double end)
	{
		// Secondary windows are not painted automatically under Xvfb; explicitly draw before checking a canvas.
		f.app.ui().screenshot(f.window, of(".ape-display"));
		Rml::ElementList waves;
		f.context().GetDocument(0)->QuerySelectorAll(waves, ".ape-waveforms waveform");
		return std::any_of(waves.begin(), waves.end(),
			[&](const Rml::Element* element)
			{
				const auto* wave = dynamic_cast<const ui::Waveform*>(element);
				return wave != nullptr && wave->builds() > 0 && !wave->channels().empty() &&
					std::abs(wave->span().start - 1.0) < 0.01 && std::abs(wave->span().end() - end) < 0.01;
			});
	};
	REQUIRE(f.app.waitUntil([&] { return waveEndsAt(1.75); }));
	f.app.ui().key(f.window, "Escape");
	f.release();
	REQUIRE(f.app.waitUntil([&] { return waveEndsAt(1.5); }));
	CHECK(f.ran("event.resize").size() == resizedBefore);
}

TEST_CASE("audio part resize corners stay hidden for locked narrow inactive or clipped events", "[ui]")
{
	const std::string state = GENERATE("locked", "narrow", "inactive", "clipped");
	CAPTURE(state);
	Fixture f({1024, 600});
	if (state == "locked")
		f.app.call("event.set", {{"events", {f.second}}, {"lock", true}});
	if (state == "narrow")
		f.app.call("event.resize", {{"events", {f.second}}, {"edge", "end"}, {"delta", 100 - (g_second / 2)}});
	f.open();
	if (state == "inactive")
	{
		f.addOtherPart();
		f.openParts({f.part, f.other});
		f.editOtherPartOnly();
	}
	if (state == "clipped")
	{
		f.app.call("event.resize", {{"events", {f.part}}, {"edge", "end"}, {"delta", -3 * g_second / 4}});
		REQUIRE(f.app.waitUntil([&] { return f.has(eventSelector(f.second), "clipped-end"); }));
	}
	const std::string handle = eventSelector(f.second) + " .ape-resize-handle[edge=end]";
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements(handle);
			return found.empty() || !found.at(0).value("visible", true);
		}));
}

TEST_CASE("audio part resize also works in the lower zone with an independent sizing mode", "[ui]")
{
	Fixture f({1024, 600});
	f.open();
	f.click(of(".ape-tool[ape-tool=objectSelection]"));
	f.click(of("menuitem[ape-sizing=moveContents]"));
	f.app.keys().run("window.lowerZoneEditor", Json::object(), f.app.main(), nullptr);
	const std::string handle = "#lower-zone " + eventSelector(f.second) + " .ape-resize-handle[edge=end]";
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.app.ui().dom(std::nullopt, handle, 0).at("elements");
			return !found.empty() && found.at(0).value("visible", false);
		}));
	const Json display = f.app.ui().dom(std::nullopt, "#lower-zone .ape-display", 0).at("elements").at(0).at("box");
	const Json corner = f.app.ui().dom(std::nullopt, handle, 0).at("elements").at(0).at("box");
	const ui::Point to{
		static_cast<int>(std::lround(display.at("x").get<double>() + (display.at("width").get<double>() * 0.875))),
		static_cast<int>(std::lround(corner.at("y").get<double>() + (corner.at("height").get<double>() / 2.0)))};
	f.app.ui().drag(std::nullopt, of(handle), {"", 0, to}, {});
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("length") == 3 * g_second / 4; }));
	CHECK(f.event(f.second).at("position") == g_second);
	CHECK(f.elements(".audio-part-editor[sizing=moveContents]").size() == 1);
}

TEST_CASE("Open Audio Part Editor opens selected audio parts in the audio part editor", "[ui]")
{
	Fixture f;
	const auto keys = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	f.open();
	CHECK(f.view().at("content") == "audioPart");
	CHECK(f.view().at("parts") == Json::array({f.part}));
	// The events at their time on their lane, with one more lane to move them onto, and a waveform each.
	CHECK(f.elements(".ape-lane").size() == 2);
	const Json shown = f.box(".ape-display");
	const Json later = f.box(eventSelector(f.second));
	CHECK(std::abs(later.at("x").get<double>() - shown.at("x").get<double>() - (shown.at("width").get<double>() / 2)) <=
		1.5);
	CHECK(std::abs(later.at("width").get<double>() - (shown.at("width").get<double>() / 4)) <= 1.5);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-waveforms waveform").size() == 2; }));
	CHECK(f.elements(".editor-part").size() == 1);
	CHECK(f.has(".ape-info", "empty"));
	// The Visibility tab lists the audio track, whose part shows, and not the MIDI track.
	const std::string row = ".editor-visibility-track[track=\"" + std::to_string(f.track) + "\"]";
	REQUIRE(f.app.waitUntil([&] { return f.elements(".editor-visibility-track").size() == 1; }));
	CHECK(f.has(row + " .editor-visibility-check", "checked"));
	CHECK(f.elements(".editor-visibility-track[track=\"" + std::to_string(keys) + "\"]").empty());

	// Closed, the Audio menu's Open Audio Part Editor opens it again (p. 692), and the lower zone's editor takes the
	// selected audio parts too.
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.keys().run("audio.openPartEditor", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() != nullptr; }));
	f.app.keys().run("window.lowerZoneEditor", Json::object(), f.app.main(), nullptr);
	REQUIRE(
		f.app.waitUntil([&] { return f.app.call("editor.get", {{"editor", "lower"}}).at("content") == "audioPart"; }));
	// The lower zone shows the audio part editor with the part's events.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json shown = f.app.ui().dom(std::nullopt, "#lower-zone .ape-event", 0).at("elements");
			return shown.size() == 2 && shown[0].at("visible").get<bool>() && shown[1].at("visible").get<bool>();
		}));
}

TEST_CASE("the audio part editor's ruler follows the displayed time range and the project format", "[ui]")
{
	Fixture f;
	f.app.call("project.setTimeFormat", {{"timeFormat", "seconds"}});
	f.open();
	const auto rangeIs = [&](double from, double to)
	{
		const Json found = f.elements(".ape-ruler");
		if (found.empty())
			return false;
		const Json& attributes = found.at(0).at("attributes");
		return std::abs(std::stod(attributes.value("start", "-1")) - from) < 1e-6 &&
			std::abs(std::stod(attributes.value("end", "-1")) - to) < 1e-6;
	};
	REQUIRE(f.app.waitUntil([&] { return rangeIs(0.0, 2.0); }));
	CHECK(f.elements(".ape-ruler[format=seconds]").size() == 1);
	auto* ruler = dynamic_cast<ui::Ruler*>(f.context().GetDocument(0)->QuerySelector(".ape-ruler"));
	REQUIRE(ruler != nullptr);
	// The ruler builds its geometry when a frame is drawn: draw one, as a screenshot does.
	f.app.ui().screenshot(f.window, {});
	REQUIRE(f.app.waitUntil([&] { return ruler->builds() > 0; }));

	// An event outside its part extends both the display and the ruler. Undo restores their range.
	f.app.call("event.move", {{"events", {f.second}}, {"delta", 2 * g_second}});
	REQUIRE(f.app.waitUntil([&] { return rangeIs(0.0, 3.5); }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return rangeIs(0.0, 2.0); }));
	f.app.call("event.move", {{"events", {f.part}}, {"delta", 5 * g_second}});
	REQUIRE(f.app.waitUntil([&] { return rangeIs(5.0, 7.0); }));
	f.app.call("project.setTimeFormat", {{"timeFormat", "samples"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-ruler[format=samples]").size() == 1; }));
	// The grid already uses the next primary format, so that change emits no snap.changed or history.changed. A
	// later selection can hand the framework's cached project on again; it mustn't restore the old primary format.
	f.app.call("snap.set", {{"format", "userFrames"}});
	REQUIRE(f.app.waitUntil([&] { return f.audioPartEditor()->project().at("snap").at("format") == "userFrames"; }));
	f.app.call("project.setTimeFormat", {{"timeFormat", "userFrames"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-ruler[format=userFrames]").size() == 1; }));
	f.app.call("editor.set", {{"editor", "window"}, {"eventSelection", {f.first}}});
	f.selects({f.first});
	CHECK(f.elements(".ape-ruler[format=userFrames]").size() == 1);
}

TEST_CASE("the audio part editor's ruler stays aligned with the lanes beside a scrollbar and after resizing", "[ui]")
{
	Fixture f;
	f.open();
	const auto aligned = [&]
	{
		const Json rulers = f.elements(".ape-ruler");
		if (rulers.empty())
			return false;
		const Json ruler = rulers.at(0).at("box");
		const Json display = f.box(".ape-display");
		return std::abs(ruler.at("x").get<double>() - display.at("x").get<double>()) <= 1.0 &&
			std::abs(ruler.at("width").get<double>() - display.at("width").get<double>()) <= 1.0;
	};
	REQUIRE(f.app.waitUntil(aligned));
	f.app.call("event.set", {{"events", {f.second}}, {"lane", 30}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-lane").size() == 32; }));
	REQUIRE(f.app.waitUntil(aligned));
	const double before = f.box(".ape-ruler").at("width").get<double>();
	const Rml::Vector2i dimensions = f.context().GetDimensions();
	f.context().SetDimensions({dimensions.x - 200, dimensions.y});
	REQUIRE(f.app.waitUntil([&] { return f.box(".ape-ruler").at("width").get<double>() < before - 100; }));
	REQUIRE(f.app.waitUntil(aligned));
	f.app.call("event.set", {{"events", {f.second}}, {"lane", 0}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-lane").size() == 2; }));
	REQUIRE(f.app.waitUntil(aligned));
}

TEST_CASE("the audio part editor's ruler offers separate time formats without changing the project", "[ui]")
{
	Fixture f;
	f.open();
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	const size_t steps = f.steps();
	for (const char* format : {"seconds", "timecode", "samples", "userFrames", "barsBeats"})
	{
		INFO(format);
		f.click(of(".ape-ruler-format"));
		const std::string choice = std::string("menuitem[ape-format=") + format + "]";
		REQUIRE(f.app.waitUntil([&] { return f.elements(choice).at(0).value("visible", false); }));
		f.click(of(choice));
		REQUIRE(
			f.app.waitUntil([&] { return f.elements(std::string(".ape-ruler[format=") + format + "]").size() == 1; }));
		CHECK(f.has(choice, "checked"));
		const ui::TimeFormat chosen = ui::timeFormatFromName(format).value_or(ui::TimeFormat::BarsBeats);
		const ui::TimeContext time = ui::projectTime(f.app.call("project.get"));
		CHECK(f.value("start") == ui::formatTime(chosen, 1.0, time));
		CHECK(f.value("end") == ui::formatTime(chosen, 1.5, time));
		CHECK(f.value("length") == ui::formatLength(chosen, 1.0, 1.5, time));
		CHECK(f.app.call("project.get").at("timeFormat") == "barsBeats");
	}
	CHECK(f.steps() == steps);
	// An unrelated project answer keeps the choice. A new primary format applies to all windows (p. 69).
	f.app.call("audioEvent.set", {{"event", f.first}, {"volume", -3.0}});
	REQUIRE(
		f.app.waitUntil([&] { return f.audioPartEditor()->project().at("audioEvents").at(0).at("volume") == -3.0; }));
	CHECK(f.elements(".ape-ruler[format=barsBeats]").size() == 1);
	f.app.call("project.setTimeFormat", {{"timeFormat", "seconds"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-ruler[format=seconds]").size() == 1; }));
}

TEST_CASE("the audio part editor's info line reads edits in its ruler format", "[ui]")
{
	Fixture f;
	f.open();
	f.click(of(eventSelector(f.first)));
	f.click(of(eventSelector(f.second)), 1, {"shift"});
	f.selects({f.first, f.second});
	f.click(of(".ape-ruler-format"));
	f.click(of("menuitem[ape-format=samples]"));
	REQUIRE(f.app.waitUntil([&] { return f.value("length") == "24000"; }));
	f.click(of(".ape-info textdisplay[field=start]"), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "12000");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == 12000; }));
	CHECK(f.event(f.second).at("position") == 60000);
	REQUIRE(f.app.waitUntil([&] { return f.value("start") == "12000"; }));
	f.click(of(".ape-info textdisplay[field=length]"), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "30000");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("length") == 30000; }));
	CHECK(f.event(f.second).at("length") == 30000);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.value("length") == "24000"; }));
}

TEST_CASE("the audio part editor's info line and ruler use the user frame rate setting", "[ui]")
{
	Fixture f;
	f.open();
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	f.click(of(".ape-ruler-format"));
	f.click(of("menuitem[ape-format=userFrames]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-ruler[format=userFrames]").size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return f.value("end") == "00:00:00:15"; }));
	CHECK(f.value("length") == "00:00:00:15");

	// At 24 fps the half second is twelve frames.
	f.app.call("settings.set", {{"key", "transport.userFramesPerSecond"}, {"value", 24}});
	REQUIRE(f.app.waitUntil([&] { return f.value("end") == "00:00:00:12"; }));
	CHECK(f.value("length") == "00:00:00:12");
}

TEST_CASE("the audio part editor's ruler context menu can set the primary time format", "[ui]")
{
	Fixture f;
	f.open();
	f.app.keys().run("window.lowerZoneEditor", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.ui().dom(std::nullopt, "#lower-zone .ape-ruler", 0).at("elements").size() == 1; }));
	f.app.ui().click(f.window, of(".ape-ruler"), ui::MouseButton::Right, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.elements("menuitem[ape-format=samples]").at(0).value("visible", false); }));
	f.click(of("menuitem[ape-format=samples]"), 1, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("timeFormat") == "samples"; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.ui().dom(std::nullopt, "#lower-zone .ape-ruler[format=samples]", 0).at("elements").size() == 1;
		}));
	CHECK(f.elements(".ape-ruler[format=samples]").size() == 1);
}

TEST_CASE("Show Hide Info in the audio part editor keeps its selection and updates the hidden info line", "[ui]")
{
	Fixture f;
	f.open();
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	const size_t steps = f.steps();
	REQUIRE(f.elements(".ape-info").at(0).value("visible", false));
	f.click(of(".ape-info-toggle"));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(".ape-info").at(0).value("visible", true); }));
	CHECK(!f.has(".ape-info-toggle", "checked"));
	CHECK(f.steps() == steps);
	CHECK(f.selection() == std::vector<uint64_t>{f.first});
	f.app.call("editor.set", {{"editor", "window"}, {"eventSelection", {f.second}}});
	f.selects({f.second});
	f.click(of(".ape-info-toggle"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-info").at(0).value("visible", false); }));
	CHECK(f.has(".ape-info-toggle", "checked"));
	CHECK(f.value("start") == "0001.03.01.000");
}

TEST_CASE("the audio part editor's window and lower zone have independent info lines and ruler formats", "[ui]")
{
	Fixture f;
	f.open();
	f.click(of(".ape-info-toggle"));
	f.click(of(".ape-ruler-format"));
	f.click(of("menuitem[ape-format=seconds]"));
	f.app.keys().run("window.lowerZoneEditor", Json::object(), f.app.main(), nullptr);
	const auto lower = [&](const std::string& selector)
	{ return f.app.ui().dom(std::nullopt, "#lower-zone " + selector, 0).at("elements"); };
	REQUIRE(f.app.waitUntil([&] { return lower(".ape-ruler[format=barsBeats]").size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return lower(".ape-info").at(0).value("visible", false); }));
	CHECK(!f.elements(".ape-info").at(0).value("visible", true));
	CHECK(f.elements(".ape-ruler[format=seconds]").size() == 1);
	f.app.ui().click(std::nullopt, of("#lower-zone .ape-info-toggle"), ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return !lower(".ape-info").at(0).value("visible", true); }));
	f.click(of(".ape-info-toggle"));
	CHECK(f.elements(".ape-info").at(0).value("visible", false));
	CHECK(!lower(".ape-info").at(0).value("visible", true));
}

TEST_CASE("audio part editor nudge controls reveal six buttons and follow the editable selection", "[ui]")
{
	Fixture f;
	f.open();
	REQUIRE(f.elements(".ape-nudge-settings").size() == 1);
	REQUIRE(f.elements(".ape-nudge").size() == 6);
	CHECK(!f.elements(".ape-nudge").at(0).value("visible", true));
	f.click(of(".ape-nudge-toggle"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-nudge").at(0).value("visible", false); }));
	const double infoTop = f.box(".ape-info").at("y").get<double>();
	for (const Json& button : f.elements(".ape-nudge"))
		CHECK(button.at("box").at("y").get<double>() + button.at("box").at("height").get<double>() <= infoTop + 1.0);
	CHECK(f.elements(".ape-nudge[disabled]").size() == 6);
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	CHECK(f.elements(".ape-nudge[disabled]").empty());
	f.addOtherPart();
	f.openParts({f.part, f.other});
	f.editOtherPartOnly();
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-nudge[disabled]").size() == 6; }));
}

TEST_CASE("audio part editor nudge buttons move and resize by the linked grid with snap off", "[ui]")
{
	const std::string action = GENERATE("startLeft", "startRight", "left", "right", "endLeft", "endRight");
	CAPTURE(action);
	Fixture f;
	f.app.call("snap.set", {{"format", "seconds"}, {"grid", "100ms"}, {"on", false}});
	f.open();
	REQUIRE(f.elements(".ape-nudge-toggle").size() == 1);
	f.click(of(".ape-nudge-toggle"));
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	const size_t before = f.steps();
	f.click(of(".ape-nudge[ape-nudge=" + action + "]"));
	f.app.call("engine.version");
	INFO(f.ran("event.move").dump());
	INFO(f.ran("event.resize").dump());
	INFO(f.event(f.second).dump());
	INFO(f.elements(".ape-nudge[ape-nudge=" + action + "]").dump());
	const bool left = action == "startLeft" || action == "left" || action == "endLeft";
	const int64_t delta = left ? -4800 : 4800;
	const bool start = action == "startLeft" || action == "startRight";
	const bool end = action == "endLeft" || action == "endRight";
	const int64_t position = g_second + (end ? 0 : delta);
	int64_t length = g_second / 2;
	if (start)
		length -= delta;
	else if (end)
		length += delta;
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json event = f.event(f.second);
			return event.at("position") == position && event.at("length") == length;
		}));
	CHECK(f.event(f.second).at("offset") == g_second + (start ? delta : 0));
	CHECK(f.event(f.first).at("position") == 0);
	CHECK(f.steps() == before + 1);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("length") == g_second / 2; }));
	CHECK(f.event(f.second).at("position") == g_second);
}

TEST_CASE("audio part editor nudge settings choose an independent step and follow engine changes", "[ui]")
{
	Fixture f;
	f.open();
	REQUIRE(f.elements(".ape-nudge-settings").size() == 1);
	const auto choose = [&](const std::string& selector)
	{
		f.click(of(".ape-nudge-settings"));
		REQUIRE(f.app.waitUntil([&] { return f.elements(selector).at(0).value("visible", false); }));
		f.click(of(selector));
	};
	const size_t before = f.steps();
	choose("menuitem[ape-nudge-format=samples]");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("nudge.get").at("format") == "samples"; }));
	choose("menuitem[ape-nudge-grid=10samples]");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("nudge.get").at("grids").at("samples") == "10samples"; }));
	CHECK(f.steps() == before);
	f.click(of(".ape-nudge-toggle"));
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	f.click(of(".ape-nudge[ape-nudge=right]"));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") == g_second + 10; }));
	f.app.call("nudge.set", {{"grid", "100samples"}});
	REQUIRE(f.app.waitUntil([&] { return f.has("menuitem[ape-nudge-grid=100samples]", "checked"); }));
	f.click(of(".ape-nudge[ape-nudge=right]"));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") == g_second + 110; }));
	choose("menuitem[ape-nudge-link=primary]");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("nudge.get").at("linkToPrimaryTimeFormat") == true; }));
	f.app.call("project.setTimeFormat", {{"timeFormat", "seconds"}});
	REQUIRE(f.app.waitUntil([&] { return !f.has("menuitem[ape-nudge-grid=100ms]", "hidden"); }));
	choose("menuitem[ape-nudge-link=grid]");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("nudge.get").at("linkToGrid") == true; }));
	choose("menuitem[ape-nudge-grid=10ms]");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("snap.get").at("grid") == "10ms"; }));
}

TEST_CASE("audio part editor musical nudges keep tick steps across a tempo change and stop at project start", "[ui]")
{
	Fixture f;
	f.app.call("snap.set", {{"format", "barsBeats"}, {"grid", "beat"}});
	f.app.call("tempo.add", {{"position", 0}, {"bpm", 60.0}});
	f.app.call("tempo.add", {{"position", 2 * time::g_ticksPerQuarter}, {"bpm", 120.0}, {"ramp", false}});
	f.app.call("project.set", {{"tempoTrackActive", true}});
	f.open();
	REQUIRE(f.elements(".ape-nudge-toggle").size() == 1);
	f.click(of(".ape-nudge-toggle"));
	f.click(of(eventSelector(f.first)));
	f.click(of(eventSelector(f.second)), 1, {"shift"});
	f.selects({f.first, f.second});
	f.click(of(".ape-nudge[ape-nudge=left]"));
	f.app.call("engine.version");
	CHECK(f.event(f.first).at("position") == 0);
	CHECK(f.event(f.second).at("position") == g_second);
	f.click(of(".ape-nudge[ape-nudge=right]"));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == g_second; }));
	CHECK(f.event(f.second).at("position") == 2 * g_second);
	f.click(of(".ape-nudge[ape-nudge=right]"));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == 2 * g_second; }));
	CHECK(f.event(f.second).at("position") == 5 * g_second / 2);
}

TEST_CASE("audio part editor nudge settings keep the latest choice while the engine is held", "[ui]")
{
	test::CommandHolds holds;
	Fixture f;
	const test::ReleaseHolds releaseHolds{holds};
	f.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(f.app.engine(), "holder");
	f.open();
	f.click(of(".ape-nudge-settings"));
	f.click(of("menuitem[ape-nudge-format=samples]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("nudge.get").at("format") == "samples"; }));
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	for (const char* step : {"10samples", "100samples", "1sample"})
	{
		f.click(of(".ape-nudge-settings"));
		f.click(of(std::string("menuitem[ape-nudge-grid=") + step + "]"));
		CHECK(f.has(std::string("menuitem[ape-nudge-grid=") + step + "]", "checked"));
	}
	holds.release(1);
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().binding().waiting("nudge.set") == 0; }));
	CHECK(f.has("menuitem[ape-nudge-grid=1sample]", "checked"));
	CHECK(f.app.call("nudge.get").at("grids").at("samples") == "1sample");
}

TEST_CASE(
	"the audio part editor shows the nudge and snap settings changed while the window showed another editor", "[ui]")
{
	const bool snap = GENERATE(false, true);
	CAPTURE(snap);
	Fixture f;
	f.open();
	const uint64_t midi = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t notes =
		f.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 4 * time::g_ticksPerQuarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	f.app.call("editor.set", {{"editor", "window"}, {"parts", {notes}}, {"content", "key"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor").size() == 1; }));
	// nudge.set and snap.set make no project update, and the audio part editor comes after them with the project the
	// window read before: the window reads it again, and the new editor takes the settings from that read.
	if (snap)
		f.app.call("snap.set", {{"format", "seconds"}, {"grid", "100ms"}});
	else
		f.app.call("nudge.set", {{"linkToGrid", false}, {"format", "samples"}, {"grid", "100samples"}});
	f.app.call("editor.set", {{"editor", "window"}, {"parts", {f.part}}, {"content", "audioPart"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().binding().waiting() == 0; }));
	CHECK(f.has(std::string("menuitem[ape-nudge-grid=") + (snap ? "100ms" : "100samples") + "]", "checked"));
	CHECK(f.has("menuitem[ape-nudge-link=grid]", "checked") == snap);
}

TEST_CASE("an open audio part editor follows the audio parts selected in the project window", "[ui]")
{
	Fixture f;
	f.open();
	// Another part on the track, from 3 to 4 seconds: selected in the project window, the editor shows it instead.
	const auto clip = f.event(f.first).at("clip").get<uint64_t>();
	const auto event = f.app
						   .call("audioEvent.add",
							   {{"track", f.track}, {"clip", clip}, {"position", 3 * g_second}, {"length", g_second}})
						   .at("event")
						   .at("id")
						   .get<uint64_t>();
	const auto other = f.app.call("event.toPart", {{"events", {event}}}).at("events").at(0).get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioParts").size() == 2; }));
	f.display.select({other});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("parts") == Json::array({other}); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 1; }));
	CHECK(f.elements(eventSelector(event)).size() == 1);
	// With Keep Editor Contents it stays with what it shows, while the lower zone's editor follows.
	f.app.call("editor.set", {{"editor", "window"}, {"keepContents", true}});
	f.app.keys().run("window.lowerZoneEditor", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.call("editor.get", {{"editor", "lower"}}).at("parts") == Json::array({other}); }));
	f.display.select({f.part});
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.call("editor.get", {{"editor", "lower"}}).at("parts") == Json::array({f.part}); }));
	CHECK(f.view().at("parts") == Json::array({other}));
}

TEST_CASE("the quantize commands are disabled in the audio part editor without a selected event", "[ui]")
{
	Fixture f;
	f.open();
	f.app.keys().run("window.lowerZoneEditor", Json::object(), f.app.main(), nullptr);
	REQUIRE(
		f.app.waitUntil([&] { return f.app.call("editor.get", {{"editor", "lower"}}).at("content") == "audioPart"; }));
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* editorZone = window->context().GetDocument(0)->GetElementById("main-zone");
	Rml::Element* lowerZone = f.app.main().context().GetDocument(0)->GetElementById("lower-zone");
	REQUIRE(editorZone != nullptr);
	REQUIRE(lowerZone != nullptr);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json shown = f.app.ui().dom(std::nullopt, "#lower-zone .ape-display", 0).at("elements");
			return !shown.empty() && shown[0].at("visible").get<bool>();
		}));
	for (const char* command : {"edit.quantize", "edit.resetQuantize", "edit.createGrooveQuantize"})
	{
		INFO(command);
		CHECK(!f.app.keys().canRun(command, *window, editorZone));
		CHECK(!f.app.keys().canRun(command, f.app.main(), lowerZone));
	}
	// Q there sends nothing, and the events stay where they are.
	const Json before = f.app.call("project.get").at("audioParts");
	f.app.ui().key(f.window, "Q");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.call("project.get").at("audioParts") == before);
}

TEST_CASE("the object selection tool selects events and moves them in time and across lanes", "[ui]")
{
	Fixture f;
	f.open();
	// A click selects, Shift and a click adds, a click in the empty display deselects; the info line shows the first.
	f.click(f.at(0.25, 0));
	f.selects({f.first});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-info", "empty"); }));
	CHECK(f.value("start") == "0001.01.01.000");
	CHECK(f.value("end") == "0001.02.01.000"); // half a second at 120 BPM is a beat
	CHECK(f.value("length") == "0000.01.00.000");
	f.click(f.at(1.25, 0), 1, {"shift"});
	f.selects({f.first, f.second});
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-info", "multiple"); }));
	f.click(f.at(1.75, 0));
	f.selects({});

	// A drag moves the event, snapped to the quantize grid.
	f.drag(f.at(0.25, 0), f.at(0.52, 0));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == g_second / 4; }));
	f.settle();
	// Down onto the next lane (p. 699), which makes another lane to move onto.
	f.drag(f.at(1.25, 0), f.at(1.25, 1));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("lane") == 1; }));
	f.settle();
	CHECK(f.event(f.second).at("position") == g_second);
	CHECK(f.elements(".ape-lane").size() == 3);
	// The lanes are the part's own: the project window's Show Lanes shows the track's lane the part is on, and no
	// lane for the event's lane in the part.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json events = f.display.project().at("audioEvents");
			return std::any_of(events.begin(), events.end(),
				[&](const Json& each) { return each.at("id") == f.second && each.at("lane") == 1; });
		}));
	f.display.showLanes(f.track, true);
	f.app.shell().step(std::chrono::milliseconds(0));
	std::vector<int> takes;
	for (size_t i = 0; i < f.display.laneTakes().size(); ++i)
		if (f.display.laneTracks()[i] == f.track)
			takes.push_back(f.display.laneTakes()[i]);
	CHECK(takes == std::vector<int>{-1, 0});
	f.display.showLanes(f.track, false);
	f.selects({f.second});
	// With Ctrl a drag moves across lanes only, and a click adds to the selection.
	f.drag(f.at(0.5, 0), f.at(0.9, 1), {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("lane") == 1; }));
	f.settle();
	CHECK(f.event(f.first).at("position") == g_second / 4);
	f.click(f.at(1.25, 1));
	f.selects({f.second});
	f.click(f.at(0.5, 1), 1, {"ctrl"});
	f.selects({f.first, f.second});

	// A double click on an event opens it in the sample editor.
	f.click(f.at(1.25, 1), 2);
	REQUIRE(f.app.waitUntil([&] { return f.app.call("sampleEditor.get").at("open") == true; }));
	CHECK(f.app.call("sampleEditor.get").at("event") == f.second);
	// Again, it brings the open window to the front (#2962).
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().sampleEditorWindow() != nullptr; }));
	std::vector<ui::WindowId> raised;
	f.app.shell().onRaise([&raised](ui::WindowId id) { raised.push_back(id); });
	f.click(f.at(1.25, 1), 2);
	CHECK(raised == std::vector<ui::WindowId>{f.app.appUi().sampleEditorWindowId()});
}

TEST_CASE("a click with the object selection tool selects an event off the grid without moving it", "[ui]")
{
	Fixture f;
	const int64_t offGrid = (g_second * 3) / 10; // 0.3 seconds, between sixteenths
	f.app.call("event.move", {{"events", {f.first}}, {"delta", offGrid}});
	f.open();
	f.click(f.at(0.4, 0));
	f.selects({f.first});
	// Commands from the click's release come before this one.
	f.click(f.at(1.25, 0), 1, {"shift"});
	f.selects({f.first, f.second});
	CHECK(f.event(f.first).at("position") == offGrid);
}

TEST_CASE("a view the engine answered before a click leaves the click's selection in the audio part editor", "[ui]")
{
	Fixture f;
	f.open();
	// What a request sent before the click gets, e.g. the editor.get that follows a move's project.get.
	const Json project = f.app.call("project.get");
	const Json before = f.view();
	// Without a step of the shell, so that the click's editor.set hasn't been answered when that view comes.
	f.app.ui().click(f.window, f.at(1.25, 0), ui::MouseButton::Left, 1, {});
	f.app.appUi().editorWindow()->audioPartEditor()->show(project, before);
	CHECK(f.has(eventSelector(f.second), "selected"));
	// Ctrl and a click adds to the selection the click made, not to the older one.
	f.click(f.at(0.25, 0), 1, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2; }));
}

TEST_CASE("the audio part editor shows a selection from the engine once a click's selection is answered", "[ui]")
{
	Fixture f;
	f.open();
	f.click(f.at(0.25, 0));
	f.selects({f.first});
	// Comes after the answer to the click's editor.set: results and events arrive in order.
	f.app.call("editor.set", {{"editor", "window"}, {"eventSelection", {f.second}}});
	f.selects({f.second});
	CHECK(!f.has(eventSelector(f.first), "selected"));
	f.app.call("editor.set", {{"editor", "window"}, {"eventSelection", Json::array()}});
	f.selects({});
}

TEST_CASE("the split, glue, mute and erase tools edit the events in the part", "[ui]")
{
	Fixture f;
	f.open();
	// Each tool's pointer over the lanes, as MCP's ui_windows reports it (#1857).
	const auto pointer = [&f](const ui::Target& target)
	{
		f.app.ui().move(f.window, target);
		f.app.shell().step(std::chrono::milliseconds(0));
		return f.app.ui().windows().at("cursor").get<std::string>();
	};
	CHECK(pointer(f.at(0.27, 0)).empty());
	f.tool("split");
	CHECK(pointer(f.at(0.27, 0)) == "tool-split");
	f.click(f.at(0.27, 0));
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 3; }));
	f.settle();
	CHECK(f.event(f.first).at("length") == g_second / 4); // split on the grid at a quarter second

	// The glue tool glues the second half to nothing: the next event on its lane doesn't continue it in the clip,
	// so it sends nothing the engine would refuse. The first half it glues to the second half again.
	f.tool("glue");
	CHECK(pointer(f.at(0.4, 0)) == "tool-glue");
	const size_t before = f.steps();
	f.click(f.at(0.4, 0));
	f.settle();
	CHECK(f.ran("event.glue").empty());
	CHECK(f.events().size() == 3);
	CHECK(f.steps() == before);
	f.click(f.at(0.1, 0));
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 2; }));
	f.settle();
	CHECK(f.event(f.first).at("length") == g_second / 2);
	REQUIRE(f.ran("event.glue").size() == 1);
	CHECK(!f.ran("event.glue").at(0).contains("error"));

	f.tool("mute");
	CHECK(pointer(f.at(1.25, 0)) == "tool-mute");
	f.click(f.at(1.25, 0));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("mute") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(eventSelector(f.second), "muted"); }));

	f.tool("erase");
	CHECK(pointer(f.at(1.25, 0)) == "tool-erase");
	f.click(f.at(1.25, 0));
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 1; }));
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 2; }));
	f.settle();
}

TEST_CASE("the play and scrub tools audition the part's track", "[ui]")
{
	Fixture f;
	f.open();
	ui::EngineBinding binding(f.app.engine());
	std::vector<std::string> modes;
	std::vector<uint64_t> tracks;
	const ui::Subscription subscription = binding.on("audition.changed",
		[&](const engine::Event& event)
		{
			modes.push_back(event.data.at("mode").get<std::string>());
			tracks.push_back(event.data.at("track").get<uint64_t>());
		});
	f.tool("play");
	f.app.ui().move(f.window, f.at(1.25, 0));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().windows().at("cursor") == "tool-play"); // the speaker (#1857)
	f.click(f.at(1.25, 0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return modes == std::vector<std::string>{"play", "off"};
		}));
	CHECK(tracks.front() == f.track);
	// It plays up to the end of the part clicked (p. 700).
	const Json started = f.ran("audition.start");
	REQUIRE(started.size() == 1);
	CHECK(started.at(0).at("parameters").at("end") == 2 * g_second);
	CHECK(std::abs(started.at(0).at("parameters").at("position").get<double>() - (1.25 * g_second)) < g_second / 50.0);
	f.tool("scrub");
	f.drag(f.at(0.25, 0), f.at(0.4, 0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return modes.size() >= 4 && modes[2] == "scrub" && modes.back() == "off";
		}));
}

TEST_CASE("the play tool auditions the active part from an empty spot and nothing after a part's end", "[ui]")
{
	Fixture f;
	// The second event, from 3 to 3.5 seconds, is out of its part (0 to 2 seconds): the display reaches it.
	f.app.call("event.move", {{"events", {f.second}}, {"delta", 2 * g_second}});
	f.open();
	f.tool("play");
	// After the part's end, on the event out of it and in the empty display: nothing.
	f.click(f.at(3.25, 0, 3.5));
	f.click(f.at(2.5, 0, 3.5));
	// In the empty display within the part: the active part's track up to its end.
	f.click(f.at(1.5, 0, 3.5));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.stop").size() == 1; }));
	const Json started = f.ran("audition.start");
	REQUIRE(started.size() == 1);
	CHECK(started.at(0).at("parameters").at("track") == f.track);
	CHECK(started.at(0).at("parameters").at("end") == 2 * g_second);
	CHECK(std::abs(started.at(0).at("parameters").at("position").get<double>() - (1.5 * g_second)) < g_second / 50.0);
}

TEST_CASE("the info line edits the selected events", "[ui]")
{
	Fixture f;
	f.open();
	f.click(f.at(1.25, 0));
	REQUIRE(f.app.waitUntil([&] { return f.value("start") == "0001.03.01.000"; }));
	// Typing a start moves the event, a volume sets it.
	f.click(of(".ape-info textdisplay[field=start]"), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "1.4.1.0");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") == 3 * g_second / 2; }));
	f.settle();
	f.click(of(".ape-info textdisplay[field=volume]"), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "-6");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("volume") == -6.0; }));
	REQUIRE(f.app.waitUntil([&] { return f.value("volume") == "-6.00"; }));
}

TEST_CASE("a Ctrl drag of an event that isn't selected shows and moves only that event", "[ui]")
{
	Fixture f;
	f.open();
	f.click(f.at(1.25, 0));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{f.second}; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(eventSelector(f.second), "selected"); }));
	const double top = f.box(eventSelector(f.second)).at("y").get<double>();
	// While it drags, the pressed event shows a lane further down, the selected one stays.
	f.press(f.at(0.25, 0), Rml::Input::KM_CTRL);
	f.moveTo(f.at(0.25, 1), Rml::Input::KM_CTRL);
	const double laneHeight = f.box(".ape-lane[lane=\"1\"]").at("y").get<double>() - top;
	CHECK(std::abs(f.box(eventSelector(f.first)).at("y").get<double>() - (top + laneHeight)) <= 1.5);
	CHECK(std::abs(f.box(eventSelector(f.second)).at("y").get<double>() - top) <= 1.5);
	f.release(Rml::Input::KM_CTRL);
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("lane") == 1; }));
	f.settle();
	CHECK(f.event(f.second).at("lane") == 0);
	CHECK(f.event(f.first).at("position") == 0);
}

TEST_CASE("a gesture released outside the audio part editor ends there", "[ui]")
{
	Fixture f;
	f.open();
	// A move released over the editor window's toolbar moves the event to the time there; a later click in the
	// display moves nothing.
	const size_t before = f.steps();
	f.drag(f.at(0.25, 0), f.toolbar(f.at(0.52, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == g_second / 4; }));
	f.settle();
	CHECK(f.steps() == before + 1);
	f.click(f.at(1.75, 0));
	f.settle();
	CHECK(f.event(f.first).at("position") == g_second / 4);
	CHECK(f.event(f.second).at("position") == g_second);
	CHECK(f.steps() == before + 1);

	// The play tool auditions until the mouse goes up over the toolbar.
	ui::EngineBinding binding(f.app.engine());
	std::vector<std::string> modes;
	const ui::Subscription subscription = binding.on("audition.changed",
		[&](const engine::Event& event) { modes.push_back(event.data.at("mode").get<std::string>()); });
	f.tool("play");
	f.drag(f.at(1.25, 0), f.toolbar(f.at(1.25, 0)));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return modes == std::vector<std::string>{"play", "off"};
		}));
}

// The next test loses a mouseup, as when the mouse goes up outside the window: it presses through the editor window's
// context and never releases the button.
TEST_CASE("a gesture of the audio part editor ends when the button goes up outside the window", "[ui]")
{
	Fixture f;
	f.open();
	const Json shown = f.box(".ape-display");
	const ui::Target outside = f.outside();
	REQUIRE(pointOf(outside).x > shown.at("x").get<double>() + shown.at("width").get<double>());

	// A move released there moves the event to the time there, on the grid of sixteenths (an eighth of a second at
	// 120 BPM), in one undo step.
	const size_t before = f.steps();
	f.drag(f.at(0.25, 0), outside);
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != 0; }));
	const double there = (pointOf(outside).x - shown.at("x").get<double>()) / shown.at("width").get<double>() * 2.0;
	CHECK(std::abs(f.event(f.first).at("position").get<double>() - ((there - 0.25) * g_second)) <= g_second / 16.0);
	f.settle();
	CHECK(f.event(f.first).at("lane") == 0);
	CHECK(f.steps() == before + 1);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == 0; }));
	f.settle();

	// The play and the scrub tool each stop auditioning there.
	ui::EngineBinding binding(f.app.engine());
	std::vector<std::string> modes;
	const ui::Subscription subscription = binding.on("audition.changed",
		[&](const engine::Event& event) { modes.push_back(event.data.at("mode").get<std::string>()); });
	f.tool("play");
	f.drag(f.at(1.25, 0), outside);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return modes == std::vector<std::string>{"play", "off"};
		}));
	f.tool("scrub");
	f.drag(f.at(0.25, 0), outside);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return modes.size() >= 4 && modes[2] == "scrub" && modes.back() == "off";
		}));
	// The mouse over the display afterwards, with no button held, scrubs nothing.
	const size_t scrubs = f.ran("audition.scrub").size();
	f.app.ui().move(f.window, f.at(0.5, 0));
	f.app.ui().move(f.window, f.at(1.0, 0));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.ran("audition.scrub").size() == scrubs);
	binding.update();
	CHECK(modes.back() == "off");
}

TEST_CASE("a finger pan over an empty spot of the audio part editor scrolls its lanes", "[ui]")
{
	// Tools whose press there starts no gesture. The split tool doesn't render on it either, so that the element
	// under the finger stays the press's.
	const std::string tool = GENERATE("objectSelection", "split");
	CAPTURE(tool);
	Fixture f;
	// An event far down: the lanes don't fit, and the display scrolls.
	f.app.call("event.set", {{"events", {f.second}}, {"lane", 30}});
	f.open();
	f.tool(tool);
	const double top = f.box(".ape-lane[lane=\"0\"]").at("y").get<double>();
	f.pan(pointOf(f.at(1.75, 1)));
	REQUIRE(f.app.waitUntil([&] { return f.box(".ape-lane[lane=\"0\"]").at("y").get<double>() <= top - 60.0; }));
}

TEST_CASE("a finger pan over an event outside the part editing mode scrolls the audio part editor's lanes", "[ui]")
{
	Fixture f;
	f.addOtherPart();
	// An event far down: the lanes don't fit, and the display scrolls.
	f.app.call("event.set", {{"events", {f.third}}, {"lane", 30}});
	f.openParts({f.part, f.other});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 3; }));
	f.editOtherPartOnly();
	const double top = f.box(".ape-lane[lane=\"0\"]").at("y").get<double>();
	// With the object selection tool, the press there deselects, which draws no event again: the element under the
	// finger stays the press's, and it mustn't be a drag element.
	f.pan(f.middle(eventSelector(f.first)));
	REQUIRE(f.app.waitUntil([&] { return f.box(".ape-lane[lane=\"0\"]").at("y").get<double>() <= top - 60.0; }));
}

TEST_CASE("a move of the audio part editor goes on when a command adds an event to the part during the drag", "[ui]")
{
	Fixture f;
	f.open();
	const size_t before = f.steps();
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 0));
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	// From MCP or Lua, with the button held: the events' elements change.
	f.app.call("event.split", {{"events", {f.second}}, {"positions", {(g_second * 5) / 4}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 3; }));
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	// The drag's events still come, as the pressed event's element stayed.
	f.moveTo(f.at(1.27, 0));
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(1.0, 0)).x) <= 2.0);
	// And its end, where no element gets a mouseup.
	const Json shown = f.box(".ape-display");
	const ui::Target outside = f.outside();
	f.moveTo(outside);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != 0; }));
	const double there = (pointOf(outside).x - shown.at("x").get<double>()) / shown.at("width").get<double>() * 2.0;
	CHECK(std::abs(f.event(f.first).at("position").get<double>() - ((there - 0.25) * g_second)) <= g_second / 16.0);
	f.settle();
	CHECK(f.steps() == before + 2); // the split and the move
}

TEST_CASE("a move of the audio part editor keeps its event under the mouse when the display's range changes", "[ui]")
{
	Fixture f;
	f.open();
	// The first event pressed a quarter second into it.
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 0));
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	// The other event out of the part, up to 3.5 seconds: the display reaches it, and shows the same seconds narrower.
	f.app.call("event.move", {{"events", {f.second}}, {"delta", 2 * g_second}});
	REQUIRE(f.app.waitUntil([&] { return f.has(eventSelector(f.second), "outside"); }));
	// The mouse hasn't moved, and is over 1.35 seconds now: the pressed point goes there, the event to 1.1, on the
	// grid 1.125, where a release would take it.
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(1.125, 0, 3.5)).x) <= 2.0);
	// The mouse over 1.6 seconds: the event to 1.35, on the grid 1.375. By the mouse's way on the display it would go
	// 1.16 seconds, on the grid 1.125.
	f.moveTo(f.at(1.6, 0, 3.5));
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(1.375, 0, 3.5)).x) <= 2.0);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != 0; }));
	CHECK(f.event(f.first).at("position") == (g_second * 11) / 8);
	f.settle();
}

// The press is kept as an offset into the pressed event, so that nothing a command does to the event or to the
// display's range takes the pressed point away from the mouse (#1124).
TEST_CASE(
	"a move of the audio part editor keeps its pressed point under the mouse when a command moves its event", "[ui]")
{
	Fixture f;
	f.open();
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 0));
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	// From MCP or Lua, with the button held: the pressed event off the grid, to 0.075 seconds.
	f.app.call("event.move", {{"events", {f.first}}, {"delta", (g_second * 3) / 40}});
	f.knows(f.first, [](const Json& each) { return each.at("position") == (g_second * 3) / 40; });
	// The command's move doesn't carry the move along: the quarter second pressed is still under the mouse, the event
	// at 0.52 seconds, on the grid 0.5, where the release takes it.
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != (g_second * 3) / 40; }));
	CHECK(f.event(f.first).at("position") == g_second / 2);
	f.settle();
}

TEST_CASE("a move of the audio part editor keeps its pressed point under the mouse when the part moves with its events",
	"[ui]")
{
	Fixture f;
	f.open();
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 0));
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	// A second to the right, from MCP or Lua, with the button held: the events go with the part and the display's range
	// with them, so that nothing moves on the display.
	f.app.call("event.move", {{"events", {f.part}}, {"delta", g_second}});
	f.knows(f.first, [](const Json& each) { return each.at("position") == g_second; });
	// The event at 1.5 seconds now, half a second from its part's start as before, under the mouse and not a second
	// further.
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != g_second; }));
	CHECK(f.event(f.first).at("position") == (g_second * 3) / 2);
}

TEST_CASE("a move of the audio part editor keeps its pressed point under the mouse when an undo moves the part", "[ui]")
{
	Fixture f;
	// The part from 1 to 3 seconds: the display starts at 1.
	f.app.call("event.move", {{"events", {f.part}}, {"delta", g_second}});
	f.openParts({f.part}); // not open(): settle() expects the display to start at 0
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.shownX(f.first) - pointOf(f.at(0.0, 0)).x) <= 1.5; }));
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 0));
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	// The part's move undone with the button held: the events go back a second, and the display's range with them.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const ui::AudioPartEditor* editor = f.audioPartEditor();
			if (editor == nullptr)
				return false;
			const Json known = editor->project().value("audioParts", Json::array());
			return std::any_of(
				known.begin(), known.end(), [&](const Json& each) { return each.at("position").get<int64_t>() == 0; });
		}));
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != 0; }));
	CHECK(f.event(f.first).at("position") == g_second / 2);
}

TEST_CASE(
	"a move of the audio part editor keeps its pressed point under the mouse when the display's start changes", "[ui]")
{
	Fixture f;
	// The part from 1 to 3 seconds: the display starts at 1.
	f.app.call("event.move", {{"events", {f.part}}, {"delta", g_second}});
	f.openParts({f.part}); // not open(): settle() expects the display to start at 0
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.shownX(f.first) - pointOf(f.at(0.0, 0)).x) <= 1.5; }));
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 0)); // the event at 1.52 seconds, on the grid 1.5
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	// The part's start a second to the left, its events where they are: the display starts at 0 and shows 3 seconds.
	f.app.call("event.resize", {{"events", {f.part}}, {"edge", "start"}, {"delta", -g_second}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const ui::AudioPartEditor* editor = f.audioPartEditor();
			if (editor == nullptr)
				return false;
			const Json known = editor->project().value("audioParts", Json::array());
			return std::any_of(
				known.begin(), known.end(), [&](const Json& each) { return each.at("position").get<int64_t>() == 0; });
		}));
	// The mouse is over 1.155 seconds now: the pressed point goes there, the event to 0.905, on the grid 0.875.
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.875, 0, 3.0)).x) <= 2.0);
	// The mouse over 1.6 seconds: the event to 1.35, on the grid 1.375, where a release takes it.
	f.moveTo(f.at(1.6, 0, 3.0));
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(1.375, 0, 3.0)).x) <= 2.0);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != g_second; }));
	CHECK(f.event(f.first).at("position") == (g_second * 11) / 8);
}

// The lane under the mouse and the display's width come from the layout, which a scroll, a new lane's scrollbar and a
// resize change while the mouse stays (#1124).
TEST_CASE(
	"a wheel scroll during a Ctrl drag of the audio part editor shows the event on the lane under the mouse", "[ui]")
{
	Fixture f;
	// An event far down: the lanes don't fit, and the display scrolls.
	f.app.call("event.set", {{"events", {f.second}}, {"lane", 30}});
	f.open();
	const int ctrl = Rml::Input::KM_CTRL;
	const ui::Target mouse = f.at(0.25, 1);
	f.press(f.at(0.25, 0), ctrl);
	f.moveTo(mouse, ctrl);
	const double top = f.box(".ape-lane[lane=\"0\"]").at("y").get<double>();
	REQUIRE(std::abs(f.box(eventSelector(f.first)).at("y").get<double>() -
				f.box(".ape-lane[lane=\"1\"]").at("y").get<double>()) <= 1.5);
	// At once: by default RmlUi scrolls by the wheel over several frames, which would change the lane under the mouse
	// while the test looks.
	f.context().SetDefaultScrollBehavior(Rml::ScrollBehavior::Instant, 1.0F);
	f.context().ProcessMouseWheel(Rml::Vector2f(0.0F, 3.0F), 0);
	REQUIRE(f.box(".ape-lane[lane=\"0\"]").at("y").get<double>() <= top - 60.0);
	// The lane under the mouse now, which the mouse hasn't moved to.
	const int under = f.laneUnder(mouse, 31);
	REQUIRE(under > 1);
	CHECK(f.onLane(f.first, under));
	f.release(ctrl);
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("lane") == under; }));
	f.settle();
}

TEST_CASE(
	"a move of the audio part editor measures on the display's width once a new lane's scrollbar changes it", "[ui]")
{
	Fixture f;
	f.open();
	f.snapOff();
	// Near the display's right edge: measured on the old width, the move would be off by the mouse's share of the
	// width times the scrollbar's, several pixels here.
	const ui::Target mouse = f.at(1.77, 0);
	f.press(f.at(0.25, 0));
	f.moveTo(mouse);
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(1.52, 0)).x) <= 2.5);
	const double width = f.box(".ape-display").at("width").get<double>();
	// From MCP or Lua, with the button held: an event far down adds lanes and the body's scrollbar, which narrows the
	// display. The mouse hasn't moved, and is over another time now.
	f.app.call("event.set", {{"events", {f.second}}, {"lane", 30}});
	REQUIRE(f.app.waitUntil([&] { return f.box(".ape-display").at("width").get<double>() < width - 1.0; }));
	const Json shown = f.box(".ape-display");
	const double seconds = (pointOf(mouse).x - shown.at("x").get<double>()) / shown.at("width").get<double>() * 2.0;
	CHECK(std::abs(f.shownX(f.first) -
			  (shown.at("x").get<double>() + ((seconds - 0.25) / 2.0 * shown.at("width").get<double>()))) <= 1.5);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != 0; }));
	CHECK(std::abs(f.event(f.first).at("position").get<double>() - ((seconds - 0.25) * g_second)) <= g_second / 50.0);
}

TEST_CASE("a move of the audio part editor measures on the display's width once the window's size changes", "[ui]")
{
	Fixture f;
	f.open();
	f.snapOff();
	const ui::Target mouse = f.at(0.77, 0);
	f.press(f.at(0.25, 0));
	f.moveTo(mouse);
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.52, 0)).x) <= 2.5);
	const double width = f.box(".ape-display").at("width").get<double>();
	// The window narrower, with the button held and the mouse where it was.
	const Rml::Vector2i size = f.context().GetDimensions();
	f.context().SetDimensions({size.x - 300, size.y});
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json shown = f.box(".ape-display");
	REQUIRE(shown.at("width").get<double>() < width - 1.0);
	const double seconds = (pointOf(mouse).x - shown.at("x").get<double>()) / shown.at("width").get<double>() * 2.0;
	CHECK(std::abs(f.shownX(f.first) -
			  (shown.at("x").get<double>() + ((seconds - 0.25) / 2.0 * shown.at("width").get<double>()))) <= 1.5);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != 0; }));
	CHECK(std::abs(f.event(f.first).at("position").get<double>() - ((seconds - 0.25) * g_second)) <= g_second / 50.0);
}

TEST_CASE("a Ctrl drag of the audio part editor keeps its element in order and goes on with its event as it is", "[ui]")
{
	Fixture f;
	f.open();
	const int ctrl = Rml::Input::KM_CTRL;
	f.press(f.at(1.25, 0), ctrl);
	f.moveTo(f.at(1.25, 1), ctrl);
	// The events before the pressed one are made again, in the project's order around its element.
	f.app.call("event.split", {{"events", {f.first}}, {"positions", {g_second / 4}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 3; }));
	std::vector<std::string> shown;
	for (const Json& each : f.elements(".ape-event"))
		shown.push_back(each.at("attributes").at("event").get<std::string>());
	std::vector<std::string> project;
	for (const Json& each : f.events())
		project.push_back(each.at("id").dump());
	CHECK(shown == project);
	// A command takes the pressed event a lane down, to the lane under the mouse: it shows there, not a lane further.
	f.app.call("event.set", {{"events", {f.second}}, {"lane", 1}});
	f.knows(f.second, [](const Json& each) { return each.at("lane") == 1; });
	CHECK(f.onLane(f.second, 1));
	// The release leaves it there, and the selection as it is: it ends a drag, not a click.
	f.release(ctrl);
	f.settle();
	CHECK(f.event(f.second).at("lane") == 1);
	CHECK(f.event(f.second).at("position") == g_second);
	CHECK(f.selection().empty());
}

// The press is kept as a time in the pressed event's clip, so that a resize or a split of the event during the drag
// doesn't take the pressed point away from the mouse either (#1226), nor does a command that moves the content in the
// event without moving its start (#1293): the content pressed stays under the mouse.
TEST_CASE("a move of the audio part editor goes on when a command resizes or splits its event during the drag", "[ui]")
{
	const std::string how =
		GENERATE("normal sizing", "sizing moves contents", "split", "end, sizing moves contents", "offset");
	CAPTURE(how);
	Fixture f;
	f.open();
	// The first event pressed a quarter second into it.
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 0));
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	// From MCP or Lua, with the button held: the pressed event's start an eighth of a second later, or the event split
	// there, before the pressed point; or its end an eighth of a second earlier with the contents, or its offset an
	// eighth of a second further into the clip, which both move the content an eighth of a second earlier in the
	// event and leave its start.
	if (how == "split")
	{
		f.app.call("event.split", {{"events", {f.first}}, {"positions", {g_second / 8}}});
		REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 3; }));
	}
	else if (how == "end, sizing moves contents" || how == "offset")
	{
		if (how == "offset")
			f.app.call("audioEvent.set", {{"event", f.first}, {"offset", g_second / 8}});
		else
			f.app.call("event.resize",
				{{"events", {f.first}}, {"edge", "end"}, {"delta", -g_second / 8}, {"mode", "moveContents"}});
		f.knows(f.first, [](const Json& each) { return each.at("offset") == g_second / 8; });
	}
	else
	{
		f.app.call("event.resize",
			{{"events", {f.first}}, {"edge", "start"}, {"delta", g_second / 8},
				{"mode", how == "normal sizing" ? "normal" : "moveContents"}});
		f.knows(f.first, [](const Json& each) { return each.at("position") == g_second / 8; });
	}
	// Normal sizing leaves the content where it is: the pressed point is an eighth of a second into the event now, and
	// under the mouse it takes the start to 0.645 seconds, on the grid 0.625. The end's resize with the contents and
	// the offset move the pressed point as far into the event, and the start goes there too. Sizing the start that
	// moves the contents moves the pressed point with the start, which goes to 0.5 as before; so does the event before
	// the split, which the press is past now.
	const double to = how == "sizing moves contents" || how == "split" ? 0.5 : 0.625;
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(to, 0)).x) <= 2.0);
	const Json before = f.event(f.first).at("position");
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != before; }));
	CHECK(f.event(f.first).at("position").get<double>() == to * g_second);
	f.settle();
}

// Events of clips with real-time warping play longer or shorter than their clip frames: the editor shows them at
// their played length, and their waveforms over it (#1293).
TEST_CASE("the audio part editor shows events of clips with real-time warping at their played length", "[ui]")
{
	Fixture f;
	f.app.call("clip.setWarp", {{"clip", f.clip}, {"musical", true}});
	f.app.call("project.set", {{"tempo", 60.0}});
	f.open();
	const Json shown = f.box(".ape-display");
	const double left = shown.at("x").get<double>();
	const double width = shown.at("width").get<double>();
	const Json first = f.box(eventSelector(f.first));
	const Json second = f.box(eventSelector(f.second));
	// The clip's definition is 120 BPM and the project's 60: each half-second event plays a second, from 0 and 1
	// second.
	CHECK(std::abs(first.at("x").get<double>() - left) <= 1.5);
	CHECK(std::abs(first.at("width").get<double>() - (width / 2.0)) <= 1.5);
	CHECK(std::abs(second.at("x").get<double>() - (left + (width / 2.0))) <= 1.5);
	CHECK(std::abs(second.at("width").get<double>() - (width / 2.0)) <= 1.5);
	// The waveforms cover what the events show.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			f.app.ui().screenshot(f.window, of(".ape-display"));
			Rml::ElementList waves;
			f.context().GetDocument(0)->QuerySelectorAll(waves, ".ape-waveforms waveform");
			int spans = 0;
			for (const Rml::Element* element : waves)
			{
				const auto* wave = dynamic_cast<const ui::Waveform*>(element);
				if (wave != nullptr && !wave->channels().empty() &&
					((std::abs(wave->span().start) < 0.01 && std::abs(wave->span().end() - 1.0) < 0.01) ||
						(std::abs(wave->span().start - 1.0) < 0.01 && std::abs(wave->span().end() - 2.0) < 0.01)))
					spans = spans + 1;
			}
			return spans == 2;
		}));
}

// A stretched event's clip offset is in the clip's frames, and where they play follows the warp: a normal-sizing
// resize of its start during a drag keeps the pressed content under the mouse (#1293).
TEST_CASE(
	"a move of the audio part editor keeps its pressed point under the mouse when a warped event is resized", "[ui]")
{
	Fixture f;
	f.app.call("clip.setWarp", {{"clip", f.clip}, {"musical", true}});
	f.app.call("project.set", {{"tempo", 60.0}});
	f.open();
	f.snapOff();
	// The first event plays from 0 to 1 second; it is pressed a quarter second in.
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 0));
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.52, 0)).x) <= 2.0);
	// From MCP or Lua, with the button held, normal sizing moves its start a tenth of a second later, leaving its
	// content in place. The press is then 0.075 seconds into the clip, which plays 0.15 seconds into the event.
	f.app.call(
		"event.resize", {{"events", {f.first}}, {"edge", "start"}, {"delta", g_second / 10}, {"mode", "normal"}});
	f.knows(f.first, [](const Json& each) { return each.at("position") == g_second / 10; });
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.62, 0)).x) <= 2.0);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != g_second / 10; }));
	CHECK(std::abs(f.event(f.first).at("position").get<int64_t>() - (62 * g_second / 100)) <= g_second / 100);
	f.settle();
}

// A clip without a tempo of its own takes the project's tempo at its earliest event, which project.get reports as
// the clip's definitionTempo. The editor maps drags through it, not through the tempo at each event: two events of
// one musical-mode clip at different tempos keep their pressed content under the mouse as it resizes during a drag
// (#1293).
TEST_CASE("a move of the audio part editor maps a clip through the definition tempo project.get reports for both "
		  "events at different tempos",
	"[ui]")
{
	Fixture f;
	// The track becomes musical at the default 120 BPM: the first event stays at the start, the second at two
	// quarters, where the tempo changes to 140.
	f.app.call("track.set", {{"track", f.track}, {"timeBase", "musical"}});
	f.app.call("tempo.add", {{"position", 0}, {"bpm", 120.0}});
	f.app.call("tempo.add", {{"position", 2 * time::g_ticksPerQuarter}, {"bpm", 140.0}, {"ramp", false}});
	f.app.call("project.set", {{"tempoTrackActive", true}});
	// Musical mode takes the project's tempo at the first event, 120 BPM, as the clip's definition.
	f.app.call("clip.setWarp", {{"clip", f.clip}, {"musical", true}});
	f.openParts({f.part}); // not open(): settle() reads the positions in samples
	f.snapOff();
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 2; }));
	const auto pixelsPerSecond = [&]()
	{
		const Rml::Element* ruler = f.context().GetDocument(0)->QuerySelector(".ape-ruler");
		const double from = std::stod(ruler->GetAttribute<Rml::String>("start", "0"));
		const double to = std::stod(ruler->GetAttribute<Rml::String>("end", "1"));
		return f.box(".ape-display").at("width").get<double>() / (to - from);
	};
	const int64_t delta = g_second / 10;
	const double deltaX = (static_cast<double>(delta) / g_second) * pixelsPerSecond();
	for (const uint64_t id : {f.first, f.second})
	{
		f.app.call("editor.set", {{"editor", "window"}, {"eventSelection", {id}}});
		f.selects({id});
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const ui::EngineBinding& binding = f.app.appUi().binding();
				return binding.waiting("project.get") == 0 && binding.waiting("editor.get") == 0;
			}));
		// As project.get reports a clip without a tempo of its own: its warp tempo is 0 and definitionTempo says
		// which tempo the engine plays its definition grid at.
		const auto showWithoutTempo = [&]()
		{
			Json project = f.app.call("project.get");
			for (Json& clip : project.at("clips"))
				if (clip.at("id") == f.clip)
					clip.at("warp")["tempo"] = 0.0;
			f.app.appUi().editorWindow()->audioPartEditor()->show(project, f.view());
			f.context().GetDocument(0)->UpdateDocument();
		};
		showWithoutTempo();
		const Json shown = f.box(eventSelector(id));
		const double startX = shown.at("x").get<double>();
		const double pressX = std::round(startX + (shown.at("width").get<double>() / 4.0));
		const double targetX = std::round(startX + (shown.at("width").get<double>() * 3.0 / 4.0));
		const Json lane = f.box(".ape-lane[lane=\"0\"]");
		const int y =
			static_cast<int>(std::lround(lane.at("y").get<double>() + (lane.at("height").get<double>() / 2.0)));
		f.press({"", 0, ui::Point{static_cast<int>(pressX), y}});
		f.moveTo({"", 0, ui::Point{static_cast<int>(targetX), y}});
		REQUIRE(std::abs(f.shownX(id) - (startX + (targetX - pressX))) <= 2.0);
		// From MCP or Lua, with the button held, normal sizing moves its start a tenth of a second later, leaving
		// its content in place; the pressed content then goes from the press to the mouse under the clip's
		// definition tempo, and the event's start follows it.
		const Json before = f.event(id);
		f.app.call("event.resize", {{"events", {id}}, {"edge", "start"}, {"delta", delta}, {"mode", "normal"}});
		f.knows(id, [&](const Json& each) { return each.at("position") != before.at("position"); });
		showWithoutTempo();
		const double expected = startX + deltaX + (targetX - pressX);
		CHECK(std::abs(f.shownX(id) - expected) <= 2.5);
		const Json resized = f.event(id);
		f.release();
		REQUIRE(f.app.waitUntil([&] { return f.event(id).at("position") != resized.at("position"); }));
		REQUIRE(f.app.waitUntil(
			[&]
			{
				f.context().GetDocument(0)->UpdateDocument();
				return std::abs(f.shownX(id) - expected) <= 2.5;
			}));
	}
}

TEST_CASE("a move of the audio part editor moves the other selected events as far as the pressed one", "[ui]")
{
	Fixture f;
	f.open();
	f.click(f.at(0.25, 0));
	f.selects({f.first});
	f.click(f.at(1.25, 0), 1, {"shift"});
	f.selects({f.first, f.second});
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 0));
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	REQUIRE(std::abs(f.shownX(f.second) - pointOf(f.at(1.5, 0)).x) <= 2.0);
	// From MCP or Lua, with the button held: only the pressed event a quarter second later.
	f.app.call("event.move", {{"events", {f.first}}, {"delta", g_second / 4}});
	f.knows(f.first, [](const Json& each) { return each.at("position") == g_second / 4; });
	// The pressed event stays under the mouse, at 0.5 seconds: the move is a quarter second shorter, and the other
	// event goes back by as much, to 1.25 seconds.
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	CHECK(std::abs(f.shownX(f.second) - pointOf(f.at(1.25, 0)).x) <= 2.0);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") != g_second; }));
	CHECK(f.event(f.first).at("position") == g_second / 2);
	CHECK(f.event(f.second).at("position") == (g_second * 5) / 4);
	f.settle();
}

TEST_CASE(
	"a wheel scroll during a move of the audio part editor keeps its time and follows the lane under the mouse", "[ui]")
{
	Fixture f;
	// An event far down: the lanes don't fit, and the display scrolls.
	f.app.call("event.set", {{"events", {f.second}}, {"lane", 30}});
	f.open();
	const ui::Target mouse = f.at(0.77, 1);
	const double x = pointOf(f.at(0.5, 1)).x;
	f.press(f.at(0.25, 0));
	f.moveTo(mouse);
	const double top = f.box(".ape-lane[lane=\"0\"]").at("y").get<double>();
	REQUIRE(f.onLane(f.first, 1));
	REQUIRE(std::abs(f.shownX(f.first) - x) <= 2.0);
	// At once, as in the Ctrl drag's test.
	f.context().SetDefaultScrollBehavior(Rml::ScrollBehavior::Instant, 1.0F);
	f.context().ProcessMouseWheel(Rml::Vector2f(0.0F, 3.0F), 0);
	REQUIRE(f.box(".ape-lane[lane=\"0\"]").at("y").get<double>() <= top - 60.0);
	// The event on the lane under the mouse now, at the time it was at.
	const int under = f.laneUnder(mouse, 31);
	REQUIRE(under > 1);
	CHECK(f.onLane(f.first, under));
	CHECK(std::abs(f.shownX(f.first) - x) <= 2.0);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("lane") == under; }));
	CHECK(f.event(f.first).at("position") == g_second / 2);
	f.settle();
}

// On a musical track a tempo change moves the events in seconds and changes the display's scale with them.
TEST_CASE("a move of the audio part editor on a musical track keeps its pressed point under the mouse when the tempo "
		  "changes",
	"[ui]")
{
	Fixture f;
	// The events keep their time: the part takes four quarters, the second event starts at the third.
	f.app.call("track.set", {{"track", f.track}, {"timeBase", "musical"}});
	f.openParts({f.part}); // not open(): settle() reads the positions in samples
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return std::abs(f.shownX(f.first) - pointOf(f.at(0.0, 0)).x) <= 1.5 &&
				std::abs(f.shownX(f.second) - pointOf(f.at(1.0, 0)).x) <= 1.5;
		}));
	// The second event pressed a quarter second into it.
	f.press(f.at(1.25, 0));
	f.moveTo(f.at(1.77, 0));
	REQUIRE(std::abs(f.shownX(f.second) - pointOf(f.at(1.5, 0)).x) <= 2.0);
	// Half the tempo, with the button held: the part and the second event's start take twice the seconds, the display
	// shows four seconds, and the events keep their length in samples.
	f.app.call("project.set", {{"tempo", 60.0}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const ui::AudioPartEditor* editor = f.audioPartEditor();
			return editor != nullptr && editor->project().contains("tempo") &&
				editor->project().at("tempo").at(0).at("bpm") == 60.0;
		}));
	// The mouse hasn't moved, and is over 3.54 seconds now: the pressed point goes there, the event, which starts at 2
	// seconds now, to 3.29, on the grid's sixteenths, a quarter second at 60 BPM, to 3.25.
	CHECK(std::abs(f.shownX(f.second) - pointOf(f.at(3.25, 0, 4.0)).x) <= 2.0);
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.0, 0, 4.0)).x) <= 2.0);
	// The mouse over 2.5 seconds: the event to 2.25, where the release takes it, two quarters and a sixteenth.
	f.moveTo(f.at(2.5, 0, 4.0));
	CHECK(std::abs(f.shownX(f.second) - pointOf(f.at(2.25, 0, 4.0)).x) <= 2.0);
	const Json before = f.event(f.second).at("position");
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") != before; }));
	CHECK(f.event(f.second).at("position") == (gnubase::time::g_ticksPerQuarter * 9) / 4);
	CHECK(f.event(f.first).at("position") == 0);
}

// The offsets of the two clips are each in their own clip's samples: a new clip at another sample rate tells them
// apart.
TEST_CASE(
	"a move of the audio part editor keeps its pressed point under the mouse when its event's clip changes", "[ui]")
{
	const int rate = GENERATE(48000, 24000); // the new clip's
	CAPTURE(rate);
	Fixture f;
	Json media = f.app.call("project.get").at("clips").at(0).at("media");
	if (rate != g_second)
	{
		test::Audio slower;
		slower.sampleRate = rate;
		slower.samples.assign(static_cast<size_t>(rate) * 2, 0.25F);
		const std::filesystem::path other = f.dir.path() / "slower.wav";
		test::writeWav(other, slower);
		media = f.app.call("media.add", {{"path", other.u8string()}}).at("media").at("id");
	}
	f.open();
	// The second event, which plays its clip from a second on, pressed a quarter second into it.
	f.press(f.at(1.25, 0));
	f.moveTo(f.at(1.77, 0));
	REQUIRE(std::abs(f.shownX(f.second) - pointOf(f.at(1.5, 0)).x) <= 2.0);
	// From MCP or Lua, with the button held: the event plays half a second of another clip from half a second on,
	// where it is, as when it is flattened into a new file.
	const auto other = f.app.call("clip.add", {{"media", media}}).at("clip").at("id");
	f.app.call("audioEvent.set", {{"event", f.second}, {"clip", other}, {"offset", rate / 2}, {"length", rate / 2}});
	f.knows(f.second, [&](const Json& each) { return each.at("clip") == other; });
	// The press keeps its place in the event: the event stays at 1.5 seconds, and the release takes it there.
	CHECK(std::abs(f.shownX(f.second) - pointOf(f.at(1.5, 0)).x) <= 2.0);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") != g_second; }));
	CHECK(f.event(f.second).at("position") == (g_second * 3) / 2);
	f.settle();
}

TEST_CASE("a Ctrl drag of the audio part editor along its event's lane moves nothing and keeps the selection", "[ui]")
{
	Fixture f;
	f.open();
	const int ctrl = Rml::Input::KM_CTRL;
	const size_t before = f.steps();
	f.press(f.at(1.25, 0), ctrl);
	f.moveTo(f.at(1.6, 0), ctrl);
	f.release(ctrl);
	// Not a click: the event stays out of the selection (commands from the release come before this one), and nothing
	// moves.
	CHECK(f.selection().empty());
	CHECK(f.steps() == before);
	CHECK(f.event(f.second).at("position") == g_second);
	CHECK(f.event(f.second).at("lane") == 0);
}

namespace
{
	// RmlUi's hit test gives an event the pixel rows whose centre is in its box. At a scale whose pixels aren't whole
	// dp its top row may read as the lane above, and its last row is next to the display's next lane: a press on either
	// is on the event's lane all the same, and the drag goes from there (#1226).
	void moveFromEdge(const std::string& edge)
	{
		const bool ctrl = GENERATE(false, true);
		const double scale = GENERATE(1.0, 1.2);
		CAPTURE(edge, ctrl, scale);
		Fixture f;
		// The first event on lane 1, with nothing on lane 0 above it: a move read a lane up or down from there shows.
		int lane = 1;
		f.app.call("event.set", {{"events", {f.first}}, {"lane", lane}});
		const float ratio = f.app.main().context().GetDensityIndependentPixelRatio();
		f.app.call("settings.set", {{"key", "ui.scale"}, {"value", scale}});
		f.open();
		// Without the menu bar, which shows by default where the title bar can't show it (#2092), to leave room for the
		// lanes at the larger scale.
		if (f.elements("#menu-bar.hidden").empty())
			f.app.keys().run("window.menuBar", Json::object(), *f.app.shell().find(f.window), nullptr);
		REQUIRE(f.app.waitUntil(
			[&] { return std::abs(f.context().GetDensityIndependentPixelRatio() - (ratio * scale)) < 0.01; }));
		f.settle();
		const int modifiers = ctrl ? Rml::Input::KM_CTRL : 0;
		// The event's first or last pixel row that RmlUi's hit test gives it, from its box as RmlUi has it: the DOM
		// tool rounds it.
		const auto row = [&]
		{
			Rml::Element* shown = f.context().GetDocument(0)->QuerySelector(eventSelector(f.first));
			REQUIRE(shown != nullptr);
			const float top = shown->GetAbsoluteOffset(Rml::BoxArea::Border).y;
			const float bottom = top + shown->GetBox().GetSize(Rml::BoxArea::Border).y;
			return static_cast<int>(edge == "top" ? std::ceil(top - 0.5F) : std::ceil(bottom - 0.5F) - 1.0F);
		};
		if (edge == "top" && scale != 1.0)
		{
			// The lane a row reads as by the editor's rule for the mouse, in float as it has it
			// (AudioPartEditor::at()).
			Rml::Element* display = f.context().GetDocument(0)->QuerySelector(".ape-display");
			REQUIRE(display != nullptr);
			// Put the display's origin on a device pixel, independently of the toolbar and ruler heights. Then the five
			// lanes below cover every fifth of a pixel, including a top row whose float division reads the lane above.
			const float origin = display->GetAbsoluteOffset(Rml::BoxArea::Padding).y;
			display->SetProperty(Rml::PropertyId::Top, {std::ceil(origin) - origin, Rml::Unit::PX});
			f.app.shell().step(std::chrono::milliseconds(0));
			const auto readAs = [&](int y)
			{
				const float dp = (static_cast<float>(y) - display->GetAbsoluteOffset(Rml::BoxArea::Padding).y) /
					f.context().GetDensityIndependentPixelRatio();
				return static_cast<int>(std::floor(static_cast<double>(dp) / 48.0));
			};
			// At 1.2 a lane's top is on a whole pixel only where the display's top and the lane's 57.6 px times its
			// number add up to one, and five lanes in a row cover every fifth of a pixel. There the rule reads its top
			// row as the lane above: the event goes onto such a lane.
			while (readAs(row()) == lane && lane < 5)
			{
				f.app.call("event.set", {{"events", {f.first}}, {"lane", ++lane}});
				f.settle();
			}
			REQUIRE(readAs(row()) == lane - 1);
		}
		const int pressed = row();
		const auto onRow = [&](double seconds, int y)
		{ return ui::Target{"", 0, ui::Point{pointOf(f.at(seconds, lane)).x, y}}; };
		f.press(onRow(0.25, pressed), modifiers);
		const ui::Target along = onRow(0.77, edge == "bottom, dragged a pixel up" ? pressed - 1 : pressed);
		f.moveTo(along, modifiers);
		CHECK(f.onLane(f.first, lane));
		if (!ctrl)
			CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, lane)).x) <= 2.0);
		// The press is a pixel at most into the event's lane: the middle of the lane beyond the edge takes the event
		// there.
		const int beyond = edge == "top" ? lane - 1 : lane + 1;
		f.moveTo(f.at(0.77, beyond), modifiers);
		CHECK(f.onLane(f.first, beyond));
		f.moveTo(along, modifiers);
		CHECK(f.onLane(f.first, lane));
		const size_t before = f.steps();
		f.release(modifiers);
		if (ctrl)
		{
			// Along the lane, a Ctrl drag moves nothing.
			CHECK(f.steps() == before);
			CHECK(f.event(f.first).at("position") == 0);
		}
		else
		{
			REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != 0; }));
			CHECK(f.event(f.first).at("position") == g_second / 2);
		}
		CHECK(f.event(f.first).at("lane") == lane);
		f.settle();
	}
}

// A test for each edge, as each starts the app four times: together they took a sanitizer build five minutes.
TEST_CASE("a move of the audio part editor pressed on its event's bottom edge keeps the event's lane", "[ui]")
{
	moveFromEdge("bottom");
}

TEST_CASE(
	"a move of the audio part editor pressed on its event's bottom edge and dragged a pixel up keeps the lane", "[ui]")
{
	moveFromEdge("bottom, dragged a pixel up");
}

TEST_CASE("a move of the audio part editor pressed on its event's top edge keeps the event's lane", "[ui]")
{
	moveFromEdge("top");
}

// Until the editor shows the engine's answer to a move, the moved events' elements stay where the move took them: a
// press on one there goes from where it shows, in time and lane (#1293).
TEST_CASE(
	"a move of the audio part editor pressed before the editor shows its last move goes from where it shows", "[ui]")
{
	Fixture f;
	f.open();
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 1));
	REQUIRE(f.onLane(f.first, 1));
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 1)).x) <= 2.0);
	// Released, and pressed again a quarter second into the event where it shows, without a step of the shell in
	// between: the editor can't have shown the release's move yet.
	const ui::Target again = f.at(0.75, 1);
	f.context().ProcessMouseButtonUp(0, 0);
	f.context().ProcessMouseMove(pointOf(again).x, pointOf(again).y, 0);
	f.context().ProcessMouseButtonDown(0, 0);
	REQUIRE(f.audioPartEditor() != nullptr);
	const Json known = f.audioPartEditor()->project().at("audioEvents");
	REQUIRE(std::any_of(known.begin(), known.end(),
		[&](const Json& each) { return each.at("id") == f.first && each.at("position") == 0; }));
	// A quarter second further along the lane: the event goes a quarter second on from where it shows, before and
	// after the editor shows the engine's answer.
	f.moveTo(f.at(1.02, 1));
	CHECK(f.onLane(f.first, 1));
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.75, 1)).x) <= 2.0);
	f.knows(f.first, [](const Json& each) { return each.at("position") == g_second / 2; });
	CHECK(f.onLane(f.first, 1));
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.75, 1)).x) <= 2.0);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != g_second / 2; }));
	CHECK(f.event(f.first).at("position") == (g_second * 3) / 4);
	CHECK(f.event(f.first).at("lane") == 1);
	f.settle();
}

// As above, but the second drag ends while the engine still holds the first move: its preview and its own move go from
// where the element showed at the press, and a Ctrl drag keeps the element's time (#1293).
TEST_CASE(
	"a move of the audio part editor released before the engine answers the last move goes from where it shows", "[ui]")
{
	const bool ctrl = GENERATE(false, true);
	CAPTURE(ctrl);
	test::CommandHolds holds; // declared before the fixture: its engine's command thread waits in hold()
	Fixture f;
	const test::ReleaseHolds releaseHolds{holds};
	f.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(f.app.engine(), "holder");
	const ui::EngineBinding& binding = f.app.appUi().binding();
	f.open();
	// No read is out that would show the project again while the engine is held.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return binding.waiting("project.get") == 0 && binding.waiting("editor.get") == 0 &&
				binding.waiting("editor.set") == 0;
		}));
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 1));
	REQUIRE(f.onLane(f.first, 1));
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 1)).x) <= 2.0);
	f.release();
	// Pressed again a quarter second into the event where it shows, dragged and released, all while the first move
	// queues behind the hold: a quarter second further along the lane, or with Ctrl back to lane 0.
	const int modifiers = ctrl ? Rml::Input::KM_CTRL : 0;
	f.press(f.at(0.75, 1), modifiers);
	f.moveTo(ctrl ? f.at(0.75, 0) : f.at(1.02, 1), modifiers);
	const Json known = f.audioPartEditor()->project().at("audioEvents");
	REQUIRE(std::any_of(known.begin(), known.end(),
		[&](const Json& each) { return each.at("id") == f.first && each.at("position") == 0; }));
	const int lane = ctrl ? 0 : 1;
	const double seconds = ctrl ? 0.5 : 0.75;
	CHECK(f.onLane(f.first, lane));
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(seconds, lane)).x) <= 2.0);
	f.release(modifiers);
	holds.release(1);
	const auto expected = static_cast<int64_t>(std::llround(seconds * g_second));
	REQUIRE(f.app.waitUntil(
		[&] { return f.event(f.first).at("position") == expected && f.event(f.first).at("lane") == lane; }));
	f.settle();
	CHECK(f.event(f.first).at("position") == expected);
	CHECK(f.event(f.first).at("lane") == lane);
}

// The lanes go as the time does: the pressed event to the lane under the mouse, whatever moves it during the drag, and
// the other selected events by as many lanes, none above lane 0 (#1293).
TEST_CASE("a move of the audio part editor goes on with its event's new lane and the others by as many lanes", "[ui]")
{
	const int lane = GENERATE(0, 2); // the second event's
	CAPTURE(lane);
	Fixture f;
	f.app.call("event.set", {{"events", {f.second}}, {"lane", lane}});
	f.open();
	f.click(f.at(0.25, 0));
	f.selects({f.first});
	f.click(f.at(1.25, lane), 1, {"shift"});
	f.selects({f.first, f.second});
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 1));
	REQUIRE(f.onLane(f.first, 1));
	REQUIRE(f.onLane(f.second, lane + 1));
	// From MCP or Lua, with the button held: the pressed event two lanes down, a lane below the mouse.
	f.app.call("event.set", {{"events", {f.first}}, {"lane", 2}});
	f.knows(f.first, [](const Json& each) { return each.at("lane") == 2; });
	// It shows on the lane under the mouse, and the other event a lane up from its own, or on lane 0 where it is.
	const int other = std::max(lane - 1, 0);
	CHECK(f.onLane(f.first, 1));
	CHECK(f.onLane(f.second, other));
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 1)).x) <= 2.0);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != 0; }));
	CHECK(f.event(f.first).at("position") == g_second / 2);
	CHECK(f.event(f.first).at("lane") == 1);
	CHECK(f.event(f.second).at("position") == (g_second * 3) / 2);
	CHECK(f.event(f.second).at("lane") == other);
	f.settle();
}

// RmlUi places the lanes and the events in the display's padding box, inside a border a theme may give it (#1293).
TEST_CASE("the audio part editor reads the mouse inside a border of its display", "[ui]")
{
	Fixture f;
	f.open();
	Rml::Element* display = f.context().GetDocument(0)->QuerySelector(".ape-display");
	REQUIRE(display != nullptr);
	display->SetProperty("border-left-width", "40dp");
	display->SetProperty("border-top-width", "30dp");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.box(".ape-lane[lane=\"0\"]").at("x").get<double>() >= f.box(".ape-display").at("x").get<double>() + 39.0);
	// Points from the lanes' boxes, which are as wide as the padding box.
	const auto on = [&](double seconds, int lane)
	{
		const Json row = f.box(".ape-lane[lane=\"" + std::to_string(lane) + "\"]");
		const double x = row.at("x").get<double>() + (seconds / 2.0 * row.at("width").get<double>());
		const double y = row.at("y").get<double>() + (row.at("height").get<double>() / 2.0);
		return ui::Target{"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
	};
	// A move along the lane stays on it: read 30 dp lower, it would go onto the next one.
	f.press(on(0.25, 0));
	f.moveTo(on(0.77, 0));
	CHECK(f.onLane(f.first, 0));
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != 0; }));
	CHECK(f.event(f.first).at("position") == g_second / 2);
	CHECK(f.event(f.first).at("lane") == 0);
	// The split tool cuts where the mouse is, 0.3 seconds into the second event, on the grid 0.25: read 40 dp further
	// right, it would cut at 0.375.
	f.tool("split");
	f.click(on(1.3, 0));
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 3; }));
	CHECK(f.event(f.second).at("length") == g_second / 4);
}

TEST_CASE("a move of the audio part editor ends without its effect when its event goes during the drag", "[ui]")
{
	const std::string how = GENERATE("removed", "out of the part editing mode");
	CAPTURE(how);
	const bool removed = how == "removed";
	Fixture f;
	if (removed)
	{
		f.open();
	}
	else
	{
		f.addOtherPart();
		f.openParts({f.part, f.other});
		REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 3; }));
	}
	const double range = removed ? 2.0 : 3.5;
	f.click(f.at(0.25, 0, range));
	f.selects({f.first});
	f.click(f.at(1.25, 0, range), 1, {"shift"});
	f.selects({f.first, f.second});
	const size_t before = f.steps();
	f.press(f.at(0.25, 0, range));
	f.moveTo(f.at(0.77, 0, range));
	REQUIRE(std::abs(f.shownX(f.second) - pointOf(f.at(1.5, 0, range)).x) <= 2.0);

	if (removed)
	{
		f.app.call("event.remove", {{"events", {f.first}}});
		REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 1; }));
	}
	else
	{
		f.editOtherPartOnly();
	}
	// The other selected event goes back where it is, and the mouse no longer takes it along.
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.shownX(f.second) - pointOf(f.at(1.0, 0, range)).x) <= 2.0; }));
	f.moveTo(f.at(1.27, 0, range));
	f.release();
	CHECK(f.event(f.second).at("position") == g_second); // commands from the release come before this one
	CHECK(std::abs(f.shownX(f.second) - pointOf(f.at(1.0, 0, range)).x) <= 2.0);
	CHECK(f.steps() == before + (removed ? 1 : 0));
}

// The engine drops the events of a part that leaves the part editing mode from the selection, so a plain move has
// nothing left to move then; a Ctrl drag of an event that isn't selected moves the pressed event itself.
TEST_CASE("a Ctrl drag of the audio part editor moves nothing when its part leaves the part editing mode", "[ui]")
{
	Fixture f;
	f.addOtherPart();
	f.openParts({f.part, f.other});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-event").size() == 3; }));
	REQUIRE(f.selection().empty());
	const int ctrl = Rml::Input::KM_CTRL;
	const double top = f.box(eventSelector(f.first)).at("y").get<double>();
	const size_t before = f.steps();
	f.press(f.at(0.25, 0, 3.5), ctrl);
	f.moveTo(f.at(0.25, 1, 3.5), ctrl);
	const double laneHeight = f.box(".ape-lane[lane=\"1\"]").at("y").get<double>() - top;
	REQUIRE(std::abs(f.box(eventSelector(f.first)).at("y").get<double>() - (top + laneHeight)) <= 1.5);
	// Only the other part in the part editing mode: the pressed event's part leaves it, as the event that isn't
	// pressed shows.
	f.app.call("editor.set", {{"editor", "window"}, {"activePart", f.other}, {"editingMode", "activePart"}});
	REQUIRE(f.app.waitUntil([&] { return f.has(eventSelector(f.second), "inactive"); }));
	// The event goes back to its lane, and the mouse no longer takes it along.
	REQUIRE(
		f.app.waitUntil([&] { return std::abs(f.box(eventSelector(f.first)).at("y").get<double>() - top) <= 1.5; }));
	f.moveTo(f.at(0.27, 1, 3.5), ctrl);
	f.release(ctrl);
	CHECK(f.event(f.first).at("lane") == 0); // commands from the release come before this one
	CHECK(std::abs(f.box(eventSelector(f.first)).at("y").get<double>() - top) <= 1.5);
	CHECK(f.steps() == before);
}

TEST_CASE("the audio part editor keeps showing a move while it renders during the drag", "[ui]")
{
	Fixture f;
	f.open();
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 0));
	REQUIRE(std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0);
	// The project shown again, whenever the press's selection came back, with snap off: the move shows off the grid
	// before the mouse moves again, the mouse's 0.52 seconds.
	f.snapOff();
	CHECK(std::abs(f.shownX(f.first) - pointOf(f.at(0.52, 0)).x) <= 2.5);
	// And back on the grid with snap on, and on a coarser one, of half notes (a second), with the grid changed.
	f.app.call("snap.set", {{"on", true}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.shownX(f.first) - pointOf(f.at(0.5, 0)).x) <= 2.0; }));
	f.app.call("quantize.set", {{"settings", {{"grid", "1/2"}}}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.shownX(f.first) - pointOf(f.at(1.0, 0)).x) <= 2.0; }));
	f.snapOff();
	const double shown = f.shownX(f.first);
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != 0; }));
	// Where the move showed it: the mouse's way off the grid, within a pixel.
	const double perSecond = f.box(".ape-display").at("width").get<double>() / 2.0; // px
	CHECK(std::abs(f.event(f.first).at("position").get<double>() - (0.52 * g_second)) <= (1.5 * g_second) / perSecond);
	f.settle();
	CHECK(std::abs(f.shownX(f.first) - shown) <= 1.5);
}

TEST_CASE("a press in the window ends a gesture of the audio part editor whose mouseup never came", "[ui]")
{
	Fixture f;
	f.open();
	const size_t before = f.steps();
	// A move: a click on the toolbar's empty space, and one in the display, move nothing. The click on the toolbar
	// already puts the event back where it is, from where the move showed it.
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.77, 1));
	REQUIRE(std::abs(f.box(eventSelector(f.first)).at("x").get<double>() - pointOf(f.at(0.5, 0)).x) <= 2.0);
	f.click(f.spare());
	f.settle();
	f.click(f.at(1.75, 0));
	f.settle();
	CHECK(f.event(f.first).at("position") == 0);
	CHECK(f.event(f.first).at("lane") == 0);
	CHECK(f.steps() == before);

	// The play tool's audition ends with the next press.
	ui::EngineBinding binding(f.app.engine());
	std::vector<std::string> modes;
	const ui::Subscription subscription = binding.on("audition.changed",
		[&](const engine::Event& event) { modes.push_back(event.data.at("mode").get<std::string>()); });
	f.tool("play");
	f.press(f.at(1.25, 0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return modes == std::vector<std::string>{"play"};
		}));
	f.click(f.spare());
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return modes == std::vector<std::string>{"play", "off"};
		}));
}

TEST_CASE("events moved out of their part show where they are and move back into it", "[ui]")
{
	Fixture f;
	// The second event, from 3 to 3.5 seconds, is out of its part (0 to 2 seconds): the display reaches it.
	f.app.call("event.move", {{"events", {f.second}}, {"delta", 2 * g_second}});
	f.open();
	REQUIRE(f.app.waitUntil([&] { return f.elements(eventSelector(f.second)).size() == 1; }));
	CHECK(f.has(eventSelector(f.second), "outside"));
	CHECK(!f.has(eventSelector(f.first), "outside"));
	const Json shown = f.box(".ape-display");
	const Json outside = f.box(eventSelector(f.second));
	CHECK(std::abs(outside.at("x").get<double>() + outside.at("width").get<double>() - shown.at("x").get<double>() -
			  shown.at("width").get<double>()) <= 1.5);
	// It selects and drags back into the part.
	f.click(f.at(3.25, 0, 3.5));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{f.second}; }));
	// Away from the click, so that the press isn't a double click.
	f.drag(f.at(3.4, 0, 3.5), f.at(1.4, 0, 3.5));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") == g_second; }));
	f.settle();
	CHECK(!f.has(eventSelector(f.second), "outside"));
}

TEST_CASE("with snap off the audio part editor moves and splits events where the mouse is", "[ui]")
{
	Fixture f;
	f.open();
	// Turned off while the editor is open.
	f.snapOff();
	// 0.27 seconds is off the grid of eighths of a second; a pixel of the display is under 2 ms.
	f.drag(f.at(0.25, 0), f.at(0.52, 0));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != 0; }));
	const auto moved = f.event(f.first).at("position").get<int64_t>();
	CHECK(std::abs(static_cast<double>(moved) - (0.27 * g_second)) < g_second / 200.0);
	f.tool("split");
	f.click(f.at(1.3, 0));
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 3; }));
	const auto length = f.event(f.second).at("length").get<int64_t>();
	CHECK(std::abs(static_cast<double>(length) - (0.3 * g_second)) < g_second / 200.0);
}

TEST_CASE("the audio part editor's ruler shows the display's stretch, which the zoom tool, the wheel and the ruler "
		  "zoom and scroll",
	"[ui]")
{
	Fixture f;
	f.open();
	const std::string ruler = ".ape-ruler";
	const auto shows = [&](double start, double end)
	{
		const Json found = f.elements(ruler);
		if (found.empty())
			return false;
		const Json& attributes = found.at(0).at("attributes");
		return std::abs(std::stod(attributes.value("start", "nan")) - start) < 0.02 &&
			std::abs(std::stod(attributes.value("end", "nan")) - end) < 0.02;
	};
	const Json displayBox = f.box(".ape-display");
	const double width = displayBox.at("width").get<double>();
	const auto displayTarget = [&](double fraction)
	{
		const Json lane = f.box(".ape-lane[lane=\"0\"]");
		const double x = displayBox.at("x").get<double>() + (fraction * width);
		const double y = lane.at("y").get<double>() + (lane.at("height").get<double>() / 2.0);
		return ui::Target{"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
	};
	const auto xAt = [&](double fraction)
	{
		const Json shown = f.box(ruler);
		return static_cast<int>(
			std::lround(shown.at("x").get<double>() + (fraction * shown.at("width").get<double>())));
	};
	const auto eventWidth = [&](uint64_t id)
	{ return f.box(eventSelector(id)).at("width").get<double>() / f.box(".ape-display").at("width").get<double>(); };
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	CHECK(std::abs(eventWidth(f.first) - 0.25) < 0.01);

	// The zoom tool zooms in by 2 around the click, with Alt out again (p. 101). The click is on a whole pixel: where
	// it is in the width.
	const double three =
		((static_cast<double>(pointOf(displayTarget(0.75)).x) - displayBox.at("x").get<double>()) / width);
	const double afterZoom = three;
	f.tool("zoom");
	f.click(displayTarget(0.75));
	REQUIRE(f.app.waitUntil([&] { return shows(afterZoom, afterZoom + 1.0); }));
	CHECK(std::abs(eventWidth(f.second) - 0.5) < 0.01);
	f.click(displayTarget(0.75), 1, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	// It zooms out no further than the parts' range.
	f.click(displayTarget(0.75), 1, {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(shows(0.0, 2.0));

	// Ctrl (Cmd) and the wheel zoom around the mouse, 1.25 per line; Shift and the wheel scroll a tenth of what shows
	// per line, as far as the parts' end; the plain wheel leaves the stretch.
	f.app.ui().wheel(f.window, displayTarget(0.5), 0.0F, -3.0F, {"ctrl"});
	const double length = 2.0 * std::pow(1.25, -3.0);
	REQUIRE(f.app.waitUntil([&] { return shows(1.0 - (length / 2), 1.0 + (length / 2)); }));
	f.app.ui().wheel(f.window, displayTarget(0.5), 0.0F, 1.0F, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return shows(1.0 - (length * 0.4), 1.0 + (length * 0.6)); }));
	f.app.ui().wheel(f.window, displayTarget(0.5), 0.0F, 1.0F);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(shows(1.0 - (length * 0.4), 1.0 + (length * 0.6)));
	f.app.ui().wheel(f.window, displayTarget(0.5), 0.0F, 20.0F, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return shows(2.0 - length, 2.0); }));
	f.app.ui().wheel(f.window, displayTarget(0.5), 0.0F, 10.0F, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));

	// A drag down in the ruler's lower half zooms in by 2 per 40 dp around where it started, which follows the mouse
	// across; up zooms out. One in its upper half doesn't zoom (p. 101).
	const Json rulerBox = f.box(ruler);
	const auto upper =
		static_cast<int>(std::lround(rulerBox.at("y").get<double>() + (rulerBox.at("height").get<double>() / 4)));
	const auto top =
		static_cast<int>(std::lround(rulerBox.at("y").get<double>() + (rulerBox.at("height").get<double>() * 3 / 4)));
	const auto dp40 = static_cast<int>(std::lround(40.0F * f.context().GetDensityIndependentPixelRatio()));
	f.app.ui().drag(
		f.window, ui::Target{"", 0, ui::Point{xAt(0.5), upper}}, ui::Target{"", 0, ui::Point{xAt(0.25), upper + dp40}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(shows(0.0, 2.0));
	f.app.ui().drag(
		f.window, ui::Target{"", 0, ui::Point{xAt(0.5), top}}, ui::Target{"", 0, ui::Point{xAt(0.25), top + dp40}});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return shows(0.75, 1.75); }));
	CHECK(std::abs(eventWidth(f.second) - 0.5) < 0.01);

	// The tools work in the stretch shown: a click selects the event where the display shows it.
	f.tool("objectSelection");
	f.click(displayTarget(0.5));
	REQUIRE(f.app.waitUntil([&] { return f.selection() == std::vector<uint64_t>{f.second}; }));

	f.app.ui().drag(f.window, ui::Target{"", 0, ui::Point{xAt(0.5), top}},
		ui::Target{"", 0, ui::Point{xAt(0.5), top - (2 * dp40)}});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
}

TEST_CASE(
	"the audio part editor's stretch stays in place at the least zoom and within the parts as they change", "[ui]")
{
	Fixture f;
	f.open();
	const auto shown = [&]
	{
		const Json found = f.elements(".ape-ruler");
		if (found.empty())
			return std::pair{-1.0, -1.0};
		const Json& attributes = found.at(0).at("attributes");
		return std::pair{std::stod(attributes.value("start", "nan")), std::stod(attributes.value("end", "nan"))};
	};
	const auto shows = [&](double start, double end)
	{
		const auto [from, to] = shown();
		return std::abs(from - start) < 0.01 && std::abs(to - end) < 0.01;
	};
	const Json displayBox = f.box(".ape-display");
	const double width = displayBox.at("width").get<double>();
	const auto displayTarget = [&](double fraction)
	{
		const Json lane = f.box(".ape-lane[lane=\"0\"]");
		const double x = displayBox.at("x").get<double>() + (fraction * width);
		const double y = lane.at("y").get<double>() + (lane.at("height").get<double>() / 2.0);
		return ui::Target{"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
	};
	const double three =
		((static_cast<double>(pointOf(displayTarget(0.75)).x) - displayBox.at("x").get<double>()) / width);

	// The zoom tool zooms in by 2 around the click, which stays at three quarters of the width, as far as a sixteenth
	// note (an eighth of a second at 120 BPM); a further click there leaves the stretch where it is.
	f.tool("zoom");
	for (int i = 0; i < 4; ++i)
		f.click(displayTarget(0.75));
	const double start = three * (2.0 - 0.125);
	REQUIRE(f.app.waitUntil([&] { return shows(start, start + 0.125); }));
	f.click(displayTarget(0.75));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(shows(start, start + 0.125));

	// Zoomed in near the part's end, the stretch keeps its length inside the part as it shortens.
	f.app.ui().wheel(f.window, displayTarget(0.5), 0.0F, 20.0F, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	f.click(displayTarget(0.75));
	REQUIRE(f.app.waitUntil([&] { return shows(three, three + 1.0); }));
	f.app.call("event.resize", {{"events", {f.part}}, {"edge", "end"}, {"delta", -g_second / 2}});
	REQUIRE(f.app.waitUntil([&] { return shows(0.5, 1.5); }));

	// Showing the whole range, it follows the part to its new end as it grows.
	f.click(displayTarget(0.5), 1, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 1.5); }));
	f.app.call("event.resize", {{"events", {f.part}}, {"edge", "end"}, {"delta", g_second / 2}});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
}

TEST_CASE("the audio part editor's lanes zoom vertically with the wheel, the keys and the zoom history", "[ui]")
{
	Fixture f;
	f.open();
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("audio-part-editor-window");
	REQUIRE(zone != nullptr);
	const auto shows = [&](double start, double end)
	{
		const Json found = f.elements(".ape-ruler");
		if (found.empty())
			return false;
		const Json& attributes = found.at(0).at("attributes");
		return std::abs(std::stod(attributes.value("start", "nan")) - start) < 0.02 &&
			std::abs(std::stod(attributes.value("end", "nan")) - end) < 0.02;
	};
	const auto laneHeight = [&]() { return f.box(".ape-lane[lane=\"0\"]").at("height").get<double>(); };
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	const double initial = laneHeight();
	REQUIRE(initial > 0.0);
	const auto heightIs = [&](double factor) { return std::abs((laneHeight() / initial) - factor) < 0.01; };
	// Ctrl (Cmd) - Shift and the wheel zoom the lanes by 1.25 per line (p. 101); the stretch across stays.
	f.app.ui().wheel(f.window, f.atFraction(0.5, 0, 0.05), 0.0F, -1.0F, {"ctrl", "shift"});
	REQUIRE(f.app.waitUntil([&] { return heightIs(1.25); }));
	CHECK(shows(0.0, 2.0));
	f.app.ui().wheel(f.window, f.atFraction(0.5, 0, 0.05), 0.0F, 1.0F, {"ctrl", "shift"});
	REQUIRE(f.app.waitUntil([&] { return heightIs(1.0); }));
	// The wheel's two steps are in the zoom history too: undo them until there is none left.
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return heightIs(1.25); }));
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return heightIs(1.0); }));
	// Shift+H and Shift+G zoom the lanes by 1.25, each a step of the zoom history.
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	f.app.ui().key(f.window, "Shift+H");
	REQUIRE(f.app.waitUntil([&] { return heightIs(1.25); }));
	f.app.ui().key(f.window, "Shift+H");
	REQUIRE(f.app.waitUntil([&] { return heightIs(1.5625); }));
	f.app.ui().key(f.window, "Shift+G");
	REQUIRE(f.app.waitUntil([&] { return heightIs(1.25); }));
	// Undo and Redo Zoom go through them.
	CHECK(f.app.keys().canRun("zoom.undo", *window, zone));
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return heightIs(1.5625); }));
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return heightIs(1.25); }));
	f.app.keys().run("zoom.redo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return heightIs(1.5625); }));
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return heightIs(1.0); }));
	CHECK(!f.app.keys().canRun("zoom.undo", *window, zone));
	// The lanes stop at eight times their height and at a quarter of it.
	for (int i = 0; i < 12; ++i)
		f.app.ui().wheel(f.window, f.atFraction(0.5, 0, 0.05), 0.0F, -10.0F, {"ctrl", "shift"});
	REQUIRE(f.app.waitUntil([&] { return heightIs(8.0); }));
	for (int i = 0; i < 16; ++i)
		f.app.ui().wheel(f.window, f.atFraction(0.5, 0, 0.05), 0.0F, 10.0F, {"ctrl", "shift"});
	REQUIRE(f.app.waitUntil([&] { return heightIs(0.25); }));
}

TEST_CASE("with Zoom Tool Standard Mode off, the audio part editor's zoom tool zooms its lanes too", "[ui]")
{
	Fixture f({1024, 600});
	f.app.call("event.set", {{"events", {f.second}}, {"lane", 30}});
	f.open();
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("audio-part-editor-window");
	REQUIRE(zone != nullptr);
	const auto shows = [&](double start, double end)
	{
		const Json found = f.elements(".ape-ruler");
		if (found.empty())
			return false;
		const Json& attributes = found.at(0).at("attributes");
		return std::abs(std::stod(attributes.value("start", "nan")) - start) < 0.02 &&
			std::abs(std::stod(attributes.value("end", "nan")) - end) < 0.02;
	};
	const auto laneHeight = [&](int lane)
	{ return f.box(".ape-lane[lane=\"" + std::to_string(lane) + "\"]").at("height").get<double>(); };
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	const double initial = laneHeight(2);
	REQUIRE(initial > 0.0);
	f.tool("zoom");

	// On by default (Zoom Tool Standard Mode: Horizontal Zooming Only), the rectangle zooms across only.
	f.press(f.atFraction(1.0, 2, 0.2));
	f.moveTo(f.atFraction(0.5, 3, 0.8));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	f.release();
	REQUIRE(f.app.waitUntil([&] { return shows(0.5, 1.0); }));
	CHECK(std::abs(laneHeight(2) - initial) < initial * 0.01);
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));

	// Off, the rectangle zooms the lanes it spans to fill the display, scrolled to its top, with the time across.
	f.app.call("settings.set", {{"key", "ui.zoomToolHorizontalOnly"}, {"value", false}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const ui::AudioPartEditor* editor = f.audioPartEditor();
			return editor != nullptr && !editor->zoomToolHorizontalOnly();
		}));
	const ui::Target from = f.atFraction(1.0, 2, 0.2);
	const ui::Target to = f.atFraction(0.5, 3, 0.8);
	const double rect = static_cast<double>(pointOf(to).y - pointOf(from).y);
	Rml::Element* body = f.context().GetDocument(0)->QuerySelector(".ape-body");
	REQUIRE(body != nullptr);
	const double client = body->GetClientHeight();
	REQUIRE(rect > 0.0);
	const double factor = std::min(std::max(client / rect, 0.25), 8.0);
	const double bodyTop = f.box(".ape-body").at("y").get<double>();
	const double laneTop = f.box(".ape-lane[lane=\"2\"]").at("y").get<double>();
	const double rectTopOffset = static_cast<double>(pointOf(from).y) - laneTop;
	f.press(from);
	f.moveTo(to);
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	f.release();
	REQUIRE(f.app.waitUntil([&] { return shows(0.5, 1.0); }));
	REQUIRE(f.app.waitUntil([&] { return std::abs(laneHeight(2) - (initial * factor)) < (initial * factor * 0.04); }));
	CHECK(std::abs(laneHeight(4) - (initial * factor)) < (initial * factor * 0.04));
	// The rectangle's top is at the top of the body, the lane's top as far above it as the rectangle started in it.
	CHECK(std::abs((f.box(".ape-lane[lane=\"2\"]").at("y").get<double>() - bodyTop) + (rectTopOffset * factor)) <= 4.0);
	// Both axes zoom in one step of the zoom history.
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	REQUIRE(f.app.waitUntil([&] { return std::abs(laneHeight(2) - initial) < initial * 0.01; }));
	CHECK(std::abs(f.box(".ape-lane[lane=\"2\"]").at("y").get<double>() - laneTop) <= 3.0);
	f.app.keys().run("zoom.redo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return shows(0.5, 1.0); }));
	REQUIRE(f.app.waitUntil([&] { return std::abs(laneHeight(2) - (initial * factor)) < (initial * factor * 0.04); }));
}

TEST_CASE("at eight times, the audio part editor's zoom tool scrolls its lanes to the rectangle's top", "[ui]")
{
	Fixture f({1024, 600});
	f.app.call("event.set", {{"events", {f.second}}, {"lane", 30}});
	f.open();
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("audio-part-editor-window");
	REQUIRE(zone != nullptr);
	const auto shows = [&](double start, double end)
	{
		const Json found = f.elements(".ape-ruler");
		if (found.empty())
			return false;
		const Json& attributes = found.at(0).at("attributes");
		return std::abs(std::stod(attributes.value("start", "nan")) - start) < 0.02 &&
			std::abs(std::stod(attributes.value("end", "nan")) - end) < 0.02;
	};
	const auto laneHeight = [&](int lane)
	{ return f.box(".ape-lane[lane=\"" + std::to_string(lane) + "\"]").at("height").get<double>(); };
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	const double initial = laneHeight(0);
	REQUIRE(initial > 0.0);
	const auto eightTimes = [&]() { return std::abs((laneHeight(0) / initial) - 8.0) < 0.01; };
	f.app.call("settings.set", {{"key", "ui.zoomToolHorizontalOnly"}, {"value", false}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const ui::AudioPartEditor* editor = f.audioPartEditor();
			return editor != nullptr && !editor->zoomToolHorizontalOnly();
		}));
	// Zoom the lanes to eight times their height, their limit.
	for (int i = 0; i < 12; ++i)
		f.app.ui().wheel(f.window, f.atFraction(0.5, 0, 0.05), 0.0F, -10.0F, {"ctrl", "shift"});
	REQUIRE(f.app.waitUntil(eightTimes));
	f.tool("zoom");
	Rml::Element* body = f.context().GetDocument(0)->QuerySelector(".ape-body");
	REQUIRE(body != nullptr);
	const Json bodyBox = f.box(".ape-body");
	const Json displayBox = f.box(".ape-display");
	const double bodyTop = bodyBox.at("y").get<double>();
	const double bodyHeight = bodyBox.at("height").get<double>();
	const double x = displayBox.at("x").get<double>() + (displayBox.at("width").get<double>() * 0.75);
	const double startY = bodyTop + (bodyHeight * 0.6);
	int lane = -1;
	double laneTop = 0.0;
	for (int each = 0; each <= 30; ++each)
	{
		const double top = f.box(".ape-lane[lane=\"" + std::to_string(each) + "\"]").at("y").get<double>();
		if (startY >= top && startY < top + laneHeight(each))
		{
			lane = each;
			laneTop = top;
			break;
		}
	}
	REQUIRE(lane >= 0);
	const double rectTopOffset = startY - laneTop;
	const std::string laneSelector = ".ape-lane[lane=\"" + std::to_string(lane) + "\"]";
	const ui::Target from{"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(startY))}};
	const ui::Target to{"", 0,
		ui::Point{static_cast<int>(
					  std::lround(displayBox.at("x").get<double>() + (displayBox.at("width").get<double>() * 0.25))),
			static_cast<int>(std::lround(bodyTop + (bodyHeight * 0.85)))}};
	f.press(from);
	f.moveTo(to);
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	f.release();
	REQUIRE(f.app.waitUntil([&] { return shows(0.5, 1.5); }));
	// The rectangle starts in the lower half of the view: its top scrolls to the top of the body, although the lanes
	// keep their height.
	REQUIRE(f.app.waitUntil([&] { return body->GetScrollTop() > 0.0F; }));
	CHECK(std::abs((f.box(laneSelector).at("y").get<double>() - bodyTop) + rectTopOffset) <= 4.0);
	CHECK(std::abs(static_cast<double>(body->GetScrollTop()) - (startY - displayBox.at("y").get<double>())) <= 4.0);
	// Undo Zoom goes back to where the lanes were.
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	REQUIRE(f.app.waitUntil(eightTimes));
	REQUIRE(f.app.waitUntil([&] { return body->GetScrollTop() == 0.0F; }));
	CHECK(std::abs(f.box(laneSelector).at("y").get<double>() - laneTop) <= 3.0);
}

TEST_CASE("the audio part editor's zoom presets menu adds, applies and organizes presets", "[ui]")
{
	Fixture f;
	f.open();
	const auto shows = [&](double start, double end)
	{
		const Json found = f.elements(".ape-ruler");
		if (found.empty())
			return false;
		const Json& attributes = found.at(0).at("attributes");
		return std::abs(std::stod(attributes.value("start", "nan")) - start) < 0.02 &&
			std::abs(std::stod(attributes.value("end", "nan")) - end) < 0.02;
	};
	const auto presets = [&] { return f.app.call("settings.get", {{"key", "ui.zoomPresets"}}).at("value"); };
	const std::string menu = "#ape-zoom-presets-menu-window";
	const auto choose = [&](const std::string& item)
	{
		f.app.ui().click(f.window, of(".ape-zoom-presets"), ui::MouseButton::Left, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const Json found = f.elements(item);
				return !found.empty() && found.at(0).value("visible", false);
			}));
		f.click(of(item));
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const Json found = f.elements(menu);
				return found.empty() || !found.at(0).value("visible", true);
			}));
	};
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));

	// Add ... names the stretch shown in a dialog; Escape cancels it, Enter saves it.
	choose(menu + " menuitem[ape-zoom-action=add]");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#zoom-preset-name").empty(); }));
	f.app.ui().text(f.window, "Detail");
	f.app.ui().key(f.window, "Escape");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#zoom-preset-name").empty(); }));
	CHECK(presets() == Json::array());
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	f.app.ui().key(f.window, "H");
	REQUIRE(f.app.waitUntil([&] { return shows(0.5, 1.5); }));
	choose(menu + " menuitem[ape-zoom-action=add]");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#zoom-preset-name").empty(); }));
	f.app.ui().text(f.window, "Detail");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return presets() == Json::array({{{"name", "Detail"}, {"seconds", 1.0}}}); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(menu + " menuitem[ape-zoom-preset=\"Detail\"]").size() == 1; }));

	// The preset applies keeping the left edge; Zoom Full shows the parts' whole range.
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	f.app.ui().key(f.window, "Shift+F");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	choose(menu + " menuitem[ape-zoom-preset=\"Detail\"]");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 1.0); }));
	choose(menu + " menuitem[ape-zoom-action=full]");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));

	// Presets changed from another client show in the menu.
	f.app.call("settings.set",
		{{"key", "ui.zoomPresets"},
			{"value",
				Json::array({{{"name", "Detail"}, {"seconds", 1.0}}, {{"name", "Overview"}, {"seconds", 2.0}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(menu + " menuitem[ape-zoom-preset]").size() == 2; }));
	const Json overview = f.elements(menu + " menuitem[ape-zoom-preset=\"Overview\"]");
	REQUIRE(overview.size() == 1);
	CHECK(overview.at(0).value("text", std::string()) == "Overview");

	// Organize ... renames and deletes the presets in one command.
	choose(menu + " menuitem[ape-zoom-action=organize]");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#zoom-presets-dialog .preset").size() == 2; }));
	f.click(of("#zoom-presets-dialog .preset input"));
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "Close-up");
	f.app.ui().click(f.window, {"#zoom-presets-dialog .preset button", 1, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(of("#zoom-presets-dialog button.primary"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#zoom-presets-dialog").empty(); }));
	REQUIRE(f.app.waitUntil([&] { return presets() == Json::array({{{"name", "Close-up"}, {"seconds", 1.0}}}); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(menu + " menuitem[ape-zoom-preset]").size() == 1; }));
	choose(menu + " menuitem[ape-zoom-preset=\"Close-up\"]");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 1.0); }));
}

TEST_CASE("a refused Organize in the audio part editor says why, in its window and the lower zone", "[ui]")
{
	Fixture f;
	f.open();
	const auto presets = [&] { return f.app.call("settings.get", {{"key", "ui.zoomPresets"}}).at("value"); };
	const Json initial =
		Json::array({{{"name", "Detail"}, {"seconds", 1.0}}, {{"name", "Overview"}, {"seconds", 2.0}}});
	f.app.call("settings.set", {{"key", "ui.zoomPresets"}, {"value", initial}});
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements("#ape-zoom-presets-menu-window menuitem[ape-zoom-preset]").size() == 2; }));

	// The editor window's Organize dialog renames Detail to the name Overview that is in use: the engine refuses the
	// whole change, the dialog closes and the window says why.
	const std::string menu = "#ape-zoom-presets-menu-window";
	f.app.ui().click(f.window, of(".ape-zoom-presets"), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements(menu + " menuitem[ape-zoom-action=organize]");
			return !found.empty() && found.at(0).value("visible", false);
		}));
	f.click(of(menu + " menuitem[ape-zoom-action=organize]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#zoom-presets-dialog .preset").size() == 2; }));
	f.click(of("#zoom-presets-dialog .preset input"));
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "Overview");
	f.click(of("#zoom-presets-dialog button.primary"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements("#ape-refused");
			return found.size() == 1 && found.at(0).value("visible", false) &&
				found.at(0).value("text", std::string()).find("Overview") != std::string::npos;
		}));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#zoom-presets-dialog").empty(); }));
	CHECK(presets() == initial);

	// The lower zone's audio part editor shows the reason too.
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", {f.part}}});
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.ui().dom(std::nullopt, "#lower-zone .ape-zoom-presets", 0).at("elements").size() == 1; }));
	const std::string lowerMenu = "#ape-zoom-presets-menu-lower";
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.ui().dom(std::nullopt, lowerMenu + " menuitem[ape-zoom-preset]", 0).at("elements").size() == 2;
		}));
	f.app.ui().click(std::nullopt, of("#lower-zone .ape-zoom-presets"), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found =
				f.app.ui().dom(std::nullopt, lowerMenu + " menuitem[ape-zoom-action=organize]", 0).at("elements");
			return !found.empty() && found.at(0).value("visible", false);
		}));
	f.app.ui().click(std::nullopt, of(lowerMenu + " menuitem[ape-zoom-action=organize]"), ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.ui().dom(std::nullopt, "#zoom-presets-dialog .preset", 0).at("elements").size() == 2; }));
	f.app.ui().click(std::nullopt, of("#zoom-presets-dialog .preset input"), ui::MouseButton::Left, 1, {});
	f.app.ui().key(std::nullopt, "Mod+A");
	f.app.ui().text(std::nullopt, "Overview");
	f.app.ui().click(std::nullopt, of("#zoom-presets-dialog button.primary"), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.app.ui().dom(std::nullopt, "#lower-zone #ape-refused", 0).at("elements");
			return found.size() == 1 && found.at(0).value("visible", false) &&
				found.at(0).value("text", std::string()).find("Overview") != std::string::npos;
		}));
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.ui().dom(std::nullopt, "#zoom-presets-dialog", 0).at("elements").empty(); }));
	CHECK(presets() == initial);
}

TEST_CASE("a right click in the audio part editor's display opens the toolbox, by the setting and modifiers", "[ui]")
{
	Fixture f;
	f.open();
	const auto toolbox = [&f] { return f.elements("#ape-toolbox").at(0).at("visible").get<bool>(); };
	const auto rightClick = [&f](const ui::Target& target, const std::vector<std::string>& modifiers)
	{
		f.app.ui().click(f.window, target, ui::MouseButton::Right, 1, modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
	};

	// Off, as by default: plain right click opens nothing; with a modifier the toolbox opens at the mouse, the current
	// tool checked.
	rightClick(f.at(0.25, 0), {});
	CHECK(!toolbox());
	rightClick(f.at(0.25, 0), {"shift"});
	REQUIRE(toolbox());
	CHECK(f.elements("#ape-toolbox > menuitem").size() == 12);
	CHECK(f.elements("#ape-toolbox > menuitem[checked]").at(0).at("attributes").at("ape-tool") == "objectSelection");
	f.click(of("#ape-toolbox > menuitem[ape-tool=erase]"));
	CHECK(f.audioPartEditor()->tool() == ui::AudioPartTool::Erase);
	CHECK(f.has(".ape-tool[ape-tool=erase]", "checked"));
	CHECK(!toolbox());

	// On: a right click without a modifier opens it, also on an event, which it leaves unselected; with one it opens
	// nothing.
	f.app.call("settings.set", {{"key", "ui.toolboxOnRightClick"}, {"value", true}});
	REQUIRE(f.app.waitUntil(
		[&f] { return !f.elements(".ape-display").at(0).at("attributes").value("contextmenu", "").empty(); }));
	rightClick(of(eventSelector(f.first)), {});
	REQUIRE(toolbox());
	CHECK(f.selection().empty());
	f.click(of("#ape-toolbox > menuitem[ape-tool=split]"));
	CHECK(f.audioPartEditor()->tool() == ui::AudioPartTool::Split);
	CHECK(f.has(".ape-tool[ape-tool=split]", "checked"));
	CHECK(f.events().size() == 2);
	rightClick(f.at(0.25, 0), {"ctrl"});
	CHECK(!toolbox());
	f.app.call("settings.set", {{"key", "ui.toolboxOnRightClick"}, {"value", false}});
}

TEST_CASE("the audio part editor's Activate Part menu searches parts and key commands cycle them", "[ui]")
{
	Fixture f;
	f.addOtherPart();
	const uint64_t guitar =
		f.app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	f.app.call("track.set", {{"track", f.track}, {"name", "Vocals"}});
	f.app.call("track.set", {{"track", guitar}, {"name", "Guitar"}});
	const uint64_t bridgeEvent =
		f.app
			.call("audioEvent.add",
				{{"track", guitar}, {"clip", f.clip}, {"position", 0}, {"offset", 0}, {"length", g_second / 2}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	const uint64_t bridge = f.app.call("event.toPart", {{"events", {bridgeEvent}}}).at("events").at(0).get<uint64_t>();
	f.app.call("event.set", {{"events", {f.part}}, {"name", "Verse"}});
	f.app.call("event.set", {{"events", {f.other}}, {"name", "Chorus"}});
	f.app.call("event.set", {{"events", {bridge}}, {"name", "Bridge"}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioParts").size() == 3; }));
	f.openParts({f.part, f.other, bridge});
	const std::vector<uint64_t> order = {f.part, f.other, bridge};
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json view = f.view();
			return view.at("open") == true && view.at("parts") == order && view.at("activePart") == f.part;
		}));
	const std::string menu = "#editor-active-part-menu";
	REQUIRE(f.app.waitUntil([&] { return f.elements(menu + " menuitem[active-part]").size() == 3; }));
	const auto item = [&](uint64_t id)
	{ return f.elements(menu + " menuitem[active-part=\"" + std::to_string(id) + "\"]").at(0); };
	const auto hidden = [](const Json& element)
	{
		const Json classes = element.value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "hidden") != classes.end();
	};
	const auto headers = [&] { return f.elements(menu + " menuitem.editor-menu-track"); };

	// The Activate Part for Editing menu's search field narrows the parts by name, in any case (pp. 701, 1143), and
	// hides track headings with no matching part.
	f.click(of("#editor-active-part"));
	REQUIRE(f.elements(menu + " input.editor-part-search").size() == 1);
	f.click(of(menu + " input.editor-part-search"));
	f.app.ui().text(f.window, "CHOR");
	REQUIRE(f.app.waitUntil([&] { return hidden(item(f.part)) && !hidden(item(f.other)) && hidden(item(bridge)); }));
	REQUIRE(headers().size() == 2);
	CHECK(!hidden(headers().at(0)));
	CHECK(hidden(headers().at(1)));
	// Choosing a filtered part activates it; opening the menu again shows every part.
	f.click(of(menu + " menuitem[active-part=\"" + std::to_string(f.other) + "\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("activePart") == f.other; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#editor-active-part").at(0).at("text") == "Chorus"; }));
	f.click(of("#editor-active-part"));
	REQUIRE(f.app.waitUntil([&] { return !hidden(item(f.part)) && !hidden(item(f.other)) && !hidden(item(bridge)); }));
	CHECK(!hidden(headers().at(0)));
	CHECK(!hidden(headers().at(1)));
	f.app.ui().key(f.window, "Escape");

	// Activate Next Part and Activate Previous Part (p. 702) come without default keys; the user gives them keys.
	CHECK(f.app.keys().keysFor("editor.activateNextPart").empty());
	CHECK(f.app.keys().keysFor("editor.activatePreviousPart").empty());
	const Json commands = f.app.keys().commands();
	const auto listed = [&](const std::string& id)
	{
		return std::any_of(
			commands.begin(), commands.end(), [&](const Json& entry) { return entry.at("command") == id; });
	};
	CHECK(listed("editor.activateNextPart"));
	CHECK(listed("editor.activatePreviousPart"));
	f.app.call("settings.set",
		{{"key", "ui.keyCommands"},
			{"value",
				{{{"command", "editor.activateNextPart"}, {"keys", {"Alt+F11"}}},
					{{"command", "editor.activatePreviousPart"}, {"keys", {"Alt+F12"}}}}}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			// macOS shows Alt as Opt.
			const auto shown = [](const char* keys)
			{ return std::vector<std::string>{ui::keyName(ui::parseKeys(keys))}; };
			return f.app.keys().keysFor("editor.activateNextPart") == shown("Alt+F11") &&
				f.app.keys().keysFor("editor.activatePreviousPart") == shown("Alt+F12");
		}));
	// Chorus is active; the parts follow in the menu's order and go round at the ends.
	const auto activate = [&](const std::string& keys, uint64_t expected)
	{
		std::string name = "Bridge";
		if (expected == f.part)
			name = "Verse";
		else if (expected == f.other)
			name = "Chorus";
		f.app.ui().key(f.window, keys);
		REQUIRE(f.app.waitUntil([&] { return f.view().at("activePart") == expected; }));
		REQUIRE(f.app.waitUntil([&] { return f.elements("#editor-active-part").at(0).at("text") == name; }));
	};
	activate("Alt+F11", bridge);
	activate("Alt+F11", f.part);
	activate("Alt+F12", bridge);
	activate("Alt+F12", f.other);

	// The lower zone's audio part editor cycles its parts the same way.
	f.click(of("#editor-move"));
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().lowerZoneEditor() != nullptr; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json lower = f.app.call("editor.get", {{"editor", "lower"}});
			return lower.at("open") == true && lower.at("activePart") == f.other;
		}));
	REQUIRE(f.app.appUi().docking().focus("project", "lower"));
	f.app.ui().key(std::nullopt, "Alt+F11");
	REQUIRE(
		f.app.waitUntil([&] { return f.app.call("editor.get", {{"editor", "lower"}}).at("activePart") == bridge; }));
	// Two presses before the view answers go on from the part the first asked for.
	f.app.ui().key(std::nullopt, "Alt+F11");
	f.app.ui().key(std::nullopt, "Alt+F11");
	REQUIRE(
		f.app.waitUntil([&] { return f.app.call("editor.get", {{"editor", "lower"}}).at("activePart") == f.other; }));
}

TEST_CASE("the audio part editor's Snap button switches snap and follows it", "[ui]")
{
	Fixture f;
	f.open();
	const auto snapOn = [&] { return f.app.call("snap.get").at("on").get<bool>(); };
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-snap", "checked"); }));
	f.click(of(".ape-snap"));
	REQUIRE(f.app.waitUntil([&] { return !snapOn() && !f.has(".ape-snap", "checked"); }));
	// Off, a move goes where the mouse is.
	f.drag(f.at(0.25, 0), f.at(0.52, 0));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") != 0; }));
	CHECK(f.event(f.first).at("position").get<int64_t>() % (g_second / 8) != 0);
	f.click(of(".ape-snap"));
	REQUIRE(f.app.waitUntil([&] { return snapOn() && f.has(".ape-snap", "checked"); }));
	// A change from MCP or Lua shows too.
	f.app.call("snap.set", {{"on", false}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-snap", "checked"); }));
	// J (Snap On/Off) works with the focus in the editor window.
	f.click(of(eventSelector(f.second)));
	f.app.ui().key(f.window, "J");
	REQUIRE(f.app.waitUntil([&] { return snapOn() && f.has(".ape-snap", "checked"); }));
}

TEST_CASE("Snap to Zero Crossing of the audio part editor moves splits and nudged ends to zero crossings", "[ui]")
{
	Fixture f;
	f.open();
	CHECK(!f.has(".ape-snap-zero", "checked"));
	f.tool("split");
	f.click(f.at(1.125, 0)); // clip frame 54000, off the sine's crossings (every 314.16 frames)
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 3; }));
	f.settle();
	CHECK(f.ran("event.split").at(0).at("parameters").at("zeroCrossing") == false);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 2; }));
	f.settle();
	f.click(of(".ape-snap-zero"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-snap-zero", "checked"); }));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("snap.get").at("zeroCrossing").get<bool>(); }));
	f.click(f.at(1.125, 0));
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 3; }));
	CHECK(f.ran("event.split").at(1).at("parameters").at("zeroCrossing") == true);
	int64_t cut = 0;
	for (const Json& each : f.events())
		if (each.at("position").get<int64_t>() > g_second && each.at("position").get<int64_t>() < g_second * 3 / 2)
			cut = each.at("position").get<int64_t>();
	CHECK(std::abs(static_cast<double>(cut) - (172.0 * 314.159265)) < 1.5); // the crossing nearest to frame 54000
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 2; }));
	f.settle();

	// The nudge buttons resize to a crossing too.
	f.app.call("snap.set", {{"format", "seconds"}, {"grid", "100ms"}, {"on", false}});
	f.tool("objectSelection");
	f.click(of(".ape-nudge-toggle"));
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	f.click(of(".ape-nudge[ape-nudge=endRight]"));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("length") != g_second / 2; }));
	const Json grown = f.event(f.second);
	CHECK(std::abs(grown.at("position").get<double>() + grown.at("length").get<double>() - (244.0 * 314.159265)) < 1.5);
}

TEST_CASE("the Audition button plays the selected events' section or the active part from the cursor", "[ui]")
{
	Fixture f;
	f.open();
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.start").size() == 1; }));
	const Json started = f.ran("audition.start").at(0).at("parameters");
	CHECK(started.at("track") == f.track);
	CHECK(started.at("position") == g_second);
	CHECK(started.at("end") == g_second * 3 / 2);
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-audition", "checked"); }));
	// It goes on until a second click stops it.
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.stop").size() == 1 && !f.has(".ape-audition", "checked"); }));
	// Without a selection: from the project cursor to the end of the active part (p. 700).
	f.click(f.at(1.75, 0));
	f.selects({});
	f.app.call("transport.locate", {{"position", g_second / 2}});
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.start").size() == 2; }));
	const Json fromCursor = f.ran("audition.start").at(1).at("parameters");
	CHECK(fromCursor.at("position") == g_second / 2);
	CHECK(fromCursor.at("end") == 2 * g_second);
	// The play tool's audition replaces it, and the button shows that.
	f.tool("play");
	f.click(f.at(0.25, 0));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-audition", "checked"); }));
}

TEST_CASE("the Audition button unchecks by itself when its section has played", "[ui]")
{
	Fixture f;
	f.app.call("audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}});
	f.open();
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.start").size() == 1 && f.has(".ape-audition", "checked"); }));
	const size_t stops = f.ran("audition.stop").size();
	// Played to the end of the event, offline: half a second is 24000 frames.
	f.app.call("audio.render", {{"frames", 20000}});
	f.app.call("transport.get");
	CHECK(f.has(".ape-audition", "checked"));
	f.app.call("audio.render", {{"frames", 8000}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-audition", "checked"); }));
	CHECK(f.ran("audition.stop").size() == stops); // the engine ended it, not a click
	// The next click plays it again at once, not stops a silent audition.
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.start").size() == 2 && f.has(".ape-audition", "checked"); }));
	CHECK(f.ran("audition.stop").size() == stops);
}

TEST_CASE("with Audition Loop on, the Audition button's section loops until a second click", "[ui]")
{
	Fixture f;
	f.app.call("audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}});
	f.open();
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	CHECK_FALSE(f.has(".ape-audition-loop", "checked"));
	f.click(of(".ape-audition-loop"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-audition-loop", "checked"); }));
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.start").size() == 1 && f.has(".ape-audition", "checked"); }));
	CHECK(f.ran("audition.start").at(0).at("parameters").at("loop") == true);
	// Twice the section's half a second: a looped audition doesn't end by itself.
	f.app.call("audio.render", {{"frames", 48000}});
	f.app.call("transport.get");
	CHECK(f.has(".ape-audition", "checked"));
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.stop").size() == 1 && !f.has(".ape-audition", "checked"); }));
	// Off again, the next audition plays once.
	f.click(of(".ape-audition-loop"));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-audition-loop", "checked"); }));
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.start").size() == 2; }));
	CHECK_FALSE(f.ran("audition.start").at(1).at("parameters").contains("loop"));
}

TEST_CASE("the Audition button plays the tracks of all selected events", "[ui]")
{
	Fixture f;
	f.app.call("audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}});
	const uint64_t guitar =
		f.app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const uint64_t bridgeEvent = f.app
									 .call("audioEvent.add",
										 {{"track", guitar}, {"clip", f.clip}, {"position", g_second / 4},
											 {"offset", 0}, {"length", g_second / 4}})
									 .at("event")
									 .at("id")
									 .get<uint64_t>();
	const uint64_t bridge = f.app.call("event.toPart", {{"events", {bridgeEvent}}}).at("events").at(0).get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioParts").size() == 2; }));
	f.openParts({f.part, bridge});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("parts").size() == 2; }));
	f.app.call("editor.set", {{"editor", "window"}, {"eventSelection", {f.second, bridgeEvent}}});
	f.selects({f.second, bridgeEvent});
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.start").size() == 1; }));
	const Json started = f.ran("audition.start").at(0).at("parameters");
	// From the first selected event's start to the last one's end, on both tracks.
	CHECK(started.at("position") == g_second / 4);
	CHECK(started.at("end") == g_second * 3 / 2);
	CHECK_FALSE(started.contains("track"));
	std::vector<uint64_t> tracks = started.at("tracks").get<std::vector<uint64_t>>();
	std::sort(tracks.begin(), tracks.end());
	CHECK(tracks == std::vector<uint64_t>{f.track, guitar});
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-audition", "checked"); }));
	// It plays both and ends with its section.
	f.app.call("audio.render", {{"frames", 70000}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-audition", "checked"); }));
}

TEST_CASE("the nudge key commands act on the audio part editor's selected events", "[ui]")
{
	Fixture f;
	f.app.call("snap.set", {{"format", "seconds"}, {"grid", "100ms"}, {"on", false}});
	f.open();
	// No event selected: the keys nudge nothing, not the audio part the project window has selected.
	f.click(f.at(1.75, 0));
	f.selects({});
	const size_t moves = f.ran("event.move").size();
	const size_t resizes = f.ran("event.resize").size();
	f.app.ui().key(f.window, "Mod+Right");
	f.app.ui().key(f.window, "Alt+Right");
	f.app.call("engine.version");
	CHECK(f.ran("event.move").size() == moves);
	CHECK(f.ran("event.resize").size() == resizes);
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	const size_t before = f.steps();
	f.app.ui().key(f.window, "Mod+Right"); // Move Right
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") == g_second + 4800; }));
	f.app.ui().key(f.window, "Alt+Right"); // Nudge End Right
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("length") == (g_second / 2) + 4800; }));
	f.app.ui().key(f.window, "Alt+Shift+Right"); // Nudge Start Right
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") == g_second + 9600; }));
	CHECK(f.steps() == before + 3);
	CHECK(f.event(f.first).at("position") == 0);
	CHECK(f.app.call("event.get", {{"events", {f.part}}}).at("events").at(0).at("start") == 0);
}

TEST_CASE("the zoom key commands and the zoom history act on the audio part editor's time axis", "[ui]")
{
	Fixture f;
	f.open();
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("audio-part-editor-window");
	REQUIRE(zone != nullptr);
	const auto shows = [&](double start, double end)
	{
		const Json found = f.elements(".ape-ruler");
		if (found.empty())
			return false;
		const Json& attributes = found.at(0).at("attributes");
		return std::abs(std::stod(attributes.value("start", "nan")) - start) < 0.02 &&
			std::abs(std::stod(attributes.value("end", "nan")) - end) < 0.02;
	};
	const auto key = [&](const char* name) { f.app.ui().key(f.window, name); };
	const size_t before = f.steps();
	f.click(of(eventSelector(f.first))); // the focus is in the editor
	f.selects({f.first});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	// Nothing to undo or redo yet.
	CHECK(!f.app.keys().canRun("zoom.undo", *window, zone));
	CHECK(!f.app.keys().canRun("zoom.redo", *window, zone));
	// H and G zoom by 2 around the middle of what shows, Shift+F shows everything.
	key("H");
	REQUIRE(f.app.waitUntil([&] { return shows(0.5, 1.5); }));
	key("H");
	REQUIRE(f.app.waitUntil([&] { return shows(0.75, 1.25); }));
	key("G");
	REQUIRE(f.app.waitUntil([&] { return shows(0.5, 1.5); }));
	// Every zoom is a step of the history, which Undo Zoom and Redo Zoom go through.
	CHECK(f.app.keys().canRun("zoom.undo", *window, zone));
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return shows(0.75, 1.25); }));
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return shows(0.5, 1.5); }));
	f.app.keys().run("zoom.redo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return shows(0.75, 1.25); }));
	// A new zoom drops what could be redone.
	key("Shift+F");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	CHECK(!f.app.keys().canRun("zoom.redo", *window, zone));
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return shows(0.75, 1.25); }));
	// A drag in the ruler is one step, however far it went.
	const Json ruler = f.box(".ape-ruler");
	const auto lower =
		static_cast<int>(std::lround(ruler.at("y").get<double>() + (ruler.at("height").get<double>() * 3 / 4)));
	const auto dp40 = static_cast<int>(std::lround(40.0F * f.context().GetDensityIndependentPixelRatio()));
	const auto xAt = [&](double fraction)
	{
		return static_cast<int>(
			std::lround(ruler.at("x").get<double>() + (fraction * ruler.at("width").get<double>())));
	};
	f.app.ui().drag(f.window, ui::Target{"", 0, ui::Point{xAt(0.5), lower}},
		ui::Target{"", 0, ui::Point{xAt(0.5), lower + (2 * dp40)}});
	REQUIRE(f.app.waitUntil([&] { return !shows(0.75, 1.25); }));
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return shows(0.75, 1.25); }));
	CHECK(f.steps() == before);
}

namespace
{
	// The audio part editor in the lower zone, with the event second selected and the focus in it. The part stays
	// selected in the project window around it.
	void focusLowerEditor(Fixture& f)
	{
		f.app.keys().run("window.lowerZoneEditor", Json::object(), f.app.main(), nullptr);
		const std::string second = "#lower-zone " + eventSelector(f.second);
		REQUIRE(f.app.waitUntil([&] { return !f.app.ui().dom(std::nullopt, second, 0).at("elements").empty(); }));
		f.app.ui().click(std::nullopt, of(second), ui::MouseButton::Left, 1, {});
		REQUIRE(f.app.waitUntil(
			[&]
			{
				return f.app.call("editor.get", {{"editor", "lower"}}).at("eventSelection") == Json::array({f.second});
			}));
	}
}

TEST_CASE("the nudge key commands also act in the audio part editor of the lower zone", "[ui]")
{
	Fixture f;
	f.app.call("snap.set", {{"format", "seconds"}, {"grid", "100ms"}, {"on", false}});
	f.open();
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.display.select({f.part});
	focusLowerEditor(f);
	const size_t before = f.steps();
	f.app.ui().key(std::nullopt, "Mod+Right");
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") == g_second + 4800; }));
	CHECK(f.steps() == before + 1);
	CHECK(f.event(f.first).at("position") == 0);
	CHECK(f.app.call("event.get", {{"events", {f.part}}}).at("events").at(0).at("start") == 0);
	// With no event selected the keys do nothing, and the project window's part stays where it is.
	f.app.call("editor.set", {{"editor", "lower"}, {"eventSelection", Json::array()}});
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.ui().dom(std::nullopt, "#lower-zone .ape-event.selected", 0).at("elements").empty(); }));
	const size_t moves = f.ran("event.move").size();
	f.app.ui().key(std::nullopt, "Mod+Right");
	f.app.call("engine.version");
	CHECK(f.ran("event.move").size() == moves);
	CHECK(f.app.call("event.get", {{"events", {f.part}}}).at("events").at(0).at("start") == 0);
}

TEST_CASE("the key commands list a default key bound in several zones once", "[ui]")
{
	Fixture f;
	const Json commands = f.app.keys().commands();
	const auto listed = std::find_if(
		commands.begin(), commands.end(), [](const Json& entry) { return entry.at("command") == "edit.nudgeRight"; });
	REQUIRE(listed != commands.end());
	CHECK(listed->at("keys") == Json::array({"Mod+Right"}));
}

TEST_CASE("keys the user gives the nudge commands work in the audio part editor", "[ui]")
{
	Fixture f;
	f.app.call("snap.set", {{"format", "seconds"}, {"grid", "100ms"}, {"on", false}});
	f.open();
	f.app.call("settings.set",
		{{"key", "ui.keyCommands"}, {"value", {{{"command", "edit.nudgeRight"}, {"keys", {"Mod+Alt+F9"}}}}}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const std::vector<std::string> keys = f.app.keys().keysFor("edit.nudgeRight");
			return keys.size() == 1 && keys.front().find("F9") != std::string::npos;
		}));
	// In the editor window the new keys move the selected event, and the old ones do nothing.
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	f.app.ui().key(f.window, "Mod+Alt+F9");
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") == g_second + 4800; }));
	f.app.ui().key(f.window, "Mod+Right");
	f.app.call("engine.version");
	CHECK(f.event(f.second).at("position") == g_second + 4800);
	CHECK(f.app.call("event.get", {{"events", {f.part}}}).at("events").at(0).at("start") == 0);
	// And in the lower zone, where they don't reach what the project window has selected.
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.display.select({f.part});
	focusLowerEditor(f);
	f.app.ui().key(std::nullopt, "Mod+Alt+F9");
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") == g_second + 9600; }));
	CHECK(f.event(f.first).at("position") == 0);
	CHECK(f.app.call("event.get", {{"events", {f.part}}}).at("events").at(0).at("start") == 0);
}

TEST_CASE("commands bound everywhere quantize the selected events of the audio part editor of the lower zone", "[ui]")
{
	Fixture f;
	f.open();
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.display.select({f.part});
	focusLowerEditor(f);
	Rml::Element* lowerZone = f.app.main().context().GetDocument(0)->GetElementById("lower-zone");
	REQUIRE(lowerZone != nullptr);
	// The app has the editor's selection once Quantize is enabled.
	REQUIRE(f.app.waitUntil([&] { return f.app.keys().canRun("edit.quantize", f.app.main(), lowerZone); }));
	const size_t applied = f.ran("quantize.apply").size();
	f.app.ui().key(std::nullopt, "Q");
	REQUIRE(f.app.waitUntil([&] { return f.ran("quantize.apply").size() == applied + 1; }));
	// The editor's selected event only: not the part the project window has selected around it.
	const Json parameters = f.ran("quantize.apply").at(applied).at("parameters");
	CHECK(parameters.at("events") == Json::array({f.second}));
	CHECK(parameters.at("audioParts") == Json::array());
	// With no event selected there is nothing to quantize, and the project window's part stays out of it.
	f.app.call("editor.set", {{"editor", "lower"}, {"eventSelection", Json::array()}});
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.ui().dom(std::nullopt, "#lower-zone .ape-event.selected", 0).at("elements").empty(); }));
	REQUIRE(f.app.waitUntil([&] { return !f.app.keys().canRun("edit.quantize", f.app.main(), lowerZone); }));
	f.app.ui().key(std::nullopt, "Q");
	f.app.call("engine.version");
	CHECK(f.ran("quantize.apply").size() == applied + 1);
}

TEST_CASE("Quantize and Reset Quantize act on the selected events of the audio part editor", "[ui]")
{
	Fixture f;
	f.open();
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* editorZone = window->context().GetDocument(0)->GetElementById("main-zone");
	REQUIRE(editorZone != nullptr);
	// The first event a little off the grid (1/25 s: the sixteenth grid steps an eighth of a second), the second on it.
	const int64_t off = g_second / 25;
	f.app.call("event.move", {{"events", {f.first}}, {"delta", off}});
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == off; }));
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	// The command's target is the selection of the view the app took from the engine, which follows the editor's and
	// the engine's selection a step later: a command run before it has no events to act on.
	REQUIRE(f.app.waitUntil([&] { return f.app.keys().canRun("edit.quantize", *window, editorZone); }));
	CHECK(f.app.keys().canRun("edit.resetQuantize", *window, editorZone));
	// The MIDI menu has nothing to run on here, and Delete nothing that it deletes (#2899, #3004).
	for (const char* command : {"editor.openKey", "editor.openDrum", "editor.openList", "midi.transposeSetup",
			 "midi.functionsLegato", "midi.calculateTempo", "edit.delete"})
	{
		INFO(command);
		CHECK(!f.app.keys().canRun(command, *window, editorZone));
	}
	const size_t before = f.steps();
	f.app.keys().run("edit.quantize", Json::object(), *window, editorZone);
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == 0; }));
	CHECK(f.event(f.second).at("position") == g_second);
	CHECK(f.steps() == before + 1);
	f.app.keys().run("edit.resetQuantize", Json::object(), *window, editorZone);
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == off; }));
	CHECK(f.steps() == before + 2);
	// An event that is not selected stays where it is.
	f.app.call("event.move", {{"events", {f.second}}, {"delta", off}});
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") == g_second + off; }));
	f.app.keys().run("edit.quantize", Json::object(), *window, editorZone);
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == 0; }));
	CHECK(f.event(f.second).at("position") == g_second + off);
}

TEST_CASE("the audio part editor's toolbar applies quantize to the selected events, chooses presets, switches soft "
		  "and warp quantizing and opens the panel",
	"[ui]")
{
	Fixture f;
	f.open();
	const auto settings = [&] { return f.app.call("quantize.get").at("settings"); };
	// The first event a little off the grid, the second on it; only the selected first one is quantized.
	const int64_t off = g_second / 25;
	f.app.call("event.move", {{"events", {f.first}}, {"delta", off}});
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == off; }));
	f.app.call("event.move", {{"events", {f.second}}, {"delta", off}});
	REQUIRE(f.app.waitUntil([&] { return f.event(f.second).at("position") == g_second + off; }));
	f.click(of(eventSelector(f.first)));
	f.selects({f.first});
	for (const char* id : {"apply", "presets", "soft", "warp", "panel"})
		CHECK(f.elements(std::string("#ape-quantize-") + id).size() == 1);
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* editorZone = window->context().GetDocument(0)->GetElementById("main-zone");
	REQUIRE(editorZone != nullptr);
	// The button runs the command on the selection of the view the app took from the engine, which follows the editor's
	// selection a step later: a click before it has no events to act on.
	REQUIRE(f.app.waitUntil([&] { return f.app.keys().canRun("edit.quantize", *window, editorZone); }));
	f.click(of("#ape-quantize-apply"));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == 0; }));
	CHECK(f.event(f.second).at("position") == g_second + off);
	// A preset, soft and warp quantizing show what the project's settings are.
	f.click(of("#ape-quantize-presets"));
	REQUIRE(
		f.app.waitUntil([&] { return f.elements("menuitem[toolbar-preset=\"1/8\"]").at(0).value("visible", false); }));
	f.click(of("menuitem[toolbar-preset=\"1/8\"]"));
	REQUIRE(f.app.waitUntil([&] { return settings().at("grid") == "1/8"; }));
	f.click(of("#ape-quantize-soft"));
	REQUIRE(f.app.waitUntil([&] { return settings().at("soft") == true && f.has("#ape-quantize-soft", "checked"); }));
	f.click(of("#ape-quantize-warp"));
	REQUIRE(f.app.waitUntil(
		[&] { return settings().at("warpQuantize") == true && f.has("#ape-quantize-warp", "checked"); }));
	f.click(of("#ape-quantize-warp"));
	REQUIRE(f.app.waitUntil([&] { return !f.has("#ape-quantize-warp", "checked"); }));
	f.click(of("#ape-quantize-panel"));
	REQUIRE(
		f.app.waitUntil([&] { return f.app.ui().dom(std::nullopt, "#quantize-panel", 0).at("elements").size() == 1; }));
}

TEST_CASE("Show Part Borders grays out the other parts and marks the active part's start and end in the ruler", "[ui]")
{
	Fixture f;
	f.addOtherPart();
	f.openParts({f.part, f.other});
	REQUIRE(f.app.waitUntil([&] { return f.elements(eventSelector(f.third)).size() == 1; }));
	f.app.call("editor.set", {{"editor", "window"}, {"activePart", f.part}});
	const auto border = [&](const char* edge) { return ".ape-part-border[edge=" + std::string(edge) + "]"; };
	// Off at first: nothing is grayed out, and the borders are not shown.
	CHECK_FALSE(f.has(".audio-part-editor", "part-borders"));
	CHECK_FALSE(f.has(".ape-part-borders-toggle", "checked"));
	CHECK_FALSE(f.elements(border("start")).at(0).value("visible", false));
	f.click(of(".ape-part-borders-toggle"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".audio-part-editor", "part-borders"); }));
	CHECK(f.has(".ape-part-borders-toggle", "checked"));
	CHECK_FALSE(f.has(eventSelector(f.first), "other-part"));
	CHECK(f.has(eventSelector(f.third), "other-part"));
	// The borders sit at the active part's start and end (0 to 2 seconds), named as the part is.
	const std::string name = f.display.project().at("audioParts").at(0).at("name").get<std::string>();
	CHECK(f.elements(border("start")).at(0).value("text", "") == name);
	const Json first = f.box(eventSelector(f.first));
	const Json second = f.box(eventSelector(f.second));
	CHECK(std::abs(f.box(border("start")).at("x").get<double>() - first.at("x").get<double>()) < 1.5);
	const Json end = f.box(border("end"));
	CHECK(std::abs(end.at("x").get<double>() + end.at("width").get<double>() - second.at("x").get<double>() -
			  (2.0 * second.at("width").get<double>())) < 1.5);
	// Another part active moves them to its start and end (3 to 3.5 seconds) with its name, and switching it off puts
	// everything back.
	f.app.call("editor.set", {{"editor", "window"}, {"activePart", f.other}});
	REQUIRE(f.app.waitUntil([&] { return f.has(eventSelector(f.first), "other-part"); }));
	CHECK_FALSE(f.has(eventSelector(f.third), "other-part"));
	const Json third = f.box(eventSelector(f.third));
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.box(border("start")).at("x").get<double>() - third.at("x").get<double>()) < 1.5; }));
	const Json otherEnd = f.box(border("end"));
	CHECK(std::abs(otherEnd.at("x").get<double>() + otherEnd.at("width").get<double>() - third.at("x").get<double>() -
			  third.at("width").get<double>()) < 1.5);
	std::string otherName;
	for (const Json& each : f.display.project().at("audioParts"))
		if (each.at("id").get<uint64_t>() == f.other)
			otherName = each.at("name").get<std::string>();
	CHECK_FALSE(otherName.empty());
	CHECK(f.elements(border("start")).at(0).value("text", "") == otherName);
	CHECK(f.elements(border("end")).at(0).value("text", "") == otherName);
	f.click(of(".ape-part-borders-toggle"));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".audio-part-editor", "part-borders"); }));
	CHECK_FALSE(f.has(".ape-part-borders-toggle", "checked"));
}

TEST_CASE("dragging a part border in the audio part editor's ruler resizes the active part", "[ui]")
{
	Fixture f;
	f.open();
	f.click(of(".ape-part-borders-toggle"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".audio-part-editor", "part-borders"); }));
	const auto part = [&] { return f.app.call("project.get").at("audioParts").at(0); };
	// The seconds the display shows, as the ruler says.
	const auto range = [&]
	{
		const Json attributes = f.elements(".ape-ruler").at(0).at("attributes");
		return std::stod(attributes.value("end", "nan")) - std::stod(attributes.value("start", "nan"));
	};
	// The middle of a border, and where the mouse is to drag it by seconds from there.
	const auto middle = [&](const std::string& edge)
	{
		const Json box = f.box(".ape-part-border[edge=" + edge + "]");
		return ui::Point{static_cast<int>(box.at("x").get<double>() + (box.at("width").get<double>() / 2.0)),
			static_cast<int>(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0))};
	};
	const auto moved = [&](ui::Point from, double seconds)
	{
		const double width = f.box(".ape-display").at("width").get<double>();
		return ui::Point{from.x + static_cast<int>(std::lround(seconds / range() * width)), from.y};
	};
	const auto drag = [&](const std::string& edge, double seconds)
	{
		const ui::Point from = middle(edge);
		f.drag({"", 0, from}, {"", 0, moved(from, seconds)});
	};
	// The part's range and a quarter more beyond its end: room to drag the end outwards with the mouse in the window.
	REQUIRE(f.app.waitUntil([&] { return std::abs(range() - 2.5) < 0.02; }));
	const ui::Point beyond = moved(middle("end"), 0.5);
	const Json display = f.box(".ape-display");
	CHECK(beyond.x < display.at("x").get<double>() + display.at("width").get<double>());
	drag("end", 0.5);
	REQUIRE(f.app.waitUntil([&] { return part().at("length").get<int64_t>() == g_second * 5 / 2; }));
	CHECK(f.event(f.second).at("position") == g_second);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return std::abs(range() - 2.5) < 0.02; }));
	// The end goes from 2 to 1.5 seconds; the events keep their time.
	drag("end", -0.5);
	REQUIRE(f.app.waitUntil([&] { return part().at("length").get<int64_t>() == g_second * 3 / 2; }));
	CHECK(f.event(f.second).at("position") == g_second);
	// The display shows the part's range and its room, which are shorter now.
	REQUIRE(f.app.waitUntil([&] { return std::abs(range() - 1.875) < 0.02; }));
	// The start goes from 0 to half a second, snapped to the grid, in one undo step.
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-part-border[edge=start]", "hidden"); }));
	drag("start", 0.52);
	REQUIRE(f.app.waitUntil([&] { return part().at("position").get<int64_t>() == g_second / 2; }));
	CHECK(part().at("length").get<int64_t>() == g_second);
	CHECK(f.event(f.first).at("position") == 0);
	f.app.call("history.undo");
	CHECK(part().at("position").get<int64_t>() == 0);
}

TEST_CASE("a part border in the audio part editor stops at the other edge, and Escape drops its drag", "[ui]")
{
	Fixture f;
	f.open();
	f.click(of(".ape-part-borders-toggle"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".audio-part-editor", "part-borders"); }));
	const auto part = [&] { return f.app.call("project.get").at("audioParts").at(0); };
	const std::string start = ".ape-part-border[edge=start]";
	const std::string end = ".ape-part-border[edge=end]";
	const auto left = [&](const std::string& selector) { return f.box(selector).at("x").get<double>(); };
	const auto right = [&](const std::string& selector)
	{ return left(selector) + f.box(selector).at("width").get<double>(); };
	const auto middle = [&](const std::string& selector)
	{
		const Json box = f.box(selector);
		return ui::Point{static_cast<int>(box.at("x").get<double>() + (box.at("width").get<double>() / 2.0)),
			static_cast<int>(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0))};
	};
	const size_t before = f.steps();
	const double endAt = right(end);
	const ui::Point onEnd = middle(end);
	f.press({"", 0, onEnd});
	f.moveTo({"", 0, ui::Point{onEnd.x - 200, onEnd.y}});
	REQUIRE(f.app.waitUntil([&] { return right(end) < endAt - 100.0; }));
	f.app.ui().key(f.window, "Escape");
	REQUIRE(f.app.waitUntil([&] { return std::abs(right(end) - endAt) < 1.5; }));
	f.release();
	CHECK(part().at("length").get<int64_t>() == 2 * g_second);
	CHECK(f.steps() == before);
	// The start dragged past the end stops there, and leaves the part the shortest it can be: one sample.
	const ui::Point onStart = middle(start);
	const Json display = f.box(".ape-display");
	const ui::Point past{
		static_cast<int>(display.at("x").get<double>() + display.at("width").get<double>()) - 2, onStart.y};
	f.press({"", 0, onStart});
	f.moveTo({"", 0, past});
	REQUIRE(f.app.waitUntil([&] { return std::abs(left(start) - endAt) < 1.5; }));
	f.release();
	REQUIRE(f.app.waitUntil([&] { return part().at("length").get<int64_t>() == 1; }));
}

TEST_CASE("the audio part editor's part borders don't drag a locked part and count as the ruler", "[ui]")
{
	Fixture f;
	f.open();
	f.click(of(".ape-part-borders-toggle"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".audio-part-editor", "part-borders"); }));
	const auto part = [&] { return f.app.call("project.get").at("audioParts").at(0); };
	const std::string end = ".ape-part-border[edge=end]";
	const auto middle = [&]
	{
		const Json box = f.box(end);
		return ui::Point{static_cast<int>(box.at("x").get<double>() + (box.at("width").get<double>() / 2.0)),
			static_cast<int>(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0))};
	};
	f.app.call("event.set", {{"events", {part().at("id")}}, {"lock", true}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const ui::AudioPartEditor* editor = f.audioPartEditor();
			return editor != nullptr && editor->project().at("audioParts").at(0).at("lock") == true;
		}));
	const ui::Point from = middle();
	f.press({"", 0, from});
	f.moveTo({"", 0, ui::Point{from.x - 200, from.y}});
	CHECK(middle().x == from.x);
	f.release();
	CHECK(part().at("length").get<int64_t>() == 2 * g_second);
	// Over a border the wheel with Ctrl zooms, and a right click opens the ruler's format menu.
	const auto range = [&]
	{
		const Json attributes = f.elements(".ape-ruler").at(0).at("attributes");
		return std::stod(attributes.value("end", "nan")) - std::stod(attributes.value("start", "nan"));
	};
	const double whole = range();
	f.app.ui().wheel(f.window, of(end), 0.0F, -3.0F, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return range() < whole - 0.1; }));
	f.app.ui().wheel(f.window, of(".ape-ruler"), 0.0F, 20.0F, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return std::abs(range() - whole) < 0.02; }));
	f.app.ui().click(f.window, of(end), ui::MouseButton::Right, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.elements("menuitem[ape-format=seconds]").at(0).value("visible", false); }));
}

TEST_CASE("a part border outside the stretch the audio part editor shows is hidden", "[ui]")
{
	Fixture f;
	f.open();
	f.click(of(eventSelector(f.first))); // the focus is in the editor
	f.selects({f.first});
	f.click(of(".ape-part-borders-toggle"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".audio-part-editor", "part-borders"); }));
	const auto border = [&](const char* edge) { return ".ape-part-border[edge=" + std::string(edge) + "]"; };
	// The part's start and end are the edges of the whole range, which shows at first.
	CHECK_FALSE(f.has(border("start"), "hidden"));
	CHECK_FALSE(f.has(border("end"), "hidden"));
	// Zoomed in around the middle (1 second), neither of the part's ends (0 and 2 seconds) shows.
	f.app.ui().key(f.window, "H");
	f.app.ui().key(f.window, "H");
	REQUIRE(f.app.waitUntil([&] { return f.has(border("start"), "hidden") && f.has(border("end"), "hidden"); }));
	f.app.ui().key(f.window, "Shift+F");
	REQUIRE(f.app.waitUntil([&] { return !f.has(border("start"), "hidden") && !f.has(border("end"), "hidden"); }));
}

TEST_CASE("scrolling the audio part editor with Shift and the wheel is no step of its zoom history", "[ui]")
{
	Fixture f;
	f.open();
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("audio-part-editor-window");
	REQUIRE(zone != nullptr);
	const auto shows = [&](double start, double end)
	{
		const Json found = f.elements(".ape-ruler");
		if (found.empty())
			return false;
		const Json& attributes = found.at(0).at("attributes");
		return std::abs(std::stod(attributes.value("start", "nan")) - start) < 0.02 &&
			std::abs(std::stod(attributes.value("end", "nan")) - end) < 0.02;
	};
	f.click(of(eventSelector(f.first))); // the focus is in the editor
	f.selects({f.first});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	f.app.ui().key(f.window, "H");
	REQUIRE(f.app.waitUntil([&] { return shows(0.5, 1.5); }));
	// A tenth of what shows per line: scrolled, and still the one step.
	const Json box = f.box(".ape-display");
	const Json lane = f.box(".ape-lane[lane=\"0\"]");
	const ui::Target target{"", 0,
		ui::Point{static_cast<int>(std::lround(box.at("x").get<double>() + (box.at("width").get<double>() / 2))),
			static_cast<int>(std::lround(lane.at("y").get<double>() + (lane.at("height").get<double>() / 2)))}};
	f.app.ui().wheel(f.window, target, 0.0F, 2.0F, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return shows(0.7, 1.7); }));
	CHECK(f.app.keys().canRun("zoom.undo", *window, zone));
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	CHECK(!f.app.keys().canRun("zoom.undo", *window, zone));
}

TEST_CASE("Create Groove Quantize Preset acts on the selected event of the audio part editor", "[ui]")
{
	Fixture f;
	f.open();
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* editorZone = window->context().GetDocument(0)->GetElementById("main-zone");
	REQUIRE(editorZone != nullptr);
	// Without a selected event it is disabled, and the project window's part around the editor does not count.
	CHECK(!f.app.keys().canRun("edit.createGrooveQuantize", *window, editorZone));
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	// The app's own selection follows the editor's a step later.
	REQUIRE(f.app.waitUntil([&] { return f.app.keys().canRun("edit.createGrooveQuantize", *window, editorZone); }));
	f.app.keys().run("edit.createGrooveQuantize", Json::object(), *window, editorZone);
	// The sine has no hitpoints, so the engine refuses the preset; what counts is the event it was asked about.
	REQUIRE(f.app.waitUntil([&] { return f.ran("quantize.extractGroove").size() == 1; }));
	const Json parameters = f.ran("quantize.extractGroove").at(0).at("parameters");
	CHECK(parameters.at("event") == f.second);
	CHECK(!parameters.contains("part"));
}

TEST_CASE(
	"Quantize from no zone takes the audio part editor's selected events before the project window's part", "[ui]")
{
	Fixture f;
	f.open();
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* editorZone = window->context().GetDocument(0)->GetElementById("main-zone");
	REQUIRE(editorZone != nullptr);
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	// The app has the editor's selection once Quantize is enabled in the editor's zone.
	REQUIRE(f.app.waitUntil([&] { return f.app.keys().canRun("edit.quantize", *window, editorZone); }));
	const size_t applied = f.ran("quantize.apply").size();
	f.app.keys().run("edit.quantize", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.ran("quantize.apply").size() == applied + 1; }));
	// The editor's selected event only: not the part the project window has selected.
	const Json parameters = f.ran("quantize.apply").at(applied).at("parameters");
	CHECK(parameters.at("events") == Json::array({f.second}));
	CHECK(parameters.at("audioParts") == Json::array());
}

TEST_CASE("the Audition button clears when another audition replaces it and closing the editor stops it", "[ui]")
{
	Fixture f;
	f.open();
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-audition", "checked"); }));
	const uint64_t other =
		f.app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	f.app.call("audition.start", {{"track", other}, {"position", 0}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-audition", "checked"); }));
	// A second click starts it again, not stops the other audition.
	const size_t stops = f.ran("audition.stop").size();
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-audition", "checked"); }));
	CHECK(f.ran("audition.stop").size() == stops);
	// Closing the editor ends the audition it started.
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	CHECK(f.ran("audition.stop").size() == stops + 1);
}

TEST_CASE(
	"the audio part editor's snap type and grid type menus set the project's snap settings and follow them", "[ui]")
{
	Fixture f;
	f.open();
	const auto snap = [&] { return f.app.call("snap.get"); };
	// The toolbar has both menus, showing the project's snap settings.
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements(".ape-snap-type").size() == 1 && f.elements(".ape-grid-type").size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-snap-type").at(0).value("text", "") == "Grid"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-grid-type").at(0).value("text", "") == "Use Quantize"; }));
	const size_t steps = f.steps();

	// Picking a snap type sends it to the engine, and the button shows it.
	f.click(of(".ape-snap-type"));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements("menuitem[ape-snap-type=eventsGridCursor]").at(0).value("visible", false); }));
	f.click(of("menuitem[ape-snap-type=eventsGridCursor]"));
	REQUIRE(f.app.waitUntil([&] { return snap().at("type") == "eventsGridCursor"; }));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements(".ape-snap-type").at(0).value("text", "") == "Events + Grid + Cursor"; }));
	CHECK(f.has("menuitem[ape-snap-type=eventsGridCursor]", "checked"));
	CHECK(!f.has("menuitem[ape-snap-type=grid]", "checked"));
	f.app.ui().key(f.window, "Escape");

	// Picking a grid type sends it too; the menu has the format's grid types.
	f.click(of(".ape-grid-type"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("menuitem[ape-grid-type=beat]").at(0).value("visible", false); }));
	f.click(of("menuitem[ape-grid-type=beat]"));
	REQUIRE(f.app.waitUntil([&] { return snap().at("grid") == "beat"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-grid-type").at(0).value("text", "") == "Beat"; }));
	CHECK(f.has("menuitem[ape-grid-type=beat]", "checked"));
	CHECK(!f.has("menuitem[ape-grid-type=quantize]", "checked"));
	f.app.ui().key(f.window, "Escape");
	CHECK(f.steps() == steps);

	// At 120 BPM the beat grid's lines are half a second apart: the first event dragged to 0.37 seconds goes to 0.5
	// seconds, not to the quantize grid's 0.375.
	f.drag(f.at(0.25, 0), f.at(0.62, 0));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("position") == g_second / 2; }));

	// The menus follow changes from MCP: another snap type, grid and format.
	f.app.call("snap.set", {{"type", "cursor"}, {"format", "seconds"}, {"grid", "10ms"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-snap-type").at(0).value("text", "") == "Cursor"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-grid-type").at(0).value("text", "") == "10ms"; }));
	CHECK(f.has("menuitem[ape-snap-type=cursor]", "checked"));
	CHECK(!f.has("menuitem[ape-snap-type=eventsGridCursor]", "checked"));
	// The menu lists the grids of the editor's ruler format (p. 697), here Bars+Beats, not those of the snap
	// settings' format; the button still shows the chosen grid.
	CHECK(f.elements("menuitem[ape-grid-type=bar]").size() == 1);
	CHECK(f.elements("menuitem[ape-grid-type=10ms]").empty());
	CHECK(f.elements("menuitem[ape-grid-type]").size() == 4);

	// The editor's ruler on Seconds while the project stays on Bars+Beats: the menu lists the time-based grids.
	f.click(of(".ape-ruler-format"));
	f.click(of("menuitem[ape-format=seconds]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("menuitem[ape-grid-type=10ms]").size() == 1; }));
	CHECK(f.elements("menuitem[ape-grid-type=bar]").empty());
	CHECK(f.elements("menuitem[ape-grid-type]").size() == 4);
	CHECK(f.has("menuitem[ape-grid-type=10ms]", "checked"));

	// With the snap settings on Bars+Beats again, the menu keeps the ruler's grids, and a pick sends its format.
	f.app.call("snap.set", {{"format", "barsBeats"}, {"grid", "beat"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-grid-type").at(0).value("text", "") == "Beat"; }));
	CHECK(f.elements("menuitem[ape-grid-type=100ms]").size() == 1);
	f.click(of(".ape-grid-type"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("menuitem[ape-grid-type=100ms]").at(0).value("visible", false); }));
	f.click(of("menuitem[ape-grid-type=100ms]"));
	REQUIRE(f.app.waitUntil([&] { return snap().at("grid") == "100ms" && snap().at("format") == "seconds"; }));
}

TEST_CASE("the Solo Editor button and its mode menu follow the editor's solo settings", "[ui]")
{
	Fixture f;
	f.open();
	const auto view = [&] { return f.app.call("editor.get", {{"editor", "window"}}); };
	CHECK_FALSE(f.has(".ape-solo", "checked"));
	f.click(of(".ape-solo"));
	REQUIRE(f.app.waitUntil([&] { return view().at("soloEditor") == true && f.has(".ape-solo", "checked"); }));
	// The mode: Solo All Parts at first, then the one that follows the Part Editing Mode.
	CHECK(f.elements("menuitem[ape-solo-mode=allParts]").at(0).at("attributes").contains("checked"));
	f.click(of(".ape-solo-mode"));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements("menuitem[ape-solo-mode=editingMode]").at(0).value("visible", false); }));
	f.click(of("menuitem[ape-solo-mode=editingMode]"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return view().at("soloEditorMode") == "editingMode" &&
				f.elements("menuitem[ape-solo-mode=editingMode]").at(0).at("attributes").contains("checked") &&
				!f.elements("menuitem[ape-solo-mode=allParts]").at(0).at("attributes").contains("checked");
		}));
	// A change from the engine shows, and a second click turns Solo Editor off.
	f.app.call("editor.set", {{"editor", "window"}, {"soloEditor", false}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-solo", "checked"); }));
	f.click(of(".ape-solo"));
	REQUIRE(f.app.waitUntil([&] { return view().at("soloEditor") == true && f.has(".ape-solo", "checked"); }));
	f.click(of(".ape-solo"));
	REQUIRE(f.app.waitUntil([&] { return view().at("soloEditor") == false && !f.has(".ape-solo", "checked"); }));
}

TEST_CASE("the Audition Volume slider sets the level of the Audition button and the play tool", "[ui]")
{
	Fixture f;
	f.open();
	f.click(of(eventSelector(f.second)));
	f.selects({f.second});
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.start").size() == 1; }));
	CHECK_FALSE(f.ran("audition.start").at(0).at("parameters").contains("level")); // full volume sends none
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.stop").size() == 1; }));
	// A drag from the middle of the slider far to the left: its lowest, -40 dB.
	const Json slider = f.box(".ape-audition-volume");
	const auto y = static_cast<int>(slider.at("y").get<double>() + (slider.at("height").get<double>() / 2.0));
	const auto x = static_cast<int>(slider.at("x").get<double>());
	f.drag({"", 0, ui::Point{x + static_cast<int>(slider.at("width").get<double>() / 2.0), y}},
		{"", 0, ui::Point{std::max(1, x - 300), y}});
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.start").size() == 2; }));
	const double level = f.ran("audition.start").at(1).at("parameters").at("level").get<double>();
	CHECK(level > 0.0);
	CHECK(level < 0.1);
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.stop").size() == 2; }));
	// The play tool plays at it too.
	f.tool("play");
	f.click(f.at(0.25, 0));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.start").size() == 3; }));
	CHECK(f.ran("audition.start").at(2).at("parameters").at("level").get<double>() == level);
}

TEST_CASE("the audio part editor's zoom tool zooms to a rectangle's time, and Escape drops it", "[ui]")
{
	Fixture f;
	f.open();
	const auto shows = [&](double start, double end)
	{
		const Json found = f.elements(".ape-ruler");
		if (found.empty())
			return false;
		const Json& attributes = found.at(0).at("attributes");
		return std::abs(std::stod(attributes.value("start", "nan")) - start) < 0.02 &&
			std::abs(std::stod(attributes.value("end", "nan")) - end) < 0.02;
	};
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	f.tool("zoom");
	const size_t before = f.steps();
	// The rectangle shows while it drags, and the display zooms to its time, dragged in either direction.
	f.press(f.at(1.0, 0));
	f.moveTo(f.at(0.5, 1));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	CHECK(shows(0.0, 2.0));
	f.release();
	REQUIRE(f.app.waitUntil([&] { return shows(0.5, 1.0); }));
	CHECK(!f.has(".ape-rectangle", "shown"));
	// Another rectangle within it: its time again.
	f.press(f.at(0.0, 0, 0.5));
	f.moveTo(f.at(0.25, 1, 0.5));
	f.release();
	REQUIRE(f.app.waitUntil([&] { return shows(0.5, 0.75); }));
	// Escape ends one without its effect, and the release after it does nothing.
	f.press(f.at(0.0, 0, 0.25));
	f.moveTo(f.at(0.125, 1, 0.25));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	f.app.ui().key(f.window, "Escape");
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-rectangle", "shown"); }));
	f.release();
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(shows(0.5, 0.75));
	CHECK(f.steps() == before);
}

TEST_CASE("the project cursor lies over the audio part display, and Auto-Scroll keeps it in view", "[ui]")
{
	Fixture f;
	f.open();
	const std::string cursor = ".ape-display .project-cursor";
	const auto shown = [&]()
	{
		const Json found = f.elements(".ape-ruler");
		const Json& attributes = found.at(0).at("attributes");
		return std::pair<double, double>{
			std::stod(attributes.value("start", "nan")), std::stod(attributes.value("end", "nan"))};
	};
	const auto rulerShows = [&](double start, double end)
	{
		const auto [from, to] = shown();
		return std::abs(from - start) < 0.02 && std::abs(to - end) < 0.02;
	};
	const auto targetAt = [&](double fraction)
	{
		const Json displayBox = f.box(".ape-display");
		const Json lane = f.box(".ape-lane[lane=\"0\"]");
		const double x = displayBox.at("x").get<double>() + (fraction * displayBox.at("width").get<double>());
		const double y = lane.at("y").get<double>() + (lane.at("height").get<double>() / 2.0);
		return ui::Target{"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
	};
	const auto number = [&](const std::string& selector, const char* side)
	{ return f.box(selector).at(side).get<double>(); };
	const auto cursorAt = [&](double seconds)
	{
		const auto [from, to] = shown();
		const Json displayBox = f.box(".ape-display");
		const double x =
			displayBox.at("x").get<double>() + ((seconds - from) / (to - from) * displayBox.at("width").get<double>());
		return !f.has(cursor, "off") && std::abs(number(cursor, "x") - x) <= 1.5;
	};
	const auto share = [&]()
	{
		const Json displayBox = f.box(".ape-display");
		return (number(cursor, "x") - displayBox.at("x").get<double>()) / displayBox.at("width").get<double>();
	};
	const auto menuChecked = [&](const std::string& item)
	{
		return f.elements("#ape-auto-scroll-menu-window [ape-auto-scroll=" + item + "]")
			.at(0)
			.at("attributes")
			.contains("checked");
	};
	const auto choose = [&](const std::string& item)
	{
		f.click(of(".ape-auto-scroll-settings"));
		f.click(of("#ape-auto-scroll-menu-window [ape-auto-scroll=" + item + "]"));
	};
	REQUIRE(f.app.waitUntil([&] { return rulerShows(0.0, 2.0); }));
	REQUIRE(f.app.waitUntil([&] { return cursorAt(0.0); }));
	// The project cursor lies over the display, follows the transport and stays at its time as the display zooms and
	// scrolls, and is hidden outside the stretch shown.
	f.app.call("transport.locate", {{"position", 3 * g_second / 2}});
	REQUIRE(f.app.waitUntil([&] { return cursorAt(1.5); }));
	f.app.ui().wheel(f.window, targetAt(0.5), 0.0F, -3.0F, {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return shown().first > 0.0 && cursorAt(1.5); }));
	f.app.ui().wheel(f.window, targetAt(0.5), 0.0F, 10.0F, {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return shown().first > 0.9 && cursorAt(1.5); }));
	f.app.call("transport.locate", {{"position", 0}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cursor, "off"); }));

	// Playback past the right edge scrolls nothing while Auto-Scroll is off.
	const std::pair<double, double> before = shown();
	f.app.call("transport.locate", {{"position", g_second / 10}});
	f.play();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.call("transport.get").at("position") >= g_second / 10 &&
				f.app.call("transport.get").at("playing") == true;
		}));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(shown() == before);

	// F switches the focused audio part editor's Auto-Scroll, not the project window's. Page Scroll turns the page to
	// the cursor when it leaves the shown stretch.
	f.click(targetAt(0.1)); // the focus is in the editor
	f.app.call("transport.locate", {{"position", g_second / 20}});
	f.app.ui().key(f.window, "F");
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-auto-scroll", "checked"); }));
	CHECK_FALSE(f.app.appUi().showProject().autoScroll());
	REQUIRE(f.app.waitUntil([&] { return shown().first < before.first - 0.05 && !f.has(cursor, "off"); }));

	// The menu's Stationary Cursor keeps it in the middle, as far as the parts go.
	choose("stationary");
	f.app.call("transport.locate", {{"position", g_second}});
	REQUIRE(f.app.waitUntil([&] { return shown().first > 0.1 && std::abs(share() - 0.5) < 0.02; }));
	INFO(f.context().GetNumDocuments());
	INFO(f.context().GetDocument(0)->GetSourceURL());
	CHECK(menuChecked("stationary"));
	CHECK(!menuChecked("page"));

	// Suspend Auto-Scroll when Editing: a press in the part display stops it until playback does.
	choose("suspend");
	f.press(targetAt(0.1));
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-auto-scroll", "suspended"); }));
	const std::pair<double, double> suspended = shown();
	f.app.call("transport.locate", {{"position", 9 * g_second / 5}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cursor, "off"); }));
	CHECK(shown() == suspended);
	// A click on the button resumes it, and stopping playback clears the suspension too.
	f.click(of(".ape-auto-scroll"));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-auto-scroll", "suspended"); }));
	CHECK(f.has(".ape-auto-scroll", "checked"));
	f.press(targetAt(0.1));
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-auto-scroll", "suspended"); }));
	f.stop();
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-auto-scroll", "suspended"); }));

	// The editor follows the setting from MCP and saves its own changes there.
	f.app.call("settings.set",
		{{"key", "ui.editorAutoScroll"}, {"value", {{"on", true}, {"mode", "page"}, {"suspendWhenEditing", false}}}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json value = f.app.call("settings.get", {{"key", "ui.editorAutoScroll"}}).at("value");
			return value.at("on") == true && value.at("mode") == "page" && value.at("suspendWhenEditing") == false &&
				f.has(".ape-auto-scroll", "checked") && !f.has(".ape-auto-scroll", "suspended") &&
				menuChecked("page") && !menuChecked("stationary") && !menuChecked("suspend");
		}));
	CHECK(menuChecked("page"));
	CHECK(!menuChecked("stationary"));
	CHECK(!menuChecked("suspend"));
	f.click(of(".ape-auto-scroll"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json value = f.app.call("settings.get", {{"key", "ui.editorAutoScroll"}}).at("value");
			return value.at("on") == false && value.at("mode") == "page" && value.at("suspendWhenEditing") == false;
		}));
}

TEST_CASE("the audio part editor's toolbar and info line have setup panes of their sections", "[ui]")
{
	// Reference manual p. 1575.
	Fixture f;
	f.open();
	const ui::Docking& docking = f.app.appUi().docking();
	REQUIRE(f.app.waitUntil([&] { return !docking.sections("editorWindow", "audioPartEditorToolbar").empty(); }));
	CHECK(docking.sections("editorWindow", "audioPartEditorToolbar") ==
		std::vector<std::string>{"solo", "autoScroll", "zoomPresets", "tools", "color", "nudge", "snap", "partBorders",
			"quantize", "trackLoop", "audition"});
	// The Independent Track Loop comes from the setup pane, hidden at first (p. 1142), so the toolbar keeps its rows in
	// a small window.
	CHECK(f.elements(".audio-part-editor-toolbar [section=trackLoop].hidden").size() == 1);
	CHECK(docking.sections("editorWindow", "audioPartEditorInfoLine") ==
		std::vector<std::string>{"start", "end", "length", "volume"});
	const auto rightClick = [&](const std::string& selector)
	{
		f.app.ui().click(f.window, of(selector), ui::MouseButton::Right, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
	};

	// The toolbar's pane hides Color, and its tools still work.
	rightClick(".ape-colors");
	REQUIRE(f.app.waitUntil([&] { return f.has("#ape-toolbar-setup-window", "open"); }));
	CHECK(f.elements("#ape-toolbar-setup-window [setup-section]").size() == 11);
	f.click(of("#ape-toolbar-setup-window [setup-section=color]"));
	const std::string editor = "#audio-part-editor-window ";
	REQUIRE(f.app.waitUntil([&] { return f.has(editor + "[section=color]", "hidden"); }));
	CHECK_FALSE(f.elements(editor + ".ape-colors").at(0).value("visible", true));
	f.app.ui().key(f.window, "Escape");
	f.tool("mute");
	f.click(f.at(0.25, 0));
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("mute") == true; }));

	// The info line's pane hides the length, also while an event is selected.
	f.tool("objectSelection");
	f.click(f.at(0.25, 0));
	REQUIRE(f.app.waitUntil([&] { return !f.has(editor + ".ape-info", "empty"); }));
	rightClick(editor + ".ape-info .info-label");
	REQUIRE(f.app.waitUntil([&] { return f.has("#ape-info-setup-window", "open"); }));
	f.click(of("#ape-info-setup-window [setup-section=length]"));
	REQUIRE(f.app.waitUntil([&] { return f.has(editor + ".info-field[section=length]", "hidden"); }));
	CHECK_FALSE(f.elements(editor + ".info-field[section=length]").at(0).value("visible", true));
	CHECK(f.elements(editor + ".info-field[section=volume]").at(0).value("visible", false));

	// Reset All shows it again.
	f.click(of("#ape-info-setup-window [setup-reset]"));
	REQUIRE(f.app.waitUntil([&] { return !f.has(editor + ".info-field[section=length]", "hidden"); }));
}

TEST_CASE("Link Project and Lower Zone Editor Cursors links the project window and the lower audio part editor", "[ui]")
{
	// Reference manual p. 89.
	Fixture f;
	f.open();
	CHECK(f.elements(".ape-link-cursors").empty()); // not in the editor window
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", {f.part}}});
	const auto lower = [&](const std::string& selector)
	{ return f.app.ui().dom(std::nullopt, "#lower-zone " + selector, 0).at("elements"); };
	const auto shown = [&]()
	{
		const Json found = lower(".ape-ruler");
		if (found.empty())
			return std::pair<double, double>{-1.0, -1.0};
		const Json& attributes = found.at(0).at("attributes");
		return std::pair<double, double>{
			std::stod(attributes.value("start", "nan")), std::stod(attributes.value("end", "nan"))};
	};
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = lower(".ape-display");
			return found.size() == 1 && found.at(0).at("box").at("width").get<double>() > 0.0;
		}));
	REQUIRE(f.app.waitUntil([&] { return lower(".ape-link-cursors").size() == 1; }));

	// The project window shows 0.5 to 1.5 seconds.
	const size_t history = f.steps();
	f.display.zoomTo(0.5, 1.5);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().click(std::nullopt, of("#lower-zone .ape-link-cursors"), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto found = lower(".ape-link-cursors");
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), "checked") != names.end();
		}));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto [from, to] = shown();
			return std::abs(from - 0.5) < 0.02 && std::abs(to - 1.5) < 0.02;
		}));

	// Zooming the lower editor moves the project window to the same stretch.
	ui::Window& window = f.app.main();
	Rml::Element* zone = window.context().GetDocument(0)->QuerySelector("#lower-zone .audio-part-editor");
	REQUIRE(zone != nullptr);
	f.app.keys().run("zoom.in", Json::object(), window, zone);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto [from, to] = shown();
			return std::abs(f.display.view().start - from) < 0.02 &&
				std::abs(f.display.view().start + f.display.visibleLength() - to) < 0.02;
		}));

	// Scrolling the project window moves the lower editor the same way.
	f.display.scrollTo(0.2);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto [from, to] = shown();
			return std::abs(from - 0.2) < 0.02 && std::abs(to - (0.2 + f.display.visibleLength())) < 0.02;
		}));
	CHECK(f.steps() == history);
}

TEST_CASE(
	"a linked lower audio part editor leaves the project window's view alone when it shows or changes a part", "[ui]")
{
	// Reference manual p. 89: the project window is where the user works, so selecting another part in it, or moving
	// or lengthening the part the editor shows, leaves the project window's view where it is. The editor takes the
	// project window's stretch as far as its part allows.
	Fixture f;
	f.addOtherPart();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", {f.part}}});
	const auto lower = [&](const std::string& selector)
	{ return f.app.ui().dom(std::nullopt, "#lower-zone " + selector, 0).at("elements"); };
	const auto shown = [&]()
	{
		const Json found = lower(".ape-ruler");
		if (found.empty())
			return std::pair<double, double>{-1.0, -1.0};
		const Json& attributes = found.at(0).at("attributes");
		return std::pair<double, double>{
			std::stod(attributes.value("start", "nan")), std::stod(attributes.value("end", "nan"))};
	};
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = lower(".ape-display");
			return found.size() == 1 && found.at(0).at("box").at("width").get<double>() > 0.0;
		}));
	REQUIRE(f.app.waitUntil([&] { return lower(".ape-link-cursors").size() == 1; }));
	const auto editorShows = [&](double from, double to)
	{
		return f.app.waitUntil(
			[&]
			{
				const auto [start, end] = shown();
				return std::abs(start - from) < 0.02 && std::abs(end - to) < 0.02;
			});
	};
	// The project window shows 12 seconds: much more than any part's.
	f.display.zoomTo(0.0, 12.0);
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::pair<double, double> project{f.display.view().start, f.display.visibleLength()};
	REQUIRE(std::abs(project.first) < 1e-3);
	REQUIRE(std::abs(project.second - 12.0) < 1e-3);
	const auto projectStays = [&]()
	{
		const std::pair<double, double> now{f.display.view().start, f.display.visibleLength()};
		return std::abs(now.first - project.first) < 1e-3 && std::abs(now.second - project.second) < 1e-3;
	};
	REQUIRE(editorShows(0.0, 2.0));
	f.app.ui().click(std::nullopt, of("#lower-zone .ape-link-cursors"), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = lower(".ape-link-cursors");
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), "checked") != names.end();
		}));
	REQUIRE(editorShows(0.0, 2.0));
	REQUIRE(projectStays());

	// Selecting another part shows it, without the project window zooming in to it.
	f.display.select({f.other});
	REQUIRE(editorShows(3.0, 3.5));
	REQUIRE(projectStays());

	// Moving the part in the project window leaves the project window where it is.
	f.app.call("event.move", {{"events", {f.other}}, {"delta", -3 * g_second}});
	REQUIRE(editorShows(0.0, 0.5));
	REQUIRE(projectStays());

	// Lengthening it past the project window's stretch still shows the project window's stretch.
	f.app.call("event.resize", {{"events", {f.other}}, {"edge", "end"}, {"delta", 20 * g_second}});
	REQUIRE(editorShows(0.0, 12.0));
	REQUIRE(projectStays());
}

TEST_CASE("the audio part editor's range selection tool selects events and combines with object selection", "[ui]")
{
	// Reference manual pp. 253, 285-289, 699: a drag makes a selection range across the lanes it passes, which
	// selects nothing while the range shows; choosing another tool selects the events in it. With the selection
	// tools combined, the object selection tool selects ranges in the upper half of a lane and events in its lower
	// half.
	Fixture f;
	f.open();
	f.tool("rangeSelection");
	f.selects({});
	// On the grid, 0.25 to 0.75 seconds covers the first event (0 to 0.5) only.
	f.drag(f.at(0.25, 0), f.at(0.75, 0));
	f.selects({});
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-range", "shown"); }));
	const Json display = f.box(".ape-display");
	const Json lane = f.box(".ape-lane[lane=\"0\"]");
	const Json band = f.box(".ape-range");
	CHECK(std::abs(band.at("x").get<double>() -
			  (display.at("x").get<double>() + (0.125 * display.at("width").get<double>()))) <= 1.5);
	CHECK(std::abs(band.at("width").get<double>() - (0.25 * display.at("width").get<double>())) <= 1.5);
	CHECK(std::abs(band.at("y").get<double>() - lane.at("y").get<double>()) <= 1.5);
	CHECK(std::abs(band.at("height").get<double>() - lane.at("height").get<double>()) <= 1.5);

	// Edges snap: a drag just off the grid takes the grid's edges.
	f.drag(f.at(0.26, 0), f.at(0.74, 0));
	f.selects({});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json now = f.box(".ape-range");
			return std::abs(now.at("x").get<double>() - band.at("x").get<double>()) <= 1.5 &&
				std::abs(now.at("width").get<double>() - band.at("width").get<double>()) <= 1.5;
		}));

	// Nudge commands while the range shows move the range, not the events (reference manual pp. 288-290).
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("audio-part-editor-window");
	REQUIRE(zone != nullptr);
	const int64_t firstPosition = f.event(f.first).at("position").get<int64_t>();
	const int64_t firstLength = f.event(f.first).at("length").get<int64_t>();
	const int64_t secondPosition = f.event(f.second).at("position").get<int64_t>();
	const int64_t secondLength = f.event(f.second).at("length").get<int64_t>();
	const size_t steps = f.steps();
	f.app.keys().run("edit.nudgeRight", Json::object(), *window, zone);
	f.app.keys().run("edit.nudgeStartRight", Json::object(), *window, zone);
	f.app.call("engine.version");
	CHECK(f.event(f.first).at("position") == firstPosition);
	CHECK(f.event(f.first).at("length") == firstLength);
	CHECK(f.event(f.second).at("position") == secondPosition);
	CHECK(f.event(f.second).at("length") == secondLength);
	CHECK(f.steps() == steps);
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.box(".ape-range").at("x").get<double>() - band.at("x").get<double>()) > 1.5; }));
	// The range moved onwards; another range over the first event selects it when the tool changes.
	f.drag(f.at(0.25, 0), f.at(0.75, 0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json now = f.box(".ape-range");
			return std::abs(now.at("x").get<double>() - band.at("x").get<double>()) <= 1.5 &&
				std::abs(now.at("width").get<double>() - band.at("width").get<double>()) <= 1.5;
		}));
	f.tool("objectSelection");
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-range", "shown"); }));
	f.selects({f.first});

	// A click makes a range of no length and leaves no selection; another tool selects the events at it.
	f.tool("rangeSelection");
	f.selects({});
	f.click(f.at(1.25, 0));
	f.selects({});
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-range", "shown"); }));
	f.tool("objectSelection");
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-range", "shown"); }));
	f.selects({f.second});

	// Combined, the upper half of the lane selects a range, the lower half selects events.
	f.click(of(".ape-combine-selection"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-combine-selection", "checked"); }));
	f.press(f.atFraction(0.25, 0, 0.25));
	f.moveTo(f.atFraction(0.75, 0, 0.25));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-range", "shown"); }));
	f.release();
	f.selects({});
	// Choosing another tool selects the events in the range and ends it.
	f.tool("split");
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-range", "shown"); }));
	f.selects({f.first});
	// The lower half still selects events directly.
	f.tool("objectSelection");
	f.click(f.atFraction(1.25, 0, 0.75));
	f.selects({f.second});
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-range", "shown"); }));

	// The tool keys choose the tools here too.
	f.app.ui().key(f.window, "2");
	REQUIRE(f.app.waitUntil([&] { return f.audioPartEditor()->tool() == ui::AudioPartTool::RangeSelection; }));
	CHECK(f.has(".ape-tool[ape-tool=rangeSelection]", "checked"));
}

TEST_CASE("the audio part editor's Audition button plays the range when there is one", "[ui]")
{
	// Reference manual p. 700: with a range, Audition plays the range on its tracks.
	Fixture f;
	f.open();
	f.tool("rangeSelection");
	// On the quantize grid, 0.125 to 0.375 seconds lies inside the first event (0 to 0.5).
	f.drag(f.at(0.13, 0), f.at(0.38, 0));
	f.selects({});
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-range", "shown"); }));
	f.click(of(".ape-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.ran("audition.start").size() == 1; }));
	const Json started = f.ran("audition.start").at(0).at("parameters");
	CHECK(started.at("track") == f.track);
	CHECK(started.at("position") == 6000);
	CHECK(started.at("end") == 18000);
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-audition", "checked"); }));
}

TEST_CASE("the audio part editor disables the tools it doesn't have", "[ui]")
{
	Fixture f;
	f.open();
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("audio-part-editor-window");
	REQUIRE(zone != nullptr);
	for (const char* command : {"tool.objectSelection", "tool.rangeSelection", "tool.comp", "tool.draw", "tool.erase",
			 "tool.split", "tool.glue", "tool.mute", "tool.zoom", "tool.play", "tool.timeWarp", "tool.previous",
			 "tool.next", "tool.combineSelectionTools"})
	{
		INFO(command);
		CHECK(f.app.keys().canRun(command, *window, zone));
	}
	// Line and Color aren't tools of this editor (p. 694), so their commands are disabled here.
	for (const char* command : {"tool.line", "tool.color"})
	{
		INFO(command);
		CHECK(!f.app.keys().canRun(command, *window, zone));
	}
	const ui::AudioPartTool before = f.audioPartEditor()->tool();
	f.app.keys().run("tool.line", Json::object(), *window, zone);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.audioPartEditor()->tool() == before);
}

TEST_CASE("the audio part editor's comp tool brings takes to the front and comps a range in the part", "[ui]")
{
	Fixture f;
	const uint64_t take = f.app
							  .call("audioEvent.add",
								  {{"track", f.track}, {"clip", f.clip}, {"position", 0}, {"offset", g_second},
									  {"length", g_second / 2}, {"lane", 1}, {"part", f.part}})
							  .at("event")
							  .at("id")
							  .get<uint64_t>();
	f.open();
	f.tool("comp");
	CHECK(f.has(".ape-tool[ape-tool=comp]", "checked"));
	// A click brings the take pressed to the front.
	f.click(of(eventSelector(take)));
	REQUIRE(f.app.waitUntil([&] { return f.event(take).at("front").get<uint64_t>() > 0; }));
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "To Front");

	// A drag on a lane comps its range: the part's takes split there and the lane's take comes to the front.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.event(take).at("front") == 0; }));
	const size_t positionBefore = f.app.call("history.get").at("position").get<size_t>();
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.5, 0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 5; }));
	CHECK(f.app.call("history.get").at("position").get<size_t>() == positionBefore + 1);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Comp");
	CHECK(f.app.call("project.get").at("audioParts").size() == 1);
	CHECK(f.event(f.first).at("position") == 0);
	CHECK(f.event(f.first).at("length") == g_second / 4);
	Json piece;
	for (const Json& each : f.events())
		if (each.at("lane") == 0 && each.at("position") == g_second / 4)
			piece = each;
	REQUIRE(piece.is_object());
	CHECK(piece.at("length") == g_second / 4);
	CHECK(piece.at("front").get<uint64_t>() > 0);
	CHECK(piece.at("part") == f.part);

	// One undo step takes the comp back, the part staying whole.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 3; }));
	CHECK(f.event(f.first).at("length") == g_second / 2);
	CHECK(f.event(f.first).at("position") == 0);

	// With Snap on, the rectangle's moving edge snaps too: released off the grid, it ends where the split lands.
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.33, 0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	const Json display = f.box(".ape-display");
	const Json rectangle = f.box(".ape-rectangle");
	const double edge =
		(rectangle.at("x").get<double>() + rectangle.at("width").get<double>() - display.at("x").get<double>()) /
		display.at("width").get<double>() * 2.0;
	CHECK(std::abs(edge - 0.375) <= 2.0 * (2.0 / display.at("width").get<double>()));
	f.release();
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 7; }));
	Json snappedPiece;
	for (const Json& each : f.events())
		if (each.at("lane") == 0 && each.at("position") == g_second / 4)
			snappedPiece = each;
	REQUIRE(snappedPiece.is_object());
	CHECK(snappedPiece.at("position").get<double>() + snappedPiece.at("length").get<double>() == g_second * 3 / 8);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.events().size() == 3; }));

	// Escape ends a comp drag without its effect.
	f.press(f.at(0.25, 0));
	f.moveTo(f.at(0.5, 0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-rectangle", "shown"); }));
	f.app.ui().key(f.window, "Escape");
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-rectangle", "shown"); }));
	f.release();
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.events().size() == 3);
}

TEST_CASE("the audio part editor's time warp tool warps the grid and adds warp markers by its modes", "[ui]")
{
	Fixture f;
	f.app.call("project.set", {{"tempoTrackActive", true}});
	f.open();
	f.tool("timeWarp");
	CHECK(f.has(".ape-tool[ape-tool=timeWarp]", "checked"));
	const std::string button = ".ape-tool[ape-tool=timeWarp]";
	CHECK(f.elements(button).at(0).at("attributes").at("menu") == "ape-time-warp-menu-window");
	REQUIRE(f.app.waitUntil([&] { return f.has("menuitem[ape-warp-mode=warpGrid]", "checked"); }));

	// Warp Grid: the musical position pressed plays where the mouse is released, in one undo step.
	f.drag(f.at(1.0, 0), f.at(1.5, 0));
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.call("project.get").at("tempoTrack").at(0).at("bpm").get<double>() < 90.0; }));
	CHECK(std::abs(f.app.call("project.get").at("tempoTrack").at(0).at("bpm").get<double>() - 80.0) < 1.0);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Time Warp");
	CHECK(f.ran("tempo.warp").at(0).at("parameters").at("follow") == false);

	// A click warps nothing.
	const size_t afterWarp = f.steps();
	f.click(f.at(0.625, 0));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.steps() == afterWarp);

	// The button opens the modes on a second click; Warp Grid (musical events follow) sends follow.
	f.click(of(button));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements("menuitem[ape-warp-mode=warpGridFollow]").at(0).value("visible", false); }));
	f.click(of("menuitem[ape-warp-mode=warpGridFollow]"));
	REQUIRE(f.app.waitUntil([&] { return f.has("menuitem[ape-warp-mode=warpGridFollow]", "checked"); }));
	f.drag(f.at(0.25, 0), f.at(0.5, 0));
	REQUIRE(f.app.waitUntil([&] { return f.ran("tempo.warp").size() == 2; }));
	CHECK(f.ran("tempo.warp").at(1).at("parameters").at("follow") == true);

	// Free Warp: a drag on an audio event inserts a warp marker on its clip.
	f.click(of(button));
	REQUIRE(
		f.app.waitUntil([&] { return f.elements("menuitem[ape-warp-mode=freeWarp]").at(0).value("visible", false); }));
	f.click(of("menuitem[ape-warp-mode=freeWarp]"));
	REQUIRE(f.app.waitUntil([&] { return f.has("menuitem[ape-warp-mode=freeWarp]", "checked"); }));
	const uint64_t warpClip = f.event(f.first).at("clip").get<uint64_t>();
	const auto markers = [&]
	{
		const Json clips = f.app.call("project.get").at("clips");
		for (const Json& clip : clips)
			if (clip.at("id") == warpClip)
				return clip.at("warp").at("markers");
		return Json::array();
	};
	f.drag(f.at(0.25, 0), f.at(0.375, 0));
	REQUIRE(f.app.waitUntil([&] { return markers().size() == 1; }));
	const Json marker = markers().at(0);
	const double width = f.box(".ape-display").at("width").get<double>();
	const double tolerance = 4.0 * (2.0 / width) * g_second;
	CHECK(std::abs(marker.at("position").get<double>() - 12000.0) <= tolerance);
	CHECK(std::abs(marker.at("target").get<double>() - 18000.0) <= tolerance);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Insert warp marker");
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return markers().empty(); }));
}

TEST_CASE("the audio part editor's draw tool adds and moves volume curve points and draws a curve", "[ui]")
{
	// Reference manual pp. 399-400: a click adds a volume curve point, a drag moves it, and a Ctrl drag draws a
	// curve in place of the points between its ends.
	Fixture f;
	f.open();
	f.tool("draw");
	CHECK(f.has(".ape-tool[ape-tool=draw]", "checked"));
	const size_t before = f.steps();
	// A click in the empty lane adds nothing.
	f.click(f.at(0.25, 1));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.steps() == before);
	CHECK(f.selection().empty());

	// A click in the first event selects it and adds a point there.
	f.click(f.atFraction(0.25, 0, 0.25));
	f.selects({f.first});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json curve = f.event(f.first).at("volumeCurve");
			return curve.size() == 1;
		}));
	Json curve = f.event(f.first).at("volumeCurve");
	const int64_t position = curve.at(0).at("position").get<int64_t>();
	const double volume = curve.at(0).at("volume").get<double>();
	CHECK(std::abs(position - 12000) <= 300);
	CHECK(volume > 0.0);
	CHECK(f.steps() == before + 1);

	// Dragging the point up raises its volume without moving it across.
	f.press(f.atFraction(0.25, 0, 0.25));
	f.moveTo(f.atFraction(0.25, 0, 0.05));
	f.release();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json now = f.event(f.first).at("volumeCurve");
			return now.size() == 1 && now.at(0).at("volume").get<double>() > volume + 0.5;
		}));
	curve = f.event(f.first).at("volumeCurve");
	CHECK(std::abs(curve.at(0).at("position").get<int64_t>() - position) <= 120);
	CHECK(f.steps() == before + 2);

	// A Ctrl drag from 0.1 to 0.4 seconds draws a curve, replacing the point between its ends.
	const Json moved = curve;
	const int ctrl = Rml::Input::KM_CTRL;
	f.press(f.atFraction(0.1, 0, 0.5), ctrl);
	f.moveTo(f.atFraction(0.2, 0, 0.4), ctrl);
	f.moveTo(f.atFraction(0.3, 0, 0.35), ctrl);
	f.moveTo(f.atFraction(0.4, 0, 0.3), ctrl);
	f.release(ctrl);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json now = f.event(f.first).at("volumeCurve");
			return now.size() >= 3 && now.at(0).at("position").get<int64_t>() < 7000 &&
				now.at(now.size() - 1).at("position").get<int64_t>() > 17000;
		}));
	curve = f.event(f.first).at("volumeCurve");
	for (size_t i = 1; i < curve.size(); ++i)
		CHECK(curve.at(i - 1).at("position").get<int64_t>() <= curve.at(i).at("position").get<int64_t>());
	CHECK(f.steps() == before + 3);

	// Undo takes the drawn curve back to the point that was there before.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("volumeCurve") == moved; }));
}

TEST_CASE(
	"the audio part editor's draw tool keeps a curve point's volume when dragged sideways above the lane's top", "[ui]")
{
	// #683 for the audio part editor: an event at +4 dB with a point at +6 dB draws it at the top of the lane
	// (+10 dB in all), and a sideways drag keeps its own volume instead of reading the top as +6 dB in all.
	Fixture f;
	f.open();
	f.app.call("audioEvent.set", {{"event", f.first}, {"volume", 4.0}});
	f.app.call("audioEvent.setVolumeCurve", {{"event", f.first}, {"points", {{{"position", 9600}, {"volume", 6.0}}}}});
	f.knows(f.first,
		[](const Json& each)
		{
			const Json& curve = each.at("volumeCurve");
			return std::abs(each.at("volume").get<double>() - 4.0) < 1e-6 && curve.size() == 1 &&
				curve.at(0).at("position") == 9600 && std::abs(curve.at(0).at("volume").get<double>() - 6.0) < 1e-6;
		});
	f.tool("draw");
	// Press 2 dp below the lane's top, where the point is drawn, and drag 0.04 seconds to the side only.
	f.press(f.atFraction(0.2, 0, 0.05));
	f.moveTo(f.atFraction(0.24, 0, 0.05));
	f.release();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json curve = f.event(f.first).at("volumeCurve");
			return curve.size() == 1 && curve.at(0).at("position").get<int64_t>() > 10000;
		}));
	const Json point = f.event(f.first).at("volumeCurve").at(0);
	CHECK(std::abs(point.at("volume").get<double>() - 6.0) < 0.05);
}

TEST_CASE(
	"the audio part editor's toolbar, info line, sections and menus take their text from the string table", "[ui]")
{
	Fixture f({1200, 800}, true);
	const auto pseudo = [](const char* text) { return ui::pseudoLocalize(text); };
	f.open();

	// The toolbar: the tools with their titles and labels, the section buttons and the nudge buttons.
	f.audit(".audio-part-editor-toolbar");
	CHECK(f.attribute(".ape-tool[ape-tool=objectSelection]", "title") == pseudo("Object Selection"));
	CHECK(f.text(".ape-tool[ape-tool=objectSelection]") == pseudo("Select"));
	CHECK(f.text(".ape-tool[ape-tool=timeWarp]") == pseudo("Time Warp"));
	f.audit(".ape-nudge-buttons");
	CHECK(f.attribute(".ape-nudge[ape-nudge=startLeft]", "title") == pseudo("Nudge Start Left"));
	CHECK(f.text(".ape-nudge[ape-nudge=startLeft]") == pseudo("Start <"));

	// The info line: its fields' labels, and the line's own message with nothing selected.
	f.audit(".ape-info");
	CHECK(f.text(".ape-info .info-label") == pseudo("Start"));
	CHECK(f.text(".ape-info .info-empty") == pseudo("No Object Selected"));

	// The setup panes of the toolbar and the info line, in the same document.
	f.audit("#ape-toolbar-setup-window");
	f.audit("#ape-info-setup-window");

	// The menus that the editor builds: the nudge settings with its formats and steps, the sizing modes, the solo
	// mode, the warp modes, the snap types, the grid types, the ruler formats and the toolbox.
	for (const char* menu :
		{"#ape-nudge-settings-window", "#ape-sizing-window", "#ape-solo-mode-window", "#ape-time-warp-menu-window",
			"#ape-snap-type-window", "#ape-grid-type-window", "#ape-ruler-format-window", "#ape-toolbox"})
		f.audit(menu);
	CHECK(f.text("#ape-nudge-settings-window [ape-nudge-link=grid]") == pseudo("Link to Grid"));
	CHECK(f.text("#ape-nudge-settings-window [ape-nudge-grid=1ms]") == pseudo("1 ms"));
	CHECK(f.text("#ape-nudge-settings-window [ape-nudge-format=samples]") == pseudo("Samples"));
	CHECK(f.text("#ape-sizing-window [ape-sizing=moveContents]") == pseudo("Sizing Moves Contents"));
	CHECK(f.text("#ape-solo-mode-window [ape-solo-mode=editingMode]") == pseudo("Solo follows 'Part Editing Mode'"));
	CHECK(f.text("#ape-ruler-format-window [ape-format=timecode]") == pseudo("Timecode"));
	CHECK(f.text("#ape-toolbar-setup-window [setup-section=color]") == pseudo("Color"));
}

TEST_CASE("a selection range in the audio part editor processes the range of each event it touches", "[ui]")
{
	Fixture f;
	f.open();
	f.tool("rangeSelection");
	f.drag(f.at(0.25, 0), f.at(1.25, 0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-range", "shown"); }));
	const ui::AudioPartEditor* editor = f.audioPartEditor();
	REQUIRE(editor != nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.app.keys().canRun("audio.processReverse", f.app.main(), editor->zone()); }));
	f.app.keys().run("audio.processReverse", Json::object(), f.app.main(), editor->zone());
	const auto stack = [&]() -> Json
	{
		const Json project = f.app.call("project.get");
		for (const Json& clip : project.at("clips"))
			if (clip.at("id") == f.clip)
				return clip.at("processes");
		return Json::array();
	};
	REQUIRE(f.app.waitUntil([&] { return stack().size() == 2; }));
	const Json processes = stack();
	CHECK(processes.at(0).at("start") == 12000);
	CHECK(processes.at(0).at("end") == 24000);
	CHECK(processes.at(1).at("start") == 48000);
	CHECK(processes.at(1).at("end") == 60000);
}

TEST_CASE("the audio part editor's independent track loop works from the toolbar and the ruler", "[ui]")
{
	// Reference manual pp. 697, 1142: Independent Track Loop in the toolbar, its start and end in the ruler's bar and
	// fields, Ctrl (Cmd) and Alt (Opt) clicks in the ruler setting them, and Link Project and Lower Zone Editor Cursors
	// turning off when the loop goes on.
	const int64_t quarter = time::g_ticksPerQuarter;
	Fixture f;
	f.open();
	const auto loop = [&]
	{
		const Json view = f.view();
		return std::pair{view.at("trackLoopStart").get<int64_t>(), view.at("trackLoopEnd").get<int64_t>()};
	};
	const auto field = [&](const char* name) { return f.attribute(std::string("[loop-field=") + name + "]", "value"); };
	// A point of the ruler at seconds, in its upper half.
	const auto onRuler = [&](double seconds)
	{
		const Json ruler = f.box(".ape-ruler");
		const double x = ruler.at("x").get<double>() + ((seconds / 2.0) * ruler.at("width").get<double>());
		const double y = ruler.at("y").get<double>() + (ruler.at("height").get<double>() * 0.25);
		return ui::Target{"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
	};
	CHECK(f.elements(".ruler-track-loop").size() == 1);
	CHECK(!f.has(".ruler-track-loop", "shown"));
	CHECK(!f.has(".audio-part-editor-toolbar [setting=trackLoop]", "checked"));
	// The loop's controls are a section of the toolbar which its setup pane adds (p. 1142), hidden at first.
	REQUIRE(f.has(".audio-part-editor-toolbar [section=trackLoop]", "hidden"));
	f.app.appUi().docking().setSectionHidden("editorWindow", "audioPartEditorToolbar", "trackLoop", false);
	REQUIRE(f.app.waitUntil([&] { return !f.has(".audio-part-editor-toolbar [section=trackLoop]", "hidden"); }));

	// The toolbar's Loop button turns the loop on, which takes the active part's range: the part spans two seconds.
	f.click(of(".audio-part-editor-toolbar [setting=trackLoop]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("trackLoop") == true; }));
	CHECK(loop() == std::pair{int64_t{0}, 4 * quarter});
	// MIDI > Repeat Loop stays disabled for the audio part editor.
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("audio-part-editor-window");
	REQUIRE(zone != nullptr);
	CHECK(!f.app.keys().canRun("editor.repeatLoop", *window, zone));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ruler-track-loop", "shown"); }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json ruler = f.box(".ape-ruler");
			const Json bar = f.box(".ruler-track-loop");
			return std::abs(bar.at("x").get<double>() - ruler.at("x").get<double>()) <= 2.0 &&
				std::abs(bar.at("width").get<double>() - ruler.at("width").get<double>()) <= 2.0;
		}));
	// Its start and end show in the editor's ruler format.
	f.click(of(".ape-ruler-format"));
	f.click(of("menuitem[ape-format=seconds]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-ruler[format=seconds]").size() == 1; }));
	const ui::TimeContext time = ui::projectTime(f.app.call("project.get"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return field("trackLoopStart") == ui::formatTime(ui::TimeFormat::Seconds, 0.0, time) &&
				field("trackLoopEnd") == ui::formatTime(ui::TimeFormat::Seconds, 2.0, time);
		}));

	// Ctrl (Cmd) and a click in the ruler set the loop's start, Alt (Opt) and a click its end, snapped.
	f.click(onRuler(0.25), 1, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return loop().first == time.tempo.toTicks(0.25); }));
	f.click(onRuler(1.25), 1, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return loop().second == time.tempo.toTicks(1.25); }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json ruler = f.box(".ape-ruler");
			const Json bar = f.box(".ruler-track-loop");
			return std::abs(bar.at("x").get<double>() -
					   (ruler.at("x").get<double>() + ((0.25 / 2.0) * ruler.at("width").get<double>()))) <= 2.0 &&
				std::abs(bar.at("width").get<double>() - ((1.0 / 2.0) * ruler.at("width").get<double>())) <= 2.0;
		}));

	// Typing into the Loop Start Time and Loop End Time fields sets the loop too.
	f.click(of("[loop-field=trackLoopEnd]"), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "1.5");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return loop().second == time.tempo.toTicks(1.5); }));

	// The button turns it off again, hiding the bar.
	f.click(of(".audio-part-editor-toolbar [setting=trackLoop]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("trackLoop") == false; }));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ruler-track-loop", "shown"); }));

	// In the lower zone, activating the loop turns off Link Project and Lower Zone Editor Cursors (p. 697).
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", {f.part}}});
	const auto lower = [&](const std::string& selector)
	{ return f.app.ui().dom(std::nullopt, "#lower-zone " + selector, 0).at("elements"); };
	REQUIRE(f.app.waitUntil([&] { return lower(".ape-link-cursors").size() == 1; }));
	f.app.ui().click(std::nullopt, of("#lower-zone .ape-link-cursors"), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = lower(".ape-link-cursors");
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), "checked") != names.end();
		}));
	f.app.call("editor.set", {{"editor", "lower"}, {"trackLoop", true}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = lower(".ape-link-cursors");
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), "checked") == names.end();
		}));
}

TEST_CASE("the audio part editor's info line shows and edits the selection range, which the nudges move", "[ui]")
{
	// Reference manual pp. 286-290: Range Start, Range End and Range Length on the info line, and the nudge keys moving
	// the range, its edges and its lanes without touching the events and without undo steps.
	Fixture f;
	f.open();
	f.click(of(".ape-ruler-format"));
	f.click(of("menuitem[ape-format=samples]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".ape-ruler[format=samples]").size() == 1; }));
	f.tool("rangeSelection");
	f.selects({});
	f.drag(f.at(0.25, 0), f.at(0.75, 0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".ape-range", "shown"); }));
	// 0.25 to 0.75 seconds at 48 kHz.
	REQUIRE(f.app.waitUntil([&] { return f.value("start") == "12000" && f.value("end") == "36000"; }));
	CHECK(f.value("length") == "24000");
	CHECK(f.text(".ape-info [info-field=start] .info-label") == "Range Start");
	CHECK(f.text(".ape-info [info-field=end] .info-label") == "Range End");
	CHECK(f.text(".ape-info [info-field=length] .info-label") == "Range Length");
	CHECK(f.has(".ape-info [info-field=volume]", "unavailable"));
	CHECK(!f.has(".ape-info", "empty"));
	const size_t steps = f.steps();

	// Typing a start, an end and a length changes the range; a start past the end is refused.
	f.click(of(".ape-info textdisplay[field=start]"), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "6000");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.value("start") == "6000"; }));
	f.click(of(".ape-info textdisplay[field=end]"), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "48000");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.value("end") == "48000"; }));
	f.click(of(".ape-info textdisplay[field=length]"), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "12000");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.value("end") == "18000" && f.value("length") == "12000"; }));
	f.click(of(".ape-info textdisplay[field=start]"), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "60000");
	f.app.ui().key(f.window, "Enter");
	f.app.call("engine.version");
	CHECK(f.value("start") == "6000");
	CHECK(f.steps() == steps); // the range is the editor's own: no undo step

	const int64_t firstPosition = f.event(f.first).at("position").get<int64_t>();
	const int64_t secondPosition = f.event(f.second).at("position").get<int64_t>();
	f.app.call("nudge.set", {{"linkToGrid", false}, {"format", "samples"}, {"grid", "100samples"}});
	REQUIRE(f.app.waitUntil([&] { return f.has("menuitem[ape-nudge-grid=100samples]", "checked"); }));
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("audio-part-editor-window");
	REQUIRE(zone != nullptr);
	for (const char* command :
		{"edit.nudgeLeft", "edit.nudgeRight", "edit.nudgeStartLeft", "edit.nudgeStartRight", "edit.nudgeEndLeft",
			"edit.nudgeEndRight", "edit.nudgeTopUp", "edit.nudgeTopDown", "edit.nudgeBottomUp", "edit.nudgeBottomDown"})
	{
		INFO(command);
		CHECK(f.app.keys().canRun(command, *window, zone));
	}
	// The toolbar's nudge buttons are enabled for the range alone, and Move Right moves the range without its
	// contents, by 100 samples.
	f.click(of(".ape-nudge-toggle"));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-nudge-buttons", "hidden"); }));
	REQUIRE(f.app.waitUntil(
		[&] { return !f.elements(".ape-nudge[ape-nudge=right]").at(0).at("attributes").contains("disabled"); }));
	f.click(of(".ape-nudge[ape-nudge=right]"));
	REQUIRE(f.app.waitUntil([&] { return f.value("start") == "6100" && f.value("end") == "18100"; }));
	f.app.keys().run("edit.nudgeStartLeft", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return f.value("start") == "6000" && f.value("end") == "18100"; }));
	f.app.keys().run("edit.nudgeEndRight", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return f.value("start") == "6000" && f.value("end") == "18200"; }));
	CHECK(f.value("length") == "12200");
	CHECK(f.event(f.first).at("position") == firstPosition);
	CHECK(f.event(f.second).at("position") == secondPosition);
	CHECK(f.steps() == steps);

	// The top and bottom nudges take a lane in at the bottom and out again.
	const double laneHeight = f.box(".ape-lane[lane=\"0\"]").at("height").get<double>();
	f.app.keys().run("edit.nudgeBottomDown", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.box(".ape-range").at("height").get<double>() - (2.0 * laneHeight)) <= 1.5; }));
	f.app.keys().run("edit.nudgeTopDown", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return std::abs(f.box(".ape-range").at("height").get<double>() - laneHeight) <= 1.5 &&
				std::abs(f.box(".ape-range").at("y").get<double>() -
					f.box(".ape-lane[lane=\"1\"]").at("y").get<double>()) <= 1.5;
		}));
	f.app.keys().run("edit.nudgeTopUp", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.box(".ape-range").at("height").get<double>() - (2.0 * laneHeight)) <= 1.5; }));
	f.app.keys().run("edit.nudgeBottomUp", Json::object(), *window, zone);
	REQUIRE(
		f.app.waitUntil([&] { return std::abs(f.box(".ape-range").at("height").get<double>() - laneHeight) <= 1.5; }));
	CHECK(f.steps() == steps);

	// Choosing another tool ends the range and the info line shows events again.
	f.tool("objectSelection");
	REQUIRE(f.app.waitUntil([&] { return !f.has(".ape-range", "shown"); }));
	f.selects({f.first});
	REQUIRE(f.app.waitUntil([&] { return f.text(".ape-info [info-field=start] .info-label") == "Start"; }));
	CHECK(!f.has(".ape-info [info-field=volume]", "unavailable"));
}

TEST_CASE("the audio part editor's draw tool selects, nudges and deletes curve points and bends the curve", "[ui]")
{
	// Reference manual pp. 400-401: a click selects a curve point, Shift adds or takes it out, Delete removes the
	// selected ones, Move Left and Right nudge them, and the bend handle between two points bends the line.
	Fixture f;
	f.open();
	f.app.call("audioEvent.setVolumeCurve",
		{{"event", f.first},
			{"points",
				{{{"position", 6000}, {"volume", 0.0}, {"curve", 0.0}},
					{{"position", 18000}, {"volume", -6.0}, {"curve", 0.0}}}}});
	f.knows(f.first, [](const Json& each) { return each.at("volumeCurve").size() == 2; });
	REQUIRE(f.app.waitUntil([&] { return f.audioPartEditor()->project().at("audioEvents").size() >= 2; }));
	f.click(f.at(0.25, 0));
	f.selects({f.first});
	f.tool("draw");

	// A point of the curve of the first event, in dp: its position and volume.
	const auto pointAt = [&](int64_t position, double volume)
	{
		const Json display = f.box(".ape-display");
		const Json lane = f.box(".ape-lane[lane=\"0\"]");
		const double seconds = static_cast<double>(position) / static_cast<double>(g_second);
		const double x = display.at("x").get<double>() + ((seconds / 2.0) * display.at("width").get<double>());
		const double fraction = std::clamp(std::pow(10.0, volume / 20.0) / ui::g_volumeLineTop, 0.0, 1.0);
		const double y = lane.at("y").get<double>() + ((1.0 - fraction) * lane.at("height").get<double>());
		return ui::Target{"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
	};
	ui::Window* window = f.app.shell().find(f.window);
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("audio-part-editor-window");
	REQUIRE(zone != nullptr);
	const auto deleteSelected = [&]
	{
		REQUIRE(f.app.waitUntil([&] { return f.app.keys().canRun("edit.delete", *window, zone); }));
		f.app.keys().run("edit.delete", Json::object(), *window, zone);
	};

	// A click on a point selects it, and Delete removes it.
	f.click(pointAt(6000, 0.0));
	deleteSelected();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json curve = f.event(f.first).at("volumeCurve");
			return curve.size() == 1 && curve.at(0).at("position") == 18000;
		}));
	f.app.call("history.undo");
	f.knows(f.first, [](const Json& each) { return each.at("volumeCurve").size() == 2; });

	// Shift and a click adds the second point to the selected ones; Delete removes both in one undo step.
	f.click(pointAt(6000, 0.0));
	f.click(pointAt(18000, -6.0), 1, {"shift"});
	const size_t before = f.steps();
	deleteSelected();
	REQUIRE(f.app.waitUntil([&] { return f.event(f.first).at("volumeCurve").empty(); }));
	CHECK(f.steps() == before); // one undo step, which replaces the undone one in the history
	f.app.call("history.undo");
	f.knows(f.first, [](const Json& each) { return each.at("volumeCurve").size() == 2; });

	// Move Right and Left nudge the selected point by the nudge grid, keeping it selected for the next nudge.
	f.app.call("nudge.set", {{"linkToGrid", false}, {"format", "samples"}, {"grid", "100samples"}});
	REQUIRE(f.app.waitUntil([&] { return f.has("menuitem[ape-nudge-grid=100samples]", "checked"); }));
	f.click(pointAt(6000, 0.0));
	f.app.keys().run("edit.nudgeRight", Json::object(), *window, zone);
	f.knows(f.first, [](const Json& each) { return each.at("volumeCurve").at(0).at("position") == 6100; });
	CHECK(f.event(f.first).at("volumeCurve").at(1).at("position") == 18000);
	f.app.keys().run("edit.nudgeRight", Json::object(), *window, zone);
	f.knows(f.first, [](const Json& each) { return each.at("volumeCurve").at(0).at("position") == 6200; });
	f.app.keys().run("edit.nudgeLeft", Json::object(), *window, zone);
	f.knows(f.first, [](const Json& each) { return each.at("volumeCurve").at(0).at("position") == 6100; });

	// Dragging the bend handle half way between the points bends the line there, as one undo step.
	const Json curve = f.event(f.first).at("volumeCurve");
	const int64_t middle = (curve.at(0).at("position").get<int64_t>() + curve.at(1).at("position").get<int64_t>()) / 2;
	const double gain0 = std::pow(10.0, curve.at(0).at("volume").get<double>() / 20.0);
	const double gain1 = std::pow(10.0, curve.at(1).at("volume").get<double>() / 20.0);
	const double middleVolume = 20.0 * std::log10((gain0 + gain1) / 2.0);
	const ui::Target handle = pointAt(middle, middleVolume);
	const ui::Target up{handle.selector, handle.index, ui::Point{pointOf(handle).x, pointOf(handle).y - 8}};
	const size_t beforeBend = f.steps();
	f.press(handle);
	f.moveTo(up);
	f.release();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json now = f.event(f.first).at("volumeCurve");
			return now.size() == 2 && std::abs(now.at(0).at("curve").get<double>()) > 0.05;
		}));
	CHECK(f.steps() == beforeBend + 1);
	CHECK(f.event(f.first).at("volumeCurve").at(0).at("position") == 6100);
	f.app.call("history.undo");
	f.knows(f.first,
		[](const Json& each)
		{
			const Json& now = each.at("volumeCurve");
			return now.size() == 2 && now.at(0).at("curve").get<double>() == 0.0;
		});
	// A level line has no bend handle: a drag there adds a point and moves it, as the Draw tool does off the points.
	f.app.call("audioEvent.setVolumeCurve",
		{{"event", f.first},
			{"points",
				{{{"position", 6100}, {"volume", -3.0}, {"curve", 0.0}},
					{{"position", 18000}, {"volume", -3.0}, {"curve", 0.0}}}}});
	f.knows(f.first,
		[](const Json& each)
		{
			const Json& now = each.at("volumeCurve");
			return now.size() == 2 && now.at(0).at("volume").get<double>() == -3.0 &&
				now.at(1).at("volume").get<double>() == -3.0;
		});
	const size_t level = f.steps();
	const ui::Target levelHandle = pointAt((6100 + 18000) / 2, -3.0);
	f.press(levelHandle);
	f.moveTo(ui::Target{"", 0, ui::Point{pointOf(levelHandle).x, pointOf(levelHandle).y - 8}});
	f.release();
	f.knows(f.first, [](const Json& each) { return each.at("volumeCurve").size() == 3; });
	CHECK(f.steps() == level + 1);
}
