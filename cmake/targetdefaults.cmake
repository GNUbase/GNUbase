# SPDX-License-Identifier: GPL-3.0-or-later
# Compiles and links a target with GNUBASE_SANITIZERS.
function(gnubase_sanitize target)
	target_compile_options(${target} PRIVATE -fsanitize=${GNUBASE_SANITIZERS} -fno-sanitize-recover=all -fno-omit-frame-pointer)
	target_link_options(${target} PRIVATE -fsanitize=${GNUBASE_SANITIZERS})
endfunction()

# Settings for every GNUbase target; third-party code is not affected.
function(gnubase_target_defaults target)
	if(MSVC)
		# /bigobj: Debug builds of large files such as projectmodel.cpp pass the default 2^16 sections (C1128).
		target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /bigobj $<$<BOOL:${GNUBASE_WARNINGS_AS_ERRORS}>:/WX>)
	else()
		target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic $<$<BOOL:${GNUBASE_WARNINGS_AS_ERRORS}>:-Werror>)
		# No fused multiply-adds where the source has none: they round differently, and rendering must give the same
		# samples on every platform (CLAUDE.md, rule 6). GCC fuses by default on ARM64.
		target_compile_options(${target} PRIVATE -ffp-contract=off)
	endif()
	if(GNUBASE_SANITIZERS)
		gnubase_sanitize(${target})
		# Lets code wait longer for what sanitizers slow down, such as engine::g_callTimeout, and tests skip benchmarks.
		target_compile_definitions(${target} PRIVATE GNUBASE_SANITIZED)
	endif()
	if(GNUBASE_CLANG_TIDY)
		set_target_properties(${target} PROPERTIES CXX_CLANG_TIDY "${clangTidy}")
	endif()
endfunction()
