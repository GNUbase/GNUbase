// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/timeformat.h"

#include <optional>
#include <string>

namespace Rml
{
	class Element;
}

// The MIDI editors' Independent Track Loop (#719, reference manual pp. 1142, 1246, 1250): its toolbar controls, the
// button and the Loop Start Time and Loop End Time fields, and the status line's Track Loop Start/End.
namespace gnubase::ui
{
	// The toolbar's controls. The button's attribute setting names the view's field that it switches, the time fields'
	// attribute loop-field the one they show and take.
	std::string trackLoopControls();

	// Shows the view's loop in the editor's controls and, while it is on, in the status fields loopStart and loopEnd,
	// in the editor's ruler time format.
	void showTrackLoop(
		Rml::Element& root, const engine::Json& view, const engine::Json& project, const TimeContext& time);
	// The same, for an editor whose ruler format is its own (the audio part editor).
	void showTrackLoop(Rml::Element& root, const engine::Json& view, const TimeContext& time, TimeFormat format);

	// What a time typed into a field gives editor.set, or nothing if it isn't one.
	std::optional<engine::Json> typedTrackLoop(const std::string& field, const std::string& typed,
		const engine::Json& view, const engine::Json& project, const TimeContext& time);
	std::optional<engine::Json> typedTrackLoop(
		const std::string& field, const std::string& typed, const TimeContext& time, TimeFormat format);
}
