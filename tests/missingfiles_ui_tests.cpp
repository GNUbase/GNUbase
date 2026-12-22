// SPDX-License-Identifier: GPL-3.0-or-later
// The Resolve Missing Files dialog (#2823, docs/features/pool.md, reference manual pp. 750-752) in the app's UI, driven
// with ui::Automation as MCP's UI tools drive it; the OS's file and folder dialogs are answered through the shell.
#include "testutils/heldjob.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;
namespace fs = std::filesystem;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	void click(test::UiApp& app, const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	bool shown(test::UiApp& app)
	{
		return !elements(app, "#missing-files-dialog").empty();
	}

	size_t listed(test::UiApp& app)
	{
		return elements(app, "#missing-list listitem").size();
	}

	std::string message(test::UiApp& app)
	{
		const Json found = elements(app, "#missing-message");
		return found.empty() ? std::string() : found.at(0).value("text", "");
	}

	bool disabled(test::UiApp& app, const std::string& selector)
	{
		return elements(app, selector).at(0).at("attributes").contains("disabled");
	}

	// Waits until the peak worker is done with the open project's files.
	void settlePeaks(test::UiApp& app)
	{
		engine::Client client(app.engine(), "test");
		test::settlePeaks(client);
	}

	// A saved project that plays the files named, in dir/library, which then move to dir/moved.
	fs::path projectWithMissing(test::UiApp& app, const fs::path& dir, const std::vector<std::string>& names)
	{
		fs::create_directories(dir / "library");
		fs::create_directories(dir / "song");
		for (const std::string& name : names)
		{
			test::writeWav(dir / "library" / name, {std::vector<float>(48000, 0.25f), 1, 48000});
			const Json media = app.call("media.add", {{"path", (dir / "library" / name).u8string()}}).at("media");
			app.call("clip.add", {{"media", media.at("id")}});
		}
		fs::path file = dir / "song" / "Song.dawproject";
		app.call("project.save", {{"path", file.u8string()}, {"embedMedia", false}});
		// Before project.new: media.peakStatus lists only the open project's files, and Windows renames no folder with
		// a file open in it.
		settlePeaks(app);
		app.call("project.new");
		fs::rename(dir / "library", dir / "moved");
		return file;
	}

	void openWithMissing(test::UiApp& app, const fs::path& file, size_t missing)
	{
		app.call("project.load", {{"path", file.u8string()}});
		REQUIRE(app.waitUntil([&app, missing] { return shown(app) && listed(app) == missing; }));
	}

	uint64_t mediaNamed(test::UiApp& app, const std::string& name)
	{
		const Json project = app.call("project.get");
		for (const Json& media : project.at("media"))
			if (fs::u8path(media.at("path").get<std::string>()).filename().u8string() == name)
				return media.at("id").get<uint64_t>();
		FAIL("no media file " << name);
		return 0;
	}

	std::string row(uint64_t media)
	{
		return "#missing-list listitem[value=\"" + std::to_string(media) + "\"]";
	}

	int missingFiles(test::UiApp& app)
	{
		return app.call("pool.get").at("missingFiles").get<int>();
	}

	// Clicks the button and answers the OS dialog it opens, of the kind, with the path.
	void browse(test::UiApp& app, const std::string& button, ui::FileDialogKind kind, const fs::path& path)
	{
		click(app, button);
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		CHECK(app.shell().fileDialogs().begin()->second.kind == kind);
		REQUIRE(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {path}));
	}
}

TEST_CASE("a project opened with missing media shows Resolve Missing Files, which Close leaves them missing", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const fs::path file = projectWithMissing(app, dir.path(), {"kick.wav", "snare.wav"});
	openWithMissing(app, file, 2);
	const std::string kick = elements(app, row(mediaNamed(app, "kick.wav")) + " .missing-name").at(0).value("text", "");
	CHECK(kick == "kick.wav");

	click(app, "#missing-close");
	REQUIRE(app.waitUntil([&app] { return !shown(app); }));
	CHECK(missingFiles(app) == 2);

	// What the app calls for a project that was open before the UI asked, such as one given on the command line.
	app.appUi().showMissingFiles();
	REQUIRE(app.waitUntil([&app] { return shown(app) && listed(app) == 2; }));
	click(app, "#missing-close");
	REQUIRE(app.waitUntil([&app] { return !shown(app); }));

	// Media > Find Missing Files opens it again.
	click(app, "#menu-bar button[menu=media-menu]");
	click(app, "#media-menu menuitem[command=\"pool.findMissing\"]");
	REQUIRE(app.waitUntil([&app] { return shown(app) && listed(app) == 2; }));

	// Another project that misses files, loaded while the dialog is open, gets a dialog of its own, which follows it.
	app.call("project.load", {{"path", file.u8string()}});
	REQUIRE(app.waitUntil([&app] { return shown(app) && listed(app) == 2; }));
	app.shell().step(std::chrono::milliseconds(0));
	app.call("media.relink",
		{{"files",
			{{{"media", mediaNamed(app, "kick.wav")}, {"path", (dir.path() / "moved" / "kick.wav").u8string()}}}}});
	REQUIRE(app.waitUntil([&app] { return listed(app) == 1; }));

	// A project with all its files shows none. The pool, open before it loads, lists them after the app asked for the
	// missing ones, so by then the dialog would be open.
	click(app, "#missing-close");
	settlePeaks(app);
	app.call("project.new");
	app.keys().run("window.pool", Json::object(), app.main(), nullptr);
	fs::rename(dir.path() / "moved", dir.path() / "library");
	app.call("project.load", {{"path", file.u8string()}});
	REQUIRE(app.waitUntil([&app] { return elements(app, "#pool listitem.clip").size() == 2; }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!shown(app));
}

TEST_CASE("Browse for File relinks the selected missing file as one undo step", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const fs::path file = projectWithMissing(app, dir.path(), {"kick.wav", "snare.wav"});
	openWithMissing(app, file, 2);
	const uint64_t kick = mediaNamed(app, "kick.wav");
	click(app, row(kick));

	// A file that doesn't fit is refused, and the dialog says why.
	test::writeWav(dir.path() / "stereo.wav", {std::vector<float>(96000, 0.25f), 2, 48000});
	browse(app, "#missing-browse-file", ui::FileDialogKind::Open, dir.path() / "stereo.wav");
	REQUIRE(app.waitUntil([&app] { return message(app).find("channels") != std::string::npos; }));
	CHECK(missingFiles(app) == 2);

	browse(app, "#missing-browse-file", ui::FileDialogKind::Open, dir.path() / "moved" / "kick.wav");
	REQUIRE(app.waitUntil([&app] { return listed(app) == 1; }));
	CHECK(missingFiles(app) == 1);
	CHECK(mediaNamed(app, "kick.wav") == kick);
	CHECK(message(app).empty());

	app.call("history.undo");
	REQUIRE(app.waitUntil([&app] { return listed(app) == 2; }));
	CHECK(missingFiles(app) == 2);

	// A file dialog that fails says so.
	click(app, "#missing-browse-file");
	REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
	app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {}, "no file dialog on this system");
	REQUIRE(app.waitUntil([&app] { return message(app) == "no file dialog on this system"; }));
}

TEST_CASE("Resolve Missing Files keeps the newer list when another client relinks while it reads", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const fs::path file = projectWithMissing(app, dir.path(), {"kick.wav", "snare.wav"});
	openWithMissing(app, file, 2);
	// The relink comes after the dialog read the missing files and before it has their paths. Its history.changed
	// refreshes the list inside the refresh that is still reading.
	const std::string code = "local get = gnubase.project.get\n"
							 "gnubase.project.get = function()\n"
							 "  gnubase.project.get = get\n"
							 "  local project = get()\n"
							 "  gnubase.media.relink{files = {{media = " +
		std::to_string(mediaNamed(app, "kick.wav")) + ", path = [==[" + (dir.path() / "moved" / "kick.wav").u8string() +
		"]==]}}}\n"
		"  return project\n"
		"end\n"
		"MissingFiles.refresh()";
	const std::optional<std::string> error = app.lua().run(code, "relink while reading");
	INFO(error.value_or(""));
	REQUIRE(!error.has_value());
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(missingFiles(app) == 1);
	CHECK(listed(app) == 1);
}

TEST_CASE("Browse Folder looks for the missing files in a job, which Stop and Close cancel", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const fs::path file = projectWithMissing(app, dir.path(), {"kick.wav", "snare.wav"});
	openWithMissing(app, file, 2);
	const auto jobState = [&app] { return app.call("job.list").at("jobs").back().at("state").get<std::string>(); };
	CHECK(disabled(app, "#missing-stop"));
	{
		test::HeldJob held(app.engine(), "media.locate");
		browse(app, "#missing-browse-folder", ui::FileDialogKind::Folder, dir.path() / "moved");
		REQUIRE(app.waitUntil([&held] { return held.held(); }));
		// While it looks, the dialog says so and offers Stop.
		REQUIRE(app.waitUntil([&app] { return message(app).rfind("Searching", 0) == 0; }));
		CHECK(!disabled(app, "#missing-stop"));
		CHECK(disabled(app, "#missing-browse-folder"));
		click(app, "#missing-stop");
		app.shell().step(std::chrono::milliseconds(0));
		held.release();
		REQUIRE(app.waitUntil([&app] { return message(app) == "The search was cancelled."; }));
	}
	CHECK(jobState() == "cancelled");
	CHECK(missingFiles(app) == 2);
	CHECK(disabled(app, "#missing-stop"));
	{
		test::HeldJob held(app.engine(), "media.locate");
		browse(app, "#missing-browse-folder", ui::FileDialogKind::Folder, dir.path() / "moved");
		REQUIRE(app.waitUntil([&held] { return held.held(); }));
		click(app, "#missing-close");
		REQUIRE(app.waitUntil([&app] { return !shown(app); }));
		held.release();
		REQUIRE(app.waitUntil([&jobState] { return jobState() == "cancelled"; }));
	}
	CHECK(missingFiles(app) == 2);

	app.keys().run("pool.findMissing", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return shown(app) && listed(app) == 2; }));
	fs::rename(dir.path() / "moved" / "snare.wav", dir.path() / "elsewhere.wav");
	browse(app, "#missing-browse-folder", ui::FileDialogKind::Folder, dir.path() / "moved");
	REQUIRE(app.waitUntil([&app] { return message(app) == "Found 1 of 2 missing files."; }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&app] { return listed(app) == 1; }));
	CHECK(missingFiles(app) == 1);
}

TEST_CASE("the Resolve Missing Files dialog takes its text from the string table", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700}, true);
	app.appUi().showProject();
	const fs::path file = projectWithMissing(app, dir.path(), {"kick.wav"});
	openWithMissing(app, file, 1);
	const Json dialog = app.ui().dom(std::nullopt, "#missing-files-dialog", 32).at("elements");
	INFO(dialog.dump());
	CHECK(test::translatedTree(dialog.at(0)));
}
