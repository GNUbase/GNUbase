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
#include "ui/pseudolocale.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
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

	// The dialog element's selector: #<name>-dialog, unless the document names it otherwise.
	std::string dialogSelector(const std::string& name, const std::string& dialog)
	{
		return dialog.empty() ? "#" + name + "-dialog" : dialog;
	}

	// Audits the element that the selector names: its text, tooltips, options and children.
	void auditIn(test::UiApp& app, std::optional<ui::WindowId> window, const std::string& selector)
	{
		const Json elements = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements[0].dump());
		CHECK(test::translatedTree(elements[0]));
	}

	bool classSet(const Json& element, const std::string& name)
	{
		const Json classes = element.value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), name) != classes.end();
	}

	// Waits for the dialog resources/ui/<name>.rml and checks that its title and the text of its dialog element, its
	// tooltips and options are translated. Returns its window.
	ui::WindowId audit(test::UiApp& app, const std::string& name, const std::string& dialog = {})
	{
		INFO(name);
		REQUIRE(app.waitUntil([&app, &name] { return shown(app, name); }));
		app.shell().step(std::chrono::milliseconds(0));
		const auto [window, title] = shownDocument(app, name);
		CHECK(test::translated(title));
		const Json elements = app.ui().dom(window, dialogSelector(name, dialog), 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements.dump());
		CHECK(test::translatedTree(elements[0]));
		return window;
	}

	void click(test::UiApp& app, std::optional<ui::WindowId> window, const std::string& selector)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Waits until the selector finds an element in the window, such as a control that the window builds after an
	// engine answer.
	void waitForElement(test::UiApp& app, std::optional<ui::WindowId> window, const std::string& selector)
	{
		INFO(selector);
		REQUIRE(app.waitUntil([&] { return !app.ui().dom(window, selector, 0).at("elements").empty(); }));
	}

	// Audits the dialog and closes it with Cancel.
	void auditAndCancel(test::UiApp& app, const std::string& name, const std::string& dialog = {})
	{
		const ui::WindowId window = audit(app, name, dialog);
		click(app, window, dialogSelector(name, dialog) + " button[result=cancel]");
		REQUIRE(app.waitUntil([&app, &name] { return !shown(app, name); }));
	}

	void selectTrack(test::UiApp& app, uint64_t track)
	{
		const std::vector<uint64_t> tracks = {track};
		REQUIRE(app.waitUntil(
			[&app, &tracks]
			{
				app.appUi().trackList()->select(tracks);
				return app.appUi().trackList()->selection() == tracks;
			}));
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

	// Checks the OS's file dialog that the last command opened: its title and the names of its filters are the text
	// given, which the test builds from the table as the user sees it. With plainText nothing in them is left
	// untranslated; a title that names a file format keeps that name, as a user reads it. Cancels the dialog after
	// that, as a user would.
	void checkFileDialog(
		test::UiApp& app, const std::string& title, const std::vector<std::string>& filters, bool plainText = true)
	{
		INFO(title);
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		const auto dialogs = app.shell().fileDialogs();
		const ui::FileDialog& dialog = dialogs.begin()->second;
		INFO(dialog.title);
		CHECK((!plainText || test::translated(dialog.title)));
		CHECK(dialog.title == title);
		std::vector<std::string> names;
		names.reserve(dialog.filters.size());
		for (const ui::FileFilter& filter : dialog.filters)
			names.push_back(filter.name);
		CHECK(names == filters);
		REQUIRE(app.shell().answerFileDialog(dialogs.begin()->first, {}));
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().empty(); }));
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
		waitForElement(app, std::nullopt, row);
		app.ui().click(std::nullopt, {row, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		app.ui().click(std::nullopt, {"#" + item, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	void typeText(test::UiApp& app, ui::WindowId window, const std::string& selector, const std::string& text)
	{
		click(app, window, selector);
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
		app.shell().step(std::chrono::milliseconds(0));
	}

	// A one second 1 kHz tone on a new audio track, selected in the project window.
	uint64_t addToneEvent(test::UiApp& app, ui::EventDisplay& display, const fs::path& folder)
	{
		test::Audio audio;
		audio.sampleRate = 48000;
		audio.channels = 1;
		audio.samples.resize(48000);
		for (size_t i = 0; i < audio.samples.size(); ++i)
			audio.samples[i] = static_cast<float>(
				0.5 * std::sin(2.0 * 3.14159265358979323846 * 1000.0 * static_cast<double>(i) / 48000.0));
		const fs::path file = folder / "tone.wav";
		test::writeWav(file, audio);
		const uint64_t track =
			app.call("track.add", {{"type", "audio"}, {"name", "Lead"}}).at("track").at("id").get<uint64_t>();
		const Json media =
			app.call(
				   "media.add", {{"path", file.u8string()}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
				.at("media");
		const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
		const Json event =
			app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", 48000}})
				.at("event")
				.at("id");
		REQUIRE(app.waitUntil([&display, &event] { return showsObject(display, "audioEvents", event); }));
		display.select({event.get<uint64_t>()});
		app.shell().step(std::chrono::milliseconds(0));
		return event.get<uint64_t>();
	}

	// Keyboard shortcuts in .menu-keys come from the key bindings, not the string table.
	void dropMenuKeys(Json& node)
	{
		Json kept = Json::array();
		for (Json& child : node.value("children", Json::array()))
		{
			const Json classes = child.value("classes", Json::array());
			if (child.value("tag", std::string()) == "span" &&
				std::find(classes.begin(), classes.end(), "menu-keys") != classes.end())
				continue;
			dropMenuKeys(child);
			kept.push_back(child);
		}
		if (node.contains("children"))
			node["children"] = kept;
	}

	// Audits the open menu that selector names and every submenu it holds, opening each submenu in turn through the
	// item that holds it, as the mouse does. Items the menu hides, such as Set to Region without regions, have none to
	// open. Returns how many submenus it audited.
	int auditOpenedMenu(
		test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		const Json found = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		Json opened = found[0];
		dropMenuKeys(opened);
		INFO(opened.dump());
		CHECK(test::translatedTree(opened));
		const Json children = app.ui().dom(window, selector, 2).at("elements");
		REQUIRE(children.size() == 1);
		int audited = 0;
		for (const Json& item : children[0].value("children", Json::array()))
		{
			if (item.value("tag", std::string()) != "menuitem" || !item.value("visible", false))
				continue;
			const Json itemChildren = item.value("children", Json::array());
			if (std::none_of(itemChildren.begin(), itemChildren.end(),
					[](const Json& child) { return child.value("tag", std::string()) == "menu"; }))
				continue;
			const std::string itemId = item.value("id", std::string());
			INFO(item.dump());
			REQUIRE(!itemId.empty());
			app.ui().move(window, {"#" + itemId, 0, std::nullopt});
			app.shell().step(std::chrono::milliseconds(0));
			const std::string submenu = "#" + itemId + " > menu";
			REQUIRE(app.waitUntil(
				[&app, &submenu, window]
				{
					const Json found = app.ui().dom(window, submenu, 0).at("elements");
					return found.size() == 1 && found[0].at("visible") == true;
				}));
			++audited;
			audited += auditOpenedMenu(app, submenu, window);
		}
		return audited;
	}

	// Opens the menu of a menu bar title and audits it and its submenus. Returns how many submenus it audited.
	int auditMenu(test::UiApp& app, const std::string& menu, std::optional<ui::WindowId> window = std::nullopt)
	{
		click(app, window, "#menu-bar button[menu=" + menu + "]");
		REQUIRE(app.waitUntil(
			[&app, &menu, window]
			{
				const Json found = app.ui().dom(window, "#" + menu, 0).at("elements");
				return found.size() == 1 && found[0].at("visible") == true;
			}));
		const int audited = auditOpenedMenu(app, "#" + menu, window);
		app.ui().key(window, "Escape");
		app.shell().step(std::chrono::milliseconds(0));
		return audited;
	}

	// Waits until the menu with the id is visible, audits it and its submenus, and closes it.
	int auditVisibleMenu(test::UiApp& app, const std::string& menu, std::optional<ui::WindowId> window = std::nullopt)
	{
		REQUIRE(app.waitUntil(
			[&app, &menu, window]
			{
				const Json found = app.ui().dom(window, "#" + menu, 0).at("elements");
				return found.size() == 1 && found[0].at("visible") == true;
			}));
		const int audited = auditOpenedMenu(app, "#" + menu, window);
		app.ui().key(window, "Escape");
		app.shell().step(std::chrono::milliseconds(0));
		return audited;
	}

	// Opens the pop-up menu of a button and audits it; returns how many submenus it audited.
	int auditPopupMenu(test::UiApp& app, const std::string& button, const std::string& menu)
	{
		INFO(button);
		click(app, std::nullopt, button);
		return auditVisibleMenu(app, menu);
	}

	// A macro and the example scripts, so that the Edit menu's Macros and Scripts submenus list user data beside
	// their fixed items.
	void addMacroAndScripts(test::UiApp& app)
	{
		app.call("settings.set",
			{{"values", {{"ui.macros", {{{"name", "Play"}, {"commands", {{{"command", "transport.play"}}}}}}}}}});
		REQUIRE(app.waitUntil(
			[&app]
			{
				return !app.ui()
							.dom(std::nullopt, "#macros-menu menuitem[command=\"macro.Play\"]", 0)
							.at("elements")
							.empty();
			}));
		REQUIRE(app.waitUntil(
			[&app]
			{
				return !app.ui()
							.dom(std::nullopt, "#scripts-menu menuitem[command=\"script.list-tracks\"]", 0)
							.at("elements")
							.empty();
			}));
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

TEST_CASE("the workspace and zoom preset dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();

	// New Workspace from its command, then the Workspaces organizer, whose Add opens New Workspace again.
	run(app, "window.addWorkspace");
	auditAndCancel(app, "add-workspace");

	app.call("workspace.add", {{"name", "Editing"}, {"type", "global"}});
	run(app, "window.workspaces");
	const ui::WindowId workspaces = audit(app, "workspaces");
	click(app, workspaces, "#workspaces-add");
	REQUIRE(app.waitUntil([&app] { return shown(app, "add-workspace"); }));
	auditAndCancel(app, "add-workspace");
	REQUIRE(app.waitUntil([&app] { return shown(app, "workspaces"); }));
	click(app, workspaces, "#workspaces-close");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "workspaces"); }));

	// Save Preset and Organize Presets from the zoom presets menu, with presets so Organize's rows are there.
	app.call("settings.set",
		{{"key", "ui.zoomPresets"},
			{"value",
				Json::array({{{"name", "Detail"}, {"seconds", 4.0}}, {{"name", "Overview"}, {"seconds", 120.0}}})}});
	REQUIRE(app.waitUntil([&display] { return display.zoomPresets().size() == 2; }));
	click(app, std::nullopt, "#zoom-presets");
	click(app, std::nullopt, "#zoom-preset-add");
	auditAndCancel(app, "zoom-preset");
	click(app, std::nullopt, "#zoom-presets");
	click(app, std::nullopt, "#zoom-presets-organize");
	REQUIRE(app.waitUntil(
		[&app] { return app.ui().dom(std::nullopt, "#zoom-presets-dialog .preset", 0).at("elements").size() == 2; }));
	const ui::WindowId organize = audit(app, "zoom-presets");
	click(app, organize, "#zoom-presets-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "zoom-presets"); }));

	// The controller lanes' Organize Presets opens the same dialog, with rows only it fills.
	app.call("settings.set",
		{{"key", "ui.controllerLanePresets"},
			{"value", Json::array({{{"name", "Expressive"}, {"lanes", {{{"type", "velocity"}}}}}})}});
	const uint64_t track = app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	const Json part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 3840}}).at("part").at("id");
	app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
	REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId editor = app.appUi().editorWindowId();
	REQUIRE(app.waitUntil(
		[&app, editor] { return !app.ui().dom(editor, ".controller-lane-area", 0).at("elements").empty(); }));
	REQUIRE(app.waitUntil(
		[&app, editor]
		{
			const Json items =
				app.ui().dom(editor, "#controller-setup-menu menuitem[lane-preset=Expressive]", 0).at("elements");
			return !items.empty();
		}));
	click(app, editor, "#controller-lane-setup");
	REQUIRE(app.waitUntil(
		[&app, editor]
		{
			const Json items =
				app.ui().dom(editor, "#controller-setup-menu menuitem[lane-action=organizePresets]", 0).at("elements");
			return !items.empty() && items[0].at("visible") == true;
		}));
	click(app, editor, "#controller-setup-menu menuitem[lane-action=organizePresets]");
	REQUIRE(app.waitUntil(
		[&app, editor] { return app.ui().dom(editor, "#zoom-presets-dialog .preset", 0).at("elements").size() == 1; }));
	const ui::WindowId lanesOrganize = audit(app, "zoom-presets");
	click(app, lanesOrganize, "#zoom-presets-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "zoom-presets"); }));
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

	// And about the new files, such as a copy made since the save.
	app.call("media.add", {{"path", outside.u8string()}, {"copy", true}});
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json jobs = app.call("job.list").at("jobs");
			return std::none_of(jobs.begin(), jobs.end(), [](const Json& job) { return job.at("state") == "running"; });
		}));
	run(app, "file.revert");
	click(app, audit(app, "discard-changes"), "#discard-changes");
	auditAndCancel(app, "revert-files");

	// The pool's Prepare Archive, for the file from outside, and Clean Up Media Folders, for a file in the media
	// folder that nothing uses.
	run(app, "pool.prepareArchive");
	auditAndCancel(app, "prepare-archive");
	test::writeWav(dir.path() / "project" / "Song media" / "2-kick.wav", {std::vector<float>(480, 0.25F), 1, 48000});
	run(app, "pool.cleanup");
	auditAndCancel(app, "cleanup");

	// Delete in the pool, for a clip that an event plays.
	const Json file = app.call("project.get").at("media")[0].at("id");
	const Json clip = app.call("clip.add", {{"media", file}}).at("clip").at("id");
	const Json track = app.call("track.add", {{"type", "audio"}}).at("track").at("id");
	app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}});
	run(app, "window.pool");
	const std::string row = "#pool listitem[value=c" + std::to_string(clip.get<uint64_t>()) + "]";
	REQUIRE(app.waitUntil([&] { return app.ui().dom(std::nullopt, row, 0).at("elements").size() == 1; }));
	click(app, app.main().id(), row + " span.used");
	app.ui().key(std::nullopt, "Delete");
	auditAndCancel(app, "remove-clips");
	app.call("pool.trash", {{"clips", {clip}}, {"withEvents", true}});
	run(app, "pool.emptyTrash");
	auditAndCancel(app, "empty-trash");

	// What a project whose GNUbase data is damaged lost.
	const fs::path damaged = dir.path() / "Damaged.dawproject";
	app.call("project.save", {{"path", damaged.u8string()}});
	std::map<std::string, std::string> entries = test::readZip(damaged.u8string());
	entries["gnubase.json"] = "{";
	test::writeZip(damaged.u8string(), entries);
	app.call("project.load", {{"path", damaged.u8string()}});
	click(app, audit(app, "load-warnings"), "#load-warnings-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "load-warnings"); }));
}

TEST_CASE("the add track, add bus and add rack instrument dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();

	// Add Track, on every page: Lua writes the fields, choices and user data.
	run(app, "project.addTrack");
	REQUIRE(app.waitUntil([&app] { return shown(app, "add-track"); }));
	const ui::WindowId addTrack = shownDocument(app, "add-track").first;
	for (const char* type : {"audio", "instrument", "sampler", "drum", "midi", "group", "effect", "folder", "marker",
			 "ruler", "tempo", "signature", "arranger", "transpose", "chord", "vca"})
	{
		INFO(type);
		click(app, addTrack, std::string("#type-") + type);
		REQUIRE(app.waitUntil(
			[&app, type = std::string(type)]
			{
				const Json list = app.ui().dom(app.main().id(), "#track-types", 0).at("elements");
				return !list.empty() && list[0].at("attributes").value("value", std::string()) == type;
			}));
		audit(app, "add-track");
	}
	click(app, addTrack, "#add-track-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "add-track"); }));

	// Add Bus: input, output and child, whose title, formats and channel mapping Lua writes.
	run(app, "bus.addInput");
	auditAndCancel(app, "add-bus", "#add-bus");
	run(app, "bus.addOutput");
	auditAndCancel(app, "add-bus", "#add-bus");
	const Json surround = app.call("bus.add", {{"direction", "output"}, {"format", "5.1"}}).at("bus");
	const std::optional<std::string> error = app.lua().run(
		"gnubase.ui.addChildBus{parent=" + std::to_string(surround.at("id").get<uint64_t>()) + "}", "child-bus");
	INFO(error.value_or(""));
	REQUIRE(!error.has_value());
	auditAndCancel(app, "add-bus", "#add-bus");

	// Add Rack Instrument, from the instrument rack.
	run(app, "window.instrumentRack");
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json button = app.ui().dom(std::nullopt, "#instrument-add-rack", 0).at("elements");
			return !button.empty() && button[0].at("visible") == true;
		}));
	click(app, std::nullopt, "#instrument-add-rack");
	auditAndCancel(app, "add-rack-instrument");
}

TEST_CASE("the Audio Connections dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	app.call("audio.setDevice", {{"inputChannels", 4}, {"outputChannels", 8}});
	app.call("audio.setPort", {{"input", true}, {"name", "Input 3"}, {"showAs", "Microphone"}});
	app.call("audio.setPort", {{"input", true}, {"name", "Input 4"}, {"visible", false}});
	const Json inputs = app.call("project.get").at("busses");
	app.call("bus.set", {{"bus", inputs[0].at("id")}, {"ports", {"Input 3", "Input 4"}}});
	app.call("bus.add",
		{{"direction", "input"}, {"name", "Drums In"}, {"format", "stereo"}, {"ports", {"Absent & port", ""}}});
	app.call("bus.savePreset", {{"direction", "input"}, {"name", "My Inputs"}});
	const Json surround =
		app.call("bus.add", {{"direction", "output"}, {"format", "5.1"}, {"name", "Surround"}}).at("bus");
	app.call("bus.add",
		{{"parent", surround.at("id")}, {"format", "stereo"}, {"name", "Rear pair"}, {"parentChannels", {4, 5}}});
	const Json group = app.call("track.add", {{"type", "group"}, {"name", "Drums"}, {"format", "5.1"}});
	app.call("track.add", {{"type", "effect"}, {"name", "Room"}});
	app.call("bus.add", {{"parent", group.at("channel").at("id")}, {"format", "mono"}, {"parentChannels", {0}}});

	run(app, "dialog.audioConnections");
	const ui::WindowId window = audit(app, "audio-connections", "#audio-connections");
	// The list's context menu.
	app.ui().click(window, {".connection-bus .bus-format", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	const Json menu = app.ui().dom(window, "#connections-remove-menu", 0).at("elements");
	REQUIRE(!menu.empty());
	INFO(menu.dump());
	CHECK(test::translatedTree(menu[0]));
	app.ui().key(window, "Escape");
	app.shell().step(std::chrono::milliseconds(0));
	// Outputs: the main mix, a surround bus with a child and its Add Child Bus action.
	click(app, window, "#connections-outputs");
	audit(app, "audio-connections", "#audio-connections");
	// Group/Effect: tracks, their output lists and a mapped child bus.
	click(app, window, "#connections-groups");
	audit(app, "audio-connections", "#audio-connections");
	// Control Room: a cue mix with a missing port and a channel of each type.
	for (const char* channel : {"monitor", "phones", "external", "talkback"})
		app.call("controlRoom.addChannel", {{"type", channel}, {"name", channel}});
	app.call("cue.add", {{"name", "Singer"}, {"ports", {"Output 1", "Absent"}}});
	app.call("controlRoom.savePreset", {{"name", "My Monitors"}});
	click(app, window, "#connections-cues");
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(window, ".connection-cue", 0).at("elements").empty(); }));
	audit(app, "audio-connections", "#audio-connections");
	// External Effects: one that is set up, a missing one, a favorite, a MIDI device and the add dialog.
	app.call("midiDevice.install", {{"name", "Rack"}});
	app.call("externalEffect.add", {{"name", "Plate"}});
	app.call("plugin.insert", {{"channel", group.at("channel").at("id")}, {"plugin", "external:Plate"}});
	app.call("externalEffect.remove", {{"name", "Plate"}});
	app.call("externalEffect.add", {{"name", "Tank"}, {"sendPorts", {"Output 3", "Absent"}}, {"midiDevice", "Rack"}});
	app.call("externalEffect.saveFavorite", {{"name", "Tank"}});
	click(app, window, "#connections-external");
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(window, ".connection-external", 0).at("elements").empty(); }));
	audit(app, "audio-connections", "#audio-connections");
	click(app, window, "#connections-add-external");
	auditAndCancel(app, "add-bus", "#add-bus");
	click(app, window, ".external-create-device");
	auditAndCancel(app, "create-midi-device", "#create-midi-device");
	// External Instruments: one that is set up and one that a track plays without it, and the add dialog.
	app.call("externalInstrument.add",
		{{"name", "Lead"}, {"midiDevice", "Rack"}, {"furtherReturns", Json::array({Json::array({"Input 3"})})}});
	app.call("externalInstrument.saveFavorite", {{"name", "Lead"}});
	const Json instrumentTrack = app.call("track.add", {{"type", "instrument"}}).at("channel").at("id");
	app.call("externalInstrument.add", {{"name", "Pad"}, {"returnPorts", {"Absent", "Input 4"}}});
	app.call("channel.set", {{"channel", instrumentTrack}, {"instrument", "externalInstrument:Pad"}});
	click(app, window, "#connections-external-instruments");
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(window, ".connection-instrument", 0).at("elements").empty(); }));
	audit(app, "audio-connections", "#audio-connections");
	app.call("externalInstrument.remove", {{"name", "Pad"}});
	REQUIRE(app.waitUntil(
		[&] { return !app.ui().dom(window, ".connection-instrument.missing", 0).at("elements").empty(); }));
	audit(app, "audio-connections", "#audio-connections");
	click(app, window, "#connections-add-instrument");
	auditAndCancel(app, "add-bus", "#add-bus");
	// A refused edit's message beside the translated controls.
	click(app, window, "#connections-inputs");
	click(app, window, "#bus-preset-save");
	audit(app, "audio-connections", "#audio-connections");
	click(app, window, "#connections-close");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "audio-connections"); }));
}

TEST_CASE("the track preset, import and conversion dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const test::TempDir dir;

	// Track Preset in Save, Load and Add mode, and with a MIDI track's choices.
	const uint64_t audio =
		app.call("track.add", {{"type", "audio"}, {"name", "Vocals"}}).at("track").at("id").get<uint64_t>();
	selectTrack(app, audio);
	run(app, "track.saveTrackPreset");
	auditAndCancel(app, "track-preset");
	app.call("track.savePreset", {{"tracks", {audio}}, {"name", "Vox"}});
	run(app, "track.loadTrackPreset");
	auditAndCancel(app, "track-preset");
	run(app, "project.addTrackFromPreset");
	auditAndCancel(app, "track-preset");
	const uint64_t midi =
		app.call("track.add", {{"type", "midi"}, {"name", "Keys"}}).at("track").at("id").get<uint64_t>();
	selectTrack(app, midi);
	run(app, "track.saveTrackPreset");
	auditAndCancel(app, "track-preset");
	app.call("track.savePreset", {{"tracks", {midi}}, {"name", "Lead"}, {"keep", "channel"}});
	run(app, "track.loadTrackPreset");
	auditAndCancel(app, "track-preset");

	// Import Tracks: a saved project with an audio track and a track that can't be imported yet.
	const fs::path source = dir.path() / "Band.dawproject";
	app.call("track.add", {{"type", "vca"}, {"name", "Faders"}});
	app.call("project.save", {{"path", source.u8string()}, {"embedMedia", false}});
	run(app, "file.importTracks");
	answer(app, source);
	auditAndCancel(app, "track-import");

	// Convert Tracks: Split Multi-Channel to Mono and Merge Mono to Multi-Channel.
	app.call("track.add", {{"type", "audio"}, {"name", "Stereo"}, {"format", "stereo"}});
	app.call("track.add", {{"type", "audio"}, {"name", "Mono"}, {"format", "mono"}});
	run(app, "project.convertSplitToMono");
	auditAndCancel(app, "split-to-mono");
	run(app, "project.convertMergeToMultiChannel");
	auditAndCancel(app, "merge-to-multichannel");
}

TEST_CASE("the Import Options dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const test::TempDir dir;
	app.call("project.save", {{"path", (dir.path() / "Project.dawproject").u8string()}, {"embedMedia", false}});
	const fs::path first = dir.path() / "kick.wav";
	const fs::path second = dir.path() / "snare.wav";
	test::writeWav(first, {std::vector<float>(4800, 0.25F), 2, 48000});
	test::writeWav(second, {std::vector<float>(4800, 0.25F), 2, 48000});
	display.importFiles({first.u8string(), second.u8string()});
	const ui::WindowId window = audit(app, "import-options");
	click(app, window, "#import-options-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "import-options"); }));
}

TEST_CASE("the export and render dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "tone.wav";
	test::writeWav(file, {std::vector<float>(4800, 0.25F), 2, 48000});
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"name", "Lead"}}).at("track").at("id").get<uint64_t>();
	const Json media =
		app.call("media.add", {{"path", file.u8string()}, {"sampleRate", 48000}, {"channels", 2}, {"length", 4800}})
			.at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const Json event = app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", 4800}})
						   .at("event")
						   .at("id");
	REQUIRE(app.waitUntil([&display, &event] { return showsObject(display, "audioEvents", event); }));
	app.call("transport.set", {{"left", 0}, {"right", 4800}});
	app.call("settings.set", {{"key", "ui.mixdownRecentPaths"}, {"value", Json::array({dir.path().u8string()})}});

	// The Export Audio Mixdown dialog with its format options, presets, recent paths, queue details and progress.
	run(app, "file.exportMixdown");
	const ui::WindowId mixdown = audit(app, "export-mixdown");
	click(app, mixdown, "#mixdown-format-options-toggle");
	audit(app, "export-mixdown");
	typeText(app, mixdown, "#mixdown-preset-name", "Delivery <preset>");
	click(app, mixdown, "#mixdown-preset-save");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.formatPresets").at("presets").size() == 1; }));
	click(app, mixdown, "#mixdown-queue-toggle");
	click(app, mixdown, "#mixdown-queue-add");
	REQUIRE(app.waitUntil([&] { return app.call("mixdown.queueGet").at("entries").size() == 1; }));
	click(app, mixdown, "#mixdown-queue-expand");
	audit(app, "export-mixdown");
	typeText(app, mixdown, "#mixdown-folder", dir.path().u8string());
	test::HeldJob held(app.engine(), "mixdown.export");
	click(app, mixdown, "#mixdown-export");
	REQUIRE(app.waitUntil([&] { return held.held() && shown(app, "render-progress"); }, std::chrono::seconds(30)));
	audit(app, "render-progress");
	app.engine().broadcast("job.progress",
		{{"job", held.job()}, {"kind", "mixdown.export"}, {"progress", 0.5}, {"detail", "Rendering detail"}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.ui().dom(std::nullopt, "#render-progress-file", 0).at("elements").at(0).at("text") ==
				"Rendering detail";
		}));
	audit(app, "render-progress");
	app.engine().broadcast("job.progress",
		{{"job", held.job()}, {"kind", "mixdown.export"}, {"progress", 1.0}, {"detail", "Rendering detail"}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.ui().dom(std::nullopt, "#render-progress-time", 0).at("elements").at(0).at("text") ==
				ui::pseudoLocalize("Finalizing export...");
		}));
	audit(app, "render-progress");
	click(app, std::nullopt, "#render-progress-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return !shown(app, "render-progress"); }));
	CHECK(held.release());
	REQUIRE(
		app.waitUntil([&] { return app.call("job.get", {{"job", held.job()}}).at("job").at("state") == "cancelled"; }));

	// Render Tracks and Render Selection, with the title TrackList writes for a selection.
	display.select({});
	selectTrack(app, track);
	run(app, "track.renderSettings");
	auditAndCancel(app, "render-settings", "#render-settings-dialog");
	select(app, display, track, {event.get<uint64_t>()});
	run(app, "track.renderSettings");
	auditAndCancel(app, "render-settings", "#render-settings-dialog");
}

TEST_CASE("the freeze and unfreeze options dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}});
	const fs::path file = dir.path() / "silence.wav";
	test::writeWav(file, {std::vector<float>(48000, 0.0F), 1, 48000});
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"name", "Ramp"}}).at("track").at("id").get<uint64_t>();
	const Json media =
		app.call("media.add", {{"path", file.u8string()}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", 48000}});
	selectTrack(app, track);
	run(app, "track.freezeSelectedSettings");
	const ui::WindowId freeze = audit(app, "freeze-options");
	click(app, freeze, "#freeze-options-ok");
	REQUIRE(app.waitUntil([&app]
		{ return !app.ui().dom(std::nullopt, "#track-list listitem.frozen", 0).at("elements").empty(); },
		std::chrono::seconds(60)));
	run(app, "track.freezeSelectedSettings");
	auditAndCancel(app, "unfreeze-options");
}

TEST_CASE("the mixer dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1200, 700}, true);
	app.appUi().showProject();
	const Json guitar = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}});
	const Json bass = app.call("track.add", {{"type", "audio"}, {"name", "Bass"}});
	const uint64_t guitarChannel = guitar.at("channel").at("id").get<uint64_t>();
	const uint64_t guitarTrack = guitar.at("track").at("id").get<uint64_t>();
	const uint64_t bassChannel = bass.at("channel").at("id").get<uint64_t>();
	const uint64_t bandChannel =
		app.call("track.add", {{"type", "vca"}, {"name", "Band"}}).at("channel").at("id").get<uint64_t>();
	app.call("track.add", {{"type", "vca"}, {"name", "Crew"}});
	app.call("linkGroup.add", {{"channels", {guitarChannel, bassChannel}}, {"name", "Rhythm"}, {"vca", bandChannel}});

	// A snapshot and automation data on the guitar track, so that recalling asks before it might delete it.
	app.call("mixer.saveSnapshot", {{"name", "Verse"}});
	const uint64_t lane = app.call("automationLane.add", {{"track", guitarTrack}, {"target", {{"type", "volume"}}}})
							  .at("lane")
							  .at("id")
							  .get<uint64_t>();
	app.call("automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", -3.0}}}}});

	// A limiter in a slot gives the guitar channel latency to show in the overview.
	const Json slot = app.call("plugin.insert", {{"channel", guitarChannel}, {"plugin", "builtin:limiter"}}).at("slot");
	REQUIRE(app.waitUntil(
		[&] { return app.call("plugin.get", {{"slot", slot.at("id")}}).at("slot").at("status") == "active"; }));

	run(app, "window.mixer");
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const ui::WindowId window = app.appUi().mixerWindow(1);
	const auto menuOpen = [&](const std::string& menu)
	{ return app.waitUntil([&] { return !app.ui().dom(window, menu + ".open", 0).at("elements").empty(); }); };

	// Link Group Settings from the VCA fader's menu, whose Select VCA Fader list mixes VCA names with New VCA Fader,
	// then VCA Fader Automation from leaving the VCA fader with OK. The strips come with the mixer's project read, a
	// step after the window opens.
	const std::string vcaStrip = ".mixer-channel[channel=" + std::to_string(bandChannel) + "]";
	waitForElement(app, window, vcaStrip + " .mixer-vca-menu");
	click(app, window, vcaStrip + " .mixer-vca-menu");
	REQUIRE(menuOpen("#mixer-link-menu"));
	click(app, window, "#mixer-link-menu menuitem[link=settings]");
	const ui::WindowId link = audit(app, "link-group-settings");
	click(app, link, "#link-group-settings-dialog [link=vca]");
	click(app, link, "#link-group-settings-dialog button[result=ok]");
	auditAndCancel(app, "link-group-automation");

	// Mixer Snapshot Recall Settings, and the warning before a recall might delete plug-in automation. The snapshot
	// menu's items come with the mixer's snapshot read, a step after the window opens too.
	click(app, window, "#mixer-snapshot-functions");
	REQUIRE(menuOpen("#mixer-snapshot-menu"));
	waitForElement(app, window, "#mixer-snapshot-menu menuitem[snapshot-function=settings]");
	click(app, window, "#mixer-snapshot-menu menuitem[snapshot-function=settings]");
	auditAndCancel(app, "mixer-snapshot-recall");
	click(app, window, "#mixer-snapshot-functions");
	REQUIRE(menuOpen("#mixer-snapshot-menu"));
	waitForElement(app, window, "#mixer-snapshot-menu menuitem[snapshot-recall=\"1\"]");
	click(app, window, "#mixer-snapshot-menu menuitem[snapshot-recall=\"1\"]");
	auditAndCancel(app, "mixer-snapshot-warning");

	// The Channel Latency Overview, with its rows of the channel's name, translated type and total.
	const std::string strip = ".mixer-channel[channel=" + std::to_string(guitarChannel) + "]";
	click(app, window, "#mixer-layout");
	click(app, window, "#mixer-layout-pane [setup-section=latency]");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json button = app.ui().dom(window, strip + " .mixer-latency-overview", 0).at("elements");
			return !button.empty() && !button[0].at("attributes").contains("disabled");
		}));
	click(app, window, strip + " .mixer-latency-overview");
	REQUIRE(app.waitUntil([&]
		{ return app.ui().dom(window, "#channel-latency-dialog .latency-rows tr", 0).at("elements").size() == 2; }));
	const ui::WindowId latency = audit(app, "channel-latency");
	click(app, latency, "#channel-latency-dialog .buttons button");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "channel-latency"); }));
}

TEST_CASE("the recording and click dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();

	// Lock Record, asking to stop and to punch out: Lua writes the punch out question and the confirm button.
	app.call("transport.set", {{"lockRecord", true}});
	app.call("transport.record");
	app.ui().key(std::nullopt, "Num0");
	REQUIRE(app.waitUntil([&app] { return shown(app, "lock-record"); }));
	{
		const ui::WindowId window = audit(app, "lock-record");
		const Json question = app.ui().dom(window, "#lock-record-question", 0).at("elements");
		REQUIRE(question.size() == 1);
		CHECK(test::translated(question[0].value("text", std::string())));
		click(app, window, "#lock-record-dialog button[result=cancel]");
		REQUIRE(app.waitUntil([&app] { return !shown(app, "lock-record"); }));
	}
	app.ui().key(std::nullopt, "Num*");
	REQUIRE(app.waitUntil([&app] { return shown(app, "lock-record"); }));
	{
		const ui::WindowId window = audit(app, "lock-record");
		const Json question = app.ui().dom(window, "#lock-record-question", 0).at("elements");
		REQUIRE(question.size() == 1);
		CHECK(test::translated(question[0].value("text", std::string())));
		click(app, window, "#lock-record-dialog button[result=cancel]");
		REQUIRE(app.waitUntil([&app] { return !shown(app, "lock-record"); }));
	}
	app.call("transport.set", {{"lockRecord", false}});
	app.call("transport.stop");
	REQUIRE(app.waitUntil([&] { return app.call("transport.get").at("recording") == false; }));

	// Max. Record Time: its title and the remaining time StatusLine writes, first without a recording track and then
	// with one, so that the hours and minutes or minutes and seconds text is translated too.
	run(app, "window.maxRecordTime");
	REQUIRE(app.waitUntil([&app] { return shown(app, "max-record-time"); }));
	const ui::WindowId recordTimeWindow = shownDocument(app, "max-record-time").first;
	const auto recordTime = [&app, recordTimeWindow]() -> std::string
	{
		const Json elements = app.ui().dom(recordTimeWindow, "#record-time", 0).at("elements");
		return elements.size() == 1 ? elements[0].value("text", std::string()) : std::string();
	};
	REQUIRE(app.waitUntil([&] { return !recordTime().empty(); }));
	audit(app, "max-record-time", "#record-time");
	const Json recorded = app.call("track.add", {{"type", "audio"}, {"channels", 1}});
	app.call("channel.set", {{"channel", recorded.at("channel").at("id")}, {"recordEnable", true}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const std::string text = recordTime();
			return std::any_of(text.begin(), text.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
		},
		std::chrono::seconds(10)));
	audit(app, "max-record-time", "#record-time");
	run(app, "window.maxRecordTime");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "max-record-time"); }));

	// Click Pattern Editor: the heading C++ writes, the library's list with the fixed User Pattern entry and pattern
	// names as user data, the stored message and the count error.
	app.appUi().docking().setVisible("project", "transportBar", true);
	app.appUi().docking().setSectionHidden("project", "transport", "clickPattern", false);
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(app.main().id(), "#click-pattern", 0).at("elements").empty(); }));
	click(app, std::nullopt, "#click-pattern");
	REQUIRE(app.waitUntil([&app] { return shown(app, "click-pattern"); }));
	const ui::WindowId pattern = audit(app, "click-pattern", "#click-pattern-editor");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json button = app.ui().dom(pattern, "#click-pattern-store", 0).at("elements");
			return !button.empty() && !button[0].value("attributes", Json::object()).contains("disabled");
		}));
	click(app, pattern, "#click-pattern-store");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json elements = app.ui().dom(pattern, "#click-pattern-error", 0).at("elements");
			return !elements.empty() && !elements[0].value("text", std::string()).empty();
		}));
	audit(app, "click-pattern", "#click-pattern-editor");
	typeText(app, pattern, "#click-pattern-count", "65");
	click(app, pattern, "#click-pattern-heading");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json elements = app.ui().dom(pattern, "#click-pattern-error", 0).at("elements");
			return !elements.empty() && !elements[0].value("text", std::string()).empty();
		}));
	audit(app, "click-pattern", "#click-pattern-editor");
	click(app, pattern, "#click-pattern-close");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "click-pattern"); }));

	// Metronome Setup, on every tab, with an output bus, an instrument track, an unavailable port and a saved pattern
	// so that the lists show both fixed entries and user data.
	const Json bus =
		app.call("bus.add", {{"direction", "output"}, {"name", "Click & Cue"}, {"format", "stereo"}}).at("bus");
	app.call("metronome.set", {{"audio", {{"outputs", {bus.at("id")}}}}, {"midi", {{"port", "dummy/out/Unplugged"}}}});
	app.call("track.add", {{"type", "instrument"}, {"name", "Click Instrument"}});
	app.call("metronome.savePatternPreset",
		{{"numerator", 4}, {"denominator", 4}, {"name", "Foo"}, {"accents", {1, 2, 2, 2}}});
	run(app, "window.metronomeSetup");
	REQUIRE(app.waitUntil([&app] { return shown(app, "metronome-setup"); }));
	const ui::WindowId setup = shownDocument(app, "metronome-setup").first;
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(setup, "#click-active", 0).at("elements").empty(); }));
	audit(app, "metronome-setup", "#metronome-setup");
	click(app, setup, "#metronome-sounds-tab");
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(setup, "#click-midi-channel", 0).at("elements").empty(); }));
	audit(app, "metronome-setup", "#metronome-setup");
	click(app, setup, "#metronome-patterns-tab");
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(setup, "#pattern-clicks", 0).at("elements").empty(); }));
	audit(app, "metronome-setup", "#metronome-setup");
	click(app, setup, "#metronome-sounds-tab");
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(setup, "#click-midi-channel", 0).at("elements").empty(); }));
	typeText(app, setup, "#click-midi-channel", "17");
	click(app, setup, "#metronome-ok");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json elements = app.ui().dom(setup, "#metronome-message", 0).at("elements");
			return !elements.empty() && !elements[0].value("text", std::string()).empty();
		}));
	audit(app, "metronome-setup", "#metronome-setup");
	click(app, setup, "#metronome-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "metronome-setup"); }));

	// The Project Synchronization Setup, on its three tabs, and the MMC Master Panel.
	run(app, "window.syncSetup");
	REQUIRE(app.waitUntil([&app] { return shown(app, "sync-setup"); }));
	const ui::WindowId syncSetup = shownDocument(app, "sync-setup").first;
	audit(app, "sync-setup", "#sync-setup");
	for (const char* tab : {"#sync-destinations-tab", "#sync-machine-tab"})
	{
		click(app, syncSetup, tab);
		audit(app, "sync-setup", "#sync-setup");
	}
	click(app, syncSetup, "#sync-close");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "sync-setup"); }));
	run(app, "window.mmcMaster");
	REQUIRE(app.waitUntil([&app] { return shown(app, "mmc-master"); }));
	audit(app, "mmc-master", "#mmc-panel");
	run(app, "window.mmcMaster");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "mmc-master"); }));
}

TEST_CASE("the start screen and the Windows dialog have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1280, 700}, true);
	app.appUi().showProject();
	const test::TempDir dir;

	// A template and a recent project so that the lists have rows, a user location for a list of its own, and the
	// hub's Project Location fields.
	const fs::path library = dir.path() / "library";
	fs::create_directories(library);
	app.call("project.saveTemplate", {{"name", "Band"}});
	app.call("project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}, {"embedMedia", false}});
	app.call("project.save", {{"path", (library / "Take.dawproject").u8string()}, {"embedMedia", false}});
	app.call("settings.set", {{"key", "hub.userLocations"}, {"value", Json::array({library.u8string()})}});
	app.call("settings.set", {{"key", "hub.showProjectLocation"}, {"value", true}});
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return shown(app, "start-screen"); }));
	waitForElement(app, std::nullopt, "#start-templates listitem");
	waitForElement(app, std::nullopt, "#start-recent listitem");
	const ui::WindowId window = audit(app, "start-screen", "#start-screen");
	CHECK(app.ui().dom(window, "#start-columns .column", 0).at("elements").size() == 3);

	// The context menus of the lists, each open in turn.
	for (const auto& [list, menu] : {std::pair{"start-templates", "start-templates-menu"},
			 std::pair{"start-recent", "start-recent-menu"}, std::pair{"start-location-0", "start-locations-menu"}})
	{
		INFO(list);
		waitForElement(app, window, std::string("#") + list + " listitem");
		app.ui().click(window, {std::string("#") + list + " listitem", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		const Json opened = app.ui().dom(window, std::string("#") + menu, 32).at("elements");
		REQUIRE(opened.size() == 1);
		CHECK(opened[0].at("visible") == true);
		audit(app, "start-screen", "#start-screen");
		app.ui().key(window, "Escape");
		app.shell().step(std::chrono::milliseconds(0));
	}
	click(app, window, "#start-screen button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "start-screen"); }));

	// The Windows dialog, listing the project window and the script console.
	run(app, "window.scriptConsole");
	REQUIRE(app.waitUntil([&app] { return shown(app, "script-console"); }));
	run(app, "window.windows");
	REQUIRE(app.waitUntil([&app] { return shown(app, "windows"); }));
	waitForElement(app, std::nullopt, "#windows-list listitem");
	const ui::WindowId windows = audit(app, "windows");
	// The rows are user data for the audit, but the windows' names come from their documents' titles, which are
	// translated: the project window's and the script console's rows are checked here.
	const Json rows = app.ui().dom(windows, "#windows-list listitem", 0).at("elements");
	size_t named = 0;
	for (const Json& row : rows)
	{
		INFO(row.dump());
		const std::string text = row.value("text", std::string());
		CHECK(!text.empty());
		CHECK(test::translated(text));
		++named;
	}
	CHECK(named >= 2);
	click(app, windows, "#windows-ok");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "windows"); }));
}

TEST_CASE("the transport controls and the time display have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 700}, true);
	app.setDpRatio(0.7F); // the panel's sections, longer in pseudo mode, still fit the smallest runner window
	app.appUi().showProject();

	// The panel's controls with the menus of the primary time format and of Tap Tempo, and the setup pane that lists
	// the sections by their labels.
	run(app, "window.transportPanel");
	REQUIRE(app.waitUntil([&app] { return app.appUi().transportPanel() != nullptr; }));
	const ui::WindowId panel = app.appUi().transportPanel()->id();
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(test::translated(shownDocument(app, "transport-panel").second));
	const auto auditPanel = [&app, panel](const std::string& selector)
	{
		const Json elements = app.ui().dom(panel, selector, 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements[0].dump());
		CHECK(test::translatedTree(elements[0]));
	};
	auditPanel("#transport");
	for (const auto& [button, menu] : {std::pair{"#primary-format", "#primary-format-menu"},
			 std::pair{"#secondary-format", "#secondary-format-menu"}})
	{
		click(app, panel, button);
		const Json opened = app.ui().dom(panel, menu, 32).at("elements");
		REQUIRE(opened.size() == 1);
		CHECK(opened[0].at("visible") == true);
		auditPanel(menu);
		app.ui().key(panel, "Escape");
		app.shell().step(std::chrono::milliseconds(0));
	}
	app.ui().click(panel, {"#tap-tempo", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.ui().dom(panel, "#tap-tempo-mode-menu", 0).at("elements").at(0).at("visible") == true);
	auditPanel("#tap-tempo-mode-menu");
	app.ui().key(panel, "Escape");
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().click(panel, {"#transport", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.ui().dom(panel, "#transport-setup", 0).at("elements").at(0).at("visible") == true);
	auditPanel("#transport-setup");
	app.ui().key(panel, "Escape");
	run(app, "window.transportPanel");
	REQUIRE(app.waitUntil([&app] { return app.appUi().transportPanel() == nullptr; }));

	// The time display window and its context menu.
	run(app, "window.timeDisplay");
	REQUIRE(app.waitUntil([&app] { return app.appUi().timeDisplay() != nullptr; }));
	const ui::WindowId display = app.appUi().timeDisplay()->id();
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(test::translated(shownDocument(app, "time-display").second));
	app.ui().click(display, {"#time-display", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	const Json menu = app.ui().dom(display, "#time-display-menu", 32).at("elements");
	REQUIRE(menu.size() == 1);
	CHECK(menu[0].at("visible") == true);
	CHECK(test::translatedTree(menu[0]));
}

TEST_CASE("the preferences dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 700}, true);
	app.appUi().showProject();
	app.call("preferences.savePreset", {{"name", "Mine"}, {"values", {{"project.autoSave", false}}}});
	run(app, "dialog.preferences");
	const ui::WindowId window = audit(app, "preferences", "#preferences");

	// Every page, including the ones Lua builds: their headings, labels, choices and sections.
	const Json pages = app.ui().dom(window, "#preferences-pages listitem", 0).at("elements");
	REQUIRE(pages.size() >= 20);
	for (const Json& item : pages)
	{
		const std::string id = item.at("attributes").at("value").get<std::string>();
		INFO(id);
		click(app, window, "#pages-" + id);
		REQUIRE(app.waitUntil(
			[&] { return app.ui().dom(window, "#page-" + id, 0).at("elements").at(0).at("visible") == true; }));
		audit(app, "preferences", "#preferences");
	}

	// The tool modifiers question: its title, message and Replace button.
	click(app, window, "#pages-editing-tool-modifiers");
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.ui().dom(window, "#page-editing-tool-modifiers", 0).at("elements").at(0).at("visible") == true;
		}));
	app.ui().click(
		window, {"#pref-tool-assign-dragDrop-sharedCopy", 0, std::nullopt}, ui::MouseButton::Left, 1, {"alt"});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&app] { return shown(app, "confirm"); }));
	{
		const ui::WindowId confirm = audit(app, "confirm", "#confirm-dialog");
		click(app, confirm, "#confirm-cancel");
	}
	REQUIRE(app.waitUntil([&app] { return !shown(app, "confirm"); }));

	// A validation message and the preset name message the dialog writes from the table.
	click(app, window, "#pages-general");
	REQUIRE(app.waitUntil(
		[&] { return app.ui().dom(window, "#page-general", 0).at("elements").at(0).at("visible") == true; }));
	typeText(app, window, "#pref-project-autoSaveFiles", "many");
	click(app, window, "#preferences-apply");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json message = app.ui().dom(window, "#preferences-message", 0).at("elements");
			return !message.empty() && !message[0].value("text", std::string()).empty();
		}));
	audit(app, "preferences", "#preferences");
	typeText(app, window, "#pref-project-autoSaveFiles", "5");
	click(app, window, "#preferences-apply");
	click(app, window, "#preferences-save-preset");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json message = app.ui().dom(window, "#preferences-message", 0).at("elements");
			return !message.empty() &&
				message[0].value("text", std::string()) == ui::pseudoLocalize("Enter the preset's name");
		}));
	audit(app, "preferences", "#preferences");
	click(app, window, "#preferences-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "preferences"); }));
}

TEST_CASE("the key commands dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 700}, true);
	app.appUi().showProject();
	app.call("keyCommands.savePreset", {{"name", "Mine"}});
	run(app, "dialog.keyCommands");
	const ui::WindowId window = audit(app, "key-commands", "#key-commands");

	// A command selected shows its keys and description; the command rows, keys and descriptions are user data.
	typeText(app, window, "#keycommands-search", "transport.stop");
	waitForElement(app, window, "#keycommands-list listitem[kc-command=\"transport.stop\"]");
	click(app, window, "#keycommands-list listitem[kc-command=\"transport.stop\"]");
	REQUIRE(
		app.waitUntil([&] { return !app.ui().dom(window, "#keycommands-keys listitem", 0).at("elements").empty(); }));
	audit(app, "key-commands", "#key-commands");

	// A key that another command has is taken from it, with the message naming the key and commands as user data.
	typeText(app, window, "#keycommands-search", "history.redo");
	waitForElement(app, window, "#keycommands-list listitem[kc-command=\"history.redo\"]");
	click(app, window, "#keycommands-list listitem[kc-command=\"history.redo\"]");
	click(app, window, "#keycommands-assign");
	app.ui().key(std::nullopt, "Mod+Z");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json message = app.ui().dom(window, "#keycommands-message", 0).at("elements");
			return !message.empty() && !message[0].value("text", std::string()).empty();
		}));
	audit(app, "key-commands", "#key-commands");

	// Press Key shows the key field with its translated prompt, and a pressed key as user data.
	click(app, window, "#keycommands-press-key");
	audit(app, "key-commands", "#key-commands");
	click(app, window, "#keycommands-key-search");
	app.ui().key(std::nullopt, "Mod+Z");
	app.shell().step(std::chrono::milliseconds(0));
	audit(app, "key-commands", "#key-commands");
	click(app, window, "#keycommands-press-key");

	// Remove and Defaults ask first.
	click(app, window, "#keycommands-keys listitem");
	click(app, window, "#keycommands-remove");
	REQUIRE(app.waitUntil([&app] { return shown(app, "confirm"); }));
	{
		const ui::WindowId confirm = audit(app, "confirm", "#confirm-dialog");
		click(app, confirm, "#confirm-cancel");
	}
	REQUIRE(app.waitUntil([&app] { return !shown(app, "confirm"); }));
	click(app, window, "#keycommands-defaults");
	REQUIRE(app.waitUntil([&app] { return shown(app, "confirm"); }));
	{
		const ui::WindowId confirm = audit(app, "confirm", "#confirm-dialog");
		click(app, confirm, "#confirm-cancel");
	}
	REQUIRE(app.waitUntil([&app] { return !shown(app, "confirm"); }));

	// Macros: their section's labels, the new macro's entry, its description and the messages.
	click(app, window, "#keycommands-show-macros");
	click(app, window, "#keycommands-rename-macro"); // no macro yet
	audit(app, "key-commands", "#key-commands");
	click(app, window, "#keycommands-new-macro");
	waitForElement(app, window, "#keycommands-macros listitem");
	click(app, window, "#keycommands-add-command"); // no command selected for the step
	audit(app, "key-commands", "#key-commands");
	click(app, window, "#keycommands-reset-search");
	click(app, window, "#keycommands-expand");
	app.shell().step(std::chrono::milliseconds(0));
	const Json rows = app.ui().dom(window, "#keycommands-list listitem.command", 0).at("elements");
	INFO(rows.dump());
	std::string macroRow;
	std::string macroName;
	for (const Json& row : rows)
	{
		if (!row.is_object() || !row.contains("attributes") || !row["attributes"].is_object())
			continue;
		const Json& attributes = row["attributes"];
		if (!attributes.contains("kc-command") || !attributes["kc-command"].is_string())
			continue;
		const std::string command = attributes["kc-command"].get<std::string>();
		if (command.rfind("macro.", 0) == 0 && row.contains("id"))
		{
			macroRow = "#" + row["id"].get<std::string>();
			macroName = command.substr(6);
		}
	}
	REQUIRE(!macroRow.empty());
	click(app, window, macroRow);
	audit(app, "key-commands", "#key-commands");
	click(app, window, "#keycommands-new-macro");
	typeText(app, window, "#keycommands-macro-name", macroName); // the first macro's name is taken
	click(app, window, "#keycommands-rename-macro");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json message = app.ui().dom(window, "#keycommands-message", 0).at("elements");
			return !message.empty() && !message[0].value("text", std::string()).empty();
		}));
	audit(app, "key-commands", "#key-commands");
	click(app, window, "#keycommands-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "key-commands"); }));
}

TEST_CASE("the channel settings window's title has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}}).at("track").at("id").get<uint64_t>();
	selectTrack(app, track);
	run(app, "window.channelSettings");
	REQUIRE(app.waitUntil([&app] { return shown(app, "channel-settings"); }));
	const auto [window, title] = shownDocument(app, "channel-settings");
	INFO(title);
	CHECK(window != 0);
	CHECK(test::translated(title));
}

// The windows that open in their own: their native titles come from the string table, as their documents' do.
TEST_CASE("the editors' and other windows' native titles have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const auto otherWindows = [&app]
	{
		const Json all = app.ui().windows();
		Json found = Json::array();
		for (const Json& window : all.at("windows"))
			if (!window.at("main").get<bool>())
				found.push_back(window);
		return found;
	};
	// The window's title with the project's name after it, as the shell composes it: the title part is translated.
	for (const auto& [command, title] :
		{std::pair{"window.markers", "Markers"}, {"window.onScreenKeyboard", "On-Screen Keyboard"},
			{"window.tempoTrack", "Tempo Track"}, {"window.arranger", "Arranger"}})
	{
		INFO(command);
		const size_t before = otherWindows().size();
		run(app, command);
		REQUIRE(app.waitUntil([&otherWindows, before] { return otherWindows().size() > before; }));
		const Json opened = otherWindows().back();
		INFO(opened.dump());
		const std::string native = opened.at("title").get<std::string>();
		CHECK(native.find(ui::pseudoLocalize(title)) != std::string::npos);
		run(app, command); // closes it again
		REQUIRE(app.waitUntil([&otherWindows, before] { return otherWindows().size() == before; }));
	}
}

// The undo steps the UI names: their descriptions come from the string table, so the history shows them translated.
TEST_CASE("the UI's undo step names have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}}).at("track").at("id").get<uint64_t>();
	selectTrack(app, track);
	run(app, "track.removeSelected");
	// The track's row goes from the track list once the step is done.
	REQUIRE(app.waitUntil(
		[&app, track]
		{
			return app.ui()
				.dom(std::nullopt, "#track-list listitem[value=\"" + std::to_string(track) + "\"]", 0)
				.at("elements")
				.empty();
		}));
	const Json history = app.call("history.get");
	const Json& steps = history.at("steps");
	REQUIRE(!steps.empty());
	const std::string action = steps.at(history.at("position").get<size_t>() - 1).at("action").get<std::string>();
	INFO(action);
	CHECK(test::translated(action));
	CHECK(action == ui::pseudoLocalize("Remove Selected Tracks"));
}

TEST_CASE("the project window's menu bar, toolbar and layout menus have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1280, 700}, true);
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	app.appUi().docking().setVisible("project", "statusLine", true);
	// A global and a project workspace, so that the Workspaces menu lists items with their type badges.
	app.call("workspace.add", {{"name", "Two Monitors"}, {"type", "global"}});
	app.call("workspace.add", {{"name", "Mixing"}, {"type", "project"}});
	waitForElement(app, std::nullopt, "#workspaces-menu menuitem[workspace-type=project]");
	app.shell().step(std::chrono::milliseconds(0));

	// A strip's contents, including the grip that docking.cpp adds with its tooltip.
	const auto audited = [&app](const std::string& selector)
	{
		const Json elements = app.ui().dom(std::nullopt, selector, 32).at("elements");
		REQUIRE(elements.size() == 1);
		for (const Json& child : elements[0].value("children", Json::array()))
		{
			INFO(child.dump());
			CHECK(test::translatedTree(child));
		}
	};
	audited("#menu-bar");
	audited("#track-list .track-list-header");
	audited("#track-list .track-list-footer");
	audited("#status-line");
	audited("#transport-bar");
	const Json sections = app.ui().dom(std::nullopt, "#toolbar .toolbar-section", 32).at("elements");
	REQUIRE(sections.size() >= 8);
	size_t checked = 0;
	for (const Json& section : sections)
	{
		INFO(section.dump());
		CHECK(test::translatedTree(section));
		++checked;
	}
	CHECK(checked >= 10);

	// A zone's tabs and its tab menu: the tabs' titles and the menu's items, which docking.cpp writes from the
	// panels' string-table entries, together with the Open in Separate Window item.
	app.appUi().docking().setVisible("project", "lower", true);
	app.shell().step(std::chrono::milliseconds(0));
	const Json tabs = app.ui().dom(std::nullopt, "tab[panel]", 32).at("elements");
	REQUIRE(!tabs.empty());
	for (const Json& tab : tabs)
	{
		INFO(tab.dump());
		CHECK(test::translatedTree(tab));
	}
	app.ui().click(std::nullopt, {"tab[panel=mixer]", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	const Json tabMenu = app.ui().dom(std::nullopt, "#tab-menu-lower", 32).at("elements");
	REQUIRE(tabMenu.size() == 1);
	CHECK(tabMenu[0].at("visible") == true);
	INFO(tabMenu[0].dump());
	CHECK(test::translatedTree(tabMenu[0]));
	app.ui().key(std::nullopt, "Escape");
	app.shell().step(std::chrono::milliseconds(0));

	// The Workspaces and Window menus and the window layout menu, opened from their buttons.
	for (const auto& [button, menu] : {std::pair{"#menu-bar button[menu=workspaces-menu]", "#workspaces-menu"},
			 std::pair{"#menu-bar button[menu=window-menu]", "#window-menu"},
			 std::pair{"#menu-bar button[menu=help-menu]", "#help-menu"},
			 std::pair{"#window-layout", "#window-layout-menu"}, std::pair{"#toolbar-setup", "#toolbar-setup"}})
	{
		INFO(button);
		if (std::string(button) == "#toolbar-setup")
			app.ui().click(std::nullopt, {"#toolbar", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		else
			click(app, std::nullopt, button);
		app.shell().step(std::chrono::milliseconds(0));
		Json opened = app.ui().dom(std::nullopt, menu, 32).at("elements");
		REQUIRE(opened.size() == 1);
		dropMenuKeys(opened[0]);
		CHECK(opened[0].at("visible") == true);
		INFO(opened[0].dump());
		CHECK(test::translatedTree(opened[0]));
		app.ui().key(std::nullopt, "Escape");
		app.shell().step(std::chrono::milliseconds(0));
	}
}

TEST_CASE("the Transport and Studio menus have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 700}, true);
	app.setDpRatio(0.7F);
	app.appUi().showProject();
	CHECK(auditMenu(app, "transport-menu") == 9);
	CHECK(auditMenu(app, "studio-menu") == 1);
}

TEST_CASE("the project window's remaining menus have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 700}, true);
	app.setDpRatio(0.7F);
	const ui::EventDisplay& display = app.appUi().showProject();
	app.appUi().docking().setSectionHidden("project", "toolbar", "automationMode", false);
	app.shell().step(std::chrono::milliseconds(0));

	// The track list's context menu.
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"name", "Lead"}}).at("track").at("id").get<uint64_t>();
	const std::string row = "#track-list listitem[value=\"" + std::to_string(track) + "\"] .track-name";
	waitForElement(app, std::nullopt, row);
	app.ui().click(std::nullopt, {row, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(auditVisibleMenu(app, "track-list-menu") == 2);

	// The event display's context menu, with a right click in the lanes, on two parts that To Front lists.
	for (int part = 0; part < 2; ++part)
		app.call("audioPart.add", {{"track", track}, {"position", 0}, {"length", 100 * time::g_ticksPerQuarter}});
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioParts").size() == 2; }));
	const Json lanes = app.ui().dom(std::nullopt, "event-lanes.events", 0).at("elements");
	REQUIRE(lanes.size() == 1);
	const Json box = lanes[0].at("box");
	const ui::Point at{box.at("x").get<int>() + 100, box.at("y").get<int>() + 20};
	app.ui().click(std::nullopt, {"", 0, at}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(auditVisibleMenu(app, "event-display-menu") == 4);

	// The toolbar's pop-up menus.
	CHECK(auditPopupMenu(app, "#global-automation-mode", "automation-mode-menu") == 0);
	REQUIRE(app.waitUntil(
		[&app] { return !app.ui().dom(std::nullopt, "#grid-type-menu > menuitem", 0).at("elements").empty(); }));
	CHECK(auditPopupMenu(app, "#snap-type", "snap-type-menu") == 0);
	CHECK(auditPopupMenu(app, "#grid-type", "grid-type-menu") == 0);
	CHECK(auditPopupMenu(app, "#auto-scroll-settings", "auto-scroll-menu") == 0);
	// A tool's button opens its menu on the second click, once it is the tool chosen.
	const auto toolMenu = [&app](const std::string& button, const std::string& menu)
	{
		click(app, std::nullopt, button);
		const Json found = app.ui().dom(std::nullopt, "#" + menu, 0).at("elements");
		if (found.size() == 1 && found[0].at("visible") == true)
			return auditVisibleMenu(app, menu);
		return auditPopupMenu(app, button, menu);
	};
	CHECK(toolMenu("#toolbar button[tool=objectSelection]", "object-selection-menu") == 0);
	CHECK(toolMenu("#toolbar button[tool=line]", "line-menu") == 0);
	CHECK(toolMenu("#toolbar button[tool=play]", "play-menu") == 0);
	CHECK(toolMenu("#toolbar button[tool=timeWarp]", "time-warp-toolbar-menu") == 0);

	// The Automation Functions menu of the automation panel, which the project document holds.
	app.ui().key(std::nullopt, "F6");
	app.shell().step(std::chrono::milliseconds(0));
	waitForElement(app, std::nullopt, "#right-zone .automation-functions");
	CHECK(auditPopupMenu(app, "#right-zone .automation-functions", "automation-functions-menu") == 0);

	// Track visibility: a configuration's name is user data on the button and in the menu. Move Configuration to
	// Position opens with two configurations or more.
	app.call("trackVisibility.set",
		{{"configurations",
			 {{{"name", "Mix"}, {"hidden", Json::array()}}, {{"name", "Drums"}, {"hidden", Json::array()}}}},
			{"configuration", "Mix"}});
	REQUIRE(app.waitUntil(
		[&app]
		{
			return !app.ui()
						.dom(std::nullopt, "#track-visibility-configurations [data-i18n-user]", 0)
						.at("elements")
						.empty();
		}));
	CHECK(auditPopupMenu(app, "#track-visibility-configurations", "track-visibility-configurations-menu") == 1);

	// Add Configuration and its name-taken message with the user's name in its own span.
	click(app, std::nullopt, "#track-visibility-configurations");
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json found = app.ui().dom(std::nullopt, "#track-visibility-configurations-menu", 0).at("elements");
			return found.size() == 1 && found[0].at("visible") == true;
		}));
	click(app, std::nullopt, "#track-visibility-configurations-menu menuitem[visibility-configuration=add]");
	const ui::WindowId dialog = audit(app, "visibility-configuration");
	app.ui().text(dialog, "Mix");
	app.ui().key(dialog, "Enter");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&app, dialog]
		{
			const Json found = app.ui().dom(dialog, "#visibility-configuration-error", 0).at("elements");
			return found.size() == 1 && !found[0].value("text", std::string()).empty();
		}));
	auditIn(app, dialog, "#visibility-configuration-error");
	click(app, dialog, "#visibility-configuration-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "visibility-configuration"); }));

	// Rename Configuration shows its own title.
	click(app, std::nullopt, "#track-visibility-configurations");
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json found = app.ui().dom(std::nullopt, "#track-visibility-configurations-menu", 0).at("elements");
			return found.size() == 1 && found[0].at("visible") == true;
		}));
	click(app, std::nullopt, "#track-visibility-configurations-menu menuitem[visibility-configuration=rename]");
	const ui::WindowId rename = audit(app, "visibility-configuration");
	click(app, rename, "#visibility-configuration-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "visibility-configuration"); }));
}

TEST_CASE("the markers window has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	app.call("track.add", {{"type", "marker"}});
	app.call("marker.add", {{"position", 0}, {"name", "Intro"}});
	app.call("marker.add", {{"type", "cycle"}, {"position", 0}, {"end", 1720320}, {"name", "Verse"}});
	run(app, "window.markers");
	REQUIRE(app.waitUntil(
		[&app] { return app.appUi().markers() != nullptr && app.appUi().markers()->markers().size() == 2; }));
	const auto markersWindow = shownDocument(app, "markers");
	const ui::WindowId window = markersWindow.first;
	REQUIRE(window != 0);
	CHECK(test::translated(markersWindow.second));
	const auto auditPart = [&app, window](const std::string& selector)
	{
		const Json elements = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements.dump());
		CHECK(test::translatedTree(elements[0]));
	};
	auditPart("#toolbar");
	auditPart("#marker-list");
	for (const auto& [button, menu] :
		{std::pair{"#marker-functions", "#marker-functions-menu"}, std::pair{"#marker-columns", "#marker-columns-menu"},
			std::pair{"#marker-settings", "#marker-settings-menu"}})
	{
		INFO(button);
		click(app, window, button);
		const Json opened = app.ui().dom(window, menu, 32).at("elements");
		REQUIRE(opened.size() == 1);
		CHECK(opened[0].at("visible") == true);
		auditPart(menu);
		app.ui().key(window, "Escape");
		app.shell().step(std::chrono::milliseconds(0));
	}
	app.ui().key(std::nullopt, "Mod+M");
	REQUIRE(app.waitUntil([&app] { return app.appUi().markers() == nullptr; }));
}

TEST_CASE("the Statistics window has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const test::TempDir dir;
	addToneEvent(app, display, dir.path());
	run(app, "audio.statistics");
	const ui::WindowId window = audit(app, "statistics");
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(window, ".st-event", 0).at("elements").empty(); }));
	const Json elements = app.ui().dom(window, "#statistics-dialog", 32).at("elements");
	REQUIRE(elements.size() == 1);
	INFO(elements.dump());
	CHECK(test::translatedTree(elements[0]));
	click(app, window, "#st-close");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "statistics"); }));
}

TEST_CASE("the audio process dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const test::TempDir dir;
	addToneEvent(app, display, dir.path());
	for (const char* command : {"audio.processFadeIn", "audio.processFadeOut", "audio.processGain",
			 "audio.processNormalize", "audio.processPitchShift", "audio.processResample", "audio.processTimeStretch"})
	{
		run(app, command);
		auditAndCancel(app, "audio-process", "#audio-process");
	}
}

TEST_CASE("the offline processing window has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const test::TempDir dir;
	addToneEvent(app, display, dir.path());
	run(app, "window.offlineProcessing");
	REQUIRE(app.waitUntil([&app] { return shown(app, "offline-processing"); }));
	const auto shownWindow = shownDocument(app, "offline-processing");
	const ui::WindowId window = shownWindow.first;
	CHECK(test::translated(shownWindow.second));
	const auto auditPart = [&app, window](const std::string& selector)
	{
		INFO(selector);
		const Json elements = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements.dump());
		CHECK(test::translatedTree(elements[0]));
	};
	auditPart("#toolbar");
	click(app, window, "#offline-add");
	waitForElement(app, window, "#offline-add-timeStretch");
	auditPart("#offline-add-menu");
	click(app, window, "#offline-add-timeStretch");
	waitForElement(app, window, "#offline-list listitem.selected");
	waitForElement(app, window, "#offline-setting-ratio");
	auditPart("#offline-zones");
	auditPart("#offline-list-menu");
	click(app, window, "#offline-add");
	waitForElement(app, window, "#offline-add-fadeIn");
	click(app, window, "#offline-add-fadeIn");
	waitForElement(app, window, "#offline-setting-curve-display");
	auditPart("#offline-zones");
	click(app, window, "#offline-add");
	waitForElement(app, window, "#offline-add-envelope");
	click(app, window, "#offline-add-envelope");
	waitForElement(app, window, "#offline-setting-curve-display");
	auditPart("#offline-zones");
	run(app, "window.offlineProcessing");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "offline-processing"); }));
}

TEST_CASE("the harmony voices dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const test::TempDir dir;
	addToneEvent(app, display, dir.path());
	run(app, "audio.generateHarmonyVoices");
	auditAndCancel(app, "harmony-voices", "#harmony-voices");
}

TEST_CASE("the Auto Fades dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"name", "Lead"}}).at("track").at("id").get<uint64_t>();

	run(app, "project.autoFades");
	const ui::WindowId projectDialog = audit(app, "auto-fades", "#auto-fades");
	typeText(app, projectDialog, "#auto-fades-length", "abc");
	click(app, projectDialog, "#auto-fades-ok");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json message = app.ui().dom(projectDialog, "#auto-fades-message", 0).at("elements");
			return !message.empty() && !message[0].value("text", std::string()).empty();
		}));
	const Json elements = app.ui().dom(projectDialog, "#auto-fades", 32).at("elements");
	REQUIRE(elements.size() == 1);
	INFO(elements.dump());
	CHECK(test::translatedTree(elements[0]));
	click(app, projectDialog, "#auto-fades-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "auto-fades"); }));

	// A track's settings: the title holds its name as user data, and Use Project Settings is there.
	selectTrack(app, track);
	run(app, "track.autoFades");
	const ui::WindowId trackDialog = audit(app, "auto-fades", "#auto-fades");
	const Json named = app.ui().dom(trackDialog, "#auto-fades-title span[data-i18n-user]", 0).at("elements");
	CHECK(named.size() == 1);
	click(app, trackDialog, "#auto-fades-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "auto-fades"); }));
}

TEST_CASE("the project error dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path blocker = dir.path() / "file";
	std::ofstream(blocker) << "not a folder";
	run(app, "file.saveAs");
	answer(app, blocker / "Song.dawproject");
	const ui::WindowId window = audit(app, "project-error");
	click(app, window, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "project-error"); }));
}

TEST_CASE("the AAF and OMF dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const test::TempDir dir;
	addToneEvent(app, display, dir.path());
	const std::string prefix = GENERATE("aaf", "omf");
	const std::string name = prefix == "aaf" ? "Aaf" : "Omf";
	const std::filesystem::path file = dir.path() / ("song." + prefix);
	app.call(prefix + "File.export", {{"file", file.u8string()}});
	run(app, "file.export" + name);
	auditAndCancel(app, prefix + "-export");
	for (const char* choice : {"#import-current-project", ""})
	{
		run(app, "file.import" + name);
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		CHECK(app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file}));
		if (*choice == '\0')
		{
			auditAndCancel(app, "import-new-project");
			continue;
		}
		REQUIRE(app.waitUntil([&app] { return shown(app, "import-new-project"); }));
		click(app, std::nullopt, choice);
		REQUIRE(app.waitUntil([&] { return shown(app, prefix + "-import"); }));
		auditAndCancel(app, prefix + "-import");
	}
}

TEST_CASE("the Repeat Events and Import MIDI File dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const test::TempDir dir;
	addToneEvent(app, display, dir.path());
	run(app, "edit.repeat");
	auditAndCancel(app, "repeat-events");
	run(app, "file.importMidi");
	auditAndCancel(app, "import-midi");
}

TEST_CASE("the chord track dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const Json part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 3840}}).at("part").at("id");
	REQUIRE(app.waitUntil([&display, &part] { return showsObject(display, "midiParts", part); }));
	select(app, display, track, {part.get<uint64_t>()});
	run(app, "track.createChordEventsSelected");
	auditAndCancel(app, "create-chord-events");
	run(app, "track.mapToChordTrackSelected");
	auditAndCancel(app, "map-to-chord-track");
	app.call("settings.set",
		{{"key", "midi.scales"},
			{"value", {{"own", {{{"name", "Same as major"}, {"pitches", {2, 4, 5, 7, 9, 11}}}}}}}});
	run(app, "window.musicalScales");
	auditAndCancel(app, "musical-scales");

	// The Follow Chord Track dialog, which the first mode chosen for a track opens.
	app.call("track.add", {{"type", "chord"}});
	app.appUi().docking().open("inspector");
	app.setDpRatio(0.5F); // so that the Chords section fits in the window
	selectTrack(app, track);
	const std::string follow = ".inspector select[control=followChords]";
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json sections = app.ui().dom(std::nullopt, ".inspector [section=chords]", 0).at("elements");
			return !sections.empty() && sections[0].at("visible") == true;
		}));
	click(app, std::nullopt, ".inspector [section=midiInserts] .section-header");
	click(app, std::nullopt, ".inspector [section=midiSends] .section-header");
	click(app, std::nullopt, follow);
	app.ui().key(std::nullopt, "Down");
	click(app, std::nullopt, follow);
	REQUIRE(app.waitUntil([&app] { return shown(app, "follow-chord-track"); }));
	auditAndCancel(app, "follow-chord-track");
}

TEST_CASE("the controller lane preset dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	const Json part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 3840}}).at("part").at("id");
	app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
	REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId editor = app.appUi().editorWindowId();
	REQUIRE(app.waitUntil(
		[&app, editor] { return !app.ui().dom(editor, ".controller-lane-area", 0).at("elements").empty(); }));
	click(app, editor, "#controller-lane-setup");
	REQUIRE(app.waitUntil(
		[&app, editor]
		{
			const Json items =
				app.ui().dom(editor, "#controller-setup-menu menuitem[lane-action=addPreset]", 0).at("elements");
			return !items.empty() && items[0].at("visible") == true;
		}));
	click(app, editor, "#controller-setup-menu menuitem[lane-action=addPreset]");
	const ui::WindowId dialog = audit(app, "controller-lane-preset", "#lane-preset-dialog");
	click(app, dialog, "#lane-preset-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "controller-lane-preset"); }));
}

TEST_CASE("the quick control preset dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1200, 640}, true);
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().setVisible("project", "infoLine", true);
	app.appUi().docking().open("inspector");
	app.shell().step(std::chrono::milliseconds(0));
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"name", "Keys"}}).at("track").at("id").get<uint64_t>();
	app.call("quickControl.assign", {{"track", track}, {"slot", 0}, {"target", Json{{"type", "volume"}}}});
	selectTrack(app, track);
	const std::string section = ".inspector [section=quickControls] ";
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = app.ui().dom(std::nullopt, section + ".section-header", 0).at("elements");
			return found.size() == 1 && found[0].at("visible") == true && found[0].at("box").at("width").get<int>() > 0;
		}));
	const std::string menu = "#inspector-quickcontrols-menu ";
	const auto openItem = [&](const std::string& item, const std::vector<std::string>& submenus)
	{
		INFO(item);
		app.ui().click(std::nullopt, {section + ".section-header", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		for (const std::string& submenu : submenus)
		{
			std::string parent = menu;
			parent += "menuitem[submenu=";
			parent += submenu;
			parent += "]";
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json found = app.ui().dom(std::nullopt, parent, 0).at("elements");
					return found.size() == 1 && found[0].at("visible") == true;
				}));
			app.ui().move(std::nullopt, {parent, 0, std::nullopt});
			app.shell().step(std::chrono::milliseconds(0));
		}
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json found = app.ui().dom(std::nullopt, menu + item, 0).at("elements");
				return found.size() == 1 && found[0].at("visible") == true;
			}));
		app.ui().click(std::nullopt, {menu + item, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};

	openItem(".quickcontrols-save-preset", {"presets"});
	const ui::WindowId save = audit(app, "quick-control-preset");
	typeText(app, save, "#quick-control-preset-name", "Mix");
	click(app, save, "#quick-control-preset-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "quick-control-preset"); }));
	REQUIRE(app.waitUntil([&] { return app.call("quickControl.presets").at("presets").size() == 1; }));

	openItem("menuitem[qc-rename-preset=Mix]", {"presets", "rename"});
	audit(app, "quick-control-preset");
	const Json title = app.ui().dom(std::nullopt, "#quick-control-preset-dialog .dialog-titlebar", 0).at("elements");
	REQUIRE(title.size() == 1);
	CHECK(title[0].value("text", std::string()) == ui::pseudoLocalize("Rename Preset"));
	click(app, shownDocument(app, "quick-control-preset").first, "#quick-control-preset-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "quick-control-preset"); }));
}

TEST_CASE("the mixer window has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	run(app, "window.mixer");
	REQUIRE(app.waitUntil([&app] { return app.appUi().mixer(1) != nullptr; }));
	const ui::WindowId window = app.appUi().mixerWindow(1);
	app.appUi().docking().setVisible("mixer1", "menuBar", true);
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&app, window] { return !app.ui().dom(window, "#menu-bar", 0).at("elements").empty(); }));
	const auto mixerWindow = shownDocument(app, "mixer");
	REQUIRE(mixerWindow.first != 0);
	CHECK(test::translated(mixerWindow.second));
	const auto auditPart = [&app, window](const std::string& selector)
	{
		const Json elements = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements.dump());
		Json shown = elements[0];
		dropMenuKeys(shown);
		CHECK(test::translatedTree(shown));
	};
	auditPart("#menu-bar");
	for (const auto& entry : {std::pair{"#menu-bar button[menu=file-menu]", "#file-menu"},
			 std::pair{"#menu-bar button[menu=edit-menu]", "#edit-menu"},
			 std::pair{"#menu-bar button[menu=studio-menu]", "#studio-menu"},
			 std::pair{"#menu-bar button[menu=window-menu]", "#window-menu"}})
	{
		const std::string button = entry.first;
		const std::string menu = entry.second;
		INFO(button);
		click(app, window, button);
		REQUIRE(app.waitUntil(
			[&app, window, &menu]
			{
				const Json found = app.ui().dom(window, menu, 0).at("elements");
				return found.size() == 1 && found[0].at("visible") == true;
			}));
		auditPart(menu);
		app.ui().key(window, "Escape");
		app.shell().step(std::chrono::milliseconds(0));
	}
}

TEST_CASE("the floating panel window has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1200, 700}, true);
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "right", true);
	app.appUi().docking().open("automation");
	app.appUi().docking().setFloating("automation", true);
	REQUIRE(app.waitUntil([&app] { return app.appUi().docking().windowOf("automation") != nullptr; }));
	const ui::WindowId window = app.appUi().docking().windowOf("automation")->id();
	app.shell().step(std::chrono::milliseconds(0));
	// Its title comes from the panel's string-table entry: the window's native one and the document's.
	const Json windows = app.ui().windows().at("windows");
	const Json* floating = nullptr;
	for (const Json& open : windows)
		if (open.at("id") == window)
			floating = &open;
	REQUIRE(floating != nullptr);
	INFO(floating->dump());
	// The shell composes the window's native title with the project's name after it, which is user data.
	CHECK(floating->at("title").get<std::string>().find(ui::pseudoLocalize("Automation")) != std::string::npos);
	CHECK(test::translated(shownDocument(app, "panel-window").second));
	const auto auditPart = [&app, window](const std::string& selector)
	{
		const Json elements = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements.dump());
		CHECK(test::translatedTree(elements[0]));
	};
	auditPart("#toolbar");
	waitForElement(app, window, ".automation-functions");
	click(app, window, ".automation-functions");
	REQUIRE(app.waitUntil(
		[&app, window]
		{
			const Json found = app.ui().dom(window, "#automation-functions-menu", 0).at("elements");
			return found.size() == 1 && found[0].at("visible") == true;
		}));
	auditPart("#automation-functions-menu");
}

TEST_CASE("the Project Setup dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	run(app, "dialog.projectSetup");
	const ui::WindowId window = audit(app, "project-setup", "#project-setup");
	typeText(app, window, "#setup-start", "soon");
	click(app, window, "#setup-ok");
	REQUIRE(app.waitUntil(
		[&app, window]
		{
			const Json found = app.ui().dom(window, "#project-setup-message", 0).at("elements");
			return found.size() == 1 && !found[0].value("text", std::string()).empty();
		}));
	const Json elements = app.ui().dom(window, "#project-setup", 32).at("elements");
	REQUIRE(elements.size() == 1);
	INFO(elements.dump());
	CHECK(test::translatedTree(elements[0]));
	click(app, window, "#setup-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "project-setup"); }));
}

TEST_CASE("the Studio Setup dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	run(app, "dialog.studioSetup");
	const ui::WindowId window = audit(app, "studio-setup", "#studio-setup");
	const auto auditDialog = [&app, window]
	{
		const Json elements = app.ui().dom(window, "#studio-setup", 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements.dump());
		CHECK(test::translatedTree(elements[0]));
	};
	for (const char* page : {"#devices-device", "#devices-video", "#devices-midi", "#devices-mpe", "#devices-remote",
			 "#devices-generic-remote"})
	{
		INFO(page);
		click(app, window, page);
		auditDialog();
	}
	click(app, window, "#devices-generic-remote");
	click(app, window, "#generic-add");
	auditDialog();
	click(app, window, "#devices-system");
	typeText(app, window, "#record-shift", "soon");
	click(app, window, "#ok");
	REQUIRE(app.waitUntil(
		[&app, window]
		{
			const Json found = app.ui().dom(window, "#studio-setup-message", 0).at("elements");
			return found.size() == 1 && !found[0].value("text", std::string()).empty();
		}));
	auditDialog();
	click(app, window, "#cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "studio-setup"); }));
}

TEST_CASE("the MIDI SysEx Editor has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const Json part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 3840}}).at("part").at("id");
	const Json controllers = Json::array({{{"position", 0}, {"type", "sysEx"}, {"data", {0xF0, 0x41, 0x10, 0xF7}}}});
	const Json sysex =
		app.call("controller.add", {{"part", part}, {"controllers", controllers}}).at("controllers").at(0).at("id");
	REQUIRE(app.waitUntil([&] { return display.project().at("midiParts").size() == 1; }));
	display.select({part.get<uint64_t>()});
	app.shell().step(std::chrono::milliseconds(0));
	app.keys().run("editor.openList", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId editor = app.appUi().editorWindowId();
	const std::string attributes = ".list-editor-rows .list-row[controller=\"" + std::to_string(sysex.get<uint64_t>()) +
		"\"] textdisplay[field=attributes]";
	waitForElement(app, editor, attributes);
	click(app, editor, attributes);
	const ui::WindowId dialog = audit(app, "sysex-editor");
	click(app, dialog, "#sysex-editor-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "sysex-editor"); }));
}

TEST_CASE(
	"the MIDI device manager, Import MIDI Devices and Device Panel have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1000, 700}, true);
	const Json banks = {{{"name", "Main Bank"}, {"folders", {"Empty Folder"}},
							{"patches",
								{{{"name", "Grand <Piano>"}, {"program", 0}, {"folder", "Keys"}},
									{{"name", "Warm Pad"}, {"program", 1}, {"folder", "Keys"}},
									{{"name", "Synth Lead"}, {"program", 2}}}}},
		{{"name", "Drum Bank"}, {"patches", {{{"name", "Kick"}, {"program", 0}}}}}};
	const Json filter = {{"name", "Filter"}, {"channel", 2},
		{"controls",
			{{{"name", "Cutoff"}, {"controller", 74}, {"default", 64}},
				{{"name", "Level"}, {"kind", "fader"}, {"controller", 7}, {"default", 100}},
				{{"name", "Hold"}, {"kind", "switch"}, {"controller", 64}}}}};
	const Json mod = {{"name", "Mod"}, {"controls", {{{"name", "Depth"}, {"controller", 1}}}}};
	app.call("midiDevice.install", {{"name", "Simple"}});
	app.call("midiDevice.install", {{"name", "Rack"}});
	app.call("midiDevice.set",
		{{"name", "Rack"}, {"banks", banks}, {"bankAssignment", {{"1", 0}}}, {"output", "dummy/out/Missing"},
			{"panels", {filter, mod}}});
	run(app, "window.midiDeviceManager");
	REQUIRE(app.waitUntil([&app] { return shown(app, "midi-devices"); }));
	const ui::WindowId manager = shownDocument(app, "midi-devices").first;
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(manager, "#patch-banks listitem", 0).at("elements").empty(); }));
	audit(app, "midi-devices", "#midi-devices");

	// Enable Edit shows the patch editor; a value the dialog validates shows its translated message.
	click(app, manager, "#enable-edit");
	click(app, manager, "#patch-banks listitem.preset");
	audit(app, "midi-devices", "#midi-devices");
	typeText(app, manager, "#patch-program", "129");
	click(app, manager, "#apply-patch");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json message = app.ui().dom(manager, "#midi-devices-message", 0).at("elements");
			return !message.empty() && !message[0].value("text", std::string()).empty();
		}));
	audit(app, "midi-devices", "#midi-devices");

	// A device without an output shows Not Connected beside its translated options.
	click(app, manager, "#installed-devices listitem[value=2]");
	audit(app, "midi-devices", "#midi-devices");

	// Import MIDI Devices lists the setup file's devices as user data.
	const test::TempDir dir;
	const fs::path setup = dir.path() / "Devices.xml";
	app.call("midiDevice.export", {{"path", setup.u8string()}});
	click(app, manager, "#import-setup");
	answer(app, setup);
	REQUIRE(app.waitUntil([&app] { return shown(app, "import-midi-devices"); }));
	const ui::WindowId import = shownDocument(app, "import-midi-devices").first;
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(import, "#import-devices input", 0).at("elements").empty(); }));
	audit(app, "import-midi-devices", "#import-midi-devices");
	click(app, import, "#import-midi-devices button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "import-midi-devices"); }));

	// Device Panel shows the device's controls and its messages.
	click(app, manager, "#installed-devices listitem[value=1]");
	click(app, manager, "#open-device");
	REQUIRE(app.waitUntil([&app] { return shown(app, "midi-device-panel"); }));
	const ui::WindowId panel = shownDocument(app, "midi-device-panel").first;
	REQUIRE(app.waitUntil(
		[&] { return app.ui().dom(panel, "#device-controls .device-control", 0).at("elements").size() == 3; }));
	audit(app, "midi-device-panel", "#midi-device-panel");
	// Edit Panel shows the panel's controls as rows, and its message.
	click(app, panel, "#edit-panel");
	REQUIRE(app.waitUntil([&app] { return shown(app, "midi-panel-editor"); }));
	const ui::WindowId editor = shownDocument(app, "midi-panel-editor").first;
	REQUIRE(app.waitUntil([&] { return app.ui().dom(editor, ".control-row", 0).at("elements").size() == 3; }));
	click(app, editor, "#add-control");
	REQUIRE(app.waitUntil([&] { return app.ui().dom(editor, ".control-row", 0).at("elements").size() == 4; }));
	audit(app, "midi-panel-editor", "#midi-panel-editor");
	click(app, editor, "#panel-editor-close");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "midi-panel-editor"); }));
	// Edit Device shows the device's structure: a node with a variable, and a parameter's SysEx message.
	click(app, panel, "#edit-device");
	REQUIRE(app.waitUntil([&app] { return shown(app, "midi-device-structure"); }));
	const ui::WindowId structure = shownDocument(app, "midi-device-structure").first;
	click(app, structure, "#add-node");
	click(app, structure, "#add-variable");
	audit(app, "midi-device-structure", "#midi-device-structure");
	click(app, structure, "#add-parameter");
	click(app, structure, "#create-sysex");
	REQUIRE(app.waitUntil([&] { return app.ui().dom(structure, ".message-value", 0).at("elements").size() == 1; }));
	audit(app, "midi-device-structure", "#midi-device-structure");
	click(app, structure, "#device-structure-close");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "midi-device-structure"); }));
	click(app, panel, "knob[control=\"1\"]");
	app.ui().key(panel, "Up");
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", banks}, {"output", ""}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json value = app.ui().dom(panel, ".device-value[control=\"1\"]", 0).at("elements");
			return !value.empty() && value[0].at("text") == "65"; // the panel keeps its values
		}));
	click(app, panel, "input[control=\"3\"]");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json message = app.ui().dom(panel, "#device-panel-message", 0).at("elements");
			return !message.empty() &&
				message[0].value("text", std::string()) == ui::pseudoLocalize("The device has no output");
		}));
	audit(app, "midi-device-panel", "#midi-device-panel");
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", banks}, {"panels", Json::array()}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json choice = app.ui().dom(panel, "#device-panel-choice", 0).at("elements");
			return !choice.empty() && choice[0].value("text", std::string()) == ui::pseudoLocalize("No panels");
		}));
	audit(app, "midi-device-panel", "#midi-device-panel");
	app.shell().close(panel);
	click(app, manager, "#close");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "midi-devices"); }));
}

TEST_CASE("the Drum Map Setup has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1200, 700}, true);
	app.appUi().showProject();
	app.call("track.add", {{"type", "instrument"}, {"name", "Bass"}});
	run(app, "drumMap.setup");
	REQUIRE(app.waitUntil([&app] { return shown(app, "drum-maps"); }));
	const ui::WindowId window = shownDocument(app, "drum-maps").first;
	REQUIRE(app.waitUntil(
		[&app, window] { return app.ui().dom(window, "#drum-maps listitem", 0).at("elements").size() == 1; }));
	waitForElement(app, window, ".sound-row select");
	const Json elements = app.ui().dom(window, "#drum-maps-dialog", 32).at("elements");
	REQUIRE(elements.size() == 1);
	INFO(elements.dump());
	CHECK(test::translatedTree(elements[0]));
	click(app, window, "#drum-map-score-tab");
	waitForElement(app, window, "#drum-map-score .sound-row select");
	click(app, window, "#drum-map-score .sound-row select");
	const Json score = app.ui().dom(window, "#drum-maps-dialog", 32).at("elements");
	REQUIRE(score.size() == 1);
	CHECK(test::translatedTree(score[0]));
	click(app, window, "#drum-maps-close");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "drum-maps"); }));
}

TEST_CASE("the Control Room window has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	run(app, "window.controlRoom");
	REQUIRE(app.waitUntil([&app] { return shown(app, "control-room"); }));
	const auto [window, title] = shownDocument(app, "control-room");
	const ui::WindowId room = window; // a lambda can't capture a structured binding before C++20
	CHECK(test::translated(title));
	auditIn(app, window, "#control-room-off");
	for (const char* channel : {"monitor", "phones", "external", "talkback"})
		app.call("controlRoom.addChannel", {{"type", channel}, {"name", "My channel"}});
	app.call("cue.add", {{"name", "Singer"}});
	app.call("controlRoom.set", {{"enabled", true}});
	waitForElement(app, window, "[room=cue1]");
	waitForElement(app, window, "[room=gain-talkback1]");
	auditIn(app, window, "#control-room-sections");

	// The cue mix context menu (pp. 530-532), with its two submenu titles, and the cue value dialog that Change Cue
	// Sends Levels opens.
	app.ui().click(window, {"[room=cue1]", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(room, "#cue-menu-1.open", 0).at("elements").empty(); }));
	app.ui().move(window, {"#cue-1-own", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	auditIn(app, window, "#control-room-menus");
	click(app, window, "#cue-menu-1 menuitem[cue-action=changeLevels][cue-all=false]");
	auditAndCancel(app, "cue-value");

	// The Control Room panel in the project window's right zone, which its key command shows there (p. 520), shows no
	// untranslated text either.
	run(app, "window.controlRoomPanel");
	waitForElement(app, std::nullopt, "[room=cue1]");
	waitForElement(app, std::nullopt, "[room=speakers] [speaker=\"L\"]");
	auditIn(app, std::nullopt, "#control-room-panel");
}

TEST_CASE("the arranger editor has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	app.call("track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	const Json first = app.call("arranger.add", {{"position", 0}, {"end", 48000}}).at("event").at("id");
	const Json second = app.call("arranger.add", {{"position", 48000}, {"end", 96000}}).at("event").at("id");
	app.call("arranger.setChain", {{"steps", Json::array({{{"event", second}}, {{"event", first}}})}});
	run(app, "window.arranger");
	REQUIRE(app.waitUntil([&app] { return shown(app, "arranger-editor"); }));
	const auto editorWindow = shownDocument(app, "arranger-editor");
	const ui::WindowId window = editorWindow.first;
	CHECK(test::translated(editorWindow.second));
	waitForElement(app, window, "#step-0");
	waitForElement(app, window, "#arranger-events .arranger-row");
	const auto auditPart = [&app, window](const std::string& selector)
	{
		INFO(selector);
		const Json elements = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements.dump());
		CHECK(test::translatedTree(elements[0]));
	};
	auditPart("#toolbar");
	auditPart("#arranger-lists");
	app.ui().click(window, {"#step-0 .repeats", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&app, window]
		{
			const Json menu = app.ui().dom(window, "#chain-step-menu", 0).at("elements");
			return !menu.empty() && menu[0].at("visible") == true;
		}));
	auditPart("#chain-step-menu");
	app.ui().key(window, "Escape");
	app.shell().step(std::chrono::milliseconds(0));
	click(app, window, "#flatten-with-options");
	click(app, window, "#flatten-source-checked");
	click(app, window, "#flatten-destination-new");
	waitForElement(app, window, "#flatten-chains .flatten-row");
	auditPart("#flatten-options");
	run(app, "window.arranger");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "arranger-editor"); }));
}

TEST_CASE("the crossfade editor has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const Json media =
		app.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 2880000}})
			.at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const auto addEvent = [&app, track, &clip](int64_t position)
	{
		return app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", position}, {"length", 48000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t first = addEvent(0);
	const uint64_t second = addEvent(36000);
	REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").size() == 2; }));
	app.call("event.crossfade", {{"events", {first, second}}});
	REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").at(1).at("crossfade").is_object(); }));
	display.select({first, second});
	app.shell().step(std::chrono::milliseconds(0));
	app.keys().run("audio.crossfade", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return shown(app, "crossfade"); }));
	const auto [window, title] = shownDocument(app, "crossfade");
	CHECK(test::translated(title));
	waitForElement(app, window, "#crossfade-mode");
	const Json elements = app.ui().dom(window, "#crossfade-editor", 32).at("elements");
	REQUIRE(elements.size() == 1);
	INFO(elements.dump());
	CHECK(test::translatedTree(elements[0]));
	click(app, window, "#crossfade-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "crossfade"); }));
}

TEST_CASE("the File menu has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	// A recent project, so that Recent Projects has a submenu with a user data item to audit.
	const test::TempDir dir;
	app.call("project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}});
	REQUIRE(app.waitUntil(
		[&app] { return !app.ui().dom(std::nullopt, "#recent-projects-menu menuitem", 0).at("elements").empty(); }));
	CHECK(auditMenu(app, "file-menu") == 3);
}

TEST_CASE("the Edit menu has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	addMacroAndScripts(app);
	CHECK(auditMenu(app, "edit-menu") == 10);
}

TEST_CASE("the Media menu has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	CHECK(auditMenu(app, "media-menu") == 1);
}

TEST_CASE("the Project menu has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	// Two versions, so that the Activate Version submenu lists user data.
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"name", "Lead"}}).at("track").at("id").get<uint64_t>();
	app.call("trackVersion.duplicate", {{"tracks", {track}}});
	selectTrack(app, track);
	REQUIRE(app.waitUntil([&app]
		{ return !app.ui().dom(std::nullopt, "#track-versions-list menuitem[version]", 0).at("elements").empty(); }));
	CHECK(auditMenu(app, "project-menu") == 7);
}

TEST_CASE("the Audio menu has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	CHECK(auditMenu(app, "audio-menu") == 6);
}

TEST_CASE("the MIDI menu has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	CHECK(auditMenu(app, "midi-menu") == 2);
}

TEST_CASE("the tempo track editor has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	app.call("tempo.add", {{"position", 4 * 48000}, {"bpm", 90.0}, {"ramp", true}});
	app.call("signature.add", {{"bar", 1}, {"numerator", 3}, {"denominator", 4}});
	app.ui().key(std::nullopt, "Mod+T");
	REQUIRE(app.waitUntil([&app] { return app.appUi().tempoEditor() != nullptr; }));
	const ui::WindowId window = app.appUi().tempoWindow();
	REQUIRE(app.waitUntil([&app] { return shown(app, "tempo-editor"); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(test::translated(shownDocument(app, "tempo-editor").second));
	auditIn(app, window, "#toolbar");

	// A selected tempo event shows the tempo info line, including its drop-down list's options.
	waitForElement(app, window, ".tempo-point");
	click(app, window, ".tempo-point");
	const auto hidden = [&app, window](const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 0).at("elements");
		return found.empty() || classSet(found[0], "hidden");
	};
	REQUIRE(app.waitUntil([&] { return !hidden("#tempo-info"); }));
	auditIn(app, window, "#tempo-info");

	// A selected time signature event shows the signature info line.
	waitForElement(app, window, ".signature-event");
	click(app, window, ".signature-event");
	REQUIRE(app.waitUntil([&] { return !hidden("#signature-info"); }));
	auditIn(app, window, "#signature-info");
	app.ui().key(window, "Mod+T");
	REQUIRE(app.waitUntil([&app] { return app.appUi().tempoEditor() == nullptr; }));
}

TEST_CASE("the tempo detection and grid settings dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1200, 800}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	const Json part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 3840}, {"name", "Keys"}})
						  .at("part")
						  .at("id");
	REQUIRE(app.waitUntil([&display, &part] { return showsObject(display, "midiParts", part); }));
	display.select({part.get<uint64_t>()});
	app.shell().step(std::chrono::milliseconds(0));

	// Tempo Detection, from its command for the selected part.
	run(app, "tempo.detection");
	auditAndCancel(app, "tempo-detection");

	// Grid Settings, from the pitchbend controller lane's Set up Grid button.
	app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
	REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId editor = app.appUi().editorWindowId();
	app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "pitchBend"}}}}});
	REQUIRE(app.waitUntil([&app, editor]
		{ return !app.ui().dom(editor, ".controller-lane[lane-kind=pitchBend]", 0).at("elements").empty(); }));
	app.call("track.set", {{"track", track}, {"pitchbendGrid", {{"show", true}}}});
	REQUIRE(app.waitUntil(
		[&app, editor]
		{
			const Json found = app.ui().dom(editor, ".pitchbend-control[lane-action=setupGrid]", 0).at("elements");
			return !found.empty() && found[0].at("visible") == true;
		}));
	click(app, editor, ".pitchbend-control[lane-action=setupGrid]");
	auditAndCancel(app, "pitchbend-grid-settings", "#pitchbend-grid-dialog");

	// Dynamics Mapping Setup, from the Dynamics lane's Set button (#737).
	app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "dynamics"}}}}});
	waitForElement(app, editor, ".pitchbend-control[lane-action=setupDynamics]");
	click(app, editor, ".pitchbend-control[lane-action=setupDynamics]");
	auditAndCancel(app, "dynamics-mapping", "#dynamics-mapping-dialog");
}

TEST_CASE("the fade editor and Detect Silence dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 700}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "tone.wav";
	test::writeWav(file, {std::vector<float>(48000, 0.25F), 1, 48000});
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const Json media =
		app.call("media.add", {{"path", file.u8string()}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}, {"name", "Take <clip>"}}).at("clip").at("id");
	const Json first =
		app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", 48000}})
			.at("event")
			.at("id");
	const Json second =
		app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 48000}, {"length", 48000}})
			.at("event")
			.at("id");
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));

	// The fade editor, with a user preset and the translated length error message.
	app.call("fade.savePreset",
		{{"name", "Soft <preset>"},
			{"fades",
				{{"fadeIn", {{"shape", "linear"}, {"length", 0.01}}},
					{"fadeOut", {{"shape", "linear"}, {"length", 0.02}}}}}});
	display.select({first.get<uint64_t>()});
	app.shell().step(std::chrono::milliseconds(0));
	run(app, "audio.fadeEditor");
	const ui::WindowId fades = audit(app, "fade-editor", "#fade-editor");
	const Json presetOptions = app.ui().dom(fades, "#fade-preset", 0).at("elements").at(0).at("options");
	REQUIRE(presetOptions.size() == 2);
	CHECK(presetOptions[1].value("userData", false));
	typeText(app, fades, "#fade-in-length", "bad");
	click(app, fades, "#fade-editor-default");
	REQUIRE(app.waitUntil(
		[&app, fades]
		{
			const Json found = app.ui().dom(fades, "#fade-editor-message", 0).at("elements");
			return !found.empty() && !found[0].value("text", std::string()).empty();
		}));
	audit(app, "fade-editor", "#fade-editor");
	click(app, fades, "#fade-editor-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "fade-editor"); }));

	run(app, "audio.bounceSelection");
	auditAndCancel(app, "bounce-selection");

	// Detect Silence for the two selected events, whose clip name is user data beside the translated position.
	display.select({first.get<uint64_t>(), second.get<uint64_t>()});
	app.shell().step(std::chrono::milliseconds(0));
	run(app, "audio.detectSilence");
	const ui::WindowId silence = audit(app, "detect-silence", "#detect-silence-dialog");
	const Json eventName = app.ui().dom(silence, "#ds-event", 0).at("elements");
	REQUIRE(eventName.size() == 1);
	CHECK(eventName[0].value("text", std::string()).find("Take <clip>") != std::string::npos);
	click(app, silence, "#ds-analyze");
	REQUIRE(app.waitUntil(
		[&app, silence]
		{
			const Json sections = app.ui().dom(silence, "#ds-sections", 0).at("elements");
			const Json message = app.ui().dom(silence, "#ds-message", 0).at("elements");
			return !sections.empty() && sections[0].value("text", std::string()) != "-" &&
				(message.empty() || message[0].value("text", std::string()).empty());
		}));
	audit(app, "detect-silence", "#detect-silence-dialog");
	click(app, silence, "#ds-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "detect-silence"); }));
}

TEST_CASE("the on-screen keyboard has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	app.ui().key(std::nullopt, "Alt+K");
	REQUIRE(app.waitUntil([&app] { return app.appUi().keyboard() != nullptr; }));
	const ui::WindowId window = app.appUi().keyboardWindow();
	REQUIRE(app.waitUntil([&app] { return shown(app, "onscreen-keyboard"); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(test::translated(shownDocument(app, "onscreen-keyboard").second));
	auditIn(app, window, "#keyboard-controls");
	auditIn(app, window, "#keyboard-wheels");
	auditIn(app, window, "#keys");
	click(app, window, "#keyboard-type");
	auditIn(app, window, "#keyboard-controls");
	app.ui().key(std::nullopt, "Alt+K");
	REQUIRE(app.waitUntil([&app] { return app.appUi().keyboard() == nullptr; }));
}

TEST_CASE("the editor window's menus have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const Json part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 3840}}).at("part").at("id");
	app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
	REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId window = app.appUi().editorWindowId();
	REQUIRE(app.waitUntil([&app] { return shown(app, "editor"); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(test::translated(shownDocument(app, "editor").second));
	app.appUi().docking().setVisible("editorWindow", "menuBar", true);
	REQUIRE(app.waitUntil(
		[&app, window]
		{
			const Json found = app.ui().dom(window, "#menu-bar button[menu=file-menu]", 0).at("elements");
			return !found.empty() && found[0].at("visible") == true;
		}));
	for (const auto& [menu, submenus] :
		{std::pair{"file-menu", 0}, std::pair{"edit-menu", 1}, std::pair{"window-menu", 0}}) // Edit > Select
	{
		INFO(menu);
		CHECK(auditMenu(app, menu, window) == submenus);
	}
}

TEST_CASE("the sample editor's shared copies dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 700}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "tone.wav";
	test::writeWav(file, {std::vector<float>(9600, 0.25F), 1, 48000});
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const Json media =
		app.call("media.add", {{"path", file.u8string()}, {"sampleRate", 48000}, {"channels", 1}, {"length", 9600}})
			.at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const Json event = app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", 9600}})
						   .at("event")
						   .at("id");
	app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 48000}, {"length", 9600}});
	REQUIRE(app.waitUntil([&display, &event] { return showsObject(display, "audioEvents", event); }));
	display.select({event.get<uint64_t>()});
	app.keys().run("editor.openClose", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.appUi().sampleEditorWindow() != nullptr; }));
	const ui::WindowId window = app.appUi().sampleEditorWindowId();
	REQUIRE(app.waitUntil([&app] { return shown(app, "sample-editor"); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(test::translated(shownDocument(app, "sample-editor").second));
	app.call("sampleEditor.set", {{"selectionStart", 2000}, {"selectionEnd", 3000}});
	// The button is always visible but is disabled until the editor has shown the selection, and a click on a
	// disabled button opens no menu: wait for it to be enabled.
	REQUIRE(app.waitUntil(
		[&app, window]
		{
			const Json found = app.ui().dom(window, "#se-basic-commands", 0).at("elements");
			return !found.empty() && found[0].at("visible") == true &&
				!found[0].value("attributes", Json::object()).contains("disabled");
		}));
	click(app, window, "#se-basic-commands");
	REQUIRE(app.waitUntil(
		[&app, window]
		{
			const Json found = app.ui().dom(window, "#se-process-menu [process=delete]", 0).at("elements");
			return !found.empty() && found[0].at("visible") == true;
		}));
	click(app, window, "#se-process-menu [process=delete]");
	auditAndCancel(app, "sample-editor-shared-copy", "#se-shared-copy-dialog");
}

TEST_CASE("the setup preset dialog and the floating strip's menu have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1280, 700}, true);
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "statusLine", true);
	app.shell().step(std::chrono::milliseconds(0));

	// Save Preset in the toolbar's setup pane opens the setup preset dialog in the project window.
	app.ui().click(std::nullopt, {"#toolbar", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	waitForElement(app, std::nullopt, "#toolbar-setup [setup-preset-save]");
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json found = app.ui().dom(std::nullopt, "#toolbar-setup", 0).at("elements");
			return found.size() == 1 && found[0].at("visible") == true;
		}));
	click(app, std::nullopt, "#toolbar-setup [setup-preset-save]");
	const ui::WindowId presetDialog = audit(app, "setup-preset", "#setup-preset-dialog");
	click(app, presetDialog, "#setup-preset-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "setup-preset"); }));

	// The status line has no context menu of its own: its floating window's static #strip-menu docks it.
	ui::Docking& docking = app.appUi().docking();
	docking.setStripPlace("project", "statusLine", "floating");
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("statusLine") != nullptr; }));
	const ui::WindowId stripWindow = docking.stripWindow("statusLine")->id();
	app.shell().step(std::chrono::milliseconds(0));
	const Json menu = app.ui().dom(stripWindow, "#strip-menu", 32).at("elements");
	REQUIRE(menu.size() == 1);
	INFO(menu[0].dump());
	CHECK(test::translatedTree(menu[0]));
	docking.setStripPlace("project", "statusLine", "bottom");
	REQUIRE(app.waitUntil([&docking] { return docking.stripWindow("statusLine") == nullptr; }));
}

TEST_CASE("the Spectrum Analyzer has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const test::TempDir dir;
	// A second of stereo: 1 kHz on the left, 3 kHz on the right, so that the channel selector lists both and All
	// Channels.
	test::Audio audio;
	audio.sampleRate = 48000;
	audio.channels = 2;
	audio.samples.resize(size_t{2} * 48000);
	for (size_t i = 0; i < 48000; ++i)
	{
		const double t = static_cast<double>(i) / 48000.0;
		audio.samples[2 * i] = static_cast<float>(0.5 * std::sin(2.0 * 3.14159265358979323846 * 1000.0 * t));
		audio.samples[(2 * i) + 1] = static_cast<float>(0.5 * std::sin(2.0 * 3.14159265358979323846 * 3000.0 * t));
	}
	const fs::path file = dir.path() / "stereo.wav";
	test::writeWav(file, audio);
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	const Json media =
		app.call("media.add", {{"path", file.u8string()}, {"sampleRate", 48000}, {"channels", 2}, {"length", 48000}})
			.at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const Json event =
		app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", 48000}})
			.at("event")
			.at("id");
	REQUIRE(app.waitUntil([&display, &event] { return showsObject(display, "audioEvents", event); }));
	display.select({event.get<uint64_t>()});
	app.shell().step(std::chrono::milliseconds(0));

	run(app, "audio.spectrumAnalyzer");
	const ui::WindowId window = audit(app, "spectrum-analyzer");
	REQUIRE(app.waitUntil([&] { return !app.ui().dom(window, ".sa-bar", 0).at("elements").empty(); }));
	const auto auditDialog = [&app, window]
	{
		const Json elements = app.ui().dom(window, "#spectrum-analyzer-dialog", 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements.dump());
		CHECK(test::translatedTree(elements[0]));
	};
	const Json graph = app.ui().dom(window, "#sa-graph", 0).at("elements");
	REQUIRE(graph.size() == 1);
	const Json box = graph[0].at("box");
	const int left = box.at("x").get<int>() + (box.at("width").get<int>() / 3);
	const int right = box.at("x").get<int>() + ((2 * box.at("width").get<int>()) / 3);
	const int middle = box.at("y").get<int>() + (box.at("height").get<int>() / 2);
	// The text of #sa-value, which the audit alone would pass if it were empty.
	const auto value = [&app, window]
	{
		const Json element = app.ui().dom(window, "#sa-value", 1).at("elements").at(0);
		std::string text = element.value("text", std::string());
		for (const Json& child : element.value("children", Json::array()))
			text += child.value("text", std::string());
		return text;
	};
	const auto channel = [&app, window]
	{ return app.ui().dom(window, "#sa-channel", 0).at("elements").at(0).at("value").get<std::string>(); };

	// The left channel's values under the mouse: channel, frequency, note and level.
	app.ui().move(window, {"", 0, ui::Point{left, middle}});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(value().empty());
	auditDialog();

	// Choose the right channel from #sa-channel: the channel name changes.
	click(app, window, "#sa-channel");
	app.ui().key(window, "Down");
	click(app, window, "#sa-channel");
	CHECK(channel() == "2");
	app.ui().move(window, {"", 0, ui::Point{right, middle}});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(value().empty());
	auditDialog();

	// All channels, with a reference right-clicked on another bar: the difference uses its own template.
	click(app, window, "#sa-channel");
	app.ui().key(window, "Down");
	click(app, window, "#sa-channel");
	CHECK(channel() == "0");
	app.ui().move(window, {"", 0, ui::Point{right, middle}});
	app.shell().step(std::chrono::milliseconds(0));
	const std::string plain = value();
	CHECK_FALSE(plain.empty());
	app.ui().click(window, {"", 0, ui::Point{left, middle}}, ui::MouseButton::Right, 1, {});
	app.ui().move(window, {"", 0, ui::Point{right, middle}});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.ui().dom(window, ".sa-bar.reference", 0).at("elements").size() == 1);
	CHECK(value().size() > plain.size());
	auditDialog();

	click(app, window, "#sa-close");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "spectrum-analyzer"); }));
}

TEST_CASE("the Export Video dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	run(app, "file.exportVideo");
	audit(app, "export-video");
}

// The OS's own file and folder dialogs that the UI opens take their titles and their filters' names from the string
// table (#52): those are UI text, not part of the files or the formats they name.
TEST_CASE("the file and folder dialogs take their titles and filter names from the string table", "[ui]")
{
	test::UiApp app({1280, 700}, true);
	app.appUi().showProject();
	// The text the table has for the exchange formats' messages, whose format name is an argument.
	const auto exchange = [&app](const char* id, const char* kind)
	{ return app.appUi().strings().text(id, {{"kind", kind}}); };

	// The project files' dialogs.
	run(app, "file.open");
	checkFileDialog(
		app, ui::pseudoLocalize("Open Project"), {ui::pseudoLocalize("DAWproject"), ui::pseudoLocalize("All files")});
	run(app, "file.saveAs");
	checkFileDialog(app, ui::pseudoLocalize("Save Project As"),
		{ui::pseudoLocalize("DAWproject"), ui::pseudoLocalize("All files")});
	run(app, "file.backup");
	checkFileDialog(app, ui::pseudoLocalize("Back up Project"), {});

	// The files that File > Import, Media > Import Medium and File > Export bring in and write out.
	run(app, "pool.import");
	checkFileDialog(
		app, ui::pseudoLocalize("Import Medium"), {ui::pseudoLocalize("Audio files"), ui::pseudoLocalize("All files")});
	run(app, "file.importAudio");
	checkFileDialog(app, ui::pseudoLocalize("Import Audio Files"),
		{ui::pseudoLocalize("Audio files"), ui::pseudoLocalize("All files")});
	run(app, "pool.extractAudio");
	checkFileDialog(app, ui::pseudoLocalize("Import Audio from Video File"),
		{ui::pseudoLocalize("Video files"), ui::pseudoLocalize("All files")});
	// File > Import > MIDI File asks first whether to create a new project; No asks for the file into the open one.
	run(app, "file.importMidi");
	REQUIRE(app.waitUntil([&app] { return shown(app, "import-midi"); }));
	click(app, shownDocument(app, "import-midi").first, "#import-midi-current");
	checkFileDialog(app, ui::pseudoLocalize("Import MIDI File"),
		{ui::pseudoLocalize("MIDI files"), ui::pseudoLocalize("All files")});
	run(app, "file.exportMidi");
	checkFileDialog(app, ui::pseudoLocalize("Export MIDI File"),
		{ui::pseudoLocalize("MIDI files"), ui::pseudoLocalize("All files")});
	run(app, "file.quickExport");
	checkFileDialog(app, ui::pseudoLocalize("Quick Audio Export"), {ui::pseudoLocalize("Wave files")});
	run(app, "file.importTracks");
	checkFileDialog(app, ui::pseudoLocalize("Import Tracks"),
		{ui::pseudoLocalize("DAWproject files"), ui::pseudoLocalize("All files")});
	const uint64_t track = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	selectTrack(app, track);
	run(app, "file.exportTracks");
	checkFileDialog(app, ui::pseudoLocalize("Export Selected Tracks"), {ui::pseudoLocalize("DAWproject files")});

	// The exchange formats, whose title names the format that the file is in.
	run(app, "file.importAaf");
	checkFileDialog(app, exchange("fileDialog.importExchangeFile", "AAF"),
		{exchange("fileDialog.exchangeFiles", "AAF"), ui::pseudoLocalize("All files")}, false);
	run(app, "file.importOmf");
	checkFileDialog(app, exchange("fileDialog.importExchangeFile", "OMF"),
		{exchange("fileDialog.exchangeFiles", "OMF"), ui::pseudoLocalize("All files")}, false);

	// The key commands, the MIDI devices' setup file and a drum map.
	run(app, "keyCommands.importFile");
	checkFileDialog(app, ui::pseudoLocalize("Import Key Commands"), {ui::pseudoLocalize("Key commands files")});
	run(app, "keyCommands.exportFile");
	checkFileDialog(app, ui::pseudoLocalize("Export Key Commands"), {ui::pseudoLocalize("Key commands files")});
	run(app, "keyCommands.exportAssignments");
	checkFileDialog(app, ui::pseudoLocalize("Export Key Command Assignments"), {ui::pseudoLocalize("HTML files")});
	run(app, "midiDevice.importSetup");
	checkFileDialog(app, ui::pseudoLocalize("Import Setup"),
		{ui::pseudoLocalize("MIDI device setups"), ui::pseudoLocalize("All files")});
	run(app, "midiDevice.exportSetup");
	checkFileDialog(app, ui::pseudoLocalize("Export Setup"), {ui::pseudoLocalize("MIDI device setups")});
	run(app, "drumMap.load");
	checkFileDialog(
		app, ui::pseudoLocalize("Load Drum Map"), {ui::pseudoLocalize("Drum maps"), ui::pseudoLocalize("All files")});

	// The folders that the export dialogs ask for.
	run(app, "file.exportMixdown");
	REQUIRE(app.waitUntil([&app] { return shown(app, "export-mixdown"); }));
	click(app, shownDocument(app, "export-mixdown").first, "#mixdown-browse-folder");
	checkFileDialog(app, ui::pseudoLocalize("Mixdown Folder"), {});
	run(app, "file.exportVideo");
	REQUIRE(app.waitUntil([&app] { return shown(app, "export-video"); }));
	click(app, shownDocument(app, "export-video").first, "#export-video-browse");
	checkFileDialog(app, ui::pseudoLocalize("Destination Folder"), {});
}
