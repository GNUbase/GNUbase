// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/windowsystem.h"

#include <string>

namespace Rml
{
	class Element;
}

namespace gnubase::ui
{
	// Text as it shows with white-space: normal: runs of white space as one space, none at the ends.
	std::string collapsed(const std::string& text);

	// The text of the element and its descendants, collapsed.
	std::string elementText(Rml::Element& element);

	// The same without what doesn't show and what is something of its own in it: buttons, form controls, submenus and
	// the keys that a menu item shows (.menu-keys).
	std::string ownText(Rml::Element& element);

	// The element's border box in its window's pixels.
	Rect borderBox(Rml::Element& element);
}
