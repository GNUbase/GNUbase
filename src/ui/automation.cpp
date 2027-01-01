// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/automation.h"

#include "ui/elementinfo.h"
#include "ui/keycommands.h"
#include "ui/rmlui.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/ElementUtilities.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/Rectangle.h>
#include <RmlUi/Core/ScrollTypes.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <sstream>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		// A drag moves the mouse in this many steps, so that elements on the way see it pass.
		constexpr int g_dragSteps = 8;
		// And holds the button this long before it moves, as RmlUi's clock sees it, so that a press that becomes a
		// drag only after a delay (the event display's drag delay) becomes one.
		constexpr double g_dragHold = 1.0; // seconds

		Json menuItems(const std::vector<SystemMenuItem>& items)
		{
			Json result = Json::array();
			for (const SystemMenuItem& item : items)
			{
				Json shown = Json::object();
				if (!item.text.empty())
					shown = {{"text", item.text}, {"enabled", item.enabled}, {"checked", item.checked}};
				if (item.key)
					shown["key"] = keyName(*item.key);
				if (!item.items.empty())
					shown["items"] = menuItems(item.items);
				result.push_back(std::move(shown));
			}
			return result;
		}

		bool visible(Rml::Element& element)
		{
			const Rml::Vector2f size = element.GetBox().GetSize(Rml::BoxArea::Border);
			return element.IsVisible(true) && size.x > 0.0F && size.y > 0.0F;
		}

		// The pixels RmlUi's hit test gives the element: those whose centre is in its box, so a pixel whose centre is
		// on an edge belongs to the box that starts there.
		Rect hitBox(Rml::Element& element)
		{
			const Rml::Vector2f offset = element.GetAbsoluteOffset(Rml::BoxArea::Border);
			const Rml::Vector2f size = element.GetBox().GetSize(Rml::BoxArea::Border);
			const auto first = [](float edge) { return static_cast<int>(std::ceil(edge - 0.5F)); };
			return {first(offset.x), first(offset.y), first(offset.x + size.x) - first(offset.x),
				first(offset.y + size.y) - first(offset.y)};
		}

		Json node(Rml::Element& element, int depth)
		{
			if (const auto* text = rmlui_dynamic_cast<Rml::ElementText*>(&element))
				return {{"text", collapsed(text->GetText())}};

			Json result = {{"tag", element.GetTagName()}};
			if (!element.GetId().empty())
				result["id"] = element.GetId();
			std::istringstream classNames(element.GetClassNames());
			Json classes = Json::array();
			for (std::string name; classNames >> name;)
				classes.push_back(name);
			if (!classes.empty())
				result["classes"] = std::move(classes);
			Json attributes = Json::object();
			for (const auto& [name, value] : element.GetAttributes())
				if (name != "id" && name != "class")
					attributes[name] = value.Get<Rml::String>();
			if (!attributes.empty())
				result["attributes"] = std::move(attributes);
			if (auto* control = rmlui_dynamic_cast<Rml::ElementFormControl*>(&element))
				result["value"] = control->GetValue();
			// A drop-down list's options aren't DOM children.
			if (auto* select = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(&element))
			{
				Json options = Json::array();
				for (int i = 0; i < select->GetNumOptions(); ++i)
				{
					Rml::Element& option = *select->GetOption(i);
					Json entry = {{"value", option.GetAttribute<Rml::String>("value", "")},
						{"text", elementText(option)}, {"selected", i == select->GetSelection()}};
					if (option.HasAttribute("data-i18n-user"))
						entry["userData"] = true;
					options.push_back(std::move(entry));
				}
				result["options"] = std::move(options);
			}
			if (const Rml::StringList pseudoClasses = element.GetActivePseudoClasses(); !pseudoClasses.empty())
				result["pseudoClasses"] = pseudoClasses;
			result["visible"] = visible(element);
			const Rect bounds = borderBox(element);
			result["box"] = {{"x", bounds.x}, {"y", bounds.y}, {"width", bounds.width}, {"height", bounds.height}};

			if (depth == 0)
			{
				if (std::string text = elementText(element); !text.empty())
					result["text"] = std::move(text);
				return result;
			}
			Json children = Json::array();
			for (int i = 0; i < element.GetNumChildren(); ++i)
			{
				Json child = node(*element.GetChild(i), depth - 1);
				if (child.value("text", std::string(" ")).empty() && !child.contains("tag"))
					continue; // white space between elements
				children.push_back(std::move(child));
			}
			if (!children.empty())
				result["children"] = std::move(children);
			return result;
		}

		Json nodeOrNull(Rml::Element* element)
		{
			return element != nullptr ? node(*element, 0) : Json();
		}

		// The elements that match the selector in the context's documents, documents included, in document order.
		Rml::ElementList matches(Rml::Context& context, const std::string& selector)
		{
			Rml::ElementList found;
			for (int i = 0; i < context.GetNumDocuments(); ++i)
			{
				Rml::ElementDocument* document = context.GetDocument(i);
				if (document->Matches(selector))
					found.push_back(document);
				Rml::ElementList inside;
				document->QuerySelectorAll(inside, selector);
				found.insert(found.end(), inside.begin(), inside.end());
			}
			return found;
		}

		int modifierState(const std::vector<std::string>& names)
		{
			int state = 0;
			for (const std::string& name : names)
				state |= parseModifier(name);
			return state;
		}

		int buttonIndex(MouseButton button)
		{
			switch (button)
			{
			case MouseButton::Right:
				return 1;
			case MouseButton::Middle:
				return 2;
			default:
				return 0;
			}
		}

		const char* buttonName(int index)
		{
			switch (index)
			{
			case 1:
				return "right";
			case 2:
				return "middle";
			default:
				return "left";
			}
		}

		// Throws std::invalid_argument if the automation holds the button in another window: there is one mouse, and
		// the OS sends a button's release to the window that got its press.
		void requireFree(Shell& shell, const Window& window, MouseButton button)
		{
			const int index = buttonIndex(button);
			for (const Window* open : shell.windows())
				if (open != &window && open->heldButtons().count(index) != 0)
					throw std::invalid_argument(std::string("the ") + buttonName(index) + " button is held in window " +
						std::to_string(open->id()) + ": release it there first");
		}

		// The button goes up in the window, which holds it no longer.
		void buttonUp(Window& window, int index, int state)
		{
			window.releaseButton(index);
			window.context().ProcessMouseButtonUp(index, state);
		}

		// The window's context, laid out as it is now.
		Rml::Context& updated(Window& window)
		{
			window.context().Update();
			return window.context();
		}

		Rml::Element& targetElement(Window& window, const Target& target)
		{
			const Rml::ElementList found = matches(updated(window), target.selector);
			if (found.empty())
				throw std::invalid_argument("no element matches " + target.selector);
			if (target.index < 0 || static_cast<size_t>(target.index) >= found.size())
				throw std::invalid_argument("only " + std::to_string(found.size()) +
					(found.size() == 1 ? " element matches " : " elements match ") + target.selector);
			Rml::Element& chosen = *found[static_cast<size_t>(target.index)];
			if (!visible(chosen))
				throw std::invalid_argument(target.selector + " is not visible");
			return chosen;
		}

		bool pointInView(Window& window, Rml::Element& element, const Point& point)
		{
			// RmlUi's hit test takes a pixel whose centre is in a box, so the far edges of the window and of a clipping
			// region are outside.
			const Size size = window.pixelSize();
			if (point.x < 0 || point.y < 0 || point.x >= size.width || point.y >= size.height)
				return false;
			Rml::Rectanglei clip;
			return !Rml::ElementUtilities::GetClippingRegion(&element, clip) ||
				(point.x >= clip.Left() && point.x < clip.Right() && point.y >= clip.Top() && point.y < clip.Bottom());
		}

		// The target's point, or the centre of its element as it is now. As a user would, an element whose centre its
		// scrolling containers hide is scrolled into view first, so the input lands on it rather than on what is in its
		// place; a visible centre scrolls nothing. A centre that stays hidden after scrolling is an error. With scroll
		// false a hidden centre is an error at once: the other end of a drag scrolled it out of view. Callers update
		// the context before, not between the point and the input: an update can move the element, such as a submenu
		// that moves to the side where it fits in the update after it shows, and the input would land where it was
		// (#2063).
		Point targetPoint(Window& window, const Target& target, bool scroll = true)
		{
			if (target.point)
				return *target.point;
			if (target.selector.empty())
				throw std::invalid_argument("needs a selector or x and y");
			Rml::Element& element = targetElement(window, target);
			Rect bounds = hitBox(element);
			Point point{bounds.x + (bounds.width / 2), bounds.y + (bounds.height / 2)};
			if (!pointInView(window, element, point))
			{
				if (!scroll)
					throw std::invalid_argument(
						target.selector + " and the other end of the drag can't both be in view");
				element.ScrollIntoView({Rml::ScrollAlignment::Nearest, Rml::ScrollAlignment::Nearest,
					Rml::ScrollBehavior::Instant, Rml::ScrollParentage::All});
				bounds = hitBox(element);
				point = {bounds.x + (bounds.width / 2), bounds.y + (bounds.height / 2)};
				if (!pointInView(window, element, point))
					throw std::invalid_argument(target.selector + " has its centre hidden after scrolling");
			}
			return point;
		}

		// The window's context, updated, with the mouse moved to the target, or left where it is if there's none.
		Rml::Context& movedTo(Window& window, const Target& at, int state)
		{
			Rml::Context& context = updated(window);
			if (!at.empty())
			{
				const Point point = targetPoint(window, at);
				context.ProcessMouseMove(point.x, point.y, state);
			}
			return context;
		}

		// While it exists RmlUi's clock stands still, unless it stands still already: the presses of a double click
		// are within its double click time however long the frames between them take in a slow build or on a busy
		// machine.
		class HeldClock
		{
		public:
			explicit HeldClock(bool hold)
				: m_clock(hold ? dynamic_cast<SystemInterface*>(Rml::GetSystemInterface()) : nullptr)
			{
				if (m_clock != nullptr && m_clock->frozen())
					m_clock = nullptr;
				if (m_clock != nullptr)
					m_clock->freeze(true);
			}

			HeldClock(const HeldClock&) = delete;
			HeldClock& operator=(const HeldClock&) = delete;
			HeldClock(HeldClock&&) = delete;
			HeldClock& operator=(HeldClock&&) = delete;

			~HeldClock()
			{
				if (m_clock != nullptr)
					m_clock->freeze(false);
			}

		private:
			SystemInterface* m_clock;
		};

		// The element under the mouse after input, which the window draws again, once the shell's input handler ran.
		// pressed tells it that a mouse button went down, the only input that a menu open elsewhere closes with.
		Json under(Shell& shell, Window& window, bool pressed = false)
		{
			if (pressed)
				shell.input(window);
			shell.inputHandled();
			window.requestRender();
			return {{"element", nodeOrNull(window.context().GetHoverElement())}};
		}
	}

	Window& Automation::resolve(std::optional<WindowId> window)
	{
		if (window)
		{
			if (Window* found = m_shell.find(*window))
				return *found;
			throw std::invalid_argument("no window " + std::to_string(*window) + "; ui_windows lists them");
		}
		for (Window* open : m_shell.windows())
			if (open->main())
				return *open;
		throw std::runtime_error("no window is open");
	}

	Json Automation::windows()
	{
		Json list = Json::array();
		for (const Window* open : m_shell.windows())
		{
			// A tool window, such as the plugin editor's header, is no window of GNUbase's to activate, minimize or
			// close: it goes with what it is glued to (#69).
			if (open->utility())
				continue;
			Rml::Context& context = open->context();
			Json documents = Json::array();
			for (int i = 0; i < context.GetNumDocuments(); ++i)
			{
				const Rml::ElementDocument* document = context.GetDocument(i);
				// RmlUi writes a drive letter's colon as '|'.
				const std::string source = Rml::StringUtilities::Replace(document->GetSourceURL(), '|', ':');
				documents.push_back({{"title", document->GetTitle()}, {"source", source},
					{"visible", document->IsVisible()}, {"modal", document->IsModal()}});
			}
			Json held = Json::array();
			for (const int index : open->heldButtons())
				held.push_back(buttonName(index));
			list.push_back({{"id", open->id()}, {"main", open->main()}, {"title", open->title()},
				{"width", open->pixelSize().width}, {"height", open->pixelSize().height}, {"dpRatio", open->dpRatio()},
				{"documents", std::move(documents)}, {"heldButtons", std::move(held)}});
		}
		const auto* system = dynamic_cast<SystemInterface*>(Rml::GetSystemInterface());
		return {{"windows", std::move(list)}, {"cursor", system != nullptr ? system->cursor() : std::string()}};
	}

	Json Automation::frames(bool clear)
	{
		using Frame = FrameTimes::Frame;
		FrameTimes& times = m_shell.frameTimes();
		const auto spread = [&times](auto valueOf)
		{
			std::vector<double> values;
			values.reserve(times.frames().size());
			for (const Frame& frame : times.frames())
				values.push_back(valueOf(frame));
			std::sort(values.begin(), values.end());
			const auto at = [&values](double part)
			{
				if (values.empty())
					return 0.0;
				return values[static_cast<size_t>(part * static_cast<double>(values.size() - 1))];
			};
			return Json{{"median", at(0.5)}, {"p95", at(0.95)}, {"max", at(1.0)}};
		};
		Json result{{"count", times.count()}, {"period", spread([](const Frame& frame) { return frame.period; })},
			{"frame", spread([](const Frame& frame) { return frame.input + frame.tasks + frame.update + frame.draw; })},
			{"input", spread([](const Frame& frame) { return frame.input; })},
			{"tasks", spread([](const Frame& frame) { return frame.tasks; })},
			{"update", spread([](const Frame& frame) { return frame.update; })},
			{"draw", spread([](const Frame& frame) { return frame.draw; })}};
		if (clear)
			times.clear();
		return result;
	}

	Json Automation::dom(std::optional<WindowId> window, const std::string& selector, int depth)
	{
		Rml::Context& context = updated(resolve(window));
		Json elements = Json::array();
		if (selector.empty())
		{
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				elements.push_back(node(*context.GetDocument(i), depth));
		}
		else
		{
			for (Rml::Element* found : matches(context, selector))
				elements.push_back(node(*found, depth));
		}
		return {{"elements", std::move(elements)}};
	}

	Image Automation::screenshot(std::optional<WindowId> window, const Target& element)
	{
		Window& shown = resolve(window);
		std::optional<Image> image = m_shell.screenshot(shown.id());
		if (!image)
			throw std::runtime_error("the window can't be drawn offscreen");
		if (element.empty())
			return *image;

		const Rect bounds = borderBox(targetElement(shown, element));
		const int left = std::clamp(bounds.x, 0, image->width);
		const int top = std::clamp(bounds.y, 0, image->height);
		const int right = std::clamp(bounds.x + bounds.width, left, image->width);
		const int bottom = std::clamp(bounds.y + bounds.height, top, image->height);
		Image cropped{right - left, bottom - top, {}};
		cropped.pixels.reserve(static_cast<size_t>(cropped.width) * static_cast<size_t>(cropped.height) * 4);
		for (int row = top; row < bottom; ++row)
		{
			const auto begin = image->pixels.begin() + (((static_cast<ptrdiff_t>(row) * image->width) + left) * 4);
			cropped.pixels.insert(cropped.pixels.end(), begin, begin + (static_cast<ptrdiff_t>(cropped.width) * 4));
		}
		return cropped;
	}

	Json Automation::move(std::optional<WindowId> window, const Target& to, const std::vector<std::string>& modifiers)
	{
		Window& shown = resolve(window);
		Rml::Context& context = updated(shown);
		const Point at = targetPoint(shown, to);
		context.ProcessMouseMove(at.x, at.y, modifierState(modifiers));
		return under(m_shell, shown);
	}

	Json Automation::click(std::optional<WindowId> window, const Target& target, MouseButton button, int count,
		const std::vector<std::string>& modifiers)
	{
		Window& shown = resolve(window);
		requireFree(m_shell, shown, button);
		Rml::Context& context = updated(shown);
		const Point at = targetPoint(shown, target);
		const int state = modifierState(modifiers);
		context.ProcessMouseMove(at.x, at.y, state);
		const HeldClock held(count > 1);
		for (int i = 0; i < count; ++i)
		{
			if (i > 0) // as frames pass between the OS's events: e.g. a double click's first click opened a field
			{
				context.Update();
				context.ProcessMouseMove(at.x, at.y, state); // what's under the mouse now
			}
			context.ProcessMouseButtonDown(buttonIndex(button), state);
			buttonUp(shown, buttonIndex(button), state);
		}
		return under(m_shell, shown, true);
	}

	Json Automation::drag(
		std::optional<WindowId> window, const Target& from, const Target& to, const std::vector<std::string>& modifiers)
	{
		Window& shown = resolve(window);
		requireFree(m_shell, shown, MouseButton::Left);
		Rml::Context& context = updated(shown);
		targetPoint(shown, from); // scrolls the start into view
		const Point end = targetPoint(shown, to);
		// Scrolling the end into view can move the start, e.g. within one list: where it is now, if still in view.
		const Point start = targetPoint(shown, from, false);
		const int state = modifierState(modifiers);
		context.ProcessMouseMove(start.x, start.y, state);
		context.ProcessMouseButtonDown(0, state);
		if (auto* clock = dynamic_cast<SystemInterface*>(Rml::GetSystemInterface()))
			clock->advance(g_dragHold);
		for (int step = 1; step <= g_dragSteps; ++step)
			context.ProcessMouseMove(start.x + ((end.x - start.x) * step / g_dragSteps),
				start.y + ((end.y - start.y) * step / g_dragSteps), state);
		buttonUp(shown, 0, state);
		return under(m_shell, shown, true);
	}

	Json Automation::press(
		std::optional<WindowId> window, const Target& at, MouseButton button, const std::vector<std::string>& modifiers)
	{
		Window& shown = resolve(window);
		requireFree(m_shell, shown, button);
		const int state = modifierState(modifiers);
		Rml::Context& context = movedTo(shown, at, state);
		shown.holdButton(buttonIndex(button));
		context.ProcessMouseButtonDown(buttonIndex(button), state);
		return under(m_shell, shown, true);
	}

	Json Automation::release(
		std::optional<WindowId> window, const Target& at, MouseButton button, const std::vector<std::string>& modifiers)
	{
		Window& shown = resolve(window);
		requireFree(m_shell, shown, button);
		const int state = modifierState(modifiers);
		movedTo(shown, at, state);
		buttonUp(shown, buttonIndex(button), state);
		return under(m_shell, shown);
	}

	Json Automation::wheel(
		std::optional<WindowId> window, const Target& at, float dx, float dy, const std::vector<std::string>& modifiers)
	{
		Window& shown = resolve(window);
		const int state = modifierState(modifiers);
		Rml::Context& context = movedTo(shown, at, state);
		context.ProcessMouseWheel(Rml::Vector2f(dx, dy), state);
		return under(m_shell, shown);
	}

	Json Automation::drop(
		std::optional<WindowId> window, const Target& target, const std::vector<std::filesystem::path>& files)
	{
		if (files.empty())
			throw std::invalid_argument("needs files to drop");
		Window& shown = resolve(window);
		const Rml::Context& context = updated(shown);
		const Point at = targetPoint(shown, target);
		// Read before the drop, whose handlers may change the element or remove it.
		Json result = {{"element",
			nodeOrNull(context.GetElementAtPoint({static_cast<float>(at.x) + 0.5F, static_cast<float>(at.y) + 0.5F}))}};
		dropFiles(shown, at, files);
		m_shell.inputHandled();
		shown.requestRender();
		return result;
	}

	Json Automation::key(std::optional<WindowId> window, const std::string& keys, KeyAction action)
	{
		KeyPress pressed = parseKeys(keys);
		pressed.repeat = action == KeyAction::Repeat;
		Window& shown = resolve(window);
		Rml::Context& context = updated(shown);
		if (action != KeyAction::Up && context.ProcessKeyDown(pressed.key, pressed.modifiers))
			m_shell.unusedKey(shown, pressed);
		if (action != KeyAction::Down && action != KeyAction::Repeat)
		{
			context.ProcessKeyUp(pressed.key, pressed.modifiers);
			m_shell.keyReleased(shown, pressed);
		}
		m_shell.inputHandled();
		shown.requestRender();
		return {{"focus", nodeOrNull(context.GetFocusElement())}};
	}

	Json Automation::text(std::optional<WindowId> window, const std::string& text)
	{
		Window& shown = resolve(window);
		Rml::Context& context = updated(shown);
		// The OS sends the app no text while the window's text input is off, so an element that only a test can type
		// into would work in the test and not for the user (#2863).
		if (!m_shell.windowSystem().textInputActive(shown.id()))
		{
			std::string focus = "nothing";
			if (const Rml::Element* element = context.GetFocusElement())
			{
				focus = element->GetTagName();
				if (!element->GetId().empty())
					focus += "#" + element->GetId();
			}
			throw std::runtime_error("the window's text input is off, so typing wouldn't arrive (the focus is on " +
				focus + "): click a text field first");
		}
		context.ProcessTextInput(text);
		m_shell.inputHandled();
		shown.requestRender();
		return {{"focus", nodeOrNull(context.GetFocusElement())}};
	}

	Json Automation::accessibility(std::optional<WindowId> window)
	{
		Window& shown = resolve(window);
		return {{"window", toJson(m_accessibility.tree(updated(shown)))}};
	}

	Json Automation::act(std::optional<WindowId> window, uint64_t node, const std::string& action)
	{
		static const std::map<std::string, AccessibleAction> actions = {{"press", AccessibleAction::Press},
			{"focus", AccessibleAction::Focus}, {"increment", AccessibleAction::Increment},
			{"decrement", AccessibleAction::Decrement}};
		const auto found = actions.find(action);
		if (found == actions.end())
			throw std::invalid_argument("action is press, focus, increment or decrement, not " + action);
		Window& shown = resolve(window);
		if (!m_accessibility.perform(updated(shown), node, found->second))
			throw std::invalid_argument(
				"there is no node " + std::to_string(node) + " in the window that can " + action + " now");
		m_shell.inputHandled();
		return Json::object();
	}

	Json Automation::arrange(std::optional<WindowId> window, const std::string& action)
	{
		Window& shown = resolve(window);
		const WindowId id = shown.id();
		if (action == "deactivate") // as the window system reports the focus going to another window (#2143)
		{
			KeyPress lost;
			lost.focusLost = true;
			m_shell.keyReleased(shown, lost);
			m_shell.inputHandled();
			return Json::object();
		}
		if (action == "activate")
			m_shell.raise(id);
		else if (action == "minimize")
			m_shell.minimize(id);
		else if (action == "restore")
			m_shell.restore(id);
		else
			throw std::invalid_argument("action is activate, deactivate, minimize or restore, not " + action);
		return Json::object();
	}

	Json Automation::menuBar(const std::vector<std::string>& path)
	{
		const SystemMenuBar* bar = m_shell.systemMenuBar();
		if (bar == nullptr)
			throw std::invalid_argument("the menus are in the windows here: click them there");
		SystemMenuItem menus; // as the items of one
		for (const SystemMenuBar::Menu& menu : bar->menus)
		{
			SystemMenuItem& shown = menus.items.emplace_back();
			shown.text = menu.title;
			shown.items = bar->items(menu.id);
		}
		if (!path.empty())
		{
			const SystemMenuItem* chosen = &menus;
			for (const std::string& text : path)
			{
				const auto found = std::find_if(chosen->items.begin(), chosen->items.end(),
					[&text](const SystemMenuItem& item) { return !text.empty() && item.text == text; });
				if (found == chosen->items.end())
					throw std::invalid_argument("there is no menu item " + text);
				if (!found->enabled)
					throw std::invalid_argument("the menu item " + text + " is disabled");
				chosen = &*found;
			}
			if (!chosen->choose)
				throw std::invalid_argument(chosen->text + " is a menu: name one of its items too");
			chosen->choose();
		}
		return {{"menus", menuItems(menus.items)}};
	}

	Json Automation::close(std::optional<WindowId> window, bool quit)
	{
		if (quit && window)
			throw std::invalid_argument("quit asks GNUbase to quit, not one window to close: leave window out");
		const WindowId id = resolve(window).id();
		Shell& shell = m_shell;
		shell.post(
			[&shell, id, quit]
			{
				if (quit)
					shell.requestQuit();
				else
					shell.requestClose(id);
			});
		return Json::object();
	}
}
