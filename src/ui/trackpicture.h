// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <string>

namespace Rml // NOLINT(readability-identifier-naming): RmlUi's namespace
{
	class Element;
}

namespace gnubase::ui
{
	// Shows a track's picture in box: an <img>, or an <svg> for SVG files, with the pictureSettings of project.get
	// (rotation, zoom, offsetX, offsetY and intensity) as its transform and a .picture-overlay in the track's color
	// (#3379, reference manual pp. 195-196). A picture that is empty leaves the box empty.
	void showTrackPicture(
		Rml::Element& box, const std::string& picture, const engine::Json& settings, const std::string& color);
}
