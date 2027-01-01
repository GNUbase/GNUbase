# SPDX-License-Identifier: GPL-3.0-or-later
if(NOT GNUBASE_BRIDGE_HOST)
	# The host's side of ARA 2 (ara/aradocument.h), for the adapters of the formats that ARA extends.
	add_library(gnubase-pluginhost-ara STATIC ara/aradocument.cpp ara/aradocument.h)
	target_include_directories(gnubase-pluginhost-ara PUBLIC ${PROJECT_SOURCE_DIR}/src)
	target_link_libraries(gnubase-pluginhost-ara PUBLIC gnubase-plugin ara-host PRIVATE gnubase-audiofile)
	target_compile_definitions(gnubase-pluginhost-ara PUBLIC GNUBASE_PLUGINHOST_ARA)
	gnubase_target_defaults(gnubase-pluginhost-ara)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	# The frame windows on Wayland (waylandframes.h) and the connection that editors share. Only the header of
	# libwayland is needed: the library is loaded when an editor opens. The protocols' code comes from wayland-scanner,
	# with functions of the loaded library and other names for the interfaces, since SDL has some of them too.
	find_path(GNUBASE_WAYLAND_INCLUDE_DIR wayland-client-core.h REQUIRED)
	find_program(GNUBASE_WAYLAND_SCANNER wayland-scanner REQUIRED)
	set(waylandDir "${CMAKE_CURRENT_BINARY_DIR}/wayland")
	file(MAKE_DIRECTORY "${waylandDir}")
	set(waylandSources "")
	set(waylandFunctions add_listener destroy get_user_data get_version marshal_flags set_user_data)
	set(waylandMembers addListener destroy getUserData getVersion marshalFlags setUserData)
	foreach(protocol IN ITEMS wayland xdg-decoration-unstable-v1 xdg-foreign-unstable-v2 xdg-shell)
		set(xml "${PROJECT_SOURCE_DIR}/ext/SDL/wayland-protocols/${protocol}.xml")
		set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${xml}")
		foreach(kind IN ITEMS client-header private-code)
			set(output "${waylandDir}/gnubase-${protocol}.h")
			if(kind STREQUAL "private-code")
				set(output "${waylandDir}/gnubase-${protocol}.c")
			endif()
			execute_process(
				COMMAND "${GNUBASE_WAYLAND_SCANNER}" --include-core-only ${kind} "${xml}" "${output}.in"
				COMMAND_ERROR_IS_FATAL ANY)
			file(READ "${output}.in" code)
			string(REGEX REPLACE "([a-z0-9_]+_interface)" "gnubase_\\1" code "${code}")
			string(REPLACE "gnubase_wl_interface" "wl_interface" code "${code}")
			foreach(function member IN ZIP_LISTS waylandFunctions waylandMembers)
				string(REPLACE "wl_proxy_${function}(" "gnubase::pluginhost::wayland::g_library.${member}(" code
					"${code}")
			endforeach()
			file(WRITE "${output}.in" "${code}")
			configure_file("${output}.in" "${output}" COPYONLY) # only if it changed
			list(APPEND waylandSources "${output}")
		endforeach()
	endforeach()
	add_library(gnubase-pluginhost-wayland STATIC waylandframes.cpp waylandframes.h ${waylandSources})
	target_include_directories(gnubase-pluginhost-wayland PUBLIC ${PROJECT_SOURCE_DIR}/src)
	target_include_directories(gnubase-pluginhost-wayland SYSTEM PRIVATE "${waylandDir}" "${GNUBASE_WAYLAND_INCLUDE_DIR}")
	target_link_libraries(gnubase-pluginhost-wayland PUBLIC gnubase-plugin PRIVATE gnubase-platform ${CMAKE_DL_LIBS})
	gnubase_target_defaults(gnubase-pluginhost-wayland)
endif()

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
target_link_libraries(gnubase-pluginhost-vst3 PUBLIC gnubase-plugin gnubase-platform
	PRIVATE vst3-hosting)
if(TARGET gnubase-pluginhost-wayland)
	target_sources(gnubase-pluginhost-vst3 PRIVATE vst3/wayland.cpp vst3/wayland.h)
	target_link_libraries(gnubase-pluginhost-vst3 PRIVATE gnubase-pluginhost-wayland)
endif()
gnubase_target_defaults(gnubase-pluginhost-vst3)

# What the adapters of the formats whose plugins are plain shared libraries or take MIDI share.
add_library(gnubase-pluginhost-shared STATIC
	library.cpp library.h
	noteconverter.cpp noteconverter.h)
target_include_directories(gnubase-pluginhost-shared PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gnubase-pluginhost-shared PUBLIC gnubase-plugin PRIVATE gnubase-platform ${CMAKE_DL_LIBS})
if(APPLE)
	target_link_libraries(gnubase-pluginhost-shared PRIVATE "-framework CoreFoundation")
endif()
gnubase_target_defaults(gnubase-pluginhost-shared)

# The CLAP adapter (clap/clapformat.h): the only code that talks to CLAP plugins, with the CLAP SDK's headers.
add_library(gnubase-pluginhost-clap STATIC
	clap/clapformat.cpp clap/clapformat.h
	clap/clapplugin.cpp clap/clapplugin.h
	popupitems.h)
target_include_directories(gnubase-pluginhost-clap PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gnubase-pluginhost-clap PUBLIC gnubase-plugin gnubase-platform
	gnubase-pluginhost-shared clap-sdk PRIVATE gnubase-plugin-remote)
target_compile_definitions(gnubase-pluginhost-clap PRIVATE GNUBASE_VERSION="${PROJECT_VERSION}")
gnubase_target_defaults(gnubase-pluginhost-clap)

if(TARGET gnubase-pluginhost-ara)
	target_link_libraries(gnubase-pluginhost-clap PUBLIC gnubase-pluginhost-ara)
	target_link_libraries(gnubase-pluginhost-vst3 PUBLIC gnubase-pluginhost-ara)
endif()

# The LV2 adapter (lv2/lv2format.h), on Linux: the only code that talks to LV2 plugins, through lilv.
if(TARGET lilv)
	add_library(gnubase-pluginhost-lv2 STATIC
		lv2/lv2format.cpp lv2/lv2format.h
		lv2/lv2plugin.cpp lv2/lv2plugin.h
		lv2/lv2ui.cpp lv2/lv2ui.h
		lv2/lv2world.cpp lv2/lv2world.h
		lv2/lv2worker.cpp lv2/lv2worker.h)
	target_include_directories(gnubase-pluginhost-lv2 PUBLIC ${PROJECT_SOURCE_DIR}/src)
	target_link_libraries(gnubase-pluginhost-lv2 PUBLIC gnubase-plugin gnubase-platform gnubase-ipc
		gnubase-pluginhost-shared lilv PRIVATE ${CMAKE_DL_LIBS})
	gnubase_target_defaults(gnubase-pluginhost-lv2)
endif()

# The FST adapter (fst/fstformat.h): the only code that talks to VST2-compatible plugins, with the FST header.
add_library(gnubase-pluginhost-fst STATIC
	fst/fstapi.h
	fst/fstformat.cpp fst/fstformat.h
	fst/fstplugin.cpp fst/fstplugin.h
	fst/presetfile.cpp fst/presetfile.h
	popupitems.h)
target_include_directories(gnubase-pluginhost-fst PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gnubase-pluginhost-fst PUBLIC gnubase-plugin gnubase-platform gnubase-pluginhost-shared fst-sdk)
gnubase_target_defaults(gnubase-pluginhost-fst)

# The Audio Unit adapter (au/auformat.h), on macOS: the only code that talks to Audio Units.
if(APPLE)
	add_library(gnubase-pluginhost-au STATIC
		au/aueditor.h au/aueditor.mm
		au/auformat.cpp au/auformat.h
		au/aulayout.cpp au/aulayout.h
		au/auplugin.cpp au/auplugin.h
		au/cfutil.h)
	set_source_files_properties(au/aueditor.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
	target_include_directories(gnubase-pluginhost-au PUBLIC ${PROJECT_SOURCE_DIR}/src)
	target_link_libraries(gnubase-pluginhost-au PUBLIC gnubase-plugin gnubase-platform
		PRIVATE gnubase-pluginhost-clap "-framework AppKit" "-framework AudioToolbox" "-framework AudioUnit"
			"-framework CoreFoundation" "-framework CoreMIDI")
	gnubase_target_defaults(gnubase-pluginhost-au)
endif()

# Everything of the plugin host process except main: the control loop and the format adapters. The tests build a
# host of their own from it with a test format added (tests/pluginhost).
add_library(gnubase-pluginhost-core STATIC
	$<$<PLATFORM_ID:Darwin>:editorframes.mm> $<$<PLATFORM_ID:Linux>:editorframesx11.cpp>
	$<$<PLATFORM_ID:Windows>:editorframes.cpp> editorframes.h
	formats.cpp formats.h
	host.cpp host.h
	keyusages.h)
target_link_libraries(gnubase-pluginhost-core PUBLIC gnubase-plugin-remote gnubase-platform gnubase-pluginhost-clap
	gnubase-pluginhost-fst gnubase-pluginhost-vst3)
if(TARGET gnubase-pluginhost-lv2)
	target_link_libraries(gnubase-pluginhost-core PUBLIC gnubase-pluginhost-lv2)
endif()
if(APPLE)
	set_source_files_properties(editorframes.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
	target_link_libraries(gnubase-pluginhost-core PUBLIC gnubase-pluginhost-au
		PRIVATE "-framework AppKit" "-framework Carbon")
elseif(WIN32)
	target_link_libraries(gnubase-pluginhost-core PRIVATE comctl32 dwmapi shcore)
else()
	# Only the headers: the libraries are loaded when an editor opens.
	find_path(GNUBASE_X11_INCLUDE_DIR X11/XKBlib.h REQUIRED)
	target_include_directories(gnubase-pluginhost-core SYSTEM PRIVATE "${GNUBASE_X11_INCLUDE_DIR}")
	target_link_libraries(gnubase-pluginhost-core PRIVATE gnubase-pluginhost-wayland ${CMAKE_DL_LIBS})
endif()
gnubase_target_defaults(gnubase-pluginhost-core)

add_executable(gnubase-pluginhost main.cpp)
target_link_libraries(gnubase-pluginhost PRIVATE gnubase-pluginhost-core)
gnubase_target_defaults(gnubase-pluginhost)
if(GNUBASE_BRIDGE_HOST)
	set_target_properties(gnubase-pluginhost PROPERTIES OUTPUT_NAME gnubase-pluginhost-${GNUBASE_BRIDGE_HOST})
endif()
