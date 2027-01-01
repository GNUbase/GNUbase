// SPDX-License-Identifier: GPL-3.0-or-later
// The preferences dialog (#162, docs/features/preferences.md): settings.set with several settings at once, preference
// presets in the engine, and the dialog that shows and changes the user settings in the app's UI, driven with
// ui::Automation as MCP's UI tools drive it.
#include "uiapp.h"

#include "engine/engine.h"
#include "engine/settings/usersettings.h"
#include "testutils/testutils.h"
#include "ui/automation.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;

namespace
{
	Json run(engine::Client& client, const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(engine::Client& client, const std::string& command, Json parameters)
	{
		const engine::Result result = client.call(command, std::move(parameters));
		// Not REQUIRE_FALSE: Catch2's Normal | FalseTest trips clang-analyzer's EnumCastOutOfRange check
		REQUIRE(!result.ok());
		return result.error;
	}

	Json setting(engine::Client& client, const std::string& key)
	{
		return run(client, "settings.get", {{"key", key}}).at("value");
	}

	// The data of the settings.changed events so far, one after the other.
	Json changes(engine::Client& client)
	{
		Json found = Json::array();
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<engine::Event>(&*message);
				event != nullptr && event->name == "settings.changed")
				found.push_back(event->data);
		return found;
	}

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

	std::string text(test::UiApp& app, const std::string& selector)
	{
		return element(app, selector).value("text", std::string());
	}

	bool checked(test::UiApp& app, const std::string& selector)
	{
		return element(app, selector).value("attributes", Json::object()).contains("checked");
	}

	void click(test::UiApp& app, const std::string& selector, const std::vector<std::string>& modifiers = {})
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	}

	// What a control shows; empty for one that isn't there.
	std::string shown(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		return found.empty() ? std::string() : found[0].value("value", std::string());
	}

	// Replaces the text of a text field.
	void type(test::UiApp& app, const std::string& selector, const std::string& text)
	{
		click(app, selector);
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
	}

	// Opens a drop-down list, moves the selection that many options down (up when negative) with the arrow keys, and
	// closes it.
	void choose(test::UiApp& app, const std::string& select, int down)
	{
		click(app, select);
		for (int i = 0; i < std::abs(down); ++i)
			app.ui().key(std::nullopt, down > 0 ? "Down" : "Up");
		click(app, select);
	}

	// Presses a key. A drop-down list moves its selection with the arrow keys while it is open, which is when
	// its change event runs.
	void press(test::UiApp& app, const std::string& keys)
	{
		app.ui().key(std::nullopt, keys);
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Clicks a button of the confirmation dialog (confirm.rml) and waits for it to close.
	void confirm(test::UiApp& app, const std::string& button)
	{
		REQUIRE(app.waitUntil([&app, &button] { return !elements(app, button).empty(); }));
		click(app, button);
		REQUIRE(app.waitUntil([&app] { return elements(app, "#confirm-dialog").empty(); }));
	}
	bool open(test::UiApp& app)
	{
		return !elements(app, "#preferences").empty();
	}

	// Opens the dialog through its UI command, as Edit > Preferences does.
	void openDialog(test::UiApp& app)
	{
		app.keys().run("dialog.preferences", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return open(app); }));
		app.shell().step(std::chrono::milliseconds(0));
	}

	bool closed(test::UiApp& app)
	{
		return app.waitUntil([&app] { return !open(app); });
	}

	// Shows a page of the dialog, as a click in its list of pages does.
	void page(test::UiApp& app, const std::string& id)
	{
		click(app, "#pages-" + id);
		REQUIRE(element(app, "#page-" + id).at("visible") == true);
	}

	// A setting's entry in settings.list: its schema, default and value.
	Json entryOf(const Json& list, const std::string& key)
	{
		for (const Json& entry : list.at("settings"))
			if (entry.at("key") == key)
				return entry;
		return Json::object();
	}
}

TEST_CASE("settings.set changes several settings at once, all of them or none", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	const Json result =
		run(client, "settings.set", {{"values", {{"audio.mutePreSends", true}, {"ui.folderData", "never"}}}});
	CHECK(result == Json({{"values", {{"audio.mutePreSends", true}, {"ui.folderData", "never"}}}}));
	CHECK(setting(client, "audio.mutePreSends") == true);
	CHECK(changes(client) == Json::array({{{"values", {{"audio.mutePreSends", true}, {"ui.folderData", "never"}}}}}));

	// One that doesn't fit, or isn't a setting, changes none.
	CHECK_THAT(reject(client, "settings.set", {{"values", {{"audio.mutePreSends", false}, {"ui.scale", 40}}}}),
		ContainsSubstring("ui.scale"));
	CHECK_THAT(reject(client, "settings.set", {{"values", {{"audio.mutePreSends", false}, {"ui.zoom", 1}}}}),
		ContainsSubstring("ui.zoom"));
	CHECK(setting(client, "audio.mutePreSends") == true);
	// Unchanged values send nothing.
	run(client, "settings.set", {{"values", {{"audio.mutePreSends", true}}}});
	CHECK(changes(client).empty());

	// Either key and value or values.
	CHECK_THAT(reject(client, "settings.set", Json::object()), ContainsSubstring("values"));
	CHECK_THAT(reject(client, "settings.set", {{"key", "ui.scale"}}), ContainsSubstring("value"));
	CHECK_THAT(reject(client, "settings.set", {{"key", "ui.scale"}, {"value", 1.5}, {"values", Json::object()}}),
		ContainsSubstring("values"));
	CHECK(run(client, "settings.set", {{"key", "ui.scale"}, {"value", 1.5}}) ==
		Json({{"key", "ui.scale"}, {"value", 1.5}}));
}

TEST_CASE("the drag delay and Constraint Direction are preferences", "[unit]")
{
	const test::TempDir dir;
	engine::Engine engine(audio::makeBackends(), dir.path());
	engine::Client client(engine);
	const Json list = run(client, "settings.list");
	CHECK(entryOf(list, "editing.dragDelay").at("preference") == true);
	CHECK(setting(client, "editing.dragDelay") == 200);
	CHECK_THAT(reject(client, "settings.set", {{"key", "editing.dragDelay"}, {"value", -1}}),
		ContainsSubstring("editing.dragDelay"));
	CHECK_THAT(reject(client, "settings.set", {{"key", "editing.dragDelay"}, {"value", 1001}}),
		ContainsSubstring("editing.dragDelay"));
	CHECK(entryOf(list, "ui.toolModifiers").at("schema").at("properties").contains("dragDrop.constraintDirection"));
	CHECK(entryOf(list, "ui.toolModifiers").at("preference") == true);
}

TEST_CASE("the Control Room preferences are preferences with their defaults", "[unit]")
{
	const test::TempDir dir;
	engine::Engine engine(audio::makeBackends(), dir.path());
	engine::Client client(engine);
	const Json list = run(client, "settings.list");
	for (const auto& [key, fallback] : {std::pair{"audio.controlRoomExclusiveMonitorPorts", false},
			 std::pair{"audio.controlRoomPhonesPreview", false}, std::pair{"audio.controlRoomShowVolume", true}})
	{
		INFO(key);
		const Json entry = entryOf(list, key);
		CHECK(entry.at("preference") == true);
		CHECK(entry.at("schema").at("type") == "boolean");
		CHECK(entry.at("default") == fallback);
		CHECK(setting(client, key) == fallback);
		run(client, "settings.set", {{"key", key}, {"value", !fallback}});
		CHECK(setting(client, key) == !fallback);
	}
}

TEST_CASE("Playback Toggle Triggers Local Preview is a preference, on by default", "[unit]")
{
	const test::TempDir dir;
	engine::Engine engine(audio::makeBackends(), dir.path());
	engine::Client client(engine);
	const Json list = run(client, "settings.list");
	CHECK(entryOf(list, "transport.playbackToggleLocalPreview").at("preference") == true);
	CHECK(entryOf(list, "transport.playbackToggleLocalPreview").at("schema").at("type") == "boolean");
	CHECK(entryOf(list, "transport.playbackToggleLocalPreview").at("default") == true);
	CHECK(setting(client, "transport.playbackToggleLocalPreview") == true);
	CHECK(
		run(client, "settings.set", {{"key", "transport.playbackToggleLocalPreview"}, {"value", false}}).at("value") ==
		false);
	CHECK(setting(client, "transport.playbackToggleLocalPreview") == false);
}

TEST_CASE("Select Channel/Track on Solo is a preference, off by default", "[unit]")
{
	const test::TempDir dir;
	engine::Engine engine(audio::makeBackends(), dir.path());
	engine::Client client(engine);
	const Json list = run(client, "settings.list");
	CHECK(entryOf(list, "ui.selectOnSolo").at("preference") == true);
	CHECK(entryOf(list, "ui.selectOnSolo").at("schema").at("type") == "boolean");
	CHECK(setting(client, "ui.selectOnSolo") == false);
	CHECK(run(client, "settings.set", {{"key", "ui.selectOnSolo"}, {"value", true}}).at("value") == true);
	CHECK(setting(client, "ui.selectOnSolo") == true);
	// Sync Selection in Project Window and Mixer (p. 1600) and Track Selection Follows Event Selection (p. 1596).
	CHECK(entryOf(list, "ui.syncSelection").at("preference") == true);
	CHECK(setting(client, "ui.syncSelection") == true);
	CHECK(entryOf(list, "ui.trackSelectionFollowsEvents").at("preference") == true);
	CHECK(setting(client, "ui.trackSelectionFollowsEvents") == false);
}

TEST_CASE("ASIO Latency Compensation Active by Default is a preference, on by default and saved", "[unit]")
{
	const test::TempDir dir;
	{
		engine::Engine engine(audio::makeBackends(), dir.path());
		engine::Client client(engine);
		const Json list = run(client, "settings.list");
		CHECK(entryOf(list, "midi.latencyCompensationDefault").at("preference") == true);
		CHECK(entryOf(list, "midi.latencyCompensationDefault").at("schema").at("type") == "boolean");
		CHECK(setting(client, "midi.latencyCompensationDefault") == true);
		CHECK(run(client, "settings.set", {{"key", "midi.latencyCompensationDefault"}, {"value", false}}).at("value") ==
			false);
	}
	engine::Engine restarted(audio::makeBackends(), dir.path());
	engine::Client again(restarted);
	CHECK(setting(again, "midi.latencyCompensationDefault") == false);
}

TEST_CASE("the preferences dialog shows ASIO Latency Compensation Active by Default on Record > MIDI", "[ui]")
{
	// Reference manual p. 1616.
	test::UiApp app({1000, 760});
	openDialog(app);
	page(app, "record-midi");
	REQUIRE(checked(app, "#pref-midi-latencyCompensationDefault"));
	click(app, "#pref-midi-latencyCompensationDefault");
	CHECK(!checked(app, "#pref-midi-latencyCompensationDefault"));
	click(app, "#preferences-ok");
	REQUIRE(closed(app));
	CHECK(app.call("settings.get", {{"key", "midi.latencyCompensationDefault"}}).at("value") == false);
	const Json midi = app.call("track.add", {{"type", "midi"}});
	CHECK(midi.at("channel").at("latencyCompensation") == false);
	const Json instrument = app.call("track.add", {{"type", "instrument"}});
	CHECK(instrument.at("channel").at("latencyCompensation") == false);
}

TEST_CASE("the event display's preferences are user settings with their defaults and limits", "[unit]")
{
	// Reference manual pp. 1603-1604, 1607 (#1313): what the event display shows of events and parts.
	const test::TempDir dir;
	engine::Engine engine(audio::makeBackends(), dir.path());
	engine::Client client(engine);
	const Json defaults = {{"ui.showEventNames", true}, {"ui.hideTruncatedEventNames", false},
		{"ui.highlightSelectedEventBorders", false}, {"ui.eventOpacity", 100}, {"ui.smallestTrackHeightForData", 20},
		{"ui.smallestTrackHeightForName", 28}, {"ui.appendClipName", false}, {"ui.waveformBrightness", 50},
		{"ui.partDataMode", "lines"}, {"ui.showControllers", true}, {"ui.noteBrightness", 50},
		{"ui.controllerBrightness", 50}};
	const Json list = run(client, "settings.list");
	for (const auto& [key, value] : defaults.items())
	{
		INFO(key);
		CHECK(setting(client, key) == value);
		CHECK(entryOf(list, key).at("preference") == true);
	}
	// Percentages from 0 to 100, heights from 0 to 400 dp, and the part data modes there are: Off, Lines and Scores.
	for (const char* key : {"ui.eventOpacity", "ui.waveformBrightness", "ui.noteBrightness", "ui.controllerBrightness"})
	{
		INFO(key);
		CHECK_THAT(reject(client, "settings.set", {{"key", key}, {"value", 101}}), ContainsSubstring(key));
		CHECK_THAT(reject(client, "settings.set", {{"key", key}, {"value", -1}}), ContainsSubstring(key));
	}
	for (const char* key : {"ui.smallestTrackHeightForData", "ui.smallestTrackHeightForName"})
	{
		INFO(key);
		CHECK_THAT(reject(client, "settings.set", {{"key", key}, {"value", 401}}), ContainsSubstring(key));
	}
	CHECK(entryOf(list, "ui.partDataMode").at("schema").at("enum") == Json::array({"off", "lines", "scores"}));
	CHECK_THAT(reject(client, "settings.set", {{"key", "ui.partDataMode"}, {"value", "bars"}}),
		ContainsSubstring("ui.partDataMode"));
	run(client, "settings.set", {{"key", "ui.partDataMode"}, {"value", "scores"}});
	CHECK(setting(client, "ui.partDataMode") == "scores");
	run(client, "settings.set", {{"values", {{"ui.partDataMode", "off"}, {"ui.noteBrightness", 80}}}});
	CHECK(setting(client, "ui.partDataMode") == "off");
	CHECK(setting(client, "ui.noteBrightness") == 80);
}

TEST_CASE("preference presets are saved, renamed and removed in the user settings", "[unit]")
{
	// Reference manual pp. 1593-1595: presets of complete or partial preferences.
	const test::TempDir dir;
	engine::Engine engine(audio::makeBackends(), dir.path());
	engine::Client client(engine);
	const Json mixing = {{"audio.mutePreSends", true}, {"ui.folderData", "never"}};
	run(client, "preferences.savePreset", {{"name", "Mixing"}, {"values", mixing}});
	CHECK(setting(client, "preferences.presets") == Json({{"Mixing", mixing}}));
	CHECK(changes(client) == Json::array({{{"values", {{"preferences.presets", {{"Mixing", mixing}}}}}}}));
	// Saving it changes no preference.
	CHECK(setting(client, "audio.mutePreSends") == false);

	// Values must be preferences that fit their settings: settings.list says which settings are preferences.
	const Json list = run(client, "settings.list");
	CHECK(entryOf(list, "audio.mutePreSends").at("preference") == true);
	CHECK(entryOf(list, "preferences.presets").at("preference") == false);
	CHECK_THAT(reject(client, "preferences.savePreset", {{"name", "x"}, {"values", {{"ui.zoom", 1}}}}),
		ContainsSubstring("ui.zoom"));
	CHECK_THAT(reject(client, "preferences.savePreset", {{"name", "x"}, {"values", {{"ui.scale", 40}}}}),
		ContainsSubstring("ui.scale"));
	// A user setting that isn't a preference, such as one Studio Setup or the layout has, stays out of presets.
	CHECK_THAT(reject(client, "preferences.savePreset", {{"name", "x"}, {"values", {{"audio.device", "dummy"}}}}),
		ContainsSubstring("audio.device"));
	CHECK_THAT(reject(client, "preferences.savePreset", {{"name", "x"}, {"values", {{"ui.layout", Json::object()}}}}),
		ContainsSubstring("ui.layout"));
	CHECK_THAT(reject(client, "preferences.savePreset",
				   {{"name", "x"}, {"values", {{"preferences.presets", Json::object()}}}}),
		ContainsSubstring("preferences.presets"));
	CHECK_THAT(reject(client, "preferences.savePreset", {{"name", ""}, {"values", mixing}}), ContainsSubstring("name"));

	// A preset of the same name is replaced.
	const Json partial = {{"ui.scale", 1.5}};
	run(client, "preferences.savePreset", {{"name", "Big"}, {"values", partial}});
	run(client, "preferences.savePreset", {{"name", "Big"}, {"values", {{"ui.scale", 2.0}}}});
	CHECK(setting(client, "preferences.presets").at("Big") == Json({{"ui.scale", 2.0}}));

	run(client, "preferences.renamePreset", {{"name", "Mixing"}, {"newName", "Mix"}});
	CHECK(setting(client, "preferences.presets") == Json({{"Big", {{"ui.scale", 2.0}}}, {"Mix", mixing}}));
	CHECK_THAT(
		reject(client, "preferences.renamePreset", {{"name", "Mix"}, {"newName", "Big"}}), ContainsSubstring("Big"));
	CHECK_THAT(reject(client, "preferences.renamePreset", {{"name", "Mixing"}, {"newName", "Other"}}),
		ContainsSubstring("Mixing"));
	run(client, "preferences.removePreset", {{"name", "Big"}});
	CHECK(setting(client, "preferences.presets") == Json({{"Mix", mixing}}));
	CHECK_THAT(reject(client, "preferences.removePreset", {{"name", "Big"}}), ContainsSubstring("Big"));

	// A preset applies with settings.set, all of its values in one write; the next start still has it.
	run(client, "settings.set", {{"values", setting(client, "preferences.presets").at("Mix")}});
	CHECK(setting(client, "ui.folderData") == "never");
	engine::Engine restarted(audio::makeBackends(), dir.path());
	engine::Client again(restarted);
	CHECK(setting(again, "preferences.presets") == Json({{"Mix", mixing}}));
}

TEST_CASE("the preferences dialog shows every preference and nothing else", "[ui]")
{
	test::UiApp app({1000, 760});
	openDialog(app);
	std::set<std::string> shown;
	for (const Json& control : elements(app, ".preference"))
		shown.insert(control.at("attributes").at("setting").get<std::string>());

	// The definitions say which settings are preferences; the ones that aren't have a place of their own in the UI,
	// where the user changes them, or the UI keeps them.
	std::set<std::string> defined;
	for (const engine::settings::Definition& definition : engine::settings::userFormat().definitions)
		defined.insert(definition.key);
	for (const std::string& key : shown)
	{
		INFO(key);
		CHECK(defined.count(key) == 1);
	}
	for (const engine::settings::Definition& definition : engine::settings::userFormat().definitions)
	{
		INFO(definition.key);
		const bool onAPage = shown.count(definition.key) == 1;
		CHECK(onAPage == definition.preference);
	}
	CHECK(shown.size() > 20);
}

TEST_CASE("the preferences dialog shows each preference and changes it through the engine", "[ui]")
{
	test::UiApp app({1000, 760});
	const Json before = app.call("settings.list");
	openDialog(app);
	CHECK(text(app, "#page-editing .page-title") == "Editing");
	CHECK(checked(app, "#pref-ui-removeTracksWarning"));
	CHECK(element(app, "#pref-editing-defaultTimeBase").at("value") == "musical");
	CHECK(element(app, "#pref-project-autoSaveInterval").at("value") == "15");
	page(app, "midi");
	CHECK(!checked(app, "#pref-midi-resetOnStop"));
	CHECK(!checked(app, "#pref-midi-neverResetChasedControllers"));

	// Every control of every page, changed: a check box clicked, another choice, a number at its minimum (or maximum
	// if it is there already).
	std::set<std::string> changed;
	for (const Json& item : elements(app, "#preferences-pages listitem"))
	{
		const std::string id = item.at("attributes").at("value").get<std::string>();
		page(app, id);
		for (const Json& control : elements(app, "#page-" + id + " .preference"))
		{
			const std::string selector = "#" + control.at("id").get<std::string>();
			const std::string key = control.at("attributes").at("setting").get<std::string>();
			const std::string tag = control.at("tag").get<std::string>();
			const std::string kind = control.value("attributes", Json::object()).value("type", "");
			const Json schema = entryOf(before, key).at("schema");
			const bool number = schema.contains("minimum") && schema.contains("maximum");
			// A control that is neither a check box, a choice, nor a field of text or numbers can't change its
			// setting here, such as the meter color handles' level: it stays as it is.
			if (kind != "checkbox" && tag != "select" && schema.at("type") != "string" && !number)
				continue;
			INFO(selector);
			changed.insert(key);
			if (kind == "checkbox")
			{
				const bool was = checked(app, selector);
				click(app, selector);
				CHECK(checked(app, selector) != was);
			}
			else if (tag == "select")
			{
				const Json was = control.at("value");
				const auto chooseAndConfirm = [&](int down)
				{
					choose(app, selector, down);
					if (!elements(app, "#confirm-dialog").empty())
						confirm(app, "#confirm-ok"); // another action of the tool had the keys
				};
				chooseAndConfirm(1);
				if (element(app, selector).at("value") == was)
					chooseAndConfirm(-1); // it was the last choice
				CHECK(element(app, selector).at("value") != was);
			}
			else if (schema.at("type") == "string")
			{
				type(app, selector, "Changed <&\">"); // the field's value attribute keeps what RML would read
			}
			else
			{
				const std::string minimum = schema.at("minimum").dump();
				const std::string value = control.at("value") == minimum ? schema.at("maximum").dump() : minimum;
				type(app, selector, value);
			}
		}
	}
	CHECK(changed.size() > 20);
	click(app, "#preferences-ok");
	CHECK(closed(app));
	for (const std::string& key : changed)
	{
		INFO(key);
		CHECK(app.call("settings.get", {{"key", key}}).at("value") != entryOf(before, key).at("value"));
	}

	// The dialog shows the values the engine has now.
	openDialog(app);
	CHECK(!checked(app, "#pref-ui-removeTracksWarning"));
	CHECK(element(app, "#pref-project-autoSaveInterval").at("value") == "1");
	CHECK(element(app, "#pref-audio-broadcastDescription").at("value") == "Changed <&\">"); // #580
}

TEST_CASE("Open Last Project on Startup is a preference, off by default and saved in the settings file", "[unit]")
{
	const test::TempDir dir;
	{
		engine::Engine engine(audio::makeBackends(), dir.path());
		engine::Client client(engine);
		const Json list = run(client, "settings.list");
		CHECK(entryOf(list, "project.openLastProjectOnStartup").at("preference") == true);
		CHECK(entryOf(list, "project.openLastProjectOnStartup").at("schema").at("type") == "boolean");
		CHECK(entryOf(list, "project.openLastProjectOnStartup").at("default") == false);
		CHECK(setting(client, "project.openLastProjectOnStartup") == false);
		CHECK(run(client, "settings.set", {{"key", "project.openLastProjectOnStartup"}, {"value", true}}).at("value") ==
			true);
		CHECK(setting(client, "project.openLastProjectOnStartup") == true);
	}
	{
		engine::Engine engine(audio::makeBackends(), dir.path());
		engine::Client client(engine);
		CHECK(setting(client, "project.openLastProjectOnStartup") == true);
	}
}

TEST_CASE("the General page shows and changes Open Last Project on Startup", "[ui]")
{
	test::UiApp app({1000, 760});
	openDialog(app);
	page(app, "general");
	CHECK(!checked(app, "#pref-project-openLastProjectOnStartup"));
	click(app, "#pref-project-openLastProjectOnStartup");
	CHECK(checked(app, "#pref-project-openLastProjectOnStartup"));
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "project.openLastProjectOnStartup"}}).at("value") == true);
	openDialog(app);
	page(app, "general");
	CHECK(checked(app, "#pref-project-openLastProjectOnStartup"));
	click(app, "#preferences-cancel");
	CHECK(closed(app));
}

TEST_CASE("the General page shows and changes Run Setup on Create New Project", "[ui]")
{
	test::UiApp app({1000, 760});
	openDialog(app);
	page(app, "general");
	CHECK(!checked(app, "#pref-project-runSetupOnCreateNewProject"));
	click(app, "#pref-project-runSetupOnCreateNewProject");
	CHECK(checked(app, "#pref-project-runSetupOnCreateNewProject"));
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "project.runSetupOnCreateNewProject"}}).at("value") == true);
	openDialog(app);
	page(app, "general");
	CHECK(checked(app, "#pref-project-runSetupOnCreateNewProject"));
	click(app, "#preferences-cancel");
	CHECK(closed(app));
}

TEST_CASE("the preferences dialog's Apply, Cancel and Defaults", "[ui]")
{
	test::UiApp app({1000, 760});
	openDialog(app);
	page(app, "general");
	type(app, "#pref-project-autoSaveFiles", "9");
	click(app, "#preferences-apply");
	CHECK(open(app)); // Apply keeps the dialog open
	CHECK(app.call("settings.get", {{"key", "project.autoSaveFiles"}}).at("value") == 9);

	// Cancel drops what changed since.
	type(app, "#pref-project-autoSaveFiles", "3");
	click(app, "#preferences-cancel");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "project.autoSaveFiles"}}).at("value") == 9);

	// Defaults puts the page's preferences, and only those, back to their defaults, which OK then sends.
	app.call("settings.set", {{"key", "audio.mutePreSends"}, {"value", true}});
	openDialog(app);
	page(app, "general");
	click(app, "#preferences-defaults");
	CHECK(element(app, "#pref-project-autoSaveFiles").at("value") == "5");
	CHECK(app.call("settings.get", {{"key", "project.autoSaveFiles"}}).at("value") == 9); // not yet
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "project.autoSaveFiles"}}).at("value") == 5);
	CHECK(app.call("settings.get", {{"key", "audio.mutePreSends"}}).at("value") == true);

	// What the engine refuses keeps the dialog open with the message, and changes nothing.
	openDialog(app);
	page(app, "general");
	type(app, "#pref-project-autoSaveFiles", "500");
	type(app, "#pref-project-autoSaveInterval", "30");
	click(app, "#preferences-ok");
	CHECK(open(app));
	CHECK_THAT(text(app, "#preferences-message"), ContainsSubstring("project.autoSaveFiles"));
	CHECK(app.call("settings.get", {{"key", "project.autoSaveInterval"}}).at("value") == 15);
	type(app, "#pref-project-autoSaveFiles", "many");
	click(app, "#preferences-ok");
	CHECK(open(app));
	CHECK_THAT(text(app, "#preferences-message"), ContainsSubstring("Maximum Number of Auto Save Files"));
}

TEST_CASE("Enter in a preference's field applies the dialog and closes it", "[ui]")
{
	// The dialog's Enter clicks its button.primary (ui/popupwidgets.cpp), which is the OK button.
	test::UiApp app({1000, 760});
	openDialog(app);
	page(app, "general");
	REQUIRE(shown(app, "#pref-project-autoSaveFiles") == "5");
	type(app, "#pref-project-autoSaveFiles", "9");
	app.ui().key(std::nullopt, "Return");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "project.autoSaveFiles"}}).at("value") == 9);
}

TEST_CASE("the preferences dialog's preferences take effect", "[ui]")
{
	test::UiApp app({1000, 760});

	// Default Track Time Type (p. 1595): new tracks are linear.
	openDialog(app);
	choose(app, "#pref-editing-defaultTimeBase", 1); // Time Linear
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("track.add", {{"type", "audio"}}).at("track").at("timeBase") == "linear");

	// Drag Delay (p. 256): the setting takes the value typed.
	openDialog(app);
	CHECK(element(app, "#pref-editing-dragDelay").at("value") == "200");
	type(app, "#pref-editing-dragDelay", "350");
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "editing.dragDelay"}}).at("value") == 350);

	// The tool modifiers (p. 1601): the event display reads them.
	openDialog(app);
	page(app, "editing-tool-modifiers");
	CHECK(element(app, "#pref-tool-dragDrop-copy").at("value") == "alt");
	CHECK(element(app, "#pref-tool-dragDrop-constraintDirection").at("value") == "ctrl");
	CHECK(element(app, "#pref-tool-select-slipContent").at("value") == "ctrl+alt");
	choose(app, "#pref-tool-dragDrop-copy", -1); // ctrl, which Constraint Direction has
	confirm(app, "#confirm-ok");
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "ui.toolModifiers"}}).at("value") ==
		Json({{"dragDrop.copy", "ctrl"}, {"dragDrop.constraintDirection", ""}}));

	// The MIDI filter's Record section (p. 1613): recording leaves out what it filters.
	openDialog(app);
	page(app, "midi-filter");
	click(app, "#pref-filter-type-programs");
	click(app, "#pref-filter-thru-pitchBend");
	click(app, "#pref-filter-channel-10");
	choose(app, "#preferences-filter-controller", 7); // CC 7
	click(app, "#preferences-filter-add");
	CHECK(elements(app, "#preferences-filter-controllers listitem").size() == 1);
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "midi.recordFilter"}}).at("value") ==
		Json({{"types", {"programs"}}, {"channels", {10}}, {"controllers", {7}}}));
	// SysEx isn't echoed by default (p. 1256).
	CHECK(app.call("settings.get", {{"key", "midi.thruFilter"}}).at("value") ==
		Json({{"types", {"pitchBend", "sysEx"}}}));
	openDialog(app);
	page(app, "midi-filter");
	click(app, "#preferences-filter-controllers listitem");
	click(app, "#preferences-filter-remove");
	click(app, "#pref-filter-type-programs");
	click(app, "#pref-filter-thru-pitchBend");
	click(app, "#pref-filter-thru-sysEx");
	click(app, "#pref-filter-channel-10");
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "midi.recordFilter"}}).at("value") == Json::object());
	CHECK(app.call("settings.get", {{"key", "midi.thruFilter"}}).at("value") == Json::object());

	// The theme (User Interface): the UI switches to it.
	openDialog(app);
	page(app, "user-interface");
	CHECK(element(app, "#pref-ui-theme").at("value") == "gnubase");
	choose(app, "#pref-ui-theme", -1); // Dark, before GNUbase
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "ui.theme"}}).at("value") == "dark");
	CHECK(app.waitUntil([&app] { return app.shell().theme() == "dark"; }));
}

TEST_CASE("the Maximum Undo Steps preference limits the history", "[ui]")
{
	test::UiApp app({1000, 760});
	for (int i = 0; i < 4; ++i)
		app.call("track.add", {{"type", "audio"}});
	openDialog(app);
	page(app, "general");
	REQUIRE(shown(app, "#pref-editing-maxUndoSteps") == "0");
	type(app, "#pref-editing-maxUndoSteps", "2");
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "editing.maxUndoSteps"}}).at("value") == 2);
	Json history = app.call("history.get");
	CHECK(history.at("maxSteps") == 2);
	CHECK(history.at("steps").size() == 2);
	CHECK(history.at("position") == 2);

	// history.set changes the same preference, which the dialog shows.
	app.call("history.set", {{"maxSteps", 4}});
	openDialog(app);
	page(app, "general");
	CHECK(shown(app, "#pref-editing-maxUndoSteps") == "4");
	click(app, "#preferences-cancel");
	CHECK(closed(app));
}

TEST_CASE("the MIDI file export options are preferences, saved and restored", "[integration]")
{
	const test::TempDir dir;
	const Json defaults = {{"midi.exportType0", false}, {"midi.exportResolution", 480},
		{"midi.exportLocatorRange", false}, {"midi.exportMarkers", true}, {"midi.exportInspectorPatch", true},
		{"midi.exportInspectorVolumePan", true}, {"midi.exportAutomation", true}, {"midi.exportInserts", true},
		{"midi.exportSends", true}, {"midi.exportDelay", true}};
	const Json changed = {{"midi.exportType0", true}, {"midi.exportResolution", 960}, {"midi.exportLocatorRange", true},
		{"midi.exportMarkers", false}, {"midi.exportInspectorPatch", false}, {"midi.exportInspectorVolumePan", false},
		{"midi.exportAutomation", false}, {"midi.exportInserts", false}, {"midi.exportSends", false},
		{"midi.exportDelay", false}};
	{
		engine::Engine engine(audio::makeBackends(), dir.path());
		engine::Client client(engine);
		const Json list = run(client, "settings.list");
		for (const auto& [key, value] : defaults.items())
		{
			INFO(key);
			CHECK(entryOf(list, key).at("preference") == true);
			CHECK(setting(client, key) == value);
		}
		CHECK_THAT(reject(client, "settings.set", {{"key", "midi.exportResolution"}, {"value", 23}}),
			ContainsSubstring("midi.exportResolution"));
		CHECK_THAT(reject(client, "settings.set", {{"key", "midi.exportResolution"}, {"value", 961}}),
			ContainsSubstring("midi.exportResolution"));
		run(client, "settings.set", {{"values", changed}});
		for (const auto& [key, value] : changed.items())
		{
			INFO(key);
			CHECK(setting(client, key) == value);
		}
	}
	{
		engine::Engine engine(audio::makeBackends(), dir.path());
		engine::Client client(engine);
		for (const auto& [key, value] : changed.items())
		{
			INFO(key);
			CHECK(setting(client, key) == value);
		}
	}
}

TEST_CASE("the MIDI File preferences page shows and changes the export options", "[ui]")
{
	test::UiApp app({1000, 760});
	openDialog(app);
	page(app, "midi-midi-file");
	CHECK(shown(app, "#pref-midi-exportResolution") == "480");
	CHECK(!checked(app, "#pref-midi-exportType0"));
	CHECK(checked(app, "#pref-midi-exportMarkers"));
	CHECK(checked(app, "#pref-midi-exportInspectorPatch"));
	type(app, "#pref-midi-exportResolution", "96");
	click(app, "#pref-midi-exportType0");
	click(app, "#pref-midi-exportAutomation");
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "midi.exportResolution"}}).at("value") == 96);
	CHECK(app.call("settings.get", {{"key", "midi.exportType0"}}).at("value") == true);
	CHECK(app.call("settings.get", {{"key", "midi.exportAutomation"}}).at("value") == false);
}

TEST_CASE("the Maximum Undo Steps preference is saved in the settings file", "[integration]")
{
	const test::TempDir dir;
	{
		engine::Engine engine(gnubase::audio::makeBackends(), dir.path());
		engine::Client client(engine);
		run(client, "settings.set", {{"key", "editing.maxUndoSteps"}, {"value", 2}});
		for (int i = 0; i < 3; ++i)
			run(client, "track.add", {{"type", "audio"}});
		CHECK(run(client, "history.get").at("steps").size() == 2);
	}
	{
		engine::Engine engine(gnubase::audio::makeBackends(), dir.path());
		engine::Client client(engine);
		CHECK(run(client, "settings.get", {{"key", "editing.maxUndoSteps"}}).at("value") == 2);
		CHECK(run(client, "history.get").at("maxSteps") == 2);
		for (int i = 0; i < 3; ++i)
			run(client, "track.add", {{"type", "audio"}});
		CHECK(run(client, "history.get").at("steps").size() == 2);
	}
}

TEST_CASE("Run Setup on Create New Project is a preference, off by default and saved in the settings file", "[unit]")
{
	const test::TempDir dir;
	{
		engine::Engine engine(audio::makeBackends(), dir.path());
		engine::Client client(engine);
		const Json list = run(client, "settings.list");
		CHECK(entryOf(list, "project.runSetupOnCreateNewProject").at("preference") == true);
		CHECK(entryOf(list, "project.runSetupOnCreateNewProject").at("schema").at("type") == "boolean");
		CHECK(entryOf(list, "project.runSetupOnCreateNewProject").at("default") == false);
		CHECK(setting(client, "project.runSetupOnCreateNewProject") == false);
		CHECK(
			run(client, "settings.set", {{"key", "project.runSetupOnCreateNewProject"}, {"value", true}}).at("value") ==
			true);
		CHECK(setting(client, "project.runSetupOnCreateNewProject") == true);
	}
	{
		engine::Engine engine(audio::makeBackends(), dir.path());
		engine::Client client(engine);
		CHECK(setting(client, "project.runSetupOnCreateNewProject") == true);
	}
}

TEST_CASE("the preferences dialog saves, chooses, renames and deletes preference presets", "[ui]")
{
	test::UiApp app({1000, 760});
	openDialog(app);
	CHECK(element(app, "#preferences-preset").at("value") == "");
	// A preset holds what the dialog shows, applied or not.
	page(app, "general");
	type(app, "#pref-project-autoSaveFiles", "8");
	type(app, "#preferences-preset-name", "Whole");
	click(app, "#preferences-save-preset");
	const Json presets = app.call("settings.get", {{"key", "preferences.presets"}}).at("value");
	REQUIRE(presets.contains("Whole"));
	CHECK(presets.at("Whole").at("project.autoSaveFiles") == 8);
	CHECK(presets.at("Whole").contains("ui.removeTracksWarning")); // every page
	CHECK(element(app, "#preferences-preset").at("value") == "Whole");

	// Save marked preferences only: the pages marked in the Save column.
	click(app, "#preferences-marked-only");
	click(app, "#save-general");
	type(app, "#preferences-preset-name", "General");
	click(app, "#preferences-save-preset");
	CHECK(app.call("settings.get", {{"key", "preferences.presets"}}).at("value").at("General") ==
		Json({{"editing.maxUndoSteps", 0}, {"project.autoSave", true}, {"project.autoSaveFiles", 8},
			{"project.autoSaveInterval", 15}, {"project.embedMedia", false},
			{"project.openLastProjectOnStartup", false}, {"project.runSetupOnCreateNewProject", false},
			{"ui.language", "en"}}));
	click(app, "#preferences-cancel");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "project.autoSaveFiles"}}).at("value") == 5);

	// Choosing a preset puts its values into the dialog; OK applies them.
	app.call("settings.set", {{"key", "audio.mutePreSends"}, {"value", true}});
	openDialog(app);
	choose(app, "#preferences-preset", 1); // General, after No Preset
	CHECK(element(app, "#preferences-preset").at("value") == "General");
	page(app, "general");
	CHECK(element(app, "#pref-project-autoSaveFiles").at("value") == "8");
	page(app, "audio");
	CHECK(checked(app, "#pref-audio-mutePreSends")); // a partial preset leaves the others as they are
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "project.autoSaveFiles"}}).at("value") == 8);

	// Rename and Delete act on the chosen preset.
	openDialog(app);
	choose(app, "#preferences-preset", 2); // Whole, after General
	type(app, "#preferences-preset-name", "Whole Set");
	click(app, "#preferences-rename-preset");
	CHECK(app.call("settings.get", {{"key", "preferences.presets"}}).at("value").contains("Whole Set"));
	CHECK(element(app, "#preferences-preset").at("value") == "Whole Set");
	click(app, "#preferences-delete-preset");
	CHECK(app.call("settings.get", {{"key", "preferences.presets"}}).at("value") ==
		Json({{"General",
			{{"editing.maxUndoSteps", 0}, {"project.autoSave", true}, {"project.autoSaveFiles", 8},
				{"project.autoSaveInterval", 15}, {"project.embedMedia", false},
				{"project.openLastProjectOnStartup", false}, {"project.runSetupOnCreateNewProject", false},
				{"ui.language", "en"}}}}));
	CHECK(element(app, "#preferences-preset").at("value") == "");

	// Delete without a chosen preset says why and leaves the name field alone.
	type(app, "#preferences-preset-name", "Whole Set");
	click(app, "#preferences-delete-preset");
	CHECK_THAT(text(app, "#preferences-message"), ContainsSubstring("no preferences preset"));
	CHECK(shown(app, "#preferences-preset-name") == "Whole Set");
}

TEST_CASE("the preferences dialog shows settings that change while it is open", "[ui]")
{
	test::UiApp app({1000, 760});
	openDialog(app);
	page(app, "general");
	REQUIRE(shown(app, "#pref-project-autoSaveFiles") == "5");
	type(app, "#pref-project-autoSaveInterval", "30"); // an edit the dialog hasn't sent

	// A script or an MCP client changes a preference: the dialog follows it and keeps the edit.
	app.call("settings.set", {{"key", "project.autoSaveFiles"}, {"value", 7}});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#pref-project-autoSaveFiles") == "7"; }));
	CHECK(shown(app, "#pref-project-autoSaveInterval") == "30");

	// What it shows for a setting nobody changed stays what the engine has.
	app.call("settings.set", {{"key", "project.autoSaveInterval"}, {"value", 45}});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#pref-project-autoSaveInterval") == "45"; }));
	CHECK(shown(app, "#pref-project-autoSaveFiles") == "7");

	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "project.autoSaveFiles"}}).at("value") == 7);
	CHECK(app.call("settings.get", {{"key", "project.autoSaveInterval"}}).at("value") == 45);
}

TEST_CASE("OK and Apply leave alone the settings nobody changed in the dialog", "[ui]")
{
	test::UiApp app({1000, 760});
	// A number its field can't show exactly, lists in another order than the page fills them in, and a tool
	// modifier override: nothing of it is a change, so OK sends nothing and the engine keeps what it has.
	const double seconds = 0.12345678901234567;
	const Json filter = Json{{"types", {"programs", "notes"}}, {"channels", {10, 3}}, {"controllers", {7, 1}}};
	const Json modifiers = Json{{"select.splitEvent", ""}};
	app.call("settings.set",
		{{"values",
			{{"audio.preRecordSeconds", seconds}, {"midi.recordFilter", filter}, {"ui.toolModifiers", modifiers}}}});

	openDialog(app);
	page(app, "record-audio");
	CHECK_THAT(shown(app, "#pref-audio-preRecordSeconds"), ContainsSubstring("0.1234567890123"));
	page(app, "midi-filter");
	CHECK(checked(app, "#pref-filter-type-programs"));
	CHECK(checked(app, "#pref-filter-type-notes"));
	CHECK(checked(app, "#pref-filter-channel-3"));
	CHECK(checked(app, "#pref-filter-channel-10"));
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "audio.preRecordSeconds"}}).at("value") == seconds);
	CHECK(app.call("settings.get", {{"key", "midi.recordFilter"}}).at("value") == filter);
	CHECK(app.call("settings.get", {{"key", "ui.toolModifiers"}}).at("value") == modifiers);
}

TEST_CASE("the tool modifiers page keeps the overrides it doesn't show", "[ui]")
{
	// An action a newer GNUbase added can have modifiers in ui.toolModifiers that the page doesn't list; OK and
	// Apply keep them, since the page only shows part of the setting.
	const test::TempDir folder;
	const std::filesystem::path resources =
		test::patchedResources(folder.path(), "preferences.rml", "table.sort(actions)",
			"table.sort(actions) for at = #actions, 1, -1 do if actions[at] == \"select.splitEvent\" then "
			"table.remove(actions, at) end end");
	test::UiApp app({1000, 760}, resources);
	const Json modifiers = Json{{"select.splitEvent", ""}};
	app.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", modifiers}});

	openDialog(app);
	page(app, "editing-tool-modifiers");
	REQUIRE(elements(app, "#pref-tool-select-splitEvent").empty()); // the page doesn't list it
	REQUIRE_FALSE(elements(app, "#pref-tool-dragDrop-copy").empty());
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "ui.toolModifiers"}}).at("value") == modifiers);
}

TEST_CASE("a settings change while the tool modifiers question is open keeps the answer and the page", "[ui]")
{
	// The dialog follows settings.changed while it is open, and the Tool Modifiers page asks before an action
	// takes the keys another action of its tool has (p. 1602). A change that renders the page again while the
	// question is up replaces its controls: the answer must reach the new ones, and Cancel must not put back keys
	// the engine has changed since.
	test::UiApp app({1000, 760});
	openDialog(app);
	page(app, "editing-tool-modifiers");
	const std::string copy = "#pref-tool-dragDrop-copy";             // Copy: alt
	const std::string sharedCopy = "#pref-tool-dragDrop-sharedCopy"; // Shared Copy: alt+shift
	REQUIRE(shown(app, copy) == "alt");
	REQUIRE(shown(app, sharedCopy) == "alt+shift");

	// The list moves Shared Copy onto Copy's Alt, which asks; the list keeps that choice until it has an answer.
	// The choices are None, Ctrl, Alt, Shift, Ctrl-Alt, Ctrl-Shift, Alt-Shift, Ctrl-Alt-Shift, so Alt-Shift is four
	// steps above Alt, and none of the three in between is another Drag & Drop action's keys.
	click(app, sharedCopy);
	for (int step = 0; step < 4; ++step)
		press(app, "Up");
	REQUIRE(shown(app, sharedCopy) == "alt");
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#confirm-dialog").empty(); }));

	// A script changes the setting the page shows, so the page renders again while the question is up.
	app.call("settings.set",
		{{"key", "ui.toolModifiers"},
			{"value", Json{{"dragDrop.sharedCopy", "ctrl"}, {"dragDrop.constraintDirection", ""}}}});
	REQUIRE(app.waitUntil([&] { return shown(app, sharedCopy) == "ctrl"; }));
	REQUIRE(!elements(app, "#confirm-dialog").empty()); // the question is still there

	// Cancel leaves the page at what the engine has now, not at the Alt-Shift the question was about.
	confirm(app, "#confirm-cancel");
	CHECK(shown(app, sharedCopy) == "ctrl");
	CHECK(shown(app, copy) == "alt");

	// Replace still answers a question, on the controls the render made: Copy takes the keys, Shared Copy goes
	// without any.
	click(app, "#pref-tool-assign-dragDrop-copy", {"ctrl"});
	confirm(app, "#confirm-ok");
	CHECK(shown(app, copy) == "ctrl");
	CHECK(shown(app, sharedCopy) == "");

	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "ui.toolModifiers"}}).at("value") ==
		Json({{"dragDrop.copy", "ctrl"}, {"dragDrop.sharedCopy", ""}, {"dragDrop.constraintDirection", ""}}));
}

TEST_CASE("the theme list carries the names the UI shows for the themes", "[ui]")
{
	test::UiApp app({1000, 760});
	// Each theme's manifest carries its name, so that no document has to name a theme (docs/features/themes.md).
	const std::optional<std::string> error = app.lua().run(
		"local names = {}\n"
		"for _, theme in ipairs(gnubase.ui.themes().themes) do\n"
		"\tnames[theme.id] = theme.name\n"
		"end\n"
		"for id, name in pairs({gnubase = 'GNUbase', dark = 'Dark', light = 'Light', ['high-contrast'] = 'High "
		"Contrast'}) do\n"
		"\tif names[id] ~= name then\n"
		"\t\terror(id .. ' is shown as ' .. tostring(names[id]))\n"
		"\tend\n"
		"end",
		"themes");
	INFO(error.value_or(""));
	CHECK(!error.has_value());
}

TEST_CASE("Metering - Appearance edits each scale's meter color handles, which the page shows as the meters draw them",
	"[ui]")
{
	// Reference manual pp. 467-468 and 1614 (#2024): the color handles of a scale, each a level with the colors
	// below and above it: Add and Alt-click add handles, Remove and Ctrl-click remove them, a level is typed,
	// dragged or nudged, and a color is picked; Apply stores the scale's handles in the user setting.
	test::UiApp app({1200, 800});
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	openDialog(app);
	page(app, "metering-appearance");
	const auto handles = [&app] { return app.call("settings.get", Json{{"key", "meter.colorHandles"}}).at("value"); };
	CHECK(handles() == Json::object());
	const auto markers = [&app] { return elements(app, "#meter-colors-meter .meter-handle:not(.off)"); };
	const auto level = [&markers](size_t index)
	{ return markers().at(index).at("attributes").at("level").get<std::string>(); };
	const auto marked = [&markers](size_t index)
	{
		const Json classes = markers().at(index).value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "selected") != classes.end();
	};
	// The page's meter, which shows the colors as the meters do.
	const auto preview = [&app]() -> Rml::Element*
	{
		for (int i = 0; i < app.main().context().GetNumDocuments(); ++i)
			if (Rml::Element* found = app.main().context().GetDocument(i)->QuerySelector("#meter-colors-preview"))
				return found;
		return nullptr;
	};

	// The scales that the meters draw (p. 534), +3 dB Digital first: it is the channel meters' (p. 467). Nothing is
	// edited yet, so the page's meter draws the theme's fill.
	REQUIRE(element(app, "#meter-colors-scale").at("options").size() == 11);
	CHECK(shown(app, "#meter-colors-scale") == "digital3");
	REQUIRE(preview() != nullptr);
	CHECK(!preview()->IsClassSet("colored"));

	// Add puts a handle at the top of the meter (p. 1614), selected, in the first of the setting's default colors.
	click(app, "#meter-colors-add");
	REQUIRE(markers().size() == 1);
	CHECK(level(0) == "3");
	CHECK(marked(0));
	CHECK(element(app, "#meter-colors-upper").at("attributes").at("value") == "#3fae4f");
	CHECK(element(app, "#meter-colors-lower").at("attributes").at("value") == "#3fae4f");
	REQUIRE(app.waitUntil([&preview] { return preview() != nullptr && preview()->IsClassSet("colored"); }));
	// The page edits the dialog's copy: the setting has the handles once Apply sent them.
	CHECK(handles() == Json::object());

	// The level typed into the field, and the arrow keys (p. 467): a decibel at a time, five with Shift.
	type(app, "#meter-colors-level", "-6");
	// A click outside the field takes what was typed: Enter would close the dialog, as OK does.
	click(app, "#page-metering-appearance .meter-appearance-side .section");
	REQUIRE(app.waitUntil([&level] { return level(0) == "-6"; }));
	click(app, "#meter-colors-meter .meter-handle:not(.off)");
	press(app, "Up");
	REQUIRE(app.waitUntil([&level] { return level(0) == "-5"; }));
	press(app, "Shift+Up");
	REQUIRE(app.waitUntil([&level] { return level(0) == "0"; }));

	// Dragging a handle moves its level with the mouse: half the meter's height is half of the scale's 63 dB.
	const Json column = element(app, "#meter-colors-meter").at("box");
	const Json handleBox = markers().at(0).at("box");
	const int x = handleBox.at("x").get<int>() + 20;
	const auto point = [](int x, int y) { return ui::Target{"", 0, ui::Point{x, y}}; };
	app.ui().drag(std::nullopt, point(x, handleBox.at("y").get<int>() + 1),
		point(x, handleBox.at("y").get<int>() + 1 + (column.at("height").get<int>() / 2)));
	REQUIRE(app.waitUntil([&level] { return std::stof(level(0)) < -25.0F && std::stof(level(0)) > -38.0F; }));

	// Alt-click adds a handle at that level, in the next default color (p. 468).
	click(app, "#meter-colors-meter", {"alt"});
	REQUIRE(markers().size() == 2);
	CHECK(element(app, "#meter-colors-upper").at("attributes").at("value") == "#9fbf2f");

	// Ctrl-click (Cmd on macOS) removes the handle under the mouse, and Remove the selected one.
	app.ui().click(std::nullopt, {".meter-appearance #meter-colors-meter .meter-handle:not(.off)", 0, std::nullopt},
		ui::MouseButton::Left, 1, {"ctrl"});
	REQUIRE(markers().size() == 1);
	click(app, "#meter-colors-meter .meter-handle:not(.off)");
	click(app, "#meter-colors-remove");
	REQUIRE(markers().empty());
	REQUIRE(app.waitUntil([&preview] { return preview() != nullptr && !preview()->IsClassSet("colored"); }));

	// A handle whose upper and lower colors differ steps at its level; the same color on both changes the colors
	// gradually (p. 468). The picker's fields take the numbers.
	click(app, "#meter-colors-add");
	REQUIRE(markers().size() == 1);
	const auto color = [&app](const std::string& part, int red, int green, int blue)
	{
		const auto field = [&part](int row)
		{ return "#meter-colors-" + part + " .color-value:nth-child(" + std::to_string(row) + ") valuefield"; };
		for (const auto& [row, value] : {std::pair{4, red}, std::pair{5, green}, std::pair{6, blue}})
		{
			app.ui().click(std::nullopt, {field(row), 0, std::nullopt}, ui::MouseButton::Left, 2, {});
			app.ui().key(std::nullopt, "Mod+A");
			app.ui().text(std::nullopt, std::to_string(value));
			app.ui().key(std::nullopt, "Enter");
			app.shell().step(std::chrono::milliseconds(0));
		}
	};
	color("upper", 32, 96, 64);
	color("lower", 224, 160, 32);
	// The picker shows the colors, and the page's meter draws them: the handle is at the top, so the bar below it
	// blends from its lower color to the upper one and steps at the top.
	REQUIRE(app.waitUntil(
		[&app] { return element(app, "#meter-colors-upper").at("attributes").at("value") == "#206040"; }));
	CHECK(element(app, "#meter-colors-lower").at("attributes").at("value") == "#e0a020");

	// Apply stores the scale's handles, and the meters draw them.
	click(app, "#preferences-apply");
	REQUIRE(app.waitUntil([&handles] { return !handles().empty(); }));
	const Json saved = handles();
	REQUIRE(saved.size() == 1);
	REQUIRE(saved.contains("digital3"));
	REQUIRE(saved.at("digital3").size() == 1);
	CHECK(saved.at("digital3").at(0).at("level") == 3.0);
	CHECK(saved.at("digital3").at(0).at("lower") == "#e0a020");
	CHECK(saved.at("digital3").at(0).at("upper") == "#206040");

	// The handles' only place is this page, so they are a preference: a preset saved from every page keeps them.
	type(app, "#preferences-preset-name", "Meter");
	click(app, "#preferences-save-preset");
	const Json presets = app.call("settings.get", Json{{"key", "preferences.presets"}}).at("value");
	REQUIRE(presets.contains("Meter"));
	CHECK(presets.at("Meter").contains("ui.removeTracksWarning")); // every page
	REQUIRE(presets.at("Meter").contains("meter.colorHandles"));
	CHECK(presets.at("Meter").at("meter.colorHandles").at("digital3").at(0).at("level") == 3.0);

	// Removing all of a scale's handles takes it back to the theme.
	click(app, "#meter-colors-meter .meter-handle:not(.off)");
	click(app, "#meter-colors-remove");
	click(app, "#preferences-apply");
	REQUIRE(app.waitUntil([&handles] { return handles() == Json::object(); }));
	// Choosing the preset puts its handles into the dialog, and the page shows them again: Apply stores them.
	choose(app, "#preferences-preset", -1); // No Preset, since Save left the list on Meter
	choose(app, "#preferences-preset", 1);  // Meter, after No Preset
	REQUIRE(app.waitUntil([&markers] { return markers().size() == 1; }));
	click(app, "#preferences-apply");
	REQUIRE(app.waitUntil([&handles] { return handles().contains("digital3"); }));
	// OK keeps the other scales' handles as they are, and the dialog closes.
	click(app, "#preferences-ok");
	CHECK(closed(app));
}

TEST_CASE("Group Channels: Mute Sources as well is a preference, off by default and saved", "[integration]")
{
	const test::TempDir dir;
	{
		engine::Engine engine(audio::makeBackends(), dir.path());
		engine::Client client(engine);
		const Json list = run(client, "settings.list");
		CHECK(entryOf(list, "audio.groupMuteSources").at("preference") == true);
		CHECK(entryOf(list, "audio.groupMuteSources").at("schema").at("type") == "boolean");
		CHECK(setting(client, "audio.groupMuteSources") == false);
		CHECK(run(client, "settings.set", {{"key", "audio.groupMuteSources"}, {"value", true}}).at("value") == true);
	}
	engine::Engine restarted(audio::makeBackends(), dir.path());
	engine::Client again(restarted);
	CHECK(setting(again, "audio.groupMuteSources") == true);
}

TEST_CASE(
	"the preferences dialog shows Group Channels: Mute Sources as well and a mixer mute click mutes sources", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Json group = app.call("track.add", {{"type", "group"}, {"name", "Group"}});
	const Json source = app.call("track.add", {{"type", "audio"}, {"name", "Source"}});
	const uint64_t groupChannel = group.at("channel").at("id").get<uint64_t>();
	const uint64_t sourceChannel = source.at("channel").at("id").get<uint64_t>();
	app.call("channel.set", {{"channel", sourceChannel}, {"output", groupChannel}});

	// The dialog shows the preference on the Audio page and changes it.
	openDialog(app);
	page(app, "audio");
	CHECK(!checked(app, "#pref-audio-groupMuteSources"));
	click(app, "#pref-audio-groupMuteSources");
	click(app, "#preferences-ok");
	CHECK(closed(app));
	CHECK(app.call("settings.get", {{"key", "audio.groupMuteSources"}}).at("value") == true);

	// A Mute click on the group channel in the mixer mutes the channel directly routed to it too.
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const ui::WindowId window = app.appUi().mixerWindow(1);
	const auto inWindow = [&app, window](const std::string& selector)
	{ return app.ui().dom(window, selector, 0).at("elements"); };
	const auto muteButton = [](uint64_t channel)
	{ return ".mixer-channel[channel=" + std::to_string(channel) + "] button[control=mute]"; };
	const auto sourceMuteOff = [&app, sourceChannel]() -> bool
	{
		const Json project = app.call("project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == sourceChannel)
				return channel.at("mute") == false;
		return false;
	};
	REQUIRE(app.waitUntil([&] { return inWindow(muteButton(groupChannel)).size() == 1; }));
	REQUIRE(sourceMuteOff());
	app.ui().click(window, {muteButton(groupChannel), 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return !sourceMuteOff(); }));
}
