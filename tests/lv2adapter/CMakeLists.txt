# SPDX-License-Identifier: GPL-3.0-or-later
# The LV2 adapter's test bundle (README.md), as <build>/plugins/<config>/lv2/adaptertest.lv2.
set(bundle "${CMAKE_BINARY_DIR}/plugins/$<CONFIG>/lv2/adaptertest.lv2")
set(GNUBASE_LV2_ADAPTERTEST "${bundle}" PARENT_SCOPE)
add_library(gnubase-lv2-adaptertest MODULE adaptertest.cpp adaptertest.h)
target_link_libraries(gnubase-lv2-adaptertest PRIVATE lilv)
set_target_properties(gnubase-lv2-adaptertest PROPERTIES OUTPUT_NAME adaptertest PREFIX "" SUFFIX .so
	LIBRARY_OUTPUT_DIRECTORY "${bundle}" CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
gnubase_target_defaults(gnubase-lv2-adaptertest)
add_custom_command(TARGET gnubase-lv2-adaptertest POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		${CMAKE_CURRENT_SOURCE_DIR}/manifest.ttl ${CMAKE_CURRENT_SOURCE_DIR}/adaptertest.ttl "${bundle}")
set_target_properties(gnubase-lv2-adaptertest PROPERTIES
	LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/manifest.ttl;${CMAKE_CURRENT_SOURCE_DIR}/adaptertest.ttl")
