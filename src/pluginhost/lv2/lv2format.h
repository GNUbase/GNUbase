// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "pluginhost/formats.h"

#include <memory>

namespace gnubase::pluginhost
{
	// The LV2 adapter (#149, docs/features/lv2-adapter.md): plugins of .lv2 bundles, with ids "lv2:<LV2 URI>". A file
	// is a bundle folder. Its factory lists the bundle's plugins that need no feature the adapter doesn't have.
	std::unique_ptr<Format> makeLv2Format();
}
