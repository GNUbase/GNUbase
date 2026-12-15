// SPDX-License-Identifier: GPL-3.0-or-later
// The tempo, signature and bar dialogs and the project file and pool dialogs take their text from the string table
// (#52, docs/features/localization.md): in pseudo mode each of them, opened as a user opens it, shows no untranslated
// text, also where C++ or Lua writes it. Driven with ui::Automation as MCP's UI tools drive them.
#include "testutils/heldjob.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;
namespace fs = std::filesystem;

namespace
{
	// The window that shows the document resources/ui/<name>.rml, visible, and its title; window 0 while none does.
	std::pair<ui::WindowId, std::string> shownDocument(test::UiApp& app, const std::string& name)
	{
		const Json windows = app.ui().windows().at("windows");
		for (const Json& window : windows)
			for (const Json& document : window.at("documents"))
				if (document.at("visible").get<bool>() &&
					fs::u8path(document.at("source").get<std::string>()).filename().u8string() == name + ".rml")
					return {window.at("id").get<ui::WindowId>(), document.at("title").get<std::string>()};
		return {0, {}};
	}

	bool shown(test::UiApp& app, const std::string& name)
	{
		return shownDocument(app, name).first != 0;
	}

	// Waits for the dialog resources/ui/<name>.rml and checks that its title and the text of #<name>-dialog, its
	// tooltips and options are translated. Returns its window.
	ui::WindowId audit(test::UiApp& app, const std::string& name)
	{
		INFO(name);
		REQUIRE(app.waitUntil([&app, &name] { return shown(app, name); }));
		app.shell().step(std::chrono::milliseconds(0));
		const auto [window, title] = shownDocument(app, name);
		CHECK(test::translated(title));
		const Json elements = app.ui().dom(window, "#" + name + "-dialog", 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements.dump());
		CHECK(test::translatedTree(elements[0]));
		return window;
	}

	void click(test::UiApp& app, ui::WindowId window, const std::string& selector)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Audits the dialog and closes it with Cancel.
	void auditAndCancel(test::UiApp& app, const std::string& name)
	{
		const ui::WindowId window = audit(app, name);
		click(app, window, "#" + name + "-dialog button[result=cancel]");
		REQUIRE(app.waitUntil([&app, &name] { return !shown(app, name); }));
	}

	void run(test::UiApp& app, const std::string& command)
	{
		INFO(command);
		app.keys().run(command, Json::object(), app.main(), nullptr);
	}

	// Answers the OS file dialog that the last command opened.
	void answer(test::UiApp& app, const fs::path& file)
	{
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		REQUIRE(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file}));
	}

	// Selects the track in the track list, and the events or parts in the project window.
	void select(test::UiApp& app, ui::EventDisplay& display, uint64_t track, const std::vector<uint64_t>& events)
	{
		const std::vector<uint64_t> tracks = {track};
		REQUIRE(app.waitUntil(
			[&app, &tracks]
			{
				app.appUi().trackList()->select(tracks);
				return app.appUi().trackList()->selection() == tracks;
			}));
		display.select(events);
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Whether the project window shows the object of the kind (midiParts, audioEvents) with the id.
	bool showsObject(ui::EventDisplay& display, const char* kind, const Json& id)
	{
		const Json objects =
			display.project().is_object() ? display.project().value(kind, Json::array()) : Json::array();
		return std::any_of(objects.begin(), objects.end(), [&id](const Json& object) { return object.at("id") == id; });
	}

	// The start screen's context menu item for the first row of the list.
	void startScreenMenu(test::UiApp& app, const std::string& list, const std::string& item)
	{
		const std::string row = "#" + list + " listitem";
		REQUIRE(app.waitUntil([&app, &row] { return !app.ui().dom(std::nullopt, row, 0).at("elements").empty(); }));
		app.ui().click(std::nullopt, {row, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		app.ui().click(std::nullopt, {"#" + item, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}
}

TEST_CASE("the CC Automation Setup dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	run(app, "midi.ccAutomationSetup");
	const ui::WindowId window = audit(app, "cc-automation-setup");
	click(app, window, "#cc-automation-add");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json rows = app.ui().dom(window, "#cc-automation-controllers tr.controller-row", 0).at("elements");
			return rows.size() == 1;
		}));
	const Json elements = app.ui().dom(window, "#cc-automation-setup-dialog", 32).at("elements");
	REQUIRE(elements.size() == 1);
	INFO(elements.dump());
	CHECK(test::translatedTree(elements[0]));
	click(app, window, "#cc-automation-setup-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "cc-automation-setup"); }));
}

TEST_CASE("the tempo, signature, bar and track dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();

	run(app, "tempo.insertAtCursor");
	auditAndCancel(app, "insert-tempo");
	run(app, "signature.insertAtCursor");
	auditAndCancel(app, "insert-signature");
	run(app, "tempo.openProcessTempo");
	auditAndCancel(app, "process-tempo");
	run(app, "tempo.openProcessBars");
	auditAndCancel(app, "process-bars");

	// A MIDI track with a part: Calculate Tempo from MIDI Events, Rename Version and Remove Tracks, as the track isn't
	// empty.
	const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const Json part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 3840}}).at("part").at("id");
	REQUIRE(app.waitUntil([&display, &part] { return showsObject(display, "midiParts", part); }));
	select(app, display, track, {part.get<uint64_t>()});
	run(app, "midi.calculateTempo");
	auditAndCancel(app, "calculate-tempo");
	run(app, "trackVersions.rename");
	auditAndCancel(app, "rename-version");
	run(app, "track.removeSelected");
	auditAndCancel(app, "remove-tracks");

	// An audio event: Set Definition from Tempo.
	const test::TempDir dir;
	const fs::path file = dir.path() / "silence.wav";
	test::writeWav(file, {std::vector<float>(48000, 0.0F), 1, 48000});
	const auto audioTrack = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const Json media =
		app.call("media.add", {{"path", file.u8string()}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const Json event =
		app.call("audioEvent.add", {{"track", audioTrack}, {"clip", clip}, {"position", 0}, {"length", 48000}})
			.at("event")
			.at("id");
	REQUIRE(app.waitUntil([&display, &event] { return showsObject(display, "audioEvents", event); }));
	select(app, display, audioTrack, {event.get<uint64_t>()});
	run(app, "audio.setDefinitionFromTempo");
	auditAndCancel(app, "definition-from-tempo");

	// The confirmation that Lua asks for, with its own title and OK.
	const std::optional<std::string> error = app.lua().run("gnubase.ui.confirm{}", "confirm");
	INFO(error.value_or(""));
	REQUIRE(!error.has_value());
	auditAndCancel(app, "confirm");
}

TEST_CASE("the project file and pool dialogs have no untranslated text in pseudo mode", "[ui][slow]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const test::TempDir dir;

	run(app, "file.saveTemplate");
	auditAndCancel(app, "save-template");

	// A saved project with a file from outside its folder, which is a recent project, and a template.
	const fs::path outside = dir.path() / "library" / "take.wav";
	test::writeWav(outside, {std::vector<float>(size_t{48000} * 10 * 2, 0.25F), 2, 48000}); // 10 s, for the backup
	const Json media = app.call("media.add", {{"path", outside.u8string()}}).at("media");
	app.call("clip.add", {{"media", media.at("id")}});
	fs::create_directories(dir.path() / "project");
	const fs::path song = dir.path() / "project" / "Song.dawproject";
	app.call("project.save", {{"path", song.u8string()}, {"embedMedia", false}});
	app.call("project.saveTemplate", {{"name", "Band"}});

	// The start screen's Rename and Delete, of a template and of a project file, write their titles, labels and
	// messages with the names in them.
	for (const auto& [list, item, dialog] : {std::tuple{"start-templates", "rename-template", "save-template"},
			 std::tuple{"start-recent", "rename-recent", "save-template"},
			 std::tuple{"start-templates", "delete-template", "delete-template"},
			 std::tuple{"start-recent", "delete-recent", "delete-template"}})
	{
		INFO(item);
		app.appUi().openStartScreen();
		startScreenMenu(app, list, item);
		auditAndCancel(app, dialog);
		REQUIRE(app.waitUntil([&app] { return shown(app, "start-screen"); }));
		app.ui().click(
			std::nullopt, {"#start-screen button[result=cancel]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		REQUIRE(app.waitUntil([&app] { return !shown(app, "start-screen"); }));
	}

	// Back up Project's options, and its progress, held at its first progress so that it shows.
	{
		test::HeldJob held(app.engine(), "project.backup");
		run(app, "file.backup");
		answer(app, dir.path() / "Backup");
		const ui::WindowId window = audit(app, "backup-project");
		click(app, window, "#backup-project-dialog button.primary");
		REQUIRE(app.waitUntil([&held] { return held.held(); }, std::chrono::seconds(30)));
		auditAndCancel(app, "backup-progress");
		CHECK(held.release());
		REQUIRE(app.waitUntil(
			[&app]
			{
				const Json jobs = app.call("job.list").at("jobs");
				return std::none_of(
					jobs.begin(), jobs.end(), [](const Json& job) { return job.at("state") == "running"; });
			},
			std::chrono::seconds(60)));
	}

	// Save As under the project's own name without its extension asks before it replaces the file.
	run(app, "file.saveAs");
	answer(app, dir.path() / "project" / "Song");
	auditAndCancel(app, "replace-file");

	// Revert with unsaved changes asks first.
	app.call("track.add", {{"type", "audio"}});
	run(app, "file.revert");
	auditAndCancel(app, "discard-changes");

	// The pool's Prepare Archive, for the file from outside, and Clean Up Media Folders, for a file in the media
	// folder that nothing uses.
	run(app, "pool.prepareArchive");
	auditAndCancel(app, "prepare-archive");
	test::writeWav(dir.path() / "project" / "Song media" / "2-kick.wav", {std::vector<float>(480, 0.25F), 1, 48000});
	run(app, "pool.cleanup");
	auditAndCancel(app, "cleanup");
}
