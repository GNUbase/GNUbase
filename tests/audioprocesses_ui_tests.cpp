// SPDX-License-Identifier: GPL-3.0-or-later
// Audio > Processes, Remove Processing and Make Processing Permanent (#2867, docs/features/offline-processing.md) in
// the app's UI, driven with ui::Automation as MCP's UI tools drive them. tests/offlineprocessing_tests.cpp checks the
// commands themselves.
#include "testutils/heldjob.h"
#include "ui/audioparteditor.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"
#include "ui/sampleeditor.h"
#include "uiapp.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int g_frames = 9600;

	// A rising ramp from 0 to 0.48, the second channel at half its level.
	float rampAt(int frame, int channel = 0)
	{
		return static_cast<float>(frame) / 20000.0F / static_cast<float>(channel + 1);
	}

	struct Fixture
	{
		explicit Fixture(int channels = 1) : display(app.appUi().showProject())
		{
			track =
				app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
			clip = addClip("take", channels);
			event = addEvent(clip, 0, 1000, 4000);
		}

		uint64_t addClip(const std::string& name, int channels = 1)
		{
			test::Audio ramp;
			ramp.channels = channels;
			for (int frame = 0; frame < g_frames; ++frame)
				for (int channel = 0; channel < channels; ++channel)
					ramp.samples.push_back(rampAt(frame, channel));
			const std::filesystem::path file = dir.path() / (name + ".wav");
			test::writeWav(file, ramp);
			const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media");
			return app.call("clip.add", {{"media", media.at("id")}, {"name", name}})
				.at("clip")
				.at("id")
				.get<uint64_t>();
		}

		uint64_t addEvent(uint64_t of, int64_t position, int64_t offset, int64_t length)
		{
			const auto id =
				app.call("audioEvent.add",
					   {{"track", track}, {"clip", of}, {"position", position}, {"offset", offset}, {"length", length}})
					.at("event")
					.at("id")
					.get<uint64_t>();
			REQUIRE(app.waitUntil([&] { return display.audioEventSpans().count(id) != 0; }));
			return id;
		}

		Json clipJson(uint64_t id)
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("clips"))
				if (each.at("id") == id)
					return each;
			FAIL("no clip " << id);
		}

		size_t processes(uint64_t id) { return clipJson(id).at("processes").size(); }

		// The audio a clip plays now.
		test::Audio played(uint64_t id)
		{
			const Json media = clipJson(id).at("media");
			const Json project = app.call("project.get");
			for (const Json& each : project.at("media"))
				if (each.at("id") == media)
					return test::readWav(each.at("path").get<std::string>());
			FAIL("no media");
		}

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		std::string text(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.empty() ? std::string() : found.at(0).value("text", std::string());
		}

		bool enabled(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && !found.at(0).at("attributes").contains("disabled");
		}

		void click(const std::string& selector)
		{
			INFO(selector);
			app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Waits for the question about a shared clip and answers it: new-version, continue or cancel.
		void answer(const std::string& button)
		{
			REQUIRE(app.waitUntil([&] { return !elements("#audio-process.asking").empty(); }));
			CHECK(elements("#audio-process-question").at(0).at("visible") == true);
			CHECK(elements("#audio-process-ok").at(0).at("visible") == false);
			click("#audio-process-" + button);
		}

		// The clip an audio event plays.
		uint64_t clipOf(uint64_t id)
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("audioEvents"))
				if (each.at("id") == id)
					return each.at("clip").get<uint64_t>();
			FAIL("no event " << id);
		}

		void waitClosed()
		{
			REQUIRE(app.waitUntil(
				[&]
				{
					INFO(text("#audio-process-message"));
					return elements("#audio-process").empty();
				}));
		}

		// The Audio menu's command, from its Processes submenu if it is a process there.
		void menu(const std::string& command)
		{
			const std::string item = "#audio-menu menuitem[command='" + command + "']";
			REQUIRE(app.waitUntil([&] { return enabled(item); }));
			click("#menu-bar button[menu=audio-menu]");
			if (command.find("audio.process") == 0)
				app.ui().move(window, {"#audio-processes-submenu", 0, std::nullopt});
			REQUIRE(app.waitUntil([&] { return elements(item).at(0).at("visible") == true; }));
			click(item);
		}

		bool canRun(const std::string& command, Rml::Element* zone = nullptr)
		{
			return app.keys().canRun(command, app.main(), zone);
		}

		void run(const std::string& command)
		{
			INFO(command);
			REQUIRE(app.waitUntil([&] { return canRun(command); }));
			app.keys().run(command, Json::object(), app.main(), nullptr);
		}

		size_t undoSteps() { return app.call("history.get").at("steps").size(); }

		test::TempDir dir;
		test::UiApp app{{1000, 680}};
		ui::EventDisplay& display;
		std::optional<ui::WindowId> window; // where the elements are looked up, by default the main window
		uint64_t track = 0;
		uint64_t clip = 0;
		uint64_t event = 0;
	};

	// Whether the clip plays its ramp reversed from start to end and as it was elsewhere.
	void checkReversed(const test::Audio& audio, int start, int end)
	{
		REQUIRE(audio.frames() == g_frames);
		int wrong = 0;
		for (int frame = 0; frame < g_frames; ++frame)
		{
			const float expected = rampAt(frame >= start && frame < end ? start + end - 1 - frame : frame);
			if (audio.samples[static_cast<size_t>(frame)] != Approx(expected).margin(1e-6))
				++wrong;
		}
		CHECK(wrong == 0);
	}
}

TEST_CASE(
	"Audio > Processes changes only the part of the clip that the selected event plays, and undo restores it", "[ui]")
{
	Fixture f;
	const Json original = f.clipJson(f.clip);
	f.display.select({f.event});

	f.menu("audio.processReverse"); // no settings: it runs at once
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 1; }));
	f.waitClosed();
	checkReversed(f.played(f.clip), 1000, 5000);
	f.app.call("history.undo");
	CHECK(f.clipJson(f.clip) == original);

	f.menu("audio.processNormalize");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#audio-process-peak").empty(); }));
	CHECK(f.enabled("#audio-process-peak"));
	CHECK(!f.enabled("#audio-process-loudness"));
	CHECK(f.processes(f.clip) == 0);
	f.click("#audio-process-ok");
	f.waitClosed();
	REQUIRE(f.processes(f.clip) == 1);
	const test::Audio normalized = f.played(f.clip);
	CHECK(normalized.samples[4999] == Approx(1.0F).margin(1e-5));
	CHECK(normalized.samples[999] == Approx(rampAt(999)).margin(1e-6));
	CHECK(normalized.samples[5000] == Approx(rampAt(5000)).margin(1e-6));
	f.app.call("history.undo");
	CHECK(f.clipJson(f.clip) == original);

	// Cancel applies nothing.
	f.run("audio.processGain");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#audio-process-gain").empty(); }));
	f.click("#audio-process-cancel");
	f.waitClosed();
	CHECK(f.clipJson(f.clip) == original);
}

TEST_CASE("every audio process applies with its dialog's defaults, and the dialog keeps the last used settings", "[ui]")
{
	Fixture f(2);
	f.display.select({f.event});
	const std::vector<std::pair<std::string, Json>> processes = {
		{"audio.processFadeIn", {{"type", "fadeIn"}, {"settings", {{"shape", "linear"}}}}},
		{"audio.processFadeOut", {{"type", "fadeOut"}, {"settings", {{"shape", "linear"}}}}},
		{"audio.processGain", {{"type", "gain"}, {"settings", {{"gain", 0.0}}}}},
		{"audio.processInvertPhase", {{"type", "invertPhase"}, {"settings", {{"channels", "all"}}}}},
		{"audio.processNormalize", {{"type", "normalize"}, {"settings", {{"mode", "peak"}, {"level", 0.0}}}}},
		{"audio.processPitchShift",
			{{"type", "pitchShift"},
				{"settings",
					{{"semitones", 0.0}, {"cents", 0.0}, {"timeCorrection", true}, {"preset", "quality"},
						{"formants", false}, {"formantShift", 0.0}, {"window", 100.0}, {"smear", 50.0}}}}},
		{"audio.processRemoveDcOffset", {{"type", "dcOffset"}, {"settings", Json::object()}}},
		{"audio.processReverse", {{"type", "reverse"}, {"settings", Json::object()}}},
		{"audio.processSilence", {{"type", "silence"}, {"settings", Json::object()}}},
		{"audio.processStereoFlip", {{"type", "stereoFlip"}, {"settings", {{"mode", "flipLeftRight"}}}}},
	};
	for (const auto& [command, expected] : processes)
	{
		INFO(command);
		f.run(command);
		if (!expected.at("settings").empty())
		{
			REQUIRE(f.app.waitUntil([&] { return !f.elements("#audio-process-fields .field").empty(); }));
			f.click("#audio-process-ok");
		}
		REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 1; }));
		f.waitClosed();
		const Json process = f.clipJson(f.clip).at("processes").at(0);
		CHECK(process.at("type") == expected.at("type"));
		CHECK(process.at("settings") == expected.at("settings"));
		CHECK(process.at("start") == 1000);
		CHECK(process.at("end") == 5000);
		f.app.call("history.undo");
	}

	// Typed settings reach the process, and the next time the dialog shows them (p. 576).
	f.run("audio.processGain");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#audio-process-gain").empty(); }));
	f.app.ui().click(std::nullopt, {"#audio-process-gain", 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	f.app.ui().key(std::nullopt, "Mod+A");
	f.app.ui().text(std::nullopt, "-6");
	f.app.ui().key(std::nullopt, "Enter");
	f.click("#audio-process-ok");
	f.waitClosed();
	CHECK(f.clipJson(f.clip).at("processes").at(0).at("settings").at("gain") == -6.0);
	f.run("audio.processGain");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#audio-process-gain").empty(); }));
	const Json value = f.elements("#audio-process-gain").at(0).at("attributes").at("value");
	CHECK(std::stod(value.is_string() ? value.get<std::string>() : value.dump()) == Approx(-6.0));
	f.click("#audio-process-cancel");
	f.waitClosed();
}

TEST_CASE("the choice in a drop-down list of the audio process dialog reaches the process", "[ui]")
{
	Fixture f;
	f.display.select({f.event});
	f.run("audio.processNormalize");
	REQUIRE(f.app.waitUntil([&] { return f.enabled("#audio-process-peak"); }));
	f.click("#audio-process-mode");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#audio-process-mode");
	REQUIRE(f.app.waitUntil([&] { return f.enabled("#audio-process-loudness"); }));
	CHECK(!f.enabled("#audio-process-peak"));
	f.click("#audio-process-ok");
	f.waitClosed();
	REQUIRE(f.processes(f.clip) == 1);
	CHECK(f.clipJson(f.clip).at("processes").at(0).at("settings") == Json{{"mode", "loudness"}, {"level", -23.0}});

	// The dialog opened again shows it.
	f.run("audio.processNormalize");
	REQUIRE(f.app.waitUntil([&] { return f.enabled("#audio-process-loudness"); }));
	CHECK(!f.enabled("#audio-process-peak"));
	CHECK(f.elements("#audio-process-mode").at(0).at("attributes").at("value") == "loudness");
	f.click("#audio-process-cancel");
	f.waitClosed();
}

TEST_CASE(
	"events that share a clip's section process it once, and several clips are processed one after the other", "[ui]")
{
	Fixture f;
	const uint64_t copy = f.addEvent(f.clip, 48000, 1000, 4000);
	const uint64_t overlapping = f.addEvent(f.clip, 96000, 4000, 2000);
	const uint64_t other = f.addClip("other");
	const uint64_t second = f.addEvent(other, 144000, 0, 2000);
	const uint64_t apart = f.addEvent(other, 192000, 2000, 1000);
	f.display.select({f.event, copy, overlapping, second, apart});
	const size_t before = f.undoSteps();
	f.run("audio.processReverse");
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 1 && f.processes(other) == 2; }));
	f.waitClosed();
	checkReversed(f.played(f.clip), 1000, 6000);
	const Json sections = f.clipJson(other).at("processes");
	CHECK(sections.at(0).at("start") == 0);
	CHECK(sections.at(0).at("end") == 2000);
	CHECK(sections.at(1).at("start") == 2000);
	CHECK(sections.at(1).at("end") == 3000);
	CHECK(f.undoSteps() == before + 1); // one step for all sections
	f.app.call("history.undo");
	CHECK(f.processes(f.clip) == 0);
	CHECK(f.processes(other) == 0);
}

TEST_CASE("the audio process dialog shows its job's progress, and Cancel stops it without a change", "[ui]")
{
	Fixture f;
	const uint64_t other = f.addClip("other");
	const uint64_t second = f.addEvent(other, 48000, 0, 2000);
	f.display.select({f.event, second});
	test::HeldJob held(f.app.engine(), "clip.process");
	f.run("audio.processSilence");
	REQUIRE(held.waitUntilHeld());
	REQUIRE(f.app.waitUntil([&] { return f.text("#audio-process-message") == "Processing 0%"; }));
	CHECK_THAT(f.text("#audio-process-clip"), ContainsSubstring("(1 of 2)"));
	CHECK(!f.enabled("#audio-process-ok"));
	f.click("#audio-process-cancel");
	f.waitClosed();
	CHECK(held.release());
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.call("job.get", {{"job", held.job()}}).at("job").at("state") == "cancelled"; }));
	CHECK(f.processes(f.clip) == 0);
	CHECK(f.processes(other) == 0);
}

TEST_CASE("the audio process dialog shows why a clip can't be processed and goes on with OK", "[ui]")
{
	Fixture f;
	const bool frozen = GENERATE(false, true);
	CAPTURE(frozen);
	const std::string reason = frozen ? "frozen" : "locked";
	if (frozen)
	{
		const auto job =
			f.app.call("track.freeze", {{"tracks", {f.track}}, {"tail", 0}}).at("job").at("id").get<uint64_t>();
		REQUIRE(f.app.waitUntil([&] { return f.app.call("job.get", {{"job", job}}).at("job").at("state") == "done"; }));
	}
	else
	{
		f.app.call("event.set", {{"events", {f.event}}, {"lock", true}});
	}
	f.display.select({f.event});
	f.run("audio.processReverse");
	REQUIRE(f.app.waitUntil([&] { return f.text("#audio-process-message").find(reason) != std::string::npos; }));
	CHECK(f.enabled("#audio-process-ok"));
	f.click("#audio-process-cancel");
	f.waitClosed();
	CHECK(f.processes(f.clip) == 0);
	if (frozen)
		return;

	f.run("audio.processGain");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#audio-process-gain").empty(); }));
	f.click("#audio-process-ok");
	REQUIRE(f.app.waitUntil([&] { return f.text("#audio-process-message").find(reason) != std::string::npos; }));
	f.app.call("event.set", {{"events", {f.event}}, {"lock", false}});
	REQUIRE(f.enabled("#audio-process-ok"));
	f.click("#audio-process-ok");
	f.waitClosed();
	CHECK(f.processes(f.clip) == 1);
}

TEST_CASE("the audio process dialog goes on with the clip that failed, not with those done before", "[ui]")
{
	Fixture f;
	const uint64_t other = f.addClip("other");
	const uint64_t second = f.addEvent(other, 48000, 0, 2000);
	f.app.call("event.set", {{"events", {second}}, {"lock", true}});
	f.display.select({f.event, second});
	const auto failed = [&](const std::string& reason)
	{ return f.app.waitUntil([&] { return f.text("#audio-process-message").find(reason) != std::string::npos; }); };

	// The first clip's job fails while it runs, since the project changes meanwhile.
	test::HeldJob held(f.app.engine(), "clip.process");
	f.run("audio.processReverse");
	REQUIRE(held.waitUntilHeld());
	f.app.call("track.set", {{"track", f.track}, {"name", "renamed"}});
	CHECK(held.release());
	REQUIRE(failed("project changed meanwhile"));
	CHECK_THAT(f.text("#audio-process-clip"), ContainsSubstring("(1 of 2)"));
	CHECK(f.processes(f.clip) == 0);
	REQUIRE(f.enabled("#audio-process-ok"));

	// OK processes it, and then the engine refuses the second one.
	f.click("#audio-process-ok");
	REQUIRE(failed("locked"));
	CHECK_THAT(f.text("#audio-process-clip"), ContainsSubstring("(2 of 2)"));
	CHECK(f.processes(f.clip) == 1);
	CHECK(f.processes(other) == 0);
	f.app.call("event.set", {{"events", {second}}, {"lock", false}});
	REQUIRE(f.enabled("#audio-process-ok"));
	f.click("#audio-process-ok");
	f.waitClosed();
	CHECK(f.processes(f.clip) == 1);
	CHECK(f.processes(other) == 1);
}

TEST_CASE("an edit made between the clips of one process stays in its own undo step", "[ui]")
{
	Fixture f;
	const uint64_t other = f.addClip("other");
	const uint64_t second = f.addEvent(other, 48000, 0, 2000);
	f.display.select({f.event, second});
	const size_t steps = f.undoSteps();
	{
		test::HeldJob first(f.app.engine(), "clip.process");
		f.run("audio.processReverse");
		REQUIRE(first.waitUntilHeld());
		CHECK(first.release());
		// The first clip is done before the dialog's next step starts, while the UI has not stepped yet.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (f.processes(f.clip) == 0 && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		REQUIRE(f.processes(f.clip) == 1);
		REQUIRE(f.processes(other) == 0);
	}
	test::HeldJob held(f.app.engine(), "clip.process");
	REQUIRE(f.app.waitUntil([&] { return held.held(); }));
	f.app.call("track.set", {{"track", f.track}, {"name", "renamed"}});
	CHECK(held.release());
	REQUIRE(
		f.app.waitUntil([&] { return f.text("#audio-process-message").find("project changed") != std::string::npos; }));
	REQUIRE(f.enabled("#audio-process-ok"));
	CHECK(f.processes(other) == 0);
	f.click("#audio-process-ok");
	f.waitClosed();
	CHECK(f.processes(f.clip) == 1);
	CHECK(f.processes(other) == 1);
	CHECK(f.undoSteps() == steps + 3);
	f.app.call("history.undo");
	CHECK(f.processes(f.clip) == 1);
	CHECK(f.processes(other) == 0);
	const Json project = f.app.call("project.get");
	bool renamed = false;
	for (const Json& track : project.at("tracks"))
		if (track.value("name", std::string()) == "renamed")
			renamed = true;
	CHECK(renamed);
}

TEST_CASE("the audio processes are disabled without a selection they apply to", "[ui]")
{
	Fixture f;
	const auto enabled = [&](const std::string& command)
	{ return f.enabled("#audio-menu menuitem[command='" + command + "']"); };
	f.display.select({});
	REQUIRE(f.app.waitUntil([&] { return !enabled("audio.processReverse"); }));
	CHECK(!enabled("audio.processNormalize"));
	CHECK(!enabled("audio.processStereoFlip"));
	CHECK(!enabled("audio.removeProcessing"));
	CHECK(!enabled("audio.makeProcessingPermanent"));
	f.display.select({f.event});
	REQUIRE(f.app.waitUntil([&] { return enabled("audio.processReverse"); }));
	CHECK(enabled("audio.processNormalize"));
	CHECK(!enabled("audio.processStereoFlip")); // a mono clip
	CHECK(!enabled("audio.removeProcessing"));  // not processed
	CHECK(!enabled("audio.makeProcessingPermanent"));

	const uint64_t stereo = f.addEvent(f.addClip("stereo", 2), 48000, 0, 2000);
	f.display.select({stereo});
	REQUIRE(f.app.waitUntil([&] { return enabled("audio.processStereoFlip"); }));
	f.display.select({f.event, stereo});
	REQUIRE(f.app.waitUntil([&] { return !enabled("audio.processStereoFlip"); }));

	// Mono audio has no channels to choose, so Invert Phase asks for nothing.
	f.display.select({f.event});
	f.run("audio.processInvertPhase");
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 1; }));
	f.waitClosed();
	REQUIRE(f.app.waitUntil([&] { return enabled("audio.removeProcessing"); }));
	CHECK(enabled("audio.makeProcessingPermanent"));
}

TEST_CASE(
	"Remove Processing brings the original audio back, and Make Processing Permanent keeps the rendered one", "[ui]")
{
	Fixture f;
	const uint64_t other = f.addClip("other");
	const uint64_t second = f.addEvent(other, 48000, 0, 2000);
	const uint64_t third = f.addEvent(f.addClip("unprocessed"), 96000, 0, 2000);
	const Json original = f.clipJson(f.clip);
	f.display.select({f.event, second});
	for (const char* command : {"audio.processReverse", "audio.processSilence"})
	{
		const size_t done = f.processes(other) + 1;
		f.run(command);
		REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == done && f.processes(other) == done; }));
		f.waitClosed();
	}

	f.display.select({f.event, second, third});
	f.menu("audio.removeProcessing");
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 0 && f.processes(other) == 0; }));
	f.waitClosed();
	CHECK(f.clipJson(f.clip) == original);
	// Make Processing Permanent takes the clips that the UI shows as processed. Removing the processing of both clips
	// was one step, so the UI shows both again.
	const auto shownProcessed = [&]
	{
		const Json& clips = f.display.project().at("clips");
		return std::count_if(
			clips.begin(), clips.end(), [](const Json& each) { return !each.at("processes").empty(); });
	};
	REQUIRE(f.app.waitUntil([&] { return shownProcessed() == 0; }));
	f.app.call("history.undo");
	REQUIRE(f.processes(f.clip) == 2);
	REQUIRE(f.processes(other) == 2);
	REQUIRE(f.app.waitUntil([&] { return shownProcessed() == 2; }));

	const Json rendered = f.clipJson(f.clip).at("media");
	f.menu("audio.makeProcessingPermanent");
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 0 && f.processes(other) == 0; }));
	CHECK(f.clipJson(f.clip).at("media") == rendered);
	CHECK(f.clipJson(f.clip).at("sourceMedia") == 0);
	f.app.call("history.undo"); // both clips are one step
	CHECK(f.processes(f.clip) == 2);
	CHECK(f.processes(other) == 2);
}

TEST_CASE("the sample editor processes its range and adds its edits as processes", "[ui]")
{
	Fixture f;
	f.app.call("sampleEditor.open", {{"event", f.event}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.appUi().sampleEditorWindow() != nullptr &&
				f.app.appUi().sampleEditorWindow()->event() == f.event;
		}));
	f.window = f.app.appUi().sampleEditorWindowId();
	const auto choose = [&](const std::string& command)
	{
		const std::string item = "#se-processes-menu menuitem[command='" + command + "']";
		REQUIRE(f.app.waitUntil([&] { return f.enabled(item); }));
		f.click("#se-processes");
		REQUIRE(f.app.waitUntil([&] { return f.elements(item).at(0).at("visible") == true; }));
		f.click(item);
	};

	// Without a selection, the event's section.
	choose("audio.processReverse");
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 1; }));
	f.waitClosed();
	checkReversed(f.played(f.clip), 1000, 5000);
	choose("audio.removeProcessing");
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 0; }));
	f.waitClosed();

	// Its range, also outside the event.
	f.app.call("sampleEditor.set", {{"selectionStart", 6000}, {"selectionEnd", 7000}});
	REQUIRE(f.app.waitUntil([&] { return f.text(".se-info [field=selectionStart]") == "6000"; }));
	choose("audio.processReverse");
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 1; }));
	f.waitClosed();
	checkReversed(f.played(f.clip), 6000, 7000);

	// The edit joins the clip's process stack, after the process already there.
	const Json cut = {{"event", f.event}, {"operation", "cut"}, {"start", 6000}, {"end", 7000}};
	const auto job = f.app.call("sampleEditor.process", cut).at("job").at("id").get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.app.call("job.get", {{"job", job}}).at("job").at("state") == "done"; }));
	CHECK(f.processes(f.clip) == 2);
	CHECK(f.played(f.clip).frames() == g_frames - 1000);
}

TEST_CASE("a warped event processes the section of its source that it plays", "[ui]")
{
	Fixture f;
	f.app.call("clip.setWarp", {{"clip", f.clip}, {"musical", true}, {"tempo", 60.0}});
	REQUIRE(f.app.waitUntil([&] { return f.display.project().at("audioEvents").at(0).contains("playedLength"); }));
	REQUIRE(f.display.project().at("audioEvents").at(0).at("playedLength") != 4000);
	f.display.select({f.event});
	f.run("audio.processReverse");
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 1; }));
	f.waitClosed();
	checkReversed(f.played(f.clip), 1000, 5000);
}

TEST_CASE("a selection range over a stretched event processes the part of its source that it hears", "[ui]")
{
	Fixture f;
	// At 240 BPM in the project's 120 BPM the clip plays twice as long: 8000 project samples for its 4000 frames.
	f.app.call("clip.setWarp", {{"clip", f.clip}, {"musical", true}, {"tempo", 240.0}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto& span = f.display.audioEventSpans().at(f.event);
			return span.end - span.start == Approx(8000.0 / 48000.0);
		}));
	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{4000, 8000, {f.track}});
	f.run("audio.processReverse");
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 1; }));
	f.waitClosed();
	const Json process = f.clipJson(f.clip).at("processes").at(0);
	CHECK(process.at("start") == 3000);
	CHECK(process.at("end") == 5000);
	checkReversed(f.played(f.clip), 3000, 5000);
}

TEST_CASE("the audio processes take the pool's clips and the audio part editor's events in their zones", "[ui]")
{
	Fixture f;
	const uint64_t unused = f.addClip("unused");
	f.app.keys().run("window.pool", Json::object(), f.app.main(), nullptr);
	const std::string item = "#pool listitem[value=c" + std::to_string(unused) + "]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(item).empty(); }));
	f.display.select({f.event});
	f.click(item + " span.used");
	f.menu("audio.processReverse"); // the pool has the focus
	REQUIRE(f.app.waitUntil([&] { return f.processes(unused) == 1; }));
	f.waitClosed();
	checkReversed(f.played(unused), 0, g_frames);
	CHECK(f.processes(f.clip) == 0);

	const uint64_t second = f.addEvent(f.clip, 48000, 6000, 1000);
	const Json part = f.app.call("event.toPart", {{"events", {f.event, second}}}).at("events").at(0);
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {part}}});
	f.app.call("editor.set", {{"editor", "window"}, {"eventSelection", {second}}});
	const auto editor = [&]() -> const ui::AudioPartEditor*
	{
		ui::MidiEditor* window = f.app.appUi().editorWindow();
		return window != nullptr ? window->audioPartEditor() : nullptr;
	};
	REQUIRE(f.app.waitUntil([&] { return editor() != nullptr && editor()->selection() == std::vector{second}; }));
	REQUIRE(f.canRun("audio.processReverse", editor()->zone()));
	f.app.keys().run("audio.processReverse", Json::object(), f.app.main(), editor()->zone());
	f.answer("continue"); // the part's first event plays the clip too
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 1; }));
	f.waitClosed();
	checkReversed(f.played(f.clip), 6000, 7000);
}

TEST_CASE("processing one event of a shared clip asks for New Version, Continue or Cancel", "[ui]")
{
	Fixture f;
	const uint64_t copy = f.addEvent(f.clip, 48000, 1000, 4000);
	const Json before = f.app.call("project.get");
	const size_t steps = f.undoSteps();
	const std::string answer = GENERATE("new-version", "continue", "cancel");
	CAPTURE(answer);
	f.display.select({f.event});
	f.menu("audio.processReverse");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#audio-process.asking").empty(); }));
	CHECK_THAT(f.text("#audio-process-question"), ContainsSubstring("for this event"));
	f.answer(answer);
	f.waitClosed();

	const uint64_t played = f.clipOf(f.event);
	CHECK(f.clipOf(copy) == f.clip);
	CHECK((played != f.clip) == (answer == "new-version"));
	if (answer != "cancel")
		checkReversed(f.played(played), 1000, 5000);
	if (answer != "continue")
		CHECK(f.clipJson(f.clip) == before.at("clips").at(0));
	CHECK(f.undoSteps() == steps + (answer == "cancel" ? 0 : 1));
	if (answer != "cancel")
		f.app.call("history.undo");
	CHECK(f.app.call("project.get").at("clips") == before.at("clips"));
	CHECK(f.app.call("project.get").at("audioEvents") == before.at("audioEvents"));
}

TEST_CASE("New Version gives each selected event of a shared clip its own, and leaves unshared clips in place", "[ui]")
{
	Fixture f;
	const uint64_t second = f.addEvent(f.clip, 48000, 4000, 2000); // overlaps the first event's section
	const uint64_t other = f.addClip("other");
	const uint64_t alone = f.addEvent(other, 96000, 0, 2000);
	const Json drums = f.app.call("drum.create", {{"kit", false}}).at("track").at("id");
	f.app.call("drum.loadPad", {{"track", drums}, {"pad", 36}, {"clip", f.clip}});
	const Json original = f.clipJson(f.clip);
	f.display.select({f.event, second, alone});

	// With settings the question comes after OK.
	f.run("audio.processGain");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#audio-process-gain").empty(); }));
	CHECK(f.elements("#audio-process.asking").empty());
	CHECK(f.elements("#audio-process-gain").at(0).at("visible") == true);
	f.click("#audio-process-ok");
	// OK has read the settings, so they can't be changed while the dialog asks.
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#audio-process.asking").empty(); }));
	CHECK(f.elements("#audio-process-gain").at(0).at("visible") == false);
	f.answer("new-version");
	f.waitClosed();
	const uint64_t first = f.clipOf(f.event);
	CHECK(first != f.clip);
	CHECK(f.clipOf(second) != f.clip);
	CHECK(f.clipOf(second) != first);
	CHECK(f.clipOf(alone) == other);
	CHECK(f.processes(first) == 1);
	CHECK(f.processes(f.clipOf(second)) == 1);
	CHECK(f.processes(other) == 1);
	CHECK(f.clipJson(f.clip) == original); // the drum pad's

	// The new versions have no other user: Remove Processing asks nothing.
	f.run("audio.removeProcessing");
	REQUIRE(f.app.waitUntil([&] { return f.processes(first) == 0 && f.processes(other) == 0; }));
	f.waitClosed();
}

TEST_CASE("the question about a shared clip names that clip, not the first one selected", "[ui]")
{
	Fixture f;
	const uint64_t other = f.addClip("other");
	const uint64_t selected = f.addEvent(other, 48000, 0, 2000);
	const uint64_t copy = f.addEvent(other, 96000, 0, 2000);
	f.display.select({f.event, selected});
	f.run("audio.processGain");
	REQUIRE(f.app.waitUntil([&] { return f.text("#audio-process-clip") == "take (1 of 2)"; }));
	f.click("#audio-process-ok");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#audio-process.asking").empty(); }));
	CHECK(f.text("#audio-process-clip") == "other (2 of 2)");
	CHECK_THAT(f.text("#audio-process-question"), ContainsSubstring("for the selected events"));
	f.answer("new-version");
	f.waitClosed();
	CHECK(f.clipOf(f.event) == f.clip);
	CHECK(f.processes(f.clip) == 1);
	CHECK(f.clipOf(selected) != other);
	CHECK(f.processes(f.clipOf(selected)) == 1);
	CHECK(f.clipOf(copy) == other);
	CHECK(f.processes(other) == 0);
}

TEST_CASE("Remove Processing for one event of a shared clip leaves the other copies processed", "[ui]")
{
	Fixture f;
	const uint64_t copy = f.addEvent(f.clip, 48000, 1000, 4000);
	f.display.select({f.event, copy}); // all of the clip's users: no question
	f.run("audio.processReverse");
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 1; }));
	f.waitClosed();
	const Json processed = f.clipJson(f.clip);

	f.display.select({f.event});
	f.run("audio.removeProcessing");
	f.answer("new-version");
	f.waitClosed();
	CHECK(f.processes(f.clipOf(f.event)) == 0);
	checkReversed(f.played(f.clipOf(f.event)), 0, 0); // the ramp as it was
	CHECK(f.clipOf(copy) == f.clip);
	CHECK(f.clipJson(f.clip) == processed);
}

TEST_CASE("New Version for an event and its counterpart in a shared part processes them once", "[ui]")
{
	Fixture f;
	const uint64_t outside = f.addEvent(f.clip, 192000, 1000, 4000);
	const Json part = f.app.call("event.toPart", {{"events", {f.event}}}).at("events").at(0);
	const Json copy =
		f.app.call("event.copy", {{"events", {part}}, {"delta", 48000}, {"shared", true}}).at("events").at(0);
	uint64_t counterpart = 0;
	const Json project = f.app.call("project.get");
	for (const Json& each : project.at("audioEvents"))
		if (each.at("part") == copy)
			counterpart = each.at("id").get<uint64_t>();
	REQUIRE(counterpart != 0);
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {part, copy}}});
	f.app.call("editor.set", {{"editor", "window"}, {"eventSelection", {f.event, counterpart}}});
	const auto editor = [&]() -> const ui::AudioPartEditor*
	{
		ui::MidiEditor* window = f.app.appUi().editorWindow();
		return window != nullptr ? window->audioPartEditor() : nullptr;
	};
	REQUIRE(f.app.waitUntil([&] { return editor() != nullptr && editor()->selection().size() == 2; }));
	f.app.keys().run("audio.processReverse", Json::object(), f.app.main(), editor()->zone());
	f.answer("new-version");
	f.waitClosed();
	const uint64_t version = f.clipOf(f.event);
	CHECK(version != f.clip);
	CHECK(f.clipOf(counterpart) == version);
	CHECK(f.processes(version) == 1);
	CHECK(f.clipOf(outside) == f.clip);
	CHECK(f.processes(f.clip) == 0);
}

TEST_CASE("a selection range processes the part of each event it touches", "[ui]")
{
	Fixture f;
	const uint64_t other = f.addClip("other");
	const uint64_t second = f.addEvent(other, 4000, 0, 4000);
	const uint64_t beside =
		f.app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const uint64_t thirdClip = f.addClip("third");
	const uint64_t third =
		f.app
			.call("audioEvent.add",
				{{"track", beside}, {"clip", thirdClip}, {"position", 0}, {"offset", 0}, {"length", 4000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.display.audioEventSpans().count(third) != 0; }));

	f.display.setTool(ui::Tool::RangeSelection);
	f.display.setRange(ui::RangeSelection{2000, 6000, {f.track}});
	f.run("audio.processReverse");
	REQUIRE(f.app.waitUntil([&] { return f.processes(f.clip) == 1 && f.processes(other) == 1; }));
	f.waitClosed();
	CHECK(f.clipJson(f.clip).at("processes").at(0).at("start") == 3000);
	CHECK(f.clipJson(f.clip).at("processes").at(0).at("end") == 5000);
	CHECK(f.clipJson(other).at("processes").at(0).at("start") == 0);
	CHECK(f.clipJson(other).at("processes").at(0).at("end") == 2000);
	CHECK(f.processes(thirdClip) == 0);
	checkReversed(f.played(f.clip), 3000, 5000);
	checkReversed(f.played(other), 0, 2000);
	CHECK(second != 0);
}

TEST_CASE("On Processing Shared Clips chooses New Version or the existing clip without asking", "[ui]")
{
	const std::string preference = GENERATE("createNewVersion", "processExistingClip");
	CAPTURE(preference);
	Fixture f;
	const uint64_t copy = f.addEvent(f.clip, 48000, 1000, 4000);
	const Json before = f.app.call("project.get");
	f.app.call("settings.set", {{"key", "editing.onProcessingSharedClips"}, {"value", preference}});
	f.display.select({f.event});
	f.menu("audio.processReverse");
	f.waitClosed();
	CHECK(f.elements("#audio-process.asking").empty());
	const uint64_t played = f.clipOf(f.event);
	if (preference == "createNewVersion")
	{
		CHECK(played != f.clip);
		CHECK(f.clipOf(copy) == f.clip);
		CHECK(f.processes(played) == 1);
		CHECK(f.processes(f.clip) == 0);
		checkReversed(f.played(played), 1000, 5000);
	}
	else
	{
		CHECK(played == f.clip);
		CHECK(f.processes(f.clip) == 1);
		checkReversed(f.played(f.clip), 1000, 5000);
		CHECK(before.at("clips").at(0).at("id") == f.clip);
	}
}
