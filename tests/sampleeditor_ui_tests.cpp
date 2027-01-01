// SPDX-License-Identifier: GPL-3.0-or-later
// The sample editor in the app (#140, docs/features/sample-editor.md), driven with ui::Automation as MCP's UI tools
// drive it: opening it, the info line, the overview and the waveform display, the tools, the snap point, the
// inspector's Range and Process sections, the regions list and the window layout. tests/sampleeditor_tests.cpp checks
// the engine's side.
#include "testutils/heldjob.h"
#include "testutils/layoutprobe.h"
#include "testutils/pseudoaudit.h"
#include "ui/canvas.h"
#include "ui/enginebinding.h"
#include "ui/pseudolocale.h"
#include "ui/rmlui.h"
#include "ui/sampleeditor.h"
#include "ui/sdlwindowsystem.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_second = 48000;
	constexpr int64_t g_frames = 9600;

	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	// An audio track with an event at one second playing frames 1000 to 5000 of a sine that crosses zero every 100
	// frames, selected in the project window and open in the sample editor.
	struct Fixture
	{
		explicit Fixture(int sampleRate = 48000, int channels = 1, bool pseudoLocalized = false)
			: app({1200, 800}, pseudoLocalized), display(app.appUi().showProject())
		{
			test::Audio sine;
			sine.sampleRate = sampleRate;
			sine.channels = channels;
			for (int64_t frame = 0; frame < g_frames; ++frame)
				for (int channel = 0; channel < channels; ++channel)
					sine.samples.push_back(static_cast<float>(
						0.5 * std::sin(static_cast<double>(frame) * 3.14159265358979323846 / 100.0)));
			test::writeWav(file, sine);
			track =
				app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
			const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media");
			clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<uint64_t>();
			event =
				app.call("audioEvent.add",
					   {{"track", track}, {"clip", clip}, {"position", g_second}, {"offset", 1000}, {"length", 4000}})
					.at("event")
					.at("id")
					.get<uint64_t>();
			REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 1; }));
		}

		// Open/Close Editor with the event selected (p. 613).
		void open()
		{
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

		Json view() { return app.call("sampleEditor.get"); }

		void selection(int64_t start = 2000, int64_t end = 3000)
		{
			app.call("sampleEditor.set", {{"selectionStart", start}, {"selectionEnd", end}});
			REQUIRE(app.waitUntil([&] { return text(".se-info [field=selectionStart]") == std::to_string(start); }));
		}

		void processMenu(const std::string& operation)
		{
			click(of("#se-basic-commands"));
			click(of("#se-process-menu [process=" + operation + "]"));
		}

		void jobsDone(size_t count)
		{
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json jobs = app.call("job.list").at("jobs");
					return jobs.size() == count &&
						std::all_of(
							jobs.begin(), jobs.end(), [](const Json& job) { return job.at("state") == "done"; }) &&
						!elements("#se-basic-commands").at(0).at("attributes").contains("disabled");
				}));
		}

		Json regions()
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("clips"))
				if (each.at("id") == clip)
					return each.at("regions");
			return Json::array();
		}

		float dpRatio() { return app.shell().find(window)->context().GetDensityIndependentPixelRatio(); }

		// The x of a clip frame in the waveform display, in the window's pixels.
		double x(double frame)
		{
			return box(".se-display").at("x").get<double>() +
				((frame - editor().start()) / editor().scale() * dpRatio());
		}

		ui::Target at(double frame)
		{
			const Json display = box(".se-display");
			const double y = display.at("y").get<double>() + (display.at("height").get<double>() / 2.0);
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

		// The mouse pointer over the target, as MCP's ui_windows reports it: empty for the OS's arrow (#1857).
		std::string pointer(const ui::Target& target)
		{
			app.ui().move(window, target);
			app.shell().step(std::chrono::milliseconds(0));
			return app.ui().windows().at("cursor").get<std::string>();
		}

		void tool(const std::string& name)
		{
			click(of(".se-tool[se-tool=" + name + "]"));
			REQUIRE(has(".se-tool[se-tool=" + name + "]", "checked"));
		}

		static bool near(double a, double b, double tolerance = 1.5) { return std::abs(a - b) <= tolerance; }

		// The element and everything below it come from the string table (#52): no plain English words and no unknown
		// ids, in visible text, tooltips and drop-down options, except what is marked data-i18n-user.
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
		// Every node shown, and the keys that key commands show beside a menu item left as they are: they are not text
		// that the table translates.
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
		// The parameters the last time the command ran, or null.
		Json lastParameters(const std::string& command)
		{
			Json found;
			const Json log = app.call("engine.commandLog");
			for (const Json& each : log.at("commands"))
				if (each.at("command") == command)
					found = each.at("parameters");
			return found;
		}

		void doubleClick(const ui::Target& target)
		{
			app.ui().click(window, target, ui::MouseButton::Left, 2, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		std::string row(size_t index) { return ".se-region[region=\"" + regions().at(index).at("id").dump() + "\"]"; }

		test::UiApp app{{1200, 800}};
		ui::EventDisplay& display;
		test::TempDir dir;
		std::filesystem::path file = dir.path() / "sine.wav";
		ui::WindowId window = 0;
		uint64_t track = 0;
		uint64_t clip = 0;
		uint64_t event = 0;
	};
}

namespace
{
	void checkRegionDrag(const std::string& mode)
	{
		Fixture f;
		if (mode == "musical")
		{
			f.app.setDpRatio(1.5F);
			f.app.call("track.set", {{"track", f.track}, {"timeBase", "musical"}});
		}
		if (mode == "midi")
			f.app.call("track.add", {{"type", "midi"}});
		if (mode == "lane")
			f.app.call("event.set", {{"events", {f.event}}, {"lane", 1}});
		const auto region =
			f.app.call("clip.addRegion", {{"clip", f.clip}, {"name", "Excerpt"}, {"start", 2000}, {"end", 3500}})
				.at("region")
				.at("id")
				.get<uint64_t>();
		f.open();
		const std::string row = ".se-region[region='" + std::to_string(region) + "']";
		REQUIRE(f.app.waitUntil([&] { return !f.elements(row).empty(); }));
		const ui::Rect screen = f.app.shell().displays().front().usable;
		f.app.shell().setBounds(
			f.app.main().id(), {screen.x, screen.y + (screen.height / 2), screen.width, screen.height / 2});
		f.app.shell().setBounds(f.window, {screen.x, screen.y, screen.width, screen.height / 2});
		f.app.shell().step(std::chrono::milliseconds(0));
		f.app.call("snap.set", {{"on", mode == "snapped"}, {"type", "grid"}, {"grid", "beat"}});
		REQUIRE(f.app.waitUntil([&] { return f.display.snap().on == (mode == "snapped"); }));
		if (mode == "lane")
		{
			f.display.showLanes(f.track, true);
			REQUIRE(f.app.waitUntil([&] { return f.display.laneTakes() == std::vector<int>{-1, 0, 1}; }));
		}
		const auto& project = f.app.main();
		const ui::Rect projectBounds = f.app.shell().bounds(project.id());
		const ui::Rect editorBounds = f.app.shell().bounds(f.window);
		const ui::Size editorPixels = f.app.shell().find(f.window)->pixelSize();
		const ui::Size projectPixels = project.pixelSize();
		// Captured mouse input stays in the source window's coordinates, including outside its client area.
		const Json lanes = f.app.ui().dom(project.id(), ".events", 0).at("elements").at(0).at("box");
		const double px = lanes.at("x").get<double>() + 40.0;
		const double py = lanes.at("y").get<double>() + (mode == "outside" ? -20.0 : 20.0) +
			(mode == "midi" ? f.display.trackHeight(f.track) * f.app.main().dpRatio() : 0.0) +
			(mode == "lane" ? f.display.laneTops()[2] * f.app.main().dpRatio() : 0.0);
		const ui::Target destination{"", 0,
			ui::Point{static_cast<int>(std::lround(
						  (projectBounds.x + (px * projectBounds.width / projectPixels.width) - editorBounds.x) *
						  editorPixels.width / editorBounds.width)),
				static_cast<int>(std::lround(
					(projectBounds.y + (py * projectBounds.height / projectPixels.height) - editorBounds.y) *
					editorPixels.height / editorBounds.height))}};
		if (mode == "wayland")
		{
			auto* windows = dynamic_cast<ui::SdlWindowSystem*>(&f.app.appUi().shell().windowSystem());
			REQUIRE(windows != nullptr);
			windows->setWindowPositionsKnown(false);
		}
		const Json before = f.app.call("project.get");
		if (mode == "escape" || mode == "removed")
		{
			f.app.ui().press(f.window, of(row), ui::MouseButton::Left, {});
			const Json box = f.box(row);
			f.app.ui().move(f.window, {"", 0, ui::Point{box.at("x").get<int>() - 10, box.at("y").get<int>() + 4}});
			if (mode == "escape")
			{
				f.app.ui().key(f.window, "Escape");
			}
			else
			{
				f.app.call("clip.removeRegion", {{"clip", f.clip}, {"region", region}});
				REQUIRE(f.app.waitUntil([&] { return f.elements(row).empty(); }));
			}
			f.app.ui().release(f.window, destination, ui::MouseButton::Left, {});
		}
		else if (mode == "wayland drag")
		{
			f.app.dragAcross(f.window, of(row), project.id(), {static_cast<int>(px), static_cast<int>(py)});
		}
		else
		{
			f.drag(of(row), destination);
		}
		if (mode == "midi" || mode == "outside" || mode == "escape" || mode == "removed" || mode == "wayland")
		{
			REQUIRE(f.app.waitUntil([&] { return f.app.appUi().binding().waiting() == 0; }));
			CHECK(f.app.call("project.get").at("audioEvents") == before.at("audioEvents"));
			return;
		}
		REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("audioEvents").size() == 2; }));
		const Json after = f.app.call("project.get");
		const Json added = after.at("audioEvents").back();
		CHECK(added.at("clip") == f.clip);
		CHECK(added.at("track") == f.track);
		CHECK(added.at("offset") == 2000);
		CHECK(added.at("length") == 1500);
		CHECK(added.at("lane") == (mode == "lane" ? 1 : 0));
		const float actualX = mode == "wayland drag"
			? std::floor(static_cast<float>(px))
			: static_cast<float>((editorBounds.x +
									 (destination.point.value_or(ui::Point{}).x *
										 static_cast<double>(editorBounds.width) / editorPixels.width) -
									 projectBounds.x) *
				  projectPixels.width / projectBounds.width);
		const double seconds = f.display.view().start +
			((actualX - lanes.at("x").get<double>()) * f.display.view().scale /
				f.app.main().context().GetDensityIndependentPixelRatio());
		const double snapped = f.display.snapped(seconds);
		if (mode == "snapped")
			CHECK(snapped != seconds);
		const auto expected =
			mode == "musical" ? f.display.time().tempo.toTicks(snapped) : std::llround(snapped * 48000.0);
		CHECK(added.at("position").get<int64_t>() == expected);
		CHECK(after.at("clips") == before.at("clips"));
		f.app.call("history.undo");
		CHECK(f.app.call("project.get").at("audioEvents") == before.at("audioEvents"));
		f.app.call("history.redo");
		CHECK(f.app.call("project.get").at("audioEvents") == after.at("audioEvents"));
	}
}

TEST_CASE("sample editor regions drag across windows into audio tracks: linear, musical, midi and outside", "[ui]")
{
	const std::string mode = GENERATE("linear", "musical", "midi", "outside");
	checkRegionDrag(mode);
}

TEST_CASE("sample editor regions drag across windows into audio tracks: escape, removed, snapped and lane", "[ui]")
{
	const std::string mode = GENERATE("escape", "removed", "snapped", "lane");
	checkRegionDrag(mode);
}

TEST_CASE("sample editor regions cross windows with the window system's drag and drop", "[ui]")
{
	checkRegionDrag("wayland drag");
}

TEST_CASE("sample editor regions create nothing when the window system doesn't know where windows are", "[ui]")
{
	checkRegionDrag("wayland");
}

namespace
{
	void checkSampleEditorProcess(const std::string& operation, bool keys)
	{
		CAPTURE(operation, keys);
		const std::map<std::string, std::pair<std::string, int64_t>> actions = {{"cut", {"Mod+X", 8600}},
			{"copy", {"Mod+C", g_frames}}, {"paste", {"Mod+V", 9100}}, {"delete", {"Delete", 8600}},
			{"insertSilence", {"Mod+Shift+E", 10600}}};
		const auto& action = actions.at(operation);
		const int64_t length = action.second;
		Fixture f;
		f.open();
		f.selection(4000, 4500);
		f.processMenu("copy");
		f.jobsDone(1);
		f.selection();
		const size_t steps = f.app.call("history.get").at("steps").size();
		if (keys)
			f.app.ui().key(f.window, action.first);
		else
			f.processMenu(operation);
		f.jobsDone(2);
		const Json parameters = f.lastParameters("sampleEditor.process");
		CHECK(parameters.at("event") == f.event);
		CHECK(parameters.at("operation") == operation);
		CHECK(parameters.at("start") == 2000);
		CHECK(parameters.at("end") == 3000);
		CHECK(!parameters.contains("sharedCopies"));
		REQUIRE(f.app.waitUntil([&] { return f.text(".se-info [field=length]") == std::to_string(length); }));
		CHECK(f.app.call("history.get").at("steps").size() == steps + (operation == "copy" ? 0 : 1));
		CHECK(f.app.call("project.get").at("clips").size() == 1);
		if (operation != "copy")
		{
			f.app.call("history.undo");
			CHECK(f.view().at("length") == g_frames);
			f.app.call("history.redo");
			CHECK(f.view().at("length") == length);
		}
	}
}

TEST_CASE("the sample editor Process menu and key commands edit the selected clip range: from the menu", "[ui]")
{
	const std::string operation = GENERATE("cut", "copy", "paste", "delete", "insertSilence");
	checkSampleEditorProcess(operation, false);
}

TEST_CASE("the sample editor Process menu and key commands edit the selected clip range: by key command", "[ui]")
{
	const std::string operation = GENERATE("cut", "copy", "paste", "delete", "insertSilence");
	checkSampleEditorProcess(operation, true);
}

namespace
{
	void checkSharedCopiesQuestion(const std::string& answer)
	{
		CAPTURE(answer);
		Fixture f;
		f.app.call(
			"audioEvent.add", {{"track", f.track}, {"clip", f.clip}, {"position", 2 * g_second}, {"length", 5000}});
		f.open();
		f.selection();
		const Json before = f.app.call("project.get");
		f.processMenu("copy"); // Copy never needs the question.
		f.jobsDone(1);
		CHECK(f.elements("#se-shared-copy-dialog").empty());
		f.processMenu("delete");
		REQUIRE(f.app.waitUntil([&] { return !f.elements("#se-shared-copy-dialog").empty(); }));
		CHECK(f.app.call("project.get") == before);
		if (answer == "closed")
		{
			f.app.call("sampleEditor.close");
			REQUIRE(f.app.waitUntil([&] { return f.app.appUi().sampleEditorWindow() == nullptr; }));
			CHECK(f.app.call("job.list").at("jobs").size() == 1);
			return;
		}
		if (answer == "escape")
			f.app.ui().key(f.window, "Escape");
		else if (answer == "changed")
			f.app.call("clip.addRegion", {{"clip", f.clip}, {"start", 100}, {"end", 200}});
		else if (answer == "selection")
			f.selection(3000, 3500);
		else
			f.click(of("#se-shared-copy-dialog [result=" + answer + "]"));
		REQUIRE(f.app.waitUntil([&] { return f.elements("#se-shared-copy-dialog").empty(); }));
		if (answer == "newVersion" || answer == "all")
		{
			f.jobsDone(2);
			const Json project = f.app.call("project.get");
			CHECK(project.at("clips").size() == (answer == "all" ? 1 : 2));
			CHECK((f.view().at("clip") == f.clip) == (answer == "all"));
			CHECK(project.at("audioEvents").at(1).at("clip") == f.clip);
			CHECK(f.lastParameters("sampleEditor.process").at("sharedCopies") == answer);
			f.app.call("history.undo");
			CHECK(f.app.call("project.get") == before);
		}
		else
		{
			CHECK(f.app.call("job.list").at("jobs").size() == 1);
			CHECK(f.view().at("length") == g_frames);
		}
	}
}

TEST_CASE("the sample editor asks before processing shared copies: newVersion, all, cancel", "[ui]")
{
	const std::string answer = GENERATE("newVersion", "all", "cancel");
	checkSharedCopiesQuestion(answer);
}

TEST_CASE("the sample editor asks before processing shared copies: escape, changed, selection and closed", "[ui]")
{
	const std::string answer = GENERATE("escape", "changed", "selection", "closed");
	checkSharedCopiesQuestion(answer);
}

TEST_CASE("On Processing Shared Clips answers the sample editor's shared copies question", "[ui]")
{
	const std::string preference = GENERATE("createNewVersion", "processExistingClip");
	CAPTURE(preference);
	Fixture f;
	f.app.call("audioEvent.add", {{"track", f.track}, {"clip", f.clip}, {"position", 2 * g_second}, {"length", 5000}});
	f.app.call("settings.set", {{"key", "editing.onProcessingSharedClips"}, {"value", preference}});
	f.open();
	f.selection();
	const Json before = f.app.call("project.get");
	f.processMenu("delete");
	f.jobsDone(1);
	CHECK(f.elements("#se-shared-copy-dialog").empty());
	const Json project = f.app.call("project.get");
	if (preference == "createNewVersion")
	{
		CHECK(project.at("clips").size() == 2);
		CHECK(f.view().at("clip") != f.clip);
		CHECK(project.at("audioEvents").at(1).at("clip") == f.clip);
	}
	else
	{
		CHECK(project.at("clips").size() == 1);
		CHECK(f.view().at("clip") == f.clip);
	}
	CHECK(f.lastParameters("sampleEditor.process").at("sharedCopies") ==
		(preference == "createNewVersion" ? "newVersion" : "all"));
	f.app.call("history.undo");
	CHECK(f.app.call("project.get") == before);
}

TEST_CASE("the sample editor ruler follows the waveform and the level scale follows its channels", "[ui]")
{
	Fixture f;
	f.open();
	const Json ruler = f.box(".se-ruler");
	CHECK(f.near(ruler.at("x").get<double>(), f.box(".se-display").at("x").get<double>()));
	CHECK(f.near(ruler.at("width").get<double>(), f.box(".se-display").at("width").get<double>()));
	CHECK(ruler.at("y").get<double>() < f.box(".se-display").at("y").get<double>());
	CHECK(f.box(".se-level").at("x").get<double>() < f.box(".se-display").at("x").get<double>());
	CHECK(f.elements(".se-level-channel").size() == 1);
	CHECK(f.text(".se-level-top") == "100%");
	CHECK(ui::writePng(
		f.app.ui().screenshot(f.window, of(".sample-editor")), test::outputDirectory() / "sample-editor-layout.png"));
	f.click(of("#se-level-menu"));
	f.click(of("[level-unit=db]"));
	CHECK(f.text(".se-level-top") == "0 dB");
	f.tool("zoom");
	f.click(f.at(3000));
	const Json attributes = f.elements(".se-ruler").at(0).at("attributes");
	CHECK(std::stod(attributes.at("start").get<std::string>()) ==
		Catch::Approx((g_second - 1000 + f.editor().start()) / g_second));
	CHECK(std::stod(attributes.at("scale").get<std::string>()) == Catch::Approx(f.editor().scale() / g_second));
	test::Audio stereo;
	stereo.channels = 2;
	stereo.samples.resize(2000);
	test::writeWav(f.dir.path() / "stereo.wav", stereo);
	const Json media = f.app.call("media.add", {{"path", (f.dir.path() / "stereo.wav").u8string()}}).at("media");
	const Json clip = f.app.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const Json event =
		f.app.call("audioEvent.add", {{"track", f.track}, {"clip", clip.at("id")}, {"position", 0}, {"length", 1000}})
			.at("event");
	f.app.call("sampleEditor.open", {{"event", event.at("id")}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-level-channel").size() == 2; }));
}

TEST_CASE("the sample editor disables Process without a range and shows engine refusals", "[ui]")
{
	Fixture f;
	f.open();
	f.app.ui().key(f.window, "Delete");
	CHECK(f.app.call("project.get").at("audioEvents").size() == 1);
	CHECK(f.app.call("job.list").at("jobs").empty());
	f.app.call("event.set", {{"events", {f.event}}, {"lock", true}});
	f.selection();
	f.processMenu("delete");
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-process-message").find("locked") != std::string::npos; }));
	CHECK(f.app.call("job.list").at("jobs").empty());
}

TEST_CASE("the sample editor drags region edges in the waveform with one undo step", "[ui]")
{
	const std::string edge = GENERATE("start", "end");
	Fixture f;
	f.app.call("clip.addRegion", {{"clip", f.clip}, {"start", 2000}, {"end", 4000}});
	f.open();
	f.click(of(f.row(0)));
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.drag(of(".se-region-handle[edge=" + edge + "]"), f.at(edge == "start" ? 2500 : 4500));
	REQUIRE(f.app.waitUntil([&] { return f.regions().at(0).at(edge) != (edge == "start" ? 2000 : 4000); }));
	CHECK(f.near(f.regions().at(0).at(edge).get<double>(), edge == "start" ? 2500 : 4500, 2 * f.editor().scale()));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
	f.app.call("history.undo");
	CHECK(f.regions().at(0).at("start") == 2000);
	CHECK(f.regions().at(0).at("end") == 4000);
}

TEST_CASE("the sample editor Zoom submenu fits the clip, selection and event and undoes zooms", "[ui]")
{
	Fixture f;
	f.open();
	const auto zoom = [&](const char* action)
	{
		f.click(of("#se-zoom-menu"));
		f.click(of(std::string("#se-zoom-actions [zoom=") + action + "]"));
	};
	const double full = f.editor().scale();
	zoom("in");
	REQUIRE(f.app.waitUntil([&] { return f.editor().scale() == Catch::Approx(full / 2); }));
	zoom("out");
	REQUIRE(f.app.waitUntil([&] { return f.editor().scale() == Catch::Approx(full); }));
	f.selection();
	zoom("selectionHorizontal");
	CHECK(f.editor().start() == 2000);
	CHECK(f.editor().scale() == Catch::Approx(full * 1000 / g_frames));
	zoom("undo");
	CHECK(f.editor().scale() == Catch::Approx(full));
	zoom("redo");
	CHECK(f.editor().start() == 2000);
	zoom("event");
	CHECK(f.editor().start() == 1000);
	CHECK(f.editor().scale() == Catch::Approx(full * 4000 / g_frames));
	zoom("selection"); // Without pitch analysis this command shows the whole clip (p. 623).
	CHECK(f.editor().start() == 0);
	CHECK(f.editor().scale() == Catch::Approx(full));
	// The display asks media.peaks for the columns of the whole clip: compare screenshots once they are shown.
	const auto* wave =
		dynamic_cast<ui::Waveform*>(f.app.shell().find(f.window)->context().GetDocument(0)->QuerySelector(".se-wave"));
	REQUIRE(wave != nullptr);
	const auto wholeClipShown = [&]
	{
		return f.app.waitUntil(
			[&]
			{
				return wave->span().start == 0.0 && wave->span().length == static_cast<double>(g_frames) &&
					!wave->channels().empty();
			});
	};
	REQUIRE(wholeClipShown());
	const auto waveform = f.app.ui().screenshot(f.window, of(".se-wave"));
	zoom("inVertical");
	CHECK(f.text(".se-level-top") == "50%");
	CHECK(!test::compareImages(f.app.ui().screenshot(f.window, of(".se-wave")), waveform, {}).equal);
	zoom("outVertical");
	CHECK(f.text(".se-level-top") == "100%");
	REQUIRE(wholeClipShown());
	CHECK(test::compareImages(f.app.ui().screenshot(f.window, of(".se-wave")), waveform, {}).equal);
	zoom("full");
	CHECK(f.editor().scale() == Catch::Approx(full));
}

TEST_CASE("sample editor Zoom In and Out center on the project cursor clamped to the clip", "[ui]")
{
	const int64_t cursorFrame = GENERATE(-1000, 3600, 11000);
	Fixture f(24000); // A project sample spans half a clip frame: exercise both offset and ratio.
	f.open();
	const Json view = f.view();
	REQUIRE(view.at("ratio") == 2.0);
	REQUIRE(view.at("clipStart") == g_second - 2000);
	const double full = f.editor().scale();
	for (const std::string action : {"in", "out"})
	{
		const int64_t frame = cursorFrame + (action == "out" ? 200 : 0);
		const int64_t position = view.at("clipStart").get<int64_t>() + (frame * 2);
		f.app.call("transport.locate", {{"position", position}});
		f.click(of("#se-zoom-menu"));
		f.click(of("#se-zoom-actions [zoom=" + action + "]"));
		const double expectedScale = action == "in" ? full / 2.0 : full;
		REQUIRE(f.app.waitUntil([&] { return f.editor().scale() == Catch::Approx(expectedScale); }));
		const auto clamped = std::clamp<int64_t>(frame, 0, g_frames);
		const Json display = f.box(".se-display");
		const double middle = display.at("x").get<double>() + (display.at("width").get<double>() / 2.0);
		CAPTURE(action, frame, clamped);
		CHECK(f.near(f.x(static_cast<double>(clamped)), middle));
	}
}

TEST_CASE("the sample editor opens an audio event with its info line, overview and waveform", "[ui]")
{
	Fixture f;
	f.open();
	CHECK(f.view().at("event") == f.event);
	// The info line (p. 614).
	CHECK(f.text(".se-info [field=format]") == "48000 Hz, Mono");
	CHECK(f.text(".se-info [field=length]") == "9600");
	CHECK(f.text(".se-info [field=selectionStart]").empty());
	// The display first shows the whole clip, shading what lies outside the event; the overview shows the event.
	const Json display = f.box(".se-display");
	const double width = display.at("width").get<double>();
	CHECK(f.near(f.box(".se-before").at("width").get<double>(), width * 1000 / g_frames));
	CHECK(f.near(f.box(".se-after").at("x").get<double>() - display.at("x").get<double>(), width * 5000 / g_frames));
	const Json overview = f.box(".se-overview");
	const double overviewWidth = overview.at("width").get<double>();
	CHECK(f.near(f.box(".se-overview-event").at("x").get<double>() - overview.at("x").get<double>(),
		overviewWidth * 1000 / g_frames));
	CHECK(f.near(f.box(".se-overview-view").at("width").get<double>(), overviewWidth, 3)); // with its border
	// Both waveforms get their columns from media.peaks: the sine's peaks reach about half of full scale.
	Rml::ElementDocument* document = f.app.shell().find(f.window)->context().GetDocument(0);
	for (const char* selector : {".se-wave", ".se-overview-wave"})
	{
		auto* wave = dynamic_cast<ui::Waveform*>(document->QuerySelector(selector));
		REQUIRE(wave != nullptr);
		REQUIRE(f.app.waitUntil([&] { return !wave->channels().empty() && !wave->channels()[0].high.empty(); }));
		const std::vector<int16_t>& high = wave->channels()[0].high;
		CHECK(std::abs(*std::max_element(high.begin(), high.end()) - 16384) < 200);
	}
	// Closing the window closes the view; the engine opens and closes the window too.
	f.app.shell().close(f.window);
	REQUIRE(f.app.waitUntil([&] { return f.view().at("open") == false; }));
	f.app.call("sampleEditor.open", {{"event", f.event}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().sampleEditorWindow() != nullptr; }));
	f.app.call("sampleEditor.close");
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().sampleEditorWindow() == nullptr; }));
}

TEST_CASE("opening an audio event again brings the open sample editor window to the front (#2962)", "[ui]")
{
	Fixture f;
	f.open();
	std::vector<ui::WindowId> raised;
	f.app.shell().onRaise([&raised](ui::WindowId id) { raised.push_back(id); });
	// Another client changes what it shows where it is.
	f.app.call("sampleEditor.open", {{"event", f.event}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(raised.empty());
	// Open/Close Editor (Return, Mod+E) in the project window.
	f.app.keys().run("editor.openClose", Json::object(), f.app.main(), nullptr);
	CHECK(raised == std::vector<ui::WindowId>{f.window});
	// A double click on the event (reference manual p. 613), which plays from 1 s for 4000 frames.
	raised.clear();
	const float ratio = f.app.main().dpRatio();
	Rml::Element& area = f.display.eventArea();
	const double x = (1.0 + (2000.0 / g_second) - f.display.view().start) / f.display.view().scale;
	const std::vector<uint64_t>& lanes = f.display.laneTracks();
	const auto lane = static_cast<size_t>(std::find(lanes.begin(), lanes.end(), f.track) - lanes.begin());
	REQUIRE(lane < lanes.size());
	const double y = ((f.display.laneTops()[lane] + f.display.laneTops()[lane + 1]) / 2.0) - f.display.view().top;
	f.app.ui().click(std::nullopt,
		{"", 0,
			ui::Point{static_cast<int>(area.GetAbsoluteLeft() + (x * ratio)),
				static_cast<int>(area.GetAbsoluteTop() + (y * ratio))}},
		ui::MouseButton::Left, 2, {});
	CHECK(raised == std::vector<ui::WindowId>{f.window});
	CHECK(f.app.appUi().sampleEditorWindowId() == f.window);
}

TEST_CASE("the range selection tool and the Range section select ranges of the clip", "[ui]")
{
	Fixture f;
	f.app.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device, for Loop Selection
	f.app.call("audio.start");
	f.open();
	// A drag selects a range (p. 635), shown in the display, the overview and the info line.
	f.drag(f.at(2000), f.at(3000));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionEnd").get<int64_t>() > 0; }));
	Json view = f.view();
	CHECK(std::abs(view.at("selectionStart").get<int64_t>() - 2000) <= 10);
	CHECK(std::abs(view.at("selectionEnd").get<int64_t>() - 3000) <= 10);
	REQUIRE(f.app.waitUntil([&] { return !f.text(".se-info [field=selectionLength]").empty(); }));
	CHECK(f.near(f.box(".se-selection").at("x").get<double>(), f.x(view.at("selectionStart").get<double>())));
	// Shift and a click moves the nearer end.
	f.click(f.at(3500), {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionEnd").get<int64_t>() > 3400; }));
	CHECK(f.view().at("selectionStart") == view.at("selectionStart"));
	// With Snap to Zero Crossing, the ends go to the sine's zero crossings.
	f.click(of("#se-zero-crossing"));
	REQUIRE(f.app.waitUntil([&] { return f.has("#se-zero-crossing", "checked"); }));
	CHECK(f.app.call("snap.get").at("zeroCrossing") == true);
	f.drag(f.at(1230), f.at(2870));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionStart") == 1200; }));
	CHECK(f.view().at("selectionEnd") == 2900);

	// The Select menu (p. 618).
	f.click(of(".se-select[select=all]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionEnd") == g_frames; }));
	f.click(of(".se-select[select=event]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionStart") == 1000; }));
	CHECK(f.view().at("selectionEnd") == 5000);
	// The buttons take the selection the editor shows, which follows the engine's (#894).
	REQUIRE(f.app.waitUntil([&] { return f.text(".se-info [field=selectionEnd]") == "5000"; }));
	CHECK(f.text(".se-info [field=selectionStart]") == "1000");
	// Set Locators to Selection Range and Locate Selection, in the project's samples.
	f.click(of("#se-set-locators"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("transport.get").at("left") == g_second; }));
	CHECK(f.app.call("transport.get").at("right") == g_second + 4000);
	f.click(of(".se-select[select=none]"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-selection", "off"); }));
	f.click(of(".se-select[select=loop]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionStart") == 1000; }));
	// Locate Selection goes to the start of the selection, and from there to its end (p. 619).
	f.click(of("#se-locate"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("transport.get").at("position") == g_second; }));
	f.click(of("#se-locate"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("transport.get").at("position") == g_second + 4000; }));
	f.click(of("#se-locate"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("transport.get").at("position") == g_second; }));

	// Create Sampler Track plays the selection range (p. 711).
	f.click(of("#se-create-sampler"));
	REQUIRE(f.app.waitUntil([&] { return f.lastParameters("sampler.create").is_object(); }));
	CHECK(f.lastParameters("sampler.create") == Json{{"event", f.event}, {"start", 1000}, {"end", 5000}});
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("tracks").size() == 2; }));

	// Loop Selection sets the locators to it and cycles playback from its start (p. 619).
	f.app.call("sampleEditor.set", {{"selectionStart", 2000}, {"selectionEnd", 3000}});
	REQUIRE(f.app.waitUntil([&] { return f.text(".se-info [field=selectionStart]") == "2000"; }));
	f.click(of("#se-loop"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("transport.get").at("playing") == true; }));
	const Json transport = f.app.call("transport.get");
	CHECK(transport.at("left") == g_second + 1000);
	CHECK(transport.at("right") == g_second + 2000);
	CHECK(transport.at("cycle") == true);
	CHECK(transport.at("start") == g_second + 1000);
	f.app.call("transport.stop");
}

TEST_CASE("regions are added from the selection, listed, selected and removed", "[ui]")
{
	Fixture f;
	f.open();
	// Without a selection, Event or Range as Region makes a region of the event's section (p. 620).
	f.click(of("#se-range-region"));
	REQUIRE(f.app.waitUntil([&] { return f.regions().size() == 1; }));
	CHECK(f.regions()[0].at("start") == 1000);
	CHECK(f.regions()[0].at("end") == 5000);
	// Add Region makes one of the selection (p. 625); the list shows both, by start, the new one selected.
	f.app.call("sampleEditor.set", {{"selectionStart", 200}, {"selectionEnd", 800}});
	REQUIRE(f.app.waitUntil([&] { return f.text(".se-info [field=selectionStart]") == "200"; }));
	f.click(of("#se-add-region"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region").size() == 2; }));
	CHECK(f.text(".se-region-name") == "Region 2");
	CHECK(f.text(".se-region-start") == "200");
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-region", "selected"); }));
	CHECK(f.elements(".se-region.selected").size() == 1);
	// Clicking the other one and Select Region selects its section and zooms to it.
	f.click(of(".se-region[region=\"" + f.regions()[1].at("id").dump() + "\"]"));
	f.click(of("#se-select-region"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionStart") == 1000; }));
	CHECK(f.view().at("selectionEnd") == 5000);
	CHECK(std::abs(f.editor().start() - 1000) < 1);
	CHECK(f.app.waitUntil(
		[&]
		{
			return f.near(f.box(".se-region-shown").at("width").get<double>(),
				f.box(".se-display").at("width").get<double>(), 3); // with its border
		}));
	// Remove Region removes the selected one; undo brings it back.
	f.click(of("#se-remove-region"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region").size() == 1; }));
	CHECK(f.regions()[0].at("start") == 200);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region").size() == 2; }));
}

TEST_CASE("a click on a region shows it in the display", "[ui]")
{
	Fixture f;
	f.open();
	f.app.call("clip.addRegion", {{"clip", f.clip}, {"start", 7000}, {"end", 8000}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region").size() == 1; }));
	// Zoomed in at the clip's start, the region is outside what the display shows.
	f.tool("zoom");
	f.click(f.at(100));
	f.click(f.at(100));
	const double scale = f.editor().scale();
	const double width = f.box(".se-display").at("width").get<double>() / f.dpRatio();
	REQUIRE(f.editor().start() + (width * scale) < 7000);
	// A click on it in the list scrolls the display to it, at the same zoom (p. 625).
	f.click(of(f.row(0)));
	CHECK(f.has(f.row(0), "selected"));
	CHECK(f.editor().scale() == scale);
	CHECK(f.editor().start() <= 7000);
	CHECK(f.editor().start() + (width * scale) >= 8000);
	CHECK(f.view().at("selectionStart") == f.view().at("selectionEnd")); // without selecting it
}

TEST_CASE("double-clicking a region's name, start or end in the list types a new one", "[ui]")
{
	Fixture f;
	f.open();
	f.app.call("clip.addRegion", {{"clip", f.clip}, {"start", 200}, {"end", 800}});
	f.app.call("clip.addRegion", {{"clip", f.clip}, {"start", 1000}, {"end", 5000}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region").size() == 2; }));
	const std::string second = f.row(1);

	// The name (p. 625): Enter takes what was typed, as one undo step.
	f.doubleClick(of(second + " .se-region-name"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(second + " .se-region-field").size() == 1; }));
	CHECK(f.view().at("selectionStart") == f.view().at("selectionEnd")); // it doesn't select the region
	f.app.ui().text(f.window, "Verse");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.regions().at(1).at("name") == "Verse"; }));
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Change region");
	REQUIRE(f.app.waitUntil([&] { return f.text(second + " .se-region-name") == "Verse"; }));
	CHECK(f.elements(".se-region-field").empty());

	// The start and the end, in sample frames.
	f.doubleClick(of(second + " .se-region-start"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(second + " .se-region-field").size() == 1; }));
	f.app.ui().text(f.window, "1500");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.regions().at(1).at("start") == 1500; }));
	// Once the list shows it: a change that comes while a field is open ends the field.
	REQUIRE(f.app.waitUntil([&] { return f.text(f.row(1) + " .se-region-start") == "1500"; }));
	REQUIRE(f.elements(".se-region-field").empty());
	f.doubleClick(of(f.row(1) + " .se-region-end"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region-field").size() == 1; }));
	f.app.ui().text(f.window, "6000");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.regions().at(1).at("end") == 6000; }));
	REQUIRE(f.app.waitUntil([&] { return f.text(f.row(1) + " .se-region-end") == "6000"; }));

	// Escape keeps what was there, and so does what isn't a number or a section of the clip.
	for (const std::string& typed : {std::string("100"), std::string("abc"), std::string("9601")})
	{
		REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region-field").empty(); }));
		f.doubleClick(of(f.row(1) + " .se-region-end"));
		REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region-field").size() == 1; }));
		f.app.ui().text(f.window, typed);
		f.app.ui().key(f.window, typed == "100" ? "Escape" : "Enter");
		REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region-field").empty(); }));
		f.app.call("project.get"); // after whatever Enter sent
		CHECK(f.regions().at(1).at("end") == 6000);
		CHECK(f.text(f.row(1) + " .se-region-end") == "6000");
	}

	// Leaving the field takes what was typed, as a click on the other region does.
	f.doubleClick(of(f.row(1) + " .se-region-name"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region-field").size() == 1; }));
	f.app.ui().text(f.window, "Chorus");
	f.click(of(f.row(0)));
	REQUIRE(f.app.waitUntil([&] { return f.regions().at(1).at("name") == "Chorus"; }));
	REQUIRE(f.app.waitUntil(
		[&] { return f.text(f.row(1) + " .se-region-name") == "Chorus" && f.elements(".se-region-field").empty(); }));

	// The same number written another way is no undo step.
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.doubleClick(of(f.row(1) + " .se-region-start"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region-field").size() == 1; }));
	f.app.ui().text(f.window, "01500");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region-field").empty(); }));
	f.app.call("project.get"); // after whatever Enter sent
	CHECK(f.app.call("history.get").at("steps").size() == steps);

	// What is being typed while the regions change elsewhere, such as by MCP, goes instead of into the region.
	f.doubleClick(of(f.row(1) + " .se-region-name"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region-field").size() == 1; }));
	f.app.ui().text(f.window, "Ver");
	f.app.call("clip.setRegion", {{"clip", f.clip}, {"region", f.regions().at(0).at("id")}, {"name", "Intro"}});
	REQUIRE(f.app.waitUntil([&] { return f.text(f.row(0) + " .se-region-name") == "Intro"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region-field").empty(); }));
	f.app.call("project.get");
	CHECK(f.regions().at(1).at("name") == "Chorus");
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
	CHECK(f.text(f.row(1) + " .se-region-name") == "Chorus");

	// A double click on another region's cell right after typing: its first press takes what was typed, and the
	// list that shows it keeps its rows, so the second press makes it a double click. The clock stands still while
	// the list changes between the two presses.
	f.doubleClick(of(f.row(1) + " .se-region-start"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region-field").size() == 1; }));
	f.app.ui().text(f.window, "1600");
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	f.click(of(f.row(0) + " .se-region-name"));
	REQUIRE(f.app.waitUntil([&] { return f.text(f.row(1) + " .se-region-start") == "1600"; }));
	f.click(of(f.row(0) + " .se-region-name"));
	CHECK(f.elements(f.row(0) + " .se-region-field").size() == 1);
}

TEST_CASE("the snap point, the zoom, play and scrub tools, the overview and the window layout", "[ui]")
{
	Fixture f;
	f.app.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
	f.app.call("audio.start");
	f.open();
	// Without a snap point of its own, the event snaps at its start (p. 626); dragging it sets one (p. 628).
	REQUIRE(f.app.waitUntil([&] { return f.near(f.box(".se-snap-point").at("x").get<double>() + 1, f.x(1000), 2.5); }));
	CHECK(f.pointer(of(".se-snap-point")) == "pointer"); // a hand (p. 628)
	f.drag(of(".se-snap-point"), f.at(2500));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json project = f.app.call("project.get");
			const Json& point = project.at("audioEvents").at(0).at("snapPoint");
			return !point.is_null() && std::abs(point.get<int64_t>() - 2500) <= 10;
		}));
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Snap Point to Cursor");

	// The zoom tool zooms in where it clicks, with Alt out again (p. 630); the info line shows samples per pixel.
	const double full = f.editor().scale();
	CHECK(f.text(".se-info [field=zoom]").find("samples/pixel") != std::string::npos);
	f.tool("zoom");
	f.click(f.at(4000));
	CHECK(std::abs(f.editor().scale() - (full / 2)) < 1e-9);
	const ui::Point clicked = f.at(4000).point.value_or(ui::Point{});
	CHECK(f.near(f.x(4000), clicked.x, 2.0)); // the frame clicked stays under the mouse
	f.click(f.at(4000), {"alt"});
	CHECK(std::abs(f.editor().scale() - full) < 1e-9);
	// Zoomed in, a click in the overview shows that part of the clip (p. 615).
	f.click(f.at(4000));
	const Json overview = f.box(".se-overview");
	f.click({"", 0,
		ui::Point{static_cast<int>(overview.at("x").get<double>() + (overview.at("width").get<double>() * 0.75)),
			static_cast<int>(overview.at("y").get<double>() + 5)}});
	CHECK(std::abs(f.editor().start() - (g_frames * 0.75) + (g_frames / 4.0)) < 20);

	// The play tool auditions the clip from the frame pressed until the release; the scrub tool scrubs it.
	ui::EngineBinding binding(f.app.engine());
	std::vector<std::string> modes;
	std::vector<Json> auditions; // what MCP and Lua listeners get
	const ui::Subscription subscription = binding.on("audition.changed",
		[&modes, &auditions](const engine::Event& event)
		{
			modes.push_back(event.data.at("mode").get<std::string>());
			auditions.push_back(event.data);
		});
	// Both play the clip with its fades (p. 630), also past the event's end at frame 5000; scrubbing moves the
	// project cursor to where the frame plays (p. 634).
	f.tool("play");
	f.click(f.at(6000));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return modes == std::vector<std::string>{"play", "off"};
		}));
	Json played = f.lastParameters("audition.start");
	CHECK(played.at("clip") == f.clip);
	CHECK(auditions.front().at("clip") == f.clip); // the event names the clip, and media its media file
	CHECK(auditions.front().at("media") != 0);
	CHECK(auditions.front().at("track") == 0);
	CHECK(!played.contains("track"));
	CHECK(std::abs(played.at("position").get<int64_t>() - 6000) <= 10);
	f.tool("scrub");
	f.drag(f.at(6000), f.at(6500));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return modes.size() >= 4 && modes[2] == "scrub" && modes.back() == "off";
		}));
	// Only the drag's first scrub goes into the command log; the cursor shows where the last one went.
	const Json scrubbed = f.lastParameters("audition.scrub");
	CHECK(scrubbed.at("clip") == f.clip);
	CHECK(auditions[2].at("clip") == f.clip);
	CHECK(auditions[2].at("media") == auditions.front().at("media"));
	CHECK(std::abs(scrubbed.at("position").get<int64_t>() - 6000) <= 10);
	CHECK(std::abs(f.app.call("transport.get").at("position").get<int64_t>() - (g_second - 1000 + 6500)) <= 10);

	// Play Region plays the region selected in the list (p. 624).
	f.app.call("clip.addRegion", {{"clip", f.clip}, {"start", 7000}, {"end", 8000}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-region").size() == 1; }));
	f.click(of(f.row(0)));
	const size_t before = modes.size();
	f.click(of("#se-play-region"));
	// The region's thousand frames play on the running device and end the audition within a few milliseconds.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return modes.size() > before && modes[before] == "play";
		}));
	played = f.lastParameters("audition.start");
	CHECK(played == Json{{"clip", f.clip}, {"position", 7000}, {"end", 8000}});
	// The engine ends the audition by itself at the region's end.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			binding.update();
			return modes.size() > before + 1 && modes[before + 1] == "off";
		}));
	f.app.call("audition.stop");

	// Set up Window Layout's switches hide and show the info line, the overview and the regions (p. 614).
	for (const char* part : {"info", "overview", "regions"})
	{
		const std::string button = std::string(".se-layout[layout=") + part + "]";
		f.click(of(button));
		CHECK(f.has(".sample-editor", std::string("no-") + part));
		CHECK(!f.has(button, "checked"));
		f.click(of(button));
		CHECK(!f.has(".sample-editor", std::string("no-") + part));
	}
}

TEST_CASE("Open/Close Editor without an audio event selected closes the sample editor", "[ui]")
{
	Fixture f;
	f.open();
	f.display.select({});
	f.app.keys().run("editor.openClose", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.view().at("open") == false; }));
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().sampleEditorWindow() == nullptr; }));
}

TEST_CASE("sample editor fine zoom shows the samples inside the visible range", "[ui]")
{
	Fixture f;
	f.open();
	f.selection(2100, 2300);
	f.click(of("#se-zoom-menu"));
	f.click(of("[zoom=selectionHorizontal]"));
	auto* wave =
		dynamic_cast<ui::Waveform*>(f.app.shell().find(f.window)->context().GetDocument(0)->QuerySelector(".se-wave"));
	REQUIRE(wave != nullptr);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			if (wave->span().start != 2100 || wave->span().length != 200 || wave->channels().empty())
				return false;
			const auto& high = wave->channels().at(0).high;
			return !high.empty() &&
				*std::max_element(high.begin(), high.end()) - *std::min_element(high.begin(), high.end()) > 20000;
		}));
	REQUIRE(!wave->channels().empty());
	const auto& high = wave->channels().at(0).high;
	REQUIRE(!high.empty());
	CHECK(*std::max_element(high.begin(), high.end()) - *std::min_element(high.begin(), high.end()) > 20000);
}

TEST_CASE("sample editor Draw edits samples only at sample zoom and selects the corrected range", "[ui]")
{
	Fixture f;
	f.open();
	f.tool("draw");
	f.drag(f.at(2200), f.at(2250));
	CHECK(f.app.call("job.list").at("jobs").empty());
	f.selection(2100, 2300);
	f.click(of("#se-zoom-menu"));
	f.click(of("[zoom=selectionHorizontal]"));
	REQUIRE(f.editor().scale() / f.dpRatio() <= 1.0);
	f.drag(f.at(2200), f.at(2250));
	f.jobsDone(1);
	const Json parameters = f.lastParameters("sampleEditor.process");
	REQUIRE(parameters.at("operation") == "draw");
	const auto start = parameters.at("start").get<int64_t>();
	const auto end = parameters.at("end").get<int64_t>();
	CHECK(std::abs(start - 2200) <= 1);
	CHECK(std::abs(end - 2251) <= 1);
	CHECK(parameters.at("samples").size() == static_cast<size_t>(end - start));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionStart") == start; }));
	CHECK(f.view().at("selectionEnd") == end);
	const Json project = f.app.call("project.get");
	const auto path = project.at("media").back().at("path").get<std::string>();
	const test::Audio audio = test::readWav(path);
	for (int64_t frame = start; frame < end; ++frame)
		CHECK(std::abs(audio.samples.at(static_cast<size_t>(frame))) < 0.01F);
	f.app.call("history.undo");
	CHECK(f.app.call("project.get").at("media").size() == 1);
	const Json before = f.view();
	test::HeldJob held(f.app.engine(), "sampleEditor.process");
	f.drag(f.at(2220), f.at(2240));
	REQUIRE(held.waitUntilHeld());
	CHECK(f.view().at("selectionStart") == before.at("selectionStart"));
	CHECK(f.view().at("selectionEnd") == before.at("selectionEnd"));
	f.app.call("job.cancel", {{"job", held.job()}});
	CHECK(held.release());
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.call("job.get", {{"job", held.job()}}).at("job").at("state") == "cancelled"; }));
	CHECK(f.view().at("selectionStart") == before.at("selectionStart"));
	CHECK(f.view().at("selectionEnd") == before.at("selectionEnd"));
}

TEST_CASE("sample editor Draw shows its stroke during a held drag and until its job ends", "[ui]")
{
	Fixture f(48000, 2);
	f.open();
	f.selection(2100, 2300);
	for (const char* action : {"selectionHorizontal", "inVertical"})
	{
		f.click(of("#se-zoom-menu"));
		f.click(of(std::string("[zoom=") + action + "]"));
	}
	f.tool("draw");
	Rml::ElementDocument* document = f.app.shell().find(f.window)->context().GetDocument(0);
	REQUIRE(document != nullptr);
	const auto stroke = [&] { return dynamic_cast<ui::Curve*>(document->QuerySelector(".se-draw-stroke")); };
	for (const std::string outcome : {"done", "failed", "cancelled"})
	{
		CAPTURE(outcome);
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const auto* wave = dynamic_cast<ui::Waveform*>(document->QuerySelector(".se-wave"));
				return wave != nullptr && wave->channels().size() == 2 && wave->span().start == f.editor().start() &&
					wave->GetAttribute<uint64_t>("media", 0) == f.view().at("media").get<uint64_t>();
			}));
		CHECK(stroke() == nullptr);
		const size_t jobs = f.app.call("job.list").at("jobs").size();
		const auto before = f.app.ui().screenshot(f.window, of(".se-display"));
		const Json area = f.box(".se-display");
		const auto target = [&](double frame, double y)
		{
			return ui::Target{"", 0,
				ui::Point{static_cast<int>(std::lround(f.x(frame))),
					static_cast<int>(std::lround(area.at("y").get<double>() + (area.at("height").get<double>() * y)))}};
		};
		const ui::Target from = target(2140, 0.625);
		const ui::Target to = target(2180, 0.875);
		test::HeldJob held(f.app.engine(), "sampleEditor.process");
		f.app.ui().press(f.window, from, ui::MouseButton::Left);
		f.app.ui().move(f.window, to);
		REQUIRE(stroke() != nullptr);
		const auto& points = stroke()->points();
		REQUIRE(points.size() > 2);
		const size_t count = points.size();
		CHECK(std::abs(points.front().position - 2140.0) <= 1.0);
		CHECK(std::abs(points.back().position - 2180.0) <= 1.0);
		CHECK(points.front().value == Catch::Approx(0.75).margin(0.02));
		CHECK(points.back().value == Catch::Approx(0.25).margin(0.02));
		CHECK(stroke()->virginTerritory());
		const Json lane = f.box(".se-draw-stroke");
		CHECK(f.near(lane.at("x").get<double>(), area.at("x").get<double>()));
		CHECK(f.near(lane.at("width").get<double>(), area.at("width").get<double>()));
		CHECK(f.near(lane.at("y").get<double>(), area.at("y").get<double>() + (area.at("height").get<double>() / 2.0)));
		CHECK(f.near(lane.at("height").get<double>(), area.at("height").get<double>() / 2.0));
		const auto drawn = f.app.ui().screenshot(f.window, of(".se-display"));
		CHECK(ui::writePng(drawn, test::outputDirectory() / "sample-editor-draw-stroke.png"));
		CHECK(!test::compareImages(drawn, before, {}).equal);
		CHECK(f.app.call("job.list").at("jobs").size() == jobs);
		f.app.ui().release(f.window, to, ui::MouseButton::Left);
		REQUIRE(held.waitUntilHeld());
		REQUIRE(stroke() != nullptr);
		CHECK(stroke()->points().size() == count);
		if (outcome == "cancelled")
			f.app.call("job.cancel", {{"job", held.job()}});
		else if (outcome == "failed")
			f.app.call("project.set", {{"name", "Changed during drawing"}});
		CHECK(held.release());
		REQUIRE(f.app.waitUntil(
			[&]
			{
				return f.app.call("job.get", {{"job", held.job()}}).at("job").at("state") == outcome &&
					stroke() == nullptr;
			}));
	}
}

TEST_CASE("sample editor half axes and sliders follow waveform zoom and scroll", "[ui]")
{
	Fixture f;
	f.open();
	const double full = f.editor().scale();
	f.click(of("#se-level-menu"));
	f.click(of("#se-half-axis"));
	CHECK(f.elements(".se-half-axes .se-half-axis").size() == 2);
	const Json area = f.box(".se-display");
	CHECK(f.near(f.box(".se-half-axes .se-half-axis").at("y").get<double>(),
		area.at("y").get<double>() + (area.at("height").get<double>() * 0.25)));
	const auto slide = [&](const char* id, double fraction, bool vertical = false)
	{
		const Json box = f.box(id);
		const double x = box.at("x").get<double>() + (box.at("width").get<double>() * 0.5);
		const double y = box.at("y").get<double>() + (box.at("height").get<double>() * 0.5);
		f.drag({"", 0, ui::Point{static_cast<int>(x), static_cast<int>(y)}},
			{"", 0,
				ui::Point{static_cast<int>(x + (vertical ? 0 : box.at("width").get<double>() * fraction)),
					static_cast<int>(y + (vertical ? box.at("height").get<double>() * fraction : 0))}});
	};
	slide("#se-horizontal-zoom", 0.3);
	CHECK(f.editor().scale() < full);
	slide("#se-scroll", 0.3);
	CHECK(f.editor().start() > 0);
	const auto value = [&](const char* id)
	{ return std::stod(f.elements(id).at(0).at("attributes").at("value").get<std::string>()); };
	CHECK(value("#se-scroll") > 0);
	slide("#se-vertical-zoom", 0.15, true);
	CHECK(value("#se-vertical-zoom") < 0);
	CHECK(f.near(f.box(".se-half-axes .se-half-axis").at("y").get<double>(),
		area.at("y").get<double>() + (area.at("height").get<double>() * 0.25)));
	f.click(of("#se-level-menu"));
	f.click(of("#se-half-axis"));
	CHECK(f.elements(".se-half-axes .se-half-axis").empty());
	f.click(of("#se-zoom-menu"));
	f.click(of("[zoom=undo]"));
	CHECK(value("#se-vertical-zoom") == 0.0);
}

// Tempo matching and warping (#144, docs/features/warp.md): the Warp section, Free Warp's gestures, Flatten and
// the Audio menu's Realtime Processing.
TEST_CASE("the Warp section, Free Warp and Flatten warp the clip", "[ui]")
{
	Fixture f;
	f.open();
	const auto warp = [&f]
	{
		const Json project = f.app.call("project.get");
		Json found = Json::object();
		for (const Json& each : project.at("clips"))
			if (each.at("id") == f.clip)
				found = each.at("warp");
		return found;
	};
	f.click(of("#se-musical"));
	REQUIRE(f.app.waitUntil([&] { return warp().at("musical") == true && f.has("#se-musical", "checked"); }));
	CHECK(warp().at("tempo") == 120.0);
	// The Audio Tempo field shows the clip's tempo and sets it.
	const auto tempoShown = [&f]
	{
		const std::string shown = f.elements("#se-audio-tempo").at(0).at("attributes").value("value", "");
		return shown.empty() ? 0.0 : std::stod(shown);
	};
	REQUIRE(f.app.waitUntil([&] { return tempoShown() == 120.0; }));
	f.app.ui().click(f.window, of("#se-audio-tempo"), ui::MouseButton::Left, 2, {});
	f.app.ui().key(f.window, "Ctrl+A");
	f.app.ui().text(f.window, "90");
	f.app.ui().key(f.window, "Enter");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return warp().at("tempo") == 90.0; }));
	f.app.call("clip.setWarp", {{"clip", f.clip}, {"tempo", 100.0}});
	REQUIRE(f.app.waitUntil([&] { return tempoShown() == 100.0; }));
	// Auto Adjust over the event without a selection: the event is one bar of one quarter at 720 BPM.
	f.app.call("clip.setWarp", {{"clip", f.clip}, {"beatsPerBar", 1}, {"tempo", 720.0}});
	f.app.call("clip.setHitpoints",
		{{"clip", f.clip}, {"hitpoints", {{{"position", 3000}, {"peak", -6.0}, {"intensity", 1.0}}}}});
	f.click(of("#se-auto-adjust"));
	REQUIRE(f.app.waitUntil([&] { return warp().at("gridStart") == 1000; }));
	CHECK(f.lastParameters("clip.autoAdjust") ==
		Json{{"clip", f.clip}, {"event", f.event}, {"start", 1000}, {"end", 5000}});
	CHECK(f.app.call("project.get").at("audioEvents").at(0).at("snapPoint") == 1000);

	// Free Warp: a drag inserts a marker and moves it; a modifier and a click removes it; Reset removes them all.
	f.click(of("#se-free-warp"));
	REQUIRE(f.has("#se-free-warp", "checked"));
	REQUIRE(f.has(".sample-editor", "free-warp"));
	CHECK(f.pointer(f.at(3000)) == "tool-timewarp"); // a clock with arrows (p. 655)
	f.drag(f.at(3000), f.at(3400));
	REQUIRE(f.app.waitUntil([&] { return warp().at("markers").size() == 1; }));
	const Json marker = warp().at("markers").at(0);
	CHECK(f.near(marker.at("position").get<double>(), 3000, 2 * f.editor().scale()));
	CHECK(f.near(marker.at("target").get<double>(), 3400, 2 * f.editor().scale()));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-warp-marker").size() == 1; }));
	CHECK(f.near(
		f.box(".se-warp-marker").at("x").get<double>() + (3 * f.dpRatio()), f.x(marker.at("target").get<double>()), 2));
	const auto target = marker.at("target").get<double>();
	f.drag(f.at(target), f.at(target + 200));
	REQUIRE(f.app.waitUntil([&] { return warp().at("markers").at(0).at("target").get<double>() > target + 100; }));
	const double moved = warp().at("markers").at(0).at("target").get<double>();
	REQUIRE(f.app.waitUntil(
		[&] { return f.near(f.box(".se-warp-marker").at("x").get<double>() + (3 * f.dpRatio()), f.x(moved), 2); }));
	// Over a marker, any modifier key turns the pointer into an eraser (pp. 654, 656).
	CHECK(f.pointer(f.at(moved + 1000)) == "tool-timewarp");
	f.app.ui().move(f.window, f.at(moved), {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().windows().at("cursor") == "tool-erase");
	CHECK(f.pointer(f.at(moved + 1000)) == "tool-timewarp");
	f.click(f.at(moved), {"alt"});
	REQUIRE(f.app.waitUntil([&] { return warp().at("markers").empty(); }));
	f.drag(f.at(3000), f.at(3400));
	REQUIRE(f.app.waitUntil([&] { return warp().at("markers").size() == 1; }));
	f.click(of("#se-warp-reset"));
	REQUIRE(f.app.waitUntil([&] { return warp().at("markers").empty(); }));

	// Unstretch Audio in the Audio menu turns musical mode off.
	f.app.keys().run("audio.unstretch", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return warp().at("musical") == false && !f.has("#se-musical", "checked"); }));

	// Flatten makes the event play a new clip.
	f.click(of("#se-musical"));
	REQUIRE(f.app.waitUntil([&] { return warp().at("musical") == true; }));
	f.click(of("#se-flatten"));
	REQUIRE(f.app.waitUntil([&] { return f.lastParameters("event.flatten").is_object(); }));
	CHECK(f.lastParameters("event.flatten").at("events") == Json::array({f.event}));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("audioEvents").at(0).at("clip") != f.clip; }));
}

TEST_CASE("sample editor Draw edits a volume curve at coarse zoom in one undo step", "[ui]")
{
	Fixture f;
	f.open();
	f.tool("draw");
	REQUIRE(f.editor().scale() / f.dpRatio() > 1.0);
	const auto curve = [&] { return f.app.call("project.get").at("audioEvents")[0].at("volumeCurve"); };
	const auto point = [&](double frame, double fraction)
	{
		const Json area = f.box(".se-display");
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(f.x(frame))),
				static_cast<int>(
					std::lround(area.at("y").get<double>() + (area.at("height").get<double>() * (1 - fraction))))}};
	};
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.click(point(2200, 0.25));
	REQUIRE(f.app.waitUntil([&] { return curve().size() == 1; }));
	const Json first = curve();
	CHECK(std::abs(first[0].at("position").get<double>() - 2200) <= f.editor().scale());
	CHECK(first[0].at("volume").get<double>() == Catch::Approx(-6.0412).margin(0.2));
	Rml::ElementDocument* document = f.app.shell().find(f.window)->context().GetDocument(0);
	REQUIRE(document != nullptr);
	REQUIRE(f.app.waitUntil([&] { return document->QuerySelector(".se-volume-curve") != nullptr; }));
	const auto* line = dynamic_cast<ui::FadeLines*>(document->QuerySelector(".se-volume-curve"));
	REQUIRE(line != nullptr);
	REQUIRE(line->lanes().size() == 1);
	const auto waitForCurve = [&](const Json& expected)
	{
		REQUIRE(f.app.waitUntil(
			[&]
			{
				// The preview can already match; wait for the project read after its edit too.
				if (f.app.appUi().binding().waiting() != 0)
					return false;
				const auto& points = line->lanes()[0].volumes[0].points;
				return std::equal(points.begin(), points.end(), expected.begin(), expected.end(),
					[](const auto& point, const Json& value)
					{ return point.position == value.at("position").get<int64_t>(); });
			}));
	};
	waitForCurve(first);
	f.drag(point(first[0].at("position").get<double>(), 0.25), point(3200, 0.5));
	REQUIRE(f.app.waitUntil([&] { return curve().size() == 1 && curve() != first; }));
	const Json moved = curve();
	waitForCurve(moved);
	CHECK(std::abs(moved[0].at("position").get<double>() - 3200) <= 2 * f.editor().scale());
	CHECK(moved[0].at("volume").get<double>() == Catch::Approx(-0.0206).margin(0.2));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return curve() == first; }));
	waitForCurve(first);
	f.app.call("history.redo");
	REQUIRE(f.app.waitUntil([&] { return curve() == moved; }));
	waitForCurve(moved);
	f.app.ui().press(f.window, point(1800, 0.2), ui::MouseButton::Left, {"ctrl"});
	for (const auto& [frame, value] : std::vector<std::pair<double, double>>{{2400, 0.3}, {2800, 0.4}, {3800, 0.6}})
		f.app.ui().move(f.window, point(frame, value), {"ctrl"});
	f.app.ui().release(f.window, point(3800, 0.6), ui::MouseButton::Left, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return curve().size() >= 4; }));
	CHECK(f.app.call("history.get").at("steps").size() == steps + 3);
	for (const Json& item : curve())
	{
		CHECK(item.at("position").get<int64_t>() >= 1000);
		CHECK(item.at("position").get<int64_t>() <= 5000);
	}
	const Json drawn = curve();
	waitForCurve(drawn);
	const size_t drawnSteps = f.app.call("history.get").at("steps").size();
	f.click(point(drawn[0].at("position").get<double>(), 0.2));
	CHECK(curve() == drawn);
	CHECK(f.app.call("history.get").at("steps").size() == drawnSteps);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return curve() == moved; }));
	waitForCurve(moved);
	f.app.call("history.redo");
	REQUIRE(f.app.waitUntil([&] { return curve() == drawn; }));
	waitForCurve(drawn);
	CHECK(f.app.call("job.list").at("jobs").empty());
	CHECK(f.app.call("project.get").at("media").size() == 1);
	// The rest of the clip is visible, but cannot add points outside the edited event.
	f.click(point(7500, 0.5));
	CHECK(curve() == drawn);
	// A curve replaced by another client during a stroke cancels that gesture.
	f.app.ui().press(f.window, point(2000, 0.3), ui::MouseButton::Left, {"meta"});
	const Json external = Json::array({{{"position", 2600}, {"volume", -12.0}, {"curve", 0.5}}});
	f.app.call("audioEvent.setVolumeCurve", {{"event", f.event}, {"points", external}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return line->lanes()[0].volumes[0].points.size() == 1 &&
				line->lanes()[0].volumes[0].points[0].position == 2600;
		}));
	f.app.ui().release(f.window, point(4000, 0.8), ui::MouseButton::Left, {"meta"});
	CHECK(curve() == external);
}

TEST_CASE("a right click in the sample editor's display opens the toolbox, by the setting and modifiers", "[ui]")
{
	Fixture f;
	f.open();
	const auto toolbox = [&f] { return f.elements("#se-toolbox").at(0).at("visible").get<bool>(); };
	const auto rightClick = [&f](const ui::Target& target, const std::vector<std::string>& modifiers)
	{
		f.app.ui().click(f.window, target, ui::MouseButton::Right, 1, modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
	};

	// Off, as by default: plain right click opens nothing; with a modifier the toolbox opens at the mouse, the current
	// tool checked.
	rightClick(f.at(3000), {});
	CHECK(!toolbox());
	rightClick(f.at(3000), {"shift"});
	REQUIRE(toolbox());
	CHECK(f.elements("#se-toolbox > menuitem").size() == 5);
	CHECK(f.elements("#se-toolbox > menuitem[checked]").at(0).at("attributes").at("se-tool") == "range");
	f.click(of("#se-toolbox > menuitem[se-tool=draw]"));
	CHECK(f.editor().tool() == ui::SampleTool::Draw);
	CHECK(f.has(".se-tool[se-tool=draw]", "checked"));
	CHECK(!toolbox());

	// On: a right click without a modifier opens it; with one it opens nothing. A click on a tool chooses it and
	// closes the toolbox without changing the selection.
	f.selection(2000, 3000);
	f.app.call("settings.set", {{"key", "ui.toolboxOnRightClick"}, {"value", true}});
	REQUIRE(f.app.waitUntil(
		[&f] { return !f.elements(".se-display").at(0).at("attributes").value("contextmenu", "").empty(); }));
	rightClick(f.at(3000), {});
	REQUIRE(toolbox());
	CHECK(f.elements("#se-toolbox > menuitem[se-tool=draw][checked]").size() == 1);
	f.click(of("#se-toolbox > menuitem[se-tool=zoom]"));
	CHECK(f.editor().tool() == ui::SampleTool::Zoom);
	CHECK(f.has(".se-tool[se-tool=zoom]", "checked"));
	CHECK(!toolbox());
	CHECK(f.view().at("selectionStart") == 2000);
	CHECK(f.view().at("selectionEnd") == 3000);
	rightClick(f.at(3000), {"ctrl"});
	CHECK(!toolbox());
	f.app.call("settings.set", {{"key", "ui.toolboxOnRightClick"}, {"value", false}});
}

namespace
{
	// The 10 ms grid of the seconds ruler: 480 project samples. The fixture's clip starts at project sample 47000, so
	// its lines are at clip frames 40, 520, ..., 9160: twenty of them.
	void tenMilliseconds(Fixture& f)
	{
		f.app.call("snap.set", {{"format", "seconds"}, {"grid", "10ms"}, {"type", "grid"}});
	}

	int64_t gridFrame(int index)
	{
		return 40 + (480 * index);
	}
}

TEST_CASE("the sample editor draws the project's grid, shows and hides it and chooses its grid type", "[ui]")
{
	Fixture f;
	f.open();
	// The default grid is bars: a bar is two seconds at 120 bpm, which the clip's 0.2 seconds don't reach.
	CHECK(f.elements(".se-grid-line").empty());
	tenMilliseconds(f);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-grid-line").size() == 20; }));
	// Each line is at its clip frame in the display (p. 630).
	const Json lines = f.elements(".se-grid-line");
	for (const int index : {0, 7, 19})
		CHECK(f.near(lines.at(static_cast<size_t>(index)).at("box").at("x").get<double>(),
			f.x(static_cast<double>(gridFrame(index))), 2.0));
	CHECK(f.text("#se-grid-type") == "10ms");
	// Show/Hide Grid.
	f.click(of("#se-show-grid"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-grid-line").empty(); }));
	CHECK(!f.has("#se-show-grid", "checked"));
	f.click(of("#se-show-grid"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-grid-line").size() == 20; }));
	// The Grid Type menu lists the ruler format's grid types and changes the project's grid.
	f.click(of("#se-grid-type"));
	CHECK(f.elements("#se-grid-type-menu menuitem").size() == 4);
	f.click(of("#se-grid-type-menu [grid-type=\"1ms\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("snap.get").at("grid") == "1ms"; }));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-grid-type") == "1ms"; }));
	// 1 ms lines are closer than 4 dp at this zoom, so none show.
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-grid-line").empty(); }));
	// Snap On/Off is the project's snap setting.
	f.click(of("#se-snap"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("snap.get").at("on") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has("#se-snap", "checked"); }));
	f.click(of("#se-snap"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("snap.get").at("on") == false && !f.has("#se-snap", "checked"); }));
}

TEST_CASE("with Snap On the sample editor's range, region edges and snap point land on the grid", "[ui]")
{
	Fixture f;
	f.app.call("clip.addRegion", {{"clip", f.clip}, {"start", 2000}, {"end", 4000}});
	f.open();
	tenMilliseconds(f);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-grid-line").size() == 20; }));
	// Snap off: positions go where the mouse is.
	f.drag(f.at(2000), f.at(3000));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionEnd").get<int64_t>() > 0; }));
	CHECK(std::abs(f.view().at("selectionStart").get<int64_t>() - 2000) <= 20);
	CHECK(std::abs(f.view().at("selectionEnd").get<int64_t>() - 3000) <= 20);
	// Snap on: the range's edges go to the nearest lines, 1960 and 2920.
	f.click(of("#se-snap"));
	REQUIRE(f.app.waitUntil([&] { return f.has("#se-snap", "checked"); }));
	f.drag(f.at(2000), f.at(3000));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionStart") == gridFrame(4); }));
	CHECK(f.view().at("selectionEnd") == gridFrame(6));
	// Shift and a click moves the nearer end of the range, here the end, to the line nearest to the mouse: 3400, not
	// 3200. The editor takes the nearer end from the range it shows, which follows the engine's a step later.
	REQUIRE(f.app.waitUntil([&] { return f.text(".se-info [field=selectionStart]") == std::to_string(gridFrame(4)); }));
	f.click(f.at(3200), {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionEnd") == gridFrame(7); }));
	CHECK(f.view().at("selectionStart") == gridFrame(4));
	f.drag(f.at(2000), f.at(3000));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionEnd") == gridFrame(6); }));
	// A click without a drag still selects nothing.
	f.click(f.at(3000));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionEnd") == 0; }));
	// With Snap to Zero Crossing, the edges that the grid put on 1960 and 2920 go on to the zero crossings.
	f.click(of("#se-zero-crossing"));
	REQUIRE(f.app.waitUntil([&] { return f.has("#se-zero-crossing", "checked"); }));
	f.drag(f.at(2000), f.at(3000));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionStart") == 2000; }));
	CHECK(f.view().at("selectionEnd") == 2900);
	// A region's edges, dragged by their handles.
	f.click(of(f.row(0)));
	for (const std::string edge : {"start", "end"})
	{
		f.drag(of(".se-region-handle[edge=" + edge + "]"), f.at(edge == "start" ? 2500 : 4500));
		const int64_t expected = edge == "start" ? gridFrame(5) : gridFrame(9);
		REQUIRE(f.app.waitUntil([&] { return f.regions().at(0).at(edge) == expected; }));
	}
	// The snap point: a press on its handle without a drag leaves it where it is.
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.click(of(".se-snap-point"));
	CHECK(f.app.call("history.get").at("steps").size() == steps);
	CHECK(f.app.call("project.get").at("audioEvents").at(0).at("snapPoint").is_null());
	f.drag(of(".se-snap-point"), f.at(3000));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json point = f.app.call("project.get").at("audioEvents").at(0).at("snapPoint");
			return !point.is_null() && point.get<int64_t>() == gridFrame(6);
		}));
}

TEST_CASE("the sample editor's Use Quantize grid follows the project's quantize settings", "[ui]")
{
	Fixture f;
	f.open();
	f.app.call("quantize.set", {{"settings", {{"grid", "1/16"}}}});
	f.app.call("snap.set", {{"format", "barsBeats"}, {"grid", "quantize"}, {"type", "grid"}});
	// A sixteenth is 6000 samples at 120 bpm: lines at project samples 48000 and 54000, clip frames 1000 and 7000.
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-grid-line").size() == 2; }));
	// quantize.set makes no undo step, so the grid comes with quantize.changed: a 64th is 1500 samples, six lines.
	f.app.call("quantize.set", {{"settings", {{"grid", "1/64"}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-grid-line").size() == 6; }));
	CHECK(f.near(f.elements(".se-grid-line").at(1).at("box").at("x").get<double>(), f.x(2500), 2.0));
}

TEST_CASE("the sample editor's grid and snapping follow the event's clip-to-project mapping", "[ui]")
{
	Fixture f(24000); // A clip frame spans two project samples: the grid has twice the lines of the file's rate.
	f.open();
	REQUIRE(f.view().at("ratio") == 2.0);
	tenMilliseconds(f);
	// 480 project samples are 240 frames; the clip starts at project sample 46000, so lines at frames 40, 280, ...
	REQUIRE(f.app.waitUntil([&] { return f.elements(".se-grid-line").size() == 40; }));
	CHECK(f.near(f.elements(".se-grid-line").at(3).at("box").at("x").get<double>(), f.x(40 + (240 * 3)), 2.0));
	f.click(of("#se-snap"));
	REQUIRE(f.app.waitUntil([&] { return f.has("#se-snap", "checked"); }));
	f.drag(f.at(2000), f.at(3000));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selectionStart") == 40 + (240 * 8); }));
	CHECK(f.view().at("selectionEnd") == 40 + (240 * 12));
}

TEST_CASE("the sample editor shows the project cursor and Auto-Scroll follows it while playing", "[ui]")
{
	Fixture f(24000); // a project sample spans half a clip frame: the mapping's offset and ratio count
	f.app.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
	f.app.call("audio.stop");                            // which plays only what the test renders
	const int64_t clipStart = g_second - 2000;
	f.app.call("transport.locate", {{"position", clipStart + 4000}});
	f.open();
	const auto cursorAt = [&](double frame)
	{
		const Json overview = f.box(".se-overview");
		return !f.has(".se-cursor", "off") && Fixture::near(f.box(".se-cursor").at("x").get<double>(), f.x(frame)) &&
			Fixture::near(f.box(".se-overview-cursor").at("x").get<double>(),
				overview.at("x").get<double>() + (overview.at("width").get<double>() * frame / g_frames), 2.5);
	};
	REQUIRE(f.app.waitUntil([&] { return cursorAt(2000); }));
	// Outside the clip it doesn't show.
	f.app.call("transport.locate", {{"position", 0}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".se-cursor", "off") && f.has(".se-overview-cursor", "off"); }));

	f.tool("zoom");
	f.click(f.at(1000));
	f.click(f.at(1000));
	const double start = f.editor().start();
	const double visible = f.box(".se-display").at("width").get<double>() / f.dpRatio() * f.editor().scale();
	REQUIRE(start + visible < 4000);
	const auto play = [&](int64_t frame)
	{
		const auto position = f.app.call("transport.get").at("position").get<int64_t>();
		f.app.call("audio.render", {{"frames", clipStart + (2 * frame) - position}});
	};
	f.app.call("transport.locate", {{"position", clipStart + 1000}});
	f.app.call("transport.play");
	play(1500);
	REQUIRE(f.app.waitUntil([&] { return cursorAt(1500); }));
	{
		// A new place of the cursors every frame, so without a layout of the window (#3177).
		const test::LayoutProbe probe(f.app.shell().find(f.window)->context(), ".se-cursor");
		REQUIRE(cursorAt(1500));
		CHECK(test::LayoutProbe::take() > 0);
		for (int64_t frame = 1550; frame <= 1900; frame += 50)
		{
			play(frame);
			REQUIRE(f.app.waitUntil([&] { return cursorAt(static_cast<double>(frame)); }));
		}
		CHECK(test::LayoutProbe::take() == 0);
	}
	// Without Auto-Scroll the view stays when the cursor leaves it.
	play(4000);
	REQUIRE(f.app.waitUntil([&] { return cursorAt(4000); }));
	CHECK(f.editor().start() == start);
	// With it, the cursor goes on at the left edge, also when it is on already as it leaves on the right.
	f.click(of("#se-auto-scroll"));
	CHECK(f.has("#se-auto-scroll", "checked"));
	CHECK(f.editor().start() == Catch::Approx(4000).margin(1));
	const auto next = static_cast<int64_t>(4000 + visible + 100);
	play(next);
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.editor().start() - static_cast<double>(next)) <= 1.0; }));
	CHECK(cursorAt(static_cast<double>(next)));
	// Near the clip's end the last stretch stays.
	play(g_frames - 100);
	REQUIRE(f.app.waitUntil([&] { return cursorAt(g_frames - 100); }));
	CHECK(f.editor().start() == Catch::Approx(g_frames - visible).margin(1));
	// Stopped, a locate moves the cursor and not the view.
	f.app.call("transport.stop");
	const double last = f.editor().start();
	f.app.call("transport.locate", {{"position", clipStart + 2000}});
	REQUIRE(f.app.waitUntil([&] { return cursorAt(1000); }));
	CHECK(f.editor().start() == last);
}

TEST_CASE("the sample editor's Audition plays the selection or the event, once or looped, at its volume", "[ui]")
{
	Fixture f;
	const Json media = f.app.call("project.get").at("clips").at(0).at("media");
	const Json otherClip = f.app.call("clip.add", {{"media", media}}).at("clip").at("id");
	const Json otherEvent =
		f.app.call("audioEvent.add", {{"track", f.track}, {"clip", otherClip}, {"position", 3 * g_second}})
			.at("event")
			.at("id");
	f.open();
	const Json project = f.app.call("project.get");
	f.app.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
	f.app.call("audio.stop");                            // which plays only what the test renders
	const Json transport = f.app.call("transport.get");
	const auto on = [&](bool checked)
	{ return f.app.waitUntil([&] { return f.has("#se-audition", "checked") == checked; }); };
	// The event without a selection, once.
	f.click(of("#se-audition"));
	REQUIRE(on(true));
	CHECK(f.lastParameters("audition.start") == Json{{"clip", f.clip}, {"position", 1000}, {"end", 5000}});
	f.app.call("audio.render", {{"frames", 4096}});
	REQUIRE(on(false));
	// A loop that the engine refuses as too short says so.
	f.selection(2000, 2100);
	f.click(of("#se-audition-loop"));
	CHECK(f.has("#se-audition-loop", "checked"));
	f.click(of("#se-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.text("#se-process-message").find("a loop must be at least") == 0; }));
	CHECK(!f.has("#se-audition", "checked"));
	// The selection, looped until the next click, at the volume.
	f.selection(2000, 3000);
	const Json slider = f.box("#se-audition-volume");
	const auto along = [&](double fraction)
	{
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(slider.at("x").get<double>() + (slider.at("width").get<double>() * fraction)),
				static_cast<int>(slider.at("y").get<double>() + (slider.at("height").get<double>() / 2))}};
	};
	f.drag(along(0.8), along(0.4));
	f.click(of("#se-audition"));
	REQUIRE(on(true));
	CHECK(f.text("#se-process-message").empty());
	Json looped = f.lastParameters("audition.start");
	CHECK(looped.at("level").get<double>() < 1.0);
	CHECK(looped.at("level").get<double>() >= 0.01);
	looped.erase("level");
	CHECK(looped == Json{{"clip", f.clip}, {"position", 2000}, {"end", 3000}, {"loop", true}});
	f.app.call("audio.render", {{"frames", 8192}});
	CHECK(f.app.call("audition.update").at("mode") == "play");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.has("#se-audition", "checked"));
	f.click(of("#se-audition"));
	REQUIRE(on(false));
	CHECK(f.app.call("audition.update").at("mode") == "off");
	f.click(of("#se-audition-loop"));
	CHECK(!f.has("#se-audition-loop", "checked"));

	// Another client's audition of the clip shows, with its loop, and that of another subject doesn't.
	f.app.call("audition.start", {{"clip", f.clip}, {"position", 0}, {"end", 4000}, {"loop", true}});
	REQUIRE(on(true));
	CHECK(f.has("#se-audition-loop", "checked"));
	f.app.call("audition.start", {{"track", f.track}, {"position", 0}});
	REQUIRE(on(false));
	f.app.call("audition.start", {{"clip", f.clip}, {"position", 0}});
	REQUIRE(on(true));
	f.app.call("audition.stop");
	REQUIRE(on(false));

	// Showing another clip ends what it auditions, here a loop.
	f.app.call("audition.start", {{"clip", f.clip}, {"position", 0}, {"end", 4000}, {"loop", true}});
	REQUIRE(on(true));
	f.app.call("sampleEditor.open", {{"event", otherEvent}});
	REQUIRE(on(false));
	CHECK(f.view().at("clip") == otherClip);
	REQUIRE(f.app.waitUntil([&] { return f.app.call("audition.update").at("mode") == "off"; }));

	// Closing the editor ends what it auditions.
	f.click(of("#se-audition"));
	REQUIRE(on(true));
	f.app.call("sampleEditor.close");
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().sampleEditorWindow() == nullptr; }));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("audition.update").at("mode") == "off"; }));
	CHECK(f.app.call("project.get") == project);
	const Json after = f.app.call("transport.get");
	for (const char* kept : {"position", "left", "right", "cycle", "playing"})
		CHECK(after.at(kept) == transport.at(kept));
}

TEST_CASE("the wheel scrolls the sample editor and with Ctrl zooms it around the mouse", "[ui]")
{
	Fixture f;
	f.open();
	const double full = f.editor().scale();
	const auto wheel = [&](const ui::Target& target, float dx, float dy, const std::vector<std::string>& modifiers)
	{
		f.app.ui().wheel(f.window, target, dx, dy, modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto ruler = [&](double frame)
	{
		const Json box = f.box(".se-ruler");
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(f.x(frame))),
				static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2)))}};
	};
	// Ctrl (Cmd) and the wheel zoom by 1.25 per line, up in, and the frame under the mouse stays there.
	for (const bool overRuler : {false, true})
	{
		const double before = f.editor().scale();
		const double x = f.x(3000);
		wheel(overRuler ? ruler(3000) : f.at(3000), 0.0F, -3.0F, {"ctrl"});
		CHECK(f.editor().scale() == Catch::Approx(before * std::pow(1.25, -3.0)));
		CHECK(f.near(f.x(3000), x));
	}
	// The wheel alone scrolls a tenth of what shows per line, down to the right, as Shift and the wheel and a wheel
	// turned across do.
	const double scale = f.editor().scale();
	const double visible = f.box(".se-display").at("width").get<double>() / f.dpRatio() * scale;
	const double start = f.editor().start();
	wheel(f.at(3000), 0.0F, 1.0F, {});
	CHECK(f.editor().start() == Catch::Approx(start + (visible * 0.1)));
	wheel(ruler(3000), 0.0F, 1.0F, {"shift"});
	CHECK(f.editor().start() == Catch::Approx(start + (visible * 0.2)));
	// A swipe on a trackpad is never quite level: its larger part counts.
	wheel(f.at(3000), -2.0F, 0.2F, {});
	CHECK(f.editor().start() == Catch::Approx(start));
	CHECK(f.editor().scale() == scale);
	// Not past the clip's ends, nor out further than the whole clip.
	wheel(f.at(3000), 0.0F, -100.0F, {});
	CHECK(f.editor().start() == 0.0);
	wheel(f.at(500), 0.0F, 100.0F, {});
	CHECK(f.editor().start() == Catch::Approx(g_frames - visible));
	// Undo Zoom goes back over the zoom, not the scrolling; over the overview the wheel does nothing.
	wheel(of(".se-overview"), 0.0F, 1.0F, {"ctrl"});
	CHECK(f.editor().scale() == scale);
	f.app.keys().run("zoom.undo", Json::object(), *f.app.shell().find(f.window), nullptr);
	CHECK(f.editor().scale() == Catch::Approx(full * std::pow(1.25, -3.0)));
	wheel(f.at(3000), 0.0F, 100.0F, {"ctrl"});
	CHECK(f.editor().scale() == Catch::Approx(full));
	CHECK(f.editor().start() == 0.0);
}

TEST_CASE("the zoom keys act on the sample editor in its window and on the project window in its own", "[ui]")
{
	Fixture f;
	f.open();
	f.app.call("transport.locate", {{"position", g_second + 1000}}); // clip frame 2000
	const double full = f.editor().scale();
	const double project = f.display.view().scale;
	f.app.ui().key(f.window, "H");
	REQUIRE(f.app.waitUntil([&] { return f.editor().scale() == Catch::Approx(full / 2.0); }));
	const Json display = f.box(".se-display");
	CHECK(f.near(f.x(2000), display.at("x").get<double>() + (display.at("width").get<double>() / 2.0)));
	f.app.ui().key(f.window, "H");
	REQUIRE(f.app.waitUntil([&] { return f.editor().scale() == Catch::Approx(full / 4.0); }));
	f.app.ui().key(f.window, "G");
	REQUIRE(f.app.waitUntil([&] { return f.editor().scale() == Catch::Approx(full / 2.0); }));
	f.app.ui().key(f.window, "Shift+F");
	REQUIRE(f.app.waitUntil([&] { return f.editor().scale() == Catch::Approx(full); }));
	CHECK(f.editor().start() == 0.0);
	CHECK(f.display.view().scale == project);

	f.app.ui().key(f.app.main().id(), "H");
	REQUIRE(f.app.waitUntil([&] { return f.display.view().scale == Catch::Approx(project / 2.0); }));
	f.app.ui().key(f.app.main().id(), "G");
	REQUIRE(f.app.waitUntil([&] { return f.display.view().scale == Catch::Approx(project); }));
	f.app.ui().key(f.app.main().id(), "Shift+F");
	REQUIRE(f.app.waitUntil([&] { return f.display.view().scale != Catch::Approx(project); }));
	CHECK(f.app.waitUntil([&] { return f.app.appUi().binding().waiting() == 0; }));
	CHECK(f.editor().scale() == Catch::Approx(full));
}

TEST_CASE("the sample editor's toolbar, info line, sections and menus take their text from the string table", "[ui]")
{
	Fixture f(48000, 1, true);
	const auto pseudo = [](const char* text) { return ui::pseudoLocalize(text); };
	f.open();

	// The toolbar: the tools, the snap, grid and zoom controls, the layout buttons and the sections' own.
	f.audit(".sample-editor-toolbar");
	CHECK(f.text(".se-tool[se-tool=range]") == pseudo("Range Selection"));
	CHECK(f.text(".se-tool[se-tool=scrub]") == pseudo("Scrub"));
	CHECK(f.text(".se-layout[layout=info]") == pseudo("Info Line"));
	CHECK(f.text(".se-layout[layout=overview]") == pseudo("Overview"));
	CHECK(f.text("#se-zero-crossing") == pseudo("Snap to Zero Crossing"));
	CHECK(f.text("#se-show-grid") == pseudo("Grid"));
	// The button shows the project's grid type from the table, and the menu behind it lists them from it.
	CHECK(f.text("#se-grid-type") == pseudo("Bar"));

	// The info line: its labels and every field's value.
	f.audit(".se-info");
	// The fields' labels, in the order the line shows them: Format, Length, the three selection fields and Zoom.
	const Json labels = f.elements(".se-info .info-label");
	REQUIRE(labels.size() == 6);
	CHECK(labels.at(2).value("text", "") == pseudo("Selection Start"));
	CHECK(labels.at(5).value("text", "") == pseudo("Zoom"));
	// The fields' readouts are the engine's data, with its units.
	CHECK(f.text(".se-info [field=format]").find(" Hz, ") != std::string::npos);

	// Every section of the inspector, from the Range section to the Pitch one, with the options of Convert
	// Hitpoints to MIDI Notes.
	f.audit(".se-inspector");
	CHECK(f.text("#se-add-region") == pseudo("Add Region"));

	// The regions list: the toolbar and a region's row, whose name stays as the user typed it.
	f.app.call("clip.addRegion", {{"clip", f.clip}, {"name", "Excerpt"}, {"start", 2000}, {"end", 3500}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements(".se-region").empty(); }));
	f.audit(".se-regions");
	CHECK(f.text(".se-region-name") == "Excerpt");

	// The menus: what the editor opens them for.
	for (const char* menu :
		{"#se-process-menu", "#se-processes-menu", "#se-level-units", "#se-zoom-actions", "#se-beats-menu",
			"#se-pitch-snap-menu", "#se-pitch-reset-menu", "#se-scale-root-menu", "#se-scale-type-menu",
			"#se-scale-chord-mode-menu", "#se-scale-suggestions-menu", "#se-grid-type-menu", "#se-toolbox"})
		f.audit(menu);
	CHECK(f.text("#se-process-menu [process=cut]") == pseudo("Cut"));
	CHECK(f.text("#se-processes-menu [command='audio.processNormalize']") == pseudo("Normalize"));
	CHECK(f.text("#se-level-units [level-unit=db]") == pseudo("dB"));
	CHECK(f.text("#se-zoom-actions [zoom=inVertical]") == pseudo("Zoom In Vertically"));
	CHECK(f.text("#se-beats-menu [beats='1/16T']") == pseudo("1/16 Triplet"));
	CHECK(f.text("#se-pitch-snap-menu [pitch-snap=relative]") == pseudo("Relative"));
}
