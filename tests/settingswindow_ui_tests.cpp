// SPDX-License-Identifier: GPL-3.0-or-later
// The settings window (#1868, docs/features/settings-window.md): its categories, changes that apply at once, the search
// over all of them, the project edited while it is open, and what ui.layout keeps of it, in the app's UI driven with
// ui::Automation as MCP's UI tools drive it.
#include "engine/engine.h"
#include "platform/midi/dummyport.h"
#include "testutils/moviefiles.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/keycommands.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	// Stands in for Windows MIDI Services on a Windows without them.
	class MissingServices : public midi::DummyBackend
	{
	public:
		std::string name() const override { return "services"; }
		std::string replaces() const override { return "dummy"; }
		std::vector<midi::PortInfo> ports() override { throw std::runtime_error("not on this system"); }
	};

	struct Fixture
	{
		explicit Fixture(bool pseudoLocalized = false) : app({1000, 700}, pseudoLocalized)
		{
			app.appUi().showProject();
			app.shell().step(std::chrono::milliseconds(0));
		}

		// With these MIDI ports.
		explicit Fixture(std::vector<std::unique_ptr<midi::Backend>> midiBackends)
			: app({1000, 700}, std::move(midiBackends))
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

		// Opens a drop-down list and picks the option that many below the selected one, above it if negative.
		void choose(const std::string& select, int down)
		{
			click(select);
			for (int step = 0; step < std::abs(down); ++step)
				key(down > 0 ? "Down" : "Up");
			click(select);
		}

		// Answers the question that is open with one of its buttons.
		void answer(const std::string& button)
		{
			REQUIRE(app.waitUntil([&] { return visible("#confirm-dialog"); }));
			click(button);
			REQUIRE(app.waitUntil([&] { return elements("#confirm-dialog").empty(); }));
		}

		std::string message(const std::string& selector) { return element(selector).value("text", std::string()); }

		// A few steps, for something that must not happen.
		void settle()
		{
			for (int step = 0; step < 5; ++step)
				app.shell().step(std::chrono::milliseconds(5));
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

TEST_CASE("ui.layout and workspaces keep the page of the settings window's category (#1868)", "[ui]")
{
	Fixture f;
	const auto kept = [&f]
	{ return f.setting("ui.layout").at("windows").value("settings", Json::object()).value("page", std::string()); };
	const auto close = [&f]
	{
		f.app.shell().requestClose(f.window());
		REQUIRE(f.app.waitUntil([&] { return f.app.shell().find(f.window()) == nullptr; }));
	};
	f.open("window.preferences", "#preferences");
	f.click("#pages-midi-filter");
	REQUIRE(f.app.waitUntil([&] { return kept() == "preferences/midi-filter"; }));
	f.app.call("workspace.add", {{"type", "global"}, {"name", "Filter"}});
	close();
	f.open("window.preferences", "#page-midi-filter");
	CHECK(!f.visible("#page-editing"));

	f.click("#settings-studioSetup");
	f.click("#devices-midi");
	REQUIRE(f.app.waitUntil([&] { return kept() == "studioSetup/midi"; }));
	close();
	f.open("window.settings", "#page-midi");

	// The workspace brings its page back in the open window.
	f.app.call("workspace.activate", {{"type", "global"}, {"name", "Filter"}});
	REQUIRE(f.app.waitUntil([&] { return f.visible("#page-midi-filter"); }));
}

TEST_CASE("the meters' color handles are edited in the settings window (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.preferences", "#preferences");
	f.click("#pages-metering-appearance");
	// The levels of the setting's handles, and after each step only them: nothing else sends a change.
	const auto handles = [&f] { return f.setting("meter.colorHandles").value("digital3", Json::array()); };
	f.click("#meter-colors-add");
	REQUIRE(handles().size() == 1);
	CHECK(handles()[0].at("level") == 3.0);
	f.type("#meter-colors-level", "-6");
	f.key("Enter");
	CHECK(handles()[0].at("level") == -6.0);
	for (const auto& [row, value] : {std::pair{4, "32"}, std::pair{5, "96"}, std::pair{6, "64"}})
	{
		const std::string field = "#meter-colors-upper .color-value:nth-child(" + std::to_string(row) + ") valuefield";
		f.app.ui().click(f.window(), {field, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		f.app.ui().key(f.window(), "Mod+A");
		f.app.ui().text(f.window(), value);
		f.key("Enter");
	}
	CHECK(handles()[0].at("upper") == "#206040");
	const std::string marker = "#meter-colors-meter .meter-handle:not(.off)";
	f.click(marker);
	f.key("Up");
	CHECK(handles()[0].at("level") == -5.0);

	// A second one below the first: it stays the selected one, though the setting has them by level.
	f.click("#meter-colors-add");
	f.type("#meter-colors-level", "-20");
	f.key("Enter");
	f.click(marker + ".selected");
	f.key("Up");
	REQUIRE(handles().size() == 2);
	CHECK(handles()[0].at("level") == -5.0);
	CHECK(handles()[1].at("level") == -19.0);

	// Dragged and let go beside the meter, over a text field.
	const Json from = f.element(marker + ".selected").at("box");
	const Json to = f.element("#meter-colors-level").at("box");
	const auto point = [](const Json& box)
	{ return ui::Target{"", 0, ui::Point{box.at("x").get<int>() + 5, box.at("y").get<int>() + 1}}; };
	f.app.ui().drag(f.window(), point(from), point(to));
	f.app.shell().step(std::chrono::milliseconds(0));
	const double dragged = std::stod(f.value("#meter-colors-level"));
	CHECK(dragged > -19.0);
	CHECK((handles()[0].at("level") == dragged || handles()[1].at("level") == dragged)); // above or below the first

	// Another client's handles show, with none selected.
	f.app.call("settings.set",
		{{"key", "meter.colorHandles"},
			{"value", {{"digital3", Json::array({{{"level", -9}, {"lower", "#102030"}, {"upper", "#102030"}}})}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(marker).size() == 1; }));
	CHECK(f.elements(marker + ".selected").empty());
}

TEST_CASE("a confirmed Remove Key Command or Defaults applies at once in the settings window (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.keyCommands", "#key-commands");
	f.type("#settings-search", "transport.stop");
	REQUIRE(f.app.waitUntil([&] { return !f.results().empty(); }));
	f.click("#settings-results listitem", f.resultIndex("transport.stop"));
	f.click("#keycommands-keys listitem:first-child");
	f.click("#keycommands-remove");
	f.answer("#confirm-cancel");
	CHECK(f.setting("ui.keyCommands").empty());
	f.click("#keycommands-remove");
	f.answer("#confirm-ok");
	const Json custom = f.setting("ui.keyCommands");
	REQUIRE(custom.size() == 1);
	CHECK(custom[0].at("command") == "transport.stop");

	f.click("#keycommands-defaults");
	f.answer("#confirm-ok");
	CHECK(f.setting("ui.keyCommands").empty());
}

TEST_CASE("tool modifiers wait in the settings window for the question about them (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.preferences", "#preferences");
	f.click("#pages-editing-tool-modifiers");
	const std::string copy = "#pref-tool-dragDrop-copy";             // alt
	const std::string sharedCopy = "#pref-tool-dragDrop-sharedCopy"; // alt+shift
	const auto modifiers = [&f] { return f.setting("ui.toolModifiers"); };
	// Shift+Alt is four options below Alt; the ones between are free.
	const auto ask = [&]
	{
		f.click(sharedCopy);
		for (int step = 0; step < 4; ++step)
			f.key("Up");
		REQUIRE(f.app.waitUntil([&] { return f.visible("#confirm-dialog"); }));
	};
	ask();
	const Json before = modifiers();
	CHECK(before.value("dragDrop.sharedCopy", std::string()) != "alt");
	f.settle();
	CHECK(modifiers() == before);
	f.answer("#confirm-cancel");
	f.settle();
	CHECK(modifiers() == before);

	f.app.call("settings.reset", {{"key", "ui.toolModifiers"}});
	REQUIRE(f.app.waitUntil([&] { return f.value(sharedCopy) == "alt+shift"; }));
	ask();
	f.answer("#confirm-ok");
	CHECK(modifiers() == Json({{"dragDrop.copy", ""}, {"dragDrop.sharedCopy", "alt"}}));

	// Closing the window with the question open refuses it too.
	f.app.call("settings.reset", {{"key", "ui.toolModifiers"}});
	REQUIRE(f.app.waitUntil([&] { return f.value(copy) == "alt"; }));
	ask();
	f.app.shell().requestClose(f.window());
	REQUIRE(f.app.waitUntil([&] { return f.app.shell().find(f.window()) == nullptr; }));
	CHECK(modifiers().value("dragDrop.sharedCopy", std::string()) != "alt");
	CHECK(!modifiers().contains("dragDrop.copy"));
}

TEST_CASE("preset messages stay in the settings window until something else is said (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.preferences", "#preferences");
	f.click("#preferences-save-preset");
	f.settle();
	const std::string noName = f.message("#preferences-message");
	CHECK(!noName.empty());
	f.type("#preferences-preset-name", "Mine");
	f.click("#preferences-save-preset");
	CHECK(f.message("#preferences-message").empty());
	CHECK(f.setting("preferences.presets").contains("Mine"));
	// One that the engine refuses.
	f.type("#preferences-preset-name", "");
	f.click("#preferences-rename-preset");
	f.settle();
	CHECK(!f.message("#preferences-message").empty());
}

TEST_CASE("text being typed in the settings window stays when another setting of its page changes (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.preferences", "#preferences");
	f.type("#pref-editing-dragDelay", "3");
	f.app.call("settings.set", {{"values", {{"ui.selectOnSolo", true}, {"ui.removeTracksWarning", false}}}});
	REQUIRE(f.app.waitUntil([&] { return f.element("#pref-ui-selectOnSolo").at("attributes").contains("checked"); }));
	f.settle();
	CHECK(f.setting("editing.dragDelay") == 200); // not sent while it is typed
	f.app.ui().text(f.window(), "20");
	CHECK(f.value("#pref-editing-dragDelay") == "320");
	f.key("Enter");
	CHECK(f.setting("editing.dragDelay") == 320);
}

TEST_CASE("what an old project refused doesn't go into the next one (#1868)", "[ui]")
{
	Fixture f;
	const test::TempDir dir;
	const std::filesystem::path wav = dir.path() / "tone.wav";
	test::writeWav(wav, {std::vector<float>(4800, 0.25F), 1, 48000});
	f.app.call("media.add", {{"path", wav.u8string()}});
	f.open("window.projectSetup", "#project-setup");
	const std::string shown = f.value("#setup-sample-rate");
	f.choose("#setup-sample-rate", 1);
	CHECK(f.value("#setup-sample-rate") != shown);
	CHECK(!f.message("#project-setup-message").empty()); // save the project first
	f.type("#setup-bar-offset", "7");

	f.app.call("project.new");
	REQUIRE(f.app.waitUntil([&] { return f.value("#setup-sample-rate") == shown; }));
	CHECK(f.value("#setup-bar-offset") == "0");
	CHECK(f.message("#project-setup-message").empty());
	f.click("#setup-pan-law");
	f.click("#settings-preferences");
	const Json project = f.app.call("project.get");
	CHECK(project.at("sampleRate") == std::stod(shown));
	CHECK(project.at("barOffset") == 0);
}

TEST_CASE("the studio setup follows the devices and ports in the settings window (#1868)", "[ui]")
{
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Keys");
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Fixture f(std::move(backends));
	f.app.call("audio.setDevice", {{"backend", "dummy"}, {"sampleRate", 48000}, {"blockSize", 512}});
	f.open("window.studioSetup", "#studio-setup");
	f.click("#devices-device");
	REQUIRE(f.value("#sample-rate") == "48000");
	// Changed and not applied yet.
	f.type("#audio-ports input.show-as", "Mic");
	f.click("#direct-monitoring");
	const bool monitoring = f.element("#direct-monitoring").at("attributes").contains("checked");

	f.app.call("audio.set", {{"sampleRate", 96000}, {"blockSize", 256}});
	REQUIRE(f.app.waitUntil([&] { return f.value("#sample-rate") == "96000"; }));
	CHECK(f.value("#block-size") == "256");
	CHECK(f.elements("#audio-ports input.show-as")[0].value("value", std::string()) == "Mic");
	CHECK(f.element("#direct-monitoring").at("attributes").contains("checked") == monitoring);
	CHECK(f.app.call("audio.ports").at("inputs")[0].at("showAs") != "Mic");
	f.click("#apply");
	CHECK(f.app.call("audio.ports").at("inputs")[0].at("showAs") == "Mic");
	CHECK(f.app.call("audio.get").at("device").at("sampleRate") == 96000);

	// A list the user changed keeps the choice, while another one follows.
	f.choose("#block-size", 1);
	CHECK(f.value("#block-size") == "512");
	f.app.call("audio.set", {{"sampleRate", 44100}});
	REQUIRE(f.app.waitUntil([&] { return f.value("#sample-rate") == "44100"; }));
	CHECK(f.value("#block-size") == "512");

	// The ports, audio and MIDI.
	f.app.call("audio.setPort",
		{{"input", false}, {"name", f.app.call("audio.ports").at("outputs")[0].at("name")}, {"showAs", "Speakers"}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.elements("#audio-ports tr[input=false] input.show-as")[0].value("value", std::string()) ==
				"Speakers";
		}));
	// The Generic Remote page's lists of ports follow, too, and what isn't applied yet there stays.
	f.click("#devices-generic-remote");
	f.type("#generic-smart-switch", "300");
	f.click("#generic-add");
	f.type("#generic-bank-name", "Kno");
	const Json port = f.app.call("midi.ports").at("ports")[0];
	f.app.call("midi.setPort",
		{{"backend", port.at("backend")}, {"id", port.at("id")}, {"input", port.at("input")}, {"showAs", "Piano"}});
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements("#midi-ports input.show-as")[0].value("value", std::string()) == "Piano"; }));
	const std::string ports = port.at("input") == true ? "#generic-input" : "#generic-output";
	CHECK(f.elements(ports, -1).dump().find("dummy - Piano") != std::string::npos);
	CHECK(f.value("#generic-smart-switch") == "300");
	CHECK(f.value("#generic-bank-name") == "Kno");
	CHECK(f.elements("#generic-controls tr").size() == 1);
	CHECK(f.app.call("genericRemote.setup").at("controls").empty());

	// A device that can't be used: the message line says so, so that no notice comes.
	f.app.call("audio.setDevice", {{"backend", "none"}, {"device", "gone"}, {"fallBackToDummy", true}});
	REQUIRE(f.app.waitUntil([&] { return !f.message("#studio-setup-message").empty(); }));
	CHECK(f.app.ui().dom(std::nullopt, "#project-error-dialog", 0).at("elements").empty());
}

TEST_CASE("the project setup adopts a video's frame rate at once in the settings window (#198)", "[ui]")
{
	Fixture f;
	const test::TempDir dir;
	f.open("window.projectSetup", "#project-setup");
	f.app.call("project.set", {{"startTime", 3600.48}});
	REQUIRE(f.app.waitUntil([&] { return f.value("#setup-start") == "01:00:00:12"; }));
	const auto mp4 = dir.path() / "thirty.mp4";
	test::writeBytes(mp4, test::makeMp4(640, 480, 30, 1, 300)); // 30 fps
	const Json media = f.app.call("media.add", {{"path", mp4.u8string()}});
	f.app.call("videoEvent.add", {{"media", media.at("media").at("id")}, {"position", 0}});
	f.click("#setup-get-frame-rate");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("frameRate") == "30"; }));
	CHECK(f.value("#setup-frame-rate") == "30");
	CHECK(f.value("#setup-start") == "01:00:00:14");
	CHECK(f.app.call("project.get").at("startTime") == 3600.48);
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Project Setup");
}

TEST_CASE(
	"the studio setup's Video Player page applies and follows the video settings in the settings window (#198)", "[ui]")
{
	Fixture f;
	f.open("window.studioSetup", "#studio-setup");
	f.click("#devices-video");
	REQUIRE(f.app.waitUntil([&] { return f.visible("#video-color-space"); }));
	CHECK(f.value("#video-color-space") == "auto");
	CHECK(f.value("#video-offset") == "0");
	CHECK(f.value("#video-timecode-position") == "bottomRight");

	// A change from elsewhere shows, keeping what the user typed but hasn't applied yet.
	f.type("#video-offset", "-5");
	f.app.call("video.set", {{"colorSpace", "p3d65"}});
	REQUIRE(f.app.waitUntil([&] { return f.value("#video-color-space") == "p3d65"; }));
	CHECK(f.value("#video-offset") == "-5");
	CHECK(f.app.call("video.get").at("offsetMs") == 0.0);

	// Apply sends the choice and the typed offset; the page shows what the engine kept.
	f.choose("#video-timecode-position", -3); // Top Left, from Bottom Right
	CHECK(f.value("#video-timecode-position") == "topLeft");
	CHECK(f.app.call("video.get").at("timecodePosition") == "bottomRight");
	f.click("#apply");
	CHECK(f.app.call("video.get").at("timecodePosition") == "topLeft");
	CHECK(f.app.call("video.get").at("offsetMs") == -5.0);
	CHECK(f.value("#video-offset") == "-5");
}

TEST_CASE("the studio setup's MPE output follows the port in the settings window (#1516)", "[ui]")
{
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Keys");
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Fixture f(std::move(backends));
	f.open("window.studioSetup", "#studio-setup");
	f.click("#devices-midi");
	const std::string mode = ".mpe-output select.mpe-mode";
	const std::string channels = ".mpe-output select.mpe-channels";
	const std::string range = ".mpe-output input.mpe-pitch-range";
	const auto enabled = [&f](const std::string& selector)
	{ return !f.element(selector).at("attributes").contains("disabled"); };
	const auto zone = [&f](const Json& mpe)
	{ f.app.call("midi.setPort", {{"id", "Keys"}, {"input", false}, {"mpeOutput", mpe}}); };

	zone({{"mode", "upper"}, {"channels", 5}});
	REQUIRE(f.app.waitUntil([&] { return f.value(mode) == "upper"; }));
	CHECK(f.value(channels) == "5");
	CHECK(enabled(channels));
	zone({{"mode", "off"}});
	REQUIRE(f.app.waitUntil([&] { return f.value(mode) == "off"; }));
	CHECK(!enabled(channels));

	// A mode chosen but not applied yet stays, with its fields enabled, while the others follow.
	f.choose(mode, 1);
	CHECK(f.value(mode) == "lower");
	zone({{"pitchRange", 12}});
	REQUIRE(f.app.waitUntil([&] { return f.value(range) == "12"; }));
	CHECK(f.value(mode) == "lower");
	REQUIRE(f.app.waitUntil([&] { return enabled(channels) && enabled(range); }));
	f.click("#apply");
	const Json expected = {{"mode", "lower"}, {"channels", 5}, {"upperChannels", 7}, {"pitchRange", 12}};
	const Json ports = f.app.call("midi.ports");
	for (const Json& port : ports.at("ports"))
		if (port.at("input") == false)
			CHECK(port.at("mpeOutput") == expected);
}

TEST_CASE("the studio setup follows the choice of Windows MIDI Services in the settings window (#1871)", "[ui]")
{
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::make_unique<MissingServices>());
	auto dummy = std::make_unique<midi::DummyBackend>();
	dummy->addLoopback("Keys");
	backends.push_back(std::move(dummy));
	Fixture f(std::move(backends));
	f.open("window.studioSetup", "#studio-setup");
	f.click("#devices-midi");
	CHECK_FALSE(f.element("#windows-midi-services").at("attributes").contains("checked"));
	const Json status = f.element("#midi-services-status").at("text");
	f.type("#midi-ports tr[index=1] input.show-as", "Piano"); // not applied yet

	// They aren't available, so the ports stay the same, and only the choice and the text beside it change.
	f.app.call("settings.set", {{"key", "midi.windowsMidiServices"}, {"value", true}});
	REQUIRE(f.app.waitUntil([&] { return f.element("#midi-services-status").at("text") != status; }));
	CHECK(f.element("#windows-midi-services").at("attributes").contains("checked"));
	CHECK(f.value("#midi-ports tr[index=1] input.show-as") == "Piano");
}

TEST_CASE("Apply in the settings window sends the changes to several ports of each page (#1868)", "[ui]")
{
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Keys");
	backend->addLoopback("Pads");
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Fixture f(std::move(backends));
	f.app.call("audio.setDevice", {{"backend", "dummy"}, {"sampleRate", 48000}, {"blockSize", 512}});
	f.open("window.studioSetup", "#studio-setup");
	f.click("#devices-device");
	f.type("#audio-ports tr:nth-child(1) input.show-as", "Mic");
	f.type("#audio-ports tr:nth-child(2) input.show-as", "Guitar");

	// The rows and the MPE inputs carry their port's place in midi.ports, from 1.
	std::vector<std::size_t> inputs;
	const Json before = f.app.call("midi.ports").at("ports");
	for (std::size_t index = 0; index < before.size(); ++index)
		if (before[index].at("input") == true)
			inputs.push_back(index);
	REQUIRE(inputs.size() == 2);
	f.click("#devices-midi");
	for (const std::size_t index : inputs)
		f.type("#midi-ports tr[index=" + std::to_string(index + 1) + "] input.show-as",
			"My " + before[index].at("name").get<std::string>());
	f.click("#devices-mpe");
	f.type(".mpe-port.shown input.mpe-pitch-range", "24");
	f.choose("#mpe-input", 1);
	REQUIRE(f.value("#mpe-input") == std::to_string(inputs[1] + 1));
	f.type(".mpe-port.shown input.mpe-pitch-range", "36");

	f.click("#apply");
	CHECK(f.message("#studio-setup-message").empty());
	const Json audioInputs = f.app.call("audio.ports").at("inputs");
	CHECK(audioInputs[0].at("showAs") == "Mic");
	CHECK(audioInputs[1].at("showAs") == "Guitar");
	const Json after = f.app.call("midi.ports").at("ports");
	CHECK(after[inputs[0]].at("showAs") == "My Keys");
	CHECK(after[inputs[1]].at("showAs") == "My Pads");
	CHECK(after[inputs[0]].at("mpe").at("pitchRange") == 24);
	CHECK(after[inputs[1]].at("mpe").at("pitchRange") == 36);

	// It follows the ports again afterwards.
	f.app.call("midi.setPort",
		{{"backend", after[inputs[0]].at("backend")}, {"id", after[inputs[0]].at("id")}, {"input", true},
			{"showAs", "Piano"}});
	const std::string row = "#midi-ports tr[index=" + std::to_string(inputs[0] + 1) + "] input.show-as";
	REQUIRE(f.app.waitUntil([&] { return f.value(row) == "Piano"; }));
}

TEST_CASE("the studio setup follows changes that arrive while Apply reads the devices again (#1868)", "[ui]")
{
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Keys");
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Fixture f(std::move(backends));
	f.app.call("audio.setDevice", {{"backend", "dummy"}, {"sampleRate", 48000}, {"blockSize", 512}});
	f.open("window.studioSetup", "#studio-setup");
	f.click("#devices-device");
	REQUIRE(f.value("#sample-rate") == "48000");
	f.settle();
	const Json port = f.app.call("midi.ports").at("ports")[0];
	const auto rename = [&](const std::string& name)
	{
		f.app.call("midi.setPort",
			{{"backend", port.at("backend")}, {"id", port.at("id")}, {"input", port.at("input")}, {"showAs", name}});
	};
	const auto midiName = [&] { return f.elements("#midi-ports input.show-as")[0].value("value", std::string()); };

	// No step before the click, so the events wait for the first command that Apply runs.
	f.app.call("audio.set", {{"sampleRate", 96000}});
	SECTION("audio")
	{
	}
	SECTION("audio and MIDI")
	{
		rename("Piano");
	}
	const std::string name = f.app.call("midi.ports").at("ports")[0].at("showAs").get<std::string>();
	f.click("#apply");
	CHECK(f.value("#sample-rate") == "96000");
	CHECK(midiName() == name);
	CHECK(f.message("#studio-setup-message").empty());

	// It goes on following.
	f.app.call("audio.set", {{"sampleRate", 44100}});
	CHECK(f.app.waitUntil([&] { return f.value("#sample-rate") == "44100"; }));
	rename("Organ");
	CHECK(f.app.waitUntil([&] { return midiName() == "Organ"; }));
}

TEST_CASE("Learn ends when the settings window shows another category than the studio setup (#1868)", "[ui]")
{
	Fixture f;
	f.open("window.studioSetup", "#studio-setup");
	f.click("#devices-remote");
	f.click("#remote-learn");
	f.click("#remote-controls tr[slot='2']");
	REQUIRE(f.app.call("quickControl.remote").at("learn") == 2);
	f.click("#devices-generic-remote");
	f.click("#generic-add");
	f.click("#generic-learn");
	f.click("#generic-controls tr[control='1']");
	REQUIRE(f.app.call("genericRemote.setup").at("learn") == 0);
	f.click("#settings-preferences");
	CHECK(f.app.call("quickControl.remote").at("learn").is_null());
	CHECK(f.app.call("genericRemote.setup").at("learn").is_null());
	f.click("#settings-studioSetup");
	CHECK(!f.element("#remote-learn").at("attributes").contains("checked"));
	CHECK(!f.element("#generic-learn").at("attributes").contains("checked"));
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
