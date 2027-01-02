// SPDX-License-Identifier: GPL-3.0-or-later
// What libmysofa's own CMake configure step writes, for the copy we compile ourselves (#190): its version, and no
// default SOFA file, since GNUbase never asks the library for one of its own.
#pragma once

#define CMAKE_INSTALL_PREFIX ""
#define CPACK_PACKAGE_VERSION_MAJOR 1
#define CPACK_PACKAGE_VERSION_MINOR 3
#define CPACK_PACKAGE_VERSION_PATCH 5
