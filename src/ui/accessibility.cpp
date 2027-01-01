// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/accessibility.h"

#include "ui/elementinfo.h"
#include "ui/widgets.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/ScrollTypes.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		using Role = AccessibleRole;

		constexpr std::array<const char*, 20> g_roleNames = {"window", "dialog", "button", "toggleButton", "checkBox",
			"radioButton", "comboBox", "textField", "slider", "valueField", "list", "listItem", "table", "row", "tab",
			"menuBar", "menu", "menuItem", "status", "text"};
		static_assert(static_cast<size_t>(Role::Text) + 1 == g_roleNames.size());

		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		bool holds(Rml::Element& element, const char* tag)
		{
			Rml::ElementList found;
			element.GetElementsByTagName(found, tag);
			return !found.empty();
		}

		std::optional<Role> inputRole(const Rml::Element& element)
		{
			const std::string type = attribute(element, "type");
			if (type == "checkbox")
				return Role::CheckBox;
			if (type == "radio")
				return Role::RadioButton;
			if (type.empty() || type == "text" || type == "password")
				return Role::TextField;
			return std::nullopt;
		}

		// The role of an element that is a node of its own; none for one that only holds others, such as a row.
		std::optional<Role> roleOf(Rml::Element& element)
		{
			const std::string& tag = element.GetTagName();
			if (tag == "input")
				return inputRole(element);
			if (tag == "listview")
				return holds(element, "tr") ? Role::Table : Role::List;
			if (tag == "tr")
				return element.Closest("listview") != nullptr && element.Closest("thead") == nullptr
					? std::optional(Role::Row)
					: std::nullopt;
			if (tag == "button")
				return attribute(element, "type") == "toggle" || element.HasAttribute("checked") ? Role::ToggleButton
																								 : Role::Button;
			static const std::map<std::string, Role> roles = {{"dialog", Role::Dialog}, {"select", Role::ComboBox},
				{"textarea", Role::TextField}, {"textdisplay", Role::TextField}, {"knob", Role::Slider},
				{"fader", Role::Slider}, {"slider", Role::Slider}, {"valuefield", Role::ValueField},
				{"listitem", Role::ListItem}, {"tab", Role::Tab}, {"menubar", Role::MenuBar}, {"menu", Role::Menu},
				{"menuitem", Role::MenuItem}, {"notification", Role::Status}};
			const auto found = roles.find(tag);
			return found == roles.end() ? std::nullopt : std::optional(found->second);
		}

		bool isControl(Role role)
		{
			return role == Role::CheckBox || role == Role::RadioButton || role == Role::ComboBox ||
				role == Role::TextField || role == Role::Slider || role == Role::ValueField || role == Role::List ||
				role == Role::Table;
		}

		// Whether a node of the role holds nodes of its own: a list its rows, a row its controls.
		bool holdsNodes(Role role)
		{
			return role == Role::Dialog || role == Role::List || role == Role::Table || role == Role::MenuBar ||
				role == Role::Menu || role == Role::MenuItem || role == Role::ListItem || role == Role::Row;
		}

		// The element whose text names a control that has no text of its own: its <label>, the .label beside it in a
		// .field, or without a title the text right before it, for a check box and a radio button right after it.
		Rml::Element* labelOf(Rml::Element& control, Role role)
		{
			if (!control.GetId().empty() && control.GetOwnerDocument() != nullptr)
				if (Rml::Element* label =
						control.GetOwnerDocument()->QuerySelector("label[for=\"" + control.GetId() + "\"]"))
					return label;
			if (Rml::Element* label = control.Closest("label"))
				return label;
			if (Rml::Element* field = control.Closest(".field"))
				if (Rml::Element* label = field->QuerySelector(".label"))
					return label;
			if (control.HasAttribute("title"))
				return nullptr;
			const auto text = [](Rml::Element* sibling)
			{
				return sibling != nullptr && sibling->GetTagName() != "label" && !roleOf(*sibling) &&
						!ownText(*sibling).empty()
					? sibling
					: nullptr;
			};
			if (role == Role::CheckBox || role == Role::RadioButton)
				if (Rml::Element* after = text(control.GetNextSibling()))
					return after;
			return text(control.GetPreviousSibling());
		}

		bool hasText(const Rml::Element& element)
		{
			for (int i = 0; i < element.GetNumChildren(); ++i)
				if (const auto* text = rmlui_dynamic_cast<Rml::ElementText*>(element.GetChild(i));
					text != nullptr && !collapsed(text->GetText()).empty())
					return true;
			return false;
		}

		// What the menu that a button opens, or the submenu of a menu item, is: open or not; none without one.
		std::optional<bool> menuOpen(Rml::Element& element)
		{
			const Rml::Element* menu = nullptr;
			if (const std::string id = attribute(element, "menu"); !id.empty() && element.GetOwnerDocument() != nullptr)
				menu = element.GetOwnerDocument()->GetElementById(id);
			else if (element.GetTagName() == "menuitem")
				for (int i = 0; i < element.GetNumChildren() && menu == nullptr; ++i)
					if (element.GetChild(i)->GetTagName() == "menu")
						menu = element.GetChild(i);
			return menu == nullptr ? std::nullopt : std::optional(menu->IsVisible());
		}

		void setNumber(const Rml::Element& element, AccessibleNode& node)
		{
			node.number = element.GetAttribute<double>("value", 0.0);
			node.minimum = element.GetAttribute<double>("min", 0.0);
			node.maximum = element.GetAttribute<double>("max", 1.0);
		}

		// The states and the value of a control or an item.
		void setState(Rml::Element& element, AccessibleNode& node)
		{
			node.disabled = element.HasAttribute("disabled");
			node.focusable = !node.disabled && element.GetComputedValues().tab_index() == Rml::Style::TabIndex::Auto;
			switch (node.role)
			{
			case Role::CheckBox:
			case Role::RadioButton:
			case Role::ToggleButton:
				node.checked = element.HasAttribute("checked");
				break;
			case Role::MenuItem:
				if (attribute(element, "type") == "toggle" || element.HasAttribute("checked"))
					node.checked = element.HasAttribute("checked");
				node.expanded = menuOpen(element);
				break;
			case Role::Button:
				node.expanded = menuOpen(element);
				break;
			case Role::ComboBox:
				if (auto* select = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(&element))
				{
					if (Rml::Element* option = select->GetOption(select->GetSelection()))
						node.value = elementText(*option);
					node.expanded = select->IsSelectBoxVisible();
				}
				break;
			case Role::TextField:
				if (attribute(element, "type") != "password")
				{
					const auto* control = rmlui_dynamic_cast<Rml::ElementFormControl*>(&element);
					node.value = control != nullptr ? control->GetValue() : attribute(element, "value");
				}
				break;
			case Role::ValueField:
				setNumber(element, node);
				node.value = elementText(element);
				break;
			case Role::Slider:
				setNumber(element, node);
				break;
			case Role::ListItem:
			case Role::Row:
				node.selected = element.IsClassSet("selected");
				if (element.IsClassSet("parent"))
					node.expanded = element.HasAttribute("expanded");
				break;
			case Role::Tab:
				node.selected = element.IsPseudoClassSet("selected");
				break;
			default:
				break;
			}
		}

		// Takes the texts that name controls out of the tree: a reader says them with their controls.
		void removeLabels(AccessibleNode& node, const std::set<uint64_t>& labels)
		{
			node.children.erase(
				std::remove_if(node.children.begin(), node.children.end(), [&labels](const AccessibleNode& child)
					{ return child.role == Role::Text && labels.count(child.id) != 0; }),
				node.children.end());
			for (AccessibleNode& child : node.children)
				removeLabels(child, labels);
		}

		const AccessibleNode* find(const AccessibleNode& node, uint64_t id)
		{
			if (node.id == id)
				return &node;
			for (const AccessibleNode& child : node.children)
				if (const AccessibleNode* found = find(child, id))
					return found;
			return nullptr;
		}
	}

	const char* roleName(AccessibleRole role)
	{
		return g_roleNames.at(static_cast<size_t>(role));
	}

	engine::Json toJson(const AccessibleNode& node)
	{
		engine::Json json = {{"id", node.id}, {"role", roleName(node.role)}, {"name", node.name},
			{"box", {{"x", node.box.x}, {"y", node.box.y}, {"width", node.box.width}, {"height", node.box.height}}}};
		if (!node.description.empty())
			json["description"] = node.description;
		if (!node.value.empty())
			json["value"] = node.value;
		if (node.number)
		{
			json["number"] = *node.number;
			json["minimum"] = node.minimum;
			json["maximum"] = node.maximum;
		}
		if (node.checked)
			json["checked"] = *node.checked;
		if (node.expanded)
			json["expanded"] = *node.expanded;
		for (const auto& [name, on] : {std::pair{"selected", node.selected}, std::pair{"disabled", node.disabled},
				 std::pair{"focusable", node.focusable}, std::pair{"focused", node.focused},
				 std::pair{"modal", node.modal}})
			if (on)
				json[name] = true;
		for (const AccessibleNode& child : node.children)
			json["children"].push_back(toJson(child));
		return json;
	}

	uint64_t Accessibility::idOf(Rml::Element& element)
	{
		Known& known = m_known[&element];
		if (!known.element)
			known = {++m_lastId, element.GetObserverPtr()};
		return known.id;
	}

	void Accessibility::add(Rml::Element& element, AccessibleNode& parent, bool named)
	{
		const std::string& tag = element.GetTagName();
		if (!element.IsVisible() || tag == "tooltip" || tag == "meter" || element.IsClassSet("dialog-titlebar"))
			return;
		const std::optional<Role> role = roleOf(element);
		if (!role && !named && hasText(element))
		{
			// A text with everything in it that shows; what it holds is added after it, without its texts.
			AccessibleNode text;
			text.id = idOf(element);
			text.name = ownText(element);
			text.box = borderBox(element);
			parent.children.push_back(std::move(text));
			named = true;
		}
		if (!role)
		{
			for (int i = 0; i < element.GetNumChildren(); ++i)
				add(*element.GetChild(i), parent, named);
			return;
		}

		AccessibleNode node;
		node.id = idOf(element);
		node.role = *role;
		node.box = borderBox(element);
		setState(element, node);
		if (node.role == Role::Dialog)
		{
			if (Rml::Element* title = element.QuerySelector(".dialog-titlebar"))
				node.name = elementText(*title);
			if (node.name.empty())
				node.name = element.GetOwnerDocument()->GetTitle();
			node.modal = element.GetOwnerDocument()->IsModal();
		}
		else if (element.HasAttribute("label"))
		{
			node.name = attribute(element, "label");
		}
		else if (isControl(node.role))
		{
			if (Rml::Element* label = labelOf(element, node.role))
			{
				node.name = ownText(*label);
				m_labels.insert(idOf(*label));
			}
		}
		else if (node.role != Role::Menu && node.role != Role::MenuBar)
		{
			node.name = ownText(element);
		}
		const std::string title = attribute(element, "title");
		if (node.name.empty())
			node.name = !title.empty() ? title : attribute(element, "placeholder");
		else if (title != node.name)
			node.description = title;

		const Rml::Element* focus = element.GetContext()->GetFocusElement();
		node.focused = focus == &element || (!holdsNodes(node.role) && inside(focus, &element));
		if (holdsNodes(node.role))
			for (int i = 0; i < element.GetNumChildren(); ++i)
				add(*element.GetChild(i), node, node.role != Role::Dialog);
		parent.children.push_back(std::move(node));
	}

	AccessibleNode Accessibility::tree(Rml::Context& context)
	{
		for (auto it = m_known.begin(); it != m_known.end();)
			it = it->second.element ? std::next(it) : m_known.erase(it);
		m_labels.clear();
		AccessibleNode window; // its id is 0: it has no element
		window.role = Role::Window;
		window.box = {0, 0, context.GetDimensions().x, context.GetDimensions().y};
		bool modal = false;
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (const Rml::ElementDocument* document = context.GetDocument(i); document->IsVisible())
			{
				modal = modal || document->IsModal();
				if (window.name.empty())
					window.name = document->GetTitle();
			}
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (Rml::ElementDocument* document = context.GetDocument(i); !modal || document->IsModal())
				add(*document, window, false);
		removeLabels(window, m_labels);
		return window;
	}

	bool Accessibility::perform(Rml::Context& context, uint64_t id, AccessibleAction action)
	{
		const AccessibleNode window = tree(context);
		const AccessibleNode* node = id != 0 ? find(window, id) : nullptr;
		if (node == nullptr || node->disabled)
			return false;
		Rml::Element* element = nullptr;
		for (const auto& [address, known] : m_known)
			if (known.id == id)
				element = known.element.get();
		if (element == nullptr)
			return false;
		const bool steps = node->role == Role::Slider || node->role == Role::ValueField;
		switch (action)
		{
		case AccessibleAction::Press:
			if (steps || node->role == Role::Text || node->role == Role::Status || node->role == Role::Dialog)
				return false;
			element->Click();
			return true;
		case AccessibleAction::Focus:
			if (!node->focusable || !element->Focus(true))
				return false;
			element->ScrollIntoView({Rml::ScrollAlignment::Nearest, Rml::ScrollAlignment::Nearest,
				Rml::ScrollBehavior::Instant, Rml::ScrollParentage::All});
			return true;
		default:
			break;
		}
		if (!steps)
			return false;
		Rml::Dictionary key;
		key["key_identifier"] =
			static_cast<int>(action == AccessibleAction::Increment ? Rml::Input::KI_UP : Rml::Input::KI_DOWN);
		element->DispatchEvent(Rml::EventId::Keydown, key);
		element->DispatchEvent(Rml::EventId::Keyup, key); // the end of the change's gesture
		return true;
	}
}
