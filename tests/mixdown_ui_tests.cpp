// SPDX-License-Identifier: GPL-3.0-or-later
// File > Export in the app's UI (#115, docs/features/mixdown.md): the Export Audio Mixdown dialog and Quick Audio
// Export, driven with ui::Automation as MCP's UI tools drive them. tests/mixdown_tests.cpp checks the engine's export.
#include "uiapp.h"

#include "engine/audiofile/audiofile.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/mixer.h"
#include "ui/renderer.h"
#include "ui/rmlui.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	Json element(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		INFO(selector);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	void click(test::UiApp& app, const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	void type(test::UiApp& app, const std::string& selector, const std::string& text)
	{
		click(app, selector);
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
	}

	// Opens the select, moves down that many options (up for a negative number) and closes it.
	void choose(test::UiApp& app, const std::string& select, int down)
	{
		click(app, select);
		for (int i = 0; i < std::abs(down); ++i)
			app.ui().key(std::nullopt, down < 0 ? "Up" : "Down");
		click(app, select);
	}

	bool open(test::UiApp& app)
	{
		return !elements(app, "#export-mixdown-dialog").empty();
	}

	// An audio track named Lead that plays a quarter-level stereo event from 0 to 4800.
	uint64_t addTrack(test::UiApp& app, const test::TempDir& dir)
	{
		const std::filesystem::path wav = dir.path() / "tone.wav";
		test::writeWav(wav, {std::vector<float>(9600, 0.25F), 2, 48000});
		const Json media = app.call("media.add", {{"path", wav.u8string()}});
		const Json clip = app.call("clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id");
		const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
		app.call("track.set", {{"track", track.at("track").at("id")}, {"name", "Lead"}});
		app.call("audioEvent.add",
			{{"track", track.at("track").at("id")}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 4800}});
		return track.at("channel").at("id").get<uint64_t>();
	}

	uint64_t mainMixId(test::UiApp& app)
	{
		const Json project = app.call("project.get");
		for (const Json& bus : project.at("busses"))
			if (bus.at("mainMix") == true)
				return bus.at("id").get<uint64_t>();
		FAIL("the project has no main mix");
		return 0;
	}

	// Distinct audio for every speaker, with a matching output bus and channel, without format conversion.
	Json addSpeakers(test::UiApp& app, const test::TempDir& dir, const std::string& format)
	{
		const Json bus =
			app.call("bus.add", {{"direction", "output"}, {"format", format}, {"name", "Speakers"}}).at("bus");
		const auto channels = bus.at("channels").get<size_t>();
		test::Audio audio;
		audio.channels = static_cast<int>(channels);
		audio.samples.reserve(4800 * channels);
		for (size_t frame = 0; frame < 4800; ++frame)
			for (size_t c = 0; c < channels; ++c)
				audio.samples.push_back(
					(static_cast<float>(c + 1) / 32.0F) + (static_cast<float>(frame % 127) / 4096.0F));
		const auto wav = dir.path() / "speakers.wav";
		test::writeWav(wav, audio);
		const Json media = app.call("media.add", {{"path", wav.u8string()}}).at("media").at("id");
		const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
		const Json track =
			app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"format", format}, {"name", "Source"}});
		const Json channel = track.at("channel").at("id");
		app.call("channel.set", {{"channel", channel}, {"output", bus.at("id")}});
		app.call("audioEvent.add",
			{{"track", track.at("track").at("id")}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 4800}});
		return {{"bus", bus.at("id")}, {"channel", channel}, {"channels", channels}};
	}

	Json exported(test::UiApp& app, const Json& id)
	{
		Json job;
		REQUIRE(app.waitUntil(
			[&]
			{
				job = app.call("job.get", {{"job", id}}).at("job");
				return job.at("state") != "running";
			},
			std::chrono::seconds(60)));
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result").at("files");
	}

	std::vector<float> samples(engine::AudioFileReader& reader)
	{
		std::vector<float> result(static_cast<size_t>(reader.info().frames * reader.info().channels));
		REQUIRE(reader.read(result.data(), static_cast<size_t>(reader.info().frames)) ==
			static_cast<size_t>(reader.info().frames));
		return result;
	}
}

TEST_CASE("File > Export > Audio Mixdown exports the checked channels over the locator range", "[ui]")
{
	test::UiApp app({1000, 700});
	const test::TempDir dir;
	const uint64_t channel = addTrack(app, dir);
	app.call("transport.set", {{"left", 1000}, {"right", 3000}});

	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return open(app); }));
	app.shell().step(std::chrono::milliseconds(0));
	// The main mix is checked, the track's channel is listed.
	const Json project = app.call("project.get");
	uint64_t mainMix = 0;
	for (const Json& bus : project.at("busses"))
		if (bus.at("mainMix") == true)
			mainMix = bus.at("id").get<uint64_t>();
	CHECK(element(app, "#mixdown-channel-" + std::to_string(mainMix)).at("attributes").contains("checked"));
	// Not CHECK_FALSE: Catch2's ContinueOnFailure | FalseTest trips clang-analyzer's EnumCastOutOfRange check
	CHECK(!element(app, "#mixdown-channel-" + std::to_string(channel)).at("attributes").contains("checked"));
	CHECK(element(app, "#mixdown-format").at("value") == "wav");
	CHECK(element(app, "#mixdown-bit-depth").at("value") == "int24");
	CHECK(element(app, "#mixdown-sample-rate").at("value") == "48000");

	// Nothing checked: the dialog says so and stays.
	click(app, "#mixdown-channel-" + std::to_string(mainMix));
	click(app, "#mixdown-export");
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("Choose a channel"));
	REQUIRE(open(app));

	click(app, "#mixdown-channel-" + std::to_string(channel));
	type(app, "#mixdown-name", "");
	click(app, "#mixdown-export");
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("Enter a name"));
	REQUIRE(open(app));
	type(app, "#mixdown-name", "take");
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	choose(app, "#mixdown-format", 2); // FLAC, in 24 bits
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&app] { return !open(app); }));
	// The export renders as a background job, which holds the file's name with an empty file until it ends (#1794).
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json jobs = app.call("job.list").at("jobs");
			return !jobs.empty() &&
				std::none_of(jobs.begin(), jobs.end(), [](const Json& job) { return job.at("state") == "running"; });
		}));
	// The one job is the export: it must end done, and a failed one shows its error instead of a missing file.
	const Json jobs = app.call("job.list").at("jobs");
	REQUIRE(jobs.size() == 1);
	INFO(jobs.dump());
	REQUIRE(jobs.front().at("state") == "done");
	REQUIRE(std::filesystem::exists(dir.path() / "out" / "take.flac"));

	const std::unique_ptr<engine::AudioFileReader> reader =
		engine::AudioFileReader::open((dir.path() / "out" / "take.flac").u8string());
	CHECK(reader->info().format == engine::AudioFormat::Flac);
	CHECK(reader->info().frames == 2000);
	CHECK(reader->info().channels == 2);
}

TEST_CASE("File > Export > Quick Audio Export writes the whole project into the WAV file chosen", "[ui]")
{
	test::UiApp app({1000, 700});
	const test::TempDir dir;
	std::vector<std::filesystem::path> opened;
	app.appUi().openExternallyWith([&opened](const std::filesystem::path& path, bool) { opened.push_back(path); });
	const auto quickExport = [&app, &dir]
	{
		app.keys().run("file.quickExport", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {dir.path() / "song"}));
		app.shell().step(std::chrono::milliseconds(0));
	};
	// Without events, the export shows why it failed (#718).
	quickExport();
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#project-error-dialog").empty(); }));
	CHECK_THAT(element(app, "#project-error-message").value("text", std::string()), ContainsSubstring("no events"));
	click(app, "#project-error-dialog button[result=ok]");
	CHECK(opened.empty());

	addTrack(app, dir);
	quickExport();
	// Then the file's folder opens, as in the reference (manual p. 1479). The job renders the whole 30 s tail before it
	// trims it, which takes longer than waitUntil's default 5 s under TSan.
	REQUIRE(app.waitUntil([&opened] { return !opened.empty(); }, std::chrono::seconds(60)));
	const std::filesystem::path file = dir.path() / "song.wav";
	CHECK(std::filesystem::equivalent(opened.front(), dir.path()));
	REQUIRE(std::filesystem::exists(file));
	const std::unique_ptr<engine::AudioFileReader> reader = engine::AudioFileReader::open(file.u8string());
	CHECK(reader->info().frames == 4800);
	CHECK(reader->info().sampleFormat == engine::SampleFormat::Int24);
}

TEST_CASE("the Export Audio Mixdown dialog offers dither only for 16 and 24 bits", "[ui]")
{
	test::UiApp app({1000, 700});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return open(app); }));
	app.shell().step(std::chrono::milliseconds(0));
	const auto disabled = [&app] { return element(app, "#mixdown-dither").at("attributes").contains("disabled"); };
	CHECK(!disabled());                   // 24 bits
	choose(app, "#mixdown-bit-depth", 1); // 32 bits, which the engine doesn't dither (#718)
	CHECK(disabled());
	choose(app, "#mixdown-bit-depth", 1); // 32-bit float
	CHECK(disabled());
	choose(app, "#mixdown-bit-depth", -3); // 16 bits
	CHECK(!disabled());
	click(app, "#mixdown-cancel");
}

TEST_CASE("background render progress can cancel and track rows show their render lock", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	const test::TempDir dir;
	const uint64_t channel = addTrack(app, dir);
	uint64_t track = 0;
	const Json project = app.call("project.get");
	for (const Json& item : project.at("tracks"))
		if (item.at("channel") == channel)
			track = item.at("id").get<uint64_t>();
	REQUIRE(track != 0);
	const std::string command =
		GENERATE(std::string("track.freeze"), std::string("track.renderInPlace"), std::string("mixdown.export"));
	test::HeldJob held(app.engine(), command);
	Json parameters = {{"tracks", {track}}, {"tail", 0}};
	if (command == "mixdown.export")
		parameters = {{"folder", dir.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", 4800}};
	const Json job = app.call(command, parameters).at("job");
	REQUIRE(held.waitUntilHeld());
	REQUIRE(app.waitUntil([&] { return !elements(app, "#render-progress-dialog").empty(); }));
	const std::string locked = "#track-list listitem.rendering[value=\"" + std::to_string(track) + "\"]";
	if (command != "mixdown.export")
	{
		const bool shown = app.waitUntil([&] { return !elements(app, locked).empty(); });
		INFO(elements(app, "#track-list listitem").dump());
		INFO(app.call("track.renderLocks").dump());
		REQUIRE(shown);
	}
	click(app, "#render-progress-dialog button");
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.call("job.get", {{"job", job.at("id")}}).at("job").at("state") == "running" &&
				elements(app, "#render-progress-dialog").empty();
		}));
	CHECK(held.release());
	REQUIRE(app.waitUntil(
		[&] { return app.call("job.get", {{"job", job.at("id")}}).at("job").at("state") == "cancelled"; }));
	REQUIRE(app.waitUntil([&] { return elements(app, locked).empty(); }));
	app.call("track.remove", {{"track", track}});
}

TEST_CASE("the mixdown Export as selector offers four modes and cancels without exporting", "[ui]")
{
	test::UiApp app({1000, 700});
	const auto show = [&]
	{
		app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return open(app); }));
	};
	show();
	REQUIRE(element(app, "#mixdown-channel-mode").at("value") == "interleaved");
	const Json options = test::selectOptions(app, "#mixdown-channel-mode");
	REQUIRE(options.size() == 4);
	CHECK(options[0].at("text") == "Interleaved");
	CHECK(options[1].at("text") == "Split Channels");
	CHECK(options[2].at("text") == "Mono Downmix");
	CHECK(options[3].at("text") == "L/R Channels from Surround");
	choose(app, "#mixdown-channel-mode", 2);
	CHECK(element(app, "#mixdown-channel-mode").at("value") == "mono");
	choose(app, "#mixdown-channel-mode", 1);
	CHECK(test::selectedOption(app, "#mixdown-channel-mode") == "L/R Channels from Surround");
	type(app, "#mixdown-folder", "Mixdown");
	const auto image = app.ui().screenshot(std::nullopt, {"#export-mixdown-dialog", 0, std::nullopt});
	const auto output = test::outputDirectory() / "ui";
	std::filesystem::create_directories(output);
	CHECK(ui::writePng(image, output / "export-mixdown-channel-mode.png"));
	click(app, "#mixdown-cancel");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	CHECK(app.call("job.list").at("jobs").empty());
	show();
	CHECK(element(app, "#mixdown-channel-mode").at("value") == "interleaved");
	click(app, "#mixdown-cancel");
}

TEST_CASE("the mixdown Export as selector writes the same audio as its engine mode", "[ui]")
{
	test::UiApp app({1000, 700});
	const test::TempDir dir;
	const std::string format = GENERATE("mono", "stereo", "5.1");
	const int modeIndex = GENERATE(0, 1, 2, 3);
	const std::vector<std::string> modes = {"interleaved", "split", "mono", "leftRight"};
	const std::string& mode = modes.at(static_cast<size_t>(modeIndex));
	CAPTURE(format, mode);
	const Json source = addSpeakers(app, dir, format);
	app.call("transport.set", {{"left", 1000}, {"right", 3001}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	REQUIRE(element(app, "#mixdown-channel-mode").at("value") == "interleaved");
	click(app, "#mixdown-channel-" + std::to_string(mainMixId(app)));
	const auto select = [&](const Json& channel)
	{ click(app, "#mixdown-channel-" + std::to_string(channel.get<uint64_t>())); };
	select(source.at("bus"));
	Json channels = Json::array({source.at("bus")});
	if (mode == "split")
	{
		select(source.at("channel"));
		channels.push_back(source.at("channel"));
		click(app, "#mixdown-dither");
		click(app, "#mixdown-normalize");
	}
	choose(app, "#mixdown-channel-mode", modeIndex);
	type(app, "#mixdown-name", "Take");
	type(app, "#mixdown-folder", (dir.path() / "actual").u8string());
	// The selector applies to every file type the dialog offers, including rate conversion.
	int fileIndex = 0;
	if (format == "stereo")
		fileIndex = 1;
	else if (format == "5.1")
		fileIndex = 2;
	choose(app, "#mixdown-format", fileIndex);
	choose(app, "#mixdown-sample-rate", -1); // 44.1 kHz
	click(app, "#mixdown-export");
	if (format == "mono" && mode == "leftRight")
	{
		CHECK(open(app));
		CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("left and right"));
		CHECK(app.call("job.list").at("jobs").empty());
		CHECK(!std::filesystem::exists(dir.path() / "actual"));
		// Correcting the mode can export without losing the other settings.
		choose(app, "#mixdown-channel-mode", -1);
		click(app, "#mixdown-export");
	}
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	const Json jobs = app.call("job.list").at("jobs");
	REQUIRE(jobs.size() == 1);
	const Json actual = exported(app, jobs[0].at("id"));
	const std::vector<std::string> fileTypes = {"wav", "aiff", "flac"};
	Json parameters = {{"folder", (dir.path() / "expected").u8string()}, {"name", "Take"}, {"channels", channels},
		{"start", 1000}, {"end", 3001}, {"sampleRate", 44100}, {"sampleFormat", "int24"},
		{"format", fileTypes.at(static_cast<size_t>(fileIndex))},
		{"channelMode", format == "mono" && mode == "leftRight" ? "mono" : mode}, {"dither", mode == "split"}};
	if (mode == "split")
		parameters["normalize"] = -0.3;
	const Json reference = exported(app, app.call("mixdown.export", parameters).at("job").at("id"));
	REQUIRE(actual.size() == reference.size());
	CHECK(actual.size() == (mode == "split" ? 2 * source.at("channels").get<size_t>() : 1));
	for (size_t i = 0; i < actual.size(); ++i)
	{
		const Json& file = actual.at(i);
		const Json& expected = reference.at(i);
		CHECK(file.at("channel") == expected.at("channel"));
		CHECK(file.at("frames") == expected.at("frames"));
		if (mode == "split")
			CHECK(file.at("speaker") == expected.at("speaker"));
		const auto path = std::filesystem::u8path(file.at("path").get<std::string>());
		const auto expectedPath = std::filesystem::u8path(expected.at("path").get<std::string>());
		CHECK(path.filename() == expectedPath.filename());
		const auto reader = engine::AudioFileReader::open(path.u8string());
		const auto expectedReader = engine::AudioFileReader::open(expectedPath.u8string());
		CHECK(reader->info().channels == expectedReader->info().channels);
		CHECK(reader->info().sampleRate == 44100);
		const auto audio = samples(*reader);
		CHECK(std::any_of(audio.begin(), audio.end(), [](float value) { return value != 0.0F; }));
		CHECK(audio == samples(*expectedReader));
	}
}

TEST_CASE("the mixdown dialog initializes its bit depth handler without a Lua warning", "[ui]")
{
	const test::TempDir dir;
	const auto file = dir.path() / "dialog.log";
	const logging::Session log(file);
	test::UiApp app({1000, 700});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	CHECK(test::readText(file).find("bitDepthChanged") == std::string::npos);
	CHECK(!element(app, "#mixdown-dither").at("attributes").contains("disabled"));
	choose(app, "#mixdown-bit-depth", 1);
	CHECK(element(app, "#mixdown-dither").at("attributes").contains("disabled"));
	click(app, "#mixdown-cancel");
}

TEST_CASE("the export dialog manages the saved queue on small screens", "[ui]")
{
	const int height = GENERATE(600, 684);
	const test::TempDir dir;
	const auto logFile = dir.path() / "queue-ui.log";
	{
		const logging::Session log(logFile);
		test::UiApp app({1024, height});
		app.setDpRatio(1);
		const auto show = [&]
		{
			app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
			REQUIRE(app.waitUntil([&] { return open(app); }));
			click(app, "#mixdown-queue-toggle");
			REQUIRE(element(app, "#mixdown-queue-list").at("visible") == true);
			const int dialogHeight = element(app, "#export-mixdown-dialog").at("box").at("height").get<int>();
			CHECK(dialogHeight > 400);
			CHECK(dialogHeight <= height);
		};
		const auto entries = [&] { return app.call("mixdown.queueGet").at("entries"); };
		app.call("project.setTimeFormat", {{"timeFormat", "samples"}});
		app.call("transport.set", {{"left", 100}, {"right", 300}});
		show();
		type(app, "#mixdown-name", "First<&>");
		type(app, "#mixdown-folder", (dir.path() / "out").u8string());
		click(app, "#mixdown-queue-add");
		REQUIRE(app.waitUntil([&] { return entries().size() == 1; }));
		CHECK(entries()[0].at("settings").at("name") == "First<&>");
		CHECK(entries()[0].at("settings").at("start") == 100);
		CHECK(entries()[0].at("settings").at("end") == 300);
		type(app, "#mixdown-name", "Second");
		type(app, "#mixdown-start", "400");
		type(app, "#mixdown-end", "900");
		choose(app, "#mixdown-format", 2);
		choose(app, "#mixdown-channel-mode", 2);
		click(app, "#mixdown-queue-add");
		REQUIRE(app.waitUntil([&] { return entries().size() == 2; }));
		const Json second = entries()[1];
		click(app, "#mixdown-job-1");
		REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-name").at("value") == "First<&>"; }));
		CHECK(element(app, "#mixdown-format").at("value") == "wav");
		CHECK(element(app, "#mixdown-channel-mode").at("value") == "interleaved");
		CHECK(element(app, "#mixdown-start").at("value") == "100");
		CHECK(elements(app, "#mixdown-queue-update.primary").empty());
		click(app, "#mixdown-queue-expand");
		CHECK(element(app, "#mixdown-job-1 .queue-details").at("visible") == true);
		const Json firstBox = element(app, "#mixdown-job-1").at("box");
		const Json secondBox = element(app, "#mixdown-job-2").at("box");
		CHECK(firstBox.at("y").get<int>() + firstBox.at("height").get<int>() <= secondBox.at("y").get<int>());
		CHECK(firstBox.at("height").get<int>() > 22);
		app.screenshot("export-queue-" + std::to_string(height), {1024, height});
		click(app, "#mixdown-queue-collapse");
		CHECK(!element(app, "#mixdown-job-1 .queue-details").at("visible").get<bool>());
		type(app, "#mixdown-name", "Updated");
		click(app, "#mixdown-start");
		CHECK(!elements(app, "#mixdown-queue-update.primary").empty());
		click(app, "#mixdown-queue-update");
		REQUIRE(app.waitUntil([&] { return entries()[0].at("settings").at("name") == "Updated"; }));
		CHECK(entries()[1] == second);
		click(app, "#mixdown-queue-remove");
		REQUIRE(app.waitUntil([&] { return entries().size() == 1; }));
		CHECK(entries()[0] == second);
		click(app, "#mixdown-cancel");
		REQUIRE(app.waitUntil([&] { return !open(app); }));
		CHECK(app.call("job.list").at("jobs").empty());
		const auto project = (dir.path() / "queue.dawproject").u8string();
		app.call("project.save", {{"path", project}});
		app.call("project.new");
		app.call("project.load", {{"path", project}});
		show();
		click(app, "#mixdown-job-1");
		REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-format").at("value") == "flac"; }));
		CHECK(element(app, "#mixdown-name").at("value") == "Second");
		CHECK(element(app, "#mixdown-start").at("value") == "400");
		CHECK(element(app, "#mixdown-end").at("value") == "900");
		click(app, "#mixdown-queue-clear");
		REQUIRE(app.waitUntil([&] { return entries().empty(); }));
		CHECK(element(app, "#mixdown-queue-start").at("attributes").contains("disabled"));
		click(app, "#mixdown-cancel");
	}
	const auto log = test::readText(logFile);
	CHECK(log.find("Closing tag 'body' mismatched") == std::string::npos);
	CHECK(log.find("stack traceback:") == std::string::npos);
}

TEST_CASE("queue export through the dialog shows progress and ETA and cancels without clearing jobs", "[ui]")
{
	test::UiApp app({1024, 600});
	app.setDpRatio(1);
	const test::TempDir dir;
	addTrack(app, dir);
	app.call("transport.set", {{"left", 0}, {"right", 4800}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	const Json saved = app.call("mixdown.queueGet");
	test::HeldJob held(app.engine(), "mixdown.queueExport");
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	click(app, "#mixdown-queue-start");
	REQUIRE(app.waitUntil([&] { return held.held() && !elements(app, "#render-progress-dialog").empty(); }));
	CHECK(!open(app));
	CHECK(element(app, "#render-progress-dialog").at("box").at("width").get<int>() > 300);
	CHECK(element(app, "#render-progress-dialog").at("box").at("height").get<int>() > 100);
	CHECK_THAT(element(app, "#render-progress-time").value("text", std::string()), ContainsSubstring("Estimating"));
	clock->advance(10);
	app.engine().broadcast("job.progress",
		{{"job", held.job()}, {"kind", "mixdown.queueExport"}, {"progress", 0.25},
			{"detail", "Job 1/1 (0 remaining) - Mixdown: Rendering audio"}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return element(app, "#render-progress-time").value("text", std::string()).find("30 s") != std::string::npos;
		}));
	CHECK_THAT(element(app, "#render-progress-file").value("text", std::string()), ContainsSubstring("0 remaining"));
	CHECK(element(app, "#render-progress-time").at("box").at("height").get<int>() >= 14);
	CHECK(element(app, "#render-progress-file").at("box").at("height").get<int>() >= 14);
	app.screenshot("export-queue-progress", {1024, 600});
	clock->freeze(false);
	click(app, "#render-progress-dialog button[result=cancel]");
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, "#render-progress-dialog").empty() &&
				app.call("job.get", {{"job", held.job()}}).at("job").at("state") == "running";
		}));
	CHECK(held.release());
	REQUIRE(
		app.waitUntil([&] { return app.call("job.get", {{"job", held.job()}}).at("job").at("state") == "cancelled"; }));
	CHECK(app.call("mixdown.queueGet") == saved);
	CHECK(!std::filesystem::exists(dir.path() / "out"));
}

TEST_CASE("the queue UI validates settings and exports the saved choices without project reads on field edits", "[ui]")
{
	test::UiApp app({1024, 684});
	app.setDpRatio(1);
	const test::TempDir dir;
	addTrack(app, dir);
	app.call("transport.set", {{"left", 100}, {"right", 2100}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	click(app, "#mixdown-queue-toggle");
	const auto reads = std::make_shared<std::atomic<int>>(0);
	app.engine().setCommandRanHook(
		[reads](const std::string& command)
		{
			if (command == "project.get")
				++*reads;
		});
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	type(app, "#mixdown-name", "");
	click(app, "#mixdown-queue-add");
	CHECK(app.call("mixdown.queueGet").at("entries").empty());
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("name"));
	type(app, "#mixdown-name", "First");
	click(app, "#mixdown-dither");
	CHECK(element(app, "#mixdown-dither").at("attributes").contains("checked"));
	CHECK(reads->load() == 0);
	app.engine().setCommandRanHook({});
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	type(app, "#mixdown-name", "Second");
	choose(app, "#mixdown-format", 2);
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 2; }));
	click(app, "#mixdown-queue-start");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	Json job;
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json jobs = app.call("job.list").at("jobs");
			if (jobs.empty())
				return false;
			job = jobs.back();
			return job.at("state") != "running";
		},
		std::chrono::seconds(60)));
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	CHECK(job.at("kind") == "mixdown.queueExport");
	REQUIRE(job.at("result").at("entries").size() == 2);
	for (const auto& entry : job.at("result").at("entries"))
	{
		const auto reader = engine::AudioFileReader::open(entry.at("files")[0].at("path").get<std::string>());
		CHECK(reader->info().frames == 2000);
		const auto audio = samples(*reader);
		CHECK(std::any_of(audio.begin(), audio.end(), [](float value) { return value != 0.0F; }));
	}
	CHECK(std::filesystem::exists(dir.path() / "out" / "First.wav"));
	CHECK(std::filesystem::exists(dir.path() / "out" / "Second.flac"));
	REQUIRE(app.waitUntil([&] { return elements(app, "#render-progress-dialog").empty(); }));
}

TEST_CASE("queue selection preserves advanced settings and follows bounded queue changes", "[ui]")
{
	test::UiApp app({1024, 600});
	app.setDpRatio(1);
	const test::TempDir dir;
	const auto channel = addTrack(app, dir);
	app.call("project.setTimeFormat", {{"timeFormat", "samples"}});
	const Json settings = {{"folder", (dir.path() / "out").u8string()}, {"name", "Advanced"},
		{"channels", Json::array({channel})}, {"start", 100}, {"end", 500}, {"sampleRate", 64000}, {"point", "source"},
		{"tail", 2.0}, {"conflicts", "overwrite"},
		{"broadcastWave", {{"description", "Saved <metadata>"}, {"author", "Author"}, {"reference", "Reference"}}}};
	app.call("mixdown.queueAdd", {{"settings", settings}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-job-1");
	CHECK(element(app, "#mixdown-name").at("value") == "Advanced");
	CHECK(element(app, "#mixdown-sample-rate").at("value") == "64000");
	app.call("project.set", {{"sampleRate", 96000}});
	REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-start").at("value") == "200"; }));
	CHECK(element(app, "#mixdown-end").at("value") == "1000");
	type(app, "#mixdown-name", "Edited");
	click(app, "#mixdown-queue-update");
	REQUIRE(app.waitUntil(
		[&] { return app.call("mixdown.queueGet").at("entries")[0].at("settings").at("name") == "Edited"; }));
	const Json entry = app.call("mixdown.queueGet").at("entries")[0];
	for (const std::string key : {"sampleRate", "point", "tail", "conflicts", "broadcastWave"})
		CHECK(entry.at("settings").at(key) == settings.at(key));
	CHECK(entry.at("projectSampleRate") == 96000);
	CHECK(entry.at("settings").at("start") == 200);
	type(app, "#mixdown-end", "200");
	click(app, "#mixdown-queue-add");
	CHECK(app.call("mixdown.queueGet").at("entries").size() == 1);
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("range"));
	app.call("transport.set", {{"left", 300}, {"right", 600}});
	click(app, "#mixdown-use-locators");
	CHECK(element(app, "#mixdown-start").at("value") == "300");
	CHECK(element(app, "#mixdown-end").at("value") == "600");
	for (int i = 1; i < 20; ++i)
		app.call("mixdown.queueAdd", {{"settings", settings}});
	REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-queue-add").at("attributes").contains("disabled"); }));
	CHECK(element(app, "#mixdown-queue-update").at("attributes").contains("disabled"));
	app.call("mixdown.queueClear");
	REQUIRE(app.waitUntil([&] { return elements(app, "#mixdown-queue-list listitem").empty(); }));
	CHECK(app.call("job.list").at("jobs").empty());
	click(app, "#mixdown-cancel");
	Json stale = settings;
	stale["point"] = "output";
	app.call("mixdown.queueAdd", {{"settings", stale}});
	const Json track = app.call("project.get").at("tracks")[0].at("id");
	app.call("track.remove", {{"track", track}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-job-1");
	const std::string missing = "#mixdown-channel-" + std::to_string(channel);
	CHECK(element(app, missing).at("attributes").contains("checked"));
	click(app, "#mixdown-queue-update");
	CHECK(app.call("mixdown.queueGet").at("entries")[0].at("settings").at("channels") == stale.at("channels"));
	CHECK(!element(app, "#mixdown-message").value("text", std::string()).empty());
	click(app, missing);
	click(app, "#mixdown-channel-" + std::to_string(mainMixId(app)));
	click(app, "#mixdown-queue-update");
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.call("mixdown.queueGet").at("entries")[0].at("settings").at("channels") ==
				Json::array({mainMixId(app)});
		}));
	click(app, "#mixdown-cancel");
}

TEST_CASE("mixdown format presets restore only file settings in small windows", "[ui]")
{
	const int height = GENERATE(600, 684);
	test::UiApp app({1024, height});
	app.setDpRatio(1);
	const test::TempDir dir;
	app.call("project.setTimeFormat", {{"timeFormat", "samples"}});
	app.call("transport.set", {{"left", 100}, {"right", 300}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	click(app, "#mixdown-format-options-toggle");
	type(app, "#mixdown-preset-name", "Delivery <preset>");
	choose(app, "#mixdown-format", 2);
	choose(app, "#mixdown-bit-depth", -1);
	choose(app, "#mixdown-sample-rate", -1);
	choose(app, "#mixdown-channel-mode", 2);
	click(app, "#mixdown-preset-save");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.formatPresets").at("presets").size() == 1; }));
	const Json settings = app.call("mixdown.formatPresets").at("presets")[0].at("settings");
	CHECK(settings.at("format") == "flac");
	CHECK(settings.at("sampleFormat") == "int16");
	CHECK(settings.at("sampleRate") == 44100);
	CHECK(settings.at("channelMode") == "mono");
	choose(app, "#mixdown-format", -2);
	type(app, "#mixdown-name", "Keep this name");
	type(app, "#mixdown-folder", dir.path().u8string());
	type(app, "#mixdown-start", "120");
	click(app, "#mixdown-normalize");
	CHECK(element(app, "#mixdown-normalize").at("attributes").contains("checked"));
	choose(app, "#mixdown-conflicts", 1);
	choose(app, "#mixdown-format-preset", 1);
	CHECK(element(app, "#mixdown-conflicts").at("value") == "overwrite");
	CHECK(element(app, "#mixdown-format").at("value") == "flac");
	CHECK(element(app, "#mixdown-name").at("value") == "Keep this name");
	CHECK(element(app, "#mixdown-folder").at("value") == dir.path().u8string());
	CHECK(element(app, "#mixdown-start").at("value") == "120");
	CHECK(element(app, "#mixdown-normalize").at("attributes").contains("checked"));
	click(app, "#mixdown-cancel");
	app.restart();
	app.setDpRatio(1);
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	click(app, "#mixdown-format-options-toggle");
	choose(app, "#mixdown-format-preset", 1);
	CHECK(element(app, "#mixdown-format").at("value") == "flac");
	type(app, "#mixdown-preset-name", "Renamed");
	click(app, "#mixdown-preset-rename");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.formatPresets").at("presets")[0].at("name") == "Renamed"; }));
	click(app, "#mixdown-preset-remove");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.formatPresets").at("presets").empty(); }));
	CHECK(app.call("job.list").at("jobs").empty());
	app.call("mixdown.saveFormatPreset", {{"name", "External"}, {"settings", settings}});
	REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-format-preset").at("options").size() == 2; }));
	choose(app, "#mixdown-format-preset", 1);
	CHECK(element(app, "#mixdown-preset-name").at("value") == "External");
	click(app, "#mixdown-cancel");
}

TEST_CASE("mixdown Broadcast Wave controls reach saved jobs and exported files", "[ui]")
{
	test::UiApp app({1024, 600});
	app.setDpRatio(1);
	const test::TempDir dir;
	addTrack(app, dir);
	app.call("transport.set", {{"left", 0}, {"right", 1000}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	click(app, "#mixdown-format-options-toggle");
	click(app, "#mixdown-broadcast-wave");
	CHECK(element(app, "#mixdown-broadcast-wave").at("attributes").contains("checked"));
	type(app, "#mixdown-broadcast-description", "Description <&>");
	type(app, "#mixdown-broadcast-author", "An author");
	type(app, "#mixdown-broadcast-reference", "Reference");
	choose(app, "#mixdown-conflicts", 1);
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	CHECK(app.call("mixdown.queueGet").at("entries")[0].at("settings").at("broadcastWave").at("author") == "An author");
	choose(app, "#mixdown-format", 2);
	CHECK(element(app, "#mixdown-broadcast-wave").at("attributes").contains("disabled"));
	click(app, "#mixdown-job-1");
	CHECK(element(app, "#mixdown-broadcast-author").at("value") == "An author");
	std::filesystem::create_directories(dir.path() / "out");
	test::writeWav(dir.path() / "out" / "Mixdown.wav", {std::vector<float>(20, 0), 2, 48000});
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	const Json jobs = app.call("job.list").at("jobs");
	REQUIRE(jobs.size() == 1);
	const Json files = exported(app, jobs[0].at("id"));
	const auto reader = engine::AudioFileReader::open(files[0].at("path").get<std::string>());
	CHECK(reader->info().frames == 1000);
	CHECK(std::filesystem::path(files[0].at("path").get<std::string>()).filename() == "Mixdown.wav");
	const auto broadcast = reader->info().broadcast;
	REQUIRE(broadcast.has_value());
	if (broadcast.has_value())
	{
		CHECK(broadcast->originator == "An author");
		CHECK(broadcast->description == "Description <&>");
		CHECK(broadcast->originatorReference == "Reference");
	}
}

TEST_CASE("mixdown folder controls browse remember and open locations in small windows", "[ui]")
{
	const int height = GENERATE(600, 684);
	test::UiApp app({1024, height});
	app.setDpRatio(1);
	const test::TempDir dir;
	std::vector<std::filesystem::path> opened;
	app.appUi().openExternallyWith([&opened](const std::filesystem::path& path, bool) { opened.push_back(path); });
	const auto show = [&]
	{
		app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return open(app); }));
	};
	const auto recent = [&] { return app.call("settings.get", {{"key", "ui.mixdownRecentPaths"}}).at("value"); };
	const auto browse = [&](const std::vector<std::filesystem::path>& paths, const std::string& error = "")
	{
		click(app, "#mixdown-browse-folder");
		REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
		CHECK(app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Folder);
		CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, paths, error));
		app.shell().step(std::chrono::milliseconds(0));
	};
	show();
	const std::string initial = element(app, "#mixdown-folder").at("value").get<std::string>();
	browse({});
	CHECK(element(app, "#mixdown-folder").at("value") == initial);
	CHECK(recent().empty());
	const auto first = dir.path() / "First & spaces";
	const auto second = dir.path() / "Second";
	std::filesystem::create_directories(second);
	browse({first});
	REQUIRE(app.waitUntil([&] { return recent() == Json::array({first.u8string()}); }));
	CHECK(element(app, "#mixdown-folder").at("value") == first.u8string());
	browse({second});
	REQUIRE(app.waitUntil([&] { return recent() == Json::array({second.u8string(), first.u8string()}); }));
	browse({first});
	REQUIRE(app.waitUntil([&] { return recent() == Json::array({first.u8string(), second.u8string()}); }));
	choose(app, "#mixdown-recent-paths", 2);
	CHECK(element(app, "#mixdown-folder").at("value") == second.u8string());
	click(app, "#mixdown-open-folder");
	REQUIRE(opened.size() == 1);
	CHECK(opened[0] == second);
	browse({}, "Folder unavailable");
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("Folder unavailable"));
	CHECK(element(app, "#mixdown-folder").at("value") == second.u8string());
	browse({std::filesystem::u8path(initial)});
	CHECK(recent().size() == 2); // The default Mixdown folder is never in Recent Paths.
	click(app, "#mixdown-cancel");
	app.restart();
	app.setDpRatio(1);
	show();
	CHECK(element(app, "#mixdown-recent-paths").at("options").size() == 3);
	click(app, "#mixdown-clear-paths");
	REQUIRE(app.waitUntil([&] { return recent().empty(); }));
	CHECK(element(app, "#mixdown-recent-paths").at("options").size() == 1);
	click(app, "#mixdown-browse-folder");
	REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
	const auto pending = app.shell().fileDialogs().begin()->first;
	app.call("project.new");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	CHECK(app.shell().answerFileDialog(pending, {first}));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(recent().empty()); // An old chooser cannot change another project's dialog.
	show();
	CHECK(element(app, "#mixdown-folder").at("value") != first.u8string());
	click(app, "#mixdown-cancel");
}

TEST_CASE("mixdown Keep Dialog Open keeps settings editable and progress cancellable", "[ui]")
{
	test::UiApp app({1024, 600});
	app.setDpRatio(1);
	const test::TempDir dir;
	addTrack(app, dir);
	app.call("transport.set", {{"left", 0}, {"right", 1000}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	click(app, "#mixdown-keep-open");
	CHECK(element(app, "#mixdown-keep-open").at("attributes").contains("checked"));
	test::HeldJob held(app.engine(), "mixdown.export");
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return held.held() && !elements(app, "#render-progress-dialog").empty(); }));
	CHECK(open(app));
	click(app, "#render-progress-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return elements(app, "#render-progress-dialog").empty(); }));
	CHECK(held.release());
	REQUIRE(
		app.waitUntil([&] { return app.call("job.get", {{"job", held.job()}}).at("job").at("state") == "cancelled"; }));
	CHECK(open(app));
	type(app, "#mixdown-name", "Next take");
	CHECK(element(app, "#mixdown-name").at("value") == "Next take");
	REQUIRE(app.waitUntil([&] { return !element(app, "#mixdown-export").at("attributes").contains("disabled"); }));
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json jobs = app.call("job.list").at("jobs");
			return jobs.size() == 2 && jobs.back().at("state") == "done";
		}));
	CHECK(open(app));
	CHECK(std::filesystem::exists(dir.path() / "out" / "Next take.wav"));
	click(app, "#mixdown-cancel");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
}

TEST_CASE("mixdown channel search preserves checked channels without project reads", "[ui]")
{
	test::UiApp app({1024, 684});
	app.setDpRatio(1);
	const test::TempDir dir;
	const auto channel = addTrack(app, dir);
	app.call("transport.set", {{"left", 0}, {"right", 1000}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	const auto output = mainMixId(app);
	const auto reads = std::make_shared<std::atomic<int>>(0);
	app.engine().setCommandRanHook(
		[reads](const std::string& command)
		{
			if (command == "project.get")
				++*reads;
		});
	type(app, "#mixdown-channel-search", "LEAD");
	CHECK(element(app, "#mixdown-channel-" + std::to_string(channel)).at("visible") == true);
	CHECK(!element(app, "#mixdown-channel-" + std::to_string(output)).at("visible").get<bool>());
	click(app, "#mixdown-channel-" + std::to_string(channel));
	CHECK(element(app, "#mixdown-channel-" + std::to_string(channel)).at("attributes").contains("checked"));
	type(app, "#mixdown-channel-search", "No match");
	CHECK(!element(app, "#mixdown-channel-" + std::to_string(channel)).at("visible").get<bool>());
	type(app, "#mixdown-channel-search", "");
	CHECK(element(app, "#mixdown-channel-" + std::to_string(channel)).at("attributes").contains("checked"));
	CHECK(element(app, "#mixdown-channel-" + std::to_string(output)).at("attributes").contains("checked"));
	CHECK(reads->load() == 0);
	app.engine().setCommandRanHook({});
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	CHECK(app.call("mixdown.queueGet").at("entries")[0].at("settings").at("channels").size() == 2);
	click(app, "#mixdown-cancel");
}

TEST_CASE("mixdown opens only existing destination folders from queued jobs", "[ui]")
{
	const int height = GENERATE(600, 684);
	test::UiApp app({1024, height});
	app.setDpRatio(1);
	const test::TempDir dir;
	addTrack(app, dir);
	const Json commands = app.keys().commands();
	CHECK(std::none_of(commands.begin(), commands.end(),
		[](const Json& command) { return command.at("command") == "file.chooseMixdownFolder"; }));
	const auto file = dir.path() / "tone.wav";
	const auto missing = dir.path() / "Missing & folder";
	const auto folder = dir.path() / "Existing & folder";
	std::filesystem::create_directories(folder);
	const auto channel = mainMixId(app);
	for (const auto& path : {file, missing, folder})
		app.call("mixdown.queueAdd",
			{{"settings",
				{{"folder", path.u8string()}, {"name", "Export"}, {"channels", Json::array({channel})}, {"start", 0},
					{"end", 1000}}}});
	std::vector<std::filesystem::path> opened;
	app.appUi().openExternallyWith([&opened](const std::filesystem::path& path, bool) { opened.push_back(path); });
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-job-1");
	CHECK(element(app, "#mixdown-folder").at("value") == file.u8string());
	click(app, "#mixdown-open-folder");
	CHECK(opened.empty());
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("not a folder"));
	click(app, "#mixdown-job-2");
	CHECK(element(app, "#mixdown-folder").at("value") == missing.u8string());
	click(app, "#mixdown-open-folder");
	CHECK(opened.empty());
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("does not exist"));
	click(app, "#mixdown-job-3");
	click(app, "#mixdown-open-folder");
	REQUIRE(opened.size() == 1);
	CHECK(opened[0] == folder);
	CHECK(element(app, "#mixdown-message").value("text", std::string()).empty());
	click(app, "#mixdown-cancel");
}

TEST_CASE("mixdown WAV compatibility controls save and restore presets and queued settings", "[ui]")
{
	const int height = GENERATE(600, 684);
	test::UiApp app({1024, height});
	app.setDpRatio(1);
	const test::TempDir dir;
	addTrack(app, dir);
	app.call("transport.set", {{"left", 0}, {"right", 1001}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	click(app, "#mixdown-format-options-toggle");
	CHECK(!element(app, "#mixdown-no-extensible").at("attributes").contains("checked"));
	CHECK(!element(app, "#mixdown-no-rf64").at("attributes").contains("checked"));
	click(app, "#mixdown-no-extensible");
	click(app, "#mixdown-no-rf64");
	type(app, "#mixdown-preset-name", "Compatible WAV");
	click(app, "#mixdown-preset-save");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.formatPresets").at("presets").size() == 1; }));
	CHECK(app.call("mixdown.formatPresets").at("presets")[0].at("settings").at("rf64") == false);
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	CHECK(app.call("mixdown.queueGet").at("entries")[0].at("settings").at("waveExtensible") == false);
	click(app, "#mixdown-no-extensible");
	CHECK(element(app, "#mixdown-format-preset").at("value").get<std::string>().empty());
	choose(app, "#mixdown-format-preset", 1);
	CHECK(element(app, "#mixdown-no-extensible").at("attributes").contains("checked"));
	choose(app, "#mixdown-format", 1);
	CHECK(element(app, "#mixdown-no-rf64").at("attributes").contains("disabled"));
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 2; }));
	const Json aiff = app.call("mixdown.queueGet").at("entries")[1].at("settings");
	CHECK(!aiff.contains("waveExtensible"));
	CHECK(!aiff.contains("rf64"));
	click(app, "#mixdown-job-1");
	CHECK(element(app, "#mixdown-format").at("value") == "wav");
	CHECK(element(app, "#mixdown-no-rf64").at("attributes").contains("checked"));
	CHECK(!element(app, "#mixdown-no-rf64").at("attributes").contains("disabled"));
	click(app, "#mixdown-cancel");
}

TEST_CASE("mixdown FLAC compression controls affect queued jobs and exported files", "[ui]")
{
	const int height = GENERATE(600, 684);
	test::UiApp app({1024, height});
	app.setDpRatio(1);
	const test::TempDir dir;
	addTrack(app, dir);
	app.call("transport.set", {{"left", 0}, {"right", 1001}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	click(app, "#mixdown-format-options-toggle");
	CHECK(element(app, "#mixdown-flac-compression").at("attributes").contains("disabled"));
	choose(app, "#mixdown-format", 2);
	CHECK(!element(app, "#mixdown-flac-compression").at("attributes").contains("disabled"));
	CHECK(element(app, "#mixdown-flac-compression").at("value") == "5");
	choose(app, "#mixdown-flac-compression", 3);
	CHECK(element(app, "#mixdown-flac-compression").at("value") == "8");
	type(app, "#mixdown-preset-name", "Small FLAC");
	click(app, "#mixdown-preset-save");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.formatPresets").at("presets").size() == 1; }));
	CHECK(app.call("mixdown.formatPresets").at("presets")[0].at("settings").at("flacCompression") == 8);
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	const Json settings = app.call("mixdown.queueGet").at("entries")[0].at("settings");
	CHECK(settings.at("flacCompression") == 8);
	CHECK(!settings.contains("rf64"));
	CHECK(!settings.contains("waveExtensible"));
	choose(app, "#mixdown-flac-compression", -8);
	click(app, "#mixdown-job-1");
	CHECK(element(app, "#mixdown-flac-compression").at("value") == "8");
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json jobs = app.call("job.list").at("jobs");
			return !jobs.empty() && jobs.back().at("state") != "running";
		}));
	CHECK(app.call("job.list").at("jobs").back().at("state") == "done");
	const auto reader = engine::AudioFileReader::open((dir.path() / "out" / "Mixdown.flac").u8string());
	CHECK(reader->info().frames == 1001);
}

TEST_CASE("mixdown naming scheme and real-time controls reach saved jobs and exported files", "[ui]")
{
	const int height = GENERATE(600, 684);
	test::UiApp app({1024, height});
	app.setDpRatio(1);
	const test::TempDir dir;
	const uint64_t lead = addTrack(app, dir);
	app.call("transport.set", {{"left", 0}, {"right", 1000}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	click(app, "#mixdown-channel-" + std::to_string(mainMixId(app)));
	click(app, "#mixdown-channel-" + std::to_string(lead));
	click(app, "#mixdown-naming-toggle");
	CHECK(element(app, "#mixdown-scheme-preview").value("text", std::string()).empty());
	click(app, "#mixdown-scheme-use");
	choose(app, "#mixdown-scheme-attribute", 1); // Free Text
	type(app, "#mixdown-scheme-text", "take");
	click(app, "#mixdown-scheme-add");
	choose(app, "#mixdown-scheme-attribute", 3); // Channel Name
	click(app, "#mixdown-scheme-add");
	type(app, "#mixdown-scheme-separator", "_");
	type(app, "#mixdown-scheme-counter", "5");
	choose(app, "#mixdown-scheme-attribute", 2); // Counter
	click(app, "#mixdown-scheme-add");
	choose(app, "#mixdown-scheme-digits", 2);
	CHECK_THAT(element(app, "#mixdown-scheme-result").value("text", std::string()),
		ContainsSubstring("take | Channel Name | Counter"));
	REQUIRE(app.waitUntil(
		[&] { return element(app, "#mixdown-scheme-preview").value("text", std::string()) == "take_Lead_005"; }));
	click(app, "#mixdown-realtime");
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	const Json saved = app.call("mixdown.queueGet").at("entries")[0].at("settings");
	CHECK(saved.at("realTime") == true);
	CHECK(saved.at("namingScheme").at("separator") == "_");
	CHECK(saved.at("namingScheme").at("counterStart") == 5);
	CHECK(saved.at("namingScheme").at("digits") == 3);
	REQUIRE(saved.at("namingScheme").at("attributes").size() == 3);
	CHECK(saved.at("namingScheme").at("attributes")[0] == Json({{"type", "freeText"}, {"text", "take"}}));
	CHECK(saved.at("namingScheme").at("attributes")[1] == Json({{"type", "channelName"}}));

	// A saved job brings its scheme back, and one without a scheme clears it.
	click(app, "#mixdown-scheme-clear");
	click(app, "#mixdown-realtime");
	CHECK(element(app, "#mixdown-scheme-result").value("text", std::string()).empty());
	click(app, "#mixdown-job-1");
	CHECK_THAT(element(app, "#mixdown-scheme-result").value("text", std::string()),
		ContainsSubstring("take | Channel Name | Counter"));
	CHECK(element(app, "#mixdown-realtime").at("attributes").contains("checked"));
	CHECK(element(app, "#mixdown-scheme-separator").at("value") == "_");

	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	const Json jobs = app.call("job.list").at("jobs");
	REQUIRE(jobs.size() == 1);
	const Json files = exported(app, jobs[0].at("id"));
	REQUIRE(files.size() == 1);
	CHECK(std::filesystem::path(files[0].at("path").get<std::string>()).filename() == "take_Lead_005.wav");
}

TEST_CASE("mixdown naming schemes are saved, loaded and deleted in the dialog", "[ui]")
{
	const int height = GENERATE(600, 684);
	test::UiApp app({1024, height});
	app.setDpRatio(1);
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	click(app, "#mixdown-naming-toggle");
	CHECK(element(app, "#mixdown-scheme-preset").at("options").size() == 1);
	// The wheel scrolls at once: a smooth scroll would go on under the next clicks and close an open list.
	app.main().context().SetDefaultScrollBehavior(Rml::ScrollBehavior::Instant, 1.0F);
	app.ui().wheel(std::nullopt, {"#mixdown-scheme-name", 0, std::nullopt}, 0, 30);
	app.shell().step(std::chrono::milliseconds(0));
	app.screenshot("export-naming-schemes-" + std::to_string(height), {1024, height});
	click(app, "#mixdown-scheme-save"); // nothing to save yet
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("Add attributes"));
	CHECK(app.call("mixdown.namingSchemes").at("presets").empty());
	choose(app, "#mixdown-scheme-attribute", 1); // Free Text
	REQUIRE(element(app, "#mixdown-scheme-attribute").at("value") == "freeText");
	type(app, "#mixdown-scheme-text", "take");
	click(app, "#mixdown-scheme-add");
	choose(app, "#mixdown-scheme-attribute", 3); // Channel Name
	REQUIRE(element(app, "#mixdown-scheme-attribute").at("value") == "channelName");
	click(app, "#mixdown-scheme-add");
	type(app, "#mixdown-scheme-separator", "_");
	type(app, "#mixdown-scheme-name", "Stems <1>");
	click(app, "#mixdown-scheme-save");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.namingSchemes").at("presets").size() == 1; }));
	const Json saved = app.call("mixdown.namingSchemes").at("presets")[0];
	CHECK(saved.at("name") == "Stems <1>");
	CHECK(saved.at("scheme").at("separator") == "_");
	REQUIRE(saved.at("scheme").at("attributes").size() == 2);
	CHECK(saved.at("scheme").at("attributes")[0] == Json({{"type", "freeText"}, {"text", "take"}}));
	REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-scheme-preset").at("options").size() == 2; }));
	CHECK(element(app, "#mixdown-scheme-preset").at("value") == "Stems <1>");
	CHECK(!element(app, "#mixdown-scheme-use").at("attributes").contains("checked")); // saving doesn't use it

	// Choosing it brings the scheme back, and turns Use Naming Scheme on.
	click(app, "#mixdown-scheme-clear");
	type(app, "#mixdown-scheme-separator", "+");
	choose(app, "#mixdown-scheme-preset", -1);
	REQUIRE(element(app, "#mixdown-scheme-preset").at("value") == "");
	choose(app, "#mixdown-scheme-preset", 1);
	REQUIRE(element(app, "#mixdown-scheme-preset").at("value") == "Stems <1>");
	CHECK_THAT(
		element(app, "#mixdown-scheme-result").value("text", std::string()), ContainsSubstring("take | Channel Name"));
	CHECK(element(app, "#mixdown-scheme-separator").at("value") == "_");
	CHECK(element(app, "#mixdown-scheme-use").at("attributes").contains("checked"));
	CHECK(element(app, "#mixdown-scheme-name").at("value") == "Stems <1>");

	// A scheme saved elsewhere appears, and Delete Scheme removes the chosen one.
	app.call("mixdown.saveNamingScheme", {{"name", "External"}, {"scheme", {{"attributes", {{{"type", "counter"}}}}}}});
	REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-scheme-preset").at("options").size() == 3; }));
	click(app, "#mixdown-scheme-delete");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.namingSchemes").at("presets").size() == 1; }));
	CHECK(app.call("mixdown.namingSchemes").at("presets")[0].at("name") == "External");
	REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-scheme-preset").at("options").size() == 2; }));
	click(app, "#mixdown-cancel");
}

TEST_CASE("mixdown name and path options use the project's name and folders", "[ui]")
{
	test::UiApp app({1024, 600});
	app.setDpRatio(1);
	const test::TempDir dir;
	addTrack(app, dir);
	app.call("transport.set", {{"left", 0}, {"right", 1000}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	// A project without a file has no folders to use.
	const std::string initial = element(app, "#mixdown-folder").at("value").get<std::string>();
	click(app, "#mixdown-use-audio-folder");
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("save it first"));
	CHECK(element(app, "#mixdown-folder").at("value") == initial);
	click(app, "#mixdown-use-mixdown-folder");
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("save it first"));
	CHECK(element(app, "#mixdown-folder").at("value") == initial);
	click(app, "#mixdown-cancel");

	const auto project = dir.path() / "My Song.dawproject";
	app.call("project.save", {{"path", project.u8string()}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	type(app, "#mixdown-name", "Something else");
	type(app, "#mixdown-folder", (dir.path() / "elsewhere").u8string());
	click(app, "#mixdown-name-project");
	CHECK(element(app, "#mixdown-name").at("value") == "My Song");
	click(app, "#mixdown-use-audio-folder");
	CHECK(std::filesystem::u8path(element(app, "#mixdown-folder").at("value").get<std::string>()) ==
		std::filesystem::u8path(app.call("project.location").at("mediaFolder").get<std::string>()));
	click(app, "#mixdown-use-mixdown-folder");
	CHECK(std::filesystem::u8path(element(app, "#mixdown-folder").at("value").get<std::string>()) ==
		dir.path() / "Mixdown");

	app.screenshot("export-name-path-options", {1024, 600});
	// Auto Update Name numbers the name, and a kept dialog counts on after each export.
	click(app, "#mixdown-auto-name");
	CHECK(element(app, "#mixdown-name").at("value") == "My Song_01");
	click(app, "#mixdown-keep-open");
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-name").at("value") == "My Song_02"; }));
	REQUIRE(app.waitUntil([&] { return !element(app, "#mixdown-export").at("attributes").contains("disabled"); }));
	CHECK(std::filesystem::exists(dir.path() / "Mixdown" / "My Song_01.wav"));
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-name").at("value") == "My Song_03"; }));
	REQUIRE(app.waitUntil([&] { return !element(app, "#mixdown-export").at("attributes").contains("disabled"); }));
	CHECK(std::filesystem::exists(dir.path() / "Mixdown" / "My Song_02.wav"));
	click(app, "#mixdown-cancel");

	// Without Keep Dialog Open the dialog closes, and the next one goes on with the number and the option.
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	CHECK(element(app, "#mixdown-name").at("value") == "My Song_03");
	CHECK(element(app, "#mixdown-auto-name").at("attributes").contains("checked"));
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	REQUIRE(app.waitUntil([&] { return std::filesystem::exists(dir.path() / "Mixdown" / "My Song_03.wav"); }));
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	CHECK(element(app, "#mixdown-name").at("value") == "My Song_04");
	CHECK(element(app, "#mixdown-auto-name").at("attributes").contains("checked"));

	// A name without a number is exported as it is, and the next one is numbered.
	click(app, "#mixdown-name-project");
	click(app, "#mixdown-keep-open");
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-name").at("value") == "My Song_01"; }));
	REQUIRE(app.waitUntil([&] { return !element(app, "#mixdown-export").at("attributes").contains("disabled"); }));
	CHECK(std::filesystem::exists(dir.path() / "Mixdown" / "My Song.wav"));
	click(app, "#mixdown-cancel");
}

TEST_CASE("the mixdown dialog exports cycle markers and arranger chains with the chosen effects", "[ui]")
{
	const int height = GENERATE(600, 684);
	test::UiApp app({1024, height});
	app.setDpRatio(1);
	const test::TempDir dir;
	const uint64_t lead = addTrack(app, dir);
	const Json markerTrack = app.call("track.add", {{"type", "marker"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto marker = [&](int64_t position, int64_t end, const char* name)
	{
		return app
			.call("marker.add",
				{{"track", markerTrack}, {"type", "cycle"}, {"position", position}, {"end", end}, {"name", name}})
			.at("marker")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t verse = marker(0, 1000, "Verse");
	const uint64_t refrain = marker(1000, 3000, "Refrain");
	app.call("track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	const Json event = app.call("arranger.add", {{"position", 500}, {"end", 1200}}).at("event").at("id");
	const Json chain = app.call("arranger.get").at("chain");
	app.call("arranger.setChain", {{"chain", chain}, {"steps", {{{"event", event}, {"repeats", 2}}}}});
	const Json other = app.call("arranger.addChain", {{"name", "Other"}}).at("chain").at("id");
	app.call("arranger.setChain", {{"chain", other}, {"steps", {{{"event", event}}}}});
	// No locator range: the other ranges don't need one.
	app.call("transport.set", {{"left", 0}, {"right", 0}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	click(app, "#mixdown-channel-" + std::to_string(mainMixId(app)));
	click(app, "#mixdown-channel-" + std::to_string(lead));
	choose(app, "#mixdown-processing", 3); // + Master/Groups/Sends
	choose(app, "#mixdown-range", 1);      // Cycle Markers
	CHECK(element(app, "#mixdown-start").at("attributes").contains("disabled"));
	click(app, "#mixdown-export");
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("cycle marker"));
	click(app, "#mixdown-range-" + std::to_string(verse));
	click(app, "#mixdown-range-" + std::to_string(refrain));
	app.screenshot("export-ranges-" + std::to_string(height), {1024, height});

	// The preview has the markers' names.
	click(app, "#mixdown-naming-toggle");
	choose(app, "#mixdown-scheme-attribute", 7); // Cycle Marker Name
	click(app, "#mixdown-scheme-add");
	click(app, "#mixdown-scheme-use");
	REQUIRE(app.waitUntil(
		[&] { return element(app, "#mixdown-scheme-preview").value("text", std::string()) == "Verse , Refrain"; }));
	choose(app, "#mixdown-range", 1); // Arranger Chains, with a second one
	click(app, "#mixdown-range-" + chain.dump());
	click(app, "#mixdown-range-" + other.dump());
	click(app, "#mixdown-scheme-clear");
	choose(app, "#mixdown-scheme-attribute", -1); // Counter
	click(app, "#mixdown-scheme-add");
	REQUIRE(
		app.waitUntil([&] { return element(app, "#mixdown-scheme-preview").value("text", std::string()) == "1 , 2"; }));
	click(app, "#mixdown-range-" + chain.dump());
	click(app, "#mixdown-range-" + other.dump());
	choose(app, "#mixdown-range", -1);
	click(app, "#mixdown-scheme-clear");
	choose(app, "#mixdown-scheme-attribute", 1);
	click(app, "#mixdown-scheme-add");
	click(app, "#mixdown-naming-toggle");

	// A saved job keeps the range and the effects, and brings them back.
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	const Json saved = app.call("mixdown.queueGet").at("entries")[0].at("settings");
	CHECK(saved.at("cycleMarkers") == Json({verse, refrain}));
	CHECK(saved.at("processing") == "completeSignalPathMasterFx");
	CHECK(!saved.contains("start"));
	choose(app, "#mixdown-range", 1);       // Arranger Chains
	choose(app, "#mixdown-processing", -3); // Inserts and Strip
	click(app, "#mixdown-range-" + chain.dump());
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 2; }));
	CHECK(app.call("mixdown.queueGet").at("entries")[1].at("settings").at("arrangerChains") == Json::array({chain}));
	click(app, "#mixdown-job-1");
	CHECK(element(app, "#mixdown-range").at("value") == "cycleMarkers");
	CHECK(element(app, "#mixdown-processing").at("value") == "completeSignalPathMasterFx");
	CHECK(element(app, "#mixdown-range-" + std::to_string(verse)).at("attributes").contains("checked"));

	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	const Json files = exported(app, app.call("job.list").at("jobs")[0].at("id"));
	REQUIRE(files.size() == 2);
	CHECK(files[0].at("frames") == 1000);
	CHECK(files[1].at("frames") == 2000);
	CHECK(std::filesystem::path(files[1].at("path").get<std::string>()).filename() == "Refrain.wav");
}

TEST_CASE("Always Ask in the mixdown dialog asks before it writes over files", "[ui]")
{
	test::UiApp app({1024, 684});
	app.setDpRatio(1);
	const test::TempDir dir;
	addTrack(app, dir);
	app.call("transport.set", {{"left", 0}, {"right", 1000}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	type(app, "#mixdown-name", "mix");
	click(app, "#mixdown-format-options-toggle");
	choose(app, "#mixdown-conflicts", -1); // Always Ask
	click(app, "#mixdown-keep-open");
	const auto jobs = [&] { return app.call("job.list").at("jobs"); };
	const auto finished = [&](size_t count)
	{
		REQUIRE(app.waitUntil(
			[&]
			{
				return jobs().size() == count &&
					!element(app, "#mixdown-export").at("attributes").contains("disabled") &&
					elements(app, "#render-progress-dialog").empty();
			}));
		return std::filesystem::path(exported(app, jobs()[count - 1].at("id"))[0].at("path").get<std::string>())
			.filename();
	};
	const auto asking = [&] { return !elements(app, "#export-mixdown-dialog.asking").empty(); };
	// Nothing there yet: it doesn't ask.
	click(app, "#mixdown-export");
	CHECK(finished(1) == "mix.wav");
	CHECK(!asking());

	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil(asking));
	const auto question = [&] { return element(app, "#mixdown-question").value("text", std::string()); };
	CHECK_THAT(question(), ContainsSubstring("mix.wav"));
	CHECK(jobs().size() == 1);
	// Another message doesn't take its place.
	click(app, "#mixdown-use-audio-folder");
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("save it first"));
	CHECK(asking());
	CHECK_THAT(question(), ContainsSubstring("mix.wav"));
	click(app, "#mixdown-ask-unique");
	CHECK(finished(2) == "mix (2).wav");
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil(asking));
	click(app, "#mixdown-ask-overwrite");
	CHECK(finished(3) == "mix.wav");

	// A change of the settings takes the question back.
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil(asking));
	click(app, "#mixdown-dither");
	CHECK(!asking());
	CHECK(question().empty());

	// The queue asks for its jobs too, and its changes, here or by another client, take the question back.
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	click(app, "#mixdown-queue-start");
	REQUIRE(app.waitUntil(asking));
	click(app, "#mixdown-queue-add");
	CHECK(!asking());
	CHECK(question().empty());
	click(app, "#mixdown-queue-start");
	REQUIRE(app.waitUntil(asking));
	app.call("mixdown.queueRemove", {{"index", 1}});
	REQUIRE(app.waitUntil([&] { return !asking(); }));
	click(app, "#mixdown-queue-start");
	REQUIRE(app.waitUntil(asking));
	CHECK(jobs().size() == 3);
	click(app, "#mixdown-ask-overwrite");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	REQUIRE(app.waitUntil([&] { return jobs().size() == 4 && jobs()[3].at("state") == "done"; }));
	CHECK(jobs()[3].at("result").at("entries")[0].at("files")[0].at("path").get<std::string>().find("mix.wav") !=
		std::string::npos);
	CHECK(!std::filesystem::exists(dir.path() / "out" / "mix (3).wav"));
}

TEST_CASE("the mixdown dialog's metadata, After Export and Update Display reach the export and saved jobs", "[ui]")
{
	const int height = GENERATE(600, 684);
	test::UiApp app({1024, height});
	app.setDpRatio(1);
	const test::TempDir dir;
	addTrack(app, dir);
	const auto markerTrack = [&]
	{ return app.call("track.add", {{"type", "marker"}, {"timeBase", "linear"}}).at("track").at("id"); };
	const Json first = markerTrack();
	const Json second = markerTrack();
	const Json parent = app.call("poolFolder.add", {{"name", "Mixes"}}).at("folder").at("id");
	const Json child = app.call("poolFolder.add", {{"name", "Rough"}, {"parent", parent}}).at("folder").at("id");
	app.call("transport.set", {{"left", 0}, {"right", 2000}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	const auto has = [&app](const std::string& selector, const char* attribute)
	{ return element(app, selector).at("attributes").contains(attribute); };

	// Real Time Export always updates the meters.
	CHECK(!has("#mixdown-update-display", "disabled"));
	click(app, "#mixdown-realtime");
	CHECK(has("#mixdown-update-display", "disabled"));
	CHECK(has("#mixdown-update-display", "checked"));
	click(app, "#mixdown-realtime");
	CHECK(!has("#mixdown-update-display", "disabled"));

	// Only files that go into the pool have a pool folder.
	CHECK(has("#mixdown-pool-folder", "disabled"));
	choose(app, "#mixdown-after-export", 2); // Create Audio Track
	CHECK(!has("#mixdown-pool-folder", "disabled"));
	choose(app, "#mixdown-pool-folder", 2); // after Audio and Mixes
	CHECK(element(app, "#mixdown-pool-folder").at("value") == child.dump());

	click(app, "#mixdown-format-options-toggle");
	click(app, "#mixdown-marker-chunk");
	// All marker tracks at first; without any there is nothing to insert.
	click(app, "#mixdown-range-" + second.dump());
	click(app, "#mixdown-range-" + first.dump());
	click(app, "#mixdown-export");
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("marker track"));
	click(app, "#mixdown-range-" + first.dump());
	CHECK(has("#mixdown-ixml-tempo", "disabled"));
	click(app, "#mixdown-ixml");
	click(app, "#mixdown-ixml-tempo");
	app.screenshot("export-metadata-" + std::to_string(height), {1024, height});

	// A saved job keeps the options and brings them back.
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	const Json saved = app.call("mixdown.queueGet").at("entries")[0].at("settings");
	CHECK(saved.at("markerChunk") == Json::array({first}));
	CHECK(saved.at("ixml") == Json({{"tempo", true}, {"dualMono", false}}));
	CHECK(saved.at("afterExport") == "createAudioTrack");
	CHECK(saved.at("poolFolder") == child);
	CHECK(saved.at("updateDisplay") == true);
	click(app, "#mixdown-marker-chunk");
	click(app, "#mixdown-ixml");
	click(app, "#mixdown-update-display");
	choose(app, "#mixdown-after-export", -2);
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 2; }));
	const Json plain = app.call("mixdown.queueGet").at("entries")[1].at("settings");
	for (const char* key : {"markerChunk", "ixml", "afterExport", "poolFolder", "updateDisplay"})
		CHECK(!plain.contains(key));
	click(app, "#mixdown-job-1");
	CHECK(has("#mixdown-marker-chunk", "checked"));
	CHECK(has("#mixdown-range-" + first.dump(), "checked"));
	CHECK(!has("#mixdown-range-" + second.dump(), "checked"));
	CHECK(has("#mixdown-ixml-tempo", "checked"));
	CHECK(has("#mixdown-update-display", "checked"));
	CHECK(element(app, "#mixdown-after-export").at("value") == "createAudioTrack");
	CHECK(element(app, "#mixdown-pool-folder").at("value") == child.dump());

	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	const Json id = app.call("job.list").at("jobs")[0].at("id");
	REQUIRE(exported(app, id).size() == 1);
	const Json result = app.call("job.get", {{"job", id}}).at("job").at("result");
	const Json project = app.call("project.get");
	REQUIRE(result.at("events").size() == 1);
	CHECK(project.at("tracks").size() == 4);
	const Json& clips = project.at("clips");
	CHECK(std::any_of(clips.begin(), clips.end(),
		[&](const Json& clip) { return clip.at("id") == result.at("clips")[0] && clip.at("folder") == child; }));

	// A saved job's marker track and pool folder that are gone say so.
	app.call("track.remove", {{"track", first}});
	app.call("poolFolder.remove", {{"folder", child}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-job-1");
	CHECK_THAT(element(app, "#mixdown-markerChunk").value("text", std::string()),
		ContainsSubstring("Missing marker track (" + first.dump() + ")"));
	const Json folders = element(app, "#mixdown-pool-folder").at("options");
	CHECK(folders.at(folders.size() - 1).at("text") == "Missing pool folder (" + child.dump() + ")");
}

TEST_CASE("After Export's Create New Project opens the new project and asks about unsaved changes first", "[ui]")
{
	test::UiApp app({1024, 700});
	const test::TempDir dir;
	addTrack(app, dir); // an unsaved change
	app.call("transport.set", {{"left", 0}, {"right", 2000}});
	const bool queue = GENERATE(false, true);
	INFO("queue " << queue);
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	type(app, "#mixdown-name", "song");
	choose(app, "#mixdown-after-export", 1);
	if (queue)
	{
		click(app, "#mixdown-queue-toggle");
		click(app, "#mixdown-queue-add");
		REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
		click(app, "#mixdown-queue-start");
	}
	else
	{
		click(app, "#mixdown-export");
	}
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	REQUIRE(
		app.waitUntil([&] { return elements(app, "#discard-changes-dialog").size() == 1; }, std::chrono::seconds(60)));
	click(app, "#discard-changes-dialog button[result=\"ok\"]");
	const std::string file = (dir.path() / "out" / "song.dawproject").u8string();
	REQUIRE(app.waitUntil([&] { return app.call("project.location").at("file") == file; }));
	const Json project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 1);
	CHECK(project.at("audioEvents").size() == 1);
}

TEST_CASE("the mixdown dialog lists only the channels selected in the mixer or the track list", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(1);
	app.appUi().showProject();
	const test::TempDir dir;
	const uint64_t lead = addTrack(app, dir);
	const Json other = app.call("track.add", {{"type", "audio"}, {"name", "Other"}});
	const auto channel = other.at("channel").at("id").get<uint64_t>();
	const auto track = other.at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil(
		[&]
		{
			app.appUi().trackList()->select({track});
			return app.appUi().trackList()->selection() == std::vector<uint64_t>{track};
		}));
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	const auto listed = [&app](uint64_t id)
	{ return element(app, "#mixdown-channel-" + std::to_string(id)).at("visible").get<bool>(); };
	const uint64_t main = mainMixId(app);
	CHECK(listed(lead));
	click(app, "#mixdown-sync-selection");
	CHECK(!listed(lead));
	CHECK(!listed(main));
	CHECK(listed(channel));
	CHECK(element(app, "#mixdown-channel-" + std::to_string(main)).at("attributes").contains("checked"));

	// It follows the selection, of the mixer's channels and busses too, and the search narrows it.
	app.appUi().trackList()->select({});
	REQUIRE(app.waitUntil([&] { return !listed(channel); }));
	ui::Mixer* mixer = app.appUi().toggleMixer(1);
	REQUIRE(mixer != nullptr);
	const ui::WindowId window = app.appUi().mixerWindow(1);
	const auto clickStrip = [&](uint64_t id)
	{
		const std::string strip = ".mixer-channel[channel=" + std::to_string(id) + "] .mixer-channel-name";
		REQUIRE(app.waitUntil([&] { return app.ui().dom(window, strip, 0).at("elements").size() == 1; }));
		app.ui().click(window, {strip, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	};
	clickStrip(lead);
	REQUIRE(app.waitUntil([&] { return listed(lead); }));
	CHECK(!listed(channel));
	clickStrip(main);
	// A bus has no track, so the click leaves the track that the last one selected in the project window: both show.
	REQUIRE(app.waitUntil([&] { return listed(main); }));
	CHECK(listed(lead));
	CHECK(!listed(channel));
	type(app, "#mixdown-channel-search", "nothing");
	REQUIRE(app.waitUntil([&] { return !listed(main); }));
	type(app, "#mixdown-channel-search", "");
	click(app, "#mixdown-sync-selection");
	REQUIRE(app.waitUntil([&] { return listed(main) && listed(lead) && listed(channel); }));
}

TEST_CASE("the mixdown dialog lists rack instruments and folders with a group channel in track order", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(1);
	const test::TempDir dir;
	const auto add = [&app](const Json& parameters)
	{ return app.call("track.add", parameters).at("channel").at("id").get<uint64_t>(); };
	const uint64_t rack = add({{"type", "rackInstrument"}, {"instrument", "testSynth"}, {"name", "Rack"}});
	const uint64_t lead = addTrack(app, dir);
	const uint64_t drums = add({{"type", "folder"}, {"groupChannel", true}, {"format", "stereo"}, {"name", "Drums"}});
	app.call("track.add", {{"type", "folder"}, {"name", "Plain"}});
	app.call("transport.set", {{"left", 0}, {"right", 1000}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	std::vector<std::string> names;
	const Json rows = elements(app, "#mixdown-channels .channel");
	for (const Json& row : rows)
		names.push_back(row.at("attributes").at("data-name").get<std::string>());
	REQUIRE(names.size() == 4);
	CHECK(
		std::vector<std::string>(names.begin() + 1, names.end()) == std::vector<std::string>{"Rack", "Lead", "Drums"});

	click(app, "#mixdown-channel-" + std::to_string(mainMixId(app)));
	click(app, "#mixdown-channel-" + std::to_string(rack));
	click(app, "#mixdown-channel-" + std::to_string(drums));
	type(app, "#mixdown-name", "stem");
	type(app, "#mixdown-folder", dir.path().u8string());
	// A saved job shows them by their names.
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	click(app, "#mixdown-channel-" + std::to_string(rack));
	click(app, "#mixdown-job-1");
	CHECK(element(app, "#mixdown-channel-" + std::to_string(rack)).at("attributes").contains("checked"));
	CHECK(!element(app, "#mixdown-channel-" + std::to_string(lead)).at("attributes").contains("checked"));
	CHECK(elements(app, "#mixdown-missing-channels .channel").empty());
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	const Json files = exported(app, app.call("job.list").at("jobs").at(0).at("id"));
	REQUIRE(files.size() == 2);
	CHECK(files.at(0).at("channel") == rack);
	CHECK(files.at(1).at("channel") == drums);
	CHECK(std::filesystem::exists(dir.path() / "stem - Rack.wav"));
	CHECK(std::filesystem::exists(dir.path() / "stem - Drums.wav"));
}

TEST_CASE("the mixdown dialog shows and reads its range in the project's primary time format", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(1);
	const test::TempDir dir;
	addTrack(app, dir);
	const auto show = [&]
	{
		app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return open(app); }));
	};
	const auto shows = [&](const std::string& start, const std::string& end)
	{ return element(app, "#mixdown-start").at("value") == start && element(app, "#mixdown-end").at("value") == end; };
	// Without locators there is no range.
	REQUIRE(app.call("transport.get").at("left") == app.call("transport.get").at("right"));
	show();
	type(app, "#mixdown-folder", dir.path().u8string());
	click(app, "#mixdown-export");
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()),
		ContainsSubstring("left and right locators define the export range"));
	CHECK(open(app));
	CHECK(app.call("job.list").at("jobs").empty());

	// 120 BPM, and 240 from bar 3 on: bar 2 is at 2 s, bar 4 at 5 s and bar 5 at 6 s.
	constexpr int64_t bar = 4 * time::g_ticksPerQuarter;
	app.call("project.set", {{"tempoTrackActive", true}});
	app.call("tempo.add", {{"position", 2 * bar}, {"bpm", 240.0}});
	app.call("transport.set", {{"left", 96000}, {"right", 288000}});
	click(app, "#mixdown-use-locators");
	CHECK(shows("0002.01.01.000", "0005.01.01.000"));
	type(app, "#mixdown-name", "bars");
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-queue-add");
	click(app, "#mixdown-queue-expand");
	const auto details = [&] { return element(app, "#mixdown-job-1 .queue-details").value("text", std::string()); };
	REQUIRE(app.waitUntil([&] { return !elements(app, "#mixdown-job-1 .queue-details").empty(); }));
	CHECK_THAT(details(), ContainsSubstring("0002.01.01.000 - 0005.01.01.000"));

	// A typed range exports those samples.
	type(app, "#mixdown-end", "4");
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	const Json files = exported(app, app.call("job.list").at("jobs").at(0).at("id"));
	CHECK(files.at(0).at("start") == 96000);
	CHECK(files.at(0).at("frames") == 240000 - 96000);

	// The dialog follows the format and the tempo, and keeps samples that the format rounds.
	app.call("transport.set", {{"left", 96001}, {"right", 288001}});
	show();
	CHECK(shows("0002.01.01.000", "0005.01.01.000"));
	app.call("tempo.set", {{"events", {{{"position", 2 * bar}, {"bpm", 120.0}}}}});
	REQUIRE(app.waitUntil([&] { return shows("0002.01.01.000", "0004.01.01.000"); }));
	app.call("project.setTimeFormat", {{"timeFormat", "seconds"}});
	REQUIRE(app.waitUntil([&] { return shows("0:00:02.000", "0:00:06.000"); }));
	CHECK_THAT(details(), ContainsSubstring("0:00:02.000 - 0:00:06.000"));
	app.call("project.setTimeFormat", {{"timeFormat", "samples"}});
	REQUIRE(app.waitUntil([&] { return shows("96001", "288001"); }));
	type(app, "#mixdown-end", "nowhere");
	click(app, "#mixdown-export");
	CHECK_THAT(element(app, "#mixdown-message").value("text", std::string()), ContainsSubstring("locators"));

	// A selected job's unsaved edit stays marked when only the time display changes.
	click(app, "#mixdown-queue-toggle");
	click(app, "#mixdown-job-1");
	CHECK(elements(app, "#mixdown-queue-update.primary").empty());
	app.call("project.setTimeFormat", {{"timeFormat", "barsBeats"}});
	REQUIRE(app.waitUntil([&] { return shows("0002.01.01.000", "0004.01.01.000"); }));
	CHECK(elements(app, "#mixdown-queue-update.primary").empty());
	type(app, "#mixdown-name", "edited");
	REQUIRE(elements(app, "#mixdown-queue-update.primary").size() == 1);
	app.call("tempo.set", {{"events", {{{"position", 2 * bar}, {"bpm", 240.0}}}}});
	REQUIRE(app.waitUntil([&] { return shows("0002.01.01.000", "0005.01.01.000"); }));
	CHECK_THAT(details(), ContainsSubstring("0002.01.01.000 - 0005.01.01.000"));
	CHECK(elements(app, "#mixdown-queue-update.primary").size() == 1);
	click(app, "#mixdown-cancel");
	CHECK(app.call("job.list").at("jobs").size() == 1);
}

TEST_CASE("the mixdown dialog opens with the settings of the project's last export", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(1);
	const test::TempDir dir;
	const uint64_t lead = addTrack(app, dir);
	const Json leadTrack = app.call("project.get").at("tracks").at(0).at("id");
	const Json group = app.call("track.add", {{"type", "group"}, {"name", "Band"}});
	const auto band = group.at("channel").at("id").get<uint64_t>();
	const uint64_t main = mainMixId(app);
	app.call("project.setTimeFormat", {{"timeFormat", "samples"}});
	app.call("transport.set", {{"left", 0}, {"right", 1000}});
	const auto show = [&]
	{
		app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return open(app); }));
	};
	const auto isChecked = [&app](const std::string& id)
	{ return element(app, "#mixdown-" + id).at("attributes").contains("checked"); };
	const auto channel = [](uint64_t id) { return "channel-" + std::to_string(id); };
	const std::string folder = (dir.path() / "stems").u8string();

	show();
	CHECK(isChecked(channel(main)));
	click(app, "#mixdown-" + channel(main));
	click(app, "#mixdown-" + channel(lead));
	click(app, "#mixdown-" + channel(band));
	type(app, "#mixdown-name", "Stem");
	type(app, "#mixdown-folder", folder);
	choose(app, "#mixdown-format", 2);
	choose(app, "#mixdown-bit-depth", -1);
	choose(app, "#mixdown-sample-rate", -1);
	choose(app, "#mixdown-channel-mode", 2);
	click(app, "#mixdown-dither");
	click(app, "#mixdown-normalize");
	const Json undo = app.call("history.get");
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	CHECK(exported(app, app.call("job.list").at("jobs").at(0).at("id")).size() == 2);
	CHECK(app.call("history.get") == undo);

	const auto check = [&]
	{
		CHECK(!isChecked(channel(main)));
		CHECK(isChecked(channel(lead)));
		CHECK(element(app, "#mixdown-name").at("value") == "Stem");
		CHECK(element(app, "#mixdown-folder").at("value") == folder);
		CHECK(element(app, "#mixdown-format").at("value") == "flac");
		CHECK(element(app, "#mixdown-bit-depth").at("value") == "int16");
		CHECK(element(app, "#mixdown-sample-rate").at("value") == "44100");
		CHECK(element(app, "#mixdown-channel-mode").at("value") == "mono");
		CHECK(isChecked("dither"));
		CHECK(isChecked("normalize"));
		CHECK(!isChecked("realtime"));
	};
	// The range is that of the locators now.
	app.call("transport.set", {{"left", 500}, {"right", 2000}});
	show();
	check();
	CHECK(isChecked(channel(band)));
	CHECK(element(app, "#mixdown-start").at("value") == "500");
	CHECK(element(app, "#mixdown-end").at("value") == "2000");
	click(app, "#mixdown-cancel");

	const std::string file = (dir.path() / "song.dawproject").u8string();
	app.call("project.save", {{"path", file}});
	app.call("project.new");
	show();
	CHECK(element(app, "#mixdown-format").at("value") == "wav");
	click(app, "#mixdown-cancel");
	app.call("project.load", {{"path", file}});
	app.call("track.remove", {{"track", group.at("track").at("id")}});
	show();
	check();
	CHECK(elements(app, "#mixdown-missing-channels .channel").empty());
	click(app, "#mixdown-cancel");
	// Without any of its channels, the main mix is exported.
	app.call("track.remove", {{"track", leadTrack}});
	show();
	CHECK(isChecked(channel(main)));
	CHECK(element(app, "#mixdown-format").at("value") == "flac");
	CHECK(elements(app, "#mixdown-missing-channels .channel").empty());
	click(app, "#mixdown-cancel");
}

TEST_CASE("mixdown MP3 and Ogg Vorbis controls affect presets, queued jobs and exported files (#2412)", "[ui]")
{
	test::UiApp app({1024, 600});
	app.setDpRatio(1);
	const test::TempDir dir;
	addTrack(app, dir);
	app.call("transport.set", {{"left", 0}, {"right", 4800}});
	app.keys().run("file.exportMixdown", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return open(app); }));
	const auto disabled = [&](const char* selector)
	{ return element(app, selector).at("attributes").contains("disabled"); };
	const auto saved = [&](size_t index)
	{ return app.call("mixdown.queueGet").at("entries").at(index).at("settings"); };
	type(app, "#mixdown-folder", (dir.path() / "out").u8string());
	click(app, "#mixdown-format-options-toggle");
	click(app, "#mixdown-queue-toggle");
	for (const char* control : {"#mixdown-mp3-bit-rate", "#mixdown-mp3-high-quality", "#mixdown-ogg-quality",
			 "#mixdown-tags", "#mixdown-tag-title"})
		CHECK(disabled(control));

	// MP3 has no 96 kHz: the sample rate falls back to 48 kHz, the last one offered.
	choose(app, "#mixdown-sample-rate", 2);
	CHECK(element(app, "#mixdown-sample-rate").at("value") == "96000");
	choose(app, "#mixdown-format", 3);
	CHECK(element(app, "#mixdown-format").at("value") == "mp3");
	CHECK(element(app, "#mixdown-sample-rate").at("value") == "48000");
	CHECK(disabled("#mixdown-bit-depth"));
	CHECK(disabled("#mixdown-dither"));
	CHECK(disabled("#mixdown-ogg-quality"));
	CHECK(element(app, "#mixdown-mp3-bit-rate").at("value") == "128");
	choose(app, "#mixdown-mp3-bit-rate", 3);
	CHECK(element(app, "#mixdown-mp3-bit-rate").at("value") == "192");
	// High-Quality Mode shows the rate that the file gets, not the one chosen before.
	choose(app, "#mixdown-sample-rate", -2);
	CHECK(element(app, "#mixdown-sample-rate").at("value") == "32000");
	click(app, "#mixdown-mp3-high-quality");
	CHECK(disabled("#mixdown-sample-rate"));
	CHECK(element(app, "#mixdown-sample-rate").at("value") == "48000");
	app.call("project.set", {{"sampleRate", 88200}});
	REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-sample-rate").at("value") == "44100"; }));
	app.call("project.set", {{"sampleRate", 48000}});
	REQUIRE(app.waitUntil([&] { return element(app, "#mixdown-sample-rate").at("value") == "48000"; }));
	click(app, "#mixdown-mp3-high-quality");
	CHECK(!disabled("#mixdown-sample-rate"));
	click(app, "#mixdown-tags");
	REQUIRE(!disabled("#mixdown-tag-title"));
	type(app, "#mixdown-tag-title", "Song");
	type(app, "#mixdown-tag-track", "3");
	type(app, "#mixdown-preset-name", "Small MP3");
	click(app, "#mixdown-preset-save");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.formatPresets").at("presets").size() == 1; }));
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	CHECK(saved(0).at("format") == "mp3");
	CHECK(saved(0).at("mp3BitRate") == 192);
	CHECK(saved(0).at("mp3HighQuality") == false);
	CHECK(saved(0).at("tags").at("title") == "Song");
	CHECK(saved(0).at("tags").at("track") == "3");

	choose(app, "#mixdown-format", 1);
	CHECK(element(app, "#mixdown-format").at("value") == "ogg");
	CHECK(disabled("#mixdown-mp3-bit-rate"));
	CHECK(disabled("#mixdown-bit-depth"));
	choose(app, "#mixdown-ogg-quality", 2);
	CHECK(element(app, "#mixdown-ogg-quality").at("value") == "5");
	click(app, "#mixdown-tags");
	click(app, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 2; }));
	CHECK(saved(1).at("oggQuality") == 5);
	CHECK(!saved(1).contains("mp3BitRate"));
	CHECK(!saved(1).contains("tags"));
	click(app, "#mixdown-queue-expand");
	CHECK_THAT(element(app, "#mixdown-job-1").at("text").get<std::string>(), ContainsSubstring("192 kBit/s"));
	CHECK_THAT(element(app, "#mixdown-job-2").at("text").get<std::string>(), ContainsSubstring("Quality 5"));

	choose(app, "#mixdown-format", -4);
	CHECK(!disabled("#mixdown-bit-depth"));
	CHECK(disabled("#mixdown-tags"));
	click(app, "#mixdown-job-1");
	CHECK(element(app, "#mixdown-format").at("value") == "mp3");
	CHECK(element(app, "#mixdown-mp3-bit-rate").at("value") == "192");
	CHECK(element(app, "#mixdown-tag-title").at("value") == "Song");
	click(app, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return !open(app); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json jobs = app.call("job.list").at("jobs");
			return !jobs.empty() && jobs.back().at("state") != "running";
		}));
	CHECK(app.call("job.list").at("jobs").back().at("state") == "done");
	const auto reader = engine::AudioFileReader::open((dir.path() / "out" / "Mixdown.mp3").u8string());
	CHECK(reader->info().format == engine::AudioFormat::Mp3);
	CHECK(reader->info().frames == 4800);
}
