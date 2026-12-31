// SPDX-License-Identifier: GPL-3.0-or-later
// The pool panel (#93, docs/features/pool.md) in the app's project window, driven with ui::Automation as MCP's UI
// tools drive it. The OS's file and folder dialogs are left out, since tests can't answer them; tests/pool_tests.cpp
// checks the engine's pool commands.
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/poolpanel.h"
#include "ui/pseudolocale.h"
#include "ui/stringtable.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	void click(test::UiApp& app, const std::string& selector, int index = 0)
	{
		app.ui().click(std::nullopt, {selector, index, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// The rows' values. The Trash folder is always the last of the pool's folders: left out while nothing is in it.
	std::vector<std::string> rows(test::UiApp& app)
	{
		std::vector<std::string> values;
		for (const Json& row : elements(app, "#pool listitem"))
			values.push_back(row.at("attributes").value("value", ""));
		if (!values.empty() && values.back() == "t0")
			values.pop_back();
		return values;
	}

	// Answers the question where removed clips go: ok removes them from the pool, trash moves them to the Trash.
	void answerRemove(test::UiApp& app, const std::string& result)
	{
		REQUIRE(app.waitUntil([&app] { return !elements(app, "#remove-clips-dialog").empty(); }));
		click(app, "#remove-clips-dialog button[result=" + result + "]");
		REQUIRE(app.waitUntil([&app] { return elements(app, "#remove-clips-dialog").empty(); }));
	}

	int rowIndex(test::UiApp& app, const std::string& value)
	{
		const std::vector<std::string> all = rows(app);
		const auto found = std::find(all.begin(), all.end(), value);
		REQUIRE(found != all.end());
		return static_cast<int>(found - all.begin());
	}

	std::string cell(test::UiApp& app, const std::string& value, const std::string& column)
	{
		const Json found = elements(app, "#pool listitem span." + column);
		return found.at(static_cast<size_t>(rowIndex(app, value))).value("text", "");
	}

	bool has(const Json& element, const std::string& name)
	{
		const Json names = element.value("classes", Json::array());
		return std::find(names.begin(), names.end(), name) != names.end();
	}

	std::string writeAudio(const std::filesystem::path& path, size_t frames)
	{
		test::writeWav(path, {std::vector<float>(frames, 0.25f), 1, 48000});
		return path.u8string();
	}

	uint64_t addClip(test::UiApp& app, const std::string& path)
	{
		const Json media = app.call("media.add", {{"path", path}}).at("media");
		return app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<uint64_t>();
	}

	// The panel's message line: what the last pool command did, or why it failed.
	std::string message(test::UiApp& app)
	{
		const Json found = elements(app, "#pool-message");
		return found.empty() ? std::string() : found.at(0).value("text", "");
	}

	uint64_t folderOf(test::UiApp& app, uint64_t clip)
	{
		const Json pool = app.call("pool.get");
		for (const Json& item : pool.at("clips"))
			if (item.at("id") == clip)
				return item.at("folder").get<uint64_t>();
		FAIL_CHECK("no clip " << clip);
		return 0;
	}

	// Whether the message line offers Stop: a job of a pool command runs.
	bool offersStop(test::UiApp& app)
	{
		const Json row = elements(app, ".pool-status");
		return !row.empty() && has(row.at(0), "running") && elements(app, "#pool-stop").at(0).at("visible") == true;
	}

	// A media file that isn't at path, as media.add takes it for a file that is still being recorded: one second of
	// mono at 48 kHz.
	void addMissing(test::UiApp& app, const std::filesystem::path& path)
	{
		app.call("media.add", {{"path", path.u8string()}, {"sampleRate", 48000.0}, {"channels", 1}, {"length", 48000}});
	}

	// How many options the first drop-down list that matches has.
	size_t options(test::UiApp& app, const std::string& selector)
	{
		return test::selectOptions(app, selector).size();
	}

	// Shows a subtree of the automation's DOM as a user sees it: menus are in the document while they are closed too.
	void reveal(Json& node)
	{
		if (!node.is_object())
			return;
		if (node.contains("visible"))
			node["visible"] = true;
		if (const auto children = node.find("children"); children != node.end())
			for (Json& child : *children)
				reveal(child);
	}

	// The element and everything below it come from the string table (#52): no plain English words and no unknown
	// ids, in visible text, tooltips and drop-down options, except what is marked data-i18n-user.
	void audit(test::UiApp& app, const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		Json shown = found.at(0);
		reveal(shown);
		INFO(selector << ": " << shown.dump());
		CHECK(test::translatedTree(shown));
	}

	void openPool(test::UiApp& app, size_t rowCount)
	{
		app.keys().run("window.pool", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app, rowCount] { return rows(app).size() == rowCount; }));
	}
}

TEST_CASE("the pool panel lists folders and clips, renames them and moves clips into folders", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 4800));
	const uint64_t snare = addClip(app, writeAudio(dir.path() / "snare.wav", 2400));
	// A file that isn't there, as media.add takes it for a file that is still being recorded.
	const Json absent = app.call("media.add",
		{{"path", (dir.path() / "gone.wav").u8string()}, {"sampleRate", 48000.0}, {"channels", 1}, {"length", 480}});
	const uint64_t gone =
		app.call("clip.add", {{"media", absent.at("media").at("id")}}).at("clip").at("id").get<uint64_t>();
	const uint64_t drums = app.call("poolFolder.add", {{"name", "Drums"}}).at("folder").at("id").get<uint64_t>();
	const Json track = app.call("track.add", {{"type", "audio"}}).at("track");
	app.call("audioEvent.add", {{"track", track.at("id")}, {"clip", kick}, {"position", 0}});
	const std::string k = "c" + std::to_string(kick);
	const std::string s = "c" + std::to_string(snare);
	const std::string g = "c" + std::to_string(gone);
	const std::string d = "f" + std::to_string(drums);

	// Media > Open Pool Window (Ctrl+P in the reference, manual p. 739) shows the panel.
	CHECK(elements(app, "#media-menu menuitem[command=\"window.pool\"]").size() == 1);
	const std::vector<std::string> keys = app.keys().keysFor("window.pool");
	CHECK(std::find_if(keys.begin(), keys.end(),
			  [](const std::string& key) { return key == "Ctrl+P" || key == "Cmd+P"; }) != keys.end());
	app.keys().run("window.pool", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 5; }));
	CHECK(elements(app, "#pool").at(0).at("visible") == true);

	// The Audio folder, its folders, then its clips by name; the columns of p. 741.
	CHECK(rows(app) == std::vector<std::string>{"f0", d, g, k, s});
	CHECK(cell(app, k, "used") == "1");
	CHECK(cell(app, s, "used").empty());
	CHECK(cell(app, g, "status") == "Missing");
	CHECK(cell(app, k, "status") == "External"); // the project has no folder yet
	CHECK(cell(app, k, "info") == "48 kHz, Mono, 0.100 s");
	CHECK(cell(app, k, "path") == (dir.path() / "kick.wav").u8string());
	CHECK(has(elements(app, "#pool listitem").at(2), "missing"));
	CHECK(has(elements(app, "#pool listitem").at(4), "unused"));
	CHECK(elements(app, "#pool-info .audio-files").at(0).at("text") == "Audio Files: 3");
	CHECK(elements(app, "#pool-info .missing-files").at(0).at("text") == "Missing: 1");

	// Typing a name renames the clip.
	click(app, "#pool listitem input", rowIndex(app, s) - 1); // the Audio folder has no field
	app.ui().key(std::nullopt, "End");
	app.ui().text(std::nullopt, " 2");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil(
		[&app, snare]
		{
			const Json pool = app.call("pool.get");
			for (const Json& clip : pool.at("clips"))
				if (clip.at("id") == snare)
					return clip.at("name") == "snare 2";
			return false;
		}));

	// A clip dragged onto a folder goes into it.
	app.ui().drag(std::nullopt, {"#pool listitem span.used", rowIndex(app, k), std::nullopt},
		{"#pool listitem span.used", rowIndex(app, d), std::nullopt});
	REQUIRE(app.waitUntil([&app, &k] { return rows(app).size() == 5 && rows(app)[2] == k; }));
	CHECK(rows(app)[1] == d);

	// New Folder adds a folder inside the selected one; Remove Unused Media removes the clips no event plays.
	click(app, "#pool listitem span.used", rowIndex(app, d));
	click(app, "#pool-new-folder");
	REQUIRE(app.waitUntil([&app] { return app.call("pool.get").at("folders").size() == 2; }));
	CHECK(app.call("pool.get").at("folders").at(1).at("parent") == drums);
	click(app, "#pool-remove-unused");
	answerRemove(app, "ok");
	REQUIRE(app.waitUntil([&app] { return app.call("pool.get").at("clips").size() == 1; }));
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 4; }));
	REQUIRE(app.waitUntil([&app] { return !message(app).empty(); }));
	CHECK(message(app) == "Removed 2 clips and 2 files from the pool.");
	CHECK(!has(elements(app, "#pool-message").at(0), "error"));

	// Undo from another client shows at once.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 6; }));
}

TEST_CASE("the pool panel auditions clips with the Audition button and Space local preview", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 48000));
	const uint64_t snare = addClip(app, writeAudio(dir.path() / "snare.wav", 96000));
	const uint64_t blip = addClip(app, writeAudio(dir.path() / "blip.wav", 4800));
	const uint64_t drums = app.call("poolFolder.add", {{"name", "Drums"}}).at("folder").at("id").get<uint64_t>();
	app.call("audio.setDevice", {{"blockSize", 256}});
	app.call("audio.start");
	openPool(app, 5);
	const std::string ck = "c" + std::to_string(kick);
	const std::string cs = "c" + std::to_string(snare);
	const std::string cb = "c" + std::to_string(blip);
	const std::string fd = "f" + std::to_string(drums);

	ui::EngineBinding binding{app.engine()};
	std::vector<Json> auditions;
	const ui::Subscription subscription =
		binding.on("audition.changed", [&auditions](const engine::Event& event) { auditions.push_back(event.data); });
	const auto checked = [&app] { return has(elements(app, "#pool-audition").at(0), "checked"); };
	const auto selectRow = [&app](const std::string& row)
	{ click(app, "#pool listitem span.used", rowIndex(app, row)); };
	const auto lastStart = [&app]
	{
		Json found;
		const Json log = app.call("engine.commandLog");
		for (const Json& each : log.at("commands"))
			if (each.at("command") == "audition.start")
				found = each.at("parameters");
		return found;
	};
	const auto plays = [&](uint64_t clip, size_t from)
	{
		return app.waitUntil(
			[&]
			{
				binding.update();
				for (size_t i = from; i < auditions.size(); ++i)
					if (auditions[i].at("mode") == "play" && auditions[i].at("clip") == clip)
						return true;
				return false;
			});
	};
	const auto stops = [&](size_t from)
	{
		return app.waitUntil(
			[&]
			{
				binding.update();
				for (size_t i = from; i < auditions.size(); ++i)
					if (auditions[i].at("mode") == "off")
						return true;
				return false;
			});
	};
	CHECK(!checked());
	// A folder has no audio to audition.
	selectRow(fd);
	click(app, "#pool-audition");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(auditions.empty());

	// The Audition button plays the selected clip from its start to its end with its fades; the button is checked
	// while it plays.
	selectRow(ck);
	click(app, "#pool-audition");
	REQUIRE(plays(kick, 0));
	REQUIRE(app.waitUntil([&] { return checked(); }));
	Json played = lastStart();
	CHECK(played.at("clip") == kick);
	CHECK(played.at("position") == 0);
	CHECK(played.at("end") == 48000);

	// Selecting another clip and clicking Audition plays that one; clicking it while it plays stops it.
	selectRow(cs);
	const size_t beforeSnare = auditions.size();
	click(app, "#pool-audition");
	REQUIRE(plays(snare, beforeSnare));
	CHECK(checked());
	CHECK(lastStart().at("clip") == snare);
	const size_t beforeStop = auditions.size();
	click(app, "#pool-audition");
	REQUIRE(stops(beforeStop));
	REQUIRE(app.waitUntil([&] { return !checked(); }));

	// A clip that plays to its end ends the audition by itself and unchecks the button.
	selectRow(cb);
	const size_t beforeEnd = auditions.size();
	click(app, "#pool-audition");
	REQUIRE(plays(blip, beforeEnd));
	REQUIRE(stops(beforeEnd + 1));
	REQUIRE(app.waitUntil([&] { return !checked(); }));

	// Space over the pool with a clip selected toggles the local preview while the preference is on, without
	// starting the transport.
	selectRow(ck);
	const size_t beforeSpace = auditions.size();
	app.ui().key(std::nullopt, "Space");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(plays(kick, beforeSpace));
	REQUIRE(app.waitUntil([&] { return checked(); }));
	CHECK(app.call("transport.get").at("playing") == false);
	const size_t beforeSpaceStop = auditions.size();
	app.ui().key(std::nullopt, "Space");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(stops(beforeSpaceStop));
	REQUIRE(app.waitUntil([&] { return !checked(); }));
	CHECK(app.call("transport.get").at("playing") == false);

	// With the preference off, Space over the pool toggles the transport again, with a clip selected or a folder.
	app.call("settings.set", {{"key", "transport.playbackToggleLocalPreview"}, {"value", false}});
	REQUIRE(app.waitUntil([&]
		{ return app.call("settings.get", {{"key", "transport.playbackToggleLocalPreview"}}).at("value") == false; }));
	const size_t beforeTransport = auditions.size();
	selectRow(ck);
	app.ui().key(std::nullopt, "Space");
	REQUIRE(app.waitUntil([&] { return app.call("transport.get").at("playing") == true; }));
	app.call("transport.stop");
	app.shell().step(std::chrono::milliseconds(0));
	binding.update();
	CHECK(auditions.size() == beforeTransport);
}

TEST_CASE("the pool panel shows why auditioning failed", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({640, 480});
	engine::Engine engine; // no audio device
	engine::Client client(engine);
	const Json media = client.call("media.add", {{"path", writeAudio(dir.path() / "kick.wav", 480)}}).value;
	const uint64_t clip =
		client.call("clip.add", {{"media", media.at("media").at("id")}}).value.at("clip").at("id").get<uint64_t>();
	ui::EngineBinding binding{engine};
	Rml::ElementDocument& document = app.show("other.rml");
	const ui::StringTable strings(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json");
	const ui::PoolPanel panel(
		binding, strings, *document.GetElementById("box"), [](const std::string&) {}, [] { return true; });
	REQUIRE(app.waitUntil(
		[&]
		{
			binding.update();
			const Rml::Element* view = document.GetElementById("pool");
			return view != nullptr && view->GetNumChildren() == 3;
		}));
	document.GetElementById("pool")->SetAttribute("value", "c" + std::to_string(clip));
	Rml::Dictionary parameters;
	parameters["button"] = 0;
	document.GetElementById("pool-audition")->DispatchEvent(Rml::EventId::Click, parameters);
	REQUIRE(app.waitUntil(
		[&]
		{
			binding.update();
			const Rml::Element* line = document.GetElementById("pool-message");
			return line != nullptr && line->GetInnerRML().rfind("Audition failed: ", 0) == 0;
		}));
	CHECK(document.GetElementById("pool-message")->IsClassSet("error"));
	CHECK(document.GetElementById("pool-message")->GetInnerRML().find("no audio device") != std::string::npos);
}

TEST_CASE("the pool panel's Used column follows the clips of drum pads", "[ui]")
{
	// Reset Pad changes only the drum track's channel, which the pool skipped (#1881); steps that change only levels,
	// such as a fader drag's, it still skips.
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 4800));
	const std::string k = "c" + std::to_string(kick);
	openPool(app, 2);
	const auto used = [&app, &k]
	{ return has(elements(app, "#pool listitem").at(static_cast<size_t>(rowIndex(app, k))), "unused"); };
	CHECK(used());

	const Json drums = app.call("drum.create");
	const Json track = drums.at("track").at("id");
	app.call("drum.loadPad", {{"track", track}, {"pad", 36}, {"clip", kick}});
	REQUIRE(app.waitUntil([&] { return cell(app, k, "used") == "1"; }));
	CHECK(!used());

	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil([&binding] { return binding.waiting("pool.get") == 0; }));
	size_t asked = 0;
	const ui::Subscription counted = binding.onResult("pool.get", [&asked](const engine::Result&) { ++asked; });
	app.call("channel.set", {{"channel", drums.at("channel").at("id")}, {"volume", -6.0}});
	app.call("channel.set", {{"channel", drums.at("channel").at("id")}, {"volume", -7.0}});
	// Once the display took the second step's channel, the pool heard both steps.
	REQUIRE(app.waitUntil(
		[&]
		{
			for (const Json& channel : display.project().at("channels"))
				if (channel.at("id") == drums.at("channel").at("id"))
					return channel.at("volume") == -7.0;
			return false;
		}));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(binding.waiting("pool.get") == 0);
	CHECK(asked == 0);

	app.call("drum.resetPad", {{"track", track}, {"pad", 36}});
	REQUIRE(app.waitUntil([&] { return cell(app, k, "used").empty(); }));
	CHECK(used());
}

TEST_CASE("the pool panel's Key column shows and sets the root key of a clip's audio events", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const uint64_t loop = addClip(app, writeAudio(dir.path() / "loop.wav", 4800));
	const Json track = app.call("track.add", {{"type", "audio"}}).at("track");
	const uint64_t event = app.call("audioEvent.add", {{"track", track.at("id")}, {"clip", loop}, {"position", 0}})
							   .at("event")
							   .at("id")
							   .get<uint64_t>();
	const auto eventKey = [&app, event]
	{
		const Json project = app.call("project.get");
		for (const Json& each : project.at("audioEvents"))
			if (each.at("id") == event)
				return each.at("rootKey").get<std::string>();
		return std::string("no event");
	};
	// The View/Attributes menu's Root Key switches the column on (see the test below).
	app.call("settings.set", {{"key", "ui.poolColumns"}, {"value", {{"key", true}}}});
	openPool(app, 2);
	// The Key column (reference manual p. 417): no key yet; the next one after none is C.
	const std::string key = "#pool listitem select[field=rootKey]";
	REQUIRE(elements(app, key).size() == 1); // the Audio folder has none
	CHECK(elements(app, key).at(0).at("value") == "");
	// A row's list holds only the key it shows until it is used (#1644).
	CHECK(options(app, key) == 1);
	click(app, key);
	CHECK(options(app, key) == 13);
	app.ui().key(std::nullopt, "Down");
	click(app, key);
	REQUIRE(app.waitUntil([&] { return eventKey() == "C"; }));
	// A key set on the info line, or from another client, shows.
	app.call("audioEvent.set", {{"event", event}, {"rootKey", "G"}});
	CHECK(app.waitUntil([&] { return elements(app, key).at(0).at("value") == "G"; }));
	// Events of the clip in different keys show empty, a state of their own, and "-" clears them (#1644).
	const uint64_t second = app.call("audioEvent.add", {{"track", track.at("id")}, {"clip", loop}, {"position", 9600}})
								.at("event")
								.at("id")
								.get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return elements(app, key).at(0).at("value") == "*"; }));
	click(app, key);
	app.ui().key(std::nullopt, "Down");
	click(app, key);
	REQUIRE(app.waitUntil(
		[&] { return eventKey().empty() && elements(app, key).at(0).at("value").get<std::string>().empty(); }));
	// A clip that no audio event plays has nowhere to keep a key: its list is disabled (#1644).
	app.call("audioEvent.remove", {{"event", event}});
	app.call("audioEvent.remove", {{"event", second}});
	REQUIRE(app.waitUntil([&] { return elements(app, key).at(0).at("attributes").contains("disabled"); }));
}

TEST_CASE("the pool panel's View/Attributes menu switches its columns, the Key column off at first", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	addClip(app, writeAudio(dir.path() / "loop.wav", 4800));
	openPool(app, 2);
	const auto visible = [&app](const std::string& selector)
	{
		const Json found = elements(app, selector);
		return !found.empty() && found.at(0).at("visible") == true;
	};
	const auto checked = [&app](const std::string& column)
	{ return has(elements(app, "#pool-attributes-menu menuitem[pool-column=" + column + "]").at(0), "checked"); };
	const auto setting = [&app] { return app.call("settings.get", {{"key", "ui.poolColumns"}}).at("value"); };

	// As in the reference (manual p. 417), the Key column shows once the menu's Root Key turns it on.
	CHECK(!visible(".pool-header span.key"));
	CHECK(!visible("#pool listitem span.key"));
	CHECK(visible(".pool-header span.used"));
	CHECK(visible("#pool listitem span.path"));
	CHECK(!checked("key"));
	CHECK(checked("used"));
	click(app, "#pool-attributes");
	REQUIRE(visible("#pool-attributes-menu"));
	click(app, "#pool-attributes-menu menuitem[pool-column=key]");
	REQUIRE(app.waitUntil([&] { return setting().value("key", false); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(visible(".pool-header span.key"));
	CHECK(visible("#pool listitem select[field=rootKey]"));
	CHECK(checked("key"));

	// The other columns go the same way, and the setting's changes from another client show at once.
	click(app, "#pool-attributes");
	click(app, "#pool-attributes-menu menuitem[pool-column=path]");
	REQUIRE(app.waitUntil([&] { return !setting().value("path", true); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!visible(".pool-header span.path"));
	CHECK(!visible("#pool listitem span.path"));
	CHECK(visible(".pool-header span.key"));
	app.call("settings.set", {{"key", "ui.poolColumns"}, {"value", {{"used", false}}}});
	REQUIRE(app.waitUntil([&] { return !visible(".pool-header span.used"); }));
	CHECK(!checked("used"));
	CHECK(!visible(".pool-header span.key")); // left out: its default
	CHECK(!checked("key"));
	CHECK(visible(".pool-header span.path"));
	CHECK(checked("path"));
}

TEST_CASE("the pool panel's Import puts files into the pool through the Import Options dialog", "[ui]")
{
	const test::TempDir dir;
	const std::string a = writeAudio(dir.path() / "a.wav", 480);
	const std::string b = writeAudio(dir.path() / "b.wav", 480);
	test::UiApp app({1200, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	CHECK(app.keys().canRun("pool.import", app.main(), nullptr));
	CHECK(elements(app, "#media-menu menuitem[command=\"pool.import\"]").size() == 1);

	display.importFiles({a, b}, std::nullopt, std::nullopt, true); // what Import Medium's file dialog returns
	REQUIRE(app.waitUntil([&app] { return elements(app, "#import-options-dialog").size() == 1; }));
	CHECK(elements(app, "#import-one-track").at(0).value("attributes", Json::object()).contains("disabled"));
	click(app, "#import-options-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("clips").size() == 2; }));
	CHECK(app.call("project.get").at("tracks").empty());
	CHECK(app.call("project.get").at("audioEvents").empty());
}

TEST_CASE(
	"the pool panel moves only clips dragged onto a folder, keeps names typed away and sorts names in any case", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 480));
	const uint64_t bass = addClip(app, writeAudio(dir.path() / "b.wav", 480));
	const uint64_t alpha = addClip(app, writeAudio(dir.path() / "a.wav", 480));
	app.call("clip.set", {{"clip", bass}, {"name", "Bass"}});
	app.call("clip.set", {{"clip", alpha}, {"name", "alpha"}});
	const uint64_t drums = app.call("poolFolder.add", {{"name", "Drums"}}).at("folder").at("id").get<uint64_t>();
	const std::string k = "c" + std::to_string(kick);
	const std::string d = "f" + std::to_string(drums);
	openPool(app, 5);

	// Names sort as the user reads them, whatever their letter case.
	CHECK(rows(app) == std::vector<std::string>{"f0", d, "c" + std::to_string(alpha), "c" + std::to_string(bass), k});

	// A clip pressed on and let go outside the panel isn't dragged: neither a click into a folder's name nor a drag
	// from outside onto the folder moves it.
	const ui::Target kickRow{"#pool listitem span.used", rowIndex(app, k), std::nullopt};
	const ui::Target outside{"#event-display", 0, std::nullopt};
	app.ui().drag(std::nullopt, kickRow, outside);
	click(app, "#pool listitem input", rowIndex(app, d) - 1); // the Audio folder has no field
	CHECK(folderOf(app, kick) == 0);
	app.ui().drag(std::nullopt, kickRow, outside);
	app.ui().drag(std::nullopt, outside, {"#pool listitem span.used", rowIndex(app, d), std::nullopt});
	CHECK(folderOf(app, kick) == 0);

	// A name typed away keeps the old one.
	click(app, "#pool listitem input", rowIndex(app, d) - 1);
	app.ui().key(std::nullopt, "End");
	for (int i = 0; i < 5; ++i)
		app.ui().key(std::nullopt, "Backspace");
	app.ui().key(std::nullopt, "Enter");
	CHECK(elements(app, "#pool listitem input").at(static_cast<size_t>(rowIndex(app, d) - 1)).value("value", "") ==
		"Drums");
	CHECK(app.call("pool.get").at("folders").at(0).at("name") == "Drums");

	// While another tab shows, the panel doesn't read the pool; once it shows again, it does.
	app.appUi().docking().showTab("mixer");
	addClip(app, writeAudio(dir.path() / "late.wav", 480));
	CHECK_FALSE(app.waitUntil([&app] { return rows(app).size() == 6; }, std::chrono::milliseconds(300)));
	openPool(app, 6);
}

TEST_CASE("window.pool and the pool commands bring its window to the front when it is in one of its own", "[ui]")
{
	std::vector<ui::WindowId> raised;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	ui::Docking& docking = app.appUi().docking();
	docking.setFloating("pool", true);
	const ui::Window* window = docking.windowOf("pool");
	REQUIRE(window != nullptr);
	const ui::WindowId panel = window->id();
	app.shell().onRaise([&raised](ui::WindowId id) { raised.push_back(id); });

	app.keys().run("window.pool", Json::object(), app.main(), nullptr);
	CHECK(raised == std::vector<ui::WindowId>{panel});

	// The pool's commands report their results in it, also from the Media menu, and its window comes to the front.
	const auto viaMenu = [&](const std::string& command)
	{
		raised.clear();
		click(app, "#menu-bar button[menu=media-menu]");
		click(app, "#media-menu menuitem[command=\"" + command + "\"]");
		REQUIRE(app.waitUntil([&] { return !raised.empty(); }));
		CHECK(std::all_of(raised.begin(), raised.end(), [&](ui::WindowId id) { return id == panel; }));
	};
	viaMenu("pool.removeUnusedMedia");
	viaMenu("media.removeMissing");
	viaMenu("media.conform");
}

TEST_CASE("the pool panel shows why Conform Files from the Media menu failed", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	test::writeWav(dir.path() / "slow.wav", {std::vector<float>(441, 0.25f), 1, 44100});
	addClip(app, (dir.path() / "slow.wav").u8string());

	// The project was never saved, so there is no media folder to conform into; the pool opens to say so.
	click(app, "#menu-bar button[menu=media-menu]");
	click(app, "#media-menu menuitem[command=\"media.conform\"]");
	REQUIRE(app.waitUntil([&app] { return !message(app).empty(); }));
	CHECK(message(app).find("Conform Files failed: save the project first") == 0);
	CHECK(has(elements(app, "#pool-message").at(0), "error"));
	CHECK(app.waitUntil([&app] { return elements(app, "#pool").at(0).at("visible") == true; }));
}

TEST_CASE("the pool panel shows what the Conform Files job did once it is done", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	std::filesystem::create_directories(dir.path() / "project");
	app.call(
		"project.save", {{"path", (dir.path() / "project" / "Song.dawproject").u8string()}, {"embedMedia", false}});
	test::writeWav(dir.path() / "slow.wav", {std::vector<float>(44100, 0.25f), 1, 44100});
	const uint64_t slow = addClip(app, (dir.path() / "slow.wav").u8string());

	// Conform Files starts a job; the message line follows it to its result.
	click(app, "#menu-bar button[menu=media-menu]");
	click(app, "#media-menu menuitem[command=\"media.conform\"]");
	REQUIRE(app.waitUntil(
		[&app] { return message(app) == "Conformed 1 file to the project's sample rate."; }, std::chrono::seconds(30)));
	CHECK(!has(elements(app, "#pool-message").at(0), "error"));
	CHECK(app.call("pool.get").at("clips").at(0).at("id") == slow);
	CHECK(app.call("pool.get").at("clips").at(0).at("sampleRate") == 48000.0);
}

TEST_CASE(
	"Prepare Archive from the Media menu copies the media into the project folder and says so in the pool", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	addClip(app, writeAudio(dir.path() / "library" / "take.wav", 480));
	addMissing(app, dir.path() / "library" / "gone.wav");

	// Unsaved, the project has no folder to copy into.
	const auto prepareArchive = [&app]
	{
		click(app, "#menu-bar button[menu=media-menu]");
		click(app, "#media-menu menuitem[command=\"pool.prepareArchive\"]");
	};
	prepareArchive();
	REQUIRE(app.waitUntil([&app] { return !message(app).empty(); }));
	CHECK(message(app).find("Prepare Archive failed: save the project first") == 0);

	// Saved, it asks before it copies files from outside the project folder (reference manual p. 135), counting only
	// those that are there and saying how many are missing (#1001), and Cancel copies nothing.
	std::filesystem::create_directories(dir.path() / "project");
	app.call(
		"project.save", {{"path", (dir.path() / "project" / "Song.dawproject").u8string()}, {"embedMedia", false}});
	const std::string before = message(app);
	prepareArchive();
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#prepare-archive-dialog").empty(); }));
	CHECK(elements(app, "#prepare-archive-message").at(0).value("text", "") ==
		"1 file of the project is outside the project folder. 1 more is missing and can't be copied. Copy it into its "
		"Audio folder?");
	click(app, "#prepare-archive-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#prepare-archive-dialog").empty(); }));
	CHECK(message(app) == before);
	CHECK(!std::filesystem::exists(dir.path() / "project" / "Audio"));

	// Proceed copies them.
	prepareArchive();
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#prepare-archive-dialog").empty(); }));
	click(app, "#prepare-archive-dialog button.primary");
	REQUIRE(app.waitUntil([&app]
		{ return message(app) == "Copied 1 file into the project folder; 1 missing file wasn't copied."; },
		std::chrono::seconds(30)));
	CHECK(std::filesystem::exists(dir.path() / "project" / "Audio" / "take.wav"));

	// With only missing files from outside, which it can't copy, it asks nothing.
	prepareArchive();
	REQUIRE(app.waitUntil(
		[&app] { return message(app) == "Copied 0 files into the project folder; 1 missing file wasn't copied."; }));
	CHECK(elements(app, "#prepare-archive-dialog").empty());

	// Nor without files from outside.
	app.call("media.removeMissing");
	prepareArchive();
	REQUIRE(app.waitUntil([&app] { return message(app) == "Copied 0 files into the project folder."; }));
	CHECK(elements(app, "#prepare-archive-dialog").empty());
}

TEST_CASE("Clean Up Media Folders from the Media menu lists the unused files and removes them after asking", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const auto cleanUp = [&app]
	{
		click(app, "#menu-bar button[menu=media-menu]");
		click(app, "#media-menu menuitem[command=\"pool.cleanup\"]");
	};
	// Unsaved, the project has no media folder and nothing to remove.
	cleanUp();
	REQUIRE(app.waitUntil([&app] { return message(app) == "No files in the media folders are unused."; }));
	CHECK(elements(app, "#cleanup-dialog").empty());

	// A numbered file that a load left in the project's media folder (#1827), which nothing uses.
	std::filesystem::create_directories(dir.path() / "project");
	app.call(
		"project.save", {{"path", (dir.path() / "project" / "Song.dawproject").u8string()}, {"embedMedia", false}});
	const std::filesystem::path unused = dir.path() / "project" / "Song media" / "2-kick.wav";
	writeAudio(unused, 480);

	// It asks first, as removing files can't be undone, with each file and its size; Cancel keeps them.
	cleanUp();
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#cleanup-dialog").empty(); }));
	CHECK(elements(app, "#cleanup-message").at(0).value("text", "") ==
		"1 file in the media folders, 0.00 MB, isn't used by the project, its undo history or a template. Remove it "
		"from the disk? This can't be undone.");
	const Json files = elements(app, "#cleanup-files .path");
	REQUIRE(files.size() == 1);
	CHECK(std::filesystem::equivalent(std::filesystem::u8path(files.at(0).value("text", "")), unused));
	CHECK(elements(app, "#cleanup-files .size").at(0).value("text", "") == "0.00 MB");
	click(app, "#cleanup-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#cleanup-dialog").empty(); }));
	CHECK(std::filesystem::exists(unused));

	// Remove removes them and says so in the pool.
	cleanUp();
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#cleanup-dialog").empty(); }));
	click(app, "#cleanup-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return message(app) == "Removed 1 file, 0.00 MB, from the disk."; }));
	CHECK(!has(elements(app, "#pool-message").at(0), "error"));
	CHECK(!std::filesystem::exists(unused));
}

TEST_CASE("Clean Up Media Folders says why the engine refused to list the unused files", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const std::filesystem::path file = dir.path() / "Song.dawproject";
	app.call("project.save", {{"path", file.u8string()}, {"embedMedia", false}});
	// A project file it can't read may refer to any file, so the engine removes none.
	{
		std::ofstream broken(file, std::ios::binary | std::ios::trunc);
		broken << "not a project";
	}
	click(app, "#menu-bar button[menu=media-menu]");
	click(app, "#media-menu menuitem[command=\"pool.cleanup\"]");
	REQUIRE(app.waitUntil([&app] { return message(app).rfind("Clean Up Media Folders failed: ", 0) == 0; }));
	CHECK(message(app).find("can't tell which files") != std::string::npos);
	CHECK(has(elements(app, "#pool-message").at(0), "error"));
	CHECK(elements(app, "#cleanup-dialog").empty());
}

TEST_CASE("the pool panel says which files Clean Up Media Folders couldn't remove", "[ui]")
{
	test::UiApp app({640, 480});
	ui::EngineBinding binding{app.engine()};
	Rml::ElementDocument& document = app.show("other.rml");
	const ui::StringTable strings(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json");
	ui::PoolPanel panel(
		binding, strings, *document.GetElementById("box"), [](const std::string&) {}, [] { return true; });
	panel.report("media.cleanup",
		{0,
			{{"files", Json::array({"a.wav", "b.wav"})}, {"sizes", Json::array({1048576, 524288})}, {"size", 1572864},
				{"failed", Json::array({"c.wav"})}},
			{}});
	CHECK(document.GetElementById("pool-message")->GetInnerRML() ==
		"Removed 2 files, 1.50 MB, from the disk; couldn't remove c.wav.");
	CHECK(document.GetElementById("pool-message")->IsClassSet("error"));
}

TEST_CASE(
	"the pool panel says which media and tracks Prepare Archive left alone because they changed meanwhile", "[ui]")
{
	test::UiApp app({640, 480});
	ui::EngineBinding binding{app.engine()};
	Rml::ElementDocument& document = app.show("other.rml");
	const ui::StringTable strings(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json");
	ui::PoolPanel panel(
		binding, strings, *document.GetElementById("box"), [](const std::string&) {}, [] { return true; });
	panel.report("media.prepareArchive",
		{0,
			{{"copied", Json::array({1})}, {"missing", Json::array()}, {"changed", Json::array({2, 3})},
				{"changedTracks", Json::array()}},
			{}});
	CHECK(document.GetElementById("pool-message")->GetInnerRML() ==
		"Copied 1 file into the project folder; 2 files changed meanwhile and were left as they are.");
	// Tracks whose freeze file or picture changed meanwhile keep it.
	panel.report("media.prepareArchive",
		{0,
			{{"copied", Json::array()}, {"missing", Json::array()}, {"changed", Json::array({2})},
				{"changedTracks", Json::array({4})}},
			{}});
	CHECK(document.GetElementById("pool-message")->GetInnerRML() ==
		"Copied 0 files into the project folder; 1 file changed meanwhile and was left as it is; 1 track "
		"changed meanwhile and was left as it is.");
}

TEST_CASE("the pool panel shows the Conform Files job's progress and that it was cancelled", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	std::filesystem::create_directories(dir.path() / "project");
	app.call(
		"project.save", {{"path", (dir.path() / "project" / "Song.dawproject").u8string()}, {"embedMedia", false}});
	// A minute of stereo at 44.1 kHz into a 192 kHz project keeps even a Release build converting for a while.
	app.call("project.set", {{"sampleRate", 192000.0}});
	const std::filesystem::path slow = dir.path() / "slow.wav";
	test::writeWav(slow, {std::vector<float>(size_t{44100} * 60 * 2, 0.25f), 2, 44100});
	addClip(app, slow.u8string());
	openPool(app, 2);
	const Json listTop = elements(app, "#pool").at(0).at("box").at("y");

	// While it converts, the message line says how far it got and with which file.
	click(app, "#menu-bar button[menu=media-menu]");
	click(app, "#media-menu menuitem[command=\"media.conform\"]");
	REQUIRE(app.waitUntil(
		[&app]
		{
			const std::string text = message(app);
			return text.rfind("Conform Files: ", 0) == 0 && text.find(" %, slow.wav") != std::string::npos;
		},
		std::chrono::seconds(30)));
	const Json jobs = app.call("job.list").at("jobs");
	REQUIRE(jobs.size() == 1);
	CHECK(jobs.at(0).at("kind") == "media.conform");

	// Meanwhile the line offers Stop (reference manual p. 751), which cancels it; cancelled, it says so, doesn't offer
	// Stop any more and leaves the media file as it was.
	REQUIRE(offersStop(app));
	CHECK(elements(app, "#pool").at(0).at("box").at("y") == listTop); // the list doesn't move for Stop
	click(app, "#pool-stop");
	REQUIRE(app.waitUntil([&app] { return message(app) == "Conform Files was cancelled."; }, std::chrono::seconds(30)));
	CHECK(!has(elements(app, "#pool-message").at(0), "error"));
	CHECK(!offersStop(app));
	CHECK(elements(app, "#pool-stop").at(0).at("visible") == false);
	const Json media = app.call("project.get").at("media").at(0);
	CHECK(media.at("path") == slow.u8string());
	CHECK(media.at("sampleRate") == 44100.0);
}

TEST_CASE("the pool panel shows why a job failed", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1024, 600});
	app.appUi().showProject();
	std::filesystem::create_directories(dir.path() / "project");
	app.call(
		"project.save", {{"path", (dir.path() / "project" / "Song.dawproject").u8string()}, {"embedMedia", false}});

	// A job that fails says why: the media folder can't be made where a file is.
	std::ofstream(dir.path() / "project" / "Audio").put('x');
	test::writeWav(dir.path() / "slow.wav", {std::vector<float>(4410, 0.25f), 1, 44100});
	addClip(app, (dir.path() / "slow.wav").u8string());
	click(app, "#menu-bar button[menu=media-menu]");
	click(app, "#media-menu menuitem[command=\"media.conform\"]");
	REQUIRE(app.waitUntil(
		[&app] { return message(app).rfind("Conform Files failed: ", 0) == 0; }, std::chrono::seconds(30)));
	CHECK(has(elements(app, "#pool-message").at(0), "error"));
	CHECK(!offersStop(app));
}

TEST_CASE("the pool panel asks how a job ended that ended before its command's result came", "[ui]")
{
	// A panel of its own, with a binding of its own, so that the test decides when the result comes.
	const test::TempDir dir;
	test::UiApp app({640, 480});
	ui::EngineBinding binding{app.engine()};
	Rml::ElementDocument& document = app.show("other.rml");
	const ui::StringTable strings(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json");
	ui::PoolPanel panel(
		binding, strings, *document.GetElementById("box"), [](const std::string&) {}, [] { return true; });
	const auto line = [&document] { return document.GetElementById("pool-message")->GetInnerRML(); };
	const auto running = [&document]
	{ return document.GetElementById("pool-stop")->GetParentNode()->IsClassSet("running"); };
	std::filesystem::create_directories(dir.path() / "project");
	app.call(
		"project.save", {{"path", (dir.path() / "project" / "Song.dawproject").u8string()}, {"embedMedia", false}});
	addClip(app, writeAudio(dir.path() / "library" / "take.wav", 480));

	// The job ends, and its job.finished goes by, before the panel hears that media.prepareArchive started it.
	bool finished = false;
	const ui::Subscription heard = binding.on("job.finished", [&finished](const engine::Event&) { finished = true; });
	const Json job = app.call("media.prepareArchive").at("job");
	REQUIRE(app.waitUntil(
		[&binding, &finished]
		{
			binding.update();
			return finished;
		}));
	CHECK(app.call("job.get", {{"job", job.at("id")}}).at("job").at("state") == "done");
	panel.report("media.prepareArchive", {0, {{"job", job}}, {}});
	CHECK(line() == "Prepare Archive...");
	CHECK(running());
	REQUIRE(app.waitUntil(
		[&binding, &line]
		{
			binding.update();
			return line() == "Copied 1 file into the project folder.";
		}));
	CHECK(!running());
}

TEST_CASE("Delete in the pool removes the selected clips and folders, never the project's selected events", "[ui]")
{
	// #2885, reference manual p. 746.
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 4800));
	const uint64_t snare = addClip(app, writeAudio(dir.path() / "snare.wav", 4800));
	const uint64_t hat = addClip(app, writeAudio(dir.path() / "hat.wav", 4800));
	const uint64_t drums = app.call("poolFolder.add", {{"name", "Drums"}}).at("folder").at("id").get<uint64_t>();
	const Json track = app.call("track.add", {{"type", "audio"}}).at("track").at("id");
	const uint64_t event = app.call("audioEvent.add", {{"track", track}, {"clip", kick}, {"position", 0}})
							   .at("event")
							   .at("id")
							   .get<uint64_t>();
	openPool(app, 5);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 1; }));
	display.select({event});
	app.shell().step(std::chrono::milliseconds(0));
	const std::string s = "c" + std::to_string(snare);
	const std::string h = "c" + std::to_string(hat);
	const std::string d = "f" + std::to_string(drums);
	const auto select = [&app](const std::string& row, const std::vector<std::string>& modifiers)
	{
		app.ui().click(std::nullopt, {"#pool listitem span.used", rowIndex(app, row), std::nullopt},
			ui::MouseButton::Left, 1, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto events = [&app] { return app.call("project.get").at("audioEvents").size(); };
	const auto pressed = [&app](const char* key)
	{
		app.ui().key(std::nullopt, key);
		app.shell().step(std::chrono::milliseconds(0));
	};

	// Unused clips go with their files, in one undo step; the event selected in the project stays.
	select(s, {});
	select(h, {"ctrl"});
	pressed("Delete");
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#remove-clips-dialog").empty(); }));
	CHECK(elements(app, "#remove-clips-message").at(0).value("text", "").rfind("Remove 2 clips from the pool", 0) == 0);
	answerRemove(app, "ok");
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 3; }));
	CHECK(app.waitUntil([&app] { return message(app) == "Removed 2 clips and 2 files from the pool."; }));
	CHECK(events() == 1);
	CHECK(display.selection() == std::vector<uint64_t>{event});
	// With nothing selected there any more, the key still leaves the project's events alone, as does the menu item.
	const size_t steps = app.call("history.get").at("steps").size();
	pressed("Delete");
	pressed("Backspace");
	click(app, "#menu-bar button[menu=edit-menu]");
	const std::string item = "#edit-menu menuitem[command=\"edit.delete\"]";
	REQUIRE(elements(app, item).size() == 1);
	CHECK(elements(app, item).at(0).at("attributes").contains("disabled"));
	click(app, item);
	CHECK(app.call("history.get").at("steps").size() == steps);
	CHECK(events() == 1);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(message(app) == "Removed 2 clips and 2 files from the pool.");
	CHECK(!has(elements(app, "#pool-message").at(0), "error"));
	app.ui().key(std::nullopt, "Escape");
	app.call("history.undo");
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 5; }));

	// Backspace removes a folder, and Edit > Delete a clip.
	select(d, {});
	pressed("Backspace");
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 4; }));
	CHECK(app.call("pool.get").at("folders").empty());
	select(h, {});
	click(app, "#menu-bar button[menu=edit-menu]");
	click(app, "#edit-menu menuitem[command=\"edit.delete\"]");
	answerRemove(app, "ok");
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 3; }));
	CHECK(events() == 1);

	// The Audio folder can't be removed (p. 740), and Delete in a name edits the name.
	select("f0", {});
	pressed("Delete");
	click(app, "#pool listitem input", rowIndex(app, s) - 1);
	pressed("Home");
	pressed("Delete");
	pressed("End");
	pressed("Delete");
	pressed("Enter");
	REQUIRE(app.waitUntil(
		[&app, snare]
		{
			const Json pool = app.call("pool.get");
			for (const Json& clip : pool.at("clips"))
				if (clip.at("id") == snare)
					return clip.at("name") == "nare";
			return false;
		}));
	CHECK(events() == 1);
}

TEST_CASE("Delete in the pool asks before it removes a used clip with its events", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 4800));
	const uint64_t snare = addClip(app, writeAudio(dir.path() / "snare.wav", 4800));
	const Json track = app.call("track.add", {{"type", "audio"}}).at("track").at("id");
	app.call("audioEvent.add", {{"track", track}, {"clip", kick}, {"position", 0}});
	app.call("audioEvent.add", {{"track", track}, {"clip", kick}, {"position", 48000}});
	const std::string k = "c" + std::to_string(kick);
	const std::string s = "c" + std::to_string(snare);
	openPool(app, 3);
	REQUIRE(app.waitUntil([&] { return cell(app, k, "used") == "2"; }));
	const Json before = app.call("project.get");
	const auto asked = [&app] { return !elements(app, "#remove-clips-dialog").empty(); };
	const auto ask = [&]
	{
		click(app, "#pool listitem span.used", rowIndex(app, k));
		app.ui().click(std::nullopt, {"#pool listitem span.used", rowIndex(app, s), std::nullopt},
			ui::MouseButton::Left, 1, {"ctrl"});
		app.ui().key(std::nullopt, "Delete");
		REQUIRE(app.waitUntil(asked));
	};

	ask();
	CHECK(elements(app, "#remove-clips-message").at(0).value("text", "") ==
		"2 events in the project use the selected clips and go with them. Clips removed from the pool keep their files "
		"on the disk; Empty Trash deletes the files of those in the Trash.");
	click(app, "#remove-clips-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return !asked(); }));
	CHECK(app.call("project.get") == before);

	// Remove removes both clips and the events, and one undo brings everything back.
	ask();
	click(app, "#remove-clips-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 1; }));
	CHECK(app.waitUntil(
		[&app] { return message(app) == "Removed 2 clips and 2 files from the pool and 2 events from the project."; }));
	CHECK(app.call("project.get").at("audioEvents").empty());
	app.call("history.undo");
	CHECK(app.call("project.get") == before);
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 3; }));

	// Another project opened meanwhile closes the question, which was about the old one's clips, and its clips with
	// the same ids aren't selected (#2960).
	const std::string path = (dir.path() / "song.dawproject").u8string();
	app.call("project.save", {{"path", path}, {"embedMedia", false}});
	ask();
	app.call("project.load", {{"path", path}});
	REQUIRE(app.waitUntil([&] { return !asked(); }));
	app.ui().key(std::nullopt, "Delete");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!asked());
	CHECK(app.call("project.get").at("clips").size() == 2);

	// A clip that a sampler track plays is refused, with the reason in the message line, also when a clip that only
	// events play is selected with it.
	app.call("sampler.create", {{"clip", snare}, {"name", "Keys"}});
	REQUIRE(app.waitUntil([&] { return cell(app, s, "used") == "1"; }));
	click(app, "#pool listitem span.used", rowIndex(app, k));
	app.ui().click(
		std::nullopt, {"#pool listitem span.used", rowIndex(app, s), std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.ui().key(std::nullopt, "Delete");
	REQUIRE(app.waitUntil([&app] { return has(elements(app, "#pool-message").at(0), "error"); }));
	CHECK(message(app) == "Delete failed: clip \"snare\" is played by sampler track \"Keys\"");
	CHECK(!asked());
	CHECK(app.call("project.get").at("clips").size() == 2);
}

TEST_CASE("Delete in the pool removes the clip still selected after Remove Unused Media removed another", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 4800));
	const uint64_t snare = addClip(app, writeAudio(dir.path() / "snare.wav", 4800));
	const Json track = app.call("track.add", {{"type", "audio"}}).at("track").at("id");
	app.call("audioEvent.add", {{"track", track}, {"clip", kick}, {"position", 0}});
	openPool(app, 3);
	const std::string k = "c" + std::to_string(kick);
	REQUIRE(app.waitUntil([&] { return cell(app, k, "used") == "1"; }));
	click(app, "#pool listitem span.used", rowIndex(app, k));
	app.ui().click(std::nullopt, {"#pool listitem span.used", rowIndex(app, "c" + std::to_string(snare)), std::nullopt},
		ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#pool-remove-unused");
	answerRemove(app, "ok");
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 2; }));

	app.ui().key(std::nullopt, "Delete");
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#remove-clips-dialog").empty(); }));
	click(app, "#remove-clips-dialog button.primary");
	CHECK(app.waitUntil(
		[&app] { return message(app) == "Removed 1 clip and 1 file from the pool and 1 event from the project."; }));
	CHECK(app.call("pool.get").at("clips").empty());
}

TEST_CASE("Delete with the focus on the pool's tab removes its selected clip, not the project's event", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 4800));
	const uint64_t snare = addClip(app, writeAudio(dir.path() / "snare.wav", 4800));
	const Json track = app.call("track.add", {{"type", "audio"}}).at("track").at("id");
	const uint64_t event = app.call("audioEvent.add", {{"track", track}, {"clip", kick}, {"position", 0}})
							   .at("event")
							   .at("id")
							   .get<uint64_t>();
	openPool(app, 3);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 1; }));
	display.select({event});
	click(app, "#pool listitem span.used", rowIndex(app, "c" + std::to_string(snare)));
	click(app, "tab[panel=pool]");
	app.ui().key(std::nullopt, "Delete");
	answerRemove(app, "ok");
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 2; }));
	CHECK(app.call("pool.get").at("clips")[0].at("id") == kick);
	CHECK(app.call("project.get").at("audioEvents").size() == 1);
	CHECK(display.selection() == std::vector<uint64_t>{event});
}

TEST_CASE("Delete in the pool's own window removes its selected clip", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 4800));
	addClip(app, writeAudio(dir.path() / "snare.wav", 4800));
	const Json track = app.call("track.add", {{"type", "audio"}}).at("track").at("id");
	const uint64_t event = app.call("audioEvent.add", {{"track", track}, {"clip", kick}, {"position", 0}})
							   .at("event")
							   .at("id")
							   .get<uint64_t>();
	openPool(app, 3);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 1; }));
	display.select({event});
	app.appUi().docking().setFloating("pool", true);
	REQUIRE(app.appUi().docking().windowOf("pool") != nullptr);
	const ui::WindowId window = app.appUi().docking().windowOf("pool")->id();
	REQUIRE(app.waitUntil([&] { return app.ui().dom(window, "#pool listitem.clip", 0).at("elements").size() == 2; }));
	app.ui().click(window, {"#pool listitem span.used", 2, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().key(window, "Delete");
	const std::string answer = "#remove-clips-dialog button[result=ok]";
	REQUIRE(app.waitUntil([&] { return app.ui().dom(window, answer, 0).at("elements").size() == 1; }));
	app.ui().click(window, {answer, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("pool.get").at("clips").size() == 1; }));
	CHECK(app.call("pool.get").at("clips")[0].at("id") == kick);
	CHECK(app.call("project.get").at("audioEvents").size() == 1);
}

TEST_CASE("Media > Insert into Project inserts the selected pool clips at the cursor", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t a = addClip(app, writeAudio(dir.path() / "a.wav", 4800));
	const uint64_t b = addClip(app, writeAudio(dir.path() / "b.wav", 9600));
	const Json absent = app.call("media.add",
		{{"path", (dir.path() / "gone.wav").u8string()}, {"sampleRate", 48000.0}, {"channels", 1}, {"length", 480}});
	const uint64_t gone =
		app.call("clip.add", {{"media", absent.at("media").at("id")}}).at("clip").at("id").get<uint64_t>();
	app.call("clip.set", {{"clip", a}, {"snapPoint", 1000}});
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	app.call("settings.set", {{"key", "editing.defaultTimeBase"}, {"value", "linear"}});
	app.call("transport.locate", {{"position", 48000}});
	REQUIRE(app.waitUntil([&display] { return display.cursor() == 1.0; }));
	openPool(app, 4);
	const std::string ca = "c" + std::to_string(a);
	const std::string cb = "c" + std::to_string(b);
	const std::string cg = "c" + std::to_string(gone);

	CHECK(elements(app, "#media-menu menuitem[command=\"pool.insertOneTrack\"]").size() == 1);
	CHECK(elements(app, "#media-menu menuitem[command=\"pool.insertSeparateTracks\"]").size() == 1);
	CHECK(!app.keys().canRun("pool.insertOneTrack", app.main(), nullptr));
	CHECK(!app.keys().canRun("pool.insertSeparateTracks", app.main(), nullptr));
	const auto selectClips = [&](const std::vector<std::string>& values)
	{
		for (size_t i = 0; i < values.size(); ++i)
			app.ui().click(std::nullopt, {"#pool listitem span.used", rowIndex(app, values[i]), std::nullopt},
				ui::MouseButton::Left, 1, i == 0 ? std::vector<std::string>{} : std::vector<std::string>{"ctrl"});
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto insert = [&](const char* command)
	{
		click(app, "#menu-bar button[menu=media-menu]");
		app.ui().move(std::nullopt, {"#insert-into-project-submenu", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
		click(app, std::string("#media-menu menuitem[command=\"") + command + "\"]");
	};
	const auto events = [&app] { return app.call("project.get").at("audioEvents"); };

	// On one track: the first aligned at the cursor by its snap point, each next one after the one before, also the
	// missing clip.
	selectClips({ca, cb, cg});
	REQUIRE(app.waitUntil([&app] { return app.keys().canRun("pool.insertOneTrack", app.main(), nullptr); }));
	REQUIRE(app.keys().canRun("pool.insertSeparateTracks", app.main(), nullptr));
	app.appUi().trackList()->select({track});
	REQUIRE(
		app.waitUntil([&app, track] { return app.appUi().trackList()->selection() == std::vector<uint64_t>{track}; }));
	insert("pool.insertOneTrack");
	REQUIRE(app.waitUntil([&events] { return events().size() == 3; }));
	Json project = app.call("project.get");
	CHECK(project.at("tracks").size() == 1);
	for (const Json& event : events())
		CHECK(event.at("track") == track);
	const auto eventOf = [&events](uint64_t clip)
	{
		for (const Json& event : events())
			if (event.at("clip") == clip)
				return event;
		FAIL_CHECK("no event plays clip " << clip);
		return Json();
	};
	CHECK(eventOf(a).at("position") == 47000);
	CHECK(eventOf(a).at("snapPoint") == 1000);
	CHECK(eventOf(b).at("position") == 51800);
	CHECK(eventOf(gone).at("position") == 61400);
	REQUIRE(app.waitUntil(
		[&] { return cell(app, ca, "used") == "1" && cell(app, cb, "used") == "1" && cell(app, cg, "used") == "1"; }));
	// One undo step takes them all back, and the Used column follows.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&events] { return events().empty(); }));
	REQUIRE(app.waitUntil([&] { return cell(app, ca, "used").empty() && cell(app, cb, "used").empty(); }));

	// Each on a track of its own: the first on the selected track, the second on a new audio track.
	selectClips({ca, cb});
	app.appUi().trackList()->select({track});
	REQUIRE(
		app.waitUntil([&app, track] { return app.appUi().trackList()->selection() == std::vector<uint64_t>{track}; }));
	insert("pool.insertSeparateTracks");
	REQUIRE(app.waitUntil([&events] { return events().size() == 2; }));
	project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 2);
	CHECK(eventOf(a).at("track") == track);
	CHECK(eventOf(a).at("position") == 47000);
	CHECK(eventOf(b).at("track") != track);
	CHECK(eventOf(b).at("position") == 48000); // on a track of its own it starts at the cursor
	app.call("history.undo");
	REQUIRE(app.waitUntil([&events] { return events().empty(); }));
	CHECK(app.call("project.get").at("tracks").size() == 1);

	// Without a selected track, one track holds them all.
	selectClips({ca, cb});
	app.appUi().trackList()->select({});
	REQUIRE(app.waitUntil([&app] { return app.appUi().trackList()->selection().empty(); }));
	insert("pool.insertOneTrack");
	REQUIRE(app.waitUntil([&events] { return events().size() == 2; }));
	project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 2);
	const uint64_t added = project.at("tracks")[1].at("id").get<uint64_t>();
	CHECK(added != track);
	CHECK(eventOf(a).at("track") == added);
	CHECK(eventOf(b).at("track") == added);
	CHECK(eventOf(a).at("position") == 47000);
	CHECK(eventOf(b).at("position") == 51800);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&events] { return events().empty(); }));

	// With a MIDI track selected above an audio track, the audio track takes the clips instead of a new track.
	const uint64_t midi = app.call("track.add", {{"type", "midi"}, {"index", 0}}).at("track").at("id").get<uint64_t>();
	selectClips({ca});
	app.appUi().trackList()->select({midi, track});
	REQUIRE(app.waitUntil(
		[&app, midi, track] { return app.appUi().trackList()->selection() == std::vector<uint64_t>{midi, track}; }));
	insert("pool.insertOneTrack");
	REQUIRE(app.waitUntil([&events] { return events().size() == 1; }));
	CHECK(eventOf(a).at("track") == track);
	CHECK(app.call("project.get").at("tracks").size() == 2);
}

TEST_CASE("pool clips drag from a window of the pool's own into audio lanes on native Wayland", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t clip = addClip(app, writeAudio(dir.path() / "a.wav", 48000));
	const uint64_t track = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	app.call("snap.set", {{"on", false}});
	openPool(app, 2);
	app.appUi().docking().setFloating("pool", true);
	const std::string row = "#pool [value='c" + std::to_string(clip) + "'] span.used";
	const auto pool = [&app]
	{
		const ui::Window* window = app.appUi().docking().windowOf("pool");
		return window == nullptr ? ui::WindowId{0} : window->id();
	};
	REQUIRE(app.waitUntil([&] { return pool() != 0 && !app.ui().dom(pool(), row, 0).at("elements").empty(); }));
	REQUIRE(app.waitUntil([&display] { return !display.laneTracks().empty(); }));
	app.shell().step(std::chrono::milliseconds(0));
	const Json lanes = elements(app, "event-lanes.events").at(0).at("box");
	app.dragAcross(pool(), {row, 0, std::nullopt}, app.main().id(),
		{lanes.at("x").get<int>() + 80, lanes.at("y").get<int>() + 20});
	const auto events = [&app] { return app.call("project.get").at("audioEvents"); };
	REQUIRE(app.waitUntil([&events] { return events().size() == 1; }));
	CHECK(events()[0].at("clip") == clip);
	CHECK(events()[0].at("track") == track);
	CHECK(events()[0].at("position").get<int64_t>() > 0);
}

TEST_CASE("pool clips drag into audio lanes, below the tracks and onto events with Shift", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t a = addClip(app, writeAudio(dir.path() / "a.wav", 48000));
	const uint64_t b = addClip(app, writeAudio(dir.path() / "b.wav", 24000));
	app.call("clip.set", {{"clip", a}, {"snapPoint", 1000}});
	const uint64_t track =
		app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	app.call("settings.set", {{"key", "editing.defaultTimeBase"}, {"value", "linear"}});
	app.call("transport.locate", {{"position", 0}});
	app.call("snap.set", {{"on", true}, {"type", "grid"}, {"format", "barsBeats"}, {"grid", "beat"}});
	REQUIRE(app.waitUntil([&display] { return display.snap().on; }));
	openPool(app, 3);
	REQUIRE(app.waitUntil([&display] { return !display.laneTracks().empty(); }));
	app.shell().step(std::chrono::milliseconds(0));
	const std::string ca = "c" + std::to_string(a);
	const std::string cb = "c" + std::to_string(b);
	const Json lanes = elements(app, "event-lanes.events").at(0).at("box");
	const float ratio = app.main().context().GetDensityIndependentPixelRatio();
	const auto drag = [&](const std::string& row, double xDp, double yDp, const std::vector<std::string>& modifiers)
	{
		const ui::Point at{lanes.at("x").get<int>() + static_cast<int>(std::lround(xDp * ratio)),
			lanes.at("y").get<int>() + static_cast<int>(std::lround(yDp * ratio))};
		app.ui().drag(
			std::nullopt, {"#pool listitem span.used", rowIndex(app, row), std::nullopt}, {"", 0, at}, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto events = [&app] { return app.call("project.get").at("audioEvents"); };
	const auto expectedAt = [&](double xDp)
	{
		const int pixel = lanes.at("x").get<int>() + static_cast<int>(std::lround(xDp * ratio));
		const double across = (pixel - lanes.at("x").get<double>()) / ratio;
		const double seconds = display.view().start + (across * display.view().scale);
		return static_cast<int64_t>(std::llround(display.snapped(seconds) * 48000.0));
	};

	// Into the audio lane at 2.1 seconds with snap on: the clip's snap point lands on the beat grid.
	const double x = (2.1 - display.view().start) / display.view().scale;
	const int64_t at = expectedAt(x);
	drag(ca, x, 20.0, {});
	REQUIRE(app.waitUntil([&events] { return events().size() == 1; }));
	Json event = events()[0];
	CHECK(event.at("track") == track);
	CHECK(event.at("clip") == a);
	CHECK(event.at("snapPoint") == 1000);
	CHECK(event.at("position") == at - 1000);
	CHECK(at % 24000 == 0);
	REQUIRE(app.waitUntil([&] { return cell(app, ca, "used") == "1"; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&events] { return events().empty(); }));
	REQUIRE(app.waitUntil([&] { return cell(app, ca, "used").empty(); }));

	// Below the tracks: a new audio track takes the clip.
	const double below = display.laneTops().back() + 20.0;
	const int64_t belowAt = expectedAt(x);
	drag(cb, x, below, {});
	REQUIRE(app.waitUntil([&events] { return events().size() == 1; }));
	Json project = app.call("project.get");
	REQUIRE(project.at("tracks").size() == 2);
	event = events()[0];
	CHECK(event.at("track") == project.at("tracks")[1].at("id"));
	CHECK(event.at("clip") == b);
	CHECK(event.at("position") == belowAt);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&events] { return events().empty(); }));
	CHECK(app.call("project.get").at("tracks").size() == 1);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").empty(); }));

	// Shift onto an event replaces its clip and keeps its edits; the shorter clip trims its length.
	app.call("audioEvent.add", {{"track", track}, {"clip", a}, {"position", 0}, {"length", 48000}, {"volume", -3.0}});
	REQUIRE(app.waitUntil(
		[&display, a]
		{
			return display.project().at("audioEvents").size() == 1 &&
				display.project().at("audioEvents")[0].at("clip") == a;
		}));
	const double hit = (0.5 - display.view().start) / display.view().scale;
	drag(cb, hit, 20.0, {"shift"});
	REQUIRE(app.waitUntil(
		[&display, b]
		{
			return display.project().at("audioEvents").size() == 1 &&
				display.project().at("audioEvents")[0].at("clip") == b;
		}));
	REQUIRE(events().size() == 1);
	event = events()[0];
	CHECK(event.at("clip") == b);
	CHECK(event.at("position") == 0);
	CHECK(event.at("length") == 24000);
	CHECK(event.at("volume") == -3.0);
	app.call("history.undo");
	REQUIRE(app.waitUntil(
		[&display, a]
		{
			return display.project().at("audioEvents").size() == 1 &&
				display.project().at("audioEvents")[0].at("clip") == a;
		}));
	CHECK(events()[0].at("length") == 48000);
}

TEST_CASE("clips move to the pool's Trash by Delete and by dragging, and back by dragging", "[ui]")
{
	// #2890, reference manual p. 747.
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 4800));
	const uint64_t snare = addClip(app, writeAudio(dir.path() / "snare.wav", 4800));
	const uint64_t hat = addClip(app, writeAudio(dir.path() / "hat.wav", 4800));
	const uint64_t drums = app.call("poolFolder.add", {{"name", "Drums"}}).at("folder").at("id").get<uint64_t>();
	const Json track = app.call("track.add", {{"type", "audio"}}).at("track").at("id");
	app.call("audioEvent.add", {{"track", track}, {"clip", kick}, {"position", 0}});
	const std::string k = "c" + std::to_string(kick);
	const std::string s = "c" + std::to_string(snare);
	const std::string h = "c" + std::to_string(hat);
	const std::string d = "f" + std::to_string(drums);
	openPool(app, 5);
	const auto drag = [&app](const std::string& from, const std::string& to)
	{
		app.ui().drag(std::nullopt, {"#pool listitem[value=" + from + "] span.used", 0, std::nullopt},
			{"#pool listitem[value=" + to + "] span.used", 0, std::nullopt});
	};

	// Delete asks where the clip goes.
	click(app, "#pool listitem span.used", rowIndex(app, h));
	app.ui().key(std::nullopt, "Delete");
	answerRemove(app, "trash");
	REQUIRE(app.waitUntil([&] { return rows(app) == std::vector<std::string>{"f0", d, k, s, "t0", h}; }));
	CHECK(app.waitUntil([&app] { return message(app) == "Moved 1 clip to the Trash."; }));

	// An unused clip goes there at once; one that an event plays only after asking, which offers nothing else.
	drag(s, "t0");
	REQUIRE(app.waitUntil([&] { return rows(app) == std::vector<std::string>{"f0", d, k, "t0", h, s}; }));
	drag(k, "t0");
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#remove-clips-dialog").empty(); }));
	CHECK(elements(app, "#remove-clips-dialog button").size() == 2);
	answerRemove(app, "cancel");
	CHECK(app.call("project.get").at("audioEvents").size() == 1);
	drag(k, "t0");
	answerRemove(app, "trash");
	REQUIRE(app.waitUntil([&] { return rows(app) == std::vector<std::string>{"f0", d, "t0", h, k, s}; }));
	CHECK(message(app) == "Moved 1 clip to the Trash. Removed 1 event from the project.");
	CHECK(app.call("project.get").at("audioEvents").empty());

	// Dragging it onto a folder takes it out again.
	drag(k, d);
	REQUIRE(app.waitUntil([&] { return rows(app) == std::vector<std::string>{"f0", d, k, "t0", h, s}; }));
	CHECK(folderOf(app, kick) == drums);

	// The Trash folder can't be removed or renamed, and a clip in it goes from the pool without a question.
	click(app, "#pool listitem[value=t0] span.used");
	const size_t steps = app.call("history.get").at("steps").size();
	app.ui().key(std::nullopt, "Delete");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.call("history.get").at("steps").size() == steps);
	CHECK(elements(app, "#pool listitem[value=t0] input").empty());
	click(app, "#pool listitem[value=" + s + "] span.used");
	app.ui().key(std::nullopt, "Delete");
	REQUIRE(app.waitUntil([&] { return rows(app) == std::vector<std::string>{"f0", d, k, "t0", h}; }));

	// Remove Unused Media can move clips there too, but leaves those in it.
	click(app, "#pool-remove-unused");
	answerRemove(app, "trash");
	REQUIRE(app.waitUntil([&] { return rows(app) == std::vector<std::string>{"f0", d, "t0", h, k}; }));
	click(app, "#pool-remove-unused");
	REQUIRE(app.waitUntil([&app] { return message(app) == "Removed 0 clips and 0 files from the pool."; }));
	CHECK(app.call("pool.get").at("clips").size() == 2);
}

TEST_CASE("Media > Empty Trash asks before it deletes the files of the clips in the Trash", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const std::filesystem::path audio = dir.path() / "Audio";
	std::filesystem::create_directories(audio);
	const uint64_t kick = addClip(app, writeAudio(audio / "kick.wav", 4800));
	addClip(app, writeAudio(audio / "snare.wav", 4800));
	app.call("project.save", {{"path", (dir.path() / "song.dawproject").u8string()}, {"embedMedia", false}});
	const auto empty = [&app]
	{
		click(app, "#menu-bar button[menu=media-menu]");
		click(app, "#media-menu menuitem[command=\"pool.emptyTrash\"]");
	};
	const auto asked = [&app] { return !elements(app, "#empty-trash-dialog").empty(); };

	empty(); // it opens the pool
	REQUIRE(app.waitUntil([&app] { return message(app) == "The Trash is empty."; }));
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 3; }));
	app.call("pool.trash", {{"clips", {kick}}});

	empty();
	REQUIRE(app.waitUntil(asked));
	const std::string question = elements(app, "#empty-trash-message").at(0).value("text", "");
	CHECK(question.rfind("Empty the Trash and delete 1 file, 0.02 MB, from the disk?", 0) == 0);
	CHECK(elements(app, "#empty-trash-files div").at(0).value("text", "") == (audio / "kick.wav").u8string());
	click(app, "#empty-trash-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return !asked(); }));
	CHECK(std::filesystem::exists(audio / "kick.wav"));
	CHECK(!app.call("history.get").at("steps").empty());

	empty();
	REQUIRE(app.waitUntil(asked));
	click(app, "#empty-trash-dialog button[result=ok]");
	REQUIRE(app.waitUntil(
		[&app] { return message(app) == "Emptied the Trash and deleted 1 file, 0.02 MB, from the disk."; }));
	CHECK(!std::filesystem::exists(audio / "kick.wav"));
	CHECK(std::filesystem::exists(audio / "snare.wav"));
	CHECK(app.call("history.get").at("steps").empty());
	REQUIRE(app.waitUntil([&app] { return rows(app).size() == 2; }));
}

TEST_CASE("a clip's rename that the engine refuses shows why, and the file's new name shows in the Path column", "[ui]")
{
	// #2892.
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 4800));
	app.call("project.save", {{"path", (dir.path() / "song.dawproject").u8string()}, {"embedMedia", false}});
	const std::string k = "c" + std::to_string(kick);
	openPool(app, 2);
	const auto type = [&app](const std::string& text)
	{
		click(app, "#pool listitem input");
		app.ui().key(std::nullopt, "End");
		app.ui().text(std::nullopt, text);
		app.ui().key(std::nullopt, "Enter");
	};
	type(" 2");
	REQUIRE(app.waitUntil([&] { return cell(app, k, "path") == (dir.path() / "kick 2.wav").u8string(); }));
	std::filesystem::remove(dir.path() / "kick 2.wav");
	type("3");
	REQUIRE(app.waitUntil([&app] { return has(elements(app, "#pool-message").at(0), "error"); }));
	CHECK(message(app).rfind("Rename failed: can't rename the clip with its file", 0) == 0);
}

TEST_CASE("Select in Project and Find Selected in Pool go from clips to their events and back", "[ui]")
{
	// #2888, reference manual p. 748.
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 4800));
	const uint64_t snare = addClip(app, writeAudio(dir.path() / "snare.wav", 4800));
	const uint64_t hat = addClip(app, writeAudio(dir.path() / "hat.wav", 4800));
	const uint64_t unused = addClip(app, writeAudio(dir.path() / "unused.wav", 4800));
	const uint64_t drums = app.call("poolFolder.add", {{"name", "Drums"}}).at("folder").at("id").get<uint64_t>();
	const uint64_t inner = app.call("poolFolder.add", {{"parent", drums}}).at("folder").at("id").get<uint64_t>();
	app.call("clip.set", {{"clip", snare}, {"folder", inner}});
	const Json track = app.call("track.add", {{"type", "audio"}}).at("track").at("id");
	const auto event = [&](uint64_t clip, int64_t position)
	{
		return app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", position}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t kick1 = event(kick, 0);
	const uint64_t snare1 = event(snare, 48000);
	const uint64_t kick2 = event(kick, 96000);
	const uint64_t hat1 = event(hat, 144000);
	const uint64_t part =
		app.call("event.toPart", {{"events", {hat1}}}).at("events").at(0).get<uint64_t>(); // hat only plays in a part
	openPool(app, 7);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioParts").size() == 1; }));
	const auto row = [](uint64_t clip) { return "#pool listitem[value=c" + std::to_string(clip) + "] span.used"; };
	const auto choose = [&](const std::vector<uint64_t>& clips)
	{
		for (size_t i = 0; i < clips.size(); ++i)
			app.ui().click(std::nullopt, {row(clips[i]), 0, std::nullopt}, ui::MouseButton::Left, 1,
				i == 0 ? std::vector<std::string>{} : std::vector<std::string>{"ctrl"});
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto menu = [&](const std::string& name, const std::string& command)
	{
		click(app, "#menu-bar button[menu=" + name + "]");
		click(app, "#" + name + " menuitem[command=\"" + command + "\"]");
	};
	const auto selected = [&app] { return elements(app, "#pool").at(0).at("attributes").value("value", ""); };

	CHECK(!app.keys().canRun("pool.selectInProject", app.main(), nullptr));
	CHECK(!app.keys().canRun("audio.findSelectedInPool", app.main(), nullptr));
	choose({kick});
	menu("media-menu", "pool.selectInProject");
	CHECK(display.selection() == std::vector<uint64_t>{kick1, kick2});
	choose({snare, hat});
	menu("media-menu", "pool.selectInProject");
	CHECK(display.selection() == std::vector<uint64_t>{snare1, part});
	// The selection stays if no event plays the clip, and the message line says so.
	choose({unused});
	menu("media-menu", "pool.selectInProject");
	CHECK(message(app) == "No event in the project plays the selected clips.");
	CHECK(display.selection() == std::vector<uint64_t>{snare1, part});

	// Back: the folders that hold the clips open.
	app.call("poolFolder.set", {{"folder", drums}, {"name", "Kit"}});
	const std::string folder = "#pool listitem[value=f" + std::to_string(drums) + "]";
	click(app, folder + " .tree-toggle");
	REQUIRE(app.waitUntil([&] { return elements(app, row(snare)).at(0).at("visible") == false; }));
	menu("audio-menu", "audio.findSelectedInPool");
	const std::string both = "c" + std::to_string(snare) + ",c" + std::to_string(hat);
	REQUIRE(app.waitUntil([&] { return selected() == both; }));
	CHECK(app.waitUntil([&] { return elements(app, row(snare)).at(0).at("visible") == true; }));
	display.select({kick2, kick1});
	menu("audio-menu", "audio.findSelectedInPool");
	REQUIRE(app.waitUntil([&] { return selected() == "c" + std::to_string(kick); }));

	// It opens the pool if another panel shows, or none.
	app.appUi().docking().showTab("mixer");
	display.select({part});
	menu("audio-menu", "audio.findSelectedInPool");
	REQUIRE(app.waitUntil([&] { return selected() == "c" + std::to_string(hat); }));
	CHECK(app.appUi().docking().showing("pool"));

	// With the focus in an audio part editor it takes the events selected there, not those of the project window.
	app.keys().run("audio.openPartEditor", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app]
		{ return app.appUi().editorWindow() != nullptr && app.appUi().editorWindow()->audioPartEditor() != nullptr; },
		std::chrono::seconds(30)));
	const ui::WindowId editor = app.appUi().editorWindowId();
	const std::string inside = ".ape-event[event=\"" + std::to_string(hat1) + "\"]";
	REQUIRE(app.waitUntil([&] { return app.ui().dom(editor, inside, 0).at("elements").size() == 1; }));
	app.ui().click(editor, {inside, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return app.ui().dom(editor, inside + ".selected", 0).at("elements").size() == 1; }));
	display.select({kick1});
	ui::Window* window = app.shell().find(editor);
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("audio-part-editor-window");
	REQUIRE(zone != nullptr);
	choose({unused});
	REQUIRE(app.keys().canRun("audio.findSelectedInPool", *window, zone));
	app.keys().run("audio.findSelectedInPool", Json::object(), *window, zone);
	REQUIRE(app.waitUntil([&] { return selected() == "c" + std::to_string(hat); }));
}

TEST_CASE("a double click on a pool clip opens the first event that plays it in the sample editor", "[ui]")
{
	// #2888, reference manual pp. 745-746.
	const test::TempDir dir;
	test::UiApp app({1200, 700});
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 4800));
	const uint64_t unused = addClip(app, writeAudio(dir.path() / "unused.wav", 4800));
	const Json linear = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json musical = app.call("track.add", {{"type", "audio"}, {"timeBase", "musical"}}).at("track").at("id");
	app.call("audioEvent.add", {{"track", linear}, {"clip", kick}, {"position", 96000}});
	// A quarter note later than the start is 0.5 s at 120 BPM, before the other event's 2 s.
	const Json first =
		app.call("audioEvent.add", {{"track", musical}, {"clip", kick}, {"position", 1720320}}).at("event").at("id");
	openPool(app, 3);
	REQUIRE(app.waitUntil([&display] { return display.project().at("audioEvents").size() == 2; }));
	const auto doubleClick = [&app](uint64_t clip, const std::string& inside)
	{
		app.ui().click(std::nullopt, {"#pool listitem[value=c" + std::to_string(clip) + "] " + inside, 0, std::nullopt},
			ui::MouseButton::Left, 2, {});
		app.shell().step(std::chrono::milliseconds(0));
	};

	app.call("settings.set", {{"key", "ui.poolColumns"}, {"value", {{"key", true}}}}); // with the Key column
	REQUIRE(app.waitUntil(
		[&app] { return elements(app, "#pool listitem select[field=rootKey]").at(0).at("visible") == true; }));
	doubleClick(kick, "input");                 // selects a word of the name
	doubleClick(kick, "select[field=rootKey]"); // opens and closes the list
	CHECK(app.call("sampleEditor.get").at("open") == false);
	doubleClick(unused, "span.used");
	CHECK(message(app) == "No event plays this clip. Insert it into the project to open it in the sample editor.");
	CHECK(app.call("sampleEditor.get").at("open") == false);
	doubleClick(kick, "span.used");
	REQUIRE(app.waitUntil([&app] { return app.call("sampleEditor.get").at("open") == true; }));
	CHECK(app.call("sampleEditor.get").at("event") == first);
}

TEST_CASE("the pool panel takes its text from the string table", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1200, 700}, true);
	const auto pseudo = [](const char* text) { return ui::pseudoLocalize(text); };
	app.appUi().showProject();
	const uint64_t kick = addClip(app, writeAudio(dir.path() / "kick.wav", 4800));
	// A file that isn't there, whose Status column says so.
	const Json absent = app.call("media.add",
		{{"path", (dir.path() / "gone.wav").u8string()}, {"sampleRate", 48000.0}, {"channels", 1}, {"length", 480}});
	const uint64_t gone =
		app.call("clip.add", {{"media", absent.at("media").at("id")}}).at("clip").at("id").get<uint64_t>();
	openPool(app, 3); // the Trash is left out while nothing is in it
	const std::string k = "c" + std::to_string(kick);
	const std::string g = "c" + std::to_string(gone);

	// The toolbar with its buttons, the line below it, the header of the columns and the rows: a folder's name, and a
	// clip's name, its Used and Status columns and its Info line, whose numbers stay as they are.
	audit(app, ".pool-toolbar");
	audit(app, ".pool-status");
	audit(app, "#pool-info");
	audit(app, ".pool-header");
	audit(app, "#pool");
	CHECK(elements(app, "#pool-new-folder").at(0).value("text", "") == pseudo("New Folder"));
	CHECK(elements(app, "#pool-remove-unused").at(0).value("text", "") == pseudo("Remove Unused Media"));
	CHECK(elements(app, "#pool-conform").at(0).value("text", "") == pseudo("Conform Files"));
	CHECK(elements(app, ".pool-header span.used").at(0).value("text", "") == pseudo("Used"));
	CHECK(elements(app, ".pool-header span.path").at(0).value("text", "") == pseudo("Path"));
	CHECK(cell(app, k, "status") == pseudo("External"));
	CHECK(cell(app, g, "status") == pseudo("Missing"));
	// The View/Attributes menu, whose items are the columns.
	click(app, "#pool-attributes");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#pool-attributes-menu").at(0).at("visible") == true; }));
	audit(app, "#pool-attributes-menu");
	CHECK(
		elements(app, "#pool-attributes-menu menuitem[pool-column=key]").at(0).value("text", "") == pseudo("Root Key"));
}
