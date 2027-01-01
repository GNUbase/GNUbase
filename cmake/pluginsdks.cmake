# SPDX-License-Identifier: GPL-3.0-or-later
# The CLAP SDK, header-only: the plugin host's CLAP adapter needs it in every build, the CLAP test plugins too.
if(NOT EXISTS "${PROJECT_SOURCE_DIR}/ext/clap/include/clap/clap.h")
	message(FATAL_ERROR "The CLAP SDK is missing. Fetch it with\n  git submodule update --init ext/clap")
endif()
add_library(clap-sdk INTERFACE)
target_include_directories(clap-sdk SYSTEM INTERFACE ${PROJECT_SOURCE_DIR}/ext/clap/include)
# The ARA SDK (docs/features/extensions.md): the native host uses its host dispatch classes, and the ARA test plugin
# uses the plugin dispatch classes in both native and bridge builds to exercise what each host offers.
if(NOT GNUBASE_BRIDGE_HOST OR GNUBASE_TEST_PLUGINS)
	set(ara "${PROJECT_SOURCE_DIR}/ext/ara")
	if(NOT EXISTS "${ara}/ARA_API/ARAInterface.h" OR NOT EXISTS "${ara}/ARA_Library/Dispatch/ARAHostDispatch.h")
		message(FATAL_ERROR "The ARA SDK is missing. Fetch it with\n"
			"  git submodule update --init ext/ara/ARA_API ext/ara/ARA_Library")
	endif()
	add_library(ara-sdk INTERFACE)
	target_include_directories(ara-sdk SYSTEM INTERFACE ${ara})
endif()
if(NOT GNUBASE_BRIDGE_HOST)
	add_library(ara-host STATIC ${ara}/ARA_Library/Dispatch/ARAHostDispatch.cpp)
	target_link_libraries(ara-host PUBLIC ara-sdk)
	target_compile_definitions(ara-host PUBLIC ARA_ENABLE_DEBUG_OUTPUT=0 ARA_ENABLE_INTERNAL_ASSERTS=0
		ARA_VALIDATE_API_CALLS=0)
	set_target_properties(ara-host PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden)
endif()
if(GNUBASE_TEST_PLUGINS)
	add_library(ara-plugin STATIC EXCLUDE_FROM_ALL
		${ara}/ARA_Library/Debug/ARADebug.c
		${ara}/ARA_Library/Dispatch/ARAPlugInDispatch.cpp
		${ara}/ARA_Library/PlugIn/ARAPlug.cpp
		${ara}/ARA_Library/Utilities/ARAChannelFormat.cpp)
	target_link_libraries(ara-plugin PUBLIC ara-sdk)
	target_compile_definitions(ara-plugin PUBLIC ARA_ENABLE_DEBUG_OUTPUT=0 ARA_ENABLE_INTERNAL_ASSERTS=0
		ARA_VALIDATE_API_CALLS=1)
	set_target_properties(ara-plugin PROPERTIES POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden
		CXX_VISIBILITY_PRESET hidden)
endif()

# The FST header, a free description of the VST2-compatible plugin interface: the plugin host's FST adapter needs it in
# every build, the FST test plugins too.
if(NOT EXISTS "${PROJECT_SOURCE_DIR}/ext/fst/fst/fst.h")
	message(FATAL_ERROR "The FST header is missing. Fetch it with\n  git submodule update --init ext/fst")
endif()
add_library(fst-sdk INTERFACE)
target_include_directories(fst-sdk SYSTEM INTERFACE ${PROJECT_SOURCE_DIR}/ext/fst/fst)
# The VST3 SDK's interfaces, header-only: GNUbase implements and calls the interfaces itself. The SDK's C++ namespace
# is read from its header and passed as GNUBASE_VST3_NS, so GNUbase code refers to it only through the alias in
# src/pluginhost/vst3/vst3ns.h (docs/dependencies.md). The plugin host's VST3 adapter needs it in every build.
set(vst3Header "${PROJECT_SOURCE_DIR}/ext/vst3sdk/pluginterfaces/base/funknown.h")
if(NOT EXISTS "${vst3Header}")
	message(FATAL_ERROR "The VST3 SDK is missing. Fetch it with\n"
		"  git submodule update --init --checkout ext/vst3sdk\n"
		"  git -C ext/vst3sdk submodule update --init base cmake pluginterfaces public.sdk")
endif()
file(STRINGS "${vst3Header}" vst3Namespace REGEX "^namespace [A-Za-z_][A-Za-z0-9_]* *{")
list(GET vst3Namespace 0 vst3Namespace)
string(REGEX REPLACE "^namespace ([A-Za-z0-9_]+).*" "\\1" vst3Namespace "${vst3Namespace}")
add_library(vst3-sdk INTERFACE)
target_include_directories(vst3-sdk SYSTEM INTERFACE ${PROJECT_SOURCE_DIR}/ext/vst3sdk)
target_compile_definitions(vst3-sdk INTERFACE GNUBASE_VST3_NS=${vst3Namespace})
# The parts of the SDK the VST3 adapter of the plugin host builds: the interface ids, and the module loader and host
# classes. Test plugins built against the interfaces alone link vst3-interfaces too.
set(vst3sdk ${PROJECT_SOURCE_DIR}/ext/vst3sdk)
add_library(vst3-interfaces STATIC
	${vst3sdk}/pluginterfaces/base/coreiids.cpp
	${vst3sdk}/pluginterfaces/base/funknown.cpp
	${vst3sdk}/public.sdk/source/common/commoniids.cpp
	${vst3sdk}/public.sdk/source/vst/vstinitiids.cpp
	src/pluginhost/vst3/runloopids.cpp)
target_link_libraries(vst3-interfaces PUBLIC vst3-sdk)
# Linked into plugin modules too: position-independent, and exporting nothing.
set_target_properties(vst3-interfaces PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden)
if(APPLE)
	set(vst3ModuleLoader ${vst3sdk}/public.sdk/source/vst/hosting/module_mac.mm)
	set_source_files_properties(${vst3ModuleLoader} PROPERTIES COMPILE_OPTIONS -fobjc-arc)
elseif(WIN32)
	set(vst3ModuleLoader ${vst3sdk}/public.sdk/source/vst/hosting/module_win32.cpp)
else()
	set(vst3ModuleLoader ${vst3sdk}/public.sdk/source/vst/hosting/module_linux.cpp)
endif()
add_library(vst3-hosting STATIC
	${vst3ModuleLoader}
	${vst3sdk}/public.sdk/source/vst/hosting/hostclasses.cpp
	${vst3sdk}/public.sdk/source/vst/hosting/module.cpp
	${vst3sdk}/public.sdk/source/vst/hosting/pluginterfacesupport.cpp
	${vst3sdk}/public.sdk/source/common/commonstringconvert.cpp
	${vst3sdk}/public.sdk/source/vst/utility/stringconvert.cpp)
target_link_libraries(vst3-hosting PUBLIC vst3-interfaces ${CMAKE_DL_LIBS})
if(APPLE)
	target_link_libraries(vst3-hosting PUBLIC "-framework Cocoa")
elseif(WIN32)
	target_link_libraries(vst3-hosting PUBLIC ole32 shell32)
endif()

# lilv, which finds, describes and loads LV2 plugins, and what it is made of: LV2's headers, zix (utilities), serd and
# sord (Turtle and its statements) and sratom (state as Turtle). For the plugin host's LV2 adapter, on Linux only, where
# LV2 is at home. Their build system is Meson; the sources need no configuration.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	find_package(Threads REQUIRED)
	set(lv2Libraries lilv serd sord sratom zix)
	foreach(library IN LISTS lv2Libraries ITEMS lv2)
		if(NOT EXISTS "${PROJECT_SOURCE_DIR}/ext/${library}/COPYING")
			message(FATAL_ERROR "${library} is missing. Fetch it with\n  git submodule update --init ext/${library}")
		endif()
	endforeach()
	set(ext ${PROJECT_SOURCE_DIR}/ext)
	file(GLOB lv2Sources ${ext}/lilv/src/*.c ${ext}/zix/src/*.c ${ext}/zix/src/posix/*.c)
	add_library(lilv STATIC
		${lv2Sources}
		${ext}/serd/src/base64.c
		${ext}/serd/src/byte_source.c
		${ext}/serd/src/env.c
		${ext}/serd/src/n3.c
		${ext}/serd/src/node.c
		${ext}/serd/src/read_utf8.c
		${ext}/serd/src/reader.c
		${ext}/serd/src/string.c
		${ext}/serd/src/system.c
		${ext}/serd/src/uri.c
		${ext}/serd/src/writer.c
		${ext}/sord/src/sord.c
		${ext}/sord/src/syntax.c
		${ext}/sratom/src/sratom.c)
	target_include_directories(lilv SYSTEM PUBLIC ${ext}/lilv/include ${ext}/lv2/include)
	target_include_directories(lilv PRIVATE
		${ext}/serd/include ${ext}/sord/include ${ext}/sratom/include ${ext}/zix/include)
	# As their own builds: C99, with the C library's functions beyond it.
	set_target_properties(lilv PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
	target_compile_definitions(lilv PRIVATE _GNU_SOURCE PUBLIC LILV_STATIC)
	target_link_libraries(lilv PRIVATE Threads::Threads ${CMAKE_DL_LIBS} m)
endif()
