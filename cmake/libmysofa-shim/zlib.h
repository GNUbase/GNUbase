// SPDX-License-Identifier: GPL-3.0-or-later
// Stands in for zlib for libmysofa (#190): its SOFA reader only needs inflateInit, inflate and inflateEnd on a stream,
// which miniz offers under the same names when its zlib-compatible interface is on. Nothing else in the build sees
// this header: libmysofa is the only user, and the target that compiles it puts this folder before the system's.
#pragma once

#include "miniz.h"
