# SPDX-License-Identifier: GPL-3.0-or-later
# The host's side of ARA 2 (ara/aradocument.h), for the adapters of the formats that ARA extends.
add_library(gnubase-pluginhost-ara STATIC ara/aradocument.cpp ara/aradocument.h)
target_include_directories(gnubase-pluginhost-ara PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gnubase-pluginhost-ara PUBLIC gnubase-plugin ara-host PRIVATE gnubase-audiofile)
gnubase_target_defaults(gnubase-pluginhost-ara)

# The VST3 adapter (vst3/vst3format.h): the only code that talks to VST3 plugins, with the VST3 SDK's interfaces and
# module loader.
add_library(gnubase-pluginhost-vst3 STATIC
	popupitems.h
	vst3/contextmenu.cpp
	vst3/editor.cpp vst3/editor.h
	vst3/hostobjects.cpp vst3/hostobjects.h
	vst3/presetfile.cpp vst3/presetfile.h
	vst3/vst3format.cpp vst3/vst3format.h
	vst3/vst3ns.h
	vst3/vst3plugin.cpp vst3/vst3plugin.h)
target_include_directories(gnubase-pluginhost-vst3 PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gnubase-pluginhost-vst3 PUBLIC gnubase-plugin gnubase-platform gnubase-pluginhost-ara
	PRIVATE vst3-hosting)
gnubase_target_defaults(gnubase-pluginhost-vst3)

# The CLAP adapter (clap/clapformat.h): the only code that talks to CLAP plugins, with the CLAP SDK's headers.
add_library(gnubase-pluginhost-clap STATIC
	clap/clapformat.cpp clap/clapformat.h
	clap/clapplugin.cpp clap/clapplugin.h
	noteconverter.cpp noteconverter.h
	popupitems.h)
target_include_directories(gnubase-pluginhost-clap PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gnubase-pluginhost-clap PUBLIC gnubase-plugin gnubase-platform clap-sdk gnubase-pluginhost-ara
	PRIVATE gnubase-plugin-remote ${CMAKE_DL_LIBS})
target_compile_definitions(gnubase-pluginhost-clap PRIVATE GNUBASE_VERSION="${PROJECT_VERSION}")
gnubase_target_defaults(gnubase-pluginhost-clap)

# Everything of the plugin host process except main: the control loop and the format adapters. The tests build a
# host of their own from it with a test format added (tests/pluginhost).
add_library(gnubase-pluginhost-core STATIC
	editorframes.cpp editorframes.h
	formats.cpp formats.h
	host.cpp host.h)
target_link_libraries(gnubase-pluginhost-core PUBLIC gnubase-plugin-remote gnubase-platform gnubase-pluginhost-clap
	gnubase-pluginhost-vst3)
if(APPLE)
	target_link_libraries(gnubase-pluginhost-core PRIVATE "-framework CoreFoundation")
elseif(WIN32)
	target_link_libraries(gnubase-pluginhost-core PRIVATE dwmapi)
endif()
gnubase_target_defaults(gnubase-pluginhost-core)

add_executable(gnubase-pluginhost main.cpp)
target_link_libraries(gnubase-pluginhost PRIVATE gnubase-pluginhost-core)
gnubase_target_defaults(gnubase-pluginhost)
