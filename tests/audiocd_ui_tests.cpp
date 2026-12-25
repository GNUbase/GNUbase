// SPDX-License-Identifier: GPL-3.0-or-later
// File > Import > Audio CD and Audio from Video File (#479, reference manual pp. 360-363), driven with ui::Automation
// as MCP's UI tools drive them, with a fake drive in the engine.
#include "engine/audiofile/audiofile.h"
#include "engine/engine.h"
#include "platform/cd/drive.h"
#include "testutils/heldjob.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/keycommands.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;
namespace fs = std::filesystem;

namespace
{
	// A disc with a track of one second, titled Intro, and one of three. Every sample is 8192.
	class FakeDrive final : public cd::Drive
	{
	public:
		std::atomic<bool> failing{false};
		std::atomic<bool> ejected{false};
		std::atomic<int> discReads{0}; // of the table of contents and the CD-Text

		std::string id() const override { return "fake"; }
		std::vector<cd::Track> tracks() override
		{
			++discReads;
			if (ejected)
				throw std::runtime_error("there is no disc");
			return {{1, 0, 75, "Intro"}, {2, 75, 225, ""}};
		}
		void eject() override { ejected = true; }
		void setSpeed(int /*speed*/) override {}
		void read(int64_t /*start*/, int sectors, int16_t* samples) override
		{
			if (failing)
				throw std::runtime_error("the disc is scratched");
			std::fill_n(samples, static_cast<size_t>(sectors) * cd::g_framesPerSector * 2, int16_t{8192});
		}
	};

	// The app with the project window and a disc in the drive.
	struct Fixture
	{
		explicit Fixture(bool pseudoLocalized = false) : app({900, 640}, pseudoLocalized)
		{
			app.engine().setCdDrives([drive = drive] { return std::vector<std::shared_ptr<cd::Drive>>{drive}; });
			app.appUi().showProject();
			app.call("project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}, {"embedMedia", false}});
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 1).at("elements"); }

		Json element(const std::string& selector)
		{
			INFO(selector);
			const Json found = elements(selector);
			REQUIRE(found.size() == 1);
			return found[0];
		}

		std::string text(const std::string& selector)
		{
			std::string text;
			const Json children = element(selector).value("children", Json::array());
			for (const Json& child : children)
				text += child.value("text", std::string());
			return text;
		}

		bool disabled(const std::string& selector)
		{
			return element(selector).value("attributes", Json::object()).contains("disabled");
		}

		void click(const std::string& selector, int count = 1)
		{
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void type(const std::string& selector, const std::string& text, int clicks)
		{
			click(selector, clicks);
			app.ui().key(std::nullopt, "Mod+A");
			app.ui().text(std::nullopt, text);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void openDialog()
		{
			app.keys().run("file.importAudioCd", Json::object(), app.main(), nullptr);
			REQUIRE(app.waitUntil([this] { return elements("#cd-tracks listitem").size() == 2; }));
			app.shell().step(std::chrono::milliseconds(0));
		}

		// The parameters of the last run of the engine command.
		Json lastRun(const std::string& command)
		{
			Json last;
			const Json log = app.call("engine.commandLog");
			for (const Json& each : log.at("commands"))
				if (each.at("command") == command)
					last = each.at("parameters");
			return last;
		}

		const test::TempDir dir;
		const std::shared_ptr<FakeDrive> drive = std::make_shared<FakeDrive>();
		test::UiApp app;
	};
}

TEST_CASE("File > Import > Audio CD copies sections of tracks and imports them at the project cursor", "[ui]")
{
	Fixture f;
	CHECK(f.elements("#file-menu menuitem[command=\"file.importAudioCd\"]").size() == 1);
	f.app.call("transport.locate", {{"position", 48000}});
	f.openDialog();
	CHECK(f.element("#cd-name-1").at("value") == "Intro");
	CHECK(f.element("#cd-name-2").at("value") == "Track 02");
	CHECK(f.element("#cd-folder").at("value") == (f.dir.path() / "Audio").u8string());
	CHECK(f.disabled("#cd-copy"));

	// Track 2 from 1 s to 2.5 s, played between the markers.
	f.click("#cd-copy-2");
	CHECK(!f.disabled("#cd-copy"));
	f.click("#cd-tracks listitem[value=\"2\"] .cd-number");
	f.type("#cd-left-time", "1", 2);
	f.app.ui().key(std::nullopt, "Enter");
	f.type("#cd-right-time", "2.5", 2);
	f.app.ui().key(std::nullopt, "Enter");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.text("#cd-start-2") == "0:01.000");
	CHECK(f.text("#cd-end-2") == "0:02.500");
	f.app.screenshot("import-audio-cd", {900, 640});
	f.click("#cd-play");
	CHECK(f.lastRun("audition.start") ==
		Json{{"cd", {{"drive", "fake"}, {"track", 2}}}, {"position", 44100}, {"end", 110250}});
	f.click("#cd-stop");
	CHECK(f.lastRun("audition.stop").is_object());
	f.click("#cd-play-right"); // the last two seconds before the right marker
	CHECK(f.lastRun("audition.start").at("position") == 22050);
	f.click("#cd-play-left");
	CHECK(f.lastRun("audition.start").at("end") == 132300);

	// Default Name names the track without a title only; Copy lists the file, and OK imports it.
	f.type("#cd-default-name", "Live", 1);
	CHECK(f.element("#cd-name-1").at("value") == "Intro");
	CHECK(f.element("#cd-name-2").at("value") == "Live 02");
	f.click("#cd-copy");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#cd-files div").size() == 1; }));
	CHECK(f.text("#cd-files div") == "Live 02.wav");
	CHECK(f.app.call("project.get").at("audioEvents").empty());
	const fs::path file = f.dir.path() / "Audio" / "Live 02.wav";
	REQUIRE(fs::is_regular_file(file));
	CHECK(engine::AudioFileReader::open(file.u8string())->info().frames == 66150);
	f.click("#cd-confirm");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#import-audio-cd-dialog").empty(); }));
	REQUIRE(f.app.waitUntil([&f] { return f.app.call("project.get").at("audioEvents").size() == 1; }));
	const Json project = f.app.call("project.get");
	CHECK(project.at("tracks").at(0).at("name") == "Live 02");
	CHECK(f.lastRun("audioFile.import").at("position") == 48000);
}

TEST_CASE("the Import from Audio CD dialog reads the disc once and names the tracks the user hasn't named", "[ui]")
{
	Fixture f;
	f.openDialog();
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.drive->discReads == 1);

	// Going through the list with keys names nothing; typing another name does.
	f.click("#cd-name-2");
	for (const char* key : {"Right", "Shift+Left", "Tab"})
		f.app.ui().key(std::nullopt, key);
	f.type("#cd-default-name", "Live", 1);
	CHECK(f.element("#cd-name-2").at("value") == "Live 02");
	f.type("#cd-name-2", "Encore", 1);
	f.type("#cd-default-name", "Studio", 1);
	CHECK(f.element("#cd-name-1").at("value") == "Intro");
	CHECK(f.element("#cd-name-2").at("value") == "Encore");
}

TEST_CASE("the Import from Audio CD dialog copies into the chosen folder at the chosen speed in secure mode", "[ui]")
{
	Fixture f;
	f.openDialog();
	const auto choose = [&f](std::vector<fs::path> folders, const std::string& error)
	{
		f.click("#cd-browse");
		REQUIRE(f.app.shell().fileDialogs().size() == 1);
		CHECK(f.app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Folder);
		const bool answered =
			f.app.shell().answerFileDialog(f.app.shell().fileDialogs().begin()->first, std::move(folders), error);
		CHECK(answered);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const std::string before = f.element("#cd-folder").at("value").get<std::string>();
	choose({}, "no dialog today");
	CHECK(f.text("#cd-message") == "no dialog today");
	CHECK(f.element("#cd-folder").at("value") == before);
	const fs::path folder = f.dir.path() / "Ripped";
	choose({folder}, "");
	CHECK(f.element("#cd-folder").at("value") == folder.u8string());

	f.click("#cd-speed");
	for (int i = 0; i < 4; ++i) // Maximum, 1x, 2x, 4x, 8x
		f.app.ui().key(std::nullopt, "Down");
	f.click("#cd-speed");
	f.click("#cd-secure");
	f.click("#cd-copy-1");
	f.click("#cd-copy");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#cd-files div").size() == 1; }));
	CHECK(fs::is_regular_file(folder / "Intro.wav"));
	const Json import = f.lastRun("audioCd.import");
	CHECK(import.at("folder") == folder.u8string());
	CHECK(import.at("speed") == 8);
	CHECK(import.at("secure") == true);
}

TEST_CASE("File > Import > Audio CD needs a project window", "[ui]")
{
	test::UiApp app({900, 640});
	CHECK(!app.keys().canRun("file.importAudioCd", app.main(), nullptr));
	app.appUi().showProject();
	CHECK(app.keys().canRun("file.importAudioCd", app.main(), nullptr));
}

TEST_CASE("the Import from Audio CD dialog shows what fails and opens the drive", "[ui]")
{
	Fixture f;
	f.openDialog();
	f.drive->failing = true;
	f.click("#cd-copy-1");
	f.click("#cd-copy");
	REQUIRE(f.app.waitUntil([&f] { return f.text("#cd-message").find("scratched") != std::string::npos; }));
	CHECK(f.elements("#cd-files div").empty());
	CHECK(!f.disabled("#cd-copy")); // another try

	f.click("#cd-eject");
	CHECK(f.drive->ejected);
	CHECK(f.elements("#cd-tracks listitem").empty());
	CHECK(f.disabled("#cd-play"));
	f.click("#cd-refresh");
	CHECK(f.text("#cd-message").find("no disc") != std::string::npos);
	f.drive->ejected = false;
	f.click("#cd-refresh");
	CHECK(f.elements("#cd-tracks listitem").size() == 2);
	f.click("#import-audio-cd-dialog button[result=cancel]");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#import-audio-cd-dialog").empty(); }));
}

TEST_CASE("the Import from Audio CD dialog has no untranslated text in pseudo mode", "[ui]")
{
	Fixture f(true);
	f.openDialog();
	const Json dialog = f.app.ui().dom(std::nullopt, "#import-audio-cd-dialog", 32).at("elements");
	REQUIRE(dialog.size() == 1);
	INFO(dialog.dump());
	CHECK(test::translatedTree(dialog[0]));
}

TEST_CASE("Audio from Video File imports onto a track, and Extract Audio from Video File into the pool", "[ui]")
{
	Fixture f;
	f.app.call("settings.set", {{"key", "editing.onImportAudio"}, {"value", "useSettings"}});
	const fs::path movie = fs::path(GNUBASE_TEST_DATA_DIR) / "movie-pcm.avi";
	const auto run = [&f, &movie](const char* command)
	{
		CHECK(f.elements("menuitem[command=\"" + std::string(command) + "\"]").size() == 1);
		f.app.keys().run(command, Json::object(), f.app.main(), nullptr);
		REQUIRE(f.app.waitUntil([&f] { return f.app.shell().fileDialogs().size() == 1; }));
		CHECK(f.app.shell().fileDialogs().begin()->second.filters.front().extensions == "mp4;m4v;mov;avi");
		CHECK(f.app.shell().answerFileDialog(f.app.shell().fileDialogs().begin()->first, {movie}));
	};
	run("file.importVideoAudio");
	REQUIRE(f.app.waitUntil([&f] { return f.app.call("project.get").at("audioEvents").size() == 1; }));
	CHECK(fs::is_regular_file(f.dir.path() / "Audio" / "movie-pcm.wav"));
	run("pool.extractAudio");
	REQUIRE(f.app.waitUntil([&f] { return f.app.call("project.get").at("media").size() == 2; }));
	CHECK(f.app.call("project.get").at("audioEvents").size() == 1);
}
