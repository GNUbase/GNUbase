// SPDX-License-Identifier: GPL-3.0-or-later
// A project with plugins that this computer doesn't have (#2933, docs/features/plugin-slots.md): one notice lists them
// once the project is open, and the insert racks and the instrument rack mark them.
#include "engine/dawproject/dawproject.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "testutils/missingplugins.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/mixer.h"
#include "ui/pseudolocale.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	bool shown(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return !elements(app, selector, window).empty();
	}

	std::string title(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return elements(app, selector, window).at(0).at("attributes").at("title").get<std::string>();
	}

	// Steps until the engine has tried all plugins, the UI has every answer it asked for since it heard so, and the
	// notice that showNotice posts would be open.
	void settle(test::UiApp& app)
	{
		REQUIRE(app.waitUntil([&] { return app.call("plugin.problems").at("settled") == true; }));
		bool answered = false;
		app.appUi().binding().send("plugin.problems", Json::object(), [&](const engine::Result&) { answered = true; });
		REQUIRE(app.waitUntil([&] { return answered; }));
		REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
		app.shell().step(std::chrono::milliseconds(0));
	}
}

TEST_CASE("a project with plugins that aren't installed opens with one notice and marks them", "[ui]")
{
	const bool pseudo = GENERATE(false, true);
	CAPTURE(pseudo);
	const auto text = [pseudo](const std::string& english) { return pseudo ? ui::pseudoLocalize(english) : english; };
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	const test::MissingPlugins missing = test::saveWithMissingPlugins(file);

	test::UiApp app({1280, 800}, pseudo);
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	settle(app);
	CHECK(!shown(app, "#project-error-dialog")); // the empty project has none

	app.call("project.load", {{"path", file.u8string()}});
	REQUIRE(app.waitUntil([&] { return shown(app, "#project-error-dialog"); }));
	CHECK(elements(app, "#project-error-title").at(0).at("text") == text("Plugins Not Loaded"));
	const auto message = elements(app, "#project-error-message").at(0).at("text").get<std::string>();
	CHECK_THAT(message, ContainsSubstring("Lost Reverb (Vocals"));
	CHECK_THAT(message, ContainsSubstring("Lost Synth (Keys"));
	CHECK_THAT(message, ContainsSubstring(text("it isn't installed on this computer")));

	// Closed, the project is usable, and the notice doesn't come back.
	app.ui().click(std::nullopt, {"#project-error-dialog [result=ok]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return !shown(app, "#project-error-dialog"); }));
	app.call("plugin.set", {{"slot", missing.slot}, {"bypass", true}});
	settle(app);
	CHECK(!shown(app, "#project-error-dialog"));

	// The inspector's insert row, the mixer's and the instrument rack's entry are marked and say why.
	app.appUi().trackList()->select({missing.effectTrack});
	const std::string row = ".inspector .insert.not-loaded[channel=" + std::to_string(missing.effectChannel) + "]";
	REQUIRE(app.waitUntil([&] { return elements(app, row).size() == 1; }));
	CHECK_THAT(title(app, row + " .insert-name"), ContainsSubstring("Lost Reverb"));
	CHECK_THAT(title(app, row + " .insert-name"), ContainsSubstring(text("it isn't installed on this computer")));
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const std::string channel = ".mixer-channel[channel=" + std::to_string(missing.effectChannel) + "]";
	REQUIRE(app.waitUntil([&] { return shown(app, channel, app.appUi().mixerWindow(1)); }));
	app.appUi().docking().setSectionHidden("mixer1", "channel", "inserts", false);
	const std::string strip = channel + " .insert.not-loaded";
	REQUIRE(app.waitUntil([&] { return elements(app, strip, app.appUi().mixerWindow(1)).size() == 1; }));
	app.keys().run("window.instrumentRack", Json::object(), app.main(), nullptr);
	const std::string entry = "#instrument-" + std::to_string(missing.instrumentTrack) + ".not-loaded .instrument-type";
	REQUIRE(app.waitUntil([&] { return shown(app, entry); }));
	CHECK(elements(app, entry).at(0).at("text") == "Lost Synth");
	CHECK_THAT(title(app, entry), ContainsSubstring(text("it isn't installed on this computer")));

	// Another effect in the slot is marked no more, and a project without such plugins shows no notice.
	app.call("plugin.remove", {{"slot", missing.slot}});
	app.call("plugin.insert", {{"channel", missing.effectChannel}, {"plugin", "builtin:eq"}});
	REQUIRE(app.waitUntil([&] { return !shown(app, row); }));
	app.call("project.new");
	settle(app);
	CHECK(!shown(app, "#project-error-dialog"));
	CHECK(!shown(app, ".not-loaded"));
}

TEST_CASE("the notice names each track with a plugin that isn't installed once", "[ui]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	const test::MissingPlugins missing = test::saveWithMissingPlugins(file);
	{
		// The effect is in two slots of its track, and so it is on a second track of the same name.
		engine::Project project = engine::loadDawProject(file.u8string(), dir.path().u8string());
		engine::Slot second = project.slots.at(missing.slot);
		second.id = project.newId();
		project.channels.at(missing.effectChannel).slots.push_back(second.id);
		project.slots[second.id] = second;
		REQUIRE(engine::saveDawProject(project, file.u8string(), {}).empty());
		engine::Engine engine;
		engine::Client client(engine);
		REQUIRE(client.call("project.load", {{"path", file.u8string()}}).ok());
		const engine::Result copied = client.call("track.duplicate", {{"track", missing.effectTrack}});
		INFO(copied.error);
		REQUIRE(copied.ok());
		REQUIRE(client.call("track.set", {{"track", copied.value.at("track").at("id")}, {"name", "Vocals"}}).ok());
		REQUIRE(client.call("project.save", {{"path", file.u8string()}}).ok());
	}

	test::UiApp app({1280, 800});
	app.appUi().showProject();
	app.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	app.call("project.load", {{"path", file.u8string()}});
	REQUIRE(app.waitUntil([&] { return shown(app, "#project-error-dialog"); }));
	CHECK(app.call("plugin.problems").at("plugins").size() == 5);
	CHECK_THAT(elements(app, "#project-error-message").at(0).at("text").get<std::string>(),
		ContainsSubstring("Lost Reverb (Vocals, Vocals):"));
}
