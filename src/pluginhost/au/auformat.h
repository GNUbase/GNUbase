// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "pluginhost/formats.h"

#include <memory>

namespace gnubase::pluginhost
{
	// The Audio Unit adapter (docs/features/au-adapter.md), on macOS: .component bundles with version 2 units, as the
	// format "au". A plugin's format id is its type, subtype and manufacturer: "aufx/dely/appl". The units are made
	// from the bundle's own library, so a component needn't be installed.
	std::unique_ptr<Format> makeAuFormat();
}
