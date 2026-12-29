// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/metronome/clicks.h"
#include "engine/time/signaturemap.h"
#include "engine/time/tempomap.h"

#include <RmlUi/Core/Types.h>

#include <array>
#include <vector>

// The vertical lines of the key and drum editors' note display and controller lanes (#2895, reference manual pp. 1141,
// 1203): bars, beats and the grid that notes snap to. docs/features/key-editor.md describes them.
namespace gnubase::ui
{
	// The grid's line at or before the ticks, and the one nearest to them: a line every step from the start of each
	// bar, as quantizing counts (midi/quantize.cpp), and at the next bar's start.
	time::Ticks gridLineBefore(const time::SignatureMap& signatures, double ticks, time::Ticks step);
	time::Ticks nearestGridLine(const time::SignatureMap& signatures, double ticks, time::Ticks step);
	// The one after a line: a step later, or the next bar's start before that.
	time::Ticks nextGridLine(const time::SignatureMap& signatures, time::Ticks line, time::Ticks step);

	// Where the lines are, project ticks, each kind without those of the kinds before it.
	struct EditorGrid
	{
		std::vector<time::Ticks> bars;
		std::vector<time::Ticks> beats;
		// The grid's: one list for the whole height, or one for each of the rows, which are rowHeight dp high (the
		// drum editor's Use Snap from Drum Map).
		std::vector<std::vector<time::Ticks>> steps;
		float rowHeight = 0.0F;
		// The lines on metronome clicks, by accent 1 to 4, while snap's clickPatternEmphasis is on, each taken out of
		// the lists above (reference manual p. 320). As many rows as steps, so that a drum editor's rows show them on
		// the right rows.
		std::array<std::vector<std::vector<time::Ticks>>, 4> accents;
	};

	// The lines on a time axis (axisFraction in ui/timeformat.h) with grids of these steps. Lines closer than the
	// minimum, a share of the axis, are left out: a bar's beats or steps, and all bar lines but every second, fourth
	// and so on, counted from the first bar as the ruler labels them, so that scrolling moves none to another bar.
	EditorGrid editorGrid(const time::SignatureMap& signatures, time::Ticks from, time::Ticks to,
		const time::TempoMap* tempo, const std::vector<time::Ticks>& steps, double minimum);

	// Moves the grid's lines on metronome clicks out of the plain lists into the accents of their click's level, from
	// the signature event's own pattern, the signature's or the default one; a muted click's line stays plain. Lines
	// that aren't drawn aren't emphasized either.
	void emphasizeEditorGrid(EditorGrid& grid, const time::SignatureMap& signatures, const time::TempoMap& tempo,
		double sampleRate, const engine::metronome::PatternTable& patterns);

	// The layer that shows them: a canvas for the steps, the beats and the bars each, and four for the accents of the
	// lines on metronome clicks, which the themes color.
	inline constexpr const char* g_editorGridRml =
		R"(<div class="editor-grid"><event-lanes class="grid-steps"/><event-lanes class="grid-beats"/>)"
		R"(<event-lanes class="grid-bars"/><event-lanes class="grid-accents accent-1"/>)"
		R"(<event-lanes class="grid-accents accent-2"/><event-lanes class="grid-accents accent-3"/>)"
		R"(<event-lanes class="grid-accents accent-4"/></div>)";
	// Fills it with the lines on the time axis.
	void placeEditorGrid(
		Rml::Element& layer, const EditorGrid& grid, time::Ticks from, time::Ticks to, const time::TempoMap* tempo);
}
