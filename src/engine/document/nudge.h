// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/snap.h"
#include "engine/schema.h"

#include <array>
#include <cstddef>
#include <optional>
#include <string>

// The nudge grid (#2206, reference manual pp. 62, 258, 267): the snap grid that the nudge commands use, which the
// project keeps beside its snap settings. Link to Grid, the default, takes the snap grid's step; Link to Primary Time
// Format follows the primary time format with a step width of its own; with both off, the nudge grid has a time format
// and a value of its own. The nudge buttons and the nudge key commands use it, while the mouse keeps the snap grid, so
// a project can snap to bars with the mouse while the nudges move to a time position (p. 258). docs/features/snap.md
// describes it.
namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// Where the nudge grid's step comes from (reference manual pp. 62, 258).
	enum class NudgeGridSource : uint8_t
	{
		SnapGrid,          // Link to Grid: the snap grid's, the default
		PrimaryTimeFormat, // Link to Primary Time Format: the primary time format's, at the step width of its own
		Own,               // neither: its own time format and value
	};

	// Settings, not undo steps; saved with the project.
	struct NudgeSettings
	{
		NudgeGridSource source = NudgeGridSource::SnapGrid;
		GridFormat format = GridFormat::BarsBeats; // its own time format, with both links off
		// The step of each format, by GridFormat: what the nudge grid takes at the format it follows.
		std::array<GridType, g_gridFormatCount> grids = {
			GridType::Bar, GridType::Ms100, GridType::Frame, GridType::Samples100, GridType::Frame};

		// The step at its own format.
		GridType grid() const { return grids.at(static_cast<size_t>(format)); }
		// Chooses the step of a format, which must be the format's.
		void setGrid(GridFormat of, GridType grid);
	};

	inline bool operator==(const NudgeSettings& a, const NudgeSettings& b)
	{
		return a.source == b.source && a.format == b.format && a.grids == b.grids;
	}

	// The time format the nudge commands' grid follows, and its step: the snap grid's, the primary time format's, or
	// the settings' own. The step is gridStep's at that format's grid.
	GridFormat nudgeFormat(const NudgeSettings& settings, const SnapSettings& snap, GridFormat primary);
	GridType nudgeGrid(const NudgeSettings& settings, const SnapSettings& snap, GridFormat primary);

	// The settings as nudge.get has them: linkToGrid and linkToPrimaryTimeFormat, its own format, and the step of
	// each format.
	Json toJson(const NudgeSettings& settings);
	// Changes what json names: linkToGrid and linkToPrimaryTimeFormat (at most one of them on), format (which of
	// its own, without changing the links) and the step of a format, which must be the format's and no adapt to zoom.
	// Throws std::invalid_argument for unknown names and for those; loading a project, it leaves them out instead.
	NudgeSettings nudgeSettingsFrom(const Json& json, NudgeSettings settings, bool loading = false);

	// nudge.get and nudge.set.
	void registerNudgeCommands(ProjectModel& model, Engine& engine);
}
