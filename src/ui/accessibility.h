// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"
#include "ui/windowsystem.h"

#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Rml
{
	class Context;
	class Element;
}

// The accessibility tree (#1921, docs/features/accessibility.md, "The accessibility tree"): what a window shows as
// controls with roles, names, states and values, for screen readers, read from its RmlUi documents.
namespace gnubase::ui
{
	enum class AccessibleRole : uint8_t
	{
		Window,
		Dialog,
		Button,
		ToggleButton,
		CheckBox,
		RadioButton,
		ComboBox,
		TextField,
		Slider,     // a knob, a fader or a slider
		ValueField, // a number that can be typed
		List,
		ListItem,
		Table,
		Row,
		Tab,
		MenuBar,
		Menu,
		MenuItem,
		Status, // a message that comes up by itself
		Text,
	};

	const char* roleName(AccessibleRole role);

	struct AccessibleNode
	{
		uint64_t id = 0; // the same as long as its element lives, never another's
		AccessibleRole role = AccessibleRole::Text;
		std::string name;
		std::string description; // its tooltip, if that isn't its name
		std::string value;       // what a control shows: text, a list's choice, a number with its unit
		std::optional<double> number;
		double minimum = 0.0; // with number
		double maximum = 0.0;
		std::optional<bool> checked;  // for what can be checked
		std::optional<bool> expanded; // for what opens and closes
		bool selected = false;
		bool disabled = false;
		bool focusable = false;
		bool focused = false;
		bool modal = false;
		Rect box; // in the window's pixels
		std::vector<AccessibleNode> children;
	};

	// The node as JSON, for MCP and tests: states that are off, empty texts and lists are left out.
	engine::Json toJson(const AccessibleNode& node);

	// What a screen reader does to a node, as the mouse and the keys do it.
	enum class AccessibleAction : uint8_t
	{
		Press,     // a click
		Focus,     // the keyboard focus, scrolled into view
		Increment, // the Up key, for a slider or a value field
		Decrement,
	};

	// Builds the trees of a UI's windows and keeps their nodes' ids. Use it on the UI thread.
	class Accessibility
	{
	public:
		// The window's tree as it is now; its root is the window, named by its first document. While a modal document
		// shows, the tree has only what that and other modal ones hold, as nothing else takes input.
		AccessibleNode tree(Rml::Context& context);

		// Returns false, and does nothing, for a node that is gone from the window, disabled or can't do that.
		bool perform(Rml::Context& context, uint64_t id, AccessibleAction action);

	private:
		struct Known
		{
			uint64_t id = 0;
			Rml::ObserverPtr<Rml::Element> element; // empty once another element may have its address
		};

		uint64_t idOf(Rml::Element& element);
		// Adds the element's nodes to the parent's children. named: the parent's name has the element's text already.
		void add(Rml::Element& element, AccessibleNode& parent, bool named);

		std::map<const Rml::Element*, Known> m_known;
		uint64_t m_lastId = 0;
		std::set<uint64_t> m_labels; // the elements whose text names a control of the tree being built
	};
}
