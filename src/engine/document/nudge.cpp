// SPDX-License-Identifier: GPL-3.0-or-later
// The nudge grid (#2206, reference manual pp. 62, 258, 267). docs/features/snap.md describes it.
#include "engine/document/nudge.h"

#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		std::string nameFrom(const Json& name)
		{
			if (!name.is_string())
				throw std::invalid_argument("not a name: " + name.dump());
			return name.get<std::string>();
		}

		GridType gridFrom(const Json& name)
		{
			const std::optional<GridType> grid = gridTypeFromName(nameFrom(name));
			if (!grid)
				throw std::invalid_argument("unknown grid type " + name.dump());
			return *grid;
		}

		// The step of a format, which must be the format's; the nudge grid doesn't adapt to zoom, which the view
		// chooses (reference manual pp. 62, 258).
		void requireNudgeGrid(GridFormat format, GridType grid)
		{
			if (!hasGrid(format, grid))
				throw std::invalid_argument(
					std::string("the grid type ") + gridTypeName(grid) + " isn't one of " + gridFormatName(format));
			if (grid == GridType::AdaptToZoom)
				throw std::invalid_argument("the nudge grid can't adapt to zoom, which the view chooses");
		}
	}

	void NudgeSettings::setGrid(GridFormat of, GridType grid)
	{
		grids.at(static_cast<size_t>(of)) = grid;
	}

	GridFormat nudgeFormat(const NudgeSettings& settings, const SnapSettings& snap, GridFormat primary)
	{
		switch (settings.source)
		{
		case NudgeGridSource::SnapGrid:
			return snap.format;
		case NudgeGridSource::PrimaryTimeFormat:
			return primary;
		case NudgeGridSource::Own:
			break;
		}
		return settings.format;
	}

	GridType nudgeGrid(const NudgeSettings& settings, const SnapSettings& snap, GridFormat primary)
	{
		if (settings.source == NudgeGridSource::SnapGrid)
			return snap.grid();
		return settings.grids.at(static_cast<size_t>(nudgeFormat(settings, snap, primary)));
	}

	Json toJson(const NudgeSettings& settings)
	{
		Json grids = Json::object();
		for (size_t i = 0; i < g_gridFormatCount; ++i)
			grids[gridFormatName(static_cast<GridFormat>(i))] = gridTypeName(settings.grids.at(i));
		return {{"linkToGrid", settings.source == NudgeGridSource::SnapGrid},
			{"linkToPrimaryTimeFormat", settings.source == NudgeGridSource::PrimaryTimeFormat},
			{"format", gridFormatName(settings.format)}, {"grids", grids}};
	}

	NudgeSettings nudgeSettingsFrom(const Json& json, NudgeSettings settings, bool loading)
	{
		// Loading, a name that isn't known (a newer build's) or a grid type that isn't its format's is left out.
		const auto refuse = [loading](const std::invalid_argument& error)
		{
			if (!loading)
				throw error;
		};
		if (!json.is_object())
		{
			refuse(std::invalid_argument("nudge settings aren't an object: " + json.dump()));
			return settings;
		}
		std::optional<bool> linkToGrid;
		std::optional<bool> linkToPrimaryTimeFormat;
		for (const auto& [name, link] : {std::pair<const char*, std::optional<bool>*>{"linkToGrid", &linkToGrid},
				 std::pair<const char*, std::optional<bool>*>{"linkToPrimaryTimeFormat", &linkToPrimaryTimeFormat}})
			if (const auto found = json.find(name); found != json.end())
				try
				{
					if (!found->is_boolean())
						throw std::invalid_argument(std::string(name) + " isn't true or false: " + found->dump());
					*link = found->get<bool>();
				}
				catch (const std::invalid_argument& error)
				{
					refuse(error);
				}
		if (linkToGrid.value_or(false) && linkToPrimaryTimeFormat.value_or(false))
		{
			refuse(std::invalid_argument("Link to Grid and Link to Primary Time Format can't both be on"));
			linkToGrid.reset(); // loading, the settings keep the one they have
			linkToPrimaryTimeFormat.reset();
		}
		// Each link takes the other's place, and both off leave the nudge grid a time format and a value of its own
		// (reference manual p. 258). Deactivating the link in use does that too; the one that isn't in use changes
		// nothing.
		const bool own = (linkToGrid.has_value() && linkToPrimaryTimeFormat.has_value() && !*linkToGrid &&
							 !*linkToPrimaryTimeFormat) ||
			(linkToGrid == false && settings.source == NudgeGridSource::SnapGrid) ||
			(linkToPrimaryTimeFormat == false && settings.source == NudgeGridSource::PrimaryTimeFormat);
		if (linkToPrimaryTimeFormat.value_or(false))
			settings.source = NudgeGridSource::PrimaryTimeFormat;
		else if (linkToGrid.value_or(false))
			settings.source = NudgeGridSource::SnapGrid;
		else if (own)
			settings.source = NudgeGridSource::Own;

		if (json.contains("format"))
			try
			{
				const std::optional<GridFormat> format = gridFormatFromName(nameFrom(json.at("format")));
				if (!format)
					throw std::invalid_argument("unknown time format " + json.at("format").dump());
				settings.format = *format;
			}
			catch (const std::invalid_argument& error)
			{
				refuse(error);
			}

		Json grids = json.value("grids", Json::object());
		if (!grids.is_object())
		{
			refuse(std::invalid_argument("grids isn't an object: " + grids.dump()));
			grids = Json::object();
		}
		for (const auto& [name, step] : grids.items())
			try
			{
				const std::optional<GridFormat> format = gridFormatFromName(name);
				if (!format)
					throw std::invalid_argument("unknown time format " + name);
				const GridType grid = gridFrom(step);
				requireNudgeGrid(*format, grid);
				settings.setGrid(*format, grid);
			}
			catch (const std::invalid_argument& error)
			{
				refuse(error);
			}

		// The step of its own format, which a format given beside it names too.
		if (!json.contains("grid"))
			return settings;
		try
		{
			const GridType grid = gridFrom(json.at("grid"));
			requireNudgeGrid(settings.format, grid);
			settings.setGrid(settings.format, grid);
		}
		catch (const std::invalid_argument& error)
		{
			refuse(error);
		}
		return settings;
	}

	void registerNudgeCommands(ProjectModel& model, Engine& engine)
	{
		const Json boolean = {{"type", "boolean"}};
		Json gridNames = Json::array();
		for (size_t i = 0; i < g_gridTypeCount; ++i)
			if (const auto grid = static_cast<GridType>(i); grid != GridType::AdaptToZoom)
				gridNames.push_back(gridTypeName(grid));
		Json formatNames = Json::array();
		for (size_t i = 0; i < g_gridFormatCount; ++i)
			formatNames.push_back(gridFormatName(static_cast<GridFormat>(i)));
		const Json gridSchema = {{"type", "string"}, {"enum", std::move(gridNames)}};
		const Json formatSchema = {{"type", "string"}, {"enum", std::move(formatNames)}};
		Json gridsProperties = Json::object();
		for (size_t i = 0; i < g_gridFormatCount; ++i)
			gridsProperties[gridFormatName(static_cast<GridFormat>(i))] = gridSchema;
		const Json gridsSchema = {{"type", "object"}, {"properties", gridsProperties}, {"additionalProperties", false}};
		const Json properties = {{"linkToGrid", boolean}, {"linkToPrimaryTimeFormat", boolean},
			{"format", formatSchema}, {"grid", gridSchema}, {"grids", gridsSchema}};
		Json settingsSchema = {{"type", "object"}, {"properties", properties},
			{"required", {"linkToGrid", "linkToPrimaryTimeFormat", "format", "grids"}}};
		settingsSchema["properties"]["grids"]["required"] = Json::array();
		for (size_t i = 0; i < g_gridFormatCount; ++i)
			settingsSchema["properties"]["grids"]["required"].push_back(gridFormatName(static_cast<GridFormat>(i)));
		const std::string settingsText =
			"linkToGrid: the snap grid's step for the nudge commands, the default (reference manual p. 62). "
			"linkToPrimaryTimeFormat: the primary time format's, the project's timeFormat (p. 317), at the step width "
			"that format keeps. At most one of the two is on; with both off, the nudge grid has a time format and a "
			"value of its own. format: its own time format, one of barsBeats, seconds, timecode, samples and "
			"userFrames, which the nudge grid follows only with both links off. grid: the step of its own format. "
			"grids: the step of each format, by default bar, 100ms, frame, 100samples and frame: for barsBeats bar, "
			"beat or quantize (the project's quantize grid); for seconds 1ms, 10ms, 100ms or 1000ms; for timecode and "
			"userFrames subframe, quarterFrame, halfFrame, frame, twoFrames or second; for samples 1sample, 10samples, "
			"100samples or 44100samples. The nudge buttons and the nudge key commands use the nudge grid, moving and "
			"resizing alike, while the mouse edits keep the snap grid (p. 258).";

		engine.registerCommand(
			{"nudge.get", 1, "The project's nudge grid: the snap grid that the nudge commands use. " + settingsText,
				{{"type", "object"}, {"properties", Json::object()}, {"additionalProperties", false}}, settingsSchema,
				true},
			[&model](CommandContext&) { return toJson(model.project().nudge); });

		model.addEdit(engine,
			{"nudge.set", 1,
				"Changes the project's nudge grid; what isn't given stays. " + settingsText +
					" The settings are not undo steps; they are saved with the project. Emits nudge.changed. "
					"The settings the project has already change nothing: no event, and the project doesn't count as "
					"modified.",
				{{"type", "object"}, {"properties", properties}, {"additionalProperties", false}}, settingsSchema,
				false},
			"Change nudge settings",
			[](Project& project, CommandContext& context)
			{
				const NudgeSettings before = project.nudge;
				project.nudge = nudgeSettingsFrom(context.parameters(), project.nudge);
				Json result = toJson(project.nudge);
				// The settings the project has change nothing, which would count the project as modified (#1258).
				if (project.nudge == before)
				{
					context.markUnchanged();
					return result;
				}
				context.emit("nudge.changed", result);
				return result;
			});
	}
}
