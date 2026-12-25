# SPDX-License-Identifier: GPL-3.0-or-later
# The bridges (GNUBASE_BRIDGES, docs/features/plugin-bridges.md): gnubase-pluginhost-<architecture> for the plugins of
# another architecture, next to gnubase-pluginhost. One CMake build has one target architecture, so each bridge is a
# build of this source folder of its own (GNUBASE_BRIDGE_HOST) in <build>/bridge-<architecture>, part of the whole
# build. The tests find its test plugins there.
include(ExternalProject)
foreach(bridge IN LISTS GNUBASE_BRIDGES)
	set(folder "${CMAKE_BINARY_DIR}/bridge-${bridge}")
	set(targets gnubase-pluginhost)
	if(GNUBASE_TEST_PLUGINS)
		list(APPEND targets gnubase-test-plugins)
	endif()
	set(options
		"-DGNUBASE_BRIDGE_HOST=${bridge}"
		"-DGNUBASE_BRIDGE_OUTPUT=${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
		"-DGNUBASE_LTO=${GNUBASE_LTO}"
		"-DGNUBASE_TEST_PLUGINS=${GNUBASE_TEST_PLUGINS}"
		"-DGNUBASE_WARNINGS_AS_ERRORS=${GNUBASE_WARNINGS_AS_ERRORS}"
		"-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}")
	set(generator "${CMAKE_GENERATOR}")
	set(platform "")
	set(buildOptions "")
	if(WIN32)
		# Visual Studio's generator finds the other architecture's compiler and libraries itself; the environment of a
		# Ninja build has only this one's.
		if(NOT generator MATCHES "^Visual Studio")
			if("$ENV{VisualStudioVersion}" VERSION_GREATER_EQUAL 18)
				set(generator "Visual Studio 18 2026")
			else()
				set(generator "Visual Studio 17 2022")
			endif()
		endif()
		if(bridge STREQUAL "x86")
			set(platform Win32)
		else()
			set(platform x64)
		endif()
		set(buildOptions -- -nodeReuse:false)
	elseif(bridge STREQUAL "x86" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
		# SSE2 instead of the x87 unit, so that a plugin's samples are those of its 64-bit build. 64-bit file offsets,
		# as files on large disks have inode numbers that 32-bit programs can't read otherwise.
		set(flags "-m32 -msse2 -mfpmath=sse -D_FILE_OFFSET_BITS=64")
		list(APPEND options
			"-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
			"-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
			"-DCMAKE_C_COMPILER_LAUNCHER=${CMAKE_C_COMPILER_LAUNCHER}"
			"-DCMAKE_CXX_COMPILER_LAUNCHER=${CMAKE_CXX_COMPILER_LAUNCHER}"
			"-DCMAKE_C_FLAGS=${flags}"
			"-DCMAKE_CXX_FLAGS=${flags}")
	elseif(APPLE AND bridge STREQUAL "x64")
		list(APPEND options
			"-DCMAKE_OSX_ARCHITECTURES=x86_64"
			"-DCMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}"
			"-DCMAKE_C_COMPILER_LAUNCHER=${CMAKE_C_COMPILER_LAUNCHER}"
			"-DCMAKE_CXX_COMPILER_LAUNCHER=${CMAKE_CXX_COMPILER_LAUNCHER}")
	else()
		message(FATAL_ERROR "GNUBASE_BRIDGES: no ${bridge} plugin host for this platform")
	endif()
	ExternalProject_Add(gnubase-bridge-${bridge}
		SOURCE_DIR "${PROJECT_SOURCE_DIR}"
		PREFIX "${folder}/external"
		BINARY_DIR "${folder}"
		CMAKE_GENERATOR "${generator}"
		CMAKE_GENERATOR_PLATFORM "${platform}"
		CMAKE_ARGS ${options}
		BUILD_COMMAND "${CMAKE_COMMAND}" --build "${folder}" --config $<CONFIG> --target ${targets} ${buildOptions}
		BUILD_ALWAYS ON
		INSTALL_COMMAND "")
endforeach()
