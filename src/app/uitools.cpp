// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/uitools.h"

#include "engine/schema.h"
#include "ui/automation.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace gnubase::app
{
	using engine::Json;

	namespace
	{
		// How long a tool waits for the UI thread, which may be busy, e.g. loading a project.
		constexpr std::chrono::seconds g_uiTimeout{10};
		// ui_wait checks its condition this often, for at most this long.
		constexpr std::chrono::milliseconds g_waitInterval{20};
		constexpr double g_maxWait = 60.0;

		Json object(Json properties, const std::vector<std::string>& required = {})
		{
			Json schema = {{"type", "object"}, {"additionalProperties", false}, {"properties", std::move(properties)}};
			if (!required.empty())
				schema["required"] = required;
			return schema;
		}

		Json windowProperty()
		{
			return {{"type", "integer"}, {"minimum", 1},
				{"description", "The window's id from ui_windows; the main window if left out."}};
		}

		// Keys held while using the mouse.
		Json modifiersProperty(const std::string& description)
		{
			return {{"type", "array"}, {"items", {{"enum", {"ctrl", "shift", "alt", "meta"}}}},
				{"description", description}};
		}

		// Where the mouse goes: an element by selector, or a point.
		Json targetProperties()
		{
			return {{"window", windowProperty()},
				{"selector",
					{{"type", "string"},
						{"description",
							"A CSS selector; the mouse goes to the centre of the element it matches, scrolled into "
							"view first if hidden. Fails if its centre stays outside the clipping region or window."}}},
				{"index",
					{{"type", "integer"}, {"minimum", 0},
						{"description", "Which of the elements the selector matches; 0, the first, if left out."}}},
				{"x",
					{{"type", "integer"},
						{"description", "Instead of a selector: the point in the window's pixels, with y."}}},
				{"y", {{"type", "integer"}, {"description", "The point's y, with x."}}}};
		}

		std::optional<ui::WindowId> windowOf(const Json& arguments)
		{
			if (const auto window = arguments.find("window"); window != arguments.end())
				return window->get<ui::WindowId>();
			return std::nullopt;
		}

		ui::Target targetOf(const Json& arguments)
		{
			ui::Target target;
			target.selector = arguments.value("selector", std::string());
			target.index = arguments.value("index", 0);
			if (arguments.contains("x") != arguments.contains("y"))
				throw std::invalid_argument("x and y go together: a point needs both");
			if (arguments.contains("x"))
				target.point = ui::Point{arguments.at("x").get<int>(), arguments.at("y").get<int>()};
			return target;
		}

		ui::MouseButton buttonOf(const Json& arguments)
		{
			const std::string button = arguments.value("button", std::string("left"));
			if (button == "right")
				return ui::MouseButton::Right;
			if (button == "middle")
				return ui::MouseButton::Middle;
			return ui::MouseButton::Left;
		}

		// Whether an element that ui_dom returned is visible and has the text, if one is given.
		bool shows(const Json& element, const std::string& text)
		{
			return element.at("visible").get<bool>() &&
				(text.empty() || element.value("text", std::string()).find(text) != std::string::npos);
		}

		// Runs task on the UI thread, at once if the caller is on it, and returns what it returned.
		template <typename Task> auto onUi(ui::Shell& shell, Caller caller, Task task)
		{
			if (caller == Caller::UiThread)
				return task();
			return ui::onUiThread(shell, std::move(task), g_uiTimeout);
		}

		// Waits until an element that the selector matches is visible, or until none is, and returns them.
		Json wait(
			ui::Shell& shell, Caller caller, const std::shared_ptr<ui::Automation>& automation, const Json& arguments)
		{
			const std::optional<ui::WindowId> window = windowOf(arguments);
			const auto selector = arguments.at("selector").get<std::string>();
			const auto text = arguments.value("text", std::string());
			const bool visible = arguments.value("visible", true);
			const double seconds = arguments.value("seconds", 5.0);
			const auto deadline = std::chrono::steady_clock::now() +
				std::chrono::milliseconds(std::llround(std::clamp(seconds, 0.0, g_maxWait) * 1000.0));
			while (true)
			{
				const Json elements = onUi(shell, caller,
					[automation, window, selector]
					{
						return automation->dom(window, selector, 0);
					}).at("elements");
				Json matching = Json::array();
				for (const Json& element : elements)
					if (visible ? shows(element, text)
								: text.empty() || element.value("text", std::string()).find(text) != std::string::npos)
						matching.push_back(element);
				const bool shown = std::any_of(
					matching.begin(), matching.end(), [&text](const Json& element) { return shows(element, text); });
				if (shown == visible)
					return {{"elements", std::move(matching)}};
				if (std::chrono::steady_clock::now() >= deadline)
				{
					std::string what = selector;
					if (!text.empty())
						what += " with the text \"" + text + '"';
					std::string message = "waited " + Json(seconds).dump() + " s, but ";
					message += visible ? "no visible element matches " + what : what + " is still visible";
					throw std::runtime_error(message);
				}
				if (caller == Caller::UiThread)
					shell.step(g_waitInterval); // lets the UI run, as the event loop does
				else
					std::this_thread::sleep_for(g_waitInterval);
			}
		}
	}

	std::vector<mcp::Server::Tool> uiTools(ui::Shell& shell, Caller caller)
	{
		std::vector<mcp::Server::Tool> tools;
		const auto automation = std::make_shared<ui::Automation>(shell);
		// Runs work with the arguments on the UI thread.
		const auto run = [&shell, caller, automation](auto work)
		{
			return [&shell, caller, automation, work](const Json& arguments)
			{ return onUi(shell, caller, [automation, work, arguments] { return work(*automation, arguments); }); };
		};
		const Json elementResult = object({{"element", {{"type", {"object", "null"}}}}}, {"element"});
		const Json focusResult = object({{"focus", {{"type", {"object", "null"}}}}}, {"focus"});

		tools.push_back({"ui_windows",
			"Lists GNUbase's open windows: each window's id, whether it's the main window, its title, its size in "
			"pixels, its dp "
			"ratio (pixels per density-independent pixel: its monitor's scale times the UI scale) and its documents "
			"(title, source file, whether visible and modal) and heldButtons, the mouse buttons (left, right, middle) "
			"that ui_click's action down holds there and that haven't gone up yet, and cursor, the mouse pointer the "
			"UI shows as its style sheets name it (empty for the OS's arrow). Tool windows of GNUbase's own, such as "
			"the plugin editor's header, are left out: they go with what they are glued to. Coordinates in the other "
			"ui_ tools are in the window's pixels, as in its screenshots.",
			object(Json::object()),
			object({{"windows", {{"type", "array"}}}, {"cursor", {{"type", "string"}}}}, {"windows", "cursor"}), true,
			run([](ui::Automation& ui, const Json& /*arguments*/) { return ui.windows(); })});

		const Json spread =
			object({{"median", {{"type", "number"}}}, {"p95", {{"type", "number"}}}, {"max", {{"type", "number"}}}},
				{"median", "p95", "max"});
		tools.push_back({"ui_frames",
			"How long the UI's frames take: count, the frames drawn since GNUbase started or since the last call with "
			"clear, and of the last 600 the median, the 95th percentile and the maximum in milliseconds. period is the "
			"time from one frame to the next, idle time included; frame is the work of one, which input (events and "
			"their listeners), tasks (the engine's events and values), update (style and layout) and draw (with the "
			"wait for the display's vsync) add up to. A frame draws every window that changed.",
			object({{"clear",
				{{"type", "boolean"}, {"description", "Forget the frames after reading them, to measure anew."}}}}),
			object({{"count", {{"type", "integer"}}}, {"period", spread}, {"frame", spread}, {"input", spread},
					   {"tasks", spread}, {"update", spread}, {"draw", spread}},
				{"count", "period", "frame", "input", "tasks", "update", "draw"}),
			false,
			run([](ui::Automation& ui, const Json& arguments) { return ui.frames(arguments.value("clear", false)); })});

		tools.push_back({"ui_dom",
			"Reads a window's DOM (RmlUi documents): its documents, or with selector the elements that the CSS "
			"selector matches (like querySelectorAll), each as a tree of elements with tag, id, classes, other "
			"attributes, a form control's value, a drop-down list's options (value, text, whether it's selected and "
			"userData when the option is marked data-i18n-user), "
			"pseudo-classes such as hover, focus or checked, whether it's visible, "
			"its border box in the window's pixels and its children, depth levels deep. Text is a child {\"text\": "
			"...}; an element whose children are left out has its text instead. Use depth 0 to get just the elements.",
			object({{"window", windowProperty()},
				{"selector", {{"type", "string"}, {"description", "A CSS selector."}}},
				{"depth",
					{{"type", "integer"}, {"minimum", 0}, {"description", "Levels of children; all if left out."}}}}),
			object({{"elements", {{"type", "array"}}}}, {"elements"}), true,
			run(
				[](ui::Automation& ui, const Json& arguments)
				{
					return ui.dom(
						windowOf(arguments), arguments.value("selector", std::string()), arguments.value("depth", -1));
				})});

		tools.push_back({"ui_accessibility",
			"Reads what a screen reader gets of a window: a tree of its controls and texts, each with an id, a role "
			"(window, dialog, button, toggleButton, checkBox, radioButton, comboBox, textField, slider, valueField, "
			"list, listItem, table, row, tab, menuBar, menu, menuItem, status or text), a name, optionally a "
			"description, a value, number with minimum and maximum, checked, expanded, selected, disabled, focusable, "
			"focused and modal, its box in the window's pixels and its children. Shorter than ui_dom, and it says what "
			"each control is and is called. While a modal dialog shows, it has only what that holds.",
			object({{"window", windowProperty()}}), object({{"window", {{"type", "object"}}}}, {"window"}), true,
			run([](ui::Automation& ui, const Json& arguments) { return ui.accessibility(windowOf(arguments)); })});

		tools.push_back({"ui_accessibility_action",
			"Does to a node of ui_accessibility, by its id, what a screen reader can: press clicks it, focus gives it "
			"the keyboard focus and scrolls it into view, increment and decrement step a slider or a value field as "
			"the Up and Down keys do. Fails for a node that is gone, disabled or can't do that.",
			object({{"window", windowProperty()}, {"id", {{"type", "integer"}, {"minimum", 1}}},
					   {"action", {{"type", "string"}, {"enum", {"press", "focus", "increment", "decrement"}}}}},
				{"id", "action"}),
			object(Json::object()), false,
			run(
				[](ui::Automation& ui, const Json& arguments)
				{
					return ui.act(windowOf(arguments), arguments.at("id").get<uint64_t>(),
						arguments.at("action").get<std::string>());
				})});

		tools.push_back({"ui_screenshot",
			"Takes a screenshot of a window, or with selector of the element it matches (its border box), as a PNG "
			"image in the window's pixels.",
			object(
				{{"window", windowProperty()}, {"selector", {{"type", "string"}, {"description", "A CSS selector."}}},
					{"index", {{"type", "integer"}, {"minimum", 0}}}}),
			nullptr, true, [&shell, caller, automation](const Json& arguments)
			{
				const ui::Image image = onUi(shell, caller, [automation, arguments]
					{ return automation->screenshot(windowOf(arguments), targetOf(arguments)); });
				return Json::binary(ui::encodePng(image)); // encoded on this thread, not the UI's
			}});

		tools.push_back({"ui_wait",
			"Waits until an element that the CSS selector matches is visible, and has the text if one is given; with "
			"visible false, until none is. Returns the elements the selector matches then (with the text), like "
			"ui_dom with depth 0, or an error after the seconds have passed.",
			object(
				{{"window", windowProperty()}, {"selector", {{"type", "string"}, {"description", "A CSS selector."}}},
					{"visible",
						{{"type", "boolean"},
							{"description", "False to wait until no element is visible; true if left out."}}},
					{"text", {{"type", "string"}, {"description", "A part of the element's text."}}},
					{"seconds",
						{{"type", "number"}, {"minimum", 0}, {"maximum", g_maxWait},
							{"description", "How long to wait at most; 5 if left out."}}}},
				{"selector"}),
			object({{"elements", {{"type", "array"}}}}, {"elements"}), true,
			[&shell, caller, automation](const Json& arguments)
			{ return wait(shell, caller, automation, arguments); }});

		Json moveProperties = targetProperties();
		moveProperties["modifiers"] = modifiersProperty("Keys held while moving.");
		tools.push_back({"ui_move",
			"Moves the mouse to the centre of an element or to a point, e.g. to hover over it, or with a button that "
			"ui_click's action down holds, to drag. Returns the element now under the mouse.",
			object(std::move(moveProperties)), elementResult, false,
			run(
				[](ui::Automation& ui, const Json& arguments)
				{
					return ui.move(windowOf(arguments), targetOf(arguments),
						arguments.value("modifiers", std::vector<std::string>()));
				})});

		Json clickProperties = targetProperties();
		clickProperties["button"] = {{"enum", {"left", "right", "middle"}}, {"description", "Left if left out."}};
		clickProperties["count"] = {{"type", "integer"}, {"minimum", 1}, {"maximum", 3},
			{"description", "2 for a double click; 1 if left out."}};
		clickProperties["modifiers"] = modifiersProperty("Keys held while clicking.");
		clickProperties["action"] = {{"type", "string"}, {"enum", {"click", "down", "up"}},
			{"description", "click (the default) presses and releases the button."}};
		tools.push_back({"ui_click",
			"Clicks the centre of the element that the CSS selector matches, or a point. The element must be visible. "
			"With action down the button stays pressed until an action up for it, and with neither selector nor x and "
			"y they press or release it where the mouse is: ui_move in between moves the mouse with the button held, "
			"and other tools run while it is, e.g. a settings change halfway through a drag. A button held in one "
			"window can't be used in another until it's let go there: ui_windows lists the held buttons. Returns the "
			"element under the mouse, the one that got the click unless another covers it.",
			object(std::move(clickProperties)), elementResult, false,
			run(
				[](ui::Automation& ui, const Json& arguments)
				{
					const std::string action = arguments.value("action", std::string("click"));
					const auto modifiers = arguments.value("modifiers", std::vector<std::string>());
					if (action == "click")
						return ui.click(windowOf(arguments), targetOf(arguments), buttonOf(arguments),
							arguments.value("count", 1), modifiers);
					if (arguments.value("count", 1) != 1)
						throw std::invalid_argument("count is for clicks; action " + action + " doesn't take one");
					if (action == "down")
						return ui.press(windowOf(arguments), targetOf(arguments), buttonOf(arguments), modifiers);
					return ui.release(windowOf(arguments), targetOf(arguments), buttonOf(arguments), modifiers);
				})});

		Json dragTarget = targetProperties();
		dragTarget.erase("window");
		Json from = object(dragTarget);
		from["description"] = "Where to press the button: selector and index, or x and y.";
		Json to = object(dragTarget);
		to["description"] = "Where to release it, the same way.";
		tools.push_back({"ui_drag",
			"Drags with the left button between elements or points, e.g. a fader's cap, "
			"finer with shift held. Fails if its ends can't both be in view; scrolling done "
			"to show them stays after failure. Returns the element under the mouse at the end.",
			object({{"window", windowProperty()}, {"from", std::move(from)}, {"to", std::move(to)},
					   {"modifiers", modifiersProperty("Keys held while dragging.")}},
				{"from", "to"}),
			elementResult, false,
			run(
				[](ui::Automation& ui, const Json& arguments)
				{
					return ui.drag(windowOf(arguments), targetOf(arguments.at("from")), targetOf(arguments.at("to")),
						arguments.value("modifiers", std::vector<std::string>()));
				})});

		Json dropProperties = targetProperties();
		dropProperties["files"] = {
			{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "The files' paths, at least one."}};
		tools.push_back({"ui_drop",
			"Drops files on an element or a point, as if dragged there from the OS's file manager, e.g. audio or MIDI "
			"files on the project window's event display to import them. Returns the element they were dropped on.",
			object(std::move(dropProperties), {"files"}), elementResult, false,
			run(
				[](ui::Automation& ui, const Json& arguments)
				{
					std::vector<std::filesystem::path> files;
					for (const Json& file : arguments.at("files"))
						files.push_back(std::filesystem::u8path(file.get<std::string>()));
					return ui.drop(windowOf(arguments), targetOf(arguments), files);
				})});

		Json wheelProperties = targetProperties();
		wheelProperties["dx"] = {{"type", "number"}, {"description", "Lines to the right; 0 if left out."}};
		wheelProperties["dy"] = {{"type", "number"}, {"description", "Lines down; 0 if left out."}};
		wheelProperties["modifiers"] = modifiersProperty("Keys held while turning the wheel.");
		tools.push_back({"ui_wheel",
			"Turns the mouse wheel over an element or a point, or where the mouse is, e.g. to scroll a list or turn "
			"a knob.",
			object(std::move(wheelProperties)), elementResult, false,
			run(
				[](ui::Automation& ui, const Json& arguments)
				{
					return ui.wheel(windowOf(arguments), targetOf(arguments), arguments.value("dx", 0.0F),
						arguments.value("dy", 0.0F), arguments.value("modifiers", std::vector<std::string>()));
				})});

		tools.push_back({"ui_key",
			"Presses and releases a key with modifiers, written like \"Enter\", \"Ctrl+Shift+S\" or \"Mod+Z\": "
			"letters, digits, F1 to F24, Enter, Escape, Tab, Backspace, Delete, Insert, Home, End, PageUp, PageDown, "
			"Up, Down, Left, Right, Space, . , - +, Alt on its own (which opens the menu bar on Windows and Linux), "
			"and on the keypad Num0 to Num9, NumEnter, Num* Num/ Num+ Num- Num.; modifiers Mod (the platform's "
			"command key: Cmd on macOS, Ctrl elsewhere), Ctrl, Shift, Alt and Meta (Cmd). A key that the focused "
			"element doesn't use runs its key command, e.g. Space starts or stops playback. With action down the key "
			"stays pressed until an action up for it, e.g. Num+, Forward, winds until then; action repeat after it is "
			"one of the OS's key repeats, which only some key commands run again, such as the key editor's Up and "
			"Down. Keys don't type text: use ui_text for that. Returns the element with the keyboard focus.",
			object({{"window", windowProperty()}, {"keys", {{"type", "string"}}},
					   {"action",
						   {{"type", "string"}, {"enum", {"press", "down", "up", "repeat"}},
							   {"description", "press (the default) presses and releases the key."}}}},
				{"keys"}),
			focusResult, false,
			run(
				[](ui::Automation& ui, const Json& arguments)
				{
					const std::string action = arguments.value("action", std::string("press"));
					ui::KeyAction keyAction = ui::KeyAction::Press;
					if (action == "down")
						keyAction = ui::KeyAction::Down;
					else if (action == "up")
						keyAction = ui::KeyAction::Up;
					else if (action == "repeat")
						keyAction = ui::KeyAction::Repeat;
					return ui.key(windowOf(arguments), arguments.at("keys").get<std::string>(), keyAction);
				})});

		tools.push_back({"ui_text",
			"Types text into the text field with the keyboard focus, e.g. one that ui_click focused, and returns it. "
			"Fails, typing nothing, while the window's text input is off, e.g. while no text field has the focus: the "
			"user's typing never arrives then.",
			object({{"window", windowProperty()}, {"text", {{"type", "string"}}}}, {"text"}), focusResult, false,
			run([](ui::Automation& ui, const Json& arguments)
				{ return ui.text(windowOf(arguments), arguments.at("text").get<std::string>()); })});

		tools.push_back({"ui_close",
			"Asks to close a window as its title bar's close button does: a panel's own window docks the panel again, "
			"and the main window asks to quit, which asks about unsaved changes first. With quit, asks GNUbase to quit "
			"as the OS does, e.g. the macOS app menu's Quit or a signal, without a window. The request runs in the "
			"UI's next step, as the OS's do: use ui_wait for what it opens, such as the unsaved changes question.",
			object({{"window", windowProperty()},
				{"quit",
					{{"type", "boolean"},
						{"description", "True to ask GNUbase to quit, without window; false if left out."}}}}),
			object(Json::object()), false,
			run([](ui::Automation& ui, const Json& arguments)
				{ return ui.close(windowOf(arguments), arguments.value("quit", false)); })});

		tools.push_back({"ui_window",
			"Does what the Windows dialog does to a window: activate brings it to the front with the keyboard focus, "
			"restored if it is minimized; minimize minimizes it; restore restores it if it is minimized. deactivate "
			"makes it lose the keyboard focus, as when another application comes to the front: keys and buttons "
			"held there go up, e.g. Forward stops winding.",
			object({{"window", windowProperty()},
					   {"action", {{"type", "string"}, {"enum", {"activate", "deactivate", "minimize", "restore"}}}}},
				{"action"}),
			object(Json::object()), false,
			run([](ui::Automation& ui, const Json& arguments)
				{ return ui.arrange(windowOf(arguments), arguments.at("action").get<std::string>()); })});

		tools.push_back({"ui_menu_bar",
			"On macOS, where the menus are in the system menu bar and not in the windows: lists its menus with their "
			"items, each with its text, key, whether it's enabled and checked, and its submenu's items; an empty "
			"object is a separator. With item, chooses that item as the user would, e.g. [\"Studio\", \"Studio "
			"Setup...\"]; it runs in the UI's next step, in the window with the keyboard focus: use ui_wait for what "
			"it "
			"opens. Elsewhere it fails, as ui_click opens the menus in the windows.",
			object({{"item",
				{{"type", "array"}, {"items", {{"type", "string"}}},
					{"description", "The texts from the menu to the item in it."}}}}),
			object({{"menus", {{"type", "array"}}}}, {"menus"}), false,
			run([](ui::Automation& ui, const Json& arguments)
				{ return ui.menuBar(arguments.value("item", std::vector<std::string>())); })});

		tools.push_back({"ui_file_dialog",
			"Lists the file dialogs that wait for an answer, e.g. after File > Open: each with its id, kind (open, "
			"save or folder), title, filters and the location it starts in. With dialog, first answers that one as "
			"the user would: with files, the files chosen (the file to save as, the folder); with none, a cancel. A "
			"dialog the OS shows stays open until it is closed, and its answer is then ignored. Returns the dialogs "
			"still waiting.",
			object(
				{{"dialog", {{"type", "integer"}, {"minimum", 1}, {"description", "The id of the dialog to answer."}}},
					{"files",
						{{"type", "array"}, {"items", {{"type", "string"}}},
							{"description", "With dialog: the files chosen; none to cancel."}}}}),
			object({{"dialogs", {{"type", "array"}}}}, {"dialogs"}), false, [&shell, caller](const Json& arguments)
			{
				return onUi(shell, caller,
					[&shell, arguments]
					{
						if (arguments.contains("dialog"))
						{
							std::vector<std::filesystem::path> files;
							for (const Json& file : arguments.value("files", Json::array()))
								files.push_back(std::filesystem::u8path(file.get<std::string>()));
							if (!shell.answerFileDialog(arguments.at("dialog").get<uint64_t>(), std::move(files)))
								throw std::runtime_error("no file dialog " + arguments.at("dialog").dump() + " waits");
						}
						Json dialogs = Json::array();
						for (const auto& [id, dialog] : shell.fileDialogs())
						{
							Json filters = Json::array();
							for (const ui::FileFilter& filter : dialog.filters)
								filters.push_back({{"name", filter.name}, {"extensions", filter.extensions}});
							const char* kind = "open";
							if (dialog.kind == ui::FileDialogKind::Save)
								kind = "save";
							else if (dialog.kind == ui::FileDialogKind::Folder)
								kind = "folder";
							dialogs.push_back({{"id", id}, {"kind", kind}, {"title", dialog.title},
								{"filters", std::move(filters)}, {"location", dialog.location.u8string()}});
						}
						return Json{{"dialogs", std::move(dialogs)}};
					});
			}});
		return tools;
	}

	void addUiTools(mcp::Server& server, ui::Shell& shell)
	{
		for (mcp::Server::Tool& tool : uiTools(shell, Caller::OtherThread))
			server.addTool(std::move(tool));
	}

	void addUiFunctions(scripting::Runtime& lua, ui::Shell& shell)
	{
		for (mcp::Server::Tool& tool : uiTools(shell, Caller::UiThread))
		{
			// The MCP server checks the arguments against the tool's schema; so does Lua.
			lua.addFunction("ui." + tool.name.substr(3),
				[schema = std::move(tool.inputSchema), run = std::move(tool.run)](const Json& parameters)
				{
					if (const std::string problem = engine::validate(parameters, schema); !problem.empty())
						throw std::invalid_argument(problem);
					return run(parameters);
				});
		}
	}
}
