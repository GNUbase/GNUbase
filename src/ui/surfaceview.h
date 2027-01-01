// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace Rml // NOLINT(readability-identifier-naming): RmlUi's namespace
{
	class Element;
}

// The picture of a controller surface (docs/features/controller-surfaces.md) and the texts of its mappings, which the
// MIDI Remote tab (ui/midiremotepanel.h) and the MIDI Remote Mapping Assistant (ui/mappingassistant.h) share. Surfaces,
// pages and mappings are as controllerSurface.list has them.
namespace gnubase::ui
{
	class KeyCommands;
	class StringTable;

	// The text as RML, with its curly brackets encoded too: RmlUi takes two in a row, which the descriptions of
	// commands have, for a data expression and drops all of the RML around them.
	std::string encodeRml(const std::string& text);

	// Where a control is on its surface, in the surface's own unit.
	struct SurfacePlace
	{
		double x = 0.0;
		double y = 0.0;
		double width = 1.0;
		double height = 1.0;
	};
	SurfacePlace surfacePlace(const engine::Json& control);

	// The surface's active mapping page, or null.
	const engine::Json* activePage(const engine::Json& surface);
	// The mapping of a control on the active page, or null.
	const engine::Json* activeMapping(const engine::Json& surface, const std::string& control);

	// The size of the element's content in dp, less the canvas's padding: what drawSurface's available takes.
	std::pair<double, double> surfaceRoom(Rml::Element& area);

	// Draws a surface's controls into a .midi-surface-canvas: each a .midi-control with its name as the control
	// attribute, .mapped with a mapping on the active page and .touched if it moved last, at its place, or in a grid
	// when no control has one. Zoom 1 shows the whole surface in available, in dp; without a size yet, a control takes
	// a fixed one. describe gives the text of a mapping, which may be null, and classes more classes of a control, each
	// after a space.
	void drawSurface(Rml::Element& canvas, const engine::Json& surface, std::pair<double, double> available,
		double zoom, const std::function<std::string(const engine::Json* mapping)>& describe,
		const std::function<std::string(const std::string& control)>& classes);

	// What a command does, in short: the first sentence of its description without citations of the reference manual,
	// or its id without one. Whole descriptions can be thousands of characters long, which RmlUi takes seconds to cut
	// off with an ellipsis.
	std::string commandText(const KeyCommands& keys, const std::string& command);
	// The function that a mapping, which may be null, maps, for the user. parameterName names the parameter of a
	// parameter target.
	std::string describeMapping(const StringTable& strings, const KeyCommands& keys, const engine::Json* mapping,
		const std::function<std::string(const engine::Json& target)>& parameterName);
	// The name of a parameter type that every channel has, such as volume, or the type itself.
	std::string commonParameterName(const StringTable& strings, const std::string& type);
}
