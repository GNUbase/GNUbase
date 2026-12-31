// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <string>
#include <utility>
#include <vector>

namespace Rml // NOLINT(readability-identifier-naming): RmlUi's namespace
{
	class Element;
}

// What the Organize Presets dialog (resources/ui/zoom-presets.rml) shares: its rows of presets, the changes it makes
// and the widgets its buttons and fields are, for the zoom presets of the event display and the audio part editor and
// the controller lane presets.
namespace gnubase::ui::presetdialog
{
	// The rows of #zoom-presets-list: each preset's name to edit and a button that deletes the row.
	std::string rows(const engine::Json& presets, const std::string& deleteLabel);

	struct Changes
	{
		engine::Json presets = engine::Json::array(); // the presets that stay, with their new names
		std::vector<std::string> removed;
		std::vector<std::pair<std::string, std::string>> renamed; // old name, new name
		bool any() const { return !removed.empty() || !renamed.empty(); }
	};

	// The presets that the dialog's rows keep, remove or rename, from the presets the dialog listed in that order.
	Changes read(Rml::Element& list, const engine::Json& organized);

	// The result that a click on the element closes a dialog with: its own, or its nearest ancestor's.
	std::string resultOf(Rml::Element* element);

	// The text of a form control, or empty for another element.
	std::string valueOf(Rml::Element* field);
}
