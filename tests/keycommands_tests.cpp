// SPDX-License-Identifier: GPL-3.0-or-later
// Key commands (#57): keys bound to the engine's commands and to the UI's own, written the same way on every platform,
// and run for the keys that no element used, by the focus zone they were pressed in. The UI tests press keys through
// ui::Automation, as MCP's ui_key does, and through SDL's own events.
#include "engine/engine.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/keycommands.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Input.h>
#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;
using ui::Platform;
using Strings = std::vector<std::string>;

namespace
{
	ui::Target at(const char* selector)
	{
		return {selector, 0, std::nullopt};
	}

	void click(test::UiApp& app, const char* selector)
	{
		app.ui().click(std::nullopt, at(selector), ui::MouseButton::Left, 1, {});
	}

	void press(test::UiApp& app, const char* keys)
	{
		app.ui().key(std::nullopt, keys);
	}

	bool playing(test::UiApp& app)
	{
		return app.call("transport.get").at("playing").get<bool>();
	}

	// The last matching command, even if a UI refresh command ran after it, or null if it hasn't run.
	Json lastCommand(test::UiApp& app, const std::string& command)
	{
		Json found;
		const Json log = app.call("engine.commandLog");
		for (const Json& entry : log.at("commands"))
			if (entry.at("command") == command)
				found = entry;
		return found;
	}

	// UI commands that record where they ran: their id, and the id of the zone they got.
	struct Recorder
	{
		explicit Recorder(ui::KeyCommands& keys)
		{
			for (const char* id : {"test.project", "test.editor", "test.lower", "test.anywhere"})
				keys.add({id, "Records that it ran.", [this, id](ui::Window& /*window*/, Rml::Element* zone)
					{
						std::string what = id;
						if (zone != nullptr)
							what += " in " + zone->GetId();
						ran.push_back(std::move(what));
					}});
		}

		// What ran since the last call.
		Strings take() { return std::exchange(ran, {}); }

		Strings ran;
	};
}

TEST_CASE("keys are written the same way on every platform, Mod being Cmd on macOS and Ctrl elsewhere", "[unit]")
{
	using namespace Rml::Input;
	CHECK(ui::parseKeys("Mod+S", Platform::Windows) == ui::KeyPress{KI_S, KM_CTRL});
	CHECK(ui::parseKeys("Mod+S", Platform::Linux) == ui::KeyPress{KI_S, KM_CTRL});
	CHECK(ui::parseKeys("Mod+S", Platform::Mac) == ui::KeyPress{KI_S, KM_META});
	// Ctrl is the Control key everywhere, as in the reference's few bindings with a real Ctrl on macOS.
	CHECK(ui::parseKeys("Ctrl+Alt+Num6", Platform::Mac) == ui::KeyPress{KI_NUMPAD6, KM_CTRL | KM_ALT});
	CHECK(ui::parseKeys("Opt+Cmd+Q", Platform::Windows) == ui::KeyPress{KI_Q, KM_ALT | KM_META});
	CHECK(ui::parseKeys("shift+num+", Platform::Linux) == ui::KeyPress{KI_ADD, KM_SHIFT});
	CHECK(ui::parseKeys("Num+") == ui::KeyPress{KI_ADD, 0});
	CHECK(ui::parseKeys("Alt+.") == ui::KeyPress{KI_OEM_PERIOD, KM_ALT});
	CHECK(ui::parseKeys("Space") == ui::KeyPress{KI_SPACE, 0});
	CHECK(ui::parseKeys("Alt") == ui::KeyPress{KI_LMENU, KM_ALT}); // as the keyboard sends it, Alt held
	CHECK_THROWS_WITH(ui::parseKeys("Hyper+Q"), ContainsSubstring("Hyper"));
	CHECK_THROWS_WITH(ui::parseKeys("Ctrl+Flux"), ContainsSubstring("Flux"));
	CHECK_THROWS(ui::parseKeys(""));

	// Names as each platform writes them: modifiers in the order Ctrl, Alt, Shift, Cmd.
	CHECK(ui::keyName(ui::parseKeys("Shift+Mod+Z", Platform::Windows), Platform::Windows) == "Ctrl+Shift+Z");
	CHECK(ui::keyName(ui::parseKeys("Shift+Mod+Z", Platform::Linux), Platform::Linux) == "Ctrl+Shift+Z");
	CHECK(ui::keyName(ui::parseKeys("Shift+Mod+Z", Platform::Mac), Platform::Mac) == "Shift+Cmd+Z");
	CHECK(ui::keyName(ui::parseKeys("Alt+Ctrl+Num+", Platform::Mac), Platform::Mac) == "Ctrl+Opt+Num+");
	for (const char* keys : {"A", "Z", "0", "9", "F1", "F24", "Num0", "Num9", "NumEnter", "Num*", "Num/", "Num-",
			 "Num.", ".", ",", "-", "+", "Enter", "Escape", "Tab", "Backspace", "Delete", "Insert", "Home", "End",
			 "PageUp", "PageDown", "Up", "Down", "Left", "Right", "Space", "Alt", "Shift++"})
	{
		INFO(keys);
		CHECK(ui::keyName(ui::parseKeys(keys, Platform::Windows), Platform::Windows) == keys);
	}
}

TEST_CASE("a plugin editor's key event maps to a key press for the key commands", "[unit]")
{
	using namespace Rml::Input;
	// Space: scancode 44, character ' '.
	ui::KeyPress keys = ui::editorKeyPress(44, 32, 0, false);
	CHECK(keys.key == KI_SPACE);
	CHECK(keys.position == KI_SPACE);
	CHECK(keys.modifiers == 0);
	CHECK(!keys.repeat);
	// A letter follows the character, with the modifiers and a repeat.
	keys = ui::editorKeyPress(16, 'm', KM_CTRL, true);
	CHECK(keys.key == KI_M);
	CHECK(keys.position == KI_M);
	CHECK(keys.modifiers == KM_CTRL);
	CHECK(keys.repeat);
	// A key that types no character follows the physical key.
	keys = ui::editorKeyPress(41, 0, KM_SHIFT, false);
	CHECK(keys.key == KI_ESCAPE);
	CHECK(keys.position == KI_ESCAPE);
	CHECK(keys.modifiers == KM_SHIFT);
	// A character that has no key identifier of its own uses the physical key too, and an unknown scancode stays
	// unknown.
	keys = ui::editorKeyPress(30, '!', 0, false);
	CHECK(keys.key == KI_1);
	CHECK(keys.position == KI_1);
	keys = ui::editorKeyPress(0, 0, 0, false);
	CHECK(keys.key == KI_UNKNOWN);
	// A keypad key stays a keypad key, even when it types the character of a main keyboard key.
	keys = ui::editorKeyPress(89, '1', 0, false);
	CHECK(keys.key == KI_NUMPAD1);
	CHECK(keys.position == KI_NUMPAD1);
	keys = ui::editorKeyPress(87, '+', 0, false);
	CHECK(keys.key == KI_ADD);
	CHECK(keys.position == KI_ADD);
	keys = ui::editorKeyPress(88, 13, 0, false);
	CHECK(keys.key == KI_NUMPADENTER);
	CHECK(keys.position == KI_NUMPADENTER);
	// A control character is no key of its own: Ctrl+M, Ctrl+I and Ctrl+J arrive as 13, 9 and 10, and stay M, I and J.
	keys = ui::editorKeyPress(16, 13, KM_CTRL, false);
	CHECK(keys.key == KI_M);
	CHECK(keys.position == KI_M);
	keys = ui::editorKeyPress(12, 9, KM_CTRL, false);
	CHECK(keys.key == KI_I);
	CHECK(keys.position == KI_I);
	keys = ui::editorKeyPress(13, 10, KM_CTRL, false);
	CHECK(keys.key == KI_J);
	CHECK(keys.position == KI_J);
	// The real Return and Tab keys still follow their scancodes.
	keys = ui::editorKeyPress(40, '\r', 0, false);
	CHECK(keys.key == KI_RETURN);
	CHECK(keys.position == KI_RETURN);
	keys = ui::editorKeyPress(43, '\t', 0, false);
	CHECK(keys.key == KI_TAB);
	CHECK(keys.position == KI_TAB);
}

TEST_CASE("the default key map binds the engine's commands as the reference does, per platform", "[unit]")
{
	engine::Engine engine;
	ui::EngineBinding binding(engine);
	for (const Platform platform : {Platform::Windows, Platform::Mac, Platform::Linux})
	{
		// Binding checks every command and its parameters against the engine's schemas.
		const ui::KeyCommands keys(engine, binding, platform);
		CHECK(keys.keysFor("transport.toggle") == Strings{"Space"});
		CHECK(keys.keysFor("transport.stop") == Strings{"Num0"});
		CHECK(keys.keysFor("transport.locate", {{"target", "leftLocator"}}) == Strings{"Num1"});
		CHECK(keys.keysFor("marker.locate", {{"number", 3}}) == Strings{"Shift+3", "Num3"});
		CHECK(keys.keysFor("marker.add") == Strings{"Insert"});
		const std::string mod = platform == Platform::Mac ? "Cmd" : "Ctrl";
		CHECK(keys.keysFor("marker.put", {{"number", 1}}) == Strings{mod + "+1"});
		CHECK(keys.keysFor("marker.put", {{"number", 3}}) == Strings{mod + "+3", mod + "+Num3"});
		CHECK(keys.keysFor("marker.setLocators", {{"number", 2}}) == Strings{"Shift+Num2"});
		CHECK(keys.keysFor("transport.locate").empty()); // not without parameters
		const Strings redo = keys.keysFor("history.redo");
		CHECK(redo == (platform == Platform::Mac ? Strings{"Shift+Cmd+Z"} : Strings{"Ctrl+Shift+Z"}));
	}

	// No two bindings share keys in a zone.
	std::set<std::pair<std::string, ui::KeyPress>> bound;
	for (const ui::KeyBinding& keys : ui::defaultKeyMap())
	{
		INFO(keys.keys);
		CHECK(bound.emplace(keys.zone, ui::parseKeys(keys.keys)).second);
	}
}

TEST_CASE("key commands take the UI's own commands, and bindings replace what the keys did", "[unit]")
{
	engine::Engine engine;
	ui::EngineBinding binding(engine);
	ui::KeyCommands keys(engine, binding, Platform::Windows);
	int zoomed = 0;
	keys.add({"view.zoomIn", "Zooms in.", [&zoomed](ui::Window& /*window*/, Rml::Element* /*zone*/) { ++zoomed; }});
	CHECK_THROWS_WITH(keys.add({"view.zoomIn", "Again.", {}}), ContainsSubstring("view.zoomIn"));
	CHECK_THROWS_WITH(keys.add({"transport.play", "An engine command's id.", {}}), ContainsSubstring("transport.play"));

	keys.bind({"H", "view.zoomIn"});
	keys.bind({"Mod+Num+", "view.zoomIn", Json::object(), "editor"});
	CHECK(keys.keysFor("view.zoomIn") == Strings{"H", "Ctrl+Num+"});
	keys.bind({"H", "transport.play"});
	CHECK(keys.keysFor("view.zoomIn") == Strings{"Ctrl+Num+"});
	CHECK(keys.keysFor("transport.play") == Strings{"NumEnter", "H"});

	CHECK_THROWS_WITH(keys.bind({"F5", "transport.fly"}), ContainsSubstring("transport.fly"));
	CHECK_THROWS_WITH(keys.bind({"F5", "transport.locate", {{"target", 5}}}), ContainsSubstring("target"));
	CHECK_THROWS_WITH(keys.bind({"Flux", "transport.play"}), ContainsSubstring("Flux"));
	CHECK(keys.keysFor("transport.locate", {{"target", 5}}).empty());
	CHECK_THROWS_WITH(keys.bind({"F5", "view.zoomIn", {{"factor", 2}}}), ContainsSubstring("view.zoomIn"));
}

TEST_CASE(
	"a modifier on its own can't be bound, since it only modifies the next key, but with other keys it can (#568)",
	"[unit]")
{
	engine::Engine engine;
	ui::EngineBinding binding(engine);
	for (const Platform platform : {Platform::Windows, Platform::Mac, Platform::Linux})
	{
		ui::KeyCommands keys(engine, binding, platform);
		keys.add({"view.zoomIn", "Zooms in.", {}});
		// Alt pressed and released on its own opens the menu bar.
		CHECK_THROWS_WITH(keys.bind({"Alt", "view.zoomIn"}), ContainsSubstring("Alt on its own"));
		// Shift and Ctrl on their own are no keys either, only modifiers of the next key: a command bound to one of
		// them would run at every press of it (#188).
		CHECK_THROWS_WITH(keys.bind({"Shift", "view.zoomIn"}), ContainsSubstring("Shift on its own"));
		CHECK_THROWS_WITH(keys.bind({"Ctrl", "view.zoomIn"}), ContainsSubstring("Ctrl on its own"));
		CHECK(keys.keysFor("view.zoomIn").empty());
		CHECK_NOTHROW(keys.bind({"Shift+Alt", "view.zoomIn"}));
		CHECK_NOTHROW(keys.bind({"Alt+H", "view.zoomIn"}));
		CHECK_NOTHROW(keys.bind({"Ctrl+H", "view.zoomIn"}));

		// The user's settings leave out an entry with one, as they do one with keys they can't read.
		const Strings before = keys.keysFor("view.zoomIn");
		keys.customize(Json::parse(R"([{"command": "view.zoomIn", "keys": ["Alt"]}])"), Json::array());
		CHECK(keys.keysFor("view.zoomIn") == before);
		keys.customize(Json::parse(R"([{"command": "view.zoomIn", "keys": ["Alt+J", "Alt"]}])"), Json::array());
		CHECK(keys.keysFor("view.zoomIn") == before);
		keys.customize(Json::parse(R"([{"command": "view.zoomIn", "keys": ["Shift"]}])"), Json::array());
		CHECK(keys.keysFor("view.zoomIn") == before);
		keys.customize(Json::parse(R"([{"command": "view.zoomIn", "keys": ["Ctrl"]}])"), Json::array());
		CHECK(keys.keysFor("view.zoomIn") == before);
		keys.customize(Json::parse(R"([{"command": "view.zoomIn", "keys": ["Alt+J"]}])"), Json::array());
		CHECK(keys.keysFor("view.zoomIn").size() == 1);
	}

	// Right Alt is written as Alt, not as an unknown key.
	CHECK(ui::keyName(ui::KeyPress{Rml::Input::KI_RMENU, Rml::Input::KM_ALT}, Platform::Windows) == "Alt");
	CHECK(ui::keySetting(ui::KeyPress{Rml::Input::KI_RMENU, Rml::Input::KM_ALT}, Platform::Windows) == "Alt");
	// The modifier keys can be pressed on their own too, as a test that holds them does (#188).
	CHECK(ui::parseKeys("Shift").key == Rml::Input::KI_LSHIFT);
	CHECK(ui::parseKeys("Ctrl").key == Rml::Input::KI_LCONTROL);
	CHECK(ui::parseKeys("Alt").key == Rml::Input::KI_LMENU);
	CHECK(ui::keyName(ui::parseKeys("Shift"), Platform::Windows) == "Shift");
	CHECK(ui::keyName(ui::parseKeys("Ctrl"), Platform::Windows) == "Ctrl");
	// A modifier on its own is no key; a key with a modifier after it is.
	CHECK(ui::modifierAlone(ui::parseKeys("Shift")));
	CHECK(ui::modifierAlone(ui::parseKeys("Ctrl")));
	CHECK(ui::modifierAlone(ui::parseKeys("Alt")));
	CHECK(!ui::modifierAlone(ui::parseKeys("Shift+K")));
	CHECK(!ui::modifierAlone(ui::parseKeys("Shift+Alt")));
}

TEST_CASE("key commands check a command and its parameters, for keys and menu items (#446)", "[unit]")
{
	engine::Engine engine;
	ui::EngineBinding binding(engine);
	ui::KeyCommands keys(engine, binding, Platform::Windows);
	keys.add({"view.zoomIn", "Zooms in.", {}});

	CHECK_NOTHROW(keys.check("transport.play", Json::object()));
	CHECK_NOTHROW(keys.check("transport.locate", {{"target", "leftLocator"}}));
	CHECK_NOTHROW(keys.check("view.zoomIn", Json::object()));

	// A typo in the command, parameters the engine's command doesn't take or of the wrong type, and parameters for a
	// UI command, which takes none.
	CHECK_THROWS_AS(keys.check("transport.ply", Json::object()), std::invalid_argument);
	CHECK_THROWS_WITH(keys.check("transport.ply", Json::object()), ContainsSubstring("transport.ply"));
	CHECK_THROWS_WITH(keys.check("transport.locate", {{"target", 5}}), ContainsSubstring("target"));
	CHECK_THROWS_WITH(keys.check("transport.locate", {{"traget", "leftLocator"}}), ContainsSubstring("traget"));
	CHECK_THROWS_WITH(keys.check("transport.play", Json::array()), ContainsSubstring("transport.play"));
	CHECK_THROWS_WITH(keys.check("view.zoomIn", {{"factor", 2}}), ContainsSubstring("view.zoomIn"));
}

TEST_CASE("keys pressed in GNUbase's UI run the engine's commands from the default key map", "[ui]")
{
	test::UiApp app;
	app.show("keycommands.rml");
	app.call("transport.set", {{"left", 48000}, {"right", 96000}});

	press(app, "Space");
	REQUIRE(app.waitUntil([&app] { return playing(app); }));
	press(app, "Num0");
	REQUIRE(app.waitUntil([&app] { return !playing(app); }));
	press(app, "Num2");
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("position") == 96000; }));

	// Mod is the platform's command key, so the same keys undo everywhere. The UI sent the command through its
	// engine client, as for a click on a button.
	app.call("track.add", {{"type", "audio"}});
	press(app, "Mod+Z");
	REQUIRE(app.waitUntil([&app] { return app.call("history.get").at("position") == 0; }));
	const Json undone = lastCommand(app, "history.undo");
	REQUIRE(!undone.is_null());
	CHECK(undone.at("client") == "ui");
}

TEST_CASE("the same keys run the command of the focus zone they're pressed in", "[ui]")
{
	test::UiApp app;
	app.show("keycommands.rml");
	ui::KeyCommands& keys = app.keys();
	Recorder recorder(keys);
	keys.bind({"Up", "test.project", Json::object(), "project"});
	keys.bind({"Up", "test.editor", Json::object(), "editor"});
	keys.bind({"Down", "test.lower", Json::object(), "lower"});
	keys.bind({"F5", "test.anywhere"});

	click(app, "#project");
	press(app, "Up");
	press(app, "Down");
	press(app, "F5");
	CHECK(recorder.take() == Strings{"test.project in project", "test.anywhere in project"});

	// A zone inside another: its own bindings first, then the outer zone's, then those that apply everywhere, which
	// get the innermost zone.
	click(app, "#editor");
	press(app, "Up");
	press(app, "Down");
	press(app, "F5");
	CHECK(recorder.take() == Strings{"test.editor in editor", "test.lower in lower", "test.anywhere in editor"});

	click(app, "#meters"); // in the lower zone, no zone of its own
	press(app, "Up");
	press(app, "Down");
	CHECK(recorder.take() == Strings{"test.lower in lower"});

	click(app, "#outside");
	press(app, "Up");
	press(app, "F5");
	CHECK(recorder.take() == Strings{"test.anywhere"});

	// Lock keys don't change what a key does.
	using namespace Rml::Input;
	CHECK(keys.press(app.main(), {KI_F5, KM_NUMLOCK | KM_CAPSLOCK}));
	CHECK_FALSE(keys.press(app.main(), {KI_F5, KM_SHIFT}));
	CHECK(recorder.take() == Strings{"test.anywhere"});

	// Keys from the OS take the same way.
	SDL_Event event{};
	event.type = SDL_EVENT_KEY_DOWN;
	event.key.windowID = app.main().id();
	event.key.key = SDLK_F5;
	event.key.scancode = SDL_SCANCODE_F5;
	event.key.down = true;
	REQUIRE(SDL_PushEvent(&event));
	REQUIRE(app.waitUntil([&recorder] { return !recorder.ran.empty(); }));
	CHECK(recorder.take() == Strings{"test.anywhere"});
}

TEST_CASE("elements keep the keys they use, and a modal dialog keeps every key", "[ui]")
{
	test::UiApp app;
	app.show("keycommands.rml");
	Recorder recorder(app.keys());
	app.keys().bind({"F5", "test.anywhere"});

	// A text field keeps what's typed into it, and a focused button is clicked by Space: neither starts playback.
	click(app, "#name");
	press(app, "Space");
	press(app, "F5");
	click(app, "#apply");
	press(app, "Space");
	press(app, "Num1"); // a later command, to wait for
	REQUIRE(app.waitUntil([&app] { return !lastCommand(app, "transport.locate").is_null(); }));
	CHECK_FALSE(playing(app));
	CHECK(recorder.take().empty());

	// The button doesn't use F5.
	press(app, "F5");
	CHECK(recorder.take() == Strings{"test.anywhere"});

	// A focused knob turns with the arrow keys, which then don't run their command.
	app.keys().bind({"Up", "test.anywhere"});
	click(app, "#pan");
	press(app, "Up");
	CHECK(app.ui().dom(std::nullopt, "#pan", 0).at("elements")[0].at("attributes").at("value") == "1");
	CHECK(recorder.take().empty());

	// A text field keeps its arrow keys, also those it can't use at its first or last line or character and that
	// move the focus to no other control (Down would move it to the button below: nav).
	app.keys().bind({"Left", "test.anywhere"});
	app.keys().bind({"Right", "test.anywhere"});
	click(app, "#name");
	for (const char* key : {"Up", "Left", "Right"})
		press(app, key);
	CHECK(recorder.take().empty());
	app.keys().bind({"Alt+Up", "test.anywhere"});
	press(app, "Alt+Up"); // a key it doesn't use
	CHECK(recorder.take() == Strings{"test.anywhere"});

	// No key runs a command while a modal dialog has the focus, so typing into it never edits the project.
	Rml::ElementDocument* dialog =
		app.main().context().LoadDocument(std::string(GNUBASE_TEST_DATA_DIR) + "/ui/automation-dialog.rml");
	REQUIRE(dialog != nullptr);
	dialog->Show(Rml::ModalFlag::Modal);
	press(app, "F5");
	click(app, "#ok");
	press(app, "F5");
	CHECK(recorder.take().empty());
	dialog->Close();
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#outside");
	press(app, "F5");
	CHECK(recorder.take() == Strings{"test.anywhere"});
}

TEST_CASE("a command that runs while its key is held ends when the key goes up", "[ui]")
{
	test::UiApp app;
	app.show("keycommands.rml");
	ui::KeyCommands& keys = app.keys();
	int pressed = 0;
	int released = 0;
	keys.add({"test.hold", "Runs while held.", [&pressed](ui::Window&, Rml::Element*) { ++pressed; },
		[&released] { ++released; }});
	keys.bind({"Shift+F5", "test.hold"});

	// The key goes up after Shift: it ends the command all the same, once.
	app.ui().key(std::nullopt, "Shift+F5", ui::KeyAction::Down);
	CHECK(pressed == 1);
	CHECK(released == 0);
	app.ui().key(std::nullopt, "F6", ui::KeyAction::Up);
	CHECK(released == 0);
	app.ui().key(std::nullopt, "F5", ui::KeyAction::Up);
	CHECK(released == 1);
	app.ui().key(std::nullopt, "F5", ui::KeyAction::Up);
	CHECK(released == 1);

	// Pressed and released at once, and ended when the window loses the keyboard focus.
	app.ui().key(std::nullopt, "Shift+F5");
	CHECK(pressed == 2);
	CHECK(released == 2);
	app.ui().key(std::nullopt, "Shift+F5", ui::KeyAction::Down);
	CHECK(pressed == 3);
	// A key that RmlUi can't map, such as a letter of another layout or a media key, is KI_UNKNOWN too, and ends
	// nothing (#569).
	app.shell().keyReleased(app.main(), ui::KeyPress{Rml::Input::KI_UNKNOWN, 0});
	CHECK(released == 2);
	app.ui().arrange(std::nullopt, "deactivate"); // the window loses the keyboard focus
	CHECK(released == 3);

	// A button that starts it ends it the same way.
	keys.start("test.hold", Json::object(), app.main(), nullptr);
	CHECK(pressed == 4);
	CHECK(released == 3);
	keys.release("test.hold");
	CHECK(released == 4);

	// Run without a key or button to end it, as a menu item or a script runs it, it runs once: run, then release
	// (#566, #569).
	keys.run("test.hold", Json::object(), app.main(), nullptr);
	CHECK(pressed == 5);
	CHECK(released == 5);
}

TEST_CASE("the OS's key repeats run only the commands that ask for them, such as transposing (#2109)", "[ui]")
{
	test::UiApp app;
	app.show("keycommands.rml");
	ui::KeyCommands& keys = app.keys();
	int repeated = 0;
	int once = 0;
	int held = 0;
	ui::UiCommand repeating(
		"test.repeating", "Runs again on key repeats.", [&repeated](ui::Window&, Rml::Element*) { ++repeated; });
	repeating.repeats = true;
	keys.add(std::move(repeating));
	keys.add({"test.once", "Runs once per press.", [&once](ui::Window&, Rml::Element*) { ++once; }});
	keys.add({"test.held", "Runs while held.", [&held](ui::Window&, Rml::Element*) { ++held; }, [] {}});
	keys.bind({"F5", "test.repeating"});
	keys.bind({"F6", "test.once"});
	keys.bind({"F7", "test.held"});

	// A press, two repeats, the key up.
	const auto hold = [&app](const char* key)
	{
		app.ui().key(std::nullopt, key, ui::KeyAction::Down);
		app.ui().key(std::nullopt, key, ui::KeyAction::Repeat);
		app.ui().key(std::nullopt, key, ui::KeyAction::Repeat);
		app.ui().key(std::nullopt, key, ui::KeyAction::Up);
	};
	hold("F5");
	CHECK(repeated == 3);
	hold("F6");
	CHECK(once == 1);
	hold("F7");
	CHECK(held == 1);

	// Holding Space starts playback once, not on and off with every repeat.
	hold("Space");
	press(app, "Num1"); // a command after the toggles, so that they are in the log once it ran
	REQUIRE(app.waitUntil([&app] { return !lastCommand(app, "transport.locate").is_null(); }));
	const Json log = app.call("engine.commandLog").at("commands");
	CHECK(std::count_if(log.begin(), log.end(),
			  [](const Json& entry) { return entry.at("command") == "transport.toggle"; }) == 1);
	CHECK(playing(app));

	// The OS's repeats come the same way, with SDL's repeat flag: F6's runs nothing, F5's runs again.
	const auto sdlKey = [&app](SDL_EventType type, SDL_Keycode key, SDL_Scancode place, bool repeat)
	{
		SDL_Event event{};
		event.type = type;
		event.key.windowID = app.main().id();
		event.key.key = key;
		event.key.scancode = place;
		event.key.down = type == SDL_EVENT_KEY_DOWN;
		event.key.repeat = repeat;
		REQUIRE(SDL_PushEvent(&event));
	};
	for (const auto& [key, place] : {std::pair{SDLK_F6, SDL_SCANCODE_F6}, std::pair{SDLK_F5, SDL_SCANCODE_F5}})
	{
		sdlKey(SDL_EVENT_KEY_DOWN, key, place, false);
		sdlKey(SDL_EVENT_KEY_DOWN, key, place, true);
		sdlKey(SDL_EVENT_KEY_DOWN, key, place, true);
		sdlKey(SDL_EVENT_KEY_UP, key, place, false);
	}
	REQUIRE(app.waitUntil([&repeated] { return repeated == 6; })); // F5's come after F6's
	CHECK(once == 2);
}

TEST_CASE(
	"the reference's default keys for tracks, Project Setup, instruments, chord pads and workspaces (#2934)", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	const auto name = [](const char* keys) { return ui::keyName(ui::parseKeys(keys)); };
	const std::vector<std::pair<const char*, const char*>> defaults{{"T", "project.addTrack"},
		{"Shift+Delete", "track.removeSelected"}, {"Shift+S", "window.projectSetup"}, {"F11", "window.instrumentRack"},
		{"Mod+Shift+C", "window.chordPads"}, {"Mod+Num0", "window.addWorkspace"}, {"Alt+U", "window.updateWorkspace"}};
	const Json assignments = app.keys().assignments();
	for (const auto& [keys, command] : defaults)
	{
		INFO(keys);
		CHECK(app.keys().keysFor(command) == Strings{name(keys)});
		// No other command has them, in any zone.
		int owners = 0;
		for (const Json& each : assignments)
			for (const Json& key : each.at("keys"))
				owners += key == name(keys) ? 1 : 0;
		CHECK(owners == 1);
	}

	const auto exists = [&app](const char* selector)
	{ return !app.ui().dom(std::nullopt, selector, 0).at("elements").empty(); };
	const auto showing = [&app](const char* panel) { return app.appUi().docking().showing(panel); };
	const auto tracks = [&app] { return app.call("project.get").at("tracks").size(); };

	const auto updatesWorkspace = [&app] { return !lastCommand(app, "workspace.update").is_null(); };

	// A text field keeps them: they type or do nothing.
	Rml::ElementDocument* document = app.main().context().GetFocusElement()->GetOwnerDocument();
	Rml::ElementPtr made = document->CreateElement("input");
	made->SetAttribute("type", "text");
	Rml::Element* field = document->AppendChild(std::move(made));
	app.shell().step(std::chrono::milliseconds(0));
	const uint64_t track = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&app] { return app.appUi().trackList() != nullptr; }));
	app.appUi().trackList()->select({track});
	const size_t before = tracks();
	const bool pads = showing("chordPads");
	REQUIRE(!showing("instruments"));
	field->Focus();
	for (const auto& [keys, command] : defaults)
		press(app, keys);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!exists("#add-track-dialog"));
	CHECK(app.shell().find(app.appUi().settingsWindow()) == nullptr);
	CHECK(!exists("#workspace-name"));
	CHECK(showing("chordPads") == pads);
	CHECK(!showing("instruments"));
	CHECK(tracks() == before); // answered after any command a key sent
	CHECK(!updatesWorkspace());
	field->Blur();
	document->RemoveChild(field);
	document->Focus();

	// Elsewhere they run their commands.
	press(app, "F11");
	REQUIRE(app.waitUntil([&] { return showing("instruments"); }));
	press(app, "Mod+Shift+C");
	REQUIRE(app.waitUntil([&] { return showing("chordPads") != pads; }));
	press(app, "Shift+Delete"); // an empty track goes without a question
	REQUIRE(app.waitUntil([&] { return tracks() == before - 1; }));
	press(app, "Alt+U");
	REQUIRE(app.waitUntil(updatesWorkspace));
	press(app, "Shift+S");
	const auto settings = [&app] { return app.appUi().settingsWindow(); };
	REQUIRE(app.waitUntil(
		[&]
		{
			return app.shell().find(settings()) != nullptr &&
				!app.ui().dom(settings(), "#project-setup", 0).at("elements").empty();
		}));
	app.shell().requestClose(settings());
	REQUIRE(app.waitUntil([&] { return app.shell().find(settings()) == nullptr; }));
	press(app, "T");
	REQUIRE(app.waitUntil([&] { return exists("#add-track-dialog"); }));
	click(app, "#add-track-cancel");
	REQUIRE(app.waitUntil([&] { return !exists("#add-track-dialog"); }));
	press(app, "Mod+Num0");
	REQUIRE(app.waitUntil([&] { return exists("#workspace-name"); }));
}

TEST_CASE("the user's own Shift+Delete replaces Remove Selected Tracks', whose own key works in every window", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const auto tracks = [&app] { return app.call("project.get").at("tracks").size(); };
	const size_t before = tracks();
	REQUIRE(app.waitUntil([&app] { return app.appUi().trackList() != nullptr; }));
	app.appUi().trackList()->select({track});

	// Shift+Delete on a command without a default key, as a user may have set it before GNUbase bound it (#2934).
	Json keys = Json::array({{{"command", "automation.punchOut"}, {"keys", {"Shift+Delete"}}}});
	app.call("settings.set", {{"key", "ui.keyCommands"}, {"value", keys}});
	REQUIRE(app.waitUntil([&app] { return !app.keys().keysFor("automation.punchOut").empty(); }));
	press(app, "Shift+Delete");
	REQUIRE(app.waitUntil([&app] { return !lastCommand(app, "automation.punchOut").is_null(); }));
	CHECK(tracks() == before);

	// The mixer window has no project zone around its focus.
	keys.push_back({{"command", "track.removeSelected"}, {"keys", {"Mod+Alt+F9"}}});
	app.call("settings.set", {{"key", "ui.keyCommands"}, {"value", keys}});
	REQUIRE(app.waitUntil([&app] { return !app.keys().keysFor("track.removeSelected").empty(); }));
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.appUi().mixer(1) != nullptr; }));
	app.appUi().trackList()->select({track});
	app.ui().key(app.appUi().mixerWindow(1), "Mod+Alt+F9"); // an empty track goes without a question
	REQUIRE(app.waitUntil([&] { return tracks() == before - 1; }));
}

TEST_CASE("Shift+Delete in the mixer window brings the project window with its question to the front (#2934)", "[ui]")
{
	std::vector<ui::WindowId> raised;
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 1920}});
	const auto tracks = [&app] { return app.call("project.get").at("tracks").size(); };
	const size_t before = tracks();
	REQUIRE(app.waitUntil([&app] { return app.appUi().trackList() != nullptr; }));
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.appUi().mixer(1) != nullptr; }));
	app.shell().step(std::chrono::milliseconds(0));
	app.appUi().trackList()->select({track});
	app.shell().onRaise([&raised](ui::WindowId id) { raised.push_back(id); });
	const auto questions = [&app]
	{ return app.ui().dom(app.main().id(), "#remove-tracks-dialog", 0).at("elements").size(); };

	app.ui().key(app.appUi().mixerWindow(1), "Shift+Delete");
	CHECK(questions() == 1);
	CHECK(raised == std::vector<ui::WindowId>{app.main().id()});
	app.ui().key(app.appUi().mixerWindow(1), "Shift+Delete"); // the same question again
	CHECK(questions() == 1);
	CHECK(raised == std::vector<ui::WindowId>{app.main().id(), app.main().id()});
	CHECK(tracks() == before);
}

TEST_CASE("Shift+Delete in the chord pads, the pool, the arranger editor and the settings window leaves the project's "
		  "tracks alone, unless the user bound it (#2934)",
	"[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const auto tracks = [&app] { return app.call("project.get").at("tracks").size(); };
	const size_t before = tracks();
	REQUIRE(app.waitUntil([&app] { return app.appUi().trackList() != nullptr; }));
	ui::WindowId window = app.main().id();
	const std::string place = GENERATE("chordPads", "pool", "arranger", "settings");
	INFO(place);
	if (place == "arranger")
	{
		app.keys().run("window.arranger", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return app.shell().find(app.appUi().arrangerWindow()) != nullptr; }));
		window = app.appUi().arrangerWindow();
	}
	else if (place == "settings")
	{
		app.keys().run("window.audioConnections", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return app.shell().find(app.appUi().settingsWindow()) != nullptr; }));
		window = app.appUi().settingsWindow();
		// The window opens with the focus in its search field, which would take the key.
		app.ui().click(window, at("#settings-audioConnections"), ui::MouseButton::Left, 1, {});
	}
	else
	{
		app.appUi().docking().open(place);
	}
	app.shell().step(std::chrono::milliseconds(0));
	if (place == "chordPads" || place == "pool")
	{
		app.ui().click(
			window, {place == "pool" ? "#pool" : ".chord-pad", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}
	app.appUi().trackList()->select({track});
	app.ui().key(window, "Shift+Delete");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(tracks() == before); // answered after any command the key sent

	app.call("settings.set",
		{{"key", "ui.keyCommands"},
			{"value", Json::array({{{"command", "track.removeSelected"}, {"keys", {"Shift+Delete"}}}})}});
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().key(window, "Shift+Delete"); // an empty track goes without a question
	REQUIRE(app.waitUntil([&] { return tracks() == before - 1; }));
}
