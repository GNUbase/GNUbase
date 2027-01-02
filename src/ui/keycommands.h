// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/shell.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
}

// Key commands (#57): keys bound to commands, which are the engine's commands by name plus the UI's own, run for the
// keys that no element used, by the focus zone they were pressed in. docs/features/key-commands.md describes them.
namespace gnubase::ui
{
	enum class Platform : uint8_t
	{
		Windows,
		Mac,
		Linux,
	};

	// The platform GNUbase was built for.
	Platform buildPlatform();

	// What pressing a key does with it: press and release it, or only press it (down) or release it (up), e.g. to
	// hold Forward, which winds while its key is down; repeat is one of the OS's key repeats of a key held down
	// (#2109).
	enum class KeyAction : uint8_t
	{
		Press,
		Down,
		Up,
		Repeat,
	};

	// Hands the key to the window's context as the window system delivers the user's, which is what pressing it does
	// there: presses it unless the action is Up, and releases it unless it is Down or Repeat. A press that no element
	// used runs its key command (Shell::unusedKey), a release ends the command the key runs (Shell::keyReleased), and
	// after them the shell's input handler runs and the window draws what changed. Returns whether an element used
	// the press.
	bool pressKey(Shell& shell, Window& window, const KeyPress& pressed, KeyAction action);

	// Reads a modifier as parseKeys does, e.g. "Mod" or "shift": an Rml::Input::KeyModifier flag. Throws
	// std::invalid_argument for one it doesn't know.
	int parseModifier(const std::string& name, Platform platform = buildPlatform());

	// Reads keys written like "Space", "Mod+S", "Shift+Alt+F5" or "Ctrl+Num+", in any case. Modifiers: Mod, the
	// platform's command key (Cmd on macOS, Ctrl elsewhere), Ctrl, Alt (or Opt), Shift and Meta (or Cmd). Keys:
	// letters, digits, F1 to F24, Enter, Escape, Tab, Backspace, Delete, Insert, Home, End, PageUp, PageDown, Up, Down,
	// Left, Right, Space, the punctuation keys . , - +, Alt on its own, and on the numeric keypad Num0 to Num9,
	// NumEnter, Num* Num/ Num+ Num- and Num. . Throws std::invalid_argument, naming what it can't read.
	KeyPress parseKeys(const std::string& keys, Platform platform = buildPlatform());

	// The keys as the platform writes them, modifiers first in the order Ctrl, Alt, Shift, Cmd: "Ctrl+Shift+Z",
	// "Shift+Cmd+Z" on macOS.
	std::string keyName(const KeyPress& keys, Platform platform = buildPlatform());

	// The keys as the user settings write them (ui.keyCommands), the same on every platform: Mod for the platform's
	// command key, modifiers first in the order Mod, Ctrl, Alt, Shift, Meta, e.g. "Mod+Shift+K"; parseKeys reads it.
	std::string keySetting(const KeyPress& keys, Platform platform = buildPlatform());

	// A command of the UI's own, such as zooming or opening a window. run gets the window the key went to and the
	// focus zone (see KeyCommands::press), or null.
	struct UiCommand
	{
		UiCommand(std::string id, std::string description, std::function<void(Window& window, Rml::Element* zone)> run,
			std::function<void()> release = {})
			: id(std::move(id)), description(std::move(description)), run(std::move(run)), release(std::move(release))
		{
		}

		std::string id; // "area.action" like the engine's commands, e.g. "view.zoomIn"
		std::string description;
		std::function<void(Window& window, Rml::Element* zone)> run;
		// For a command that runs while its key or button is held, such as winding: when it goes up. Optional.
		std::function<void()> release;
		// Runs again on each of the OS's key repeats while its key is held, such as transposing with Up (#2109);
		// others run once per press.
		bool repeats = false;
	};

	// Keys bound to a command, with the parameters an engine command gets, in a focus zone or, without one, everywhere.
	struct KeyBinding
	{
		KeyBinding(std::string keys, std::string command, engine::Json parameters = engine::Json::object(),
			std::string zone = {})
			: keys(std::move(keys)), command(std::move(command)), parameters(std::move(parameters)),
			  zone(std::move(zone))
		{
		}

		std::string keys; // as parseKeys reads them
		std::string command;
		engine::Json parameters;
		std::string zone;
	};

	// GNUbase's default key map, the reference's (manual pp. 1560-1573) for the commands that exist so far.
	std::vector<KeyBinding> defaultKeyMap();

	// The command that an element runs by its tool, nudge, control, time, field or toggle attribute, e.g. "tool.split"
	// for tool="split" or "window.leftZone" for toggle="left"; empty when it has none or the attribute names no
	// command.
	std::string impliedCommand(const Rml::Element& element);

	// The commands that keys run, and the key map. Used on the UI thread only.
	class KeyCommands
	{
	public:
		// The engine's commands, which run through the binding, with the default key map.
		KeyCommands(engine::Engine& engine, EngineBinding& binding, Platform platform = buildPlatform());

		// Adds a command of the UI's own. Throws std::invalid_argument if a command has its id.
		void add(UiCommand command);
		// Removes a command of the UI's own with its keys, e.g. a user script that is gone. Does nothing for a command
		// it doesn't have.
		void remove(const std::string& id);

		// Checks that a key, a menu item or a button can run the command with these parameters: throws
		// std::invalid_argument, naming the command, for a command it doesn't know, parameters that the engine's
		// command doesn't take (its parameter schema), or parameters other than an empty object for a UI command,
		// which takes none.
		void check(const std::string& command, const engine::Json& parameters) const;

		// Binds the keys to a command in a zone, replacing what they did there. Throws std::invalid_argument for keys
		// it can't read or Alt on its own, which opens the menu bar, or a command and parameters that check refuses.
		void bind(const KeyBinding& binding);

		// What the command does: the description of the UI's or the engine's command, empty for one it doesn't know.
		std::string description(const std::string& command) const;

		// Whether the command is one of the engine's, not of the UI's own.
		bool isEngineCommand(const std::string& command) const { return m_engineCommands.count(command) != 0; }

		// The keys bound to the command with these parameters, in every zone, as the platform writes them, e.g. for a
		// menu item.
		std::vector<std::string> keysFor(
			const std::string& command, const engine::Json& parameters = engine::Json::object()) const;

		// The first of those keys, for a menu that shows only one, such as macOS's.
		std::optional<KeyPress> keyFor(
			const std::string& command, const engine::Json& parameters = engine::Json::object()) const;

		// The tooltip text of an element whose title attribute is title: the keys bound to the command that the
		// element runs, in parentheses as keyName writes them and all of them separated by ", ", or "!" at the end
		// when it has none (reference manual p. 1554). Controls whose command the UI doesn't know keep title.
		std::string tooltipText(const Rml::Element& element, const std::string& title) const;

		// Runs the command that the keys, pressed in the window, are bound to. The focus zones are the elements with a
		// focuszone attribute around the focused element: the innermost zone's binding counts first, then the outer
		// zones', then the one for everywhere. A UI command gets the zone of its binding, or for one bound everywhere
		// the innermost zone. Lock keys don't count, and nothing runs while a modal document has the focus. A focused
		// text field keeps the arrow keys without modifiers, also those it can't use at its first or last line or
		// character, which the text field lets through. Returns whether a command ran.
		bool press(Window& window, const KeyPress& keys);
		// The binding that press would run for the keys in the window now, with its zone, or nullopt.
		std::optional<KeyBinding> bound(Window& window, const KeyPress& keys) const;
		// The innermost focus zone around the element with the focus in the window, or null: the zone a command that
		// keys run everywhere gets there. A command that a remote control runs in the window gets it too, as its key
		// would.
		static Rml::Element* focusZone(Window& window);
		// The key went up: ends the commands that its presses run while it is held (UiCommand::release), whatever
		// the modifiers are now. focusLost ends every one, as when the window lost the keyboard focus.
		void released(const KeyPress& keys);

		// Runs a command once, e.g. for a menu item or a script: one that runs while held (UiCommand::release) runs and
		// ends at once, as a key pressed and released at once does.
		void run(const std::string& command, const engine::Json& parameters, Window& window, Rml::Element* zone);
		// Runs a command as its key going down does: one that runs while held goes on until release, e.g. for a button
		// that is held and released.
		void start(const std::string& command, const engine::Json& parameters, Window& window, Rml::Element* zone);
		// Ends a command that runs while held, as its key going up would, e.g. for a button released.
		void release(const std::string& command);
		// The window that run sent the engine command of this request from, for a dialog about its result, or 0 if
		// none, e.g. for a command sent through the binding directly. Each is kept for commands of keepSentFrom only,
		// until it is asked for (#2096).
		WindowId sentFrom(engine::RequestId request);
		void keepSentFrom(std::string command) { m_keepSentFrom.insert(std::move(command)); }

		// The user's key commands and macros, as the user settings ui.keyCommands and ui.macros have them: each entry
		// of keyCommands gives a command, with its parameters, all its keys, which replace its default keys in every
		// zone of its default bindings (everywhere if it has none) and win over other commands' keys there. A macro
		// runs its commands one after the other as the command "macro.<name>"; macros in macros don't run. Replaces
		// what an earlier call gave. Entries with a command check refuses or keys parseKeys can't read are left out
		// and logged, so that settings from another GNUbase version never stop the UI.
		void customize(const engine::Json& keyCommands, const engine::Json& macros);

		// Every command a key can run, for the key commands dialog, by area: the UI's commands, the engine's that
		// change something and run without parameters, each command with the parameters of a default binding, and
		// Trigger Arranger Event 1 to 9 (arranger.trigger with number, reference manual p. 411) without keys. Each is
		// {command, parameters, description, zone, keys}, keys being the default keys as keySetting writes them; macros
		// aren't in it.
		engine::Json commands() const;

		// Every key that runs a command now, for the key commands assignments export: the effective bindings (the
		// defaults with the user's key commands over them), grouped by command and parameters and sorted by command.
		// Each is {command, parameters, keys}, keys being the key names as the platform writes them (keyName).
		engine::Json assignments() const;

		// Says when the command can run, for menu items (ui/mainmenu.h): enabled gets the window and the zone it
		// would run in. Throws std::invalid_argument for a command it doesn't know.
		void enableWhen(const std::string& command, std::function<bool(Window& window, Rml::Element* zone)> enabled);

		// Says where the default keys that the command has everywhere don't run it, by the window and the focused
		// element, which may be null. Keys that the user gave it run it there too. Throws std::invalid_argument for a
		// command it doesn't know.
		void keepDefaultKeysOut(
			const std::string& command, std::function<bool(const Window& window, const Rml::Element* focus)> out);

		// Whether the command exists and can run in the window and zone now: what enableWhen says, or true.
		bool canRun(const std::string& command, Window& window, Rml::Element* zone) const;

		// Says when a menu item of the command, with its parameters, shows as checked (ui/mainmenu.h), such as the
		// record mode that is set. Throws std::invalid_argument for a command it doesn't know.
		void checkWhen(const std::string& command, std::function<bool(const engine::Json& parameters)> checked);

		// Whether a menu item of the command and parameters is checked now, or nullopt if checkWhen says nothing.
		std::optional<bool> checked(const std::string& command, const engine::Json& parameters) const;

		// Changes whenever the keys bound to commands may have changed (bind, remove, customize), so that a menu works
		// out the keys it shows only then (ui/mainmenu.h).
		uint64_t bindingsRevision() const { return m_revision; }

	private:
		// Remembers a key that runs a command while it is held.
		void hold(int key, const std::string& command);

		struct Bound
		{
			std::string zone;
			KeyPress keys;
			std::string command;
			engine::Json parameters;
			bool custom = false; // the user's, not a default
		};

		struct Customized
		{
			std::string command;
			engine::Json parameters;
			std::vector<KeyPress> keys;
		};

		// What press runs for the keys in the window: the binding and the zone its command gets.
		std::optional<std::pair<Bound, Rml::Element*>> find(Window& window, const KeyPress& keys) const;
		// The default bindings with the user's key commands over them, into m_effective.
		void rebuild();
		bool isMacro(const std::string& command) const;

		EngineBinding& m_binding;
		Platform m_platform;
		std::map<std::string, engine::CommandInfo> m_engineCommands; // by name
		std::map<std::string, UiCommand> m_uiCommands;
		std::map<std::string, std::function<bool(Window&, Rml::Element*)>> m_enabled;             // by command
		std::map<std::string, std::function<bool(const engine::Json&)>> m_checked;                // by command
		std::map<std::string, std::function<bool(const Window&, const Rml::Element*)>> m_keptOut; // by command
		std::vector<Bound> m_bindings;    // the defaults, in the order they were bound
		std::vector<Customized> m_custom; // the user's key commands
		std::map<std::string, std::vector<std::pair<std::string, engine::Json>>> m_macros; // by command id
		std::vector<Bound> m_effective;                  // what the keys run: the defaults with the user's key commands
		std::vector<std::pair<int, std::string>> m_held; // the keys down with the commands they run while held
		uint64_t m_revision = 0;                         // of m_effective
		std::set<std::string> m_keepSentFrom;
		// By request; shared with the sends that afterAwaited holds.
		std::shared_ptr<std::map<engine::RequestId, WindowId>> m_sentFrom =
			std::make_shared<std::map<engine::RequestId, WindowId>>();
	};
}
