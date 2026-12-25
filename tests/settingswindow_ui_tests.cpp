// SPDX-License-Identifier: GPL-3.0-or-later
// The settings window (#1868, docs/features/settings-window.md): its categories, changes that apply at once, the search
// over all of them, the project edited while it is open, and what ui.layout keeps of it, in the app's UI driven with
// ui::Automation as MCP's UI tools drive it.
#include "engine/engine.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/keycommands.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	struct Fixture
	{
		explicit Fixture(bool pseudoLocalized = false) : app({1000, 700}, pseudoLocalized)
		{
			app.appUi().showProject();
			app.shell().step(std::chrono::milliseconds(0));
		}

		ui::WindowId window() { return app.appUi().settingsWindow(); }

		Json elements(const std::string& selector, int depth = 0)
		{
			return app.ui().dom(window(), selector, depth).at("elements");
		}

		Json element(const std::string& selector)
		{
			const Json found = elements(selector);
			INFO(selector);
			REQUIRE(found.size() == 1);
			return found[0];
		}

		bool visible(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.size() == 1 && found[0].value("visible", false);
		}

		std::string value(const std::string& selector) { return element(selector).value("value", std::string()); }

		void run(const std::string& command)
		{
			app.keys().run(command, Json::object(), app.main(), nullptr);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Runs a command that opens the settings window, and waits for the dialog's content with this selector.
		void open(const std::string& command, const std::string& content)
		{
			run(command);
			REQUIRE(app.waitUntil([&] { return app.shell().find(window()) != nullptr && visible(content); }));
		}

		void click(const std::string& selector, int index = 0)
		{
			INFO(selector);
			app.ui().click(window(), {selector, index, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
			app.shell().step(std::chrono::milliseconds(0)); // what the change posted
		}

		void key(const std::string& keys)
		{
			app.ui().key(window(), keys);
			app.shell().step(std::chrono::milliseconds(0));
			app.shell().step(std::chrono::milliseconds(0));
		}

		void type(const std::string& selector, const std::string& text)
		{
			click(selector);
			app.ui().key(window(), "Mod+A");
			app.ui().text(window(), text);
			app.shell().step(std::chrono::milliseconds(0));
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json setting(const std::string& key) { return app.call("settings.get", {{"key", key}}).at("value"); }

		// The texts of the settings found, in their order.
		std::vector<std::string> results()
		{
			std::vector<std::string> texts;
			for (const Json& row : elements("#settings-results listitem", 1))
				for (const Json& child : row.value("children", Json::array()))
					if (!child.contains("tag"))
						texts.push_back(child.at("text").get<std::string>());
			return texts;
		}

		// The place in the results of a text.
		int resultIndex(const std::string& text)
		{
			const std::vector<std::string> texts = results();
			const auto found = std::find(texts.begin(), texts.end(), text);
			INFO(text);
			REQUIRE(found != texts.end());
			return static_cast<int>(found - texts.begin());
		}

		test::UiApp app;
	};
}

TEST_CASE("the old commands open the settings window on their category, one shown at a time (#1868)", "[ui]")
{
	Fixture f;
	const std::vector<std::pair<std::string, std::string>> categories = {{"window.preferences", "#preferences"},
		{"window.keyCommands", "#key-commands"}, {"window.projectSetup", "#project-setup"},
		{"window.audioConnections", "#audio-connections"}, {"window.studioSetup", "#studio-setup"}};
	for (const auto& [command, content] : categories)
	{
		INFO(command);
		f.open(command, content);
		for (const auto& [other, hidden] : categories)
			CHECK(f.visible(hidden) == (hidden == content));
		CHECK(!f.visible(content + " .dialog-titlebar"));
		CHECK(f.app.shell().windows().size() == 2); // the same window
		// Not modal.
		const Json windows = f.app.ui().windows();
		for (const Json& window : windows.at("windows"))
			for (const Json& document : window.at("documents"))
				CHECK(document.at("modal") == false);
		// The content fills the window beside the categories.
		const Json box = f.element(content).at("box");
		const Json list = f.element("#settings").at("box");
		CHECK(box.at("x").get<double>() >= list.at("x").get<double>() + list.at("width").get<double>() - 1.0);
		ui::Window* window = f.app.shell().find(f.window());
		REQUIRE(window != nullptr);
		CHECK(box.at("height").get<int>() == window->context().GetDimensions().y);
	}
	// The list on the left changes the category too, and so does a key in the project window.
	f.click("#settings-preferences");
	CHECK(f.visible("#preferences"));
	CHECK(!f.visible("#studio-setup"));
	f.app.ui().key(f.app.main().id(), "F4");
	REQUIRE(f.app.waitUntil([&] { return f.visible("#audio-connections"); }));
}

TEST_CASE(
	"a preference changed in the settings window applies at once, and one changed elsewhere shows (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.preferences", "#preferences");
	for (const char* button : {"#preferences-apply", "#preferences-cancel", "#preferences-ok"})
		CHECK(!f.visible(button));

	REQUIRE(f.setting("ui.selectOnSolo") == false);
	f.click("#pref-ui-selectOnSolo");
	CHECK(f.setting("ui.selectOnSolo") == true);

	// Text applies with Return or once its field loses the focus, also to the next field, which keeps it.
	f.type("#pref-editing-dragDelay", "300");
	CHECK(f.setting("editing.dragDelay") == 200);
	f.key("Enter");
	CHECK(f.setting("editing.dragDelay") == 300);
	f.type("#pref-editing-dragDelay", "400");
	f.click("#pref-ui-removeTracksWarning");
	CHECK(f.setting("editing.dragDelay") == 400);
	CHECK(f.setting("ui.removeTracksWarning") == false);

	// What the engine refuses says why, and the next good value takes the message away.
	f.type("#pref-editing-dragDelay", "abc");
	f.key("Enter");
	CHECK(f.setting("editing.dragDelay") == 400);
	CHECK(!f.element("#preferences-message").value("text", std::string()).empty());
	f.type("#pref-editing-dragDelay", "250");
	f.key("Enter");
	CHECK(f.setting("editing.dragDelay") == 250);
	CHECK(f.element("#preferences-message").value("text", std::string()).empty());

	f.app.call("settings.set", {{"key", "editing.dragDelay"}, {"value", 500}});
	REQUIRE(f.app.waitUntil([&] { return f.value("#pref-editing-dragDelay") == "500"; }));

	f.click("#preferences-defaults");
	CHECK(f.setting("editing.dragDelay") == 200);
	CHECK(f.setting("ui.selectOnSolo") == false);

	// Text typed last isn't lost with the window.
	f.type("#pref-editing-dragDelay", "350");
	f.app.shell().requestClose(f.window());
	REQUIRE(f.app.waitUntil([&] { return f.app.shell().find(f.window()) == nullptr; }));
	CHECK(f.setting("editing.dragDelay") == 350);
}

TEST_CASE("the project setup applies at once in the settings window and follows the project (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.projectSetup", "#project-setup");
	CHECK(!f.visible("#setup-ok"));
	f.type("#setup-bar-offset", "4");
	f.key("Enter");
	CHECK(f.app.call("project.get").at("barOffset") == 4);
	CHECK(f.app.call("history.get").at("steps").size() == 1);

	// The project is edited while the window is open: undo in the project window, and a script's change.
	f.app.keys().run("history.undo", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.value("#setup-bar-offset") == "0"; }));
	f.app.call("project.set", {{"frameRate", "30"}, {"length", 60}});
	REQUIRE(f.app.waitUntil([&] { return f.value("#setup-frame-rate") == "30"; }));
	CHECK(f.value("#setup-length") == "00:01:00:00");
	f.app.call("project.set", {{"sampleRate", 50000}}); // one the list lacks
	REQUIRE(f.app.waitUntil([&] { return f.value("#setup-sample-rate") == "50000"; }));

	f.app.ui().key(f.app.main().id(), "Space");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("transport.get").at("playing") == true; }));
	f.app.call("transport.stop");
	CHECK(f.app.call("track.add", {{"type", "midi"}}).contains("track"));
}

TEST_CASE("key commands change at once in the settings window and follow the settings (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.keyCommands", "#key-commands");
	f.type("#settings-search", "transport.stop");
	REQUIRE(f.app.waitUntil([&] { return !f.results().empty(); }));
	f.click("#settings-results listitem", f.resultIndex("transport.stop"));
	CHECK(f.visible("#keycommands-list listitem.selected[kc-command='transport.stop']"));
	f.click("#keycommands-assign");
	f.key("Ctrl+Alt+F7");
	const Json custom = f.setting("ui.keyCommands");
	REQUIRE(custom.size() == 1);
	CHECK(custom[0].at("command") == "transport.stop");
	CHECK(custom[0].at("keys").size() == 2);

	// Another client's keys, and none again.
	f.app.call("settings.set",
		{{"key", "ui.keyCommands"},
			{"value", Json::array({{{"command", "transport.play"}, {"keys", Json::array({"Ctrl+Alt+F8"})}}})}});
	f.app.call("settings.reset", {{"key", "ui.keyCommands"}});
	f.click("#keycommands-expand");
	f.click("#keycommands-reset-search");
	CHECK(f.setting("ui.keyCommands").empty());
}

TEST_CASE("the search finds settings on every page and shows them highlighted (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.settings", "#preferences");
	CHECK(f.visible("#page-editing"));

	// On another page of the category shown, whatever its case: the first one shows as it is typed.
	f.type("#settings-search", "part DATA");
	CHECK(f.results() == std::vector<std::string>{"Part Data Mode"});
	CHECK(f.visible("#page-event-display-midi"));
	CHECK(!f.visible("#page-editing"));
	CHECK(!f.visible("#settings-categories"));
	const Json matches = f.elements(".search-match");
	REQUIRE(matches.size() == 1);
	CHECK(matches[0].at("text") == "Part Data Mode");
	// The search field keeps the focus while the results show.
	f.app.ui().text(f.window(), " mode");
	CHECK(f.value("#settings-search") == "part DATA mode");

	// A page by its name.
	f.type("#settings-search", "track & channel");
	CHECK(f.visible("#page-user-interface-track-colors"));

	// In every category, and one chosen from the results shows its category.
	f.type("#settings-search", "pan law");
	REQUIRE(f.visible("#project-setup"));
	f.type("#settings-search", "no such setting");
	CHECK(f.results().empty());
	CHECK(f.visible("#settings-none"));
	f.type("#settings-search", "multi processing");
	CHECK(f.visible("#studio-setup"));
	CHECK(f.elements("#studio-setup .search-match").size() == 1); // also after it read the devices again
	f.type("#settings-search", "outputs");
	f.click("#settings-results listitem", f.resultIndex("Outputs"));
	CHECK(f.visible("#audio-connections"));
	CHECK(f.element("#connections-outputs").at("classes").dump().find("search-match") != std::string::npos);

	// An empty field brings the categories back, without highlights.
	f.type("#settings-search", "x");
	f.key("Backspace");
	CHECK(f.visible("#settings-categories"));
	CHECK(f.elements(".search-match").empty());
}

TEST_CASE("every preference, key command and project setting can be found in the settings window (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.settings", "#preferences");
	std::set<std::string> shown;
	for (const Json& control : f.elements(".preference"))
		shown.insert(control.at("attributes").at("setting").get<std::string>());
	const Json settings = f.app.call("settings.list");
	for (const Json& entry : settings.at("settings"))
		if (entry.value("preference", false))
		{
			INFO(entry.at("key"));
			// The meters' color handles have a page of their own, without a control per handle.
			CHECK((shown.count(entry.at("key").get<std::string>()) == 1 || entry.at("key") == "meter.colorHandles"));
		}
	// Every label of the preferences and the project setup, and every key command, is a result of its own text.
	f.run("window.projectSetup");
	f.run("window.keyCommands");
	f.type("#settings-search", ".");
	const std::vector<std::string> commands = f.results();
	for (const Json& entry : f.app.keys().commands())
	{
		INFO(entry.dump());
		if (entry.at("parameters").empty())
			CHECK(std::find(commands.begin(), commands.end(), entry.at("command")) != commands.end());
	}
	for (const char* label : {"Start", "Length", "Frame Rate", "Time Format", "Bar Offset", "Sample Rate", "Bit Depth",
			 "Record File Type", "Stereo Pan Law", "Volume Max"})
	{
		f.type("#settings-search", label);
		f.resultIndex(label);
	}
}

TEST_CASE("the settings window goes on from the keyboard into its category and back (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.settings", "#preferences");
	f.type("#settings-search", "drag delay");
	f.key("Tab"); // the results
	f.key("Enter");
	f.key("Tab");
	CHECK(!f.elements("#preferences :focus").empty());
	f.key("Escape");
	CHECK(f.elements("#preferences :focus").empty());
	CHECK(f.elements("#settings-search:focus").size() == 1);
	CHECK(f.visible("#preferences")); // Escape doesn't close it
}

TEST_CASE("a dialog of the reference and the settings window share their content (#1868)", "[ui]")
{
	Fixture f;
	// Open as a dialog, a category comes to the front there.
	f.run("dialog.preferences");
	REQUIRE(f.app.ui().dom(std::nullopt, "#preferences", 0).at("elements").size() == 1);
	f.run("window.preferences");
	CHECK(f.app.shell().find(f.window()) == nullptr);
	f.app.ui().key(std::nullopt, "Escape");
	REQUIRE(f.app.waitUntil([&] { return f.app.ui().dom(std::nullopt, "#preferences", 0).at("elements").empty(); }));

	// In the settings window, the dialog's command shows it there.
	f.open("window.preferences", "#preferences");
	f.click("#settings-projectSetup");
	f.run("dialog.preferences");
	CHECK(f.visible("#preferences"));
	CHECK(f.app.ui().dom(std::nullopt, "#preferences", 0).at("elements").empty());
}

TEST_CASE("ui.layout keeps the settings window, its place and its category, as workspaces do (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.audioConnections", "#audio-connections");
	const auto entry = [&f] { return f.setting("ui.layout").at("windows").value("settings", Json::object()); };
	REQUIRE(f.app.waitUntil([&] { return entry().value("open", false); }));
	CHECK(entry().at("page") == "audioConnections");
	CHECK(entry().contains("bounds"));
	f.app.call("workspace.add", {{"type", "global"}, {"name", "Setup"}});

	f.click("#settings-projectSetup");
	REQUIRE(f.app.waitUntil([&] { return entry().at("page") == "projectSetup"; }));
	f.app.shell().requestClose(f.window());
	REQUIRE(f.app.waitUntil([&] { return !entry().value("open", true); }));
	// It opens on the category it showed last.
	f.open("window.settings", "#project-setup");

	// The workspace brings its category back, in the open window and in a closed one.
	f.app.call("workspace.activate", {{"type", "global"}, {"name", "Setup"}});
	REQUIRE(f.app.waitUntil([&] { return f.visible("#audio-connections"); }));
}

TEST_CASE("the settings window comes from the string table (#1868)", "[ui]")
{
	Fixture f(true);
	f.open("window.settings", "#preferences");
	f.type("#settings-search", "e");
	const Json list = f.elements("#settings", -1);
	REQUIRE(list.size() == 1);
	CHECK(test::translatedTree(list[0]));
	f.type("#settings-search", "qqq");
	REQUIRE(f.visible("#settings-none"));
	CHECK(test::translatedTree(f.elements("#settings", -1)[0]));
}
